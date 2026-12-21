#ifdef DIRECT_SUBPASS
layout(input_attachment_index = 0, set = GBUFFER_SET, binding = 0) uniform subpassInput rt_albedo;
layout(input_attachment_index = 1, set = GBUFFER_SET, binding = 1) uniform subpassInput rt_normals;
layout(input_attachment_index = 2, set = GBUFFER_SET, binding = 2) uniform subpassInput rt_surface;
layout(input_attachment_index = 3, set = GBUFFER_SET, binding = 3) uniform usubpassInput rt_index_emission;
#undef FETCH
#define FETCH(t) subpassLoad(t)
#else
layout(set = GBUFFER_SET, binding = 0) uniform GBUFFER_TEXTURE rt_albedo;
layout(set = GBUFFER_SET, binding = 1) uniform GBUFFER_TEXTURE rt_normals;
layout(set = GBUFFER_SET, binding = 2) uniform GBUFFER_TEXTURE rt_surface;
layout(set = GBUFFER_SET, binding = 3) uniform GBUFFER_UINT rt_index_emission;
#ifdef CLASSIFY_MSAA
layout(set = GBUFFER_SET, binding = 4) uniform GBUFFER_TEXTURE rt_motion;
#endif
layout(set = GBUFFER_SET, binding = 5) uniform GBUFFER_TEXTURE rt_depth;
#endif

#ifdef MULTISAMPLED
// Device depth is nonnegative. A tagged word replaces the four coverage
// bits with their common center depth; untagged words are exact sample masks.
const uint MSAA_PLANE_BIT = 0x80000000u;
#endif
