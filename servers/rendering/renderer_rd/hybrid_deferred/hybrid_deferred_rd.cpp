/**************************************************************************/
/*  hybrid_deferred_rd.cpp                                                */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "hybrid_deferred_rd.h"

#include "hybrid_buffers.h"
#include "hybrid_device_preflight.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "servers/rendering/renderer_rd/framebuffer_cache_rd.h"
#include "servers/rendering/renderer_rd/pipeline_cache_rd.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/deferred_direct.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/gbuffer_resolve.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/hybrid_debug.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/msaa_classify.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/occlusion_hiz.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"
#include "servers/rendering/renderer_viewport.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server_globals.h"

#include <iterator>

namespace RendererRD {

static constexpr const char *HWRT_SETTING = "rendering/hybrid_deferred/radiance_gi/use_hardware_ray_tracing";

String HybridDeferredRD::get_unsupported_reason(const RenderingDevice &p_rd) {
	return get_hybrid_device_unsupported_reason(p_rd);
}

enum DebugVariant {
	DEBUG_EMPTY,
	DEBUG_GBUFFER,
	DEBUG_GBUFFER_MSAA,
	DEBUG_ROUTE,
	DEBUG_ROUTE_MSAA,
	DEBUG_ROUTE_FORWARD_ONLY,
	DEBUG_ROUTE_FORWARD_ONLY_MSAA,
	DEBUG_HIZ,
	DEBUG_CACHE,
	DEBUG_SIGNAL,
	DEBUG_CONFIDENCE,
	DEBUG_VARIANT_COUNT,
};

struct HybridDebugPush {
	float source_region[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
	uint32_t eye = 0;
	uint32_t option = 0;
	uint32_t pad_cache = 0;
	uint32_t pad = 0;
};
static_assert(sizeof(HybridDebugPush) == 32);

struct HybridDeferredRD::Pipelines {
	enum OcclusionPass {
		OCCLUSION_BASE,
		OCCLUSION_MSAA,
		OCCLUSION_REDUCE,
		OCCLUSION_PASS_COUNT,
	};
	OcclusionHizShaderRD occlusion;
	RID occlusion_version;
	RID occlusion_shaders[OCCLUSION_PASS_COUNT];
	RID occlusion_pipelines[OCCLUSION_PASS_COUNT];

	DeferredDirectShaderRD direct;
	MsaaClassifyShaderRD classify;
	GbufferResolveShaderRD resolve;
	HybridDebugShaderRD debug;
	RID direct_version;
	RID classify_version;
	RID classify_shaders[2];
	RID classify_pipelines[2];
	RID resolve_version;
	RID debug_version;
	// Layout bits: separate specular, array source, MSAA, radiance history.
	static constexpr uint32_t LIGHTING_LAYOUTS = 8;
	static constexpr uint32_t DIRECT_SUBPASS = 2 * LIGHTING_LAYOUTS;
	PipelineCacheRD lighting[DIRECT_SUBPASS + 2];
	uint32_t pcf_samples = 0;
	PipelineCacheRD velocity[2];
	PipelineCacheRD debug_draw[DEBUG_VARIANT_COUNT * 2];
	RID debug_shaders[DEBUG_VARIANT_COUNT * 2];

