// In set 1, follow the cache frame, surface, occupancy, radiance and combined sky.
// The TLAS user ID indexes one 32-byte HybridRTScene::RTInstanceData record.
struct RTInstanceData {
	vec4 albedo_roughness;
	vec4 emission_metallic;
};

layout(set = CACHE_SET, binding = 5) uniform accelerationStructureEXT rt_scene;
layout(set = CACHE_SET, binding = 6, std430) restrict readonly buffer RTInstances {
	RTInstanceData rt_instances[];
};

// Keep the screen and world ray parameterizations identical. Triangle rays
// don't need the 12.5 mm voxel departure bias, which can skip thin trim.
const float RT_ORIGIN_BIAS = 0.001;

CacheHit rt_trace(vec3 world, vec3 normal, vec3 direction, float max_distance) {
	vec3 origin = world + normal * RT_ORIGIN_BIAS;
	rayQueryEXT q;
	rayQueryInitializeEXT(q, rt_scene, gl_RayFlagsOpaqueEXT, 0xff, origin, 0.0, direction, max_distance);
	while (rayQueryProceedEXT(q)) {
	}
	if (rayQueryGetIntersectionTypeEXT(q, true) != gl_RayQueryCommittedIntersectionTriangleEXT) {
		return CacheHit(vec3(0.0), max_distance, 0.0, 0.0);
	}

	float t = rayQueryGetIntersectionTEXT(q, true);
	vec3 hit_pos = origin + direction * t;
	RTInstanceData inst = rt_instances[rayQueryGetIntersectionInstanceCustomIndexEXT(q, true)];
	vec3 captured_emission;
	vec3 front = hit_pos - direction * min(t, RT_ORIGIN_BIAS);
	vec4 lit = cache_contact_radiance(front, hit_pos, direction, captured_emission);
	// An axis-aligned facade may be captured in the cell starting at the
	// exact boundary. Never search past the triangle for a brighter sample.
	if (lit.a == 0.0 && any(notEqual(floor(front / cache_pitch(0)), floor(hit_pos / cache_pitch(0))))) {
		lit = cache_contact_radiance(hit_pos, hit_pos, direction, captured_emission);
	}

	// Outgoing radiance already includes textured reflectance, direct light
	// and recursive bounces. Replace its emission when the triangle has an
	// explicit emitter; retain texture-only / procedural emission otherwise.
	// Never multiply the outgoing term by the instance albedo a second time.
	float exposure = cache_frame.exposure_normalization;
	vec3 emitted = max(inst.emission_metallic.rgb * exposure, vec3(0.0));
	if (any(greaterThan(emitted, vec3(0.0)))) {
		lit.rgb = max(lit.rgb - captured_emission * exposure, vec3(0.0)) + emitted;
		lit.a = 1.0;
	}
	// Even an uncaptured, unlit triangle occludes the environment. The probe
	// and glossy estimators already know how to resolve missing hit radiance.
	return CacheHit(min(lit.rgb, vec3(65504.0)), t, 1.0, lit.a);
}
