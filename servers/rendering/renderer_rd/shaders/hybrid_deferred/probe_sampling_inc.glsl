// Both spatial stages must reject the same occluders. Interpolate reciprocal
// view depth along the screen segment only for perspective projections.
bool probe_visible(ivec2 pixel, vec3 p, vec3 n, ivec2 anchor, vec3 q, vec3 other_n, vec2 depths, float tolerance, uvec2 owner) {
	if (abs(pixel.x - anchor.x) <= 2 && abs(pixel.y - anchor.y) <= 2) {
		return true;
	}
	bool ortho = gi.projection[2][3] == 0.0;
	float inv_pz = ortho ? 0.0 : 1.0 / p.z;
	float inv_qz = ortho ? 0.0 : 1.0 / q.z;
	mat3 inv_view_rot = mat3(gi.inverse_view);
	// Device Z is affine in 1/view_z (perspective) or view_z (ortho).
	// Reject samples behind the chord before reconstructing position.
	// An oblique near plane also depends on the rounded texel's XY.
	bool oblique = gi.projection[0][2] != 0.0 || gi.projection[1][2] != 0.0;
	for (int i = 1; i <= 3; ++i) {
		float t = float(i) * 0.25;
		ivec2 point = ivec2(round(mix(vec2(pixel), vec2(anchor), t)));
		float depth = texelFetch(hiz, point, 0).r;
		if (depth > (oblique ? 0.0 : mix(depths.x, depths.y, t))) {
			float ray_z = ortho ? mix(p.z, q.z, t) : 1.0 / mix(inv_pz, inv_qz, t);
			vec3 sample_position = gi_position(point, depth);
			// Rounding the segment to a texel shifts its depth, especially on
			// grazing floors. A nearer point on both planes is not a blocker.
			if (sample_position.z > ray_z + tolerance) {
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
