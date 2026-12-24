// https://advances.realtimerendering.com/s2010/Kaplanyan-CryEngine3(SIGGRAPH%202010%20Advanced%20RealTime%20Rendering%20Course).pdf
vec3 encode24(vec3 v) {
	// Unsigned normal (handles most symmetry)
	vec3 vNormalUns = abs(v);
	// Get the major axis for our collapsed cubemap lookup
	float maxNAbs = max(vNormalUns.z, max(vNormalUns.x, vNormalUns.y));
	// Get the collapsed cubemap texture coordinates
	vec2 vTexCoord = vNormalUns.z < maxNAbs ? (vNormalUns.y < maxNAbs ? vNormalUns.yz : vNormalUns.xz) : vNormalUns.xy;
	vTexCoord /= maxNAbs;
	vTexCoord = vTexCoord.x < vTexCoord.y ? vTexCoord.yx : vTexCoord.xy;
	// Stretch:
	vTexCoord.y /= vTexCoord.x;
	float fFittingScale = textureLod(sampler2D(best_fit_normal_texture, SAMPLER_NEAREST_CLAMP), vTexCoord, 0.0).r;
	// Make vector touch unit cube
	vec3 result = v / maxNAbs;
	// scale the normal to get the best fit
	result *= fFittingScale;
	return result;
}

// The high half of alpha marks dynamic receivers. Both paths encode
// prepass roughness before the opaque pass applies its specular AA.
vec4 pack_normal_roughness(vec3 normal, float roughness, uint flags) {
	float packed = roughness * (127.0 / 255.0);
	return vec4(encode24(normal) * 0.5 + 0.5, bool(flags & INSTANCE_FLAGS_DYNAMIC) ? 1.0 - packed : packed);
}
