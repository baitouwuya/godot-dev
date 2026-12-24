/**************************************************************************/
/*  meshlet_culling.cpp                                                   */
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

#include "meshlet_culling.h"

#include "hybrid_buffers.h"

#include "core/config/engine.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/meshlet_cull.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

namespace RendererRD {

struct MeshletCulling::Pipelines {
	MeshletCullShaderRD shader;
	RID version;
	RID shaders[2];
	RID pipelines[2];

	Pipelines() {
		shader.initialize(Vector<String>{ "", "\n#define RETEST\n" });
		version = shader.version_create();
		for (uint32_t i = 0; i < 2; ++i) {
			shaders[i] = shader.version_get_shader(version, i);
			if (shaders[i].is_valid()) {
				pipelines[i] = RD::get_singleton()->compute_pipeline_create(shaders[i]);
			}
		}
	}

	~Pipelines() {
		for (RID pipeline : pipelines) {
			if (pipeline.is_valid()) {
				RD::get_singleton()->free_rid(pipeline);
			}
		}
		shader.version_free(version);
	}
};

MeshletCulling::~MeshletCulling() {
	for (RID id : { frame_buffer, instance_buffer.rid, command_buffer.rid, dispatch_buffer.rid, pending_buffer.rid, index_buffer.rid }) {
		if (id.is_valid()) {
			RD::get_singleton()->free_rid(id);
		}
	}
	if (pipelines) {
		memdelete(pipelines);
	}
}

void MeshletCulling::begin(const RenderDataRD &p_data, const HybridBuffers &p_buffers, uint32_t p_element_count) {
	batches.clear();
	dispatches.clear();
	instances.clear();
	draws.clear();
	slots.resize_uninitialized(p_element_count);
	for (uint32_t &slot : slots) {
		slot = UINT32_MAX;
	}
	index_count = 0;
	pair_limit = MIN(uint64_t(UINT32_MAX / GROUP_SIZE), RD::get_singleton()->limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_X)) * GROUP_SIZE;

	const RenderSceneDataRD &scene = *p_data.scene_data;
	const HybridBuffers::View &eye = p_buffers.get_view(0);
	const uint64_t now = Engine::get_singleton()->get_frames_drawn();
	const Rect2i region = p_data.render_region == Rect2i() ? Rect2i(Point2i(), p_data.render_buffers->get_internal_size()) : p_data.render_region;
	const Transform3D &camera = scene.cam_transform;
	const Transform3D &previous = scene.prev_cam_transform;
	history = now > 0 && eye.occlusion_frame == now - 1 && eye.occlusion_region == region &&
			HybridBuffers::same_camera(p_data) && scene.cam_projection == scene.prev_cam_projection &&
			camera.origin.distance_to(previous.origin) < 3.0f && camera.basis.get_column(2).dot(previous.basis.get_column(2)) > 0.85f &&
			camera.basis.get_column(1).dot(previous.basis.get_column(1)) > 0.85f;

	view = camera.affine_inverse();
	previous_view = history ? previous.affine_inverse() : view;
	perspective = !scene.cam_orthogonal;
	// Factor each (jittered projection * view * model) at the view-space
	// sphere. Preserve the same projection offsets as the two raster UBOs.
	const Projection projection = scene.get_cam_projection();
	Projection correction;
	correction.set_depth_correction(scene.flip_y);
	correction.add_jitter_offset(scene.prev_taa_jitter);
	MaterialStorage::store_camera(projection, frame.projection);
	MaterialStorage::store_camera(correction * scene.prev_cam_projection, frame.previous_projection);
	frame.viewport[0] = region.position.x;
	frame.viewport[1] = region.position.y;
	frame.viewport[2] = region.size.x;
	frame.viewport[3] = region.size.y;

	get_frustum_planes(projection, frame.planes);
}

