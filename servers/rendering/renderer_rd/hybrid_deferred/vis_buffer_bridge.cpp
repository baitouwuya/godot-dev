/**************************************************************************/
/*  vis_buffer_bridge.cpp                                                 */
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

#include "vis_buffer_bridge.h"

#include "hybrid_buffers.h"

#include "servers/rendering/renderer_rd/framebuffer_cache_rd.h"
#include "servers/rendering/renderer_rd/pipeline_cache_rd.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/vis_bin.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/vis_raster.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/vis_shade.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

namespace RendererRD {

struct VisBufferBridge::Pipelines {
	VisRasterShaderRD raster;
	VisBinShaderRD bin;
	VisShadeShaderRD shade;
	RID raster_version;
	RID bin_version;
	RID shade_version;
	RID raster_shaders[2];
	PipelineCacheRD raster_cache[2][RD::POLYGON_CULL_MAX];
	RID shaders[STAGES];
	RID compute[STAGES];
	bool indexed = false;
	bool zero_base_vertex = false;

	Pipelines() {
		RD *rd = RD::get_singleton();
		// Metal exposes primitive_id directly. Vulkan enables geometryShader
		// conditionally and RD has no such feature query. Keep the portable
		// vertex-ID variant free of the SPIR-V Geometry capability.
		indexed = rd->get_device_api_name() == "Metal";
		// D3D12 lowers gl_VertexIndex to 0-based SV_VertexID (first_vertex_and_base_instance_mode = ZERO).
		zero_base_vertex = rd->get_device_api_name() == "D3D12";
		String defines;
#ifdef REAL_T_IS_DOUBLE
		defines = "\n#define USE_DOUBLE_PRECISION\n";
#endif
		const Vector<uint64_t> dynamic = { ShaderRD::DynamicBuffer::encode(0, 2) };
		Vector<String> variants = { zero_base_vertex ? "\n#define PULL_CORNERS\n#define ZERO_BASE_VERTEX\n" : "\n#define PULL_CORNERS\n" };
		if (indexed) {
			variants.push_back("");
		}
		raster.initialize(variants, defines, {}, dynamic);
		shade.initialize(Vector<String>{ "" }, defines, {}, dynamic);
		bin.initialize(Vector<String>{ "", "\n#define PREFIX\n", "\n#define SCATTER\n" });
		raster_version = raster.version_create();
		bin_version = bin.version_create();
		shade_version = shade.version_create();
		RD::PipelineDepthStencilState depth_state;
		depth_state.enable_depth_test = true;
		depth_state.enable_depth_write = true;
		depth_state.depth_compare_operator = RD::COMPARE_OP_GREATER;
		for (int i = 0; i < variants.size(); ++i) {
			raster_shaders[i] = raster.version_get_shader(raster_version, i);
			if (raster_shaders[i].is_null()) {
				return;
			}
			for (uint32_t mode = 0; mode < RD::POLYGON_CULL_MAX; ++mode) {
				RD::PipelineRasterizationState state;
				state.cull_mode = RD::PolygonCullMode(mode);
				raster_cache[i][mode].setup(raster_shaders[i], RD::RENDER_PRIMITIVE_TRIANGLES, state, {}, depth_state, RD::PipelineColorBlendState::create_disabled(1));
			}
		}
		for (uint32_t i = 0; i < STAGES; ++i) {
			shaders[i] = i == SHADE ? shade.version_get_shader(shade_version, 0) : bin.version_get_shader(bin_version, i);
			if (shaders[i].is_valid()) {
				compute[i] = rd->compute_pipeline_create(shaders[i]);
			}
		}
	}