	~Pipelines() {
		if (occlusion_version.is_valid()) {
			for (RID pipeline : occlusion_pipelines) {
				if (pipeline.is_valid()) {
					RD::get_singleton()->free_rid(pipeline);
				}
			}
			occlusion.version_free(occlusion_version);
		}
		for (PipelineCacheRD &cache : lighting) {
			cache.clear();
		}
		for (RID pipeline : classify_pipelines) {
			if (pipeline.is_valid()) {
				RD::get_singleton()->free_rid(pipeline);
			}
		}
		velocity[0].clear();
		velocity[1].clear();
		direct.version_free(direct_version);
		classify.version_free(classify_version);
		resolve.version_free(resolve_version);
		for (PipelineCacheRD &cache : debug_draw) {
			cache.clear();
		}
		debug.version_free(debug_version);
	}
};

void HybridDeferredRD::init(RenderingDevice &p_rd, String &r_scene_defines) {
	rd = &p_rd;
	GLOBAL_DEF(HWRT_SETTING, true);
	const bool sky_array = r_scene_defines.contains("USE_RADIANCE_OCTMAP_ARRAY");
	if (RadianceGI::is_enabled()) {
		cache_kernels = RadianceCache::init(sky_array);
		radiance_gi.init(sky_array);
	}
	r_scene_defines += "\n#define HYBRID_DEFERRED 1\n";
	// Surface prewarming may run on worker threads. Query native format capabilities
	// once per renderer, not once per material or in the pipeline compilation loop.
	for (uint32_t i = RD::TEXTURE_SAMPLES_1; i <= RD::TEXTURE_SAMPLES_8; i++) {
		if (HybridBuffers::supports_samples(RD::TextureSamples(i))) {
			supported_sample_mask |= 1u << i;
		}
	}
	pipelines = memnew(Pipelines);
	Pipelines &p = *pipelines;
	const String ms = "\n#define MULTISAMPLED\n";
	const String stereo = "\n#define USE_MULTIVIEW\n";
	const String split = "\n#define MODE_SEPARATE_SPECULAR\n";
	// Match the dynamic binding of the existing opaque uniform set exactly.
	const String history = "\n#define WRITE_RADIANCE\n";
	Vector<String> lighting_variants;
	direct_subpass_supported = HybridBuffers::supports_direct_subpass();
	bridge.supported = supports_visbuffer_bridge(p_rd);
	const uint32_t layouts = direct_subpass_supported ? std::size(p.lighting) : Pipelines::DIRECT_SUBPASS;
	for (uint32_t i = 0; i < layouts; i++) {
		lighting_variants.push_back((i & 1 ? split : "") + (i & 2 ? stereo : "") + (i & 4 ? ms : "") + (i & Pipelines::LIGHTING_LAYOUTS ? history : "") + (i >= Pipelines::DIRECT_SUBPASS ? "\n#define DIRECT_SUBPASS\n" : ""));
	}
	p.direct.initialize(lighting_variants, r_scene_defines, {}, { ShaderRD::DynamicBuffer::encode(1, 2) });
	p.classify.initialize(Vector<String>{ ms, ms + stereo });
	p.resolve.initialize(Vector<String>{ "", stereo });
	const String gbuffer_debug = "\n#define DEBUG_GBUFFER\n";
	const String route_debug = "\n#define DEBUG_ROUTE\n";
	const String route_gbuffer = route_debug + "\n#define HAS_GBUFFER\n";
	const String debug_defines[DEBUG_VARIANT_COUNT] = {
		"\n#define DEBUG_EMPTY\n",
		gbuffer_debug,
		gbuffer_debug + ms,
		route_gbuffer,
		route_gbuffer + ms,
		route_debug,
		route_debug + ms,
		"\n#define DEBUG_HIZ\n",
		"\n#define DEBUG_CACHE\n",
		"\n#define DEBUG_SIGNAL\n",
		"\n#define DEBUG_CONFIDENCE\n",
	};
	Vector<String> debug_variants;
	for (const String &defines : debug_defines) {
		debug_variants.push_back(defines);
		debug_variants.push_back(defines + stereo);
	}
	p.debug.initialize(debug_variants);
	p.debug_version = p.debug.version_create();
	p.direct_version = p.direct.version_create();
	p.classify_version = p.classify.version_create();
	p.resolve_version = p.resolve.version_create();
	for (int i = 0; i < lighting_variants.size(); i++) {
		const uint32_t outputs = 1 + (i & 1) + ((i & Pipelines::LIGHTING_LAYOUTS) != 0);
		p.lighting[i].setup(p.direct.version_get_shader(p.direct_version, i), RD::RENDER_PRIMITIVE_TRIANGLES, {}, {}, {}, RD::PipelineColorBlendState::create_disabled(outputs));
	}
	for (uint32_t i = 0; i < 2; i++) {
		p.classify_shaders[i] = p.classify.version_get_shader(p.classify_version, i);
		if (p.classify_shaders[i].is_valid()) {
			p.classify_pipelines[i] = rd->compute_pipeline_create(p.classify_shaders[i]);
		}
		p.velocity[i].setup(p.resolve.version_get_shader(p.resolve_version, i), RD::RENDER_PRIMITIVE_TRIANGLES, {}, {}, {}, RD::PipelineColorBlendState::create_disabled(1));
	}
	Engine::get_singleton()->print_header("Hybrid Deferred (experimental): clustered deferred lighting with world radiance cache and RadianceGI.");
}

void HybridDeferredRD::free() {
	radiance_gi.free();
	RadianceCache::free(cache_kernels);
	cache_kernels = nullptr;
	if (cache_capture_records.is_valid()) {
		rd->free_rid(cache_capture_records);
		cache_capture_records = RID();
	}
	memdelete(pipelines);
	pipelines = nullptr;
	rd = nullptr;
}

RadianceCache *HybridDeferredRD::get_world_cache(const Ref<RenderSceneBuffers> &p_buffers) const {
	Ref<RenderSceneBuffersRD> rb = p_buffers;
	if (!cache_kernels || !RadianceGI::is_enabled() || rb.is_null() || !rb->has_custom_data(RB_SCOPE_HYBRID_DEFERRED)) {
		return nullptr;
	}
	Ref<HybridBuffers> buffers = rb->get_custom_data(RB_SCOPE_HYBRID_DEFERRED);
	return buffers.is_valid() ? buffers->get_world_cache() : nullptr;
}

void HybridDeferredRD::append_cache_uniforms(LocalVector<RD::Uniform> &r_uniforms, const RenderDataRD *p_render_data, RID p_empty_frame, RID p_empty_surface, const HybridBuffers *p_receivers) const {
	// Keep the clustered pass layout stable for depth, reflection probes and frames without GI.
	const RadianceCache *cache = p_render_data && p_render_data->reflection_probe.is_null() ? get_world_cache(p_render_data->render_buffers) : nullptr;
	const bool ready = cache && cache->get_radiance().is_valid();
	// Set 1: SSCS and material feedback own 37 and 38. See CACHE_AMBIENT_BINDING.
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 39, ready ? cache->get_frame_buffer() : p_empty_frame));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 40, ready ? cache->get_surface() : p_empty_surface));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 41, ready ? cache->get_radiance() : TextureStorage::get_singleton()->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_3D_BLACK)));

	// The two eyes have independent history indices and 2D filter targets. Only
	// the post-lighting opaque pass can see this frame's committed receivers.
	static_assert(RendererSceneRender::MAX_RENDER_VIEWS == 2);
	TextureStorage *textures = TextureStorage::get_singleton();
	const RID black = textures->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
	const RID empty = textures->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_2D_UINT);
	RD::Uniform diffuse(RD::UNIFORM_TYPE_TEXTURE, 42, RID());
	RD::Uniform specular(RD::UNIFORM_TYPE_TEXTURE, 43, RID());
	RD::Uniform geometry(RD::UNIFORM_TYPE_TEXTURE, 44, RID());
	for (uint32_t v = 0; v < RendererSceneRender::MAX_RENDER_VIEWS; v++) {
		const RID surface = ready && p_receivers ? p_receivers->get_radiance_geometry(v) : RID();
		diffuse.append_id(surface.is_valid() ? p_receivers->get_radiance_diffuse(v) : black);
		specular.append_id(surface.is_valid() ? p_receivers->get_radiance_specular(v) : black);
		geometry.append_id(surface.is_valid() ? surface : empty);
	}
	r_uniforms.push_back(diffuse);
	r_uniforms.push_back(specular);
	r_uniforms.push_back(geometry);
}

