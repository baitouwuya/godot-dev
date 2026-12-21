#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

#include "../oct_inc.glsl"
#include "radiance_gi_inc.glsl"

layout(local_size_x = 8, local_size_y = 4, local_size_z = 2) in;
layout(set = 0, binding = 1) uniform utexture2D geometry;
layout(set = 0, binding = 2) uniform utexture2DArray placement;
layout(set = 0, binding = 3) uniform texture2DArray probe_sh_in;
layout(rgba16f, set = 0, binding = 4) uniform restrict writeonly image2DArray probe_sh_out;
layout(set = 0, binding = 5) uniform texture2D hiz;

#include "probe_sampling_inc.glsl"

// One site of halo around eight by four sites, both layers.
const int TILE_WIDTH = int(gl_WorkGroupSize.x) + 2;
const int ANCHORS = TILE_WIDTH * (int(gl_WorkGroupSize.y) + 2) * 2;
#include "probe_tile_inc.glsl"

void main() {
	ivec3 tile = ivec3(gl_GlobalInvocationID);
	ivec2 grid_size = textureSize(placement, 0).xy;
	ivec2 first = tile.xy - ivec2(gl_LocalInvocationID.xy) - 1;
	for (int i = int(gl_LocalInvocationIndex); i < ANCHORS; i += 64) {
		ivec2 site = first + ivec2((i / 2) % TILE_WIDTH, (i / 2) / TILE_WIDTH);
		if (any(greaterThanEqual(uvec2(site), uvec2(grid_size)))) {
			anchor_geometry[i] = uvec4(0u);
		} else {
			load_anchor(probe_sh_in, i, site, grid_size, textureSize(geometry, 0).x);
		}
	}
	barrier();
	ivec2 local = ivec2(gl_LocalInvocationID.xy) + 1;
	int base = (local.y * TILE_WIDTH + local.x) * 2;
	int index = base + tile.z;
	uvec4 center_surface = anchor_geometry[index];
	if (!gi_valid(center_surface)) {
		return;
	}
	ivec2 center_pixel = anchor_pixel[index];
	vec3 p = anchor_position[index];
	vec3 n = anchor_normal[index];
	float tolerance = max(0.01, gi_pixel_size(p.z));

	int base_layer = tile.z * 4;
	vec4 sh[8];
	for (int i = 0; i < 8; ++i) {
		sh[i] = read_band(i, index);
	}
	float resolved = sh[3].a;
	sh[1].a = sh[2].a = sh[3].a = 0.0; // Discard batch metadata.
	float total_w = 1.0;

	for (int dy = -1; dy <= 1; ++dy) {
		for (int dx = -1; dx <= 1; ++dx) {
			if (dx == 0 && dy == 0) {
				continue;
			}
			float spatial = (dx == 0 || dy == 0) ? 0.5 : 0.25;
			for (int layer = 0; layer < 2; ++layer) {
				int tap = base + (dy * TILE_WIDTH + dx) * 2 + layer;
				uvec4 n_surface = anchor_geometry[tap];
				if (!gi_valid(n_surface)) {
					continue;
				}
				ivec2 n_pixel = anchor_pixel[tap];
				vec3 nn = anchor_normal[tap];
				float align = dot(n, nn);
				bool same_group = gi_spatial_match(center_surface.xy, gi_dynamic(center_surface), n_surface);
				if (align < 0.8 || (!same_group && (gi_dynamic(center_surface) || gi_dynamic(n_surface)))) {
					continue;
				}
				vec3 q = anchor_position[tap];
				float err = gi_plane_error(p, n, q, nn);
				if (err >= tolerance ||
						!probe_visible(center_pixel, p, n, n_pixel, q, nn, vec2(gi_depth(center_surface), gi_depth(n_surface)), tolerance, same_group ? center_surface.xy : uvec2(0))) {
					continue;
				}
				float w = spatial * (1.0 - smoothstep(0.0, tolerance, err)) * smoothstep(0.8, 1.0, align);
				for (int field = 0; field < 2; ++field) {
					vec4 l0 = read_band(field * 4, tap);
					vec4 l1x = read_band(field * 4 + 1, tap);
					vec4 l1y = read_band(field * 4 + 2, tap);
					vec4 l1z = read_band(field * 4 + 3, tap);
					if (field == 0) {
						resolved += w * l1z.a;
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
	// Clipping to the remaining spatial weight would bias high-MIS-mass
	// batches downwards. Coverage is bounded at the receiver instead.
	float missing = sh[0].a;
	if (sh[4].a > 0.0) {
		sh[4].rgb += sh[4].rgb * (missing / sh[4].a);
	}
	sh[0].a = float(resolved > 0.0);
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
