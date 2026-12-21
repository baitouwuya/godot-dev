#ifdef PROBE_RAY_COUNT
layout(set = 0, binding = 11) uniform texture2DArray previous_guide;
layout(rgba8, set = 0, binding = 12) uniform restrict writeonly image2DArray next_guide;

shared vec4 guide_rows[4];
shared uint peak[16];

// One byte per bin, eight steps per stop. Only the proposal is quantized.
// Keep a decaying peak: a small emitter need not be hit on every frame.
void load_guide(uint lane, int count, ivec3 site) {
	if (lane < 4u) {
		vec4 row = vec4(0.0);
		if (count > 1) {
			row = texelFetch(previous_guide, site + ivec3(0, 0, lane), 0);
		}
		guide_rows[lane] = exp2(row * (255.0 / 8.0) - 16.0);
	}
	if (lane < 16u) {
		peak[lane] = 0u;
	}
}

void store_guide(uint lane, ivec3 site) {
	if (lane < 4u) {
		uint i = 4u * lane;
		vec4 recent = uintBitsToFloat(uvec4(peak[i], peak[i + 1u], peak[i + 2u], peak[i + 3u]));
		vec4 value = max(recent, guide_rows[lane] * exp2(-0.25));
		imageStore(next_guide, site + ivec3(0, 0, lane), (log2(value) + 16.0) * (8.0 / 255.0));
	}
}

// Invert four intervals, leaving the conditional coordinate within the bin.
int sample_interval(vec4 mass, inout float u) {
	vec3 cdf = vec3(mass.x, mass.x + mass.y, mass.x + mass.y + mass.z);
	int index = int(u >= cdf.x) + int(u >= cdf.y) + int(u >= cdf.z);
	u -= vec4(0.0, cdf)[index];
	return index;
}

vec3 sample_probe(uint lane, uint seed, out uint bin, out float weight) {
	// Cosine sampling already covers the diffuse background. Spend the
	// second half of the budget on peaks only, retaining a uniform UV floor.
	// Reserve the guide for directions above three times mean luminance.
	float threshold = dot(guide_rows[0] + guide_rows[1] + guide_rows[2] + guide_rows[3], vec4(3.0 / 16.0));
	vec4 rows;
	for (int y = 0; y < 4; ++y) {
		rows[y] = dot(max(guide_rows[y] - threshold, vec4(0.0)), vec4(1.0));
	}
	float total = dot(rows, vec4(1.0));
	// Add 1/63 of the peak mass, i.e. 1/64 of the final PDF. An empty
	// or low-contrast guide keeps the entire stratified cosine budget.
	float floor_mass = total / (63.0 * 16.0);
	rows += 4.0 * floor_mass;
	total += 16.0 * floor_mass;
	uint cosine_count = total > 0.0 ? PROBE_RAY_COUNT / 2u : PROBE_RAY_COUNT;
	vec2 shift = vec2(gi_random(seed), gi_random(seed ^ 0x9e3779b9u));
	vec3 w;
	ivec2 cell;
	if (lane < cosine_count) {
		const uint rings = 4u;
		uint ring = lane % rings;
		float r2 = (float(ring) + shift.x) / float(rings);
		float phi = 2.0 * GI_PI * fract((float(lane / rings) + shift.y) / float(cosine_count / rings) + float(ring) * 0.618033989);
		w = vec3(sqrt(r2) * vec2(cos(phi), sin(phi)), sqrt(1.0 - r2));
		vec2 uv = vec2(w.x + w.y, w.x - w.y) / dot(abs(w), vec3(1.0));
		cell = clamp(ivec2(2.0 * uv + 2.0), ivec2(0), ivec2(3));
	} else {
		// Stratify the CDF, reusing the residual as uniform X in the
		// selected bin. A separately shifted golden sequence supplies Y.
		float i = float(lane - cosine_count);
		float u = (i + shift.x) * (total / float(cosine_count));
		cell.y = sample_interval(rows, u);
		vec4 row = max(guide_rows[cell.y] - threshold, vec4(0.0)) + floor_mass;
		cell.x = sample_interval(row, u);
		vec2 xi = vec2(clamp(u / row[cell.x], 0.0, 1.0), fract(i * 0.618033989 + shift.y));
		vec2 uv = (vec2(cell) + xi) * 0.5 - 1.0;
		w = oct_to_vec3(0.5 * vec2(uv.x + uv.y, uv.x - uv.y));
	}
	bin = uint(cell.y * 4 + cell.x);
	weight = 1.0;
	if (total > 0.0) {
		float probability = (max(guide_rows[cell.y][cell.x] - threshold, 0.0) + floor_mass) / total;
		// For unit-square UV, the folded diamond before normalization
		// has |det(v, dv/dU, dv/dV)| = 2. Hence dOmega/dUV = 2/|v|^3,
		// and |v| = 1/||w||_1. Each cell has UV area 1/16.
		float l1 = dot(abs(w), vec3(1.0));
		float jacobian = 2.0 * l1 * l1 * l1;
		float p_cos = w.z / GI_PI;
		float p_rad = 16.0 * probability / jacobian;
		// Balance heuristic for equal counts; weight is bounded by two.
		weight = p_cos / (0.5 * p_cos + 0.5 * p_rad);
	}
	return w;
}

#else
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

#endif
