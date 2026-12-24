// MikkTSpace uses the unnormalized, interpolated frame. Ignore sampled Z
// because RG normal maps only store the signed tangent-plane components.
vec3 apply_normal_map(vec3 n, vec3 t, vec3 b, vec2 rg, float strength) {
	vec2 xy = rg * 2.0 - 1.0;
	float z = sqrt(max(0.0, 1.0 - dot(xy, xy)));
	return normalize(mix(n, t * xy.x + b * xy.y + n * z, strength));
}

// https://www.jp.square-enix.com/tech/library/pdf/ImprovedGeometricSpecularAA.pdf
float limit_normal_roughness(float roughness, vec3 dndu, vec3 dndv, float amount, float limit) {
	float variance = amount * (dot(dndu, dndu) + dot(dndv, dndv));
	float filtered = sqrt(min(1.0, roughness * roughness + min(2.0 * variance, limit)));
	// Very small roughness^4 can collapse to zero in the GGX equations.
	return filtered < 0.00000001 ? 0.0 : filtered;
}
