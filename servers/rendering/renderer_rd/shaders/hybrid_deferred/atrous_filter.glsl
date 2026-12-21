#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

#include "../oct_inc.glsl"
#include "radiance_gi_inc.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 1) uniform utexture2D geometry;
layout(set = 0, binding = 2) uniform texture2D signal_in;
layout(set = 0, binding = 3) uniform texture2D moments;
layout(rgba16f, set = 0, binding = 4) uniform restrict writeonly image2D signal_out;
#ifndef MODE_SPECULAR
layout(set = 0, binding = 5) uniform texture2D broad_in;
layout(rgba16f, set = 0, binding = 6) uniform restrict writeonly image2D broad_out;
#endif
layout(push_constant, std430) uniform Params {
	int step_size;
} params;

#ifndef MODE_SPECULAR
// Share the full-precision geometry for strides 1, 2 and 4. The two
// wider cross stencils have little or no reuse within an 8x8 group.
const int TILE_RADIUS = 4;
const int TILE_EDGE = 8 + 2 * TILE_RADIUS;
shared uint need_geometry;
shared uvec4 surfaces[TILE_EDGE * TILE_EDGE];
#endif

void main() {
#ifdef MODE_SPECULAR
	ivec2 sig_pixel = gi_reflection_pixel();
#else
	ivec2 sig_pixel = ivec2(gl_GlobalInvocationID.xy);
#endif
	ivec2 size = imageSize(signal_out);
	int scale = max(1, int(round(gi.settings.w)));
	ivec2 full_size = textureSize(geometry, 0);
#ifndef MODE_SPECULAR
	int radius = params.step_size;
	bool tiled = radius <= TILE_RADIUS;
	int pitch = 8 + 2 * radius;
	ivec2 local = ivec2(gl_LocalInvocationID.xy) + radius;
	int center_index = local.y * pitch + local.x;
	vec4 statistics = texelFetch(moments, min(sig_pixel, size - 1), 0);
	float variance = max(0.0, statistics.y - statistics.x * statistics.x);
	// Fade out only wide stencils. The variance of FP16 log moments has
	// a rounding floor proportional to the second moment. Cap it for HDR.
	if (radius > 1) {
		float limit = clamp(statistics.y * 0.002, 0.0005, 0.0025);
		variance *= 1.0 - statistics.w * (1.0 - smoothstep(limit, limit * 2.0, variance));
	}
	// The vote controls halo traffic only, never which pixels are filtered.
	// Clipped lanes also participate in every workgroup barrier.
	if (tiled && radius > 1) {
		if (gl_LocalInvocationIndex == 0u) {
			need_geometry = 0u;
		}
		barrier();
		if (variance > 0.0) {
			atomicOr(need_geometry, 1u);
		}
		barrier();
	}
	if (tiled) {
		if (radius == 1 || need_geometry != 0u) {
			ivec2 origin = ivec2(gl_WorkGroupID.xy) * 8 - radius;
			for (int i = int(gl_LocalInvocationIndex); i < pitch * pitch; i += 64) {
				ivec2 coord = origin + ivec2(i % pitch, i / pitch);
				if (all(lessThan(uvec2(coord), uvec2(size)))) {
					surfaces[i] = texelFetch(geometry, coord * scale, 0);
				}
			}
		}
		barrier();
	}
#endif
	if (any(greaterThanEqual(sig_pixel, size))) {
		return;
	}
	ivec2 pixel = min(sig_pixel * scale, full_size - 1);
#ifdef MODE_SPECULAR
	uvec4 surface = texelFetch(geometry, pixel, 0);
	float roughness = gi_roughness(surface);
	if (!gi_valid(surface) || gi_broad_weight(roughness) >= 1.0) {
		return;
	}
#endif
	vec4 center = texelFetch(signal_in, sig_pixel, 0);
#ifdef MODE_SPECULAR
	bool filter_pixel = roughness > GI_MIRROR_ROUGHNESS &&
			float(params.step_size) <= mix(1.0, 8.0, gi_broad_weight(roughness));
	if (!filter_pixel) {
		imageStore(signal_out, sig_pixel, center);
		return;
	}
	vec4 statistics = texelFetch(moments, sig_pixel, 0);
	float variance = max(0.0, statistics.y - statistics.x * statistics.x);
#else
	vec4 broad = texelFetch(broad_in, sig_pixel, 0);
	// The adjacent pass still repairs holes. Wider taps cannot fill them.
	if (radius > 1 && (variance == 0.0 || center.a <= 0.0)) {
		imageStore(signal_out, sig_pixel, center);
		imageStore(broad_out, sig_pixel, broad);
		return;
	}
	uvec4 surface = tiled ? surfaces[center_index] : texelFetch(geometry, pixel, 0);
	if (!gi_valid(surface)) {
		imageStore(signal_out, sig_pixel, center);
		imageStore(broad_out, sig_pixel, broad);
		return;
	}
#endif
	float deviation = sqrt(variance + 0.012 + 0.055 / max(1.0, statistics.z));
	float center_luma = gi_signal_luma(center);
	vec3 position = gi_position(pixel, gi_depth(surface));
	vec3 normal = gi_normal(surface);
	float footprint = gi_pixel_size(position.z);
	float tolerance = max(0.005, footprint);
	const float kernel[2] = float[2](0.5, 0.25);
#ifdef MODE_SPECULAR
	bool supported = statistics.z > 0.0;
#else
	bool supported = center.a > 0.0;
#endif
	float total = supported ? kernel[0] * kernel[0] : 0.0;
	vec4 sum = center * total;
	mat3 inv_view_rotation = mat3(gi.inverse_view);
#ifndef MODE_SPECULAR
	vec4 broad_sum = broad * total;
	float step_size = float(params.step_size);
	float exponent = -1.0 / deviation;
	float variance_scale = variance / (deviation * deviation);
#endif
	for (int y = -1; y <= 1; ++y) {
		for (int x = -1; x <= 1; ++x) {
#ifndef MODE_SPECULAR
			// Wide passes correct low frequencies only. A cross stencil avoids
			// diagonal jumps across silhouettes and halves their tap count.
			if (params.step_size > 1 && x != 0 && y != 0) {
				continue;
			}
#endif
			ivec2 tap_sig = sig_pixel + ivec2(x, y) * params.step_size;
			if ((x == 0 && y == 0) || any(lessThan(tap_sig, ivec2(0))) || any(greaterThanEqual(tap_sig, size))) {
				continue;
			}
			ivec2 tap = min(tap_sig * scale, full_size - 1);
			if (!gi_inside(tap)) {
				continue;
			}
#ifdef MODE_SPECULAR
			uvec4 neighbor = texelFetch(geometry, tap, 0);
#else
			int tap_index = center_index + (x + pitch * y) * radius;
			uvec4 neighbor = tiled ? surfaces[tap_index] : texelFetch(geometry, tap, 0);
#endif
			if (!gi_valid(neighbor)) {
				continue; // Zero ID also identifies forward receivers; depth distinguishes empty taps.
			}
			bool same_group = gi_spatial_match(surface.xy, gi_dynamic(surface), neighbor);
			bool hole_fill = false;
#ifndef MODE_SPECULAR
			hole_fill = !supported && params.step_size == 1 &&
					(same_group || (!gi_dynamic(neighbor) && !gi_dynamic(surface)));
#endif
			if (!same_group && !hole_fill) {
				continue;
			}
			vec3 other_normal = gi_normal(neighbor);
			float alignment = min(dot(normal, other_normal), 1.0);
			if (!hole_fill && alignment < 0.85) {
				continue;
			}
			vec3 delta = inv_view_rotation * (gi_position(tap, gi_depth(neighbor)) - position);
			vec2 planes = vec2(dot(normal, delta), dot(other_normal, delta));
			float geom_weight;
			if (hole_fill) {
				geom_weight = gi_seam_weight(delta, planes, alignment, tolerance, 2.0 * float(scale) * footprint);
				if (geom_weight <= 0.0) {
					continue;
				}
			} else {
				float plane_error = max(abs(planes.x), abs(planes.y));
				if (plane_error >= tolerance) {
					continue;
				}
				geom_weight = 1.0 - smoothstep(0.0, tolerance, plane_error);
			}
#ifdef MODE_SPECULAR
			if (gi_broad_weight(gi_roughness(neighbor)) >= 1.0 || !gi_same_lobe(roughness, gi_roughness(neighbor))) {
				continue;
			}
#endif
			vec4 sample_signal = texelFetch(signal_in, tap_sig, 0);
			// A low-confidence estimate must not gate a well-supported neighbor.
			float weight = kernel[abs(x)] * kernel[abs(y)] * geom_weight;
#ifdef MODE_SPECULAR
			float delta_luma = abs(gi_signal_luma(sample_signal) - center_luma) * min(1.0, min(center.a, sample_signal.a));
			weight *= exp2(-delta_luma / deviation);
			vec4 other_statistics = texelFetch(moments, tap_sig, 0);
			if (other_statistics.z == 0.0) {
				continue;
			}
			weight *= pow(alignment, mix(128.0, 24.0, roughness));
			weight *= exp2(-abs(roughness - gi_roughness(neighbor)) * 32.0);
			if (center.a > 0.0 && sample_signal.a > 0.0) {
				weight *= exp2(-abs(other_statistics.w - statistics.w) / max(0.2, statistics.w * roughness));
			}
			if (!supported) {
				if (sample_signal.a <= 0.0 || params.step_size > 1) {
					continue;
				}
				sample_signal.rgb = min(sample_signal.rgb * (center.a / sample_signal.a), vec3(65504.0));
				sample_signal.a = center.a;
			}
			weight *= smoothstep(GI_MIRROR_ROUGHNESS, 0.22, roughness);
#else
			if (sample_signal.a <= 0.0) {
				continue;
			}
			if (supported) {
				// Diffuse coverage and luma are independent stop terms; combine
				// their exponents instead of evaluating two transcendental ops.
				float difference = abs(sample_signal.a - center.a);
				float delta_luma = abs(gi_signal_luma(sample_signal) - center_luma);
				float n2 = alignment * alignment;
				float n4 = n2 * n2;
				float n8 = n4 * n4;
				weight *= n8 * n8 * exp2((difference * step_size + delta_luma) * exponent);
				if (params.step_size > 1) {
					weight *= variance_scale;
				}
			}
			broad_sum += texelFetch(broad_in, tap_sig, 0) * weight;
#endif
			sum += sample_signal * weight;
			total += weight;
		}
	}
	imageStore(signal_out, sig_pixel, total > 0.0 ? sum / total : center);
#ifndef MODE_SPECULAR
	imageStore(broad_out, sig_pixel, total > 0.0 ? broad_sum / total : broad);
#endif
}
