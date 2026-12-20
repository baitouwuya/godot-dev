layout(set = GBUFFER_SET, binding = 0) uniform GBUFFER_TEXTURE rt_albedo;
layout(set = GBUFFER_SET, binding = 1) uniform GBUFFER_TEXTURE rt_normals;
layout(set = GBUFFER_SET, binding = 2) uniform GBUFFER_TEXTURE rt_surface;
layout(set = GBUFFER_SET, binding = 3) uniform GBUFFER_TEXTURE rt_emission;
layout(set = GBUFFER_SET, binding = 4) uniform GBUFFER_UINT rt_index;
layout(set = GBUFFER_SET, binding = 5) uniform GBUFFER_TEXTURE rt_motion;
layout(set = GBUFFER_SET, binding = 6) uniform GBUFFER_TEXTURE rt_depth;

#ifdef MULTISAMPLED
// Device depth is nonnegative. A tagged word replaces the four coverage
// bits with their common center depth; untagged words are exact sample masks.
const uint MSAA_PLANE_BIT = 0x80000000u;
#endif
