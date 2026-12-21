/**************************************************************************/
/*  radiance_gi.cpp                                                       */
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

#include "radiance_gi.h"

#include "hybrid_buffers.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/atrous_filter.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/probe_filter.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/probe_integrate.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/probe_place.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/probe_trace.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/radiance_hiz.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/reflection_classify.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/reflection_trace.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/temporal_filter.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"
#include "servers/rendering/renderer_viewport.h"
#include "servers/rendering/rendering_server_globals.h"

namespace RendererRD {

struct RadianceGI::Kernels {
	enum Pass {
		HIZ_BASE,
		HIZ_MSAA,
		HIZ_STEREO,
		HIZ_STEREO_MSAA,
		HIZ_MIP_1,
		HIZ_MIP_2,
		HIZ_MIP_3,
		HIZ_MIP_4,
		CAPTURE,
		PLACE,
		TRACE_16,
		TRACE_32,
		TRACE_RT_16,
		TRACE_RT_32,
		FILTER,
		INTEGRATE_LINEAR,
		INTEGRATE_SPLINE,
		RECOVER,
		RECOVER_RT,
		CLASSIFY,
		COMPOSE_REFLECTIONS,
		REFLECT,
		REFLECT_MSAA,
		REFLECT_STEREO,
		REFLECT_STEREO_MSAA,
		REFLECT_RT,
		REFLECT_RT_MSAA,
		REFLECT_RT_STEREO,
		REFLECT_RT_STEREO_MSAA,
		TEMPORAL_DIFFUSE,
		TEMPORAL_SPECULAR,
		ATROUS_DIFFUSE,
		ATROUS_SPECULAR,
		PASS_COUNT,
	};
	RadianceHizShaderRD hiz;
	ProbePlaceShaderRD place;
	ProbeTraceShaderRD trace;
	ProbeFilterShaderRD filter;
	ProbeIntegrateShaderRD integrate;
	ReflectionClassifyShaderRD classify;
	ReflectionTraceShaderRD reflect;
	TemporalFilterShaderRD temporal;
	AtrousFilterShaderRD atrous;
	ShaderRD *programs[9] = { &hiz, &place, &trace, &filter, &integrate, &classify, &reflect, &temporal, &atrous };
	RID versions[9];
	RID shaders[PASS_COUNT];
	RID pipelines[PASS_COUNT];

	bool dispatch(uint32_t p_pass, Size2i p_groups, const LocalVector<RD::Uniform> &p_uniforms,
			const void *p_push = nullptr, uint32_t p_push_size = 0, RID p_cache_set = RID()) const {
		RD *rd = RD::get_singleton();
		if (pipelines[p_pass].is_null()) {
			return false;
		}
		RID set = UniformSetCacheRD::get_singleton()->get_cache_vec(shaders[p_pass], 0, p_uniforms);
		if (set.is_null()) {
			return false;
		}
		// Close each producer before using its textures as SRVs, including mip
		// views of the same image. Each list has a single push-constant layout.
		const RD::ComputeListID list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, pipelines[p_pass]);
		rd->compute_list_bind_uniform_set(list, set, 0);
		if (p_cache_set.is_valid()) {
			rd->compute_list_bind_uniform_set(list, p_cache_set, 1);
		}
		if (p_push_size > 0) {
			rd->compute_list_set_push_constant(list, p_push, p_push_size);
		}
		rd->compute_list_dispatch(list, p_groups.x, p_groups.y, 1);
		rd->compute_list_end();
		return true;
	}

	bool dispatch_indirect(uint32_t p_pass, RID p_indirect_buffer, std::initializer_list<RD::Uniform> p_uniforms,
			const void *p_push = nullptr, uint32_t p_push_size = 0, RID p_cache_set = RID()) const {
		RD *rd = RD::get_singleton();
		if (pipelines[p_pass].is_null() || p_indirect_buffer.is_null()) {
			return false;
		}
		LocalVector<RD::Uniform> uniforms;
		for (const RD::Uniform &uniform : p_uniforms) {
			uniforms.push_back(uniform);
		}
		RID set = UniformSetCacheRD::get_singleton()->get_cache_vec(shaders[p_pass], 0, uniforms);
		if (set.is_null()) {
			return false;
		}
		const RD::ComputeListID list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, pipelines[p_pass]);
		rd->compute_list_bind_uniform_set(list, set, 0);
		if (p_cache_set.is_valid()) {
			rd->compute_list_bind_uniform_set(list, p_cache_set, 1);
		}
		if (p_push_size > 0) {
			rd->compute_list_set_push_constant(list, p_push, p_push_size);
		}
		rd->compute_list_dispatch_indirect(list, p_indirect_buffer, 0);
		rd->compute_list_end();
		return true;
	}
};

