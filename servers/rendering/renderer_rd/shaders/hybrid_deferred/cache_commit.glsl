#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

#ifdef MODE_RESCALE
layout(set = 0, binding = 1, std140) uniform CacheFrame {
	ivec4 origin[4];
	vec4 ambient;
	vec4 sky_rotation[3];
	uvec4 counts;
	float ambient_scale;
	float bounce_intensity;
	float exposure_normalization;
	float exposure_ratio;
} cache_frame;
#elif !defined(MODE_RESET_RADIANCE)
#define CACHE_WORK_BINDING 0
#include "cache_work_inc.glsl"
#endif
layout(set = 0, binding = 2, rgba16f) uniform restrict image3D radiance_grid;
#if !defined(MODE_RESCALE) && !defined(MODE_RESET_RADIANCE)
layout(set = 0, binding = 3, std430) restrict readonly buffer Staging {
	vec4 staged[];
};
#endif

void main() {
#ifdef MODE_RESET_RADIANCE
	imageStore(radiance_grid, ivec3(gl_GlobalInvocationID), vec4(0.0));
#elif defined(MODE_RESCALE)
	ivec3 p = ivec3(gl_GlobalInvocationID);
	vec4 retained = imageLoad(radiance_grid, p);
	imageStore(radiance_grid, p, vec4(clamp(retained.rgb * cache_frame.exposure_ratio, vec3(0.0), vec3(65504.0)), retained.a));
#else
	uvec3 g = gl_GlobalInvocationID;
	ivec3 p = cache_relight_address(g);
	uint index = 2u * cache_relight_index(g);
	imageStore(radiance_grid, p, staged[index]);
	imageStore(radiance_grid, p + ivec3(128, 0, 0), staged[index + 1u]);
#endif
}
