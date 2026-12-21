/**************************************************************************/
/*  hybrid_gpu_layout.h                                                   */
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

#include <cstddef>
#include <cstdint>

namespace RendererRD::HybridGPU {

// std430. Indexed by the same frame-local index as the clustered InstanceData
// buffer. Temporal identity survives sorting, surface rebuilds and RID reuse.
struct alignas(16) Metadata {
	uint32_t layer_mask;
	uint32_t instance_id_low;
	uint32_t instance_id_high;
	uint32_t flags; // Clustered InstanceData flags, not an identity.
};
static_assert(sizeof(Metadata) == 16 && alignof(Metadata) == 16);
static_assert(offsetof(Metadata, layer_mask) == 0 && offsetof(Metadata, instance_id_low) == 4);
static_assert(offsetof(Metadata, instance_id_high) == 8 && offsetof(Metadata, flags) == 12);

// LightingPushConstant::flags, mirrored in lighting_push_inc.glsl. Missing
// cluster information must leave the corresponding loop enabled.
enum LightingFlags : uint32_t {
	LIGHTING_NO_OMNI = 1u << 1,
	LIGHTING_NO_SPOT = 1u << 2,
	LIGHTING_NO_PROBES = 1u << 3,
};

// std430, one lighting/composite pair per eye and sample. Zero RT3.x is background; check against
// metadata_count before dereferencing any nonzero value minus one.
struct alignas(16) LightingPushConstant {
	uint32_t sample_index;
	uint32_t flags;
	uint32_t view_index;
	uint32_t metadata_count;
	float max_trace_distance;
	uint32_t sample_count;
	uint32_t sc_packed_0;
	uint32_t sc_packed_1;
};
static_assert(sizeof(LightingPushConstant) == 32 && alignof(LightingPushConstant) == 16);
static_assert(offsetof(LightingPushConstant, sample_index) == 0 && offsetof(LightingPushConstant, flags) == 4);
static_assert(offsetof(LightingPushConstant, view_index) == 8 && offsetof(LightingPushConstant, metadata_count) == 12);
static_assert(offsetof(LightingPushConstant, max_trace_distance) == 16 && offsetof(LightingPushConstant, sample_count) == 20);
static_assert(offsetof(LightingPushConstant, sc_packed_0) == 24 && offsetof(LightingPushConstant, sc_packed_1) == 28);

// std140, column-major mat4s. Depth is reverse-Z, normals are view-space.
struct alignas(16) LightingUniforms {
	float inv_projection[16];
	float inv_view[16];
	float prev_view_projection[16];
	float jitter[4]; // Current xy, previous zw in NDC.
};
static_assert(sizeof(LightingUniforms) == 208 && alignof(LightingUniforms) == 16);
static_assert(offsetof(LightingUniforms, inv_projection) == 0 && offsetof(LightingUniforms, inv_view) == 64);
static_assert(offsetof(LightingUniforms, prev_view_projection) == 128 && offsetof(LightingUniforms, jitter) == 192);

// std140. The packed geometry stores stable ID, normal/roughness and device depth.
struct alignas(16) RadianceGIUniforms {
	float projection[16];
	float inverse_projection[16];
	float inverse_view[16];
	float previous_view_projection[16]; // Input: world axes relative to the current camera origin.
	float previous_inverse_projection[16];
	int32_t region[4];
	float jitter[4];
	float settings[4];
	uint32_t state[4];
	float eye_offset[4];
};
static_assert(sizeof(RadianceGIUniforms) == 400 && alignof(RadianceGIUniforms) == 16);
static_assert(offsetof(RadianceGIUniforms, region) == 320 && offsetof(RadianceGIUniforms, state) == 368);

// World cache: std430 capture, work and light buffers. All packed fields are
// unsigned, including the two half-float pairs storing scene-linear emission.
struct alignas(8) CacheVoxelHeader {
	uint32_t count;
	uint32_t spill_head;
};
static_assert(sizeof(CacheVoxelHeader) == 8 && alignof(CacheVoxelHeader) == 8);
static_assert(offsetof(CacheVoxelHeader, count) == 0 && offsetof(CacheVoxelHeader, spill_head) == 4);

struct alignas(16) CacheVoxel {
	uint32_t records[16][4];
	uint32_t record_layers[16];
};
static_assert(sizeof(CacheVoxel) == 320 && alignof(CacheVoxel) == 16);
static_assert(offsetof(CacheVoxel, records) == 0 && offsetof(CacheVoxel, record_layers) == 256);

// Spill entries are immutable once rasterization ends. The per-brick pool
// prevents pathological overdraw in one capture from starving the other 15.
struct alignas(16) CacheSpill {
	uint32_t record[4];
	uint32_t layers;
	uint32_t next;
	uint32_t pad[2];
};
static_assert(sizeof(CacheSpill) == 32 && offsetof(CacheSpill, next) == 20);

struct alignas(16) CacheCapture {
	uint32_t diagnostics[4];
	uint32_t spill_counts[16];
	// One contiguous clear resets every count and list head before capture.
	// The consumers only read payload written by this capture.
	CacheVoxelHeader headers[16 * 512 * 2]; // Two signed surface bins per cell.
	CacheVoxel voxels[16 * 512 * 2];
	CacheSpill spill[16 * 4096];
};
static_assert(sizeof(CacheCapture) == 80 + 16384 * (8 + 320) + 65536 * 32 && alignof(CacheCapture) == 16);
static_assert(offsetof(CacheCapture, diagnostics) == 0 && offsetof(CacheCapture, headers) == 80);
static_assert(offsetof(CacheCapture, voxels) == 80 + 16384 * 8);
static_assert(offsetof(CacheCapture, spill) == 80 + 16384 * (8 + 320));

struct alignas(16) CacheLight {
	float position_range[4];
	float direction_cos[4];
	float energy_attenuation[4];
	float right_spot[4];
	float up_shadow[4];
	uint32_t type_mask[4];
};
static_assert(sizeof(CacheLight) == 96 && alignof(CacheLight) == 16);
static_assert(offsetof(CacheLight, position_range) == 0 && offsetof(CacheLight, direction_cos) == 16);
static_assert(offsetof(CacheLight, energy_attenuation) == 32 && offsetof(CacheLight, right_spot) == 48);
static_assert(offsetof(CacheLight, up_shadow) == 64 && offsetof(CacheLight, type_mask) == 80);

struct alignas(16) CacheIrradiance {
	float rgba[4];
};
static_assert(sizeof(CacheIrradiance) == 16 && alignof(CacheIrradiance) == 16);
static_assert(offsetof(CacheIrradiance, rgba) == 0);

// std140; origin in absolute integer cells. W contains the cascade index.
struct alignas(16) CacheFrame {
	int32_t origin[4][4];
	float ambient[4];
	float sky_rotation[3][4]; // Column W: octmap border, reserved, reserved.
	uint32_t counts[4]; // Lights, frame, relight count, reduction count.
	float ambient_scale;
	float bounce_intensity;
	float exposure_normalization;
	float exposure_ratio;
};
static_assert(sizeof(CacheFrame) == 160 && alignof(CacheFrame) == 16);
static_assert(offsetof(CacheFrame, origin) == 0 && offsetof(CacheFrame, ambient) == 64);
static_assert(offsetof(CacheFrame, sky_rotation) == 80 && offsetof(CacheFrame, counts) == 128);
static_assert(offsetof(CacheFrame, ambient_scale) == 144 && offsetof(CacheFrame, bounce_intensity) == 148);
static_assert(offsetof(CacheFrame, exposure_normalization) == 152 && offsetof(CacheFrame, exposure_ratio) == 156);

struct alignas(16) CachePush {
	uint32_t level;
	uint32_t brick_count;
	uint32_t padding[2];
};
static_assert(sizeof(CachePush) == 16 && sizeof(CachePush) <= 128 && alignof(CachePush) == 16);
static_assert(offsetof(CachePush, level) == 0 && offsetof(CachePush, brick_count) == 4 && offsetof(CachePush, padding) == 8);

} // namespace RendererRD::HybridGPU
