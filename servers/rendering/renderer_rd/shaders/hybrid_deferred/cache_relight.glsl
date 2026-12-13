#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

#define CACHE_VISIBILITY_ONLY
#include "cache_trace_inc.glsl"

struct CacheLight {
	vec4 position_range;
	vec4 direction_cos;
	vec4 energy_attenuation;
	vec4 right_spot;
	vec4 up_shadow;
	uvec4 type_mask;
};
#define CACHE_WORK_BINDING 5
#include "cache_work_inc.glsl"
layout(set = 0, binding = 6, std430) restrict readonly buffer Lights { CacheLight lights[]; };
layout(set = 0, binding = 7) uniform utexture3D layer_grid;
layout(set = 0, binding = 8, std430) restrict writeonly buffer Irradiance { vec4 direct[]; };

void main() {
	uvec3 g = gl_GlobalInvocationID;
	uint slot = g.z >> 3u;
	uint b = jobs[CACHE_RELIGHT_LIST + slot];
	ivec3 p = ivec3(cache_brick(b)) * 8 + ivec3(g & 7u);
	p.x += int(g.x >> 3u) * 64;
	uvec4 surface = texelFetch(cache_surface, p, 0);
	if ((surface.y >> 24u) == 0u) {
		return;
	}
	uint plane = surface.w >> 16u;
	vec3 world = cache_surface_position(p, plane);
	vec3 n = cache_normal(surface.y);
	vec3 geometric = cache_face_normal(surface);
	uint layers = texelFetch(layer_grid, p, 0).x;
	vec3 E = vec3(0.0);
	for (uint i = 0u; i < cache_frame.counts.x; ++i) {
		CacheLight light = lights[i];
		if ((layers & light.type_mask.y) == 0u) {
			continue;
		}
		uint type = light.type_mask.x;
		vec3 L = -light.direction_cos.xyz;
		float distance_to_light = 256.0;
		float weight = 1.0;
		if (type != 0u) {
			vec3 delta = light.position_range.xyz - world;
			if (type == 3u) {
				// Closest point on the oriented rectangle, with emitting-side cosine.
				vec3 a = light.right_spot.xyz;
				vec3 b_axis = light.up_shadow.xyz;
				delta -= a * clamp(dot(delta, a) / max(dot(a, a), 1e-6), -1.0, 1.0);
				delta -= b_axis * clamp(dot(delta, b_axis) / max(dot(b_axis, b_axis), 1e-6), -1.0, 1.0);
			}
			distance_to_light = max(length(delta), 0.0001);
			if (distance_to_light >= light.position_range.w) {
				continue;
			}
			L = delta / distance_to_light;
			float falloff = distance_to_light / light.position_range.w;
			falloff *= falloff;
			falloff = 1.0 - falloff * falloff;
			weight = falloff * falloff * pow(max(distance_to_light, 0.1), -light.energy_attenuation.w);
			float cone = dot(-L, light.direction_cos.xyz);
			if (type == 2u) {
				float edge = clamp((1.0 - cone) / max(1.0 - light.direction_cos.w, 1e-5), 0.0, 1.0);
				weight *= 1.0 - pow(edge, light.right_spot.w);
			} else if (type == 3u) {
				weight *= max(cone, 0.0);
			}
		}
		weight *= max(dot(n, L), 0.0);
		if (weight > 0.0 && dot(geometric, L) > 0.0) {
			int c = p.z >> 6;
			if (light.up_shadow.w > 0.0) {
				CacheHit block = cache_trace(world, geometric, L, distance_to_light, c);
				weight *= 1.0 - block.opacity * light.up_shadow.w;
			}
			E += light.energy_attenuation.rgb * weight;
		}
	}
	direct[g.x + 16u * g.y + 128u * g.z] = vec4(max(E, vec3(0.0)), 0.0);
}
