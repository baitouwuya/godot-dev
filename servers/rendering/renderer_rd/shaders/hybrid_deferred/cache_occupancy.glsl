#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

layout(set = 0, binding = 0) uniform utexture3D source_grid;
layout(set = 0, binding = 1, r32ui) uniform restrict writeonly uimage3D occupancy_out;
#define CACHE_WORK_BINDING 2
#include "cache_work_inc.glsl"

layout(push_constant, std430) uniform Params {
	uvec4 level;
} params;

void main() {
	uint side = 8u >> params.level.x;
	uint slot = gl_GlobalInvocationID.z / side;
	if (gl_GlobalInvocationID.x >= side || gl_GlobalInvocationID.y >= side || slot >= params.level.y) {
		return; // Padded 4x4x4 dispatch at the last two levels.
	}
	uint b = jobs[CACHE_REDUCE_LIST + slot];
	ivec3 cell = ivec3(cache_brick(b) * side + (gl_GlobalInvocationID % side));
	uint occupied = 0u;
	if (params.level.x == 3u && (jobs[b] & 0x200u) != 0u) {
		// One texel per brick. Outside the 8-bit child mask range; traversal
		// can use a resident parent without aliasing the previous torus slot.
		occupied = 256u;
	} else if (params.level.x == 0u) {
		occupied = max(texelFetch(source_grid, cell, 0).y, texelFetch(source_grid, cell + ivec3(64, 0, 0), 0).y) >> 24u;
	} else {
		// Level zero retains opacity for fog. Each parent records which
		// octants are occupied, so traversal can skip alternate mip reads.
		for (int i = 0; i < 8; ++i) {
			ivec3 child = 2 * cell + (ivec3(i, i >> 1, i >> 2) & 1);
			occupied |= uint(texelFetch(source_grid, child, 0).x != 0u) << i;
		}
	}
	imageStore(occupancy_out, cell, uvec4(occupied));
}
