#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

#include "../oct_inc.glsl"
#include "radiance_gi_inc.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 1) uniform utexture2D geometry;

#ifdef RECOVER_RECEIVERS
// Keep the cache DDA and its register footprint out of the hot spatial gather.
// This pass owns one texel per invocation; no lane reads another lane's writes.
layout(rgba16f, set = 0, binding = 5) uniform restrict image2D diffuse;
layout(rgba16f, set = 0, binding = 6) uniform restrict image2D broad_reflection;
#define CACHE_SET 1
#include "cache_trace_inc.glsl"
#include "cache_receiver_inc.glsl"

void main() {
	ivec2 sig_pixel = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(sig_pixel, imageSize(diffuse)))) {
		return;
	}
	vec4 screen = imageLoad(diffuse, sig_pixel);
	if (screen.a >= 1.0) {
		return; // Already canonical; neither read nor rewrite the local image.
	}
	ivec2 pixel = sig_pixel * gi_signal_stride();
	uvec4 surface = texelFetch(geometry, pixel, 0);
	if (!gi_valid(surface)) {
		return;
	}
	// Negative diffuse alpha is private to the gather/recovery pair. It
	// carries -1-support; local alpha still carries the geometric coverage.
	bool missing = screen.a == 0.0;
	float support = missing ? 0.0 : -screen.a - 1.0;
	vec4 local = missing ? vec4(0.0) : imageLoad(broad_reflection, sig_pixel);
	screen.a = missing ? 0.0 : 1.0 + local.a;
	vec3 world = (gi.inverse_view * vec4(gi_position(pixel, gi_depth(surface)), 1.0)).xyz;
	vec4 cached, cached_local;
	recover_receiver(world, gi_normal(surface), gi.settings.x, missing, cached, cached_local);
	if (cached.a > 0.0) {
		screen = mix(cached, screen, support);
		local = mix(cached_local, local, support);
		imageStore(broad_reflection, sig_pixel, min(local, vec4(65504.0)));
	}
	imageStore(diffuse, sig_pixel, min(screen, vec4(65504.0)));
}
#else
layout(set = 0, binding = 2) uniform utexture2DArray placement;
layout(set = 0, binding = 3) uniform texture2DArray probe_irradiance;
layout(set = 0, binding = 4) uniform texture2D hiz;
layout(rgba16f, set = 0, binding = 5) uniform restrict writeonly image2D diffuse;
layout(rgba16f, set = 0, binding = 6) uniform restrict writeonly image2D broad_reflection;

#include "probe_sampling_inc.glsl"

vec3 probe_weights(float offset) {
#ifdef LINEAR_GATHER
	// Four nearest sites, still continuous when crossing a tile center.
	return vec3(max(-offset, 0.0), 1.0 - abs(offset), max(offset, 0.0));
#else
	float left = 0.5 - offset;
	float right = 0.5 + offset;
	return vec3(0.5 * left * left, 0.75 - offset * offset, 0.5 * right * right);
#endif
}

// An 8x8 signal workgroup covers one quadrant of a probe tile.
// All lanes therefore use the same 3x3
// sites and two layers. Decode each anchor once, not once per receiver.
const int ANCHORS = 3 * 3 * 2;
shared uvec4 anchor_geometry[ANCHORS];
shared ivec2 anchor_pixel[ANCHORS];
shared vec3 anchor_position[ANCHORS];
shared vec3 anchor_normal[ANCHORS];
shared vec4 anchor_sh[8][ANCHORS];

