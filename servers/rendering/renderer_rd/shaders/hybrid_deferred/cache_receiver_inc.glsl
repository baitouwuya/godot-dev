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

// The cache stores E/pi and 1 + coverage, not a local-only reflection.
// Directional sky is exactly separable only on fully open or blocked faces.
bool hybrid_receiver_local(vec4 diffuse, out vec4 local) {
	local = vec4(0.0);
	if (diffuse.a <= 0.0) {
		return false;
	}
	float coverage = gi_coverage(diffuse);
	if (coverage == 0.0) {
		return true;
	}
	if (coverage < 1.0 && cache_frame.ambient.w > 0.0) {
		return false;
	}
	vec3 sky = cache_frame.ambient.rgb * (1.0 - coverage);
	local = vec4(max(diffuse.rgb - sky, vec3(0.0)), coverage);
	return true;
}

#ifdef RECOVER_RECEIVERS
void recover_receiver(vec3 world, vec3 n, float max_distance, bool trace_missing, out vec4 diffuse, out vec4 broad) {
	diffuse = hybrid_receiver_irradiance(world, n);
	if (hybrid_receiver_local(diffuse, broad)) {
		return;
	}
	if (!trace_missing) {
		// No exact local/sky split for this resident directional-sky face.
		// Keep the screen estimate rather than replacing measured transport.
		diffuse = vec4(0.0);
		return;
	}
	vec3 tangent = normalize(cross(abs(n.z) < 0.95 ? vec3(0, 0, 1) : vec3(0, 1, 0), n));
	vec3 bitangent = cross(n, tangent);
	vec3 environment = vec3(0.0);
	vec3 local = vec3(0.0);
	float sum_squared_luma = 0.0;
	float measured = 0.0;
	float covered = 0.0;
	for (int i = 0; i < 4; ++i) {
		// Quadrant centers of the cosine disk, with mean squared radius 1/2.
		vec3 disk = ((i & 1) == 0 ? tangent : -tangent) + (i < 2 ? bitangent : -bitangent);
		vec3 dir = n * sqrt(0.5) + disk * 0.5;
#ifdef USE_HARDWARE_RAY_TRACING
		CacheHit hit = rt_trace(world, n, dir, max_distance);
#else
		CacheHit hit = cache_trace(world, n, dir, max_distance, 0);
#endif
		covered += hit.opacity;
		measured += hit.measured;
		local += hit.radiance;
		float luma = dot(hit.radiance, GI_LUMA);
		sum_squared_luma += luma * luma;
		if (hit.opacity < 1.0) {
			environment += cache_sky_miss(dir) * (1.0 - hit.opacity);
		}
	}
	// A single bright recovery ray can otherwise fill all unmeasured coverage.
	local *= gi_local_ray_weight(local, sum_squared_luma);
	vec3 conditional = measured > 0.0 ? local / measured : vec3(0.0);
	if (measured > 0.0 || covered < 4.0) {
		diffuse = vec4((environment + conditional * covered) * 0.25, 1.0 + covered * 0.25);
	}
	broad = vec4(conditional * (covered * 0.25), covered * 0.25);
}
#endif
