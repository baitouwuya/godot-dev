#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

#include "../oct_inc.glsl"
#include "radiance_gi_inc.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 1) uniform utexture2D geometry;
layout(set = 0, binding = 2) uniform texture2D velocity;
layout(set = 0, binding = 3) uniform utexture2D previous_geometry;
layout(set = 0, binding = 4) uniform texture2D current_signal;
layout(set = 0, binding = 5) uniform texture2D previous_signal;
layout(set = 0, binding = 6) uniform texture2D previous_moments;
#ifdef MODE_SPECULAR
layout(set = 0, binding = 7) uniform texture2D hit_distance;
#else
layout(set = 0, binding = 7) uniform texture2D current_broad;
layout(set = 0, binding = 10) uniform texture2D previous_broad;
layout(rgba16f, set = 0, binding = 11) uniform restrict writeonly image2D next_broad;
#endif
layout(rgba16f, set = 0, binding = 8) uniform restrict writeonly image2D next_signal;
layout(rgba16f, set = 0, binding = 9) uniform restrict writeonly image2D next_moments;

bool compatible_history(uvec4 surface, vec3 normal, vec2 uv, ivec2 prev, float depth, vec3 expected, out bool depth_motion) {
	depth_motion = false;
	uvec4 previous = texelFetch(previous_geometry, prev, 0);
#ifdef MODE_SPECULAR
	// Inactive broad tiles have no temporal glossy signal.
	if (gi_broad_weight(gi_roughness(previous)) >= 1.0 || !gi_same_lobe(gi_roughness(surface), gi_roughness(previous))) {
		return false;
	}
#endif
	return gi_reprojection_match(surface, normal, uv, prev, previous, previous_geometry, depth, expected, depth_motion);
}