bool MeshletCulling::add(uint32_t p_element, const MeshStorage::MeshletBuffers &p_meshlets, const Transform3D &p_transform, const Transform3D &p_previous, RD::PolygonCullMode p_cull) {
	// All RD byte counts and shader indices are 32-bit. Fail before submitting
	// any work if the complete (unfiltered) stream cannot be represented.
	if (p_meshlets.index_count > UINT32_MAX / sizeof(uint32_t) - index_count || instances.size() >= UINT32_MAX / sizeof(Instance)) {
		return false;
	}
	const uint32_t slot = instances.size();
	slots[p_element] = slot;
	const Transform3D model_view = view * p_transform;
	Instance instance = {};
	MaterialStorage::store_transform_transposed_3x4(model_view, instance.model_view);
	const real_t scale = sphere_scale(model_view.basis);
	instance.scale[0] = scale;
	if (history) {
		const Transform3D previous_model_view = previous_view * p_previous;
		MaterialStorage::store_transform_transposed_3x4(previous_model_view, instance.previous_model_view);
		instance.scale[1] = sphere_scale(previous_model_view.basis);
	}
	const real_t det = model_view.basis.determinant();
	if (perspective && p_cull != RD::POLYGON_CULL_DISABLED && Math::abs(det) > CMP_EPSILON * scale * scale * scale) {
		const Vector3 eye = model_view.affine_inverse().origin;
		instance.eye_cone[0] = eye.x;
		instance.eye_cone[1] = eye.y;
		instance.eye_cone[2] = eye.z;
		instance.eye_cone[3] = cone_sign(p_cull, det);
	}
	instances.push_back(instance);
	const Draw empty = { 0, 1, index_count, 0, 0 };
	draws.push_back(empty); // Early, then combined on warm frames.
	draws.push_back(empty); // Late on warm frames, G-buffer on cold frames.
	index_count += p_meshlets.index_count;

	// Adjacent slots sharing a surface/LOD share their bindings and dispatch.
	// Split even a single large surface at the device's indirect X dimension.
	uint32_t first = 0;
	while (first < p_meshlets.meshlet_count) {
		const Batch *last = batches.is_empty() ? nullptr : &batches[batches.size() - 1];
		if (!last || last->descriptors != p_meshlets.descriptors || last->push.count == pair_limit) {
			Batch batch;
			batch.descriptors = p_meshlets.descriptors;
			batch.source = p_meshlets.vertex_indices;
			batch.push = { slot, p_meshlets.meshlet_count, first, 0, 0, batches.size(), uint32_t(history), 0 };
			batches.push_back(batch);
			dispatches.push_back(Dispatch());
		}
		Batch &batch = batches[batches.size() - 1];
		const uint32_t count = MIN(pair_limit - batch.push.count, p_meshlets.meshlet_count - first);
		batch.push.count += count;
		first += count;
	}
	return true;
}

bool MeshletCulling::reserve(Buffer &r_buffer, uint32_t p_count, uint32_t p_stride) {
	if (p_count <= r_buffer.capacity) {
		return true;
	}
	const uint32_t max_count = UINT32_MAX / p_stride;
	ERR_FAIL_COND_V(p_count > max_count, false);
	const uint32_t capacity = p_count + MIN(p_count / 8, max_count - p_count);
	RD *rd = RD::get_singleton();
	RID replacement;
	if (&r_buffer == &index_buffer) {
		replacement = rd->index_buffer_create(capacity, RD::INDEX_BUFFER_FORMAT_UINT32, {}, false, RD::BUFFER_CREATION_AS_STORAGE_BIT);
		ERR_FAIL_COND_V(replacement.is_null(), false);
		// Metal 3 ignores the index binding offset on indirect draws.
		const RID array = rd->index_array_create(replacement, 0, capacity);
		if (array.is_null()) {
			rd->free_rid(replacement);
			return false;
		}
		index_array = array;
	} else {
		const bool indirect = &r_buffer == &command_buffer || &r_buffer == &dispatch_buffer || &r_buffer == &pending_buffer;
		replacement = rd->storage_buffer_create(capacity * p_stride, {}, indirect ? RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT : 0);
		ERR_FAIL_COND_V(replacement.is_null(), false);
	}
	if (r_buffer.rid.is_valid()) {
		rd->free_rid(r_buffer.rid); // Also releases dependent index arrays and uniform sets.
	}
	r_buffer = { replacement, capacity };
	return true;
}

