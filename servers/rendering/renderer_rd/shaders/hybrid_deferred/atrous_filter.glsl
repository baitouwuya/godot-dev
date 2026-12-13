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
layout(push_constant, std430) uniform Params {
	int step_size;
} params;

void main() {
#ifdef MODE_SPECULAR
	ivec2 sig_pixel = gi_reflection_pixel();
#else
	ivec2 sig_pixel = ivec2(gl_GlobalInvocationID.xy);
#endif
	ivec2 size = imageSize(signal_out);
	if (any(greaterThanEqual(sig_pixel, size))) {
		return;
	}
	int scale = max(1, int(round(gi.settings.w)));
	ivec2 full_size = textureSize(geometry, 0);
	ivec2 pixel = min(sig_pixel * scale, full_size - 1);
	uvec4 surface = texelFetch(geometry, pixel, 0);
	vec4 center = texelFetch(signal_in, sig_pixel, 0);
	float roughness = gi_roughness(surface);
#ifdef MODE_SPECULAR
	bool filter_pixel = roughness > GI_MIRROR_ROUGHNESS && roughness < GI_ROUGH_REFLECTION_END &&
			float(params.step_size) <= mix(1.0, 8.0, smoothstep(0.08, GI_ROUGH_REFLECTION_START, roughness));
#else
	// An unsupported center is not a measurement of black. Only the first
	// (adjacent) stencil may fill it; wider steps must not jump an occluder.
	bool filter_pixel = center.a > 0.0 || params.step_size == 1;
#endif
	if (!gi_valid(surface) || !filter_pixel) {
		imageStore(signal_out, sig_pixel, center);
		return;
	}
	vec4 statistics = texelFetch(moments, sig_pixel, 0);
	float deviation = sqrt(max(0.0, statistics.y - statistics.x * statistics.x) + 0.012 + 0.055 / max(1.0, statistics.z));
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
	center.rgb *= center.a;
#endif
	float total = supported ? kernel[0] * kernel[0] : 0.0;
	vec4 sum = center * total;
	for (int y = -1; y <= 1; ++y) {
		for (int x = -1; x <= 1; ++x) {
			ivec2 tap_sig = sig_pixel + ivec2(x, y) * params.step_size;
			if ((x == 0 && y == 0) || any(lessThan(tap_sig, ivec2(0))) || any(greaterThanEqual(tap_sig, size))) {
				continue;
			}
			ivec2 tap = min(tap_sig * scale, full_size - 1);
			if (!gi_inside(tap)) {
				continue;
			}
			uvec4 neighbor = texelFetch(geometry, tap, 0);
			vec3 other = gi_position(tap, gi_depth(neighbor));
			vec3 other_normal = gi_normal(neighbor);
			float plane_error = gi_plane_error(position, normal, other, other_normal);
			float alignment = clamp(dot(normal, other_normal), 0.0, 1.0);
			bool hole_fill = false;
#ifndef MODE_SPECULAR
			hole_fill = !supported && params.step_size == 1 && gi_valid(neighbor) &&
					(all(equal(neighbor.xy, surface.xy)) || (!gi_dynamic(neighbor) && !gi_dynamic(surface)));
#endif
			float geom_weight;
			if (hole_fill) {
				vec3 delta = mat3(gi.inverse_view) * (other - position);
				geom_weight = gi_seam_weight(delta, normal, other_normal, tolerance, 2.0 * float(scale) * footprint);
				if (geom_weight <= 0.0) {
					continue;
				}
			} else {
				if (any(notEqual(neighbor.xy, surface.xy)) || plane_error >= tolerance || alignment < 0.85) {
					continue;
				}
				geom_weight = 1.0 - smoothstep(0.0, tolerance, plane_error);
			}
#ifdef MODE_SPECULAR
			if (!gi_same_lobe(roughness, gi_roughness(neighbor))) {
				continue;
			}
#endif
			vec4 sample_signal = texelFetch(signal_in, tap_sig, 0);
			// A low-confidence estimate must not gate a well-supported neighbor.
			float delta_luma = abs(gi_signal_luma(sample_signal) - center_luma) * min(center.a, sample_signal.a);
			float weight = kernel[abs(x)] * kernel[abs(y)] * geom_weight * exp2(-delta_luma / deviation);
#ifdef MODE_SPECULAR
			vec4 other_statistics = texelFetch(moments, tap_sig, 0);
			if (other_statistics.z == 0.0) {
				continue;
			}
			weight *= pow(alignment, mix(128.0, 24.0, roughness));
			weight *= exp2(-abs(roughness - gi_roughness(neighbor)) * 32.0);
			if (center.a > 0.0 && sample_signal.a > 0.0) {
				weight *= exp2(-abs(other_statistics.w - statistics.w) / max(0.2, statistics.w * roughness));
			}
			weight *= smoothstep(GI_MIRROR_ROUGHNESS, 0.22, roughness);
#else
			if (sample_signal.a <= 0.0) {
				continue;
			}
			weight *= hole_fill ? 1.0 : pow(alignment, 16.0);
			sample_signal.rgb *= sample_signal.a;
#endif
			sum += sample_signal * weight;
			total += weight;
		}
	}
#ifdef MODE_SPECULAR
	imageStore(signal_out, sig_pixel, total > 0.0 ? sum / total : vec4(0.0));
#else
	// Filter coverage once; only diffuse returns to straight RGB.
	imageStore(signal_out, sig_pixel, sum.a > 0.0 ? vec4(sum.rgb / sum.a, sum.a / total) : vec4(0.0));
#endif
}
