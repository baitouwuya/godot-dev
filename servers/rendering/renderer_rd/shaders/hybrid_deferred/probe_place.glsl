#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

#include "../oct_inc.glsl"
#include "radiance_gi_inc.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 1) uniform utexture2D geometry;
layout(r32ui, set = 0, binding = 2) uniform restrict writeonly uimage2DArray placement;
layout(set = 0, binding = 3, std430) restrict writeonly buffer ActiveProbes {
	uint probes[];
};
layout(set = 0, binding = 4, std430) restrict buffer IndirectDispatch {
	uint dispatch_x;
	uint dispatch_y;
	uint dispatch_z;
	uint pad;
};

// One workgroup evaluates the 64 even signal texels in a GI_PROBE_TILE tile. Reduce
// non-negative scores and break ties in raster order as in a serial scan.
shared uint best_score;
shared uint best_lane;
shared vec3 anchor_position;
shared vec3 anchor_normal;

void elect(float score) {
	uint lane = gl_LocalInvocationIndex;
	if (lane == 0u) {
		best_score = 0u;
		best_lane = 64u;
	}
	barrier();
	if (score >= 0.0) {
		atomicMax(best_score, floatBitsToUint(score));
	}
	barrier();
	if (score >= 0.0 && floatBitsToUint(score) == best_score) {
		atomicMin(best_lane, lane);
	}
	barrier();
}

void main() {
	ivec2 tile = ivec2(gl_WorkGroupID.xy);
	ivec2 local = ivec2(gl_LocalInvocationID.xy) * 2;
	ivec2 pixel = (tile * GI_PROBE_TILE + local) * gi_signal_stride();
	ivec2 size = textureSize(geometry, 0);
	uvec4 surface = all(lessThan(pixel, size)) ? texelFetch(geometry, pixel, 0) : uvec4(0u);
	bool valid = gi_valid(surface);
	vec2 offset = vec2(local) - 0.5 * float(GI_PROBE_TILE - 1);
	float depth = gi_depth(surface);
	float priority = depth / (1.0 + dot(offset, offset) * 0.008);
	elect(valid ? priority : -1.0);
	uint lane = gl_LocalInvocationIndex;
	if (best_lane == 64u) {
		if (lane == 0u) {
			imageStore(placement, ivec3(tile, 0), uvec4(0u));
			imageStore(placement, ivec3(tile, 1), uvec4(0u));
		}
		return;
	}
	uint origin = 1u + uint(pixel.x + pixel.y * size.x);
	uint tile_id = uint(tile.x) | (uint(tile.y) << 14u);
	vec3 position = gi_position(pixel, depth);
	vec3 normal = gi_normal(surface);
	if (lane == best_lane) {
		anchor_position = position;
		anchor_normal = normal;
		imageStore(placement, ivec3(tile, 0), uvec4(origin));
		probes[atomicAdd(dispatch_x, 1u)] = tile_id;
	}
	barrier();
	float tolerance = max(0.01, gi_pixel_size(anchor_position.z));
	float separation = gi_plane_error(anchor_position, anchor_normal, position, normal) / tolerance;
	// Separation determines eligibility, not priority: maximizing it
	// elected one distant background speck over a whole second receiver.
	float error = separation + 4.0 * (1.0 - dot(anchor_normal, normal));
	elect(valid && error > 1.0 ? priority : -1.0);
	if (lane == best_lane) {
		imageStore(placement, ivec3(tile, 1), uvec4(origin));
		probes[atomicAdd(dispatch_x, 1u)] = tile_id | (1u << 28u);
	} else if (lane == 0u && best_lane == 64u) {
		imageStore(placement, ivec3(tile, 1), uvec4(0u));
	}
}
