#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

#include "cache_trace_inc.glsl"

#define CACHE_WORK_BINDING 5
#include "cache_work_inc.glsl"
layout(set = 0, binding = 6, std430) restrict readonly buffer Irradiance { vec4 direct[]; };
layout(set = 0, binding = 7, std430) restrict writeonly buffer Staging { vec4 staged[]; };

void main() {
	uvec3 g = gl_GlobalInvocationID;
	uint slot = g.z >> 3u;
	uint b = jobs[CACHE_RELIGHT_LIST + slot];
	ivec3 p = ivec3(cache_brick(b)) * 8 + ivec3(g & 7u);
	p.x += int(g.x >> 3u) * 64;
	uint out_index = g.x + 16u * g.y + 128u * g.z;
	uvec4 surface = texelFetch(cache_surface, p, 0);
	if ((surface.y >> 24u) == 0u) {
		staged[2u * out_index] = vec4(0.0);
		staged[2u * out_index + 1u] = vec4(0.0);
		return;
	}
	vec4 material = unpackUnorm4x8(surface.x);
	vec3 emission = vec3(unpackHalf2x16(surface.z), unpackHalf2x16(surface.w & 65535u).x) * cache_frame.exposure_normalization;
	vec3 E_direct = direct[out_index].rgb;
	vec3 E_sky = vec3(0.0);
	vec3 E_previous = vec3(0.0);
	const float PI = 3.14159265359;
	uint plane = surface.w >> 16u;
	vec3 world = cache_surface_position(p, plane);
	// Receiver irradiance and screen probes both integrate about the
	// geometric hemisphere. Normal maps must not send rays into the wall.
	vec3 n = cache_face_normal(surface);
	vec3 tangent = normalize(cross(abs(n.z) < 0.95 ? vec3(0, 0, 1) : vec3(0, 1, 0), n));
	vec3 bitangent = cross(n, tangent);
	// A relight updates a sparse set of bricks, not a new sample of the
	// whole volume. Keep the quadrature attached to the absolute voxel so
	// neither the rolling cursor nor clipmap scrolling rotates its visibility.
	// Scramble both dimensions across cells, including the outer radial bin.
	int cascade = p.z >> 6;
	ivec3 cell = ivec3(floor(cache_position(p) / cache_pitch(cascade)));
	uvec3 key = uvec3(cell) * uvec3(0x8da6b343u, 0xd8163841u, 0xcb1ab31fu);
	uint seed = key.x ^ key.y ^ key.z ^ (uint(cascade) * 0x9e3779b9u);
	seed = (seed ^ (seed >> 16u)) * 0x7feb352du;
	seed = (seed ^ (seed >> 15u)) * 0x846ca68bu;
	seed ^= seed >> 16u;
	vec2 rotation = vec2(seed & 65535u, seed >> 16u) * (1.0 / 65536.0);
	// Cosine-weighted hemisphere, PDF = cos(theta) / PI. Partial coverage
	// splits the sample between the previous cache and the environment.
	for (int i = 0; i < 8; ++i) {
		float phi = 2.0 * PI * (rotation.x + float(i) * 0.618034);
		float r2 = (float(i) + rotation.y) * 0.125;
		vec3 dir = sqrt(r2) * (cos(phi) * tangent + sin(phi) * bitangent) + sqrt(1.0 - r2) * n;
		CacheHit sample_hit = cache_trace(world, n, dir, 256.0, p.z >> 6);
		E_previous += sample_hit.radiance * (PI * 0.125);
		if (sample_hit.opacity < 1.0) {
			E_sky += cache_sky_miss(dir) * ((1.0 - sample_hit.opacity) * PI * 0.125);
		}
	}
	// A screen receiver needs incident E/pi, not its own reflected color,
	// direct lighting or emission. Attenuate recursion only on propagation.
	// Gently lift dark diffuse reflectance during multi-bounce cache injection
	// (matching UE5 Lumen DiffuseColorBoost) so dark stone, wood and alcoves
	// preserve warm multi-bounce color bleeding without altering direct albedo.
	vec3 bounce_albedo = mix(material.rgb, sqrt(material.rgb), 0.35);
	vec3 incident = (E_sky + E_previous) / PI;
	vec3 outgoing = emission + bounce_albedo * (1.0 - material.a) / PI * (E_direct + E_sky + E_previous * cache_frame.bounce_intensity);
	staged[2u * out_index] = vec4(clamp(outgoing, vec3(0.0), vec3(65504.0)), 1.0);
	staged[2u * out_index + 1u] = vec4(clamp(incident, vec3(0.0), vec3(65504.0)), 1.0);
}
