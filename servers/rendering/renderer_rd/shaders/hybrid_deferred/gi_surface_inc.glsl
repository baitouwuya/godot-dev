// Geometry history: stable owner ID, world-space oct normal, roughness and reverse depth.
const float GI_MIRROR_ROUGHNESS = 0.04;
const float GI_ROUGH_REFLECTION_START = 0.45;
const float GI_ROUGH_REFLECTION_END = 0.60;

vec3 gi_normal(uvec4 surface) {
	return oct_to_vec3(vec2(surface.z & 4095u, (surface.z >> 12u) & 4095u) * (2.0 / 4095.0) - 1.0);
}

float gi_roughness(uvec4 surface) {
	return float(surface.z >> 24u) / 255.0;
}

bool gi_same_lobe(float a, float b) {
	return abs(a - b) < 0.08 && (a <= GI_MIRROR_ROUGHNESS) == (b <= GI_MIRROR_ROUGHNESS) &&
			(a >= GI_ROUGH_REFLECTION_END) == (b >= GI_ROUGH_REFLECTION_END);
}

bool gi_valid(uvec4 surface) {
	return any(notEqual(surface.xy, uvec2(0)));
}

// Reverse Z is nonnegative. Its unused sign bit carries the clustered
// dynamic flag without sacrificing depth precision or any owner ID bits.
const uint GI_DYNAMIC_BIT = 0x80000000u;

float gi_depth(uvec4 surface) {
	return uintBitsToFloat(surface.w & ~GI_DYNAMIC_BIT);
}

bool gi_dynamic(uvec4 surface) {
	return (surface.w & GI_DYNAMIC_BIT) != 0u;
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
