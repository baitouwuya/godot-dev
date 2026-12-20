#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

#include "lighting_push_inc.glsl"
#include "gbuffer_read_inc.glsl"
#define GBUFFER_SET 0
#include "lighting_inputs_inc.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(r32ui, set = 0, binding = 7) uniform restrict writeonly uimage2D reuse_mask;

// Derivatives in the clustered path depend on neighboring depths and normals.
// Share a sample only if the entire derivative quad has the same inputs as
// sample zero. On a slope even one primitive can have distinct sample depths.
shared uint masks[8][8];

void main() {
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	ivec2 lane = ivec2(gl_LocalInvocationID.xy);
	bool inside = all(lessThan(pixel, imageSize(reuse_mask)));
	uint mask = 1u;
	if (inside) {
		for (int i = 1; i < int(params.sample_count); ++i) {
			if (texelFetch(rt_depth, FETCH_COORD, i).r == texelFetch(rt_depth, FETCH_COORD, 0).r &&
					texelFetch(rt_index, FETCH_COORD, i).r == texelFetch(rt_index, FETCH_COORD, 0).r &&
					texelFetch(rt_normals, FETCH_COORD, i) == texelFetch(rt_normals, FETCH_COORD, 0) &&
					texelFetch(rt_albedo, FETCH_COORD, i) == texelFetch(rt_albedo, FETCH_COORD, 0) &&
					texelFetch(rt_surface, FETCH_COORD, i) == texelFetch(rt_surface, FETCH_COORD, 0) &&
					texelFetch(rt_emission, FETCH_COORD, i).rgb == texelFetch(rt_emission, FETCH_COORD, 0).rgb &&
					texelFetch(rt_motion, FETCH_COORD, i).xy == texelFetch(rt_motion, FETCH_COORD, 0).xy) {
				mask |= 1u << i;
			}
		}
	}
	masks[lane.y][lane.x] = mask;
	barrier();
	if (inside) {
		mask &= masks[lane.y][lane.x ^ 1] & masks[lane.y ^ 1][lane.x] & masks[lane.y ^ 1][lane.x ^ 1];
		imageStore(reuse_mask, pixel, uvec4(mask));
	}
}
