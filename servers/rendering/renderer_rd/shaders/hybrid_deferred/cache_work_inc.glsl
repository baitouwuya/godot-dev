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