RID HybridDeferredRD::begin_cache_capture(RadianceCache &p_cache, uint64_t p_pass) {
	// The records have no history. The same RD buffer tracks clear, raster,
	// readback and reduction dependencies across consecutive viewport renders.
	if (cache_capture_records.is_null()) {
		cache_capture_records = rd->storage_buffer_create(sizeof(HybridGPU::CacheCapture));
	}
	return p_cache.begin_capture(p_pass, cache_capture_records) ? cache_capture_records : RID();
}

void HybridDeferredRD::update_and_relight(RadianceCache &p_cache, RID p_environment, RID p_sky, const Color &p_background, float p_exposure) {
	// Consume the viewport's unculled world gather once, before relighting
	// releases it. Both eyes must see the same off-screen blockers and emitters.
	HybridRTScene &rt_scene = p_cache.get_rt_scene();
	if (RadianceGI::is_enabled() && HybridRTScene::is_supported() && bool(GLOBAL_GET(HWRT_SETTING))) {
		rt_scene.update(p_cache.get_geometry(), p_cache.get_camera_position(), RadianceGI::max_trace_distance());
	} else {
		rt_scene.clear();
	}
	p_cache.update_and_relight(cache_kernels, cache_capture_records, p_environment, p_sky, p_background, p_exposure);
}

void HybridDeferredRD::configure_render_buffers(RenderSceneBuffersRD &p_buffers) {
	if (p_buffers.get_render_target().is_valid()) {
		p_buffers.ensure_velocity();
	}
}

