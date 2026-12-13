// Low-frequency cache lookup for consumers without a deferred G-buffer.
// Nearest occupied voxels of the finest available cascade own the estimate.
// The return value is premultiplied and leaves environment lighting uncovered.
#extension GL_EXT_samplerless_texture_functions : require

layout(set = CACHE_AMBIENT_SET, binding = CACHE_AMBIENT_BINDING, std140) uniform HybridCacheAmbient {
	ivec4 origin[4];
	vec4 ambient;
	vec4 sky_rotation[3];
	uvec4 counts;
	float ambient_scale;
	float bounce_intensity;
} hybrid_cache;
layout(set = CACHE_AMBIENT_SET, binding = CACHE_AMBIENT_BINDING + 1) uniform utexture3D hybrid_cache_surface;
layout(set = CACHE_AMBIENT_SET, binding = CACHE_AMBIENT_BINDING + 2) uniform texture3D hybrid_cache_radiance;

const ivec3 CACHE_AXES[6] = ivec3[6](ivec3(1, 0, 0), ivec3(-1, 0, 0), ivec3(0, 1, 0), ivec3(0, -1, 0), ivec3(0, 0, 1), ivec3(0, 0, -1));

// A back face can be unlit while still blocking the entire direction.
vec4 hybrid_cache_incident(ivec3 addr, vec3 direction) {
	ivec3 other = addr + ivec3(64, 0, 0);
	uint packed = texelFetch(hybrid_cache_surface, addr, 0).y;
	uint alternate = texelFetch(hybrid_cache_surface, other, 0).y;
	if ((alternate >> 24u) != 0u && ((packed >> 24u) == 0u ||
				dot(unpackUnorm4x8(alternate).xyz - unpackUnorm4x8(packed).xyz, direction) < 0.0)) {
		addr = other;
		packed = alternate;
	}
	float coverage = float(packed >> 24u) / 255.0;
	if (coverage <= 0.0) {
		return vec4(0.0);
	}
	vec3 normal = normalize(unpackUnorm4x8(packed).xyz * 2.0 - 1.0);
	vec3 radiance = dot(normal, direction) < 0.0 ? texelFetch(hybrid_cache_radiance, addr, 0).rgb : vec3(0.0);
	return vec4(radiance * coverage, coverage);
}

vec4 hybrid_cache_ambient(vec3 world, vec3 receiver_normal) {
	if (hybrid_cache.ambient_scale <= 0.0) {
		return vec4(0.0);
	}
	for (int cascade = 0; cascade < 4; ++cascade) {
		float pitch = 0.25 * float(1 << cascade);
		ivec3 base = ivec3(floor(world / pitch));
		if (any(greaterThanEqual(uvec3(base - hybrid_cache.origin[cascade].xyz), uvec3(64)))) {
			continue;
		}
		vec3 sum = vec3(0.0);
		float total = 0.0;
		for (int i = 0; i < 6; ++i) {
			vec3 direction = vec3(CACHE_AXES[i]);
			float receiver = max(dot(receiver_normal, direction), 0.0);
			if (receiver <= 0.0) {
				continue;
			}
			for (int step_index = 1; step_index <= 2; ++step_index) {
				ivec3 cell = base + CACHE_AXES[i] * step_index;
				if (any(greaterThanEqual(uvec3(cell - hybrid_cache.origin[cascade].xyz), uvec3(64)))) {
					break;
				}
				ivec3 addr = (cell & 63) + ivec3(0, 0, cascade * 64);
				vec4 incident = hybrid_cache_incident(addr, direction);
				if (incident.a > 0.0) {
					float weight = receiver * (0.25 / float(step_index));
					sum += incident.rgb * weight;
					total += incident.a * weight;
					break;
				}
			}
		}
		if (total > 0.0) {
			return vec4(sum * (hybrid_cache.ambient_scale / max(total, 1.0)), min(total, 1.0));
		}
	}
	return vec4(0.0);
}