	~Pipelines() {
		for (auto &variant : raster_cache) {
			for (PipelineCacheRD &cache : variant) {
				cache.clear();
			}
		}
		for (RID id : compute) {
			if (id.is_valid()) {
				RD::get_singleton()->free_rid(id);
			}
		}
		raster.version_free(raster_version);
		bin.version_free(bin_version);
		shade.version_free(shade_version);
	}
};

VisBufferBridge::~VisBufferBridge() {
	if (pipelines) {
		memdelete(pipelines);
	}
}

VisBufferBridge::Buffer::~Buffer() {
	if (rid.is_valid()) {
		RD::get_singleton()->free_rid(rid);
	}
}

bool VisBufferBridge::Buffer::reserve(uint32_t p_bytes, bool p_indirect) {
	if (bytes >= p_bytes) {
		return true;
	}
	RD *rd = RD::get_singleton();
	const RID replacement = rd->storage_buffer_create(p_bytes, {}, p_indirect ? RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT : 0);
	if (replacement.is_null()) {
		return false;
	}
	if (rid.is_valid()) {
		rd->free_rid(rid);
	}
	rid = replacement;
	bytes = p_bytes;
	return true;
}

bool VisBufferBridge::begin(const RenderDataRD &p_data, const HybridBuffers &p_buffers, uint32_t p_elements) {
	RenderSceneBuffersRD &rb = *p_data.render_buffers.ptr();
	if (!supported || !rb.get_can_be_storage() || p_buffers.uses_direct_subpass() || rb.get_view_count() != 1 || rb.get_msaa_3d() != RSE::VIEWPORT_MSAA_DISABLED) {
		return false;
	}
	const Size2i size = rb.get_internal_size();
	region = p_data.render_region == Rect2i() ? Rect2i(Point2i(), size) : p_data.render_region;
	if (size.x > 65536 || size.y > 65536 || uint64_t(region.size.x) * region.size.y > UINT32_MAX / 8) {
		return false;
	}
	RD *rd = RD::get_singleton();
	// Includes external velocity overrides, which need not have storage usage.
	for (uint32_t i = 0; i < HybridBuffers::MRT_COUNT; ++i) {
		const auto format = rd->texture_get_format(p_buffers.get_mrt(HybridBuffers::Attachment(i)));
		if (format.format != HybridBuffers::FORMATS[i] || !(format.usage_bits & RD::TEXTURE_USAGE_STORAGE_BIT) ||
				format.texture_type != RD::TEXTURE_TYPE_2D || format.samples != RD::TEXTURE_SAMPLES_1) {
			return false;
		}
	}
	if (!pipelines) {
		pipelines = memnew(Pipelines);
	}
	for (RID id : pipelines->compute) {
		if (id.is_null()) {
			return false;
		}
	}

	depth = HybridBuffers::get_sampled_depth(rb);
	if (depth.is_null()) {
		return false;
	}
	const RD::DataFormat depth_format = rd->texture_get_format(depth).format;
	if (depth_format != RD::DATA_FORMAT_D32_SFLOAT && depth_format != RD::DATA_FORMAT_D32_SFLOAT_S8_UINT) {
		return false;
	}
	const StringName name = SNAME("visibility");
	visibility = rb.has_texture(RB_SCOPE_HYBRID_DEFERRED, name) ? rb.get_texture(RB_SCOPE_HYBRID_DEFERRED, name) :
			rb.create_texture(RB_SCOPE_HYBRID_DEFERRED, name, RD::DATA_FORMAT_R32_UINT, HybridBuffers::MRT_USAGE);
	if (visibility.is_null()) {
		return false;
	}
	framebuffer = FramebufferCacheRD::get_singleton()->get_cache(visibility, depth);
	draws.clear();
	pages.clear();
	materials.clear();
	texture_sets.clear();
	material_bins.clear();
	routed.resize_uninitialized(p_elements);
	memset(routed.ptr(), 0, p_elements);
	return framebuffer.is_valid();
}

void VisBufferBridge::add(const MeshletCulling &p_meshlets, uint32_t p_owner, uint32_t p_repeat, void *p_surface, const MaterialStorage::MaterialData &p_material, const MaterialStorage::Samplers &p_samplers, RD::PolygonCullMode p_cull, bool p_flip_back) {
	const uint32_t slot = p_meshlets.get_slot(p_owner);
	const uint32_t page_count = (p_meshlets.get_index_count(slot) / 3 + 65535u) >> 16;
	if (page_count > (32767u - pages.size()) / p_repeat) {
		return;
	}

	const RID rid = p_material.get_material_rid();
	const uint32_t *cached = material_bins.getptr(rid);
	uint32_t bin = cached ? *cached : UINT32_MAX;
	VisMaterial card = {};
	RID textures;
	if (!cached) {
		textures = card.prepare(p_material, p_samplers, pipelines->shaders[SHADE]);
		if (textures.is_null()) {
			material_bins.insert(rid, UINT32_MAX);
			return;
		}
	} else if (bin == UINT32_MAX) {
		return;
	}
	MeshStorage *storage = MeshStorage::get_singleton();
	const MeshStorage::VisSurface surface = storage->mesh_surface_get_or_build_visibility(p_surface);
	const bool normal_map = (cached ? materials[bin] : card).flags & VisMaterial::NORMAL_MAP;
	if (surface.position == UINT32_MAX || (normal_map && !surface.has_tangent_frame())) {
		return;
	}
	RID vertex_array;
	RD::VertexFormatID format = RD::INVALID_ID;
	if (pipelines->indexed) {
		storage->mesh_surface_get_vertex_arrays_and_format(p_surface, RSE::ARRAY_FORMAT_VERTEX, false, false, vertex_array, format);
		if (vertex_array.is_null()) {
			return;
		}
	}
	const RD::FramebufferFormatID fb_format = RD::get_singleton()->framebuffer_get_format(framebuffer);
	const RID pulled = pipelines->raster_cache[0][p_cull].get_render_pipeline(RD::INVALID_ID, fb_format);
	const RID indexed = pipelines->indexed ? pipelines->raster_cache[1][p_cull].get_render_pipeline(format, fb_format) : RID();
	if (pulled.is_null() || (pipelines->indexed && indexed.is_null())) {
		return;
	}
	if (!cached) {
		bin = materials.size();
		material_bins.insert(rid, bin);
		materials.push_back(card);
		texture_sets.push_back(textures);
	}
	// Commit an entire repeat run together. Slot indices are dense, whereas
	// owner indices retain every forward-only hole in the sorted opaque list.
	for (uint32_t r = 0; r < p_repeat; ++r) {
		const uint32_t owner = p_owner + r;
		const RasterPush push = { owner, (pages.size() + 1u) << 16, uint32_t(p_flip_back), UINT32_MAX };
		draws.push_back({ { pulled, indexed }, vertex_array, slot + r, push });
		for (uint32_t j = 0; j < page_count; ++j) {
			pages.push_back({ owner, bin, p_meshlets.get_first_index(slot + r) + j * 3u * 65536u, 0, surface });
		}
		routed[owner] = 1;
	}
}

bool VisBufferBridge::prepare(const MeshletCulling &p_meshlets, const HybridBuffers &p_buffers, RID p_scene, RID p_instances, RID p_normal_roughness, RID p_best_fit, RID p_nearest) {
	if (draws.is_empty()) {
		return false;
	}
	late_depth_framebuffer = RID();
	if (p_meshlets.uses_history() && draws.size() < p_meshlets.get_slot_count()) {
		late_depth_framebuffer = FramebufferCacheRD::get_singleton()->get_cache(p_normal_roughness, visibility, depth);
		if (late_depth_framebuffer.is_null()) {
			return false;
		}
	}
	const uint32_t page_bytes = pages.size() * sizeof(Page);
	const uint32_t material_bytes = materials.size() * sizeof(VisMaterial);
	const uint32_t bins = materials.size();
	const uint32_t command_bytes = pipelines->zero_base_vertex ? p_meshlets.get_slot_count() * 2 * sizeof(MeshletCulling::Draw) : 0;
	RD *rd = RD::get_singleton();
	if (!page_buffer.reserve(page_bytes) || !material_buffer.reserve(material_bytes) || !bin_buffer.reserve(bins * 16) ||
			!dispatch_buffer.reserve(bins * 16, true) || !pixel_buffer.reserve(region.size.x * region.size.y * 8u) ||
			(command_bytes && !command_copy.reserve(command_bytes)) ||
			rd->buffer_update(page_buffer.rid, 0, page_bytes, pages.ptr()) != OK ||
			rd->buffer_update(material_buffer.rid, 0, material_bytes, materials.ptr()) != OK ||
			rd->buffer_clear(bin_buffer.rid, 0, bins * 16) != OK) {
		return false;
	}

	// Resolve every dependency before the first hardware draw can be skipped.
	UniformSetCacheRD *cache = UniformSetCacheRD::get_singleton();
	const RID *shaders = pipelines->shaders;
	LocalVector<RD::Uniform> scan = {
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, bin_buffer.rid),
		RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 1, visibility),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, page_buffer.rid),
		RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 4, p_normal_roughness),
	};
	sets[COUNT] = cache->get_cache_vec(shaders[COUNT], 0, scan);
	sets[PREFIX] = cache->get_cache(shaders[PREFIX], 0, scan[0], RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, dispatch_buffer.rid));
	scan[3] = RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, pixel_buffer.rid);
	sets[SCATTER] = cache->get_cache_vec(shaders[SCATTER], 0, scan);

	LocalVector<RD::Uniform> geometry = {
		RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, p_scene),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC, 2, p_instances),
	};
	if (pipelines->indexed) {
		raster_sets[1] = cache->get_cache_vec(pipelines->raster_shaders[1], 0, geometry);
	}
	geometry.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, page_buffer.rid));
	geometry.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, p_meshlets.get_index_buffer()));
	geometry.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 5, MeshStorage::get_singleton()->get_visibility_buffer()));
	if (pipelines->zero_base_vertex) {
		geometry.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6, command_copy.rid));
	}
	raster_sets[0] = cache->get_cache_vec(pipelines->raster_shaders[0], 0, geometry);
	if (pipelines->zero_base_vertex) {
		geometry.remove_at(geometry.size() - 1);
	}
	geometry.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6, material_buffer.rid));
	geometry.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 7, bin_buffer.rid));
	geometry.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 8, pixel_buffer.rid));
	for (uint32_t i = 0; i < HybridBuffers::MRT_COUNT; ++i) {
		geometry.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 9 + i, p_buffers.get_mrt(HybridBuffers::Attachment(i))));
	}
	geometry.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 14, p_normal_roughness));
	geometry.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 15, p_best_fit));
	geometry.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 16, p_nearest));
	sets[SHADE] = cache->get_cache_vec(shaders[SHADE], 0, geometry);
	for (RID set : sets) {
		if (set.is_null()) {
			return false;
		}
	}
	return raster_sets[0].is_valid() && (!pipelines->indexed || raster_sets[1].is_valid());
}

