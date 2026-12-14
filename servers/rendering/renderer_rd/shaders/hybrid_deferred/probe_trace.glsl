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
layout(rgba16f, set = 0, binding = 7) uniform restrict image2DArray probe_sh;
layout(set = 0, binding = 8, std430) restrict readonly buffer ActiveProbes {
	uint probes[];
};
layout(set = 0, binding = 9) uniform utexture2DArray previous_placement;

shared int phase;
shared bool moving;
shared int batch_count;
// Two independent integrals: visible environment (+ unresolved hit mass)
// and measured local radiance (+ measured hit mass). Both use the same rays.
shared vec4 sh[8][PROBE_RAY_COUNT];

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
	// Scramble the lattice site, not the changing raster position of its anchor.
	// Each phase refreshes one stratum of a finite Hammersley quadrature.
	int grid_width = textureSize(placement, 0).x;
	int phases = imageSize(probe_sh).x / grid_width - 1;
	int base_layer = tile.z * 4;
	if (lane == 0u) {
		// Restart at the same stratum on disocclusion. Otherwise an anchor
		// flickering in and out of coverage would never accumulate a full
		// set, yet still sample a different set of directions on each visit.
		phase = 0;
		batch_count = 1;
		moving = false;
		if (gi_has_owner(surface) && gi.state.y != 0u && gi.settings.z == 1.0) {
			vec2 motion = texelFetch(velocity, pixel, 0).xy;
			bool stationary = all(lessThan(abs(motion) * vec2(gi.region.zw), vec2(0.5)));
			bool same_site = stationary && texelFetch(previous_placement, tile, 0).r == origin;
			vec2 uv = gi_previous_uv(pixel, motion);
			ivec2 prev = same_site ? pixel : gi_previous_pixel(uv, 1);
			bool depth_motion;
			if ((same_site || gi_dynamic(surface)) && gi_inside(prev) &&
					gi_reprojection_valid(pixel, surface, uv, prev, texelFetch(previous_geometry, prev, 0),
							previous_geometry, depth_motion)) {
				if (same_site && !depth_motion) {
					int state = int(imageLoad(probe_sh, ivec3(tile.xy, base_layer + 1)).a);
					batch_count = min(phases, 1 + state / phases);
					phase = state % phases;
				} else if (gi_dynamic(surface) && (!stationary || depth_motion)) {
					// Transport via per-pixel history, not the tile's old ring. A
					// tracked body would otherwise repeat just stratum zero forever.
					moving = true;
				}
			}
		}
	}
	barrier();
	uint seed = gi_hash(packed);
	uint stratum = moving ? gi.state.z % uint(phases) : uint(phase);
	vec2 shift = vec2(float(bitfieldReverse(stratum)) * (1.0 / 4294967296.0), float(stratum) / float(phases));
	vec2 rotation = fract(vec2(gi_random(seed), gi_random(seed ^ 0x9e3779b9u)) + shift);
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
	// Sky L1.x alpha is reserved for ring state after reduction. Use it
	// as scratch for the discrete cosine mean instead of a ninth array.
	sh[1][sample_index].a = cosine / float(PROBE_RAY_COUNT);
	barrier();
	for (uint stride = uint(PROBE_RAY_COUNT) >> 1u; stride >= 8u; stride >>= 1u) {
		if (lane < stride) {
			for (int i = 0; i < 8; ++i) {
				sh[i][lane] += sh[i][lane + stride];
			}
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
		coefficient = clamp(coefficient, vec4(-65504.0), vec4(65504.0));
		coefficient.xy = unpackHalf2x16(packHalf2x16(coefficient.xy));
		coefficient.zw = unpackHalf2x16(packHalf2x16(coefficient.zw));
		ivec3 dst = ivec3(tile.xy, base_layer + band);
		dst.y += field * textureSize(placement, 0).y;
		vec4 sum = vec4(0.0);
		for (int slot = 0; slot < batch_count; ++slot) {
			ivec3 src = dst + ivec3((slot + 1) * grid_width, 0, 0);
			if (slot == phase) {
				imageStore(probe_sh, src, coefficient);
				sum += coefficient;
			} else {
				sum += imageLoad(probe_sh, src);
			}
		}
		vec4 result = sum / float(batch_count);
		// Only L0 needs missing mass. Reserve sky L1x.a for the ring state.
		if (field == 0 && band > 0) {
			int state = batch_count * phases + (phase + 1) % phases;
			result.a = band == 1 && gi.state.y != 0u && !moving ? float(state) : 0.0;
		}
		imageStore(probe_sh, dst, result);
	}
}
