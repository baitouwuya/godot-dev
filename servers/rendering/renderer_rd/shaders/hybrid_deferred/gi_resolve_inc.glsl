// Both raster paths reconstruct the same sparse field. Signal alpha is
// zero or 1 + blockage for diffuse, premultiplied hit coverage for reflections.
void gi_gather_half(texture2D radiance_diffuse, texture2D radiance_specular, utexture2D radiance_geometry,
		ivec2 pixel, ivec2 sig_size, uvec2 expected_id, bool dynamic_receiver, vec3 world_normal,
		vec3 vertex, vec2 viewport_uv, vec2 viewport_pixel, mat4 inv_proj, float inverse_w, float roughness,
		inout vec4 gi_diffuse, inout vec4 gi_specular, inout bool spec_supported) {
	// Signal texel i was traced at full texel 2*i. Test both tangent
	// planes in metres, not relative errors in nonlinear reverse depth.
	ivec2 base_sig = pixel / 2;
	// On the 2x lattice all nonzero taps have equal bilinear weight.
	// Cancel that factor in both the average and the support threshold.
	// Do not count a clamped border tap twice: it would artificially
	// strengthen weak plane support at the edge of even-sized viewports.
	ivec2 last = min(pixel & 1, sig_size - 1 - base_sig);
	bool broad = gi_broad_weight(roughness) >= 1.0;
	float tolerance = max(0.005, 2.0 * abs(inv_proj[1][1]) * viewport_pixel.y / inverse_w);
	vec4 diff_sum = vec4(0.0);
	vec4 spec_sum = vec4(0.0);
	float diff_weight = 0.0;
	float spec_weight = 0.0;
	vec4 seam_diff_sum = vec4(0.0);
	float seam_diff_weight = 0.0;
	vec4 seam_spec_sum = vec4(0.0);
	float seam_spec_weight = 0.0;
	float seam_radius = 4.0 * abs(inv_proj[1][1]) * viewport_pixel.y / inverse_w;
	for (int dy = 0; dy <= last.y; ++dy) {
		for (int dx = 0; dx <= last.x; ++dx) {
			ivec2 tap_sig = base_sig + ivec2(dx, dy);
			ivec2 tap_full = tap_sig * 2;
			uvec4 tap_geo = texelFetch(radiance_geometry, tap_full, 0);
			bool same_group = gi_spatial_match(expected_id, dynamic_receiver, tap_geo);
			if (!gi_valid(tap_geo) || (!same_group && (gi_dynamic(tap_geo) || dynamic_receiver))) {
				continue;
			}
			vec3 tap_n = gi_normal(tap_geo);
			float alignment = dot(world_normal, tap_n);
			if (alignment < 0.0) {
				continue; // Neither a tangent nor a seam can accept this tap.
			}
			vec2 tap_uv = viewport_uv + vec2(tap_full - pixel) * viewport_pixel;
			vec4 tap_h = inv_proj * vec4(tap_uv * 2.0 - 1.0, gi_depth(tap_geo), 1.0);
			vec3 tap_view = tap_h.xyz / max(tap_h.w, 1e-8);
			vec3 delta = vec4(tap_view - vertex, 0.0) * scene_data_block.data.inv_view_matrix;
			float error = max(abs(dot(world_normal, delta)), abs(dot(tap_n, delta)));
			vec4 td = texelFetch(radiance_diffuse, tap_sig, 0);
			float sw = float(td.a > 0.0) * gi_seam_weight(delta, world_normal, tap_n, tolerance, seam_radius);
			seam_diff_sum += td * sw;
			seam_diff_weight += sw;
			float tap_roughness = gi_roughness(tap_geo);
			bool tangent = alignment > 0.85 && error < tolerance;
			// A coplanar static seam can share broad, premultiplied local
			// transport. Moving silhouettes and sharp lobes still require ID.
			bool broad_seam = sw > 0.0 && broad && (same_group || tangent) && gi_broad_weight(tap_roughness) >= 1.0;
			bool matching_lobe = same_group && tangent && gi_same_lobe(roughness, tap_roughness);
			vec4 ts = vec4(0.0);
			if (broad_seam || matching_lobe) {
				ts = texelFetch(radiance_specular, tap_sig, 0);
			}
			if (broad_seam) {
				seam_spec_sum += ts * sw;
				seam_spec_weight += sw;
			}
			if (!same_group || !tangent) {
				continue;
			}
			float w = smoothstep(0.85, 1.0, alignment) * (1.0 - smoothstep(0.0, tolerance, error));
			if (td.a > 0.0) {
				diff_sum += td * w;
				diff_weight += w;
			}
			if (matching_lobe) {
				// Let support fall continuously toward the lobe boundary; do
				// not smear a nearby sharp highlight over the rough receiver.
				float weight = w * (1.0 - smoothstep(0.0, GI_LOBE_TOLERANCE, abs(roughness - tap_roughness)));
				spec_sum += ts * weight;
				spec_weight += weight;
			}
		}
	}
	// As in probe integration, keep a fully supported nearest tap
	// authoritative and blend weak support before normalizing it.
	float residual = 1.0 - smoothstep(0.0, 1.0, diff_weight);
	float support = diff_weight + residual * seam_diff_weight;
	if (support > 0.0) {
		gi_diffuse = (diff_sum + residual * seam_diff_sum) / support;
	}
	float spec_residual = 1.0 - smoothstep(0.0, 1.0, spec_weight);
	float spec_support = spec_weight + spec_residual * seam_spec_weight;
	if (spec_support > 0.0) {
		gi_specular = (spec_sum + spec_residual * seam_spec_sum) / spec_support;
		spec_supported = true;
	}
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
	bool spec_supported = false;
	if (all(equal(sig_size, full_size)) || all(equal(pixel & 1, ivec2(0)))) {
		ivec2 exact = all(equal(sig_size, full_size)) ? pixel : pixel / 2;
		gi_diffuse = texelFetch(diffuse_field, exact, 0);
		if (gi_same_lobe(roughness, gi_roughness(receiver))) {
			gi_specular = texelFetch(specular_field, exact, 0);
		}
	} else {
		gi_gather_half(diffuse_field, specular_field, geometry_field, pixel, sig_size, receiver.xy,
				gi_dynamic(receiver), gi_normal(receiver), vertex, viewport_uv, viewport_pixel, inv_proj,
				h.w, roughness, gi_diffuse, gi_specular, spec_supported);
	}
}
#endif
