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

// A triangle's device Z is affine in screen XY, also under perspective.
// Estimate its gradient independently of the other samples, using the
// sample-zero derivative quad. Require the fourth corner to fit as well.
shared float depths[8][8];
shared uint masks[8][8];

bool coplanar(ivec2 lane, vec4 z) {
	float dx = depths[lane.y][lane.x ^ 1] - z.x;
	float dy = depths[lane.y ^ 1][lane.x] - z.x;
	float diagonal = depths[lane.y ^ 1][lane.x ^ 1];
	// Bound subtraction and interpolation roundoff in reverse Z. No fixed
	// world-space or absolute depth bias that could swallow a distant edge.
	float tolerance = z.x * (8.0 * 1.1920929e-7);
	if (abs((diagonal - z.x) - (dx + dy)) > tolerance || any(lessThanEqual(z, vec4(0.0)))) {
		return false;
	}
	vec2 gradient = vec2(dx, dy) * vec2(1 - 2 * (lane & 1));
	// Standard 4x locations relative to sample 0 (3/8, 1/8). A different
	// pattern must still pass all three predictions or retain exact shading.
	vec3 predicted = gradient.x * vec3(0.5, -0.25, 0.25) + gradient.y * vec3(0.25, 0.5, 0.75);
	return all(lessThanEqual(abs((z.yzw - z.x) - predicted), vec3(tolerance)));
}

void main() {
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	ivec2 lane = ivec2(gl_LocalInvocationID.xy);
	bool inside = all(lessThan(pixel, imageSize(reuse_mask)));
	float depth = inside ? texelFetch(rt_depth, FETCH_COORD, 0).r : 0.0;
	depths[lane.y][lane.x] = depth;
	barrier();
	uint mask = 1u;
	float center = depth;
	if (inside) {
		uint owner = texelFetch(rt_index, FETCH_COORD, 0).r;
		vec4 normals = texelFetch(rt_normals, FETCH_COORD, 0);
		vec4 albedo = texelFetch(rt_albedo, FETCH_COORD, 0);
		vec4 surface = texelFetch(rt_surface, FETCH_COORD, 0);
		vec3 emission = texelFetch(rt_emission, FETCH_COORD, 0).rgb;
		vec2 motion = texelFetch(rt_motion, FETCH_COORD, 0).xy;
		uint matching = 1u;
		vec4 z = vec4(depth);
		for (int i = 1; i < int(params.sample_count); ++i) {
			float sample_z = texelFetch(rt_depth, FETCH_COORD, i).r;
			if (params.sample_count == 4u) {
				z[i] = sample_z;
			} else if (sample_z != depth) {
				continue;
			}
			// The index includes the BRDF flag and identifies the metadata
			// row. Keep all quantized material channels and velocity exact.
			if (texelFetch(rt_index, FETCH_COORD, i).r != owner) {
				continue;
			}
			// Issue the independent material reads together on interiors.
			bvec3 material = bvec3(texelFetch(rt_normals, FETCH_COORD, i) == normals,
					texelFetch(rt_albedo, FETCH_COORD, i) == albedo,
					texelFetch(rt_surface, FETCH_COORD, i) == surface);
			bvec2 auxiliary = bvec2(texelFetch(rt_emission, FETCH_COORD, i).rgb == emission,
					texelFetch(rt_motion, FETCH_COORD, i).xy == motion);
			if (all(material) && all(auxiliary)) {
				matching |= 1u << i;
				if (sample_z == depth) {
					mask |= 1u << i;
				}
			}
		}
		if (params.sample_count == 4u && matching == 15u && owner != 0u && coplanar(lane, z)) {
			// Opposite samples straddle the center. Avoid a sample-zero
			// offset in lighting, shadows and feedback on sloping surfaces.
			center = (z.x + z.w) * 0.5;
			mask |= MSAA_PLANE_BIT;
		}
	}
	// Never mix a plane fit with partial reuse. All four derivative lanes
	// must take the same route, including at the workgroup's clipped edge.
	masks[lane.y][lane.x] = mask;
	barrier();
	if (inside) {
		mask &= masks[lane.y][lane.x ^ 1] & masks[lane.y ^ 1][lane.x] & masks[lane.y ^ 1][lane.x ^ 1];
		if ((mask & MSAA_PLANE_BIT) != 0u) {
			mask = MSAA_PLANE_BIT | floatBitsToUint(center);
		}
		imageStore(reuse_mask, pixel, uvec4(mask));
	}
}
