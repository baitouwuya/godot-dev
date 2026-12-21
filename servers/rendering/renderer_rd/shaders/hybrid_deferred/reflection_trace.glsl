#[compute]

#version 460

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require
#ifdef USE_HARDWARE_RAY_TRACING
#extension GL_EXT_ray_query : require
#endif

#include "../oct_inc.glsl"
#define REFLECTION_TRACE
#include "radiance_gi_inc.glsl"

#include "gbuffer_inc.glsl"
#include "gbuffer_read_inc.glsl"
#ifdef USE_MULTIVIEW
layout(push_constant, std430) uniform Params {
	uint sample_index;
	uint view_index;
} params;
#endif

#include "screen_trace_inc.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 6) uniform GBUFFER_TEXTURE source_normals;
layout(rgba16f, set = 0, binding = 7) uniform restrict writeonly image2D reflection;
layout(r32f, set = 0, binding = 8) uniform restrict writeonly image2D hit_distance;
layout(set = 0, binding = 9) uniform texture2D broad_reflection;

// Heitz GGX VNDF. The split-sum environment BRDF and multiscatter
// compensation are applied in clustered lighting to the resulting radiance.
vec3 sample_visible_normal(vec3 v, float alpha, vec2 random) {
	vec3 stretched = normalize(vec3(v.xy * alpha, max(v.z, 1e-4)));
	vec3 t1 = stretched.z < 0.9999 ? normalize(cross(vec3(0.0, 0.0, 1.0), stretched)) : vec3(1.0, 0.0, 0.0);
	vec3 t2 = cross(stretched, t1);
	float phi = 2.0 * GI_PI * random.y;
	vec2 disk = sqrt(random.x) * vec2(cos(phi), sin(phi));
	disk.y = mix(sqrt(max(0.0, 1.0 - disk.x * disk.x)), disk.y, 0.5 + 0.5 * stretched.z);
	vec3 h = t1 * disk.x + t2 * disk.y + stretched * sqrt(max(0.0, 1.0 - dot(disk, disk)));
	return normalize(vec3(h.xy * alpha, max(h.z, 0.0)));
}

