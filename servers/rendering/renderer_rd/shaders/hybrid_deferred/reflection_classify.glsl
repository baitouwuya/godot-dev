#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

#include "../oct_inc.glsl"
#ifdef COMPOSE_GLOSSY
#define MODE_SPECULAR
#endif
#include "radiance_gi_inc.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 1) uniform utexture2D geometry;
layout(set = 0, binding = 2) uniform texture2D broad_reflection;
layout(rgba16f, set = 0, binding = 3) uniform restrict writeonly image2D final_reflection;
#ifdef COMPOSE_GLOSSY
layout(set = 0, binding = 4) uniform texture2D glossy_reflection;
layout(set = 0, binding = 5) uniform texture2D glossy_moments;

void main() {
	ivec2 sig_pixel = gi_reflection_pixel();
	if (any(greaterThanEqual(sig_pixel, imageSize(final_reflection)))) {
		return;
	}
	uvec4 surface = texelFetch(geometry, sig_pixel * gi_signal_stride(), 0);
	float weight = gi_broad_weight(gi_roughness(surface));
	if (gi_valid(surface) && weight < 1.0) {
		vec4 local = texelFetch(broad_reflection, sig_pixel, 0);
		vec4 glossy = texelFetch(glossy_reflection, sig_pixel, 0);
		float count = texelFetch(glossy_moments, sig_pixel, 0).z;
		imageStore(final_reflection, sig_pixel, count > 0.0 || glossy.a > 0.0 ? mix(glossy, local, weight) : local);
	}
}
#else
layout(rgba16f, set = 0, binding = 4) uniform restrict writeonly image2D final_moments;
layout(set = 0, binding = 5, std430) restrict writeonly buffer ActiveTiles {
	uint tile_coords[];
};
layout(set = 0, binding = 6, std430) restrict buffer IndirectDispatch {
	uint dispatch_x;
	uint dispatch_y;
	uint dispatch_z;
	uint pad;
};

layout(set = 0, binding = 7) uniform texture2D diffuse_moments;

shared uint tile_needs_trace;

void main() {
	if (gl_LocalInvocationIndex == 0u) {
		tile_needs_trace = 0u;
	}
	barrier();

	ivec2 sig_pixel = ivec2(gl_GlobalInvocationID.xy);
	ivec2 sig_size = imageSize(final_reflection);
	bool in_bounds = all(lessThan(sig_pixel, sig_size));
	if (in_bounds) {
		uvec4 surface = texelFetch(geometry, sig_pixel * gi_signal_stride(), 0);
		if (gi_valid(surface) && gi_broad_weight(gi_roughness(surface)) < 1.0) {
			atomicOr(tile_needs_trace, 1u);
		} else {
			// Publish broad receivers even inside a partly glossy tile.
			// Their confidence is receiver observations, not VNDF ray count.
			vec4 broad = gi_valid(surface) ? texelFetch(broad_reflection, sig_pixel, 0) : vec4(0.0);
			float count = texelFetch(diffuse_moments, sig_pixel, 0).z;
			imageStore(final_reflection, sig_pixel, broad);
			imageStore(final_moments, sig_pixel, gi_broad_moments(broad, count));
		}
	}
	barrier();
	if (tile_needs_trace == 0u) {
		return;
	}

	if (gl_LocalInvocationIndex == 0u) {
		uint slot = atomicAdd(dispatch_x, 1u);
		tile_coords[slot] = (gl_WorkGroupID.x & 0xffffu) | ((gl_WorkGroupID.y & 0xffffu) << 16u);
	}
}
#endif
