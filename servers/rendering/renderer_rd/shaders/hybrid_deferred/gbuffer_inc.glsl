// Include oct_inc.glsl first. Both normals are view-space. vec3_to_oct already
// returns UNORM; only the decoder needs a conversion to signed coordinates.
vec4 gbuffer_pack_normals(vec3 shading, vec3 geometric) {
	return vec4(vec3_to_oct(shading), vec3_to_oct(geometric));
}

void gbuffer_unpack_normals(vec4 enc, out vec3 shading, out vec3 geometric) {
	vec4 oct_signed = enc * 2.0 - 1.0;
	shading = oct_to_vec3(oct_signed.xy);
	geometric = oct_to_vec3(oct_signed.zw);
}

// Gamma-2 sqrt encoding preserves dark-albedo precision inside RGBA8_UNORM.
vec4 gbuffer_pack_albedo_metallic(vec3 albedo, float metallic) {
	return vec4(sqrt(clamp(albedo, vec3(0.0), vec3(1.0))), clamp(metallic, 0.0, 1.0));
}

void gbuffer_unpack_albedo_metallic(vec4 enc, out vec3 albedo, out float metallic) {
	albedo = enc.rgb * enc.rgb;
	metallic = enc.a;
}

// Store the old unsigned R11G11B10F payload beside the integer owner. The
// 5-bit exponents have the same bias as half. Truncate the significands
// directly (including subnormals) rather than rounding through FP16 first.
uint gbuffer_pack_emission(vec3 rgb) {
	vec3 e = clamp(rgb, vec3(0.0), vec3(65024.0, 65024.0, 64512.0));
	const float min_normal = 1.0 / 16384.0;
	uvec3 bits = floatBitsToUint(max(e, vec3(min_normal))) - 0x38000000u;
	uvec3 subnormal = uvec3(min(e, vec3(min_normal)) * vec3(1048576.0, 1048576.0, 524288.0));
	uvec3 enc = mix(subnormal, bits >> uvec3(17, 17, 18), greaterThanEqual(e, vec3(min_normal)));
	return enc.x | (enc.y << 11u) | (enc.z << 22u);
}

vec3 gbuffer_unpack_emission(uint word) {
	uint rg = ((word & 0x7ffu) << 4u) | ((word & 0x3ff800u) << 9u);
	return vec3(unpackHalf2x16(rg), unpackHalf2x16((word >> 22u) << 5u).x);
}

// RT3.x must be cleared to zero. Never interpolate or average these indices.
// Bit 31 stores the diffuse Burley model flag.
const uint GBUFFER_BURLEY_BIT = 0x80000000u;
const uint GBUFFER_INDEX_MASK = 0x7fffffffu;

uint gbuffer_pack_index(uint instance_index, bool burley) {
	return (instance_index + 1u) | (burley ? GBUFFER_BURLEY_BIT : 0u);
}

bool gbuffer_unpack_index(uint encoded, uint count, out uint index) {
	uint raw = encoded & GBUFFER_INDEX_MASK;
	index = raw == 0u ? 0u : raw - 1u;
	return raw != 0u && index < count;
}

bool gbuffer_is_burley(uint encoded) {
	return (encoded & GBUFFER_BURLEY_BIT) != 0u;
}