void main() {
	ivec2 sig_pixel = gi_reflection_pixel();
	ivec2 sig_size = imageSize(reflection);
	if (any(greaterThanEqual(sig_pixel, sig_size))) {
		return;
	}
	int scale = max(1, int(round(gi.settings.w)));
	ivec2 full_size = textureSize(geometry, 0);
	ivec2 pixel = min(sig_pixel * scale, full_size - 1);
	uvec4 surface = texelFetch(geometry, pixel, 0);
	vec4 radiance = vec4(0.0);
	float distance_to_hit = gi.settings.x;
	if (gi_valid(surface)) {
		float roughness = gi_roughness(surface);
		float broad_weight = gi_broad_weight(roughness);
		if (broad_weight >= 1.0) {
			return; // Classification already published the filtered broad lobe.
		}
		// A checkerboard hole is legal only if its receiver had a real glossy
		// sample last frame. Trace newly exposed edges instead of extrapolating
		// from another lobe or returning zero coverage (unoccluded IBL).
		uint parity = uint(sig_pixel.x + sig_pixel.y) ^ gi.state.z;
		if (roughness > GI_MIRROR_ROUGHNESS && (parity & 1u) != 0u && gi_has_owner(surface) &&
				!gi_dynamic(surface) && gi.state.y != 0u) {
			vec2 motion = texelFetch(velocity, pixel, 0).xy;
			if (all(lessThan(abs(motion) * vec2(gi.region.zw), vec2(0.5)))) {
				vec2 uv = gi_previous_uv(pixel, motion);
				ivec2 prev = gi_previous_pixel(uv, scale);
				ivec2 prev_sig = prev / scale;
				if (gi_inside(prev) && ((uint(prev_sig.x + prev_sig.y) ^ gi.state.z) & 1u) != 0u) {
					uvec4 old = texelFetch(previous_geometry, prev, 0);
					float old_roughness = gi_roughness(old);
					bool depth_motion;
					if (gi_broad_weight(old_roughness) < 1.0 && gi_same_lobe(roughness, old_roughness) &&
							gi_reprojection_valid(pixel, surface, uv, prev, old, previous_geometry, depth_motion)) {
						imageStore(reflection, sig_pixel, vec4(0.0));
						imageStore(hit_distance, sig_pixel, vec4(GI_SKIPPED_RAY));
						return;
					}
				}
			}
		}
		vec3 p = gi_position(pixel, gi_depth(surface));
		vec3 view = gi.projection[2][3] == 0.0 ? vec3(0.0, 0.0, 1.0) : normalize(gi.eye_offset.xyz - p);
		vec3 n, geometric;
		if (gi_has_owner(surface)) {
#ifdef MULTISAMPLED
			gbuffer_unpack_normals(texelFetch(source_normals, FETCH_COORD, int(texelFetch(velocity, pixel, 0).z)), n, geometric);
#else
			gbuffer_unpack_normals(FETCH(source_normals), n, geometric);
#endif
		} else {
			// Forward-only pixels have a view-space prepass normal, not RT1.
			n = transpose(mat3(gi.inverse_view)) * gi_normal(surface);
			geometric = n;
		}
		vec3 direction = reflect(-view, n);
		if (roughness > GI_MIRROR_ROUGHNESS) {
			vec3 tx = normalize(cross(abs(n.z) < 0.95 ? vec3(0, 0, 1) : vec3(0, 1, 0), n));
			mat3 basis = mat3(tx, cross(n, tx), n);
			uint seed = gi_hash(uint(sig_pixel.x + sig_pixel.y * sig_size.x));
			vec2 sample_uv = fract(vec2(gi_random(seed), gi_random(seed ^ 0x9e3779b9u)) +
					float(gi_has_owner(surface) ? (gi.state.z >> 1u) & 4095u : 0u) * vec2(0.754877666, 0.569840296));
			vec3 h = basis * sample_visible_normal(transpose(basis) * view, roughness * roughness, sample_uv);
			direction = reflect(-view, h);
		}
		if (dot(direction, n) > 0.0 && dot(direction, geometric) <= 0.0) {
			// A normal map can point above the shading horizon but into the
			// receiver itself. That direction genuinely cannot reach the sky.
			radiance.a = 1.0;
			distance_to_hit = 0.0;
		} else if (dot(direction, n) > 0.0) {
			vec3 world_direction = mat3(gi.inverse_view) * direction;
			float missing;
			radiance = hybrid_trace(pixel, surface, p, gi_normal(surface), world_direction, false, distance_to_hit, missing);
			vec4 broad = missing > 0.0 ? texelFetch(broad_reflection, sig_pixel, 0) : vec4(0.0);
			if (missing > 0.0 && broad.a > 0.0) {
				// Inpaint unknown hit radiance with the local conditional mean.
				// Do not change the silhouette or add environment on a blocked ray.
				radiance.rgb += broad.rgb * (missing / broad.a);
			} else if (missing > 0.0 && radiance.a <= missing) {
				// Preserve coverage, but do not accumulate an unmeasured black
				// hit as true radiance when no local fallback was available.
				distance_to_hit = GI_UNRESOLVED_RAY;
			}
		} else {
			// A rejected VNDF sample is not a black ray. The split-sum DFG
			// already integrates the shading horizon. Do not record a broad
			// proxy as a new observation of the glossy lobe.
			distance_to_hit = GI_SKIPPED_RAY;
		}
	}
	imageStore(reflection, sig_pixel, vec4(clamp(radiance.rgb, vec3(0.0), vec3(65504.0)), radiance.a));
	imageStore(hit_distance, sig_pixel, vec4(distance_to_hit));
}
