#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

#ifdef MIP_COUNT
layout(set = 0, binding = 0) uniform texture2D source_depth;
layout(r32f, set = 0, binding = 1) uniform restrict writeonly image2D target_depth;
#if MIP_COUNT >= 2
layout(r32f, set = 0, binding = 2) uniform restrict writeonly image2D target_2;
#endif
#if MIP_COUNT >= 3
layout(r32f, set = 0, binding = 3) uniform restrict writeonly image2D target_3;
#endif
#if MIP_COUNT >= 4
layout(r32f, set = 0, binding = 4) uniform restrict writeonly image2D target_4;
#endif

// Each group owns one cell of the fourth output mip. The last group
// absorbs every odd tail, hence at most 15x15 first-level texels. Keep
// reductions at the top-left child so in-place updates never race.
shared float tile[15][15];

float read_depth(ivec2 pixel, int stride) {
	if (stride == 0) {
		return texelFetch(source_depth, pixel, 0).r;
	}
	return tile[pixel.y * stride][pixel.x * stride];
}

float reduce_depth(ivec2 pixel, ivec2 source_size, int stride) {
	ivec2 first = pixel * 2;
	ivec2 end = mix(first + 2, source_size, equal(pixel + 1, max(source_size >> 1, ivec2(1))));
	// Issue four independent reads for the common footprint. Only the
	// final row or column can have a one- or three-texel extent.
	if (end == first + 2) {
		float a = read_depth(first, stride);
		float b = read_depth(first + ivec2(1, 0), stride);
		float c = read_depth(first + ivec2(0, 1), stride);
		float d = read_depth(first + ivec2(1, 1), stride);
		return max(max(a, b), max(c, d));
	}
	float nearest = 0.0;
	for (int y = first.y; y < end.y; ++y) {
		for (int x = first.x; x < end.x; ++x) {
			nearest = max(nearest, read_depth(ivec2(x, y), stride));
		}
	}
	return nearest;
}
#else
#include "../oct_inc.glsl"
#include "gbuffer_inc.glsl"
#include "radiance_gi_inc.glsl"

#ifdef MODE_CAPTURE
layout(set = 0, binding = 1) uniform texture2DMS scene_radiance;
layout(set = 0, binding = 2) uniform texture2D surface_motion;
layout(rgba16f, set = 0, binding = 3) uniform restrict writeonly image2D history_radiance;
#else
#include "gbuffer_read_inc.glsl"
layout(push_constant, std430) uniform Params {
	uint sample_index;
	uint view_index;
} params;
layout(set = 0, binding = 1) uniform GBUFFER_TEXTURE source_depth;
layout(set = 0, binding = 2) uniform GBUFFER_TEXTURE source_normal;
layout(set = 0, binding = 3) uniform GBUFFER_TEXTURE source_surface;
layout(set = 0, binding = 4) uniform GBUFFER_UINT source_index;
layout(set = 0, binding = 10) uniform GBUFFER_TEXTURE prepass_normal_roughness;
#if defined(MULTISAMPLED) || defined(USE_MULTIVIEW)
layout(set = 0, binding = 5) uniform GBUFFER_TEXTURE source_motion;
#endif
layout(set = 0, binding = 6, std430) restrict readonly buffer Metadata {
	uvec4 entries[];
} metadata;
layout(r32f, set = 0, binding = 7) uniform restrict writeonly image2D target_depth;
layout(rgba32ui, set = 0, binding = 8) uniform restrict writeonly uimage2D target_surface;
#if defined(MULTISAMPLED) || defined(USE_MULTIVIEW)
layout(rgba16f, set = 0, binding = 9) uniform restrict writeonly image2D target_motion;
#endif
#endif
#endif

