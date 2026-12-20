// Both passes consume the same two-layer placement and eight RGBA16F
// coefficients. Keep the original half bits in shared memory, not the
// accumulator precision. A 10x6x2 filter halo fits in 14,400 bytes.
shared uvec4 anchor_geometry[ANCHORS];
shared ivec2 anchor_pixel[ANCHORS];
shared vec3 anchor_position[ANCHORS];
shared vec3 anchor_normal[ANCHORS];
shared uvec2 anchor_sh[8][ANCHORS];

vec4 read_band(int band, int index) {
	uvec2 packed = anchor_sh[band][index];
	return vec4(unpackHalf2x16(packed.x), unpackHalf2x16(packed.y));
}

void load_anchor(texture2DArray coefficients, int index, ivec2 site, ivec2 grid_size, int width) {
	int layer = index & 1;
	uint origin = texelFetch(placement, ivec3(site, layer), 0).r;
	if (origin == 0u) {
		anchor_geometry[index] = uvec4(0u);
		return;
	}
	ivec2 pixel = ivec2(int(origin - 1u) % width, int(origin - 1u) / width);
	uvec4 probe = texelFetch(geometry, pixel, 0);
	anchor_geometry[index] = probe;
	anchor_pixel[index] = pixel;
	anchor_position[index] = gi_position(pixel, gi_depth(probe));
	anchor_normal[index] = gi_normal(probe);
	for (int band = 0; band < 8; ++band) {
		ivec3 at = ivec3(site.x, site.y + (band / 4) * grid_size.y, layer * 4 + band % 4);
		vec4 value = texelFetch(coefficients, at, 0);
		anchor_sh[band][index] = uvec2(packHalf2x16(value.xy), packHalf2x16(value.zw));
	}
}
