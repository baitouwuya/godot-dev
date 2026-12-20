// Signal i lives at full texel 2*i. Gather on its own receiver plane,
// not by filtering device Z, owner IDs or incompatible reflection lobes.
vec2 gi_gather_half(texture2D radiance_diffuse, texture2D radiance_specular, utexture2D radiance_geometry,
		ivec2 pixel, ivec2 sig_size, uvec2 expected_id, bool dynamic_receiver, vec3 view_normal,
		vec3 vertex, vec2 viewport_pixel, mat4 inv_proj, float depth, float inverse_w, float roughness,
		inout vec4 gi_diffuse, inout vec4 gi_specular) {
	ivec2 base_sig = pixel / 2;
	ivec2 last = min(pixel & 1, sig_size - 1 - base_sig);
	bool broad = gi_broad_weight(roughness) >= 1.0;
	float tolerance = max(0.005, 2.0 * abs(inv_proj[1][1]) * viewport_pixel.y / inverse_w);
	float seam_radius = 4.0 * abs(inv_proj[1][1]) * viewport_pixel.y / inverse_w;
	mat3 world_to_view = mat3(scene_data_block.data.inv_view_matrix);
	vec4 diff_sum = vec4(0.0);
	vec4 spec_sum = vec4(0.0);
	float diff_weight = 0.0;
	float spec_weight = 0.0;
	// Two independent taps per pair. A 1x2 footprint pairs vertically;
	// a 2x2 footprint still accumulates both rows in raster order. Clamp
	// the second address even for the single-tap odd-size tail.
	ivec2 pair_step = last.x != 0 ? ivec2(1, 0) : ivec2(0, last.y);
	for (int row = 0; row <= min(last.x, last.y); ++row) {
		ivec2 first = base_sig + ivec2(0, row);
		ivec2 second = first + pair_step;
		uvec4 geometry_a = texelFetch(radiance_geometry, first * 2, 0);
		uvec4 geometry_b = texelFetch(radiance_geometry, second * 2, 0);
		vec4 diffuse_a = texelFetch(radiance_diffuse, first, 0);
		vec4 diffuse_b = texelFetch(radiance_diffuse, second, 0);
		vec4 specular_a = texelFetch(radiance_specular, first, 0);
		vec4 specular_b = texelFetch(radiance_specular, second, 0);
		for (int i = 0; i <= max(last.x, last.y); ++i) {
			ivec2 tap_full = (i == 0 ? first : second) * 2;
			uvec4 tap_geo = i == 0 ? geometry_a : geometry_b;
			if (!gi_valid(tap_geo)) {
				continue;
			}
			bool same_group = gi_spatial_match(expected_id, dynamic_receiver, tap_geo);
			if (!same_group && (gi_dynamic(tap_geo) || dynamic_receiver)) {
				continue;
			}
			vec3 tap_n = world_to_view * gi_normal(tap_geo);
			float alignment = dot(view_normal, tap_n);
			if (alignment < 0.0) {
				continue;
			}
			// h_tap/h_tap.w - h_center/h_center.w. Cancel the center
			// homogeneous term before dividing; only XY and device Z differ.
			vec2 ndc = vec2(tap_full - pixel) * (2.0 * viewport_pixel);
			vec4 dh = inv_proj[0] * ndc.x + inv_proj[1] * ndc.y + inv_proj[2] * (gi_depth(tap_geo) - depth);
			vec3 delta = (dh.xyz - vertex * dh.w) / max(inverse_w + dh.w, 1e-8);
			vec2 planes = vec2(dot(view_normal, delta), dot(tap_n, delta));
			float error = max(abs(planes.x), abs(planes.y));
			float tangent = (1.0 - smoothstep(0.0, tolerance, error)) * smoothstep(0.85, 1.0, alignment);
			float weight = same_group ? tangent : 0.0;
			if (weight < 1.0) {
				weight += (1.0 - weight) * gi_seam_weight(delta, planes, alignment, tolerance, seam_radius);
			}
			if (weight <= 0.0) {
				continue;
			}
			vec4 diffuse = i == 0 ? diffuse_a : diffuse_b;
			if (diffuse.a > 0.0) {
				diff_sum += diffuse * weight;
				diff_weight += weight;
			}
			float tap_roughness = gi_roughness(tap_geo);
			float spec_w = 0.0;
			if (broad && gi_broad_weight(tap_roughness) >= 1.0 && (same_group || tangent > 0.0)) {
				spec_w = weight;
			} else if (same_group && gi_same_lobe(roughness, tap_roughness)) {
				spec_w = tangent * (1.0 - smoothstep(0.0, GI_LOBE_TOLERANCE, abs(roughness - tap_roughness)));
			}
			if (spec_w > 0.0) {
				spec_sum += (i == 0 ? specular_a : specular_b) * spec_w;
				spec_weight += spec_w;
			}
		}
	}
	if (diff_weight > 0.0) {
		gi_diffuse = diff_sum / diff_weight;
	}
	if (spec_weight > 0.0) {
		gi_specular = spec_sum / spec_weight;
	}
	// A vanishing fraction of one compatible tap must not outweigh a
	// resident receiver face. One full tap is sufficient at texel centers.
	return min(vec2(diff_weight, spec_weight), vec2(1.0));
}

#ifndef DEFERRED_DIRECT
void gi_read_forward(texture2D diffuse_field, texture2D specular_field, utexture2D geometry_field,
		vec3 vertex, vec2 viewport_uv, vec2 viewport_pixel, mat4 inv_proj, float roughness,
		inout vec4 gi_diffuse, inout vec4 gi_specular) {
	ivec2 pixel = ivec2(gl_FragCoord.xy);
	ivec2 full_size = textureSize(geometry_field, 0);
	if (any(greaterThanEqual(uvec2(pixel), uvec2(full_size)))) {
		return;
	}
	uvec4 receiver = texelFetch(geometry_field, pixel, 0);
	if (!gi_valid(receiver) || gi_has_owner(receiver)) {
		return;
	}
	// MSAA selects the nearest sample. Reject another face at the same pixel
	// (also covers custom vertex/depth writes that missed the prepass).
	vec4 h = inv_proj * vec4(viewport_uv * 2.0 - 1.0, gi_depth(receiver), 1.0);
	float tolerance = max(0.005, 2.0 * abs(inv_proj[1][1]) * viewport_pixel.y / max(h.w, 1e-8));
	if (h.w <= 0.0 || abs(h.z / h.w - vertex.z) > tolerance) {
		return;
	}
	ivec2 sig_size = textureSize(diffuse_field, 0);
	if (all(equal(sig_size, full_size)) || all(equal(pixel & 1, ivec2(0)))) {
		ivec2 exact = all(equal(sig_size, full_size)) ? pixel : pixel / 2;
		gi_diffuse = texelFetch(diffuse_field, exact, 0);
		if (gi_same_lobe(roughness, gi_roughness(receiver))) {
			gi_specular = texelFetch(specular_field, exact, 0);
		}
	} else {
		gi_gather_half(diffuse_field, specular_field, geometry_field, pixel, sig_size, receiver.xy,
				gi_dynamic(receiver), mat3(scene_data_block.data.inv_view_matrix) * gi_normal(receiver),
				h.xyz / h.w, viewport_pixel, inv_proj, gi_depth(receiver), h.w, roughness, gi_diffuse, gi_specular);
	}
}
#endif