RID HybridDeferredRD::build_occlusion_hiz(const RenderDataRD &p_render_data, uint32_t p_view, RID p_refresh) {
	RenderSceneBuffersRD &rb = *p_render_data.render_buffers.ptr();
	Ref<HybridBuffers> buffers = rb.get_custom_data(RB_SCOPE_HYBRID_DEFERRED);
	if (buffers.is_null() || !buffers->is_configured() || p_view >= rb.get_view_count()) {
		return RID();
	}
	HybridBuffers::View &eye = buffers->views[p_view];
	eye.occlusion_frame = UINT64_MAX;
	// Neither the depth average nor the GI representative sample preserves holes.
	const bool msaa = rb.get_texture_samples() != RD::TEXTURE_SAMPLES_1;
	RID source = HybridBuffers::get_sampled_depth(rb);
	if (source.is_null()) {
		return RID();
	}
	if (rb.get_view_count() > 1) {
		source = msaa ? rb.get_depth_msaa(p_view) : rb.get_depth_texture(p_view);
		ERR_FAIL_COND_V(source.is_null(), RID());
	}
	const RID pyramid = buffers->get_or_create_occlusion_hiz(p_view);
	if (pyramid.is_null()) {
		return RID();
	}

	Pipelines &p = *pipelines;
	if (p.occlusion_version.is_null()) {
		p.occlusion.initialize(Vector<String>{ "", "\n#define MULTISAMPLED\n", "\n#define MODE_REDUCE\n" });
		p.occlusion_version = p.occlusion.version_create();
		for (uint32_t i = 0; i < Pipelines::OCCLUSION_PASS_COUNT; ++i) {
			p.occlusion_shaders[i] = p.occlusion.version_get_shader(p.occlusion_version, i);
			if (p.occlusion_shaders[i].is_valid()) {
				p.occlusion_pipelines[i] = rd->compute_pipeline_create(p.occlusion_shaders[i]);
			}
		}
	}

	Size2i size = rb.get_internal_size();
	const Rect2i region = p_render_data.render_region == Rect2i() ? Rect2i(Point2i(), size) : p_render_data.render_region;
	const int32_t bounds[4] = { region.position.x, region.position.y, region.get_end().x, region.get_end().y };
	const LocalVector<RID> &mips = eye.occlusion_mips;
	for (uint32_t mip = 0; mip < mips.size(); ++mip) {
		const auto pass = mip ? Pipelines::OCCLUSION_REDUCE : (msaa ? Pipelines::OCCLUSION_MSAA : Pipelines::OCCLUSION_BASE);
		ERR_FAIL_COND_V(p.occlusion_pipelines[pass].is_null(), RID());
		const RID set = UniformSetCacheRD::get_singleton()->get_cache(p.occlusion_shaders[pass], 0,
				RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 0, source),
				RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 1, mips[mip]));
		ERR_FAIL_COND_V(set.is_null(), RID());
		// End the producer list before sampling its single-mip view in the next list.
		const RD::ComputeListID list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, p.occlusion_pipelines[pass]);
		rd->compute_list_bind_uniform_set(list, set, 0);
		if (mip == 0) {
			rd->compute_list_set_push_constant(list, bounds, sizeof(bounds));
		}
		size = (size / 2).maxi(1);
		if (p_refresh.is_valid()) {
			// Retest enables these groups only if it emitted late geometry.
			rd->compute_list_dispatch_indirect(list, p_refresh, mip * 3 * sizeof(uint32_t));
		} else {
			rd->compute_list_dispatch_threads(list, size.x, size.y, 1);
		}
		rd->compute_list_end();
		source = mips[mip];
	}
	eye.occlusion_frame = Engine::get_singleton()->get_frames_drawn();
	eye.occlusion_region = region;
	return pyramid;
}