bool RadianceGI::is_enabled() {
	return GLOBAL_GET("rendering/hybrid_deferred/radiance_gi/enabled");
}

int RadianceGI::quality() {
	return CLAMP(int(GLOBAL_GET("rendering/hybrid_deferred/radiance_gi/quality")), 0, 2);
}

bool RadianceGI::is_half_resolution() {
	return bool(GLOBAL_GET("rendering/hybrid_deferred/radiance_gi/half_resolution"));
}

float RadianceGI::max_trace_distance() {
	return CLAMP(float(GLOBAL_GET("rendering/hybrid_deferred/radiance_gi/max_trace_distance")), 0.5f, 256.0f);
}

float RadianceGI::indirect_energy() {
	return CLAMP(float(GLOBAL_GET("rendering/hybrid_deferred/radiance_gi/indirect_energy")), 0.0f, 4.0f);
}

float RadianceGI::bounce_intensity() {
	return CLAMP(float(GLOBAL_GET("rendering/hybrid_deferred/radiance_gi/bounce_intensity")), 0.0f, 0.95f);
}

void RadianceGI::init(bool p_sky_array) {
	kernels = memnew(Kernels);
	Kernels &k = *kernels;
	const String ms = "\n#define MULTISAMPLED\n";
	const String vr = "\n#define USE_MULTIVIEW\n";
	const String sky = p_sky_array ? "\n#define USE_RADIANCE_OCTMAP_ARRAY\n" : "";
	const String specular = "\n#define MODE_SPECULAR\n";
	k.hiz.initialize(Vector<String>{ "", ms, vr, vr + ms, "\n#define MIP_COUNT 1\n", "\n#define MIP_COUNT 2\n", "\n#define MIP_COUNT 3\n", "\n#define MIP_COUNT 4\n", "\n#define MODE_CAPTURE\n" });
	k.place.initialize(Vector<String>{ "" });
	Vector<String> trace_variants = { "\n#define PROBE_RAY_COUNT 16u\n", "\n#define PROBE_RAY_COUNT 32u\n" };
	Vector<String> integrate_variants = { "\n#define LINEAR_GATHER\n", "", "\n#define RECOVER_RECEIVERS\n" };
	Vector<String> reflect_variants = { "", ms, vr, vr + ms };
	// ShaderRD compiles a whole group at version creation. Never even register
	// ray-query variants on a device without ray queries and buffer addresses.
	if (HybridRTScene::is_supported()) {
		const String rt = "\n#define USE_HARDWARE_RAY_TRACING\n";
		for (int i = 0; i < 2; i++) {
			trace_variants.push_back(trace_variants[i] + rt);
		}
		integrate_variants.push_back(integrate_variants[2] + rt);
		for (int i = 0; i < 4; i++) {
			reflect_variants.push_back(reflect_variants[i] + rt);
		}
	}
	k.trace.initialize(trace_variants, sky + "\n#define PROBE_BATCHES " + itos(HybridBuffers::PROBE_BATCHES) + "\n");
	k.filter.initialize(Vector<String>{ "" });
	k.integrate.initialize(integrate_variants, sky);
	k.classify.initialize(Vector<String>{ "", "\n#define COMPOSE_GLOSSY\n" });
	k.reflect.initialize(reflect_variants, sky);
	k.temporal.initialize(Vector<String>{ "", specular });
	k.atrous.initialize(Vector<String>{ "", specular });
	const Kernels::Pass first_pass[] = { Kernels::HIZ_BASE, Kernels::PLACE, Kernels::TRACE_16, Kernels::FILTER, Kernels::INTEGRATE_LINEAR,
		Kernels::CLASSIFY, Kernels::REFLECT, Kernels::TEMPORAL_DIFFUSE, Kernels::ATROUS_DIFFUSE };
	for (uint32_t i = 0; i < 9; ++i) {
		k.versions[i] = k.programs[i]->version_create();
		for (int variant = 0; variant < k.programs[i]->get_variant_count(); ++variant) {
			const uint32_t slot = first_pass[i] + variant;
			k.shaders[slot] = k.programs[i]->version_get_shader(k.versions[i], variant);
			if (k.shaders[slot].is_valid()) {
				k.pipelines[slot] = RD::get_singleton()->compute_pipeline_create(k.shaders[slot]);
			}
		}
	}
}

