// Per-eye matrices contain the same reverse-Z correction and jitter as the G-buffer.
layout(set = 0, binding = 0, std140) uniform RadianceFrame {
	mat4 projection;
	mat4 inverse_projection;
	mat4 inverse_view;
	mat4 previous_view_projection; // Current camera-relative world to previous clip.
	mat4 previous_inverse_projection;
	ivec4 region; // Absolute framebuffer origin and extent.
	vec4 jitter; // Current xy, previous zw, in NDC.
	vec4 settings; // Maximum distance, previous exposure, exposure ratio, signal stride.
	uvec4 state; // Metadata count, history valid, frame index, sample count.
	vec4 eye_offset;
} gi;

int gi_signal_stride() {
	return int(gi.settings.w);
}

// Keep placement, history lookup and the receiver stencil on one lattice.
const int GI_PROBE_TILE = 16; // In signal texels, not framebuffer pixels.

const float GI_PI = 3.14159265359;
const float GI_SKIPPED_RAY = -1.0;
const float GI_UNRESOLVED_RAY = -2.0;
const vec3 GI_LUMA = vec3(0.2126, 0.7152, 0.0722);

#include "gi_surface_inc.glsl"

#if defined(MODE_SPECULAR) || defined(REFLECTION_TRACE)
// Specular trace and both denoising stages consume the same 8x8 tile list.
layout(set = 0, binding = 10, std430) restrict readonly buffer ActiveTiles {
	uint tile_coords[];
};

ivec2 gi_reflection_pixel() {
	uint tile = tile_coords[gl_WorkGroupID.x];
	return ivec2(int(tile & 0xffffu), int(tile >> 16u)) * 8 + ivec2(gl_LocalInvocationID.xy);
}
#endif

bool gi_inside(ivec2 pixel) {
	return all(greaterThanEqual(pixel, gi.region.xy)) && all(lessThan(pixel, gi.region.xy + gi.region.zw));
}

vec2 gi_uv(vec2 pixel) {
	return (pixel - vec2(gi.region.xy)) / vec2(gi.region.zw);
}

vec3 gi_unproject(mat4 inverse_projection, vec2 uv, float depth) {
	vec4 position = inverse_projection * vec4(uv * 2.0 - 1.0, depth, 1.0);
	return position.xyz / max(position.w, 1e-8);
}

vec3 gi_position(ivec2 pixel, float depth) {
	return gi_unproject(gi.inverse_projection, gi_uv(vec2(pixel) + 0.5), depth);
}

// World-space width of a full-resolution pixel. Unlike a percentage of Z,
// this follows the render size, projection and orthographic cameras.
float gi_pixel_size(float view_z) {
	float clip_w = gi.projection[2][3] == 0.0 ? 1.0 : abs(view_z);
	return 2.0 * clip_w * abs(gi.inverse_projection[1][1]) / float(gi.region.w);
}

float gi_plane_error(vec3 p, vec3 n, vec3 q, vec3 other_n) {
	vec3 delta = mat3(gi.inverse_view) * (q - p);
	return max(abs(dot(n, delta)), abs(dot(other_n, delta)));
}

uint gi_pack_surface(vec2 oct_normal, float roughness) {
	uvec2 oct = uvec2(round(clamp(oct_normal, 0.0, 1.0) * 4095.0));
	return oct.x | (oct.y << 12u) | (uint(round(clamp(roughness, 0.0, 1.0) * 255.0)) << 24u);
}

vec2 gi_previous_uv(ivec2 pixel, vec2 velocity) {
	return gi_uv(vec2(pixel) + 0.5) + velocity + (gi.jitter.zw - gi.jitter.xy) * 0.5;
}

ivec2 gi_previous_pixel(vec2 uv, int stride) {
	if (any(isnan(uv)) || any(lessThan(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0)))) {
		return ivec2(-1);
	}
	// Signal i represents full texel i * stride, not its whole stride block.
	vec2 pixel = vec2(gi.region.xy) + uv * vec2(gi.region.zw) - 0.5;
	ivec2 nearest = ivec2(floor(pixel / float(stride) + 0.5)) * stride;
	ivec2 last = (gi.region.xy + gi.region.zw - 1) / stride * stride;
	ivec2 first = (gi.region.xy + stride - 1) / stride * stride;
	return min(max(nearest, first), last);
}

bool gi_history_position(ivec2 pixel, uvec4 surface, vec2 previous_uv, out float depth, out vec3 expected) {
	vec3 current_view = gi_position(pixel, gi_depth(surface));
	vec4 previous_clip = gi.previous_view_projection * vec4(mat3(gi.inverse_view) * current_view, 1.0);
	if (previous_clip.w <= 0.0 || previous_clip.z < 0.0 || previous_clip.z > previous_clip.w) {
		return false;
	}
	depth = previous_clip.z / previous_clip.w;
	expected = gi_unproject(gi.previous_inverse_projection, previous_uv, depth);
	return true;
}

