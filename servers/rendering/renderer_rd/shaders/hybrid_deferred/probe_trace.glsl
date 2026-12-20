#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

#include "../oct_inc.glsl"
#include "radiance_gi_inc.glsl"

#include "screen_trace_inc.glsl"

#if defined(PROBE_RAYS_16)
#define PROBE_GRID_X 4
#define PROBE_GRID_Y 4
#define PROBE_RAY_COUNT 16
#elif defined(PROBE_RAYS_32)
#define PROBE_GRID_X 8
#define PROBE_GRID_Y 4
#define PROBE_RAY_COUNT 32
#else
#define PROBE_GRID_X 8
#define PROBE_GRID_Y 8
#define PROBE_RAY_COUNT 64
#endif

layout(local_size_x = PROBE_GRID_X, local_size_y = PROBE_GRID_Y, local_size_z = 1) in;
layout(set = 0, binding = 6) uniform utexture2DArray placement;
layout(rgba16f, set = 0, binding = 7) uniform restrict writeonly image2DArray probe_sh;
layout(set = 0, binding = 8, std430) restrict readonly buffer ActiveProbes {
	uint probes[];
};
layout(set = 0, binding = 9) uniform utexture2DArray previous_placement;
layout(set = 0, binding = 10) uniform texture2DArray previous_batches;

shared ivec3 history_site;
shared int batch_count;
shared uint stratum;
shared float drift[PROBE_BATCHES];
// Two independent integrals: visible environment (+ unresolved hit mass)
// and measured local radiance (+ measured hit mass). Both use the same rays.
shared vec4 sh[8][PROBE_RAY_COUNT];

// A screen tile is not a surface identity. First validate the actual motion
// footprint, then find its nearest compatible previous anchor (either layer).
// Track cumulative travel per batch so transport cannot walk across a wall.
void reproject_probe(ivec2 pixel, uvec4 surface, vec3 position, vec3 normal, int grid_width) {
	batch_count = 1;
	drift[0] = 0.0;
	stratum = 0u;
	if (gi.state.y == 0u || !gi_has_owner(surface) || gi.settings.z != 1.0) {
		return;
	}
	vec2 motion = texelFetch(velocity, pixel, 0).xy;
	vec2 uv = gi_previous_uv(pixel, motion);
	ivec2 prev = gi_previous_pixel(uv, 1);
	bool depth_motion;
	if (!gi_inside(prev) || !gi_reprojection_valid(pixel, surface, uv, prev,
			texelFetch(previous_geometry, prev, 0), previous_geometry, depth_motion) || depth_motion) {
		return;
	}
	// The ring represents incident radiance at a fixed world-space surface.
	// Let the per-pixel temporal filter handle object motion and deformation.
	vec2 displacement = motion * vec2(gi.region.zw);
	if (gi_dynamic(surface) && any(greaterThanEqual(abs(displacement), vec2(0.5)))) {
		return;
	}
	// Transform through the camera-relative previous VP, not the absolute
	// world position. Check a one-pixel plane tolerance even for a long snap.
	mat4 previous_view = gi.previous_inverse_projection * gi.previous_view_projection;
	vec3 expected = (previous_view * vec4(mat3(gi.inverse_view) * position, 1.0)).xyz;
	vec3 previous_n = mat3(previous_view) * normal;
	float footprint = max(0.005, gi_pixel_size(expected.z));
	ivec2 size = textureSize(geometry, 0);
	int tile_size = GI_PROBE_TILE * gi_signal_stride();
	float radius = float(tile_size) * 0.5;
	float best = radius;
	// The previous anchor can be across a tile edge. Enumerate just the
	// sites intersecting the distance budget (at most 2x2) and both layers.
	vec2 projected = vec2(pixel) + displacement;
	ivec2 first = max(ivec2(floor((projected - radius) / float(tile_size))), ivec2(0));
	ivec2 last = min(ivec2(floor((projected + radius) / float(tile_size))), textureSize(previous_placement, 0).xy - 1);
	for (int y = first.y; y <= last.y; ++y) {
		for (int x = first.x; x <= last.x; ++x) {
			for (int layer = 0; layer < 2; ++layer) {
				ivec3 site = ivec3(x, y, layer);
				uint origin = texelFetch(previous_placement, site, 0).r;
				if (origin == 0u) {
					continue;
				}
				ivec2 anchor = ivec2(int(origin - 1u) % size.x, int(origin - 1u) / size.x);
				// Use unjittered travel for the distance budget; use jittered UV for
				// the plane test. A static camera must not spend its budget on TAA.
				float distance_px = length(vec2(pixel - anchor) + displacement);
				if (distance_px >= best) {
					continue;
				}
				// Check the entire segment, including the anchor, for silhouettes
				// and parallel depth steps belonging to the same mesh.
				bool visible = true;
				ivec2 span = abs(anchor - prev);
				int steps = max(1, max(span.x, span.y));
				for (int i = steps; i >= 1; --i) {
					ivec2 tap = ivec2(round(mix(vec2(prev), vec2(anchor), float(i) / float(steps))));
					uvec4 old = texelFetch(previous_geometry, tap, 0);
					if (any(notEqual(old.xy, surface.xy)) || gi_dynamic(old) != gi_dynamic(surface) || dot(normal, gi_normal(old)) < 0.99) {
						visible = false;
						break;
					}
					vec3 q = gi_unproject(gi.previous_inverse_projection, gi_uv(vec2(tap) + 0.5), gi_depth(old));
					if (abs(dot(previous_n, q - expected)) > footprint) {
						visible = false;
						break;
					}
				}
				if (visible) {
					best = distance_px;
					history_site = ivec3(site.xy, layer * 4);
				}
			}
		}
	}
	if (best == radius) {
		return;
	}
	int count = int(texelFetch(previous_batches, history_site + ivec3(0, 0, 1), 0).a);
	for (int age = 1; age < min(count + 1, PROBE_BATCHES); ++age) {
		float traveled = best / radius + texelFetch(previous_batches, history_site + ivec3(age * grid_width, 0, 1), 0).a;
		if (traveled >= 1.0) {
			break;
		}
		drift[age] = traveled;
		batch_count++;
	}
	if (batch_count > 1) {
		stratum = (uint(texelFetch(previous_batches, history_site + ivec3(0, 0, 2), 0).a) + 1u) % uint(PROBE_BATCHES);
	}
}