void main() {
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
#ifdef MIP_COUNT
	ivec2 source_size = textureSize(source_depth, 0);
	ivec2 size = imageSize(target_depth);
	ivec2 origin = ivec2(gl_WorkGroupID.xy) * 8;
	ivec2 lane = ivec2(gl_LocalInvocationID.xy);
	ivec2 remaining = size - origin;
	ivec2 extent = mix(ivec2(8), remaining, lessThan(remaining, ivec2(16)));
	for (int y = lane.y; y < extent.y; y += 8) {
		for (int x = lane.x; x < extent.x; x += 8) {
			ivec2 dst = origin + ivec2(x, y);
			float value = reduce_depth(dst, source_size, 0);
			tile[y][x] = value;
			imageStore(target_depth, dst, vec4(value));
		}
	}
#if MIP_COUNT >= 2
	barrier();
	if (all(lessThan(lane, max(extent >> 1, ivec2(1))))) {
		float value = reduce_depth(lane, extent, 1);
		tile[lane.y * 2][lane.x * 2] = value;
		imageStore(target_2, (origin >> 1) + lane, vec4(value));
	}
#endif
#if MIP_COUNT >= 3
	barrier();
	if (all(lessThan(lane, max(extent >> 2, ivec2(1))))) {
		float value = reduce_depth(lane, max(extent >> 1, ivec2(1)), 2);
		tile[lane.y * 4][lane.x * 4] = value;
		imageStore(target_3, (origin >> 2) + lane, vec4(value));
	}
#endif
#if MIP_COUNT >= 4
	barrier();
	if (gl_LocalInvocationIndex == 0u) {
		float value = reduce_depth(ivec2(0), max(extent >> 2, ivec2(1)), 4);
		imageStore(target_4, origin >> 3, vec4(value));
	}
#endif
#elif defined(MODE_CAPTURE)
	if (gi_inside(pixel)) {
		vec4 motion = texelFetch(surface_motion, pixel, 0);
		if (motion.w > 0.0) {
			imageStore(history_radiance, pixel, texelFetch(scene_radiance, pixel, int(motion.z)));
		}
	}
#else
	if (any(greaterThanEqual(pixel, imageSize(target_depth)))) {
		return;
	}
	float depth = 0.0;
	uvec4 surface = uvec4(0);
#if defined(MULTISAMPLED) || defined(USE_MULTIVIEW)
	vec4 motion = vec4(0.0);
#endif
	if (gi_inside(pixel)) {
		uint sample_index = params.sample_index;
#ifdef MULTISAMPLED
		for (uint s = 0u; s < gi.state.w; ++s) {
			float sample_depth = texelFetch(source_depth, FETCH_COORD, int(s)).r;
			if (sample_depth > depth) {
				depth = sample_depth;
				sample_index = s;
			}
		}
#define GI_FETCH(t) texelFetch(t, FETCH_COORD, int(sample_index))
#else
		depth = FETCH(source_depth).r;
#define GI_FETCH(t) FETCH(t)
#endif
		uint index;
		if (depth > 0.0 && gbuffer_unpack_index(GI_FETCH(source_index).r, gi.state.x, index)) {
			vec3 shading, geometric;
			gbuffer_unpack_normals(GI_FETCH(source_normal), shading, geometric);
			vec3 world_normal = normalize(mat3(gi.inverse_view) * geometric);
			uvec4 owner = metadata.entries[index];
			// INSTANCE_FLAGS_DYNAMIC in scene_forward_clustered_inc.glsl.
			uint motion_flag = (owner.w & (1u << 3u)) != 0u ? GI_DYNAMIC_BIT : 0u;
			uint packed = gi_pack_surface(vec3_to_oct(world_normal), GI_FETCH(source_surface).x);
			surface = uvec4(owner.yz, packed, floatBitsToUint(depth) | motion_flag);
#if defined(MULTISAMPLED) || defined(USE_MULTIVIEW)
			motion = vec4(GI_FETCH(source_motion).xy, float(sample_index), 1.0);
#endif
		} else if (depth > 0.0) {
			// Use the same eye and nearest reverse-Z sample, not resolved normals
			// from another face. Prepass alpha packs dynamic + 7-bit roughness.
			vec4 nr = GI_FETCH(prepass_normal_roughness);
			if (any(notEqual(nr.xyz, vec3(0.0)))) {
				vec3 world_normal = normalize(mat3(gi.inverse_view) * (nr.xyz * 2.0 - 1.0));
				float roughness = min(nr.w, 1.0 - nr.w) * (255.0 / 127.0);
				uint motion_flag = nr.w > 0.5 ? GI_DYNAMIC_BIT : 0u;
				surface = uvec4(0u, 0u, gi_pack_surface(vec3_to_oct(world_normal), roughness), floatBitsToUint(depth) | motion_flag);
			}
		}
	}
	imageStore(target_depth, pixel, vec4(depth));
	imageStore(target_surface, pixel, surface);
#if defined(MULTISAMPLED) || defined(USE_MULTIVIEW)
	imageStore(target_motion, pixel, motion);
#endif
#endif
}
