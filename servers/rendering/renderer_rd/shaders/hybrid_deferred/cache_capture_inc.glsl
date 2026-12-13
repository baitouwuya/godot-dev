// std430: HybridGPU::CacheCapture. The raster path and reduction share this ABI.
struct CacheVoxel {
	uint count;
	uint layers;
	uint fallback_material;
	uint fallback_normal;
	uvec4 fallback_emission;
	uvec4 records[16];
	uint record_layers[16];
};
#ifdef MODE_CACHE_CAPTURE
#include "cache_plane_inc.glsl"
layout(set = 1, binding = 24, std430) restrict buffer CacheCapture {
#else
layout(set = 0, binding = 0, std430) restrict readonly buffer CacheCapture {
#endif
	uvec4 diagnostics;
	CacheVoxel voxels[16384];
} capture_data;
