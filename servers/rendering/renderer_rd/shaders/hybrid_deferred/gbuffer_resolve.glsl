#[vertex]

#version 450

#VERSION_DEFINES

void main() {
	vec2 viewport_uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
	gl_Position = vec4(viewport_uv * 2.0 - 1.0, 0.0, 1.0);
}

#[fragment]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

#include "lighting_push_inc.glsl"
#define MULTISAMPLED
#include "gbuffer_read_inc.glsl"

// Lighting has already been composited with one fixed coverage bit per draw.
// Only velocity needs a single-sample result for TAA/FSR and the compositor.
layout(set = 0, binding = 0) uniform GBUFFER_TEXTURE depth_ms;
layout(set = 0, binding = 1) uniform GBUFFER_TEXTURE motion_ms;
layout(location = 0) out vec2 velocity;

void main() {
	ivec2 pixel = ivec2(gl_FragCoord.xy);
	int closest = 0;
	float depth = texelFetch(depth_ms, FETCH_COORD, 0).r;
	// Forward fallback may be using a sample count clamped by the driver.
	int count = min(int(params.sample_count), min(textureSamples(depth_ms), textureSamples(motion_ms)));
	for (int i = 1; i < count; i++) {
		float z = texelFetch(depth_ms, FETCH_COORD, i).r;
		if (z > depth) { // Reverse Z: nearest covered sample wins.
			closest = i;
			depth = z;
		}
	}
	velocity = texelFetch(motion_ms, FETCH_COORD, closest).xy;
}
