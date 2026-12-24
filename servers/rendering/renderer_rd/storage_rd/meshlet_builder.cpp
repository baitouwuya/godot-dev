/**************************************************************************/
/*  meshlet_builder.cpp                                                   */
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

#include "meshlet_builder.h"

#ifdef MODULE_MESHOPTIMIZER_ENABLED
#include <meshoptimizer.h>
#endif

namespace RendererRD {

void decode_compressed_positions(Span<uint8_t> p_vertices, uint32_t p_vertex_count, const AABB &p_aabb, LocalVector<float> &r_positions) {
	// R16G16B16A16_UNORM: xyz relative to the surface AABB, w is tangent rotation.
	const uint16_t *packed = p_vertices.reinterpret<uint16_t>().ptr();
	r_positions.resize(p_vertex_count * 3);
	for (uint32_t i = 0; i < p_vertex_count; ++i) {
		for (uint32_t axis = 0; axis < 3; ++axis) {
			r_positions[3 * i + axis] = float(p_aabb.position[axis]) + float(p_aabb.size[axis]) * (packed[4 * i + axis] / 65535.0f);
		}
	}
}

#ifdef MODULE_MESHOPTIMIZER_ENABLED
bool MeshletData::build(Span<uint8_t> p_vertices, uint32_t p_vertex_count, const AABB *p_compressed_aabb, Span<uint8_t> p_indices, uint32_t p_index_count) {
	const uint32_t corners = p_index_count ? p_index_count : p_vertex_count;
	constexpr uint32_t stride = 3 * sizeof(float);
	const uint32_t position_bytes = p_compressed_aabb ? 4 * sizeof(uint16_t) : stride;
	const bool index_16 = surface_uses_16_bit_indices(p_vertex_count);
	if (!p_vertex_count || corners % 3 || corners > UINT32_MAX / sizeof(uint32_t) ||
			p_vertices.size() < uint64_t(p_vertex_count) * position_bytes ||
			p_indices.size() < uint64_t(p_index_count) * (index_16 ? sizeof(uint16_t) : sizeof(uint32_t))) {
		return false;
	}

	LocalVector<float> decoded;
	const float *positions = p_vertices.reinterpret<float>().ptr();
	if (p_compressed_aabb) {
		decode_compressed_positions(p_vertices, p_vertex_count, *p_compressed_aabb, decoded);
		positions = decoded.ptr();
	}

	// Reuse the output as scratch for widened or implicit indices until clustering finishes.
	vertex_indices.resize(corners);
	const uint32_t *indices = p_indices.reinterpret<uint32_t>().ptr();
	if (!p_index_count || index_16) {
		const uint16_t *src = p_indices.reinterpret<uint16_t>().ptr();
		for (uint32_t i = 0; i < corners; ++i) {
			vertex_indices[i] = p_index_count ? src[i] : i;
		}
		indices = vertex_indices.ptr();
	}
	// Region updates can supply arbitrary indices. meshoptimizer uses these as array subscripts.
	for (uint32_t i = 0; i < p_index_count; ++i) {
		ERR_FAIL_COND_V(indices[i] >= p_vertex_count, false);
	}

	LocalVector<meshopt_Meshlet> meshlets;
	LocalVector<uint32_t> vertices;
	LocalVector<uint8_t> triangles;
	meshlets.resize(meshopt_buildMeshletsBound(corners, MAX_VERTICES, MAX_TRIANGLES));
	vertices.resize(corners);
	triangles.resize(corners);
	const uint32_t count = meshopt_buildMeshlets(meshlets.ptr(), vertices.ptr(), triangles.ptr(), indices, corners, positions, p_vertex_count, stride, MAX_VERTICES, MAX_TRIANGLES, 0.25f);
	descriptors.resize(count);
	for (uint32_t i = 0; i < count; ++i) {
		const meshopt_Meshlet &m = meshlets[i];
		uint32_t *local_vertices = vertices.ptr() + m.vertex_offset;
		uint8_t *local_triangles = triangles.ptr() + m.triangle_offset;
		meshopt_optimizeMeshlet(local_vertices, local_triangles, m.triangle_count, m.vertex_count);
		const meshopt_Bounds bounds = meshopt_computeMeshletBounds(local_vertices, local_triangles, m.triangle_count, positions, p_vertex_count, stride);

		MeshletGPU &gpu = descriptors[i];
		memcpy(gpu.center, bounds.center, sizeof(gpu.center));
		gpu.radius = bounds.radius;
		gpu.packed_cone = uint32_t(uint8_t(bounds.cone_cutoff_s8)) << 24;
		for (uint32_t axis = 0; axis < 3; ++axis) {
			gpu.packed_cone |= uint32_t(uint8_t(bounds.cone_axis_s8[axis])) << (8 * axis);
		}
		// The bundled clusterizer packs triangle bytes consecutively without padding.
		gpu.tri_vertex_offset = m.triangle_offset;
		gpu.triangle_count = m.triangle_count;
		gpu.vertex_count = m.vertex_count;
		for (uint32_t j = 0; j < m.triangle_count * 3; ++j) {
			vertex_indices[gpu.tri_vertex_offset + j] = local_vertices[local_triangles[j]];
		}
	}
	return count != 0;
}
#endif

} // namespace RendererRD