bool MeshletCulling::cull_early(HybridBuffers &p_buffers) {
	const RID pyramid = p_buffers.get_or_create_occlusion_hiz(0);
	if (pyramid.is_null()) {
		return false;
	}
	RD *rd = RD::get_singleton();
	if (!pipelines) {
		pipelines = memnew(Pipelines);
		frame_buffer = rd->uniform_buffer_create(sizeof(Frame));
	}
	// One indirect refresh command per mip, followed by packed groups of
	// {first pair, pending mask low, pending mask high} for each batch.
	const uint32_t refresh_words = 3 * p_buffers.get_view(0).occlusion_mips.size();
	uint32_t pending_words = refresh_words;
	for (Batch &batch : batches) {
		batch.push.pending_offset = pending_words;
		pending_words += 3 * Math::division_round_up(batch.push.count, GROUP_SIZE);
	}
	if (frame_buffer.is_null() || pipelines->pipelines[0].is_null() || pipelines->pipelines[1].is_null() ||
			!reserve(index_buffer, index_count, sizeof(uint32_t)) || !reserve(pending_buffer, pending_words, sizeof(uint32_t)) ||
			!reserve(instance_buffer, instances.size(), sizeof(Instance)) || !reserve(command_buffer, draws.size(), sizeof(Draw)) ||
			!reserve(dispatch_buffer, dispatches.size(), sizeof(Dispatch))) {
		return false;
	}
	if ((history && rd->buffer_clear(pending_buffer.rid, 0, refresh_words * sizeof(uint32_t)) != OK) ||
			rd->buffer_update(frame_buffer, 0, sizeof(Frame), &frame) != OK ||
			rd->buffer_update(instance_buffer.rid, 0, instances.size() * sizeof(Instance), instances.ptr()) != OK ||
			rd->buffer_update(command_buffer.rid, 0, draws.size() * sizeof(Draw), draws.ptr()) != OK ||
			rd->buffer_update(dispatch_buffer.rid, 0, dispatches.size() * sizeof(Dispatch), dispatches.ptr()) != OK) {
		return false;
	}

	// Validate both passes before replacing any traditional depth draws.
	UniformSetCacheRD *cache = UniformSetCacheRD::get_singleton();
	LocalVector<RD::Uniform> uniforms = {
		RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, frame_buffer),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, instance_buffer.rid),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, command_buffer.rid),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, index_buffer.rid),
		RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 4, pyramid),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 5, pending_buffer.rid),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6, dispatch_buffer.rid),
	};
	for (uint32_t pass = 0; pass < 2; ++pass) {
		const RID shader = pipelines->shaders[pass];
		if (pass == 1) {
			uniforms.remove_at(6); // Indirect input cannot also be an SSBO in this list.
		}
		frame_sets[pass] = cache->get_cache_vec(shader, 0, uniforms);
		ERR_FAIL_COND_V(frame_sets[pass].is_null(), false);
		for (Batch &batch : batches) {
			batch.sets[pass] = cache->get_cache(shader, 1,
					RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, batch.descriptors),
					RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, batch.source));
			ERR_FAIL_COND_V(batch.sets[pass].is_null(), false);
		}
	}
	dispatch(false, history);
	return true;
}

void MeshletCulling::dispatch(bool p_retest, bool p_test_depth) {
	RD *rd = RD::get_singleton();
	const RD::ComputeListID list = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(list, pipelines->pipelines[p_retest]);
	rd->compute_list_bind_uniform_set(list, frame_sets[p_retest], 0);
	for (Batch &batch : batches) {
		rd->compute_list_bind_uniform_set(list, batch.sets[p_retest], 1);
		batch.push.test_depth = p_test_depth;
		rd->compute_list_set_push_constant(list, &batch.push, sizeof(Push));
		if (p_retest && history) {
			rd->compute_list_dispatch_indirect(list, dispatch_buffer.rid, batch.push.batch * sizeof(Dispatch));
		} else {
			rd->compute_list_dispatch(list, Math::division_round_up(batch.push.count, GROUP_SIZE), 1, 1);
		}
	}
	rd->compute_list_end();
}

} // namespace RendererRD