// RG16F velocity is previous minus current unjittered UV. It contains
// object motion (including skinning), but NOT the object's previous Z.
// A moving match can transport lighting, never a stationary quadrature ring.
bool gi_reprojection_match(uvec4 surface, vec3 normal, vec2 previous_uv, ivec2 previous_pixel,
		uvec4 previous, utexture2D history_geometry, float depth, vec3 expected, out bool depth_motion) {
	depth_motion = false;
	if (any(notEqual(surface.xy, previous.xy))) {
		return false;
	}
	vec3 previous_normal = gi_normal(previous);
	if (dot(normal, previous_normal) < 0.85) {
		return false;
	}
	vec2 tap_uv = gi_uv(vec2(previous_pixel) + 0.5);
	vec3 sampled = gi_unproject(gi.previous_inverse_projection, tap_uv, gi_depth(previous));
	vec3 previous_n = (gi.previous_inverse_projection * (gi.previous_view_projection * vec4(previous_normal, 0.0))).xyz;
	// The snapped texel can be a whole pixel away at half rate. At grazing
	// angles the corresponding Z change can exceed the old eight-pixel cap
	// even on a perfectly flat wall. Only allow the slope of that plane.
	vec3 snap = gi_unproject(gi.previous_inverse_projection, tap_uv, depth) - expected;
	float footprint = max(0.005, max(gi_pixel_size(expected.z), length(snap)));
	vec3 dz = gi.projection[2][3] == 0.0 ? vec3(0, 0, 1) : sampled / sampled.z;
	float slope = abs(dot(previous_n, snap)) / max(abs(dot(previous_n, dz)), 1.0 / 32.0);
	vec3 delta = sampled - expected;
	if (abs(dot(previous_n, delta)) <= footprint && abs(delta.z) <= 8.0 * footprint + slope) {
		return true;
	}
	// Only a renderer-marked moving owner may invalidate the static-depth
	// prediction. Bound changes of scale, then require a second full-rate
	// sample in the velocity footprint on the SAME previous tangent plane.
	// One isolated silhouette sample cannot justify a depth displacement.
	if (!gi_dynamic(surface) || abs(delta.z) > 0.1 * abs(expected.z) + slope) {
		return false;
	}
	vec2 coord = vec2(gi.region.xy) + previous_uv * vec2(gi.region.zw) - 0.5;
	ivec2 nearest = ivec2(floor(coord + 0.5));
	ivec2 witness = nearest;
	if (witness == previous_pixel) {
		vec2 fraction = coord - vec2(nearest);
		int axis = abs(fraction.x) > abs(fraction.y) ? 0 : 1;
		witness[axis] += fraction[axis] < 0.0 ? -1 : 1;
	}
	if (!gi_inside(witness)) {
		return false;
	}
	uvec4 neighbor = texelFetch(history_geometry, witness, 0);
	if (any(notEqual(neighbor.xy, surface.xy)) || dot(previous_normal, gi_normal(neighbor)) < 0.95) {
		return false;
	}
	vec3 other = gi_unproject(gi.previous_inverse_projection, gi_uv(vec2(witness) + 0.5), gi_depth(neighbor));
	depth_motion = abs(dot(previous_n, other - sampled)) <= footprint;
	return depth_motion;
}

bool gi_reprojection_valid(ivec2 pixel, uvec4 surface, vec2 previous_uv, ivec2 previous_pixel,
		uvec4 previous, utexture2D history_geometry, out bool depth_motion) {
	depth_motion = false;
	float depth;
	vec3 expected;
	return gi_has_owner(surface) && all(equal(surface.xy, previous.xy)) &&
			gi_history_position(pixel, surface, previous_uv, depth, expected) &&
			gi_reprojection_match(surface, gi_normal(surface), previous_uv, previous_pixel, previous, history_geometry, depth, expected, depth_motion);
}

uint gi_hash(uint n) {
	n = (n ^ (n >> 16u)) * 0x7feb352du;
	n = (n ^ (n >> 15u)) * 0x846ca68bu;
	return n ^ (n >> 16u);
}

float gi_random(uint seed) {
	return float(gi_hash(seed) >> 8u) * (1.0 / 16777216.0);
}

// Effective number of contributing directions: sum(Y)^2 / sum(Y^2).
// Soften batches dominated by one emitter, not bright hemispheres. Three
// equally bright contributions already retain full energy at any exposure.
float gi_local_ray_weight(vec3 sum, float sum_squared_luma) {
	float luma = dot(sum, GI_LUMA);
	float threshold = 3.0 * sum_squared_luma;
	return luma * luma >= threshold ? 1.0 : smoothstep(0.0, threshold, luma * luma);
}

// Compare straight radiance, not the checkerboard's premultiplied coverage.
float gi_signal_luma(vec4 value) {
	float luma = dot(value.rgb, GI_LUMA);
#ifdef MODE_SPECULAR
	luma /= max(value.a, 1e-6);
#endif
	return log2(1.0 + luma);
}

vec4 gi_broad_moments(vec4 local, float count) {
	float luma = log2(1.0 + dot(local.rgb, GI_LUMA) / max(local.a, 1e-6));
	return vec4(luma, luma * luma, count, gi.settings.x);
}
