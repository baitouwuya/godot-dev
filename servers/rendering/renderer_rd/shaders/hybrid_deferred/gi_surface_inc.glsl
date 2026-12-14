// Geometry history: stable owner ID, world-space oct normal, roughness and reverse depth.
const float GI_MIRROR_ROUGHNESS = 0.04;
const float GI_LOBE_TOLERANCE = 0.08;

// Transition from the narrow VNDF estimator to probe L0/L1 as GGX alpha
// widens. The tile cutoff is only an optimization at zero narrow weight.
float gi_broad_weight(float roughness) {
	return smoothstep(0.0, 0.5, roughness * roughness);
}

// Diffuse Color Boost is a transport-only material remap, not exposure.
// Apply it before capture quantization and identically in screen feedback.
// Black stays black. Conductors and the dielectric F0 are not brightened.
vec3 gi_transport_reflectance(vec3 albedo, float metallic, float specular, float roughness) {
	const float diffuse_color_boost = 1.5;
	vec3 base = clamp(albedo, vec3(0.0), vec3(1.0));
	vec3 diffuse = pow(base, vec3(1.0 / diffuse_color_boost));
	float dielectric = 1.0 - clamp(metallic, 0.0, 1.0);
#ifdef SPECULAR_DISABLED
	return diffuse * dielectric;
#else
	float s = clamp(specular, 0.0, 1.0);
	vec3 broad = mix(base, mix(diffuse, vec3(1.0), 0.16 * s * s), dielectric);
	return mix(diffuse * dielectric, broad, gi_broad_weight(clamp(roughness, 0.0, 1.0)));
#endif
}

// Both routes already iterate the Neumann series. Bound only the recursive
// coefficient, not the first reflection or emission; never sum it twice.
vec3 gi_recursive_reflectance(vec3 reflectance, float bounce_intensity) {
	return min(reflectance * bounce_intensity, vec3(0.89));
}

// Diffuse is straight E/pi; zero alpha is invalid. The remaining interval
// encodes geometric hemisphere coverage independently of radiance/luma.
float gi_coverage(vec4 diffuse) {
	return clamp(diffuse.a - 1.0, 0.0, 1.0);
}

vec3 gi_normal(uvec4 surface) {
	return oct_to_vec3(vec2(surface.z & 4095u, (surface.z >> 12u) & 4095u) * (2.0 / 4095.0) - 1.0);
}

float gi_roughness(uvec4 surface) {
	return float(surface.z >> 24u) / 255.0;
}

bool gi_same_lobe(float a, float b) {
	return abs(a - b) < GI_LOBE_TOLERANCE && (a <= GI_MIRROR_ROUGHNESS) == (b <= GI_MIRROR_ROUGHNESS);
}

// Positive depth makes a receiver. Only a real G-buffer owner supplies
// motion, stable identity and outgoing radiance for screen-space history.
bool gi_has_owner(uvec4 surface) {
	return any(notEqual(surface.xy, uvec2(0)));
}

// Reverse Z is nonnegative. Its unused sign bit carries the clustered
// dynamic flag without sacrificing depth precision or any owner ID bits.
const uint GI_DYNAMIC_BIT = 0x80000000u;

float gi_depth(uvec4 surface) {
	return uintBitsToFloat(surface.w & ~GI_DYNAMIC_BIT);
}

bool gi_valid(uvec4 surface) {
	return gi_depth(surface) > 0.0;
}

bool gi_dynamic(uvec4 surface) {
	return (surface.w & GI_DYNAMIC_BIT) != 0u;
}

// Ownerless prepass samples may share spatial support only within the same
// motion class. Callers must still test both tangent planes and normals.
bool gi_spatial_match(uvec2 owner, bool moving, uvec4 tap) {
	return all(equal(owner, tap.xy)) && (gi_has_owner(tap) || moving == gi_dynamic(tap));
}

// A bevel can meet either tangent plane, or turn between the two. A
// parallel step has both signed offsets on the same side: reject it once
// the gap exceeds a pixel. All arguments are in world space and metres.
float gi_seam_weight(vec3 delta, vec3 n, vec3 other_n, float footprint, float radius) {
	float alignment = dot(n, other_n);
	float distance_squared = dot(delta, delta);
	if (alignment < 0.0 || distance_squared >= radius * radius) {
		return 0.0;
	}
	float a = dot(n, delta);
	float b = dot(other_n, delta);
	float gap = a * b > 0.0 ? min(abs(a), abs(b)) : 0.0;
	return (1.0 - smoothstep(0.0, footprint, gap)) * (1.0 - distance_squared / (radius * radius)) *
			(0.5 + 0.5 * alignment);
}
