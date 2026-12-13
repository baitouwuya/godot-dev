// Return incident E/pi from a compatible cache face. A black but valid
// record still covers the lobe, and an uncaptured record supplies no light.
vec4 hybrid_receiver_cell(ivec3 cell, vec3 local, vec3 n, int cascade, float max_distance) {
	if (any(greaterThanEqual(uvec3(cell - cache_frame.origin[cascade].xyz), uvec3(64)))) {
		return vec4(0.0);
	}
	ivec3 address = cache_address(cell, cascade);
	vec4 best = vec4(0.0);
	float best_distance = max_distance;
	for (int side = 0; side < 2; ++side) {
		ivec3 face = address + ivec3(side * 64, 0, 0);
		uvec4 record = texelFetch(cache_surface, face, 0);
		uint plane = record.w >> 16u;
		if (plane == 0u || (record.y >> 24u) == 0u) {
			continue;
		}
		vec3 plane_n = cache_plane_normal(plane);
		float separation = dot(plane_n, local) - cache_plane_offset(plane);
		// Allow relief on the front of a facade. Behind the plane, accept
		// only the quantization uncertainty in its stored offset.
		if (dot(n, plane_n) > 0.72 && separation >= -0.5 / 32.0 && abs(separation) <= best_distance) {
			vec4 incident = texelFetch(cache_radiance, face + ivec3(2 * 64, 0, 0), 0);
			if (incident.a > 0.0) {
				best = incident;
				best_distance = abs(separation);
			}
		}
	}
	return best;
}

vec4 hybrid_receiver_irradiance(vec3 world, vec3 n) {
	ivec3 cell;
	vec3 local;
	int c = cache_resident_cell(world, cell, local);
	if (c < 0) {
		return vec4(0.0);
	}
	vec4 irradiance = hybrid_receiver_cell(cell, local, n, c, 0.25);
	if (irradiance.a > 0.0) {
		return irradiance;
	}
	// A reconstructed floor or wall on a voxel boundary can round to
	// the opposite cell. Inspect that neighbor only within one quantum
	// and require its plane to match to the same precision.
	vec3 axis_weight = abs(n);
	int axis = axis_weight.x >= max(axis_weight.y, axis_weight.z) ? 0 : (axis_weight.y >= axis_weight.z ? 1 : 2);
	if (abs(local[axis]) >= 0.5 - 1.0 / 32.0) {
		ivec3 offset = ivec3(0);
		offset[axis] = local[axis] > 0.0 ? 1 : -1;
		return hybrid_receiver_cell(cell + offset, local - vec3(offset), n, c, 1.0 / 32.0);
	}
	return vec4(0.0);
}

// Only for receivers without compatible probes or a matching incident cache face.
// A missing measurement is neither opaque black nor a confirmed sky miss.
// Use a symmetric cosine disk for diffuse and the dominant glossy direction.
void trace_missing_lobes(vec3 world, vec3 n, vec3 reflected, float max_distance,
		bool need_diffuse, bool need_glossy, inout vec4 diffuse, inout vec4 glossy) {
	vec3 tangent = normalize(cross(abs(n.z) < 0.95 ? vec3(0, 0, 1) : vec3(0, 1, 0), n));
	vec3 bitangent = cross(n, tangent);
	vec3 incident = vec3(0.0);
	for (int i = need_glossy ? -1 : 0; i < (need_diffuse ? 4 : 0); ++i) {
		vec3 axis = (i & 1) == 0 ? tangent : bitangent;
		vec3 dir = i < 0 ? reflected : normalize(n + (i < 2 ? axis : -axis));
		if (dot(n, dir) <= 0.0) {
			glossy = vec4(0.0, 0.0, 0.0, 1.0);
			continue;
		}
		CacheHit hit = cache_trace(world, n, dir, max_distance, 0);
		if (i < 0) {
			glossy = vec4(hit.radiance, hit.opacity);
		} else {
			incident += hit.radiance;
			if (hit.opacity < 1.0) {
				incident += cache_sky_miss(dir) * (1.0 - hit.opacity);
			}
		}
	}
	if (need_diffuse) {
		diffuse = vec4(incident * 0.25, 1.0);
	}
}