void RadianceGI::free() {
	if (!kernels) {
		return;
	}
	for (RID pipeline : kernels->pipelines) {
		if (pipeline.is_valid()) {
			RD::get_singleton()->free_rid(pipeline);
		}
	}
	for (uint32_t i = 0; i < 9; ++i) {
		kernels->programs[i]->version_free(kernels->versions[i]);
	}
	memdelete(kernels);
	kernels = nullptr;
}

static RD::Uniform texture(uint32_t p_binding, RID p_rid) {
	return RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, p_binding, p_rid);
}

static RD::Uniform image(uint32_t p_binding, RID p_rid) {
	return RD::Uniform(RD::UNIFORM_TYPE_IMAGE, p_binding, p_rid);
}

bool RadianceGI::render(HybridBuffers &p_buffers, const RenderDataRD &p_data, uint32_t p_eye, RID p_depth, RID p_normal_roughness) {
	RadianceCache *cache = p_buffers.get_world_cache();
	const Size2i size = p_data.render_buffers->get_internal_size();
	// Keep at least a 320x180 signal when an upscaler has already reduced the internal size.
	const bool half_res = is_half_resolution() && size.x >= 640 && size.y >= 360;
	if (!kernels || !is_enabled() || p_normal_roughness.is_null() || !cache || cache->get_radiance().is_null() || !p_buffers.allocate_radiance(p_eye, half_res)) {
		return false;
	}
	HybridBuffers::View &eye = p_buffers.views[p_eye];
	const HybridBuffers::History &previous = eye.history[eye.read_index];
	const HybridBuffers::History &current = eye.history[eye.read_index ^ 1];
	const Size2i tiles = (size + Size2i(7, 7)) / 8;
	const Size2i signal_groups = (eye.signal_size + Size2i(7, 7)) / 8;
	const bool multiview = p_data.render_buffers->get_view_count() > 1;
	const RenderSceneDataRD &scene = *p_data.scene_data;
	const Projection projection = multiview ? scene.get_view_projection(p_eye) : scene.get_cam_projection();
	const Projection &unjittered = multiview ? scene.view_projection[p_eye] : scene.cam_projection;
	const Transform3D &camera = scene.cam_transform;
	const Vector3 offset = multiview ? scene.view_eye_offset[p_eye] : Vector3();
	// RenderingDevice uses an empty region to mean the full framebuffer. Compute passes need the explicit extent.
	const Rect2i region = p_data.render_region == Rect2i() ? Rect2i(Point2i(), size) : p_data.render_region;
	const uint64_t frame = Engine::get_singleton()->get_frames_drawn();
	const float exposure = cache->get_frame().exposure_normalization;
	const float max_distance = max_trace_distance();
	bool same_projection = true;
	for (uint32_t column = 0; column < 4; ++column) {
		same_projection = same_projection && eye.previous_unjittered.columns[column].is_equal_approx(unjittered.columns[column]);
	}
	// The culler aliases the previous camera to the current one on a temporal reset.
	const auto *current_camera = p_data.camera_data;
	const auto *previous_camera = p_data.prev_camera_data;
	const bool same_camera = current_camera && previous_camera && current_camera != previous_camera &&
			current_camera->camera == previous_camera->camera && current_camera->scenario == previous_camera->scenario &&
			current_camera->view_count == previous_camera->view_count && current_camera->temporal_history_version == previous_camera->temporal_history_version;
	const HybridRTScene &rt_scene = cache->get_rt_scene();
	const bool hwrt = rt_scene.is_valid();
	const bool history_valid = same_camera && eye.history_valid && eye.previous_hwrt == hwrt && cache->accepts_history_from(eye.last_frame) &&
			eye.last_frame + 1 == frame && eye.previous_region == region && same_projection &&
			camera.origin.distance_to(eye.previous_camera.origin) < MIN(max_distance * 0.25f, 3.0f) && camera.basis.get_column(2).dot(eye.previous_camera.basis.get_column(2)) > 0.85f &&
			camera.basis.get_column(1).dot(eye.previous_camera.basis.get_column(1)) > 0.85f;
	HybridGPU::RadianceGIUniforms uniforms = {};
	MaterialStorage::store_camera(projection, uniforms.projection);
	MaterialStorage::store_camera(projection.inverse(), uniforms.inverse_projection);
	MaterialStorage::store_camera(Projection(camera), uniforms.inverse_view);
	const Projection previous_vp = get_view_projection(eye.previous_projection, eye.previous_camera, camera.origin);
	MaterialStorage::store_camera(previous_vp, uniforms.previous_view_projection);
	MaterialStorage::store_camera(eye.previous_projection.inverse(), uniforms.previous_inverse_projection);
	uniforms.region[0] = region.position.x;
	uniforms.region[1] = region.position.y;
	uniforms.region[2] = region.size.x;
	uniforms.region[3] = region.size.y;
	uniforms.jitter[0] = scene.taa_jitter.x;
	uniforms.jitter[1] = scene.taa_jitter.y;
	uniforms.jitter[2] = eye.previous_jitter.x;
	uniforms.jitter[3] = eye.previous_jitter.y;
	uniforms.settings[0] = max_distance;
	uniforms.settings[1] = eye.previous_exposure;
	uniforms.settings[2] = history_valid && exposure != eye.previous_exposure ? exposure / eye.previous_exposure : 1.0f;
	uniforms.settings[3] = float(eye.signal_scale);
	uniforms.state[0] = p_buffers.get_metadata_count();
	uniforms.state[1] = history_valid;
	uniforms.state[2] = uint32_t(frame);
	uniforms.state[3] = 1u << p_data.render_buffers->get_texture_samples();
	uniforms.eye_offset[0] = offset.x;
	uniforms.eye_offset[1] = offset.y;
	uniforms.eye_offset[2] = offset.z;
	if (region.size.x <= 0 || region.size.y <= 0 || RD::get_singleton()->buffer_update(eye.frame_uniforms, 0, sizeof(uniforms), &uniforms) != OK) {
		return false;
	}
	const auto mrt = [&](HybridBuffers::Attachment p_attachment) { return p_buffers.get_mrt(p_attachment); };
	const uint32_t source_variant = (multiview ? 2 : 0) + (uniforms.state[3] > 1);
	const uint32_t source_push[] = { 0, p_eye };
	const RD::Uniform ubo(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, eye.frame_uniforms);
	Kernels &k = *kernels;
	RSG::viewport->capture_pass_timestamp("Hybrid GI Hi-Z");
	LocalVector<RD::Uniform> base_uniforms = { ubo, texture(1, p_depth), texture(2, mrt(HybridBuffers::NORMALS)), texture(3, mrt(HybridBuffers::SURFACE)), texture(4, mrt(HybridBuffers::INDEX_EMISSION)),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6, p_buffers.get_metadata_buffer()), image(7, eye.hiz_mips[0]), image(8, current.geometry), texture(10, p_normal_roughness) };
	if (source_variant != 0) {
		base_uniforms.push_back(texture(5, mrt(HybridBuffers::VELOCITY)));
		base_uniforms.push_back(image(9, eye.motion));
	}
	if (!k.dispatch(Kernels::HIZ_BASE + source_variant, tiles, base_uniforms, source_push, sizeof(source_push))) {
		return false;
	}
	// Each group owns 8x8 cells of the first output, plus any trailing
	// partial group. Bind exactly the written mip views, including the tail.
	for (uint32_t level = 1; level < eye.hiz_mips.size(); level += 4) {
		const uint32_t levels = MIN(4u, uint32_t(eye.hiz_mips.size()) - level);
		const Size2i groups(MAX(1, size.x >> (level + 3)), MAX(1, size.y >> (level + 3)));
		LocalVector<RD::Uniform> mip_uniforms = { texture(0, eye.hiz_mips[level - 1]) };
		for (uint32_t i = 0; i < levels; ++i) {
			mip_uniforms.push_back(image(1 + i, eye.hiz_mips[level + i]));
		}
		if (!k.dispatch(Kernels::HIZ_MIP_1 + levels - 1, groups, mip_uniforms)) {
			return false;
		}
	}
	const RD::Uniform depth = texture(1, eye.hiz);
	const RD::Uniform geometry = texture(2, current.geometry);
	const RID motion = source_variant == 0 ? mrt(HybridBuffers::VELOCITY) : eye.motion;
	const RD::Uniform velocity = texture(3, motion);
	const RD::Uniform previous_geometry = texture(4, previous.geometry);
	const RD::Uniform previous_radiance = texture(5, previous.radiance);
	const auto storage = [](uint32_t p_binding, RID p_rid) { return RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, p_binding, p_rid); };
	RD::Uniform sky(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 4, cache->get_sky_sampler());
	sky.append_id(cache->get_sky_texture());
	LocalVector<RD::Uniform> cache_uniforms = { RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, cache->get_frame_buffer()),
		texture(1, cache->get_surface()), texture(2, cache->get_occupancy()), texture(3, cache->get_radiance()), sky };
	if (hwrt) {
		cache_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_ACCELERATION_STRUCTURE, 5, rt_scene.get_tlas()));
		cache_uniforms.push_back(storage(6, rt_scene.get_instance_data_buffer()));
	}
	const auto cache_set = [&](uint32_t p_pass) {
		return UniformSetCacheRD::get_singleton()->get_cache_vec(k.shaders[p_pass], 1, cache_uniforms);
	};
	const uint32_t zero_indirect[4] = { 0, 1, 1, 0 };
	if (RD::get_singleton()->buffer_update(eye.probe_indirect, 0, sizeof(zero_indirect), zero_indirect) != OK ||
			RD::get_singleton()->buffer_update(eye.reflection_indirect, 0, sizeof(zero_indirect), zero_indirect) != OK) {
		return false;
	}
	// The filter stages both layers of an 8x4 block and its one-site halo.
	const Size2i probe_groups((eye.probe_tiles.x + 7) / 8, (eye.probe_tiles.y + 3) / 4);
	const uint32_t level = quality();
	// Low and Medium share the ray budget; Medium retains the spline gather.
	const uint32_t trace_pass = (hwrt ? Kernels::TRACE_RT_16 : Kernels::TRACE_16) + (level == 2);
	const uint32_t reflection_pass = (hwrt ? Kernels::REFLECT_RT : Kernels::REFLECT) + source_variant;
	const uint32_t recover_pass = hwrt ? Kernels::RECOVER_RT : Kernels::RECOVER;
	const RID trace_set = cache_set(trace_pass);
	const RID reflection_set = cache_set(reflection_pass);
	RSG::viewport->capture_pass_timestamp("Hybrid GI Probe Place+Trace");
	if (trace_set.is_null() || reflection_set.is_null() ||
			!k.dispatch(Kernels::PLACE, eye.probe_tiles, { ubo, texture(1, current.geometry), image(2, current.placement), storage(3, eye.probe_list), storage(4, eye.probe_indirect) }) ||
			!k.dispatch_indirect(trace_pass, eye.probe_indirect, { ubo, depth, geometry, velocity, previous_geometry, previous_radiance,
					texture(6, current.placement), image(7, current.probe_batches), storage(8, eye.probe_list), texture(9, previous.placement), texture(10, previous.probe_batches),
					texture(11, previous.probe_guide), image(12, current.probe_guide) }, nullptr, 0, trace_set)) {
		return false;
	}
	RSG::viewport->capture_pass_timestamp("Hybrid GI Probe Filter+Integrate");
	const uint32_t integrate_pass = level == 0 ? Kernels::INTEGRATE_LINEAR : Kernels::INTEGRATE_SPLINE;
	const RID receivers = cache_set(recover_pass);
	if (receivers.is_null() || !k.dispatch(Kernels::FILTER, probe_groups, { ubo, texture(1, current.geometry), texture(2, current.placement), texture(3, current.probe_batches), image(4, eye.filtered_probes), texture(5, eye.hiz) }) ||
			!k.dispatch(integrate_pass, signal_groups, { ubo, texture(1, current.geometry), texture(2, current.placement), texture(3, eye.filtered_probes), texture(4, eye.hiz), image(5, eye.raw[0]), image(6, eye.raw[1]) }) ||
			!k.dispatch(recover_pass, signal_groups, { ubo, texture(1, current.geometry), image(5, eye.raw[0]), image(6, eye.raw[1]) }, nullptr, 0, receivers)) {
		return false;
	}
	const int passes = CLAMP(int(GLOBAL_GET("rendering/hybrid_deferred/radiance_gi/denoiser_passes")), 0, 5);
	const RD::Uniform g = texture(1, current.geometry);
	const RD::Uniform m = texture(2, motion);
	const RD::Uniform old_g = texture(3, previous.geometry);
	// Keep the local, premultiplied part of E/pi separate from the visible sky.
	// Transport both with exactly the same receiver weights, before tracing any
	// glossy rays. The glossy history destination is scratch until then.
	RSG::viewport->capture_pass_timestamp("Hybrid GI Denoise Diffuse");
	if (!k.dispatch(Kernels::TEMPORAL_DIFFUSE, signal_groups, { ubo, g, m, old_g, texture(4, eye.raw[0]), texture(5, previous.signal[0]), texture(6, previous.moments[0]), texture(7, eye.raw[1]), image(8, current.signal[0]), image(9, current.moments[0]), texture(10, previous.broad), image(11, current.broad) })) {
		return false;
	}
	RID diffuse = current.signal[0];
	RID broad = current.broad;
	for (int pass = 0; pass < passes; ++pass) {
		const int step = 1 << pass;
		const bool to_raw = (passes - pass) & 1;
		const RID destination = to_raw ? eye.raw[0] : eye.wavelet;
		const RID local = to_raw ? eye.raw[1] : current.signal[1];
		if (!k.dispatch(Kernels::ATROUS_DIFFUSE, signal_groups, { ubo, g, texture(2, diffuse), texture(3, current.moments[0]), image(4, destination), texture(5, broad), image(6, local) }, &step, sizeof(step))) {
			return false;
		}
		diffuse = destination;
		broad = local;
	}
	eye.filtered[0] = diffuse;

	RSG::viewport->capture_pass_timestamp("Hybrid GI Reflections");
	const RD::Uniform active_tiles = storage(10, eye.reflection_tiles);
	if (!k.dispatch(Kernels::CLASSIFY, signal_groups, { ubo, g, texture(2, broad), image(3, eye.reflection), image(4, current.moments[1]), storage(5, eye.reflection_tiles), storage(6, eye.reflection_indirect), texture(7, current.moments[0]) }) ||
			!k.dispatch_indirect(reflection_pass, eye.reflection_indirect,
					{ ubo, depth, geometry, velocity, previous_geometry, previous_radiance, texture(6, mrt(HybridBuffers::NORMALS)), image(7, eye.wavelet), image(8, eye.hit_distance), texture(9, broad), active_tiles },
					multiview ? source_push : nullptr, multiview ? sizeof(source_push) : 0, reflection_set)) {
		return false;
	}
	RSG::viewport->capture_pass_timestamp("Hybrid GI Denoise Specular");
	if (!k.dispatch_indirect(Kernels::TEMPORAL_SPECULAR, eye.reflection_indirect, { ubo, g, m, old_g, texture(4, eye.wavelet), texture(5, previous.signal[1]), texture(6, previous.moments[1]), texture(7, eye.hit_distance), image(8, current.signal[1]), image(9, current.moments[1]), active_tiles })) {
		return false;
	}
	// Keep the glossy history unblended; apply roughness once after filtering.
	RID specular = current.signal[1];
	for (int pass = 0; pass < passes; ++pass) {
		const int step = 1 << pass;
		const RID destination = ((passes - pass) & 1) ? eye.wavelet : eye.reflection;
		if (!k.dispatch_indirect(Kernels::ATROUS_SPECULAR, eye.reflection_indirect, { ubo, g, texture(2, specular), texture(3, current.moments[1]), image(4, destination), active_tiles }, &step, sizeof(step))) {
			return false;
		}
		specular = destination;
	}
	if (!k.dispatch_indirect(Kernels::COMPOSE_REFLECTIONS, eye.reflection_indirect, { ubo, g, texture(2, broad), image(3, eye.reflection), texture(4, specular), texture(5, current.moments[1]), active_tiles })) {
		return false;
	}
	eye.filtered[1] = eye.reflection;
	eye.last_frame = frame;
	eye.previous_camera = camera;
	eye.previous_projection = projection;
	eye.previous_unjittered = unjittered;
	eye.previous_region = region;
	eye.previous_jitter = scene.taa_jitter;
	eye.previous_exposure = exposure;
	eye.previous_hwrt = hwrt;
	return true;
}

bool RadianceGI::capture(HybridBuffers &p_buffers, uint32_t p_eye) {
	const HybridBuffers::View &eye = p_buffers.views[p_eye];
	const Size2i tiles = (p_buffers.buffers->get_internal_size() + Size2i(7, 7)) / 8;
	return kernels->dispatch(Kernels::CAPTURE, tiles, { RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, eye.frame_uniforms), texture(1, p_buffers.get_msaa_radiance()), texture(2, eye.motion), image(3, eye.history[eye.read_index ^ 1].radiance) });
}

} // namespace RendererRD
