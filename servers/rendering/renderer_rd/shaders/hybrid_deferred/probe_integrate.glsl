#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

#include "../oct_inc.glsl"
#include "radiance_gi_inc.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 1) uniform utexture2D geometry;
layout(set = 0, binding = 2) uniform utexture2DArray placement;
layout(set = 0, binding = 3) uniform texture2DArray probe_irradiance;
layout(set = 0, binding = 4) uniform texture2D hiz;
layout(rgba16f, set = 0, binding = 5) uniform restrict writeonly image2D diffuse;

#include "probe_sampling_inc.glsl"
#define CACHE_SET 1
#include "cache_trace_inc.glsl"
#include "cache_receiver_inc.glsl"

vec3 probe_weights(float offset) {
	float left = 0.5 - offset;
	float right = 0.5 + offset;
	return vec3(0.5 * left * left, 0.75 - offset * offset, 0.5 * right * right);
}

void main() {
	ivec2 sig_pixel = ivec2(gl_GlobalInvocationID.xy);
	ivec2 sig_size = imageSize(diffuse);
	if (any(greaterThanEqual(sig_pixel, sig_size))) {
		return;
	}
	int scale = max(1, int(round(gi.settings.w)));
	ivec2 size = textureSize(geometry, 0);
	ivec2 pixel = min(sig_pixel * scale, size - 1);
	uvec4 surface = texelFetch(geometry, pixel, 0);
	vec3 sum = vec3(0.0);
	float total = 0.0;
	vec3 seam_sum = vec3(0.0);
	float seam_total = 0.0;
	vec4 result = vec4(0.0);
	if (gi_valid(surface)) {
		vec3 p = gi_position(pixel, gi_depth(surface));
		vec3 n = gi_normal(surface);
		float footprint = gi_pixel_size(p.z);
		float tolerance = max(0.01, footprint);
		// Convert the 1.5-tile spline support to surface distance. A fixed
		// minimum in metres spans unrelated features on close-up receivers.
		vec3 view = gi.projection[2][3] == 0.0 ? vec3(0, 0, 1) : normalize(gi.eye_offset.xyz - p);
		float facing = abs(dot(n, mat3(gi.inverse_view) * view));
		float seam_radius = 24.0 * footprint / max(facing, 0.25);
		// A tile-centered quadratic B-spline has zero weight and slope at
		// the edge of its support, where the 3x3 tap window changes tiles.
		vec2 grid = (vec2(pixel) + 0.5) / 16.0;
		ivec2 tile = ivec2(grid);
		vec2 offset = fract(grid) - 0.5;
		vec3 weights_x = probe_weights(offset.x);
		vec3 weights_y = probe_weights(offset.y);
		ivec2 last_tile = textureSize(placement, 0).xy - 1;
		for (int y = 0; y < 3; ++y) {
			for (int x = 0; x < 3; ++x) {
				float spatial_weight = weights_x[x] * weights_y[y];
				if (spatial_weight == 0.0) {
					continue;
				}
				ivec2 neighbor = clamp(tile + ivec2(x - 1, y - 1), ivec2(0), last_tile);
				vec3 site_sum = vec3(0.0);
				float site_total = 0.0;
				float site_support = 0.0;
				for (int layer = 0; layer < 2; ++layer) {
					uint origin = texelFetch(placement, ivec3(neighbor, layer), 0).r;
					if (origin == 0u) {
						continue;
					}
					ivec2 anchor = ivec2(int(origin - 1u) % size.x, int(origin - 1u) / size.x);
					uvec4 probe = texelFetch(geometry, anchor, 0);
					vec3 probe_n = gi_normal(probe);
					float alignment = dot(n, probe_n);
					bool same_owner = all(equal(surface.xy, probe.xy));
					if (alignment < 0.0 || (!same_owner && (gi_dynamic(surface) || gi_dynamic(probe)))) {
						continue;
					}
					vec3 q = gi_position(anchor, gi_depth(probe));
					vec3 delta = mat3(gi.inverse_view) * (q - p);
					float error = max(abs(dot(n, delta)), abs(dot(probe_n, delta)));
					float weight = (1.0 - smoothstep(0.0, tolerance, error)) * smoothstep(0.72, 1.0, alignment);
					// Collect local crease support in the same gather. Both estimates
					// must pass the same occluder test, regardless of mesh identity.
					float seam = 0.0;
					if (weight < 1.0) {
						seam = (1.0 - weight) * gi_seam_weight(delta, n, probe_n, tolerance, seam_radius);
					}
					if ((weight <= 0.0 && seam <= 0.0) ||
							!probe_visible(pixel, p, n, anchor, q, probe_n, tolerance, same_owner ? surface.xy : uvec2(0))) {
						continue;
					}
					int base_layer = layer * 4;
					vec3 l0 = texelFetch(probe_irradiance, ivec3(neighbor, base_layer), 0).rgb;
					// Do not extrapolate L1 across a crease.
					seam_sum += l0 * (spatial_weight * seam);
					seam_total += spatial_weight * seam;
					if (weight <= 0.0) {
						continue;
					}
					vec3 l1x = texelFetch(probe_irradiance, ivec3(neighbor, base_layer + 1), 0).rgb;
					vec3 l1y = texelFetch(probe_irradiance, ivec3(neighbor, base_layer + 2), 0).rgb;
					vec3 l1z = texelFetch(probe_irradiance, ivec3(neighbor, base_layer + 3), 0).rgb;
					vec3 eval = probe_evaluate(l0, l1x, l1y, l1z, n - probe_n);
					site_sum += eval * weight;
					site_total += weight;
					site_support = max(site_support, weight);
				}
				if (site_total > 0.0) {
					// Alternate probes share the same lattice site and its weight.
					float weight = spatial_weight * site_support;
					sum += (site_sum / site_total) * weight;
					total += weight;
				}
			}
		}
		// One fully supported central site is sufficient. Below that, fade
		// in visible crease taps *before* normalization: a vanishing tangent
		// weight must not switch the whole receiver between two estimates.
		float residual = 1.0 - smoothstep(0.0, weights_x.y * weights_y.y, total);
		sum += seam_sum * residual;
		total += seam_total * residual;
		if (total > 0.0) {
			result = vec4(min(sum / total, vec3(65504.0)), 1.0);
		}
		if (result.a <= 0.0 && cache_frame.ambient_scale > 0.0) {
			vec3 world = (gi.inverse_view * vec4(p, 1.0)).xyz;
			result = hybrid_receiver_irradiance(world, n);
			if (result.a <= 0.0) {
				// Measure unsupported lattice texels BEFORE temporal filtering.
				// A fragment-only fixup cannot seed history or adjacent taps.
				vec4 unused_glossy = vec4(0.0);
				trace_missing_lobes(world, n, vec3(0.0), gi.settings.x, true, false, result, unused_glossy);
			}
		}
	}
	imageStore(diffuse, sig_pixel, result);
}
