// Low-frequency fallback for fragments without a matching screen receiver.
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
	float exposure_normalization;
	float exposure_ratio;
} hybrid_cache;
layout(set = CACHE_AMBIENT_SET, binding = CACHE_AMBIENT_BINDING + 1) uniform utexture3D hybrid_cache_surface;
layout(set = CACHE_AMBIENT_SET, binding = CACHE_AMBIENT_BINDING + 2) uniform texture3D hybrid_cache_radiance;

const ivec3 CACHE_AXES[6] = ivec3[6](ivec3(1, 0, 0), ivec3(-1, 0, 0), ivec3(0, 1, 0), ivec3(0, -1, 0), ivec3(0, 0, 1), ivec3(0, 0, -1));

// Match trace traversal: normal-map detail must not flip which face emits
// into a fog cone or change whether a wall shields the environment.
float hybrid_cache_facing(uvec4 record, vec3 direction) {
	uint plane = record.w >> 16u;
	vec3 normal = plane != 0u ? cache_plane_normal(plane) : normalize(unpackUnorm4x8(record.y).xyz * 2.0 - 1.0);
	return dot(normal, direction);
}

vec4 hybrid_cache_incident(ivec3 addr, vec3 direction) {
	ivec3 other = addr + ivec3(64, 0, 0);
	uvec4 record = texelFetch(hybrid_cache_surface, addr, 0);
	uvec4 alternate = texelFetch(hybrid_cache_surface, other, 0);
	float facing = hybrid_cache_facing(record, direction);
	if ((alternate.y >> 24u) != 0u) {
		float other_facing = hybrid_cache_facing(alternate, direction);
		if ((record.y >> 24u) == 0u || other_facing < facing) {
			addr = other;
			record = alternate;
			facing = other_facing;
		}
	}
	float coverage = float(record.y >> 24u) / 255.0;
	if (coverage <= 0.0 || facing >= 0.0) {
		return vec4(0.0, 0.0, 0.0, coverage);
	}
	vec4 value = texelFetch(hybrid_cache_radiance, addr, 0);
	return vec4(value.rgb * value.a * coverage, coverage);
}

vec4 hybrid_cache_ambient(vec3 world, vec3 receiver_normal) {
	if (hybrid_cache.ambient_scale <= 0.0) {
		return vec4(0.0);
	}
	// Normalize over the projected hemisphere, including unblocked directions.
	// An opaque wall covers its entire angular bin regardless of distance.
	float projected = dot(abs(receiver_normal), vec3(1.0));
	if (projected <= 0.0) {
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
					float weight = receiver / projected;
					sum += incident.rgb * weight;
					total += incident.a * weight;
					break;
				}
			}
		}
		if (total > 0.0) {
			return vec4(sum * hybrid_cache.ambient_scale, min(total, 1.0));
		}
	}
	return vec4(0.0);
}
