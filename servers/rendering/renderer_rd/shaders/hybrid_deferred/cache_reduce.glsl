#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

#include "cache_capture_inc.glsl"

#define CACHE_WORK_BINDING 1
#include "cache_work_inc.glsl"
layout(set = 0, binding = 2, rgba32ui) uniform restrict uimage3D surface_out;
layout(set = 0, binding = 3, r32ui) uniform restrict writeonly uimage3D layers_out;
layout(set = 0, binding = 4, rgba16f) uniform restrict writeonly image3D history;
layout(set = 0, binding = 5, std140) uniform CacheFrame {
	ivec4 origin[4];
	vec4 ambient;
	vec4 sky_rotation[3];
	uvec4 counts;
	float ambient_scale;
	float bounce_intensity;
	float exposure_normalization;
	float exposure_ratio;
} cache_frame;

vec3 emission(uvec4 record) {
	return vec3(unpackHalf2x16(record.z), unpackHalf2x16(record.w & 65535u).x);
}

// Select a coherent sample per side. Among equally opaque contributors,
// preserve a small emitter that shares a cell with an opaque wall.
bool prefer(uvec4 a, uvec4 b) {
	if ((a.y >> 24u) != (b.y >> 24u)) {
		return (a.y >> 24u) > (b.y >> 24u);
	}
	const vec3 luma = vec3(0.2126, 0.7152, 0.0722);
	float a_energy = dot(emission(a), luma);
	float b_energy = dot(emission(b), luma);
	if (a_energy != b_energy) {
		return a_energy > b_energy;
	}
	if (a.y != b.y) {
		return a.y > b.y;
	}
	if (a.x != b.x) {
		return a.x > b.x;
	}
	return a.z != b.z ? a.z > b.z : a.w > b.w;
}

// Records are private to the fragment that claimed each slot. Read the
// inline prefix then its one-based spill chain in both majority passes.
uvec4 read_record(uint voxel, uint i, inout uint head, out uint layers) {
	if (i < 16u) {
		layers = capture_data.voxels[voxel].record_layers[i];
		return capture_data.voxels[voxel].records[i];
	}
	CacheSpill entry = capture_data.spill[head - 1u];
	head = entry.next;
	layers = entry.layers;
	return entry.record;
}

void select_record(uint mask, uvec4 record, inout uvec4 selected, inout uint layers) {
	if (prefer(record, selected)) {
		selected = record;
		layers = mask;
	} else if (all(equal(record, selected))) {
		layers |= mask;
	}
}

void main() {
	uint side = gl_GlobalInvocationID.x >> 3u;
	uint b = jobs[CACHE_REDUCE_LIST + (gl_GlobalInvocationID.z >> 3u)];
	uvec3 p = 8u * cache_brick(b) + (gl_GlobalInvocationID & 7u);
	p.x += 64u * side;
	uint job = jobs[b];
	uint slot = job & 255u;
	uvec4 surface = uvec4(0);
	uint layers = 0u;
	if (slot > 0u && slot <= 16u) {
		uvec3 local = p & 7u;
		uint v = ((slot - 1u) * 2u + side) * 512u + local.x + 8u * local.y + 64u * local.z;
		uint count = min(capture_data.voxels[v].count, CACHE_MAX_RECORDS);
		uint head = capture_data.voxels[v].spill_head;
		uint mask;
		// One signed bin can contain both a wall and its trim. Packed
		// shading-normal order must not let one fragment replace a whole
		// plane. Find a strict majority in linear time, then verify it:
		// the candidate alone depends on the raster atomic order.
		uint candidate = 0u;
		int balance = 0;
		for (uint i = 0u; i < count; ++i) {
			if (i >= 16u && head == 0u) {
				count = i; // Pool exhausted: reduce only complete contributors.
				break;
			}
			uvec4 record = read_record(v, i, head, mask);
			select_record(mask, record, surface, layers);
			uint plane = record.w >> 16u;
			if (balance == 0) {
				candidate = plane;
			}
			balance += plane == candidate ? 1 : -1;
		}
		// Preserve opacity and small emissive sources. Keep the original
		// deterministic tie break when there is no dominant opaque plane.
		if (balance > 0 && candidate != 0u && candidate != (surface.w >> 16u) &&
				(surface.y >> 24u) == 255u && all(equal(emission(surface), vec3(0.0)))) {
			uvec4 majority = uvec4(0u);
			uint majority_layers = 0u;
			uint support = 0u;
			head = capture_data.voxels[v].spill_head;
			for (uint i = 0u; i < count; ++i) {
				uvec4 record = read_record(v, i, head, mask);
				if ((record.w >> 16u) == candidate && (record.y >> 24u) == 255u) {
					++support;
					select_record(mask, record, majority, majority_layers);
				}
			}
			if (2u * support > count) {
				surface = majority;
				layers = majority_layers;
			}
		}
	}
	ivec3 address = ivec3(p);
	if ((job & 0x100u) != 0u || any(notEqual(surface, imageLoad(surface_out, address)))) {
		// Clear aliases and stale bounces for changed surfaces. Seeding from
		// emission makes newly captured emitters available in this iteration.
		// A non-emitting seed has geometry but no measured outgoing light yet.
		vec3 seeded = clamp(emission(surface) * cache_frame.exposure_normalization, vec3(0.0), vec3(65504.0));
		imageStore(history, address, vec4(seeded, float(any(greaterThan(seeded, vec3(0.0))))));
		imageStore(history, address + ivec3(128, 0, 0), vec4(0.0));
	}
	imageStore(surface_out, address, surface);
	imageStore(layers_out, ivec3(p), uvec4(layers));
}
