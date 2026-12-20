#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

#include "../oct_inc.glsl"
#include "radiance_gi_inc.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 1) uniform utexture2D geometry;
layout(rgba16f, set = 0, binding = 6) uniform restrict writeonly image2D broad_reflection;

#ifdef RECOVER_RECEIVERS
// Keep the cache DDA and its register footprint out of the hot spatial gather.
// This pass owns one texel per invocation; no lane reads another lane's writes.
layout(rgba16f, set = 0, binding = 5) uniform restrict image2D diffuse;
#define CACHE_SET 1
#include "cache_trace_inc.glsl"
#include "cache_receiver_inc.glsl"

void main() {
	ivec2 sig_pixel = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(sig_pixel, imageSize(diffuse))) || cache_frame.ambient_scale <= 0.0 || imageLoad(diffuse, sig_pixel).a > 0.0) {
		return;
	}
	ivec2 pixel = sig_pixel * int(gi.settings.w);
	uvec4 surface = texelFetch(geometry, pixel, 0);
	if (!gi_valid(surface)) {
		return;
	}
	vec3 world = (gi.inverse_view * vec4(gi_position(pixel, gi_depth(surface)), 1.0)).xyz;
	vec4 result, broad;
	recover_receiver(world, gi_normal(surface), gi.settings.x, result, broad);
	imageStore(diffuse, sig_pixel, min(result, vec4(65504.0)));
	imageStore(broad_reflection, sig_pixel, min(broad, vec4(65504.0)));
}
#else
layout(set = 0, binding = 2) uniform utexture2DArray placement;
layout(set = 0, binding = 3) uniform texture2DArray probe_irradiance;
layout(set = 0, binding = 4) uniform texture2D hiz;
layout(rgba16f, set = 0, binding = 5) uniform restrict writeonly image2D diffuse;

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

// An 8x8 signal workgroup covers one 16x16 tile (half rate) or a
// quadrant of one (full rate). All lanes therefore use the same 3x3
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
	// A full-rate quadrant only consumes the four sites on its side of
	// the tile center. Half-rate groups span all four quadrants.
	ivec2 quadrant = ivec2(gl_WorkGroupID.xy) & 1;
	if (gi.settings.w == 1.0 && any(equal(offset, 1 - 2 * quadrant))) {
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
	int scale = max(1, int(round(gi.settings.w)));
	ivec2 size = textureSize(geometry, 0);
	if (gl_LocalInvocationIndex < uint(ANCHORS)) {
		load_anchor(int(gl_LocalInvocationIndex), ivec2(gl_WorkGroupID.xy) * scale / 2, size);
	}
	barrier(); // Edge lanes also participate before returning.
	if (any(greaterThanEqual(sig_pixel, sig_size))) {
		return;
	}
	ivec2 pixel = min(sig_pixel * scale, size - 1);
	uvec4 surface = texelFetch(geometry, pixel, 0);
	vec4 sum = vec4(0.0);
	vec4 reflected_sum = vec4(0.0);
	float total = 0.0;
	vec4 seam_sum = vec4(0.0);
	vec4 seam_reflected = vec4(0.0);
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
		float roughness = gi_roughness(surface);
		// Match the clustered dominant-direction convention. This term is
		// local only; the full-rate shading normal steers sky/probe IBL later.
		vec3 dominant = mix(reflect(-world_view, n), n, roughness * roughness);
		float seam_radius = 24.0 * footprint / max(facing, 0.25);
		// A tile-centered quadratic B-spline has zero weight and slope at
		// the edge of its support, where the 3x3 tap window changes tiles.
		vec2 grid = (vec2(pixel) + 0.5) / 16.0;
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
				vec4 site_reflected = vec4(0.0);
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
					float error = max(abs(dot(n, delta)), abs(dot(probe_n, delta)));
					float weight = (1.0 - smoothstep(0.0, tolerance, error)) * smoothstep(0.72, 1.0, alignment);
					// Collect local crease support in the same gather. Both estimates
					// must pass the same occluder test, regardless of mesh identity.
					float seam = 0.0;
					if (weight < 1.0) {
						seam = (1.0 - weight) * gi_seam_weight(delta, n, probe_n, tolerance, seam_radius);
					}
					if ((weight <= 0.0 && seam <= 0.0) ||
							!probe_visible(pixel, p, n, anchor, q, probe_n, vec2(gi_depth(surface), gi_depth(probe)), tolerance, same_group ? surface.xy : uvec2(0))) {
						continue;
					}
					vec4 local = anchor_sh[4][index];
					// Do not extrapolate L1 across a crease.
					seam_sum += vec4(sky.rgb + local.rgb, local.a) * (spatial_weight * seam);
					seam_reflected += local * (spatial_weight * seam);
					seam_total += spatial_weight * seam;
					if (weight <= 0.0) {
						continue;
					}
					// L0 is the exact integral at the anchor. On flat receivers
					// the sky gradient vanishes from the evaluation; only a tilted
					// reflection still needs the three local moments.
					bool tilted = n != probe_n;
					vec4 incident = local;
					vec4 reflected = local;
					if (tilted || dominant != probe_n) {
						vec4 x1 = anchor_sh[5][index];
						vec4 y1 = anchor_sh[6][index];
						vec4 z1 = anchor_sh[7][index];
						incident = probe_evaluate(local, x1, y1, z1, n - probe_n);
						reflected = probe_evaluate(local, x1, y1, z1, dominant - probe_n);
					}
					if (tilted) {
						sky = probe_evaluate(sky, anchor_sh[1][index], anchor_sh[2][index], anchor_sh[3][index], n - probe_n);
					}
					site_reflected += reflected * weight;
					site_sum += vec4(incident.rgb + sky.rgb, incident.a) * weight;
					site_total += weight;
					site_support = max(site_support, weight);
				}
				if (site_total > 0.0) {
					// Alternate probes share the same lattice site and its weight.
					float weight = spatial_weight * site_support;
					sum += (site_sum / site_total) * weight;
					reflected_sum += (site_reflected / site_total) * weight;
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
			result = vec4(min(sum.rgb / total, vec3(65504.0)), 1.0 + clamp(sum.a / total, 0.0, 1.0));
			broad = (reflected_sum + residual * seam_reflected) / total;
			// Keep RGB premultiplied even if the truncated lobe overshoots.
			broad = broad.a > 0.0 ? broad / max(1.0, broad.a) : vec4(0.0);
		}
	}
	imageStore(diffuse, sig_pixel, min(result, vec4(65504.0)));
	imageStore(broad_reflection, sig_pixel, min(broad, vec4(65504.0)));
}
#endif
