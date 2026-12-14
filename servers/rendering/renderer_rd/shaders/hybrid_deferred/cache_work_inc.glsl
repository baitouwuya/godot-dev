// Table [0,2048): low byte = capture slot + 1, bit 8 = clear alias,
// bit 9 = pending capture, upper half = irradiance slot + 1.
layout(set = 0, binding = CACHE_WORK_BINDING, std430) restrict readonly buffer Work {
	uint jobs[4160];
};
const uint CACHE_RELIGHT_LIST = 2048u;
const uint CACHE_REDUCE_LIST = CACHE_RELIGHT_LIST + 64u;

uvec3 cache_brick(uint b) {
	return uvec3(b & 7u, (b >> 3u) & 7u, b >> 6u);
}

// The dispatch packs two signed 8^3 bricks side by side, then stacks
// relight slots in Z. The persistent grid instead stacks cascades in Z.
ivec3 cache_relight_address(uvec3 g) {
	uint b = jobs[CACHE_RELIGHT_LIST + (g.z >> 3u)];
	uvec3 address = cache_brick(b) * 8u + (g & 7u);
	address.x += (g.x >> 3u) * 64u;
	return ivec3(address);
}

uint cache_relight_index(uvec3 g) {
	return g.x + 16u * g.y + 128u * g.z;
}