void main() {
	uint packed = probes[gl_WorkGroupID.x];
	ivec3 tile = ivec3(int(packed & 0x3fffu), int((packed >> 14u) & 0x3fffu), int(packed >> 28u));
	// Keep adjacent lanes in the same azimuth sector after the golden
	// rotation. Scatter back to the original bin for identical reduction.
	ivec2 bin = ivec2(gl_LocalInvocationID.xy);
	bin.y = (bin.y - int(round(float(bin.x) * (0.618033989 * float(PROBE_GRID_Y))))) & (PROBE_GRID_Y - 1);
	uint sample_index = uint(bin.x + bin.y * PROBE_GRID_X);
	uint lane = gl_LocalInvocationIndex;
	ivec2 size = textureSize(geometry, 0);
	uint origin = texelFetch(placement, tile, 0).r;
	if (origin == 0u) {
		return;
	}
	ivec2 pixel = ivec2(int(origin - 1u) % size.x, int(origin - 1u) / size.x);
	uvec4 surface = texelFetch(geometry, pixel, 0);
	vec3 position = gi_position(pixel, gi_depth(surface));
	vec3 normal = gi_normal(surface);
	vec3 tangent = normalize(cross(abs(normal.z) < 0.95 ? vec3(0, 0, 1) : vec3(0, 1, 0), normal));
	vec3 bitangent = cross(normal, tangent);
	int grid_width = textureSize(placement, 0).x;
	int base_layer = tile.z * 4;
	if (lane == 0u) {
		reproject_probe(pixel, surface, position, normal, grid_width);
	}
	barrier();
	// Sample radial bin centers, not the disk origin (which duplicates a
	// whole ring of rays). Advance the radial quadrature only with retained
	// support. Azimuth cycles even on re-election, by just one sub-bin per
	// frame. A whole bin rotation permutes the ring, so wrapping is continuous.
	float radial = fract(0.5 + 0.5 / float(PROBE_BATCHES) + float(bitfieldReverse(stratum)) * (1.0 / 4294967296.0));
	float phase = gi_has_owner(surface) ? float(gi.state.z % uint(PROBE_BATCHES)) / float(PROBE_BATCHES) : 0.0;
	float azimuth = gi_random(surface.x ^ gi_hash(surface.y));
	vec2 rotation = vec2(radial, fract(azimuth + phase));
	// Stratify a cosine-weighted hemisphere in squared disk radius and azimuth.
	// Each radial stratum has a complete azimuth ring, so its transverse
	// mean cancels. Its axial mean only tends to 2/3 in expectation.
	vec2 xi = (vec2(bin) + rotation) / vec2(float(PROBE_GRID_X), float(PROBE_GRID_Y));
	// Rotate successive rings by a golden turn. Otherwise all eight radii
	// in the 32-ray variant test exactly the same four azimuths.
	float phi = 2.0 * GI_PI * fract(xi.y + float(bin.x) * 0.618033989);
	float cosine = sqrt(1.0 - xi.x);
	vec3 direction = sqrt(xi.x) * (cos(phi) * tangent + sin(phi) * bitangent) + cosine * normal;
	float hit_distance;
	float missing;
	vec4 local = hybrid_trace(pixel, surface, position, normal, direction, true, hit_distance, missing);
	vec3 sky = local.a < 1.0 ? cache_sky_miss(direction) * (1.0 - local.a) : vec3(0.0);
	local.a = max(local.a - missing, 0.0);
	for (int field = 0; field < 2; ++field) {
		vec4 value = (field == 0 ? vec4(sky, missing) : local) / float(PROBE_RAY_COUNT);
		sh[field * 4][sample_index] = value;
		for (int axis = 0; axis < 3; ++axis) {
			sh[field * 4 + axis + 1][sample_index] = value * direction[axis];
		}
	}
	// Sky L1 alphas carry ring state only after reduction. Fold both statistics
	// into the existing tree, with the same per-ray normalization as local L0.
	sh[1][sample_index].a = cosine / float(PROBE_RAY_COUNT);
	float luma = dot(local.rgb, GI_LUMA) / float(PROBE_RAY_COUNT);
	sh[2][sample_index].a = luma * luma;
	barrier();
	for (uint stride = uint(PROBE_RAY_COUNT) >> 1u; stride >= 8u; stride >>= 1u) {
		// Partition the coefficients as well as the ray bins, so that all
		// lanes participate even in the last eight-column reduction.
		uint column = lane & (stride - 1u);
		for (uint i = lane / stride; i < 8u; i += uint(PROBE_RAY_COUNT) / stride) {
			sh[i][column] += sh[i][column + stride];
		}
		barrier();
	}
	// Finish the same binary tree in registers, one coefficient per lane.
	if (lane < 8u) {
		vec4 a = (sh[lane][0] + sh[lane][4]) + (sh[lane][2] + sh[lane][6]);
		vec4 b = (sh[lane][1] + sh[lane][5]) + (sh[lane][3] + sh[lane][7]);
		sh[lane][0] = a + b;
	}
	barrier();
	if (lane < 8u) {
		int field = int(lane) / 4;
		int band = int(lane) % 4;
		vec4 coefficient = sh[lane][0];
		if (band > 0) {
			// Subtract the discrete mean: a constant field has zero L1.
			coefficient -= sh[field * 4][0] * (sh[1][0].a * normal[band - 1]);
		}
		if (field == 1) {
			// Scale all four local bands together before storing this batch.
			// Sky, measured hit mass and previously stored batches are unchanged.
			coefficient.rgb *= gi_local_ray_weight(sh[4][0].rgb, sh[2][0].a);
		}
		coefficient = clamp(coefficient, vec4(-65504.0), vec4(65504.0));
		coefficient.xy = unpackHalf2x16(packHalf2x16(coefficient.xy));
		coefficient.zw = unpackHalf2x16(packHalf2x16(coefficient.zw));
		ivec3 dst = ivec3(tile.xy, base_layer + band);
		dst.y += field * textureSize(placement, 0).y;
		vec4 sum = vec4(0.0);
		float total = 0.0;
		for (int age = 0; age < batch_count; ++age) {
			vec4 value = coefficient;
			if (age > 0) {
				ivec3 src = history_site + ivec3(age * grid_width, field * textureSize(placement, 0).y, band);
				value = texelFetch(previous_batches, src, 0);
			}
			float weight = 1.0 - smoothstep(0.0, 1.0, drift[age]);
			sum += value * weight;
			total += weight;
			if (field == 0 && band == 1) {
				value.a = drift[age];
			}
			imageStore(probe_sh, dst + ivec3((age + 1) * grid_width, 0, 0), value);
		}
		vec4 result = sum / total;
		// Only sky L0 needs missing mass. The other sky alphas carry the
		// window length and phase; the spatial filter strips these.
		if (field == 0 && band > 0) {
			result.a = band == 1 ? float(batch_count) : (band == 2 ? float(stratum) : 0.0);
		}
		imageStore(probe_sh, dst, result);
	}
}
