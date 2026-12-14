#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

#define CACHE_WORK_BINDING 5
#include "cache_work_inc.glsl"
layout(set = 0, binding = 6, std430) restrict readonly buffer Irradiance { vec4 direct[]; };
layout(set = 0, binding = 7, std430) restrict writeonly buffer Staging { vec4 staged[]; };

const float PI = 3.14159265359;

vec3 cache_reflectance(uvec4 surface) {
	// Capture has already partitioned diffuse and broad specular energy.
	vec3 encoded = unpackUnorm4x8(surface.x).rgb;
	return encoded * encoded;
}

vec4 cache_direct_seed(ivec3 address, uvec4 surface);

#define CACHE_BOUNCE
#include "cache_trace_inc.glsl"
#include "gi_surface_inc.glsl"

// Reduction invalidates changed faces before relighting. The direct pass
// has already shadowed every scheduled face. Use that immutable result
// plus the captured emission when there is no outgoing history yet.
vec4 cache_direct_seed(ivec3 address, uvec4 surface) {
	uvec3 a = uvec3(address);
	uvec3 brick = (a & uvec3(63u, 63u, 255u)) >> 3u;
	uint slot = jobs[brick.x + 8u * brick.y + 64u * brick.z] >> 16u;
	if (slot == 0u || (surface.y >> 24u) == 0u) {
		return vec4(0.0);
	}
	uvec3 g = (a & 7u) + uvec3((a.x >> 6u) * 8u, 0u, (slot - 1u) * 8u);
	// A shadowed direct sample is zero, not permission to impute the
	// average of just the sunlit neighbors over its solid angle.
	vec3 emission = vec3(unpackHalf2x16(surface.z), unpackHalf2x16(surface.w & 65535u).x);
	vec3 seed = emission * cache_frame.exposure_normalization + cache_reflectance(surface) * (direct[cache_relight_index(g)].rgb / PI);
	return vec4(seed, 1.0);
}

void main() {
	uvec3 g = gl_GlobalInvocationID;
	ivec3 p = cache_relight_address(g);
	uint out_index = cache_relight_index(g);
	uvec4 surface = texelFetch(cache_surface, p, 0);
	if ((surface.y >> 24u) == 0u) {
		staged[2u * out_index] = vec4(0.0);
		staged[2u * out_index + 1u] = vec4(0.0);
		return;
	}
	vec3 reflectance = cache_reflectance(surface);
	vec3 emission = vec3(unpackHalf2x16(surface.z), unpackHalf2x16(surface.w & 65535u).x) * cache_frame.exposure_normalization;
	vec3 E_direct = direct[out_index].rgb;
	vec3 E_sky = vec3(0.0);
	vec3 E_previous = vec3(0.0);
	float covered = 0.0;
	float measured = 0.0;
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
	vec2 rotation = (vec2(seed & 65535u, seed >> 16u) + 0.5) * (1.0 / 65536.0);
	// Cosine-weighted hemisphere, PDF = cos(theta) / PI. Partial coverage
	// splits the sample between the previous cache and the environment.
	// A 5/8 turn permutes all eight azimuth bins once. Opposite azimuths
	// give either side of a vertical receiver's horizon four rays, without
	// sacrificing any of the eight radial strata or rotating every frame.
	for (int i = 0; i < 8; ++i) {
		float phi = 2.0 * PI * (rotation.x + float((i * 5) & 7) * 0.125);
		float r2 = (float(i) + rotation.y) * 0.125;
		vec3 dir = sqrt(r2) * (cos(phi) * tangent + sin(phi) * bitangent) + sqrt(1.0 - r2) * n;
		CacheHit sample_hit = cache_trace(world, n, dir, 256.0, p.z >> 6);
		covered += sample_hit.opacity * 0.125;
		measured += sample_hit.measured * 0.125;
		E_previous += sample_hit.radiance * (PI * 0.125);
		if (sample_hit.opacity < 1.0) {
			E_sky += cache_sky_miss(dir) * ((1.0 - sample_hit.opacity) * PI * 0.125);
		}
	}
	// A screen receiver needs incident E/pi, not its own reflected color,
	// direct lighting or emission. Attenuate recursion only on propagation.
	// Estimate absent hit radiance from measured hits, not open directions.
	// A truly black measured surface remains black.
	if (measured > 0.0) {
		E_previous *= covered / measured;
	}
	vec3 incident = (E_sky + E_previous) / PI;
	vec3 recursive = gi_recursive_reflectance(reflectance, cache_frame.bounce_intensity);
	vec3 outgoing = emission + (reflectance * (E_direct + E_sky) + recursive * E_previous) / PI;
	bool supported = measured > 0.0 || covered < 1.0;
	bool lit = supported || all(equal(reflectance, vec3(0.0))) || any(greaterThan(outgoing, vec3(0.0)));
	staged[2u * out_index] = vec4(clamp(outgoing, vec3(0.0), vec3(65504.0)), float(lit));
	staged[2u * out_index + 1u] = vec4(clamp(incident, vec3(0.0), vec3(65504.0)), supported ? 1.0 + covered : 0.0);
}
