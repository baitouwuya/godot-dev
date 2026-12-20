#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

#include "../oct_inc.glsl"
#include "radiance_gi_inc.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 1) uniform utexture2D geometry;
layout(set = 0, binding = 2) uniform utexture2DArray placement;
layout(set = 0, binding = 3) uniform texture2DArray probe_sh_in;
layout(rgba16f, set = 0, binding = 4) uniform restrict writeonly image2DArray probe_sh_out;
layout(set = 0, binding = 5) uniform texture2D hiz;

#include "probe_sampling_inc.glsl"

void main() {
	ivec3 tile = ivec3(gl_GlobalInvocationID);
	ivec2 grid_size = textureSize(placement, 0).xy;
	if (any(greaterThanEqual(tile.xy, grid_size)) || tile.z >= 2) {
		return;
	}
	int base_layer = tile.z * 4;
	uint origin = texelFetch(placement, tile, 0).r;
	if (origin == 0u) {
		// No consumer samples unplaced sites.
		return;
	}
	ivec2 full_size = textureSize(geometry, 0);
	ivec2 center_pixel = ivec2(int(origin - 1u) % full_size.x, int(origin - 1u) / full_size.x);
	uvec4 center_surface = texelFetch(geometry, center_pixel, 0);
	vec3 p = gi_position(center_pixel, gi_depth(center_surface));
	vec3 n = gi_normal(center_surface);
	float tolerance = max(0.01, gi_pixel_size(p.z));

	vec4 sh[8];
	for (int i = 0; i < 8; ++i) {
		ivec2 at = tile.xy + ivec2(0, (i / 4) * grid_size.y);
		sh[i] = texelFetch(probe_sh_in, ivec3(at, base_layer + (i % 4)), 0);
	}
	sh[1].a = sh[2].a = sh[3].a = 0.0; // Discard batch count and scramble.
	float total_w = 1.0;

	for (int dy = -1; dy <= 1; ++dy) {
		for (int dx = -1; dx <= 1; ++dx) {
			if (dx == 0 && dy == 0) {
				continue;
			}
			ivec2 ntile = tile.xy + ivec2(dx, dy);
			if (any(lessThan(ntile, ivec2(0))) || any(greaterThanEqual(ntile, grid_size))) {
				continue;
			}
			float spatial = (dx == 0 || dy == 0) ? 0.5 : 0.25;
			for (int layer = 0; layer < 2; ++layer) {
				uint n_origin = texelFetch(placement, ivec3(ntile, layer), 0).r;
				if (n_origin == 0u) {
					continue;
				}
				ivec2 n_pixel = ivec2(int(n_origin - 1u) % full_size.x, int(n_origin - 1u) / full_size.x);
				uvec4 n_surface = texelFetch(geometry, n_pixel, 0);
				vec3 nn = gi_normal(n_surface);
				float align = dot(n, nn);
				bool same_group = gi_spatial_match(center_surface.xy, gi_dynamic(center_surface), n_surface);
				if (align < 0.8 || (!same_group && (gi_dynamic(center_surface) || gi_dynamic(n_surface)))) {
					continue;
				}
				vec3 q = gi_position(n_pixel, gi_depth(n_surface));
				float err = gi_plane_error(p, n, q, nn);
				if (err >= tolerance ||
						!probe_visible(center_pixel, p, n, n_pixel, q, nn, vec2(gi_depth(center_surface), gi_depth(n_surface)), tolerance, same_group ? center_surface.xy : uvec2(0))) {
					continue;
				}
				float w = spatial * (1.0 - smoothstep(0.0, tolerance, err)) * smoothstep(0.8, 1.0, align);
				int nbase = layer * 4;
				for (int field = 0; field < 2; ++field) {
					ivec2 at = ntile + ivec2(0, field * grid_size.y);
					vec4 l0 = texelFetch(probe_sh_in, ivec3(at, nbase), 0);
					vec4 l1x = texelFetch(probe_sh_in, ivec3(at, nbase + 1), 0);
					vec4 l1y = texelFetch(probe_sh_in, ivec3(at, nbase + 2), 0);
					vec4 l1z = texelFetch(probe_sh_in, ivec3(at, nbase + 3), 0);
					if (field == 0) {
						l1x.a = l1y.a = l1z.a = 0.0;
					}
					sh[field * 4] += probe_evaluate(l0, l1x, l1y, l1z, n - nn) * w;
					sh[field * 4 + 1] += l1x * w;
					sh[field * 4 + 2] += l1y * w;
					sh[field * 4 + 3] += l1z * w;
				}
				total_w += w;
			}
		}
	}
	float inv_w = 1.0 / total_w;
	// Impute only blocked, unmeasured mass from the conditional mean of
	// measured hits on compatible planes. Never renormalize the visible sky.
	float missing = min(sh[0].a, max(0.0, total_w - sh[4].a));
	if (sh[4].a > 0.0) {
		sh[4].rgb += sh[4].rgb * (missing / sh[4].a);
	}
	sh[0].a = float(sh[4].a > 0.0 || missing < total_w);
	sh[4].a += missing;
	for (int i = 0; i < 8; ++i) {
		ivec2 at = tile.xy + ivec2(0, (i / 4) * grid_size.y);
		vec4 value = clamp(sh[i] * inv_w, vec4(-65504.0), vec4(65504.0));
		if (i == 0) {
			value.a = sh[0].a;
		}
		imageStore(probe_sh_out, ivec3(at, base_layer + (i % 4)), value);
	}
}
