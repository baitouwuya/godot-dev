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

layout(set = 0, binding = 0) uniform texture2D diffuse_transmittance;
layout(set = 0, binding = 1) uniform texture2D specular_metallic;
layout(set = 0, binding = 2) uniform texture2D motion_coverage;
#include "gbuffer_read_inc.glsl"
layout(set = 0, binding = 3) uniform GBUFFER_TEXTURE rt_emission;

layout(location = 0) out vec4 color;
#ifdef MODE_SEPARATE_SPECULAR
layout(location = 1) out vec4 specular;
layout(location = 2) out vec2 velocity;
#else
layout(location = 1) out vec2 velocity;
#endif

void main() {
	ivec2 pixel = ivec2(gl_FragCoord.xy);
	vec4 motion = texelFetch(motion_coverage, pixel, 0);
	if (motion.a == 0.0) {
		discard;
	}
	vec4 d = texelFetch(diffuse_transmittance, pixel, 0);
	vec4 s = texelFetch(specular_metallic, pixel, 0);
	// Shared lighting owns all indirect terms and in-scattering. RT3 is
	// exposed emission, so only fog transmittance remains to apply here.
	vec3 extra = FETCH(rt_emission).rgb;
#ifdef MODE_SEPARATE_SPECULAR
	color = vec4(d.rgb + extra * d.a, 0.0); // No SSS for deferred pixels.
	specular = s;
#else
	color = vec4(d.rgb + extra * d.a + s.rgb, motion.z);
#endif
	velocity = motion.xy;
}
