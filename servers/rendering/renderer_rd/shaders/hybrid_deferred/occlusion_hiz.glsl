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

#ifdef MODE_REDUCE
	// Floor-sized mips: the final cell owns the entire tail on each axis
	// (one, two or three texels). A base pixel maps to min(pixel >> mip, size - 1).
	ivec2 first = pixel * 2;
	ivec2 end = mix(first + 2, textureSize(source_depth, 0), equal(pixel + 1, size));
	float farthest = 1.0;
	for (int y = first.y; y < end.y; ++y) {
		for (int x = first.x; x < end.x; ++x) {
			farthest = min(farthest, texelFetch(source_depth, ivec2(x, y), 0).r);
		}
	}
#else
	// Outside this frame's render region, stale depth must never occlude.
	float farthest = 0.0;
	if (all(greaterThanEqual(pixel, params.region.xy)) && all(lessThan(pixel, params.region.zw))) {
		farthest = texelFetch(source_depth, pixel, 0).r;
#ifdef MULTISAMPLED
		// Reverse Z: any uncovered sample (clear = 0) defeats occlusion.
		for (int i = 1; i < textureSamples(source_depth); ++i) {
			farthest = min(farthest, texelFetch(source_depth, pixel, i).r);
		}
#endif
	}
#endif
	imageStore(target_depth, pixel, vec4(farthest));
}
