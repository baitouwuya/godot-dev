/**************************************************************************/
/*  meshlet_culling.h                                                     */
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

#pragma once

#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"

class RenderDataRD;

namespace RendererRD {

class HybridBuffers;

// One scratch arena for the clustered renderer. Only the depth pyramid is viewport history.
class MeshletCulling {
public:
	// std430 scalar stride, also D3D12_DRAW_INDEXED_ARGUMENTS and Metal's indexed draw ABI.
	struct Draw {
		uint32_t index_count;
		uint32_t instance_count;
		uint32_t first_index;
		int32_t vertex_offset;
		uint32_t first_instance;
	};
	static_assert(sizeof(Draw) == 20 && alignof(Draw) == 4);
	static_assert(offsetof(Draw, index_count) == 0 && offsetof(Draw, instance_count) == 4 && offsetof(Draw, first_index) == 8);
	static_assert(offsetof(Draw, vertex_offset) == 12 && offsetof(Draw, first_instance) == 16);

	static void get_frustum_planes(const Projection &p_projection, float r_planes[6][4]) {
		// The actual jittered RD projection has clip bounds -w..w, -w..w, 0..w.
		Vector4 rows[4];
		for (int i = 0; i < 4; ++i) {
			rows[i] = Vector4(p_projection[0][i], p_projection[1][i], p_projection[2][i], p_projection[3][i]);
		}
		const Vector4 planes[] = { rows[3] + rows[0], rows[3] - rows[0], rows[3] + rows[1], rows[3] - rows[1], rows[2], rows[3] - rows[2] };
		for (int i = 0; i < 6; ++i) {
			const Vector4 &p = planes[i];
			const real_t length = Vector3(p.x, p.y, p.z).length();
			for (int j = 0; j < 4; ++j) {
				r_planes[i][j] = length > 0 ? p[j] / length : 0;
			}
		}
	}

	// Bound the largest eigenvalue of B^T B by its maximum absolute row sum.
	// This reduces to the longest column for orthogonal axes and also covers shear.
	static real_t sphere_scale(const Basis &p_basis) {
		const Basis gram = p_basis.transposed() * p_basis;
		const Vector3 sums = gram.rows[0].abs() + gram.rows[1].abs() + gram.rows[2].abs();
		return Math::sqrt(sums[sums.max_axis_index()]);
	}

	static float cone_sign(RD::PolygonCullMode p_raster_cull, real_t p_determinant) {
		// Godot fronts are clockwise. meshoptimizer takes the opposite cross product.
		// Undo the winding reversal of the model-view transform *and* use the
		// effective raster mode (which clustered already reverses for mirrors).
		if (p_raster_cull == RD::POLYGON_CULL_DISABLED || p_determinant == 0) {
			return 0.0f;
		}
		return (p_raster_cull == RD::POLYGON_CULL_FRONT) != (p_determinant < 0) ? 1.0f : -1.0f;
	}

private:
	struct Pipelines;
	Pipelines *pipelines = nullptr;

	struct alignas(16) Frame {
		float projection[16];
		float previous_projection[16];
		float planes[6][4];
		float viewport[4];
	} frame;
	static_assert(sizeof(Frame) == 240 && alignof(Frame) == 16);
	static_assert(offsetof(Frame, previous_projection) == 64 && offsetof(Frame, planes) == 128 && offsetof(Frame, viewport) == 224);

	struct alignas(16) Instance {
		float model_view[12];
		float previous_model_view[12];
		float eye_cone[4];
		float scale[4];
	};
	static_assert(sizeof(Instance) == 128 && alignof(Instance) == 16);
	static_assert(offsetof(Instance, previous_model_view) == 48 && offsetof(Instance, eye_cone) == 96 && offsetof(Instance, scale) == 112);

	struct Dispatch {
		uint32_t x = 0;
		uint32_t y = 1;
		uint32_t z = 1;
	};
	static_assert(sizeof(Dispatch) == 12 && alignof(Dispatch) == 4);
	static_assert(offsetof(Dispatch, y) == 4 && offsetof(Dispatch, z) == 8);

	static constexpr uint32_t GROUP_SIZE = 64;
	struct Push {
		uint32_t first_slot;
		uint32_t meshlets;
		uint32_t first_pair;
		uint32_t count;
		uint32_t pending_offset;
		uint32_t batch;
		uint32_t history;
		uint32_t test_depth;
	};
	static_assert(sizeof(Push) == 32 && alignof(Push) == 4);
	static_assert(offsetof(Push, first_slot) == 0 && offsetof(Push, meshlets) == 4 && offsetof(Push, first_pair) == 8);
	static_assert(offsetof(Push, count) == 12 && offsetof(Push, pending_offset) == 16 && offsetof(Push, batch) == 20);
	static_assert(offsetof(Push, history) == 24 && offsetof(Push, test_depth) == 28);

	struct Batch {
		RID descriptors;
		RID source;
		RID sets[2];
		Push push;
	};
	LocalVector<Batch> batches;
	LocalVector<Dispatch> dispatches;
	LocalVector<Instance> instances;
	LocalVector<Draw> draws;
	LocalVector<uint32_t> slots;
	Transform3D view;
	Transform3D previous_view;
	bool history = false;
	bool perspective = false;
	uint32_t pair_limit = 0;
	uint32_t index_count = 0;

	struct Buffer {
		RID rid;
		uint32_t capacity = 0;
	};
	Buffer instance_buffer;
	Buffer command_buffer;
	Buffer pending_buffer;
	Buffer dispatch_buffer;
	Buffer index_buffer;
	RID index_array;
	RID frame_buffer;
	RID frame_sets[2];

	bool reserve(Buffer &r_buffer, uint32_t p_count, uint32_t p_stride);
	void dispatch(bool p_retest, bool p_test_depth);

public:
	~MeshletCulling();
	void begin(const RenderDataRD &p_data, const HybridBuffers &p_buffers, uint32_t p_element_count);
	bool add(uint32_t p_element, const MeshStorage::MeshletBuffers &p_meshlets, const Transform3D &p_transform, const Transform3D &p_previous, RD::PolygonCullMode p_cull);
	bool cull_early(HybridBuffers &p_buffers);
	void cull_remaining(bool p_has_depth) { dispatch(true, p_has_depth); }
	uint32_t get_triangle_count() const { return index_count / 3; }
	uint32_t get_slot_count() const { return instances.size(); }
	RID get_refresh_dispatches() const { return pending_buffer.rid; }
	bool uses_history() const { return history; }
	uint32_t get_slot(uint32_t p_element) const { return slots[p_element]; }
	uint32_t get_first_index(uint32_t p_slot) const { return draws[2 * p_slot].first_index; }
	uint32_t get_index_count(uint32_t p_slot) const {
		return (p_slot + 1 < instances.size() ? get_first_index(p_slot + 1) : index_count) - get_first_index(p_slot);
	}
	RID get_command_buffer() const { return command_buffer.rid; }
	RID get_index_buffer() const { return index_buffer.rid; }
	RID get_index_array() const { return index_array; }
	void draw(RD::DrawListID p_list, uint32_t p_slot, bool p_secondary, bool p_indexed = true) const {
		const uint32_t offset = (2 * p_slot + uint32_t(p_secondary)) * sizeof(Draw);
		// Non-indexed corner pulling consumes the first four words as
		// {vertexCount, instanceCount, firstVertex, firstInstance=0}.
		RD::get_singleton()->draw_list_draw_indirect(p_list, p_indexed, command_buffer.rid, offset, 1, p_indexed ? sizeof(Draw) : 16);
	}
};

} // namespace RendererRD