bool HybridDeferredRD::render_lighting(const FrameInput &p_frame, BitField<RD::DrawFlags> p_flags, const Vector<Color> &p_clear, RID p_subpass_framebuffer, RD::DrawListID p_subpass_draw) {
	const bool subpass = p_subpass_framebuffer.is_valid();
	RenderSceneBuffersRD &rb = *p_frame.render_data.render_buffers.ptr();
	Ref<HybridBuffers> buffers = rb.get_custom_data(RB_SCOPE_HYBRID_DEFERRED);
	const uint32_t views = rb.get_view_count();
	ERR_FAIL_COND_V(buffers.is_null() || !buffers->is_configured() || views == 0 || views > RendererSceneRender::MAX_RENDER_VIEWS, false);
	const bool msaa = rb.get_texture_samples() != RD::TEXTURE_SAMPLES_1;
	const uint32_t count = 1u << rb.get_texture_samples();
	ERR_FAIL_COND_V(count > 8, false);
	const bool split = p_frame.views[0].specular_target.is_valid();
	const uint32_t group = (views > 1 ? 2 : 0) + split;
	// PipelineCacheRD maps each bit to a bool constant ID. Keep projector
	// and finite-emitter bits in their clustered packed_0 positions; move
	// packed_1's area bit (5) to ID 3.
	const uint32_t lighting_features = uint32_t(p_frame.render_data.directional_light_count != 0) |
			(p_frame.sc_packed_0 & 0x6u) | ((p_frame.sc_packed_1 & (1u << 5)) >> 2);
	// Positional PCF quality is renderer-wide. Specialize the loop bound
	// once per quality change, not per light or per material.
	const uint32_t pcf_samples = (p_frame.sc_packed_0 >> 8) & 63u;
	if (pcf_samples != pipelines->pcf_samples) {
		RD::PipelineSpecializationConstant samples;
		samples.constant_id = 5;
		samples.type = RD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_INT;
		samples.int_value = pcf_samples;
		const Vector<RD::PipelineSpecializationConstant> constants = { samples };
		for (PipelineCacheRD &lighting : pipelines->lighting) {
			lighting.update_specialization_constants(constants);
		}
		pipelines->pcf_samples = pcf_samples;
	}
	auto *sets = UniformSetCacheRD::get_singleton();
	auto *fbs = FramebufferCacheRD::get_singleton();
	const RID depth = msaa ? rb.get_depth_msaa() : rb.get_depth_texture();
	const uint32_t array_source = views > 1;
	RID classify_set;
	LocalVector<RD::Uniform> uniforms;
	for (uint32_t i = 0; i < HybridBuffers::VELOCITY; i++) {
		uniforms.push_back(RD::Uniform(subpass ? RD::UNIFORM_TYPE_INPUT_ATTACHMENT : RD::UNIFORM_TYPE_TEXTURE, i, buffers->get_mrt(HybridBuffers::Attachment(i))));
	}
	if (!subpass) {
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 5, depth));
	}
	if (msaa) {
		LocalVector<RD::Uniform> classify_uniforms(uniforms);
		classify_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 4, buffers->get_mrt(HybridBuffers::VELOCITY)));
		classify_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 7, buffers->get_msaa_reuse_mask()));
		ERR_FAIL_COND_V(pipelines->classify_pipelines[array_source].is_null(), false);
		classify_set = sets->get_cache_vec(pipelines->classify_shaders[array_source], 0, classify_uniforms);
		ERR_FAIL_COND_V(classify_set.is_null(), false);
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 12, buffers->get_msaa_reuse_mask()));
	}
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 7, buffers->get_metadata_buffer()));

	struct Eye {
		RID lighting_set;
		RID lighting_fb;
		RID lighting_pipeline;
		BitField<RD::DrawFlags> lighting_flags;
		bool radiance;
	} eyes[RendererSceneRender::MAX_RENDER_VIEWS];
	// Prepare both eyes before touching the scene color. Any failure leaves the
	// whole opaque list available for forward rendering, even for BG_KEEP.
	for (uint32_t v = 0; v < views; v++) {
		Eye &eye = eyes[v];
		eye.radiance = !subpass && radiance_gi.render(*buffers.ptr(), p_frame.render_data, v, depth, p_frame.normal_roughness);
		const HybridBuffers::View &view = buffers->get_view(v);
		const uint32_t layout = group + (msaa ? 4 : 0);
		const uint32_t direct_variant = layout + (subpass ? Pipelines::DIRECT_SUBPASS : (eye.radiance ? Pipelines::LIGHTING_LAYOUTS : 0));
		const RID direct = pipelines->direct.version_get_shader(pipelines->direct_version, direct_variant);
		ERR_FAIL_COND_V(direct.is_null(), false);
		LocalVector<RD::Uniform> lighting_uniforms(uniforms);
		if (eye.radiance) {
			lighting_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 8, view.filtered[0]));
			lighting_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 9, view.filtered[1]));
			lighting_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 10, view.history[view.read_index ^ 1].geometry));
			lighting_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 11, buffers->get_world_cache()->get_occupancy()));
		}
		eye.lighting_set = sets->get_cache_vec(direct, 2, lighting_uniforms);
		ERR_FAIL_COND_V(eye.lighting_set.is_null(), false);
		const ViewInput &input = p_frame.views[v];
		const RID color = msaa ? rb.get_color_msaa(v) : rb.get_internal_texture(v);
		ERR_FAIL_COND_V(color.is_null() || split != input.specular_target.is_valid(), false);
		// Stored lighting reads depth as a texture. Subpass lighting reads
		// the depth-equal value via the integer color input instead.
		eye.lighting_flags = p_flags;
		RID target = p_subpass_framebuffer;
		if (eye.radiance) {
			const RID history = msaa ? buffers->get_msaa_radiance() : view.history[view.read_index ^ 1].radiance;
			target = split ? fbs->get_cache(color, input.specular_target, history) : fbs->get_cache(color, history);
			// History is only sampled behind valid geometry. It has no caller
			// clear value and must not inherit the original velocity clear.
			eye.lighting_flags.clear_flag(split ? RD::DRAW_CLEAR_COLOR_2 : RD::DRAW_CLEAR_COLOR_1);
			eye.lighting_flags.set_flag(split ? RD::DRAW_IGNORE_COLOR_2 : RD::DRAW_IGNORE_COLOR_1);
		} else if (!subpass) {
			target = split ? fbs->get_cache(color, input.specular_target) : fbs->get_cache(color);
		}
		ERR_FAIL_COND_V(target.is_null(), false);
		const auto format = rd->framebuffer_get_format(target);
		ERR_FAIL_COND_V(rd->framebuffer_format_get_texture_samples(format) != rb.get_texture_samples(), false);
		eye.lighting_fb = target;
		// ID 4 removes the bilateral gather entirely for full-rate GI.
		const uint32_t full_rate = uint32_t(eye.radiance && view.signal_scale == 1) << 4;
		eye.lighting_pipeline = pipelines->lighting[direct_variant].get_render_pipeline(RD::INVALID_ID, format, false, subpass ? 1 : 0, lighting_features | full_rate);
		ERR_FAIL_COND_V(eye.lighting_pipeline.is_null(), false);
	}
	HybridGPU::LightingPushConstant pc = {};
	pc.metadata_count = buffers->get_metadata_count();
	pc.max_trace_distance = RadianceGI::max_trace_distance();
	pc.sample_count = count;
	pc.sc_packed_0 = p_frame.sc_packed_0;
	pc.sc_packed_1 = p_frame.sc_packed_1;
	pc.flags = p_frame.empty_cluster_flags;
	const Rect2 &region = p_frame.render_data.render_region;
	for (uint32_t v = 0; v < views; v++) {
		const Eye &eye = eyes[v];
		pc.view_index = v;
		bool captured = eye.radiance;
		if (!subpass) {
			RSG::viewport->capture_pass_timestamp("Hybrid Deferred Direct+Composite");
		}
		if (msaa) {
			RD::ComputeListID list = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(list, pipelines->classify_pipelines[array_source]);
			rd->compute_list_bind_uniform_set(list, classify_set, 0);
			rd->compute_list_set_push_constant(list, &pc, sizeof(pc));
			const Size2i size = rb.get_internal_size();
			rd->compute_list_dispatch(list, (size.x + 7) / 8, (size.y + 7) / 8, 1);
			rd->compute_list_end();
		}

		RD::DrawListID list = subpass ? p_subpass_draw : rd->draw_list_begin(eye.lighting_fb, eye.lighting_flags, p_clear, 0, 0, region);
		rd->draw_list_bind_render_pipeline(list, eye.lighting_pipeline);
		rd->draw_list_bind_uniform_set(list, p_frame.scene_set, 0);
		rd->draw_list_bind_uniform_set(list, p_frame.pass_set, 1);
		rd->draw_list_bind_uniform_set(list, eye.lighting_set, 2);
		for (uint32_t sample = 0; sample < count; sample++) {
			pc.sample_index = sample;
			rd->draw_list_set_push_constant(list, &pc, sizeof(pc));
			rd->draw_list_draw(list, false, 1, 3);
		}
		if (subpass) {
			return true; // Caller owns the multipass draw list.
		}
		rd->draw_list_end();
		if (msaa && captured) {
			captured = radiance_gi.capture(*buffers.ptr(), v);
		}
		RSG::viewport->capture_pass_timestamp("Hybrid Deferred Direct+Composite End");
		if (captured) {
			buffers->commit_history(v);
		} else {
			buffers->invalidate_history(v);
		}
	}
	return true;
}