void load_anchor(int index, ivec2 tile, ivec2 size) {
	ivec2 grid_size = textureSize(placement, 0).xy;
	ivec2 offset = ivec2((index / 2) % 3, index / 6) - 1;
#ifdef LINEAR_GATHER
	// A quadrant only consumes the four sites on its side of the tile center.
	ivec2 quadrant = ivec2(gl_WorkGroupID.xy) & 1;
	if (any(equal(offset, 1 - 2 * quadrant))) {
		return;
	}
#endif
	ivec2 site = clamp(tile + offset, ivec2(0), grid_size - 1);
	int layer = index & 1;
	uint origin = texelFetch(placement, ivec3(site, layer), 0).r;
	if (origin == 0u) {
		anchor_geometry[index] = uvec4(0u);
		return;
	}
	ivec2 pixel = ivec2(int(origin - 1u) % size.x, int(origin - 1u) / size.x);
	uvec4 probe = texelFetch(geometry, pixel, 0);
	anchor_geometry[index] = probe;
	anchor_pixel[index] = pixel;
	anchor_position[index] = gi_position(pixel, gi_depth(probe));
	anchor_normal[index] = gi_normal(probe);
	for (int band = 0; band < 4; ++band) {
		ivec3 at = ivec3(site, layer * 4 + band);
		anchor_sh[band][index] = texelFetch(probe_irradiance, at, 0);
		anchor_sh[band + 4][index] = texelFetch(probe_irradiance, at + ivec3(0, grid_size.y, 0), 0);
	}
}