void VisBufferBridge::raster(const MeshletCulling &p_meshlets, bool p_late, RD::DrawFlags p_flags) const {
	RD *rd = RD::get_singleton();
	if (pipelines->zero_base_vertex && p_late) {
		// Copy indirect commands so the vertex shader can read GPU-written late first_index without aliasing the indirect buffer state.
		rd->buffer_copy(p_meshlets.get_command_buffer(), command_copy.rid, 0, 0, p_meshlets.get_slot_count() * 2 * sizeof(MeshletCulling::Draw));
	}
	// PrimitiveID restarts at zero on the late draw. Pull its absolute
	// firstVertex even on Metal so page IDs address the appended triangles.
	const bool indexed = pipelines->indexed && !p_late;
	const RD::DrawListID raster = rd->draw_list_begin(framebuffer, p_flags, { Color(0, 0, 0, 0) }, 0, 0, region);
	rd->draw_list_bind_uniform_set(raster, raster_sets[indexed], 0);
	if (indexed) {
		rd->draw_list_bind_index_array(raster, p_meshlets.get_index_array());
	}
	RID previous_pipeline;
	RID previous_vertices;
	for (const Draw &draw : draws) {
		if (previous_pipeline != draw.pipeline[indexed]) {
			rd->draw_list_bind_render_pipeline(raster, draw.pipeline[indexed]);
			previous_pipeline = draw.pipeline[indexed];
		}
		if (indexed && previous_vertices != draw.vertex_array) {
			rd->draw_list_bind_vertex_array(raster, draw.vertex_array);
			previous_vertices = draw.vertex_array;
		}
		RasterPush push = draw.push;
		if (pipelines->zero_base_vertex && p_late) {
			push.command_word = (2u * draw.slot + 1u) * (sizeof(MeshletCulling::Draw) / sizeof(uint32_t)) + 2u;
		}
		rd->draw_list_set_push_constant(raster, &push, sizeof(RasterPush));
		p_meshlets.draw(raster, draw.slot, p_late, indexed);
	}
	rd->draw_list_end();
}

