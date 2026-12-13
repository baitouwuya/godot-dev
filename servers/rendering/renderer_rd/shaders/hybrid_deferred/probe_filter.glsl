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
		for (int b = 0; b < 4; ++b) {
			imageStore(probe_sh_out, ivec3(tile.xy, base_layer + b), vec4(0.0));
		}
		return;
	}
	ivec2 full_size = textureSize(geometry, 0);
	ivec2 center_pixel = ivec2(int(origin - 1u) % full_size.x, int(origin - 1u) / full_size.x);
	uvec4 center_surface = texelFetch(geometry, center_pixel, 0);
	vec3 p = gi_position(center_pixel, gi_depth(center_surface));
	vec3 n = gi_normal(center_surface);
	float tolerance = max(0.01, gi_pixel_size(p.z));

	vec3 sh0 = texelFetch(probe_sh_in, ivec3(tile.xy, base_layer + 0), 0).rgb;
	vec3 sh1 = texelFetch(probe_sh_in, ivec3(tile.xy, base_layer + 1), 0).rgb;
	vec3 sh2 = texelFetch(probe_sh_in, ivec3(tile.xy, base_layer + 2), 0).rgb;
	vec3 sh3 = texelFetch(probe_sh_in, ivec3(tile.xy, base_layer + 3), 0).rgb;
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
				bool same_owner = all(equal(center_surface.xy, n_surface.xy));
				if (align < 0.8 || (!same_owner && (gi_dynamic(center_surface) || gi_dynamic(n_surface)))) {
					continue;
				}
				vec3 q = gi_position(n_pixel, gi_depth(n_surface));
				float err = gi_plane_error(p, n, q, nn);
				if (err >= tolerance ||
						!probe_visible(center_pixel, p, n, n_pixel, q, nn, tolerance, same_owner ? center_surface.xy : uvec2(0))) {
					continue;
				}
				float w = spatial * (1.0 - smoothstep(0.0, tolerance, err)) * smoothstep(0.8, 1.0, align);
				int nbase = layer * 4;
				vec3 l0 = texelFetch(probe_sh_in, ivec3(ntile, nbase + 0), 0).rgb;
				vec3 l1x = texelFetch(probe_sh_in, ivec3(ntile, nbase + 1), 0).rgb;
				vec3 l1y = texelFetch(probe_sh_in, ivec3(ntile, nbase + 2), 0).rgb;
				vec3 l1z = texelFetch(probe_sh_in, ivec3(ntile, nbase + 3), 0).rgb;
				sh0 += probe_evaluate(l0, l1x, l1y, l1z, n - nn) * w;
				sh1 += l1x * w;
				sh2 += l1y * w;
				sh3 += l1z * w;
				total_w += w;
			}
		}
	}
	float inv_w = 1.0 / total_w;
	imageStore(probe_sh_out, ivec3(tile.xy, base_layer + 0), vec4(min(sh0 * inv_w, vec3(65504.0)), 1.0));
	imageStore(probe_sh_out, ivec3(tile.xy, base_layer + 1), vec4(sh1 * inv_w, 0.0));
	imageStore(probe_sh_out, ivec3(tile.xy, base_layer + 2), vec4(sh2 * inv_w, 0.0));
	imageStore(probe_sh_out, ivec3(tile.xy, base_layer + 3), vec4(sh3 * inv_w, 0.0));
}