void main() {
	ivec2 sig_pixel = ivec2(gl_GlobalInvocationID.xy);
	ivec2 sig_size = imageSize(diffuse);
	int scale = gi_signal_stride();
	ivec2 size = textureSize(geometry, 0);
	if (gl_LocalInvocationIndex < uint(ANCHORS)) {
		load_anchor(int(gl_LocalInvocationIndex), ivec2(gl_WorkGroupID.xy) / (GI_PROBE_TILE / 8), size);
	}
	barrier(); // Edge lanes also participate before returning.
	if (any(greaterThanEqual(sig_pixel, sig_size))) {
		return;
	}
	ivec2 pixel = min(sig_pixel * scale, size - 1);
	uvec4 surface = texelFetch(geometry, pixel, 0);
	vec4 sum = vec4(0.0);
	vec3 local_sum = vec3(0.0);
	float total = 0.0;
	vec4 seam_sum = vec4(0.0);
	vec3 seam_local = vec3(0.0);
	float seam_total = 0.0;
	vec4 result = vec4(0.0);
	vec4 broad = vec4(0.0);
	if (gi_valid(surface)) {
		vec3 p = gi_position(pixel, gi_depth(surface));
		vec3 n = gi_normal(surface);
		float footprint = gi_pixel_size(p.z);
		float tolerance = max(0.01, footprint);
		// Convert the 1.5-tile spline support to surface distance. A fixed
		// minimum in metres spans unrelated features on close-up receivers.
		vec3 view = gi.projection[2][3] == 0.0 ? vec3(0, 0, 1) : normalize(gi.eye_offset.xyz - p);
		mat3 inv_view_rot = mat3(gi.inverse_view);
		vec3 world_view = inv_view_rot * view;
		float facing = abs(dot(n, world_view));
		float seam_radius = 1.5 * float(GI_PROBE_TILE * scale) * footprint / max(facing, 0.25);
		// A tile-centered quadratic B-spline has zero weight and slope at
		// the edge of its support, where the 3x3 tap window changes tiles.
		vec2 grid = (vec2(sig_pixel) + 0.5) / float(GI_PROBE_TILE);
		vec2 offset = fract(grid) - 0.5;
		vec3 weights_x = probe_weights(offset.x);
		vec3 weights_y = probe_weights(offset.y);
#ifdef LINEAR_GATHER
		ivec2 first = ivec2(greaterThan(offset, vec2(0.0)));
		ivec2 end = first + 2;
#else
		ivec2 first = ivec2(0);
		ivec2 end = ivec2(3);
#endif
		for (int y = first.y; y < end.y; ++y) {
			for (int x = first.x; x < end.x; ++x) {
				float spatial_weight = weights_x[x] * weights_y[y];
				vec4 site_sum = vec4(0.0);
				vec3 site_local = vec3(0.0);
				float site_total = 0.0;
				float site_support = 0.0;
				for (int layer = 0; layer < 2; ++layer) {
					int index = (y * 3 + x) * 2 + layer;
					uvec4 probe = anchor_geometry[index];
					if (!gi_valid(probe)) {
						continue;
					}
					ivec2 anchor = anchor_pixel[index];
					vec3 probe_n = anchor_normal[index];
					float alignment = dot(n, probe_n);
					bool same_group = gi_spatial_match(surface.xy, gi_dynamic(surface), probe);
					if (alignment < 0.0 || (!same_group && (gi_dynamic(surface) || gi_dynamic(probe)))) {
						continue;
					}
					vec4 sky = anchor_sh[0][index];
					if (sky.a == 0.0) {
						continue; // Entire hemisphere unresolved, not black.
					}
					vec3 q = anchor_position[index];
					vec3 delta = inv_view_rot * (q - p);
					vec2 planes = vec2(dot(n, delta), dot(probe_n, delta));
					float error = max(abs(planes.x), abs(planes.y));
					float weight = (1.0 - smoothstep(0.0, tolerance, error)) * smoothstep(0.72, 1.0, alignment);
					// Collect local crease support in the same gather. Both estimates
					// must pass the same occluder test, regardless of mesh identity.
					float seam = 0.0;
					if (weight < 1.0) {
						seam = (1.0 - weight) * gi_seam_weight(delta, planes, alignment, tolerance, seam_radius);
					}
					if ((weight <= 0.0 && seam <= 0.0) ||
							!probe_visible(pixel, p, n, anchor, q, probe_n, vec2(gi_depth(surface), gi_depth(probe)), tolerance, same_group ? surface.xy : uvec2(0))) {
						continue;
					}
					vec4 local = anchor_sh[4][index];
					// Do not extrapolate L1 across a crease.
					seam_sum += vec4(sky.rgb + local.rgb, local.a) * (spatial_weight * seam);
					seam_local += local.rgb * (spatial_weight * seam);
					seam_total += spatial_weight * seam;
					if (weight <= 0.0) {
						continue;
					}
					// Evaluate diffuse and its local-only component at the same
					// receiver normal. This is the wide-lobe endpoint; the
					// separate GGX trace still supplies view-dependent detail.
					vec4 incident = local;
					if (n != probe_n) {
						vec3 dn = n - probe_n;
						incident = probe_evaluate(local, anchor_sh[5][index], anchor_sh[6][index], anchor_sh[7][index], dn);
						sky = probe_evaluate(sky, anchor_sh[1][index], anchor_sh[2][index], anchor_sh[3][index], dn);
					}
					site_local += incident.rgb * weight;
					site_sum += vec4(incident.rgb + sky.rgb, incident.a) * weight;
					site_total += weight;
					site_support = max(site_support, weight);
				}
				if (site_total > 0.0) {
					// Alternate probes share the same lattice site and its weight.
					float weight = spatial_weight * site_support;
					sum += (site_sum / site_total) * weight;
					local_sum += site_local * (weight / site_total);
					total += weight;
				}
			}
		}
		// One fully supported central site is sufficient. Below that, fade
		// in visible crease taps *before* normalization: a vanishing tangent
		// weight must not switch the whole receiver between two estimates.
		float central_weight = weights_x.y * weights_y.y;
		float residual = 1.0 - smoothstep(0.0, central_weight, total);
		sum += seam_sum * residual;
		total += seam_total * residual;
		if (total > 0.0) {
			result = vec4(min(sum.rgb / total, vec3(65504.0)), 1.0 + clamp(sum.a / total, 0.0, 1.0));
			// Preserve weak support for recovery instead of switching abruptly
			// to another estimator the instant the last anchor falls away.
			float support = smoothstep(0.0, central_weight, total);
			broad = vec4((local_sum + residual * seam_local) / total, result.a - 1.0);
			if (support < 1.0) {
				result.a = -(1.0 + support);
			}
		}
	}
	imageStore(diffuse, sig_pixel, min(result, vec4(65504.0)));
	imageStore(broad_reflection, sig_pixel, min(broad, vec4(65504.0)));
}
#endif
