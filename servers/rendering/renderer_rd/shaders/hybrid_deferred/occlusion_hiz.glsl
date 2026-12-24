#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

#ifdef MULTISAMPLED
layout(set = 0, binding = 0) uniform texture2DMS source_depth;
#else
layout(set = 0, binding = 0) uniform texture2D source_depth;
#endif
layout(r32f, set = 0, binding = 1) uniform restrict writeonly image2D target_depth;

#ifndef MODE_REDUCE
layout(push_constant, std430) uniform Params {
	ivec4 region; // Inclusive origin, exclusive end of this prepass.
} params;
#endif

void main() {
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	ivec2 size = imageSize(target_depth);
	if (any(greaterThanEqual(pixel, size))) {
		return;
	}

	// Mip zero also reduces 2x2. The last cell owns the entire odd tail,
	// including axes already reduced to a single texel.
#ifdef MULTISAMPLED
	ivec2 source_size = textureSize(source_depth);
#else
	ivec2 source_size = textureSize(source_depth, 0);
#endif
	ivec2 first = pixel * 2;
	ivec2 end = mix(first + 2, source_size, equal(pixel + 1, size));
#ifndef MODE_REDUCE
	// Even one stale pixel outside the render region defeats occlusion.
	if (any(lessThan(first, params.region.xy)) || any(greaterThan(end, params.region.zw))) {
		imageStore(target_depth, pixel, vec4(0.0));
		return;
	}
#endif
	float farthest = 1.0;
	for (int y = first.y; y < end.y; ++y) {
		for (int x = first.x; x < end.x; ++x) {
#ifdef MULTISAMPLED
			for (int i = 0; i < textureSamples(source_depth); ++i) {
				farthest = min(farthest, texelFetch(source_depth, ivec2(x, y), i).r);
			}
#else
			farthest = min(farthest, texelFetch(source_depth, ivec2(x, y), 0).r);
#endif
		}
	}
	imageStore(target_depth, pixel, vec4(farthest));
}
