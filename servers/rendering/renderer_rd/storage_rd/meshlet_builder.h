/**************************************************************************/
/*  meshlet_builder.h                                                     */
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

#include "core/math/aabb.h"
#include "core/templates/local_vector.h"

#include "modules/modules_enabled.gen.h"

#include <cstddef>

namespace RendererRD {

// std430: vec4 sphere, uvec4 data. Offsets count uint32_t corners, not bytes.
// Decode the cone with unpackSnorm4x8, without renormalizing the axis. For a
// perspective eye in object space, d = center - eye (also for nonuniform scale).
// Reject only if cutoff < 1 and dot(d, axis) >= cutoff * length(d) + radius.
// Match raster winding/cull mode before applying this backface test.
struct alignas(16) MeshletGPU {
	float center[3];
	float radius;
	uint32_t packed_cone; // Low to high: signed x, y, z, conservative cutoff.
	uint32_t tri_vertex_offset; // Triangle t starts at tri_vertex_offset + 3 * t.
	uint32_t triangle_count;
	uint32_t vertex_count;
};
static_assert(sizeof(MeshletGPU) == 32 && alignof(MeshletGPU) == 16);
static_assert(offsetof(MeshletGPU, center) == 0 && offsetof(MeshletGPU, radius) == 12);
static_assert(offsetof(MeshletGPU, packed_cone) == 16 && offsetof(MeshletGPU, tri_vertex_offset) == 20);
static_assert(offsetof(MeshletGPU, triangle_count) == 24 && offsetof(MeshletGPU, vertex_count) == 28);

// Base and LOD index buffers use the same format, determined by the full surface vertex count.
constexpr bool surface_uses_16_bit_indices(uint32_t p_vertex_count) {
	return p_vertex_count > 0 && p_vertex_count <= 65536;
}

// Shared by BLAS and meshlet construction. The remaining attributes follow the position stream.
void decode_compressed_positions(Span<uint8_t> p_vertices, uint32_t p_vertex_count, const AABB &p_aabb, LocalVector<float> &r_positions);

#ifdef MODULE_MESHOPTIMIZER_ENABLED
struct MeshletData {
	static constexpr uint32_t MAX_VERTICES = 64;
	static constexpr uint32_t MAX_TRIANGLES = 124;
	static_assert(MAX_TRIANGLES % 4 == 0 && MAX_TRIANGLES < 128); // Seven-bit triangle IDs.

	LocalVector<MeshletGPU> descriptors;
	LocalVector<uint32_t> vertex_indices;

	bool build(Span<uint8_t> p_vertices, uint32_t p_vertex_count, const AABB *p_compressed_aabb, Span<uint8_t> p_indices, uint32_t p_index_count);
};
#endif

} // namespace RendererRD