void main() {
#ifdef MODE_SPECULAR
	ivec2 sig_pixel = gi_reflection_pixel();
#else
	ivec2 sig_pixel = ivec2(gl_GlobalInvocationID.xy);
#endif
	ivec2 size = imageSize(next_signal);
	if (any(greaterThanEqual(sig_pixel, size))) {
		return;
	}
	int scale = max(1, int(round(gi.settings.w)));
	ivec2 pixel = sig_pixel * scale;
	uvec4 surface = texelFetch(geometry, pixel, 0);
#ifdef MODE_SPECULAR
	float roughness = gi_roughness(surface);
	if (!gi_valid(surface) || gi_broad_weight(roughness) >= 1.0) {
		return; // Not a member of the glossy history, even in a mixed tile.
	}
	float hit_dist = texelFetch(hit_distance, sig_pixel, 0).r;
#else
	if (!gi_valid(surface)) {
		imageStore(next_signal, sig_pixel, vec4(0.0));
		imageStore(next_moments, sig_pixel, vec4(0.0));
		imageStore(next_broad, sig_pixel, vec4(0.0));
		return;
	}
	vec4 broad = texelFetch(current_broad, sig_pixel, 0);
	vec4 history_broad = vec4(0.0);
#endif
	vec4 signal = texelFetch(current_signal, sig_pixel, 0);
	vec2 motion = texelFetch(velocity, pixel, 0).xy;
	vec2 uv = gi_previous_uv(pixel, motion);
	ivec2 prev = gi_previous_pixel(uv, scale);
	vec4 history_signal = vec4(0.0);
	vec4 old = vec4(0.0);
	bool depth_motion = false;
	float depth;
	vec3 expected;
	if (gi_has_owner(surface) && gi.state.y != 0u && gi_inside(prev) && gi_history_position(pixel, surface, uv, depth, expected)) {
		vec3 normal = gi_normal(surface);
		bool compatible = compatible_history(surface, normal, uv, prev, depth, expected, depth_motion);
		if (!compatible) {
			// A subpixel shift can put the nearest sample on the other side
			// of a silhouette. Search only the original bilinear footprint;
			// never interpolate IDs, depths or two competing history lobes.
			vec2 coord = (vec2(gi.region.xy) + uv * vec2(gi.region.zw) - 0.5) / float(scale);
			ivec2 base = ivec2(floor(coord));
			float best = 0.0;
			for (int i = 0; i < 4; ++i) {
				ivec2 tap = base + ivec2(i & 1, i >> 1);
				vec2 w = 1.0 - abs(vec2(tap) - coord);
				float support = w.x * w.y;
				bool tap_motion;
				if (support > best && tap * scale != prev && gi_inside(tap * scale) &&
						compatible_history(surface, normal, uv, tap * scale, depth, expected, tap_motion)) {
					depth_motion = tap_motion;
					prev = tap * scale;
					best = support;
					compatible = true;
				}
			}
		}
		if (compatible) {
			old = texelFetch(previous_moments, prev / scale, 0);
			history_signal = texelFetch(previous_signal, prev / scale, 0);
			history_signal.rgb = clamp(history_signal.rgb * gi.settings.z, vec3(0.0), vec3(65504.0));
			if (gi.settings.z != 1.0) {
				// Old log moments are not in the new exposure domain.
				float old_luma = gi_signal_luma(history_signal);
				old.xy = vec2(old_luma, old_luma * old_luma);
			}
#ifdef MODE_SPECULAR
			if (hit_dist >= 0.0 && roughness <= GI_MIRROR_ROUGHNESS && abs(old.w - hit_dist) >= max(0.18, hit_dist * 0.06)) {
				old.z = 0.0;
			}
#else
			history_broad = texelFetch(previous_broad, prev / scale, 0);
			history_broad.rgb = clamp(history_broad.rgb * gi.settings.z, vec3(0.0), vec3(65504.0));
			if (history_signal.a <= 0.0) {
				old.z = 0.0;
			}
#endif
		}
	}

#ifdef MODE_SPECULAR
	// No new ray: transport the validated premultiplied signal, distance
	// and moments as a unit. Never count an interpolated neighbor as a ray.
	if (hit_dist == GI_UNRESOLVED_RAY) {
		// Reuse only a compatible previously measured hit, with current
		// visibility. A previous miss cannot supply local outgoing radiance.
		if (old.z > 1.0 && history_signal.a > 0.0) {
			signal.rgb = min(history_signal.rgb * (signal.a / history_signal.a), vec3(65504.0));
			old.z -= 1.0;
		} else {
			old = vec4(0.0); // Adjacent compatible hits may fill the hole.
		}
		imageStore(next_signal, sig_pixel, signal);
		imageStore(next_moments, sig_pixel, old);
		return;
	}
	if (hit_dist == GI_SKIPPED_RAY) {
		imageStore(next_signal, sig_pixel, history_signal);
		imageStore(next_moments, sig_pixel, old);
		return;
	}
#else
	// Missing probe support is not a black measurement. Consume one unit
	// of confidence on a gap so stale lighting cannot persist indefinitely.
	if (signal.a <= 0.0) {
		old.z = max(old.z - 1.0, 0.0);
		old.w = 0.0; // Missing support is not a settled measurement.
		imageStore(next_signal, sig_pixel, old.z > 0.0 ? history_signal : vec4(0.0));
		imageStore(next_broad, sig_pixel, old.z > 0.0 ? history_broad : vec4(0.0));
		imageStore(next_moments, sig_pixel, old);
		return;
	}
#endif

	// Test unjittered motion; jitter alone can change the nearest history texel.
	bool stationary = !depth_motion && all(lessThan(abs(motion) * vec2(gi.region.zw), vec2(0.5)));
	vec2 neighborhood = vec2(0.0);
	float count = 0.0;
	float luma = gi_signal_luma(signal);
	float history_luma = gi_signal_luma(history_signal);
	bool test_neighborhood = old.z > 0.0 && !stationary;
#ifndef MODE_SPECULAR
	// Camera motion changes the glossy lobe, not the incident diffuse integral
	// on a reprojected static surface. All five neighbors can share one noisy
	// probe, so their spread cannot bound its history. Keep the visibility test
	// below for moving occluders, and the neighborhood test for moving owners.
	float old_variance = max(0.0, old.y - old.x * old.x);
	float difference = luma - history_luma;
	test_neighborhood = test_neighborhood && gi_dynamic(surface) && difference * difference > 4.0 * old_variance + 1e-4;
#endif
	if (test_neighborhood) {
		vec3 p = gi_position(pixel, gi_depth(surface));
		vec3 n = gi_normal(surface);
		float tolerance = max(0.005, gi_pixel_size(p.z));
		for (int y = -1; y <= 1; ++y) {
			for (int x = -1; x <= 1; ++x) {
#ifndef MODE_SPECULAR
				if (x != 0 && y != 0) {
					continue;
				}
#endif
				ivec2 tap_sig = sig_pixel + ivec2(x, y);
				if (any(lessThan(tap_sig, ivec2(0))) || any(greaterThanEqual(tap_sig, size))) {
					continue;
				}
				ivec2 tap = tap_sig * scale;
				uvec4 neighbor = texelFetch(geometry, tap, 0);
				if (!gi_valid(neighbor) || !gi_spatial_match(surface.xy, gi_dynamic(surface), neighbor)) {
					continue;
				}
#ifdef MODE_SPECULAR
				if (gi_broad_weight(gi_roughness(neighbor)) >= 1.0 || !gi_same_lobe(roughness, gi_roughness(neighbor))) {
					continue;
				}
				float distance_to_hit = texelFetch(hit_distance, tap_sig, 0).r;
				if (distance_to_hit < 0.0) {
					continue;
				}
#endif
				vec3 other_n = gi_normal(neighbor);
				if (dot(n, other_n) < 0.93 || gi_plane_error(p, n, gi_position(tap, gi_depth(neighbor)), other_n) > tolerance) {
					continue;
				}
				vec4 sample_signal = texelFetch(current_signal, tap_sig, 0);
				if (sample_signal.a > 0.0) {
					float luma = gi_signal_luma(sample_signal);
					neighborhood += vec2(luma, luma * luma);
					count += 1.0;
				}
			}
		}
	}

	// Reject stale low-frequency transport if the current hemisphere opens
	// or closes, even on static receivers next to a moving occluder.
#ifndef MODE_SPECULAR
	float visibility_agreement = 1.0 - abs(gi_coverage(signal) - gi_coverage(history_signal));
	old.z *= visibility_agreement * visibility_agreement;
	if (!stationary && !gi_dynamic(surface)) {
		// Nearest-tap reprojection can walk along a plane. Keep at least
		// 1/13 new light while panning, even with fully matching coverage.
		old.z = min(old.z, 12.0);
	}
	// Diffuse has no hit distance. Use moments.w for confidence in both
	// signals before blending; the wide wavelets also test log variance.
	float delta = max(abs(difference), abs(gi_signal_luma(broad) - gi_signal_luma(history_broad)));
	delta = max(delta, 1.0 - visibility_agreement);
	float settled = !gi_dynamic(surface) && stationary && gi.settings.z == 1.0 ?
			smoothstep(8.0, 12.0, old.z) * (1.0 - smoothstep(0.015, 0.03, delta)) : 0.0;
#endif
	float weight = old.z / (old.z + 1.0);
	if (count > 1.0 && history_signal.a > 0.0) {
		neighborhood /= count;
		float variance = max(neighborhood.y - neighborhood.x * neighborhood.x, 0.0);
		variance = max(variance, old.y - old.x * old.x);
		float radius = 2.0 * sqrt(variance);
		float lower = max(0.0, neighborhood.x - radius);
		float upper = neighborhood.x + radius;
		// Reject dark outliers towards current samples instead of inventing
		// chroma for black history. Clip bright history without changing alpha.
		if (history_luma < lower) {
			weight *= history_luma / lower;
		} else if (history_luma > upper) {
			float bound = (exp2(upper) - 1.0) / max(exp2(history_luma) - 1.0, 1e-6);
			history_signal.rgb *= bound;
#ifndef MODE_SPECULAR
			history_broad.rgb *= bound;
#endif
		}
	}
	vec2 moments = vec2(luma, luma * luma);
	if (weight > 0.0) {
		moments = mix(moments, old.xy, weight);
#ifdef MODE_SPECULAR
		// Filter the distance with the same hit mass as the radiance. A
		// stochastic miss must not switch the wavelet kernel to trace range.
		float hit_mass = mix(signal.a, history_signal.a, weight);
		if (roughness > GI_MIRROR_ROUGHNESS && hit_mass > 0.0) {
			hit_dist = mix(hit_dist * signal.a, old.w * history_signal.a, weight) / hit_mass;
		}
#endif
		signal = mix(signal, history_signal, weight);
	}
	imageStore(next_signal, sig_pixel, signal);
	float confidence = min(1.0 / (1.0 - weight), 32.0);
#ifdef MODE_SPECULAR
	imageStore(next_moments, sig_pixel, vec4(moments, confidence, hit_dist));
#else
	imageStore(next_broad, sig_pixel, mix(broad, history_broad, weight));
	imageStore(next_moments, sig_pixel, vec4(moments, confidence, settled));
#endif
}