void VisBufferBridge::shade(bool p_limit_roughness) const {
	RD *rd = RD::get_singleton();
	// Separate lists transition bins from read/write to read and dispatch
	// arguments from storage to indirect without aliasing a tracker.
	const uint32_t prefix[] = { materials.size(), uint32_t(rd->limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_X)) };
	struct BinPush {
		Rect2i viewport;
		uint32_t clear_background;
	} scan = { region, uint32_t(!has_hardware_depth()) };
	static_assert(sizeof(BinPush) == 20);
	struct ShadePush {
		Rect2i viewport;
		uint32_t bin;
		uint32_t limit_roughness;
	} shade = { region, 0, uint32_t(p_limit_roughness) };
	static_assert(sizeof(ShadePush) == 24);
	for (uint32_t stage = 0; stage < STAGES; ++stage) {
		const RD::ComputeListID list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, pipelines->compute[stage]);
		rd->compute_list_bind_uniform_set(list, sets[stage], 0);
		if (stage == PREFIX) {
			rd->compute_list_set_push_constant(list, prefix, sizeof(prefix));
			rd->compute_list_dispatch(list, 1, 1, 1);
		} else if (stage == SHADE) {
			for (uint32_t i = 0; i < materials.size(); ++i) {
				shade.bin = i;
				rd->compute_list_bind_uniform_set(list, texture_sets[i], 1);
				rd->compute_list_set_push_constant(list, &shade, sizeof(shade));
				rd->compute_list_dispatch_indirect(list, dispatch_buffer.rid, i * 16);
			}
		} else {
			rd->compute_list_set_push_constant(list, &scan, stage == COUNT ? sizeof(scan) : sizeof(region));
			rd->compute_list_dispatch(list, (region.size.x + 7) / 8, (region.size.y + 7) / 8, 1);
		}
		rd->compute_list_end();
	}
}

} // namespace RendererRD