void HybridDeferredRD::resolve_velocity(const RenderDataRD &p_render_data) {
	RenderSceneBuffersRD &rb = *p_render_data.render_buffers.ptr();
	if (rb.get_texture_samples() == RD::TEXTURE_SAMPLES_1) {
		return;
	}
	HybridGPU::LightingPushConstant pc = {};
	pc.sample_count = 1u << rb.get_texture_samples();
	const uint32_t variant = rb.get_view_count() > 1 ? 1 : 0;
	RID shader = pipelines->resolve.version_get_shader(pipelines->resolve_version, variant);
	for (uint32_t v = 0; v < rb.get_view_count(); v++) {
		pc.view_index = v;
		const RID destination = rb.get_velocity_buffer(false, v);
		const RD::TextureFormat format = rd->texture_get_format(destination);
		if (!(format.usage_bits & RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT)) {
			// A resolve-only XR override cannot be a raster target. Retain its native
			// velocity resolve contract; never average the integer material or owner.
			rd->texture_resolve_multisample(rb.get_velocity_buffer(true, v), destination);
			continue;
		}
		RID fb = FramebufferCacheRD::get_singleton()->get_cache(destination);
		RID pipeline = pipelines->velocity[variant].get_render_pipeline(RD::INVALID_ID, rd->framebuffer_get_format(fb));
		RID set = UniformSetCacheRD::get_singleton()->get_cache(shader, 0,
				RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 0, rb.get_depth_msaa()),
				RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 1, rb.get_velocity_buffer(true)));
		RD::DrawListID list = rd->draw_list_begin(fb, RD::DRAW_DEFAULT_ALL, {}, 0, 0, p_render_data.render_region);
		rd->draw_list_bind_render_pipeline(list, pipeline);
		rd->draw_list_bind_uniform_set(list, set, 0);
		rd->draw_list_set_push_constant(list, &pc, sizeof(pc));
		rd->draw_list_draw(list, false, 1, 3);
		rd->draw_list_end();
	}
}

