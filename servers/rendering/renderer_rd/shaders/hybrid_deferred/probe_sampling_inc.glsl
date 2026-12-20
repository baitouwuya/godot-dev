// Both spatial stages must reject the same occluders. Interpolate reciprocal
// view depth along the screen segment only for perspective projections.
bool probe_visible(ivec2 pixel, vec3 p, vec3 n, ivec2 anchor, vec3 q, vec3 other_n, vec2 depths, float tolerance, uvec2 owner) {
	if (abs(pixel.x - anchor.x) <= 2 && abs(pixel.y - anchor.y) <= 2) {
		return true;
	}
	float clip_z_slope = gi.projection[2][2];
	float clip_w_slope = gi.projection[2][3];
	float clip_w_offset = gi.projection[3][3];
	float inv_pw = 1.0 / (clip_w_slope * p.z + clip_w_offset);
	float inv_qw = 1.0 / (clip_w_slope * q.z + clip_w_offset);
	mat3 inv_view_rot = mat3(gi.inverse_view);
	// On a perspective or ortho chord, device Z and reciprocal W are
	// affine in screen t. Compare to projected (ray_z + tolerance) without
	// unprojecting each witness. Leave the oblique case to the view-Z test.
	bool oblique = gi.projection[0][2] != 0.0 || gi.projection[1][2] != 0.0;
	// Issue the three independent reads together. Most segments need no
	// reconstruction; only walk witnesses which might occlude the chord.
	const vec3 steps = vec3(0.25, 0.5, 0.75);
	ivec2 a = ivec2(round(mix(vec2(pixel), vec2(anchor), steps.x)));
	ivec2 b = ivec2(round(mix(vec2(pixel), vec2(anchor), steps.y)));
	ivec2 c = ivec2(round(mix(vec2(pixel), vec2(anchor), steps.z)));
	vec3 samples = vec3(texelFetch(hiz, a, 0).r, texelFetch(hiz, b, 0).r, texelFetch(hiz, c, 0).r);
	vec3 chord = mix(vec3(depths.x), vec3(depths.y), steps);
	vec3 dz_over_w = tolerance * mix(vec3(inv_pw), vec3(inv_qw), steps);
	vec3 w_ratio = 1.0 + clip_w_slope * dz_over_w;
	bvec3 nearer = greaterThan((samples - chord) * w_ratio, (clip_z_slope - clip_w_slope * chord) * dz_over_w);
	if (!oblique && !any(nearer)) {
		return true;
	}
	for (int i = 0; i < 3; ++i) {
		float depth = samples[i];
		if (depth > 0.0 && (oblique || (w_ratio[i] > 0.0 && nearer[i]))) {
			float t = steps[i];
			ivec2 point = i == 0 ? a : (i == 1 ? b : c);
			vec3 sample_position = gi_position(point, depth);
			// Rounding the segment to a texel shifts its depth, especially on
			// grazing floors. A nearer point on both planes is not a blocker.
			float ray_z = clip_w_slope == 0.0 ? mix(p.z, q.z, t) : 1.0 / mix(1.0 / p.z, 1.0 / q.z, t);
			if (!oblique || sample_position.z > ray_z + tolerance) {
				vec3 from_p = inv_view_rot * (sample_position - p);
				vec3 from_q = inv_view_rot * (sample_position - q);
				vec2 planes = vec2(dot(n, from_p), dot(other_n, from_q));
				if (max(abs(planes.x), abs(planes.y)) > tolerance) {
					// A convex surface lies in front of its chord but behind both
					// tangent planes. Require continuity of the owner and normal
					// cone; a foreground silhouette must still reject the tap.
					if (max(planes.x, planes.y) > tolerance || all(equal(owner, uvec2(0)))) {
						return false;
					}
					uvec4 between = texelFetch(geometry, point, 0);
					if (any(notEqual(between.xy, owner)) || dot(gi_normal(between), n + other_n) < 1.0 + dot(n, other_n)) {
						return false;
					}
				}
			}
		}
	}
	return true;
}

// The constant term is defined at the anchor normal, not at the origin.
vec4 probe_evaluate(vec4 l0, vec4 l1x, vec4 l1y, vec4 l1z, vec3 dn) {
	return max(vec4(0.0), l0 + 1.5 * (l1x * dn.x + l1y * dn.y + l1z * dn.z));
}
