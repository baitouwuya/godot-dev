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
shared vec4 sh_l0[PROBE_RAY_COUNT];
shared vec3 sh_l1x[PROBE_RAY_COUNT];
shared vec3 sh_l1y[PROBE_RAY_COUNT];
shared vec3 sh_l1z[PROBE_RAY_COUNT];

void main() {
	uint packed = probes[gl_WorkGroupID.x];
	ivec3 tile = ivec3(int(packed & 0x3fffu), int((packed >> 14u) & 0x3fffu), int(packed >> 28u));
	ivec2 bin = ivec2(gl_LocalInvocationID.xy);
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
		if (gi.state.y != 0u && gi.settings.z == 1.0) {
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
					int state = int(imageLoad(probe_sh, ivec3(tile.xy, base_layer)).a);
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
	vec3 rad = hybrid_trace(pixel, position, normal, direction, true, hit_distance).rgb * (1.0 / float(PROBE_RAY_COUNT));
	sh_l0[lane] = vec4(rad, cosine / float(PROBE_RAY_COUNT));
	sh_l1x[lane] = rad * direction.x;
	sh_l1y[lane] = rad * direction.y;
	sh_l1z[lane] = rad * direction.z;
	barrier();
	for (uint stride = uint(PROBE_RAY_COUNT) >> 1u; stride > 0u; stride >>= 1u) {
		if (lane < stride) {
			sh_l0[lane] += sh_l0[lane + stride];
			sh_l1x[lane] += sh_l1x[lane + stride];
			sh_l1y[lane] += sh_l1y[lane + stride];
			sh_l1z[lane] += sh_l1z[lane + stride];
		}
		barrier();
	}
	if (lane < 4u) {
		// Subtract the actual discrete mean so a constant field has zero L1.
		vec3 dc = sh_l0[0].rgb * sh_l0[0].w;
		vec3 coefficient = sh_l0[0].rgb;
		if (lane == 1u) {
			coefficient = sh_l1x[0] - dc * normal.x;
		} else if (lane == 2u) {
			coefficient = sh_l1y[0] - dc * normal.y;
		} else if (lane == 3u) {
			coefficient = sh_l1z[0] - dc * normal.z;
		}
		coefficient = clamp(coefficient, vec3(-65504.0), vec3(65504.0));

		// Exactly one group owns each (tile, layer). Sum in fixed slot order
		// and include the live batch at the same precision as the stored ones.
		// Only unfiltered quadrature samples enter the ring, never spatial GI.
		ivec3 dst = ivec3(tile.xy, base_layer + int(lane));
		coefficient.xy = unpackHalf2x16(packHalf2x16(coefficient.xy));
		coefficient.z = unpackHalf2x16(packHalf2x16(coefficient.zz)).x;
		vec3 sum = vec3(0.0);
		for (int slot = 0; slot < batch_count; ++slot) {
			ivec3 src = dst + ivec3((slot + 1) * grid_width, 0, 0);
			if (slot == phase) {
				imageStore(probe_sh, src, vec4(coefficient, 0.0));
				sum += coefficient;
			} else {
				sum += imageLoad(probe_sh, src).rgb;
			}
		}
		// L0.a holds (length, next slot), exactly representable in half.
		// Don't retain the first frame: it had no outgoing screen radiance.
		int state = batch_count * phases + (phase + 1) % phases;
		float tag = lane == 0u && gi.state.y != 0u && !moving ? float(state) : 0.0;
		imageStore(probe_sh, dst, vec4(sum / float(batch_count), tag));
	}
}