RID HybridDeferredRD::get_debug_route_framebuffer(RenderSceneBuffersRD &p_buffers) const {
	const RD::TextureSamples samples = p_buffers.get_texture_samples();
	const RID depth = HybridBuffers::get_sampled_depth(p_buffers);
	if (depth.is_null()) {
		return RID();
	}
	const RID mask = p_buffers.create_texture(RB_SCOPE_HYBRID_DEFERRED, SNAME("debug_transparent_coverage"), RD::DATA_FORMAT_R16G16B16A16_SFLOAT, HybridBuffers::MRT_USAGE, samples);
	if (mask.is_null() || rd->texture_get_format(mask).samples != samples) {
		return RID();
	}
	return FramebufferCacheRD::get_singleton()->get_cache_multiview(p_buffers.get_view_count(), mask, depth);
}

void HybridDeferredRD::render_debug(const RenderDataRD &p_render_data, RSE::ViewportDebugDraw p_mode, bool p_gbuffer_drawn, bool p_route_drawn) {
	if (p_mode < RSE::VIEWPORT_DEBUG_DRAW_HYBRID_GBUFFER_ALBEDO || p_mode > RSE::VIEWPORT_DEBUG_DRAW_HYBRID_HISTORY_CONFIDENCE) {
		return;
	}
	RenderSceneBuffersRD &rb = *p_render_data.render_buffers.ptr();
	const Ref<HybridBuffers> buffers = rb.get_custom_data(RB_SCOPE_HYBRID_DEFERRED);
	if (buffers.is_null() || !buffers->is_configured()) {
		return;
	}
	const bool msaa = rb.get_texture_samples() != RD::TEXTURE_SAMPLES_1;
	TextureStorage *textures = TextureStorage::get_singleton();
	const RID target = rb.get_render_target();
	const RID framebuffer = textures->render_target_get_rd_framebuffer(target);
	if (framebuffer.is_null()) {
		return;
	}
	const RD::FramebufferFormatID format = rd->framebuffer_get_format(framebuffer);
	const bool stereo = rb.get_view_count() > 1;
	HybridDebugPush push;
	const Rect2i region = p_render_data.render_region;
	if (region.has_area()) {
		const Size2i size = rb.get_internal_size();
		push.source_region[0] = float(region.position.x) / size.x;
		push.source_region[1] = float(region.position.y) / size.y;
		push.source_region[2] = float(region.size.x) / size.x;
		push.source_region[3] = float(region.size.y) / size.y;
	}

	struct EyeDebug {
		HybridDebugPush push;
		RID pipeline;
		RID set;
		bool use_push;
	};
	EyeDebug eyes[RendererSceneRender::MAX_RENDER_VIEWS];
	for (uint32_t eye = 0; eye < rb.get_view_count(); eye++) {
		DebugVariant variant = DEBUG_EMPTY;
		LocalVector<RD::Uniform> inputs;
		auto bind = [&inputs](RID p_texture) {
			inputs.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, inputs.size(), p_texture));
		};
		push.eye = eye;
		switch (p_mode) {
			case RSE::VIEWPORT_DEBUG_DRAW_HYBRID_GBUFFER_ALBEDO:
			case RSE::VIEWPORT_DEBUG_DRAW_HYBRID_GBUFFER_NORMALS: {
				if (p_gbuffer_drawn) {
					const bool normals = p_mode == RSE::VIEWPORT_DEBUG_DRAW_HYBRID_GBUFFER_NORMALS;
					variant = msaa ? DEBUG_GBUFFER_MSAA : DEBUG_GBUFFER;
					push.option = normals;
					bind(buffers->get_mrt(normals ? HybridBuffers::NORMALS : HybridBuffers::ALBEDO_METALLIC));
					bind(buffers->get_mrt(HybridBuffers::INDEX_EMISSION));
				}
			} break;
			case RSE::VIEWPORT_DEBUG_DRAW_HYBRID_MATERIAL_ROUTE: {
				if (p_route_drawn) {
					variant = msaa ? DEBUG_ROUTE_FORWARD_ONLY_MSAA : DEBUG_ROUTE_FORWARD_ONLY;
					bind(msaa ? rb.get_depth_msaa() : rb.get_depth_texture());
					bind(rb.get_texture(RB_SCOPE_HYBRID_DEFERRED, SNAME("debug_transparent_coverage")));
					if (p_gbuffer_drawn) {
						variant = msaa ? DEBUG_ROUTE_MSAA : DEBUG_ROUTE;
						bind(buffers->get_mrt(HybridBuffers::INDEX_EMISSION));
					}
				}
			} break;
			case RSE::VIEWPORT_DEBUG_DRAW_HYBRID_RADIANCE_HIZ: {
				const RID hiz = buffers->get_radiance_hiz(eye);
				if (hiz.is_valid()) {
					variant = DEBUG_HIZ;
					push.option = rd->texture_get_format(hiz).mipmaps - 1;
					bind(hiz);
				}
			} break;
			case RSE::VIEWPORT_DEBUG_DRAW_HYBRID_WORLD_CACHE: {
				const RadianceCache *cache = buffers->get_world_cache();
				if (cache && cache->is_ready()) {
					variant = DEBUG_CACHE;
					bind(cache->get_radiance());
					inputs.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 1, cache->get_frame_buffer()));
				}
			} break;
			case RSE::VIEWPORT_DEBUG_DRAW_HYBRID_DIFFUSE_GI:
			case RSE::VIEWPORT_DEBUG_DRAW_HYBRID_SPECULAR_REFLECTIONS: {
				const RID signal = p_mode == RSE::VIEWPORT_DEBUG_DRAW_HYBRID_DIFFUSE_GI ? buffers->get_radiance_diffuse(eye) : buffers->get_radiance_specular(eye);
				if (signal.is_valid()) {
					variant = DEBUG_SIGNAL;
					bind(signal);
				}
			} break;
			case RSE::VIEWPORT_DEBUG_DRAW_HYBRID_HISTORY_CONFIDENCE: {
				const RID diffuse = buffers->get_radiance_confidence(eye);
				const RID specular = buffers->get_radiance_confidence(eye, true);
				if (diffuse.is_valid() && specular.is_valid()) {
					variant = DEBUG_CONFIDENCE;
					bind(diffuse);
					bind(specular);
				}
			} break;
			default:
				return;
		}
		const uint32_t index = variant * 2 + stereo;
		const RID shader = pipelines->debug.version_get_shader(pipelines->debug_version, index);
		if (shader.is_null()) {
			return;
		}
		PipelineCacheRD &pipeline_cache = pipelines->debug_draw[index];
		if (pipelines->debug_shaders[index].is_null()) {
			pipeline_cache.setup(shader, RD::RENDER_PRIMITIVE_TRIANGLES, {}, {}, {}, RD::PipelineColorBlendState::create_disabled(1));
			pipelines->debug_shaders[index] = shader;
		}
		EyeDebug &draw = eyes[eye];
		draw.push = push;
		draw.pipeline = pipeline_cache.get_render_pipeline(RD::INVALID_ID, format);
		draw.set = inputs.is_empty() ? RID() : UniformSetCacheRD::get_singleton()->get_cache_vec(shader, 0, inputs);
		draw.use_push = stereo || variant != DEBUG_EMPTY;
		if (draw.pipeline.is_null() || (!inputs.is_empty() && draw.set.is_null())) {
			return;
		}
	}

	const RD::DrawListID list = rd->draw_list_begin(framebuffer, RD::DRAW_DEFAULT_ALL, {}, 0.0f, 0, region);
	if (list == RD::INVALID_ID) {
		return;
	}
	for (uint32_t eye = 0; eye < rb.get_view_count(); eye++) {
		const EyeDebug &draw = eyes[eye];
		rd->draw_list_bind_render_pipeline(list, draw.pipeline);
		if (draw.set.is_valid()) {
			rd->draw_list_bind_uniform_set(list, draw.set, 0);
		}
		if (draw.use_push) {
			rd->draw_list_set_push_constant(list, &draw.push, sizeof(draw.push));
		}
		rd->draw_list_draw(list, false, 1, 3);
	}
	rd->draw_list_end();
}

} // namespace RendererRD
