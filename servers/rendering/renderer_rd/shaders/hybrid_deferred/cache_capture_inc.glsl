// std430: HybridGPU::CacheCapture. The raster path and reduction share this ABI.
struct CacheVoxel {
	uint count;
	uint spill_head;
	uvec4 records[16];
	uint record_layers[16];
};
struct CacheSpill {
	uvec4 record;
	uint layers;
	uint next;
};
const uint CACHE_SPILL_PER_BRICK = 4096u;
const uint CACHE_MAX_RECORDS = 256u;
#ifdef MODE_CACHE_CAPTURE
layout(set = 1, binding = 24, std430) restrict buffer CacheCapture {
#else
layout(set = 0, binding = 0, std430) restrict readonly buffer CacheCapture {
#endif
	uvec4 diagnostics;
	uint spill_counts[16];
	CacheVoxel voxels[16384];
	CacheSpill spill[65536];
} capture_data;
