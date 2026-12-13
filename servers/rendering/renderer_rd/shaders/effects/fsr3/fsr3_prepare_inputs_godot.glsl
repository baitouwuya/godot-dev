#[compute]

#version 450

#VERSION_DEFINES

#include "../motion_vector_inc.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
#ifndef RESOLVE_MSAA
layout(set = 0, binding = 0) uniform sampler2D source_depth;
layout(set = 0, binding = 1) uniform sampler2D source_velocity;
#endif
layout(rg16f, set = 0, binding = 2) uniform writeonly image2D prepared_velocity;

#ifdef RESOLVE_MSAA
layout(set = 0, binding = 3) uniform sampler2DMS multisampled_depth;
layout(set = 0, binding = 4) uniform sampler2DMS multisampled_velocity;
#endif
#if defined(RESOLVE_MSAA) || defined(COPY_DEPTH)
layout(r32f, set = 0, binding = 5) uniform writeonly image2D prepared_depth;
#endif

layout(push_constant, std430) uniform Params {
	mat4 reprojection;
	vec2 jitter_pixels;
	int samples;
	int padding;
} params;

void main() {
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	ivec2 size = imageSize(prepared_velocity);
	if (any(greaterThanEqual(pixel, size))) {
		return;
	}

#ifdef RESOLVE_MSAA
	// Reverse-Z: take the velocity of the closest sample, never average the hole sentinel.
	int closest = 0;
	float closest_depth = texelFetch(multisampled_depth, pixel, 0).r;
	for (int i = 1; i < params.samples; i++) {
		float sample_depth = texelFetch(multisampled_depth, pixel, i).r;
		if (sample_depth > closest_depth) {
			closest = i;
			closest_depth = sample_depth;
		}
	}
	float depth = closest_depth;
	vec2 velocity = texelFetch(multisampled_velocity, pixel, closest).xy;
#else
	float depth = texelFetch(source_depth, pixel, 0).r;
	vec2 velocity = texelFetch(source_velocity, pixel, 0).xy;
#endif
#if defined(RESOLVE_MSAA) || defined(COPY_DEPTH)
	imageStore(prepared_depth, pixel, vec4(depth));
#endif
	if (all(lessThanEqual(velocity, vec2(-1.0))) || any(isnan(velocity)) || any(isinf(velocity))) {
		vec2 uv = (vec2(pixel) + 0.5 - params.jitter_pixels) / vec2(size);
		velocity = derive_motion_vector(uv, depth, params.reprojection);
	}
	if (any(isnan(velocity)) || any(isinf(velocity)) || any(greaterThan(abs(velocity), vec2(65504.0)))) {
		velocity = vec2(0.0);
	}
	imageStore(prepared_velocity, pixel, vec4(velocity, 0.0, 0.0));
}
