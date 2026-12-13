#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

#include "../oct_inc.glsl"
#include "radiance_gi_inc.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 1) uniform utexture2D geometry;
layout(set = 0, binding = 2) uniform texture2D diffuse_irradiance;
layout(rgba16f, set = 0, binding = 3) uniform restrict writeonly image2D final_reflection;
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

shared uint tile_needs_trace;

void main() {
	if (gl_LocalInvocationIndex == 0u) {
		tile_needs_trace = 0u;
	}
	barrier();

	ivec2 sig_pixel = ivec2(gl_GlobalInvocationID.xy);
	ivec2 sig_size = imageSize(final_reflection);
	bool in_bounds = all(lessThan(sig_pixel, sig_size));
	bool valid = false;

	if (in_bounds) {
		int scale = max(1, int(round(gi.settings.w)));
		ivec2 full_size = textureSize(geometry, 0);
		ivec2 pixel = min(sig_pixel * scale, full_size - 1);
		uvec4 surface = texelFetch(geometry, pixel, 0);
		valid = gi_valid(surface);
		if (valid && gi_roughness(surface) < GI_ROUGH_REFLECTION_END) {
			atomicOr(tile_needs_trace, 1u);
		}
	}
	barrier();

	if (tile_needs_trace == 0u) {
		// These tiles cannot be taps of a glossy lobe. Publish the exact
		// broad result and debug moments here, bypassing all specular passes.
		if (in_bounds) {
			vec4 diffuse = valid ? texelFetch(diffuse_irradiance, sig_pixel, 0) : vec4(0.0);
			float luma = gi_signal_luma(diffuse);
			imageStore(final_reflection, sig_pixel, vec4(diffuse.rgb * diffuse.a, diffuse.a));
			imageStore(final_moments, sig_pixel, valid ? vec4(luma, luma * luma, 1.0, gi.settings.x) : vec4(0.0));
		}
		return;
	}

	if (gl_LocalInvocationIndex == 0u) {
		uint slot = atomicAdd(dispatch_x, 1u);
		tile_coords[slot] = (gl_WorkGroupID.x & 0xffffu) | ((gl_WorkGroupID.y & 0xffffu) << 16u);
	}
}
