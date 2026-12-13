// The high half of surface.w stores a geometric plane in voxel units.
// The low half is the blue emission channel. Zero means no reliable plane.
vec3 cache_plane_normal(uint plane) {
	return oct_to_vec3(vec2(plane & 31u, (plane >> 5u) & 31u) / 15.0 - 1.0);
}

float cache_plane_offset(uint plane) {
	return (float(plane >> 10u) - 32.0) / 32.0;
}

#ifdef MODE_CACHE_CAPTURE
uint cache_pack_plane(vec3 normal, vec3 local_position) {
	// 31 levels per octahedral axis include exact axis-aligned normals.
	uvec2 oct = uvec2(round(vec3_to_oct(normal) * 30.0));
	uint plane = oct.x | (oct.y << 5u);
	float offset = dot(cache_plane_normal(plane), local_position);
	return plane | (uint(round(offset * 32.0 + 32.0)) << 10u);
}
#endif
