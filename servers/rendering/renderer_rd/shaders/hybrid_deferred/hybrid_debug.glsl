#[vertex]

#version 450

#VERSION_DEFINES

#ifdef USE_MULTIVIEW
#extension GL_EXT_multiview : enable
layout(location = 1) flat out uint view_index;
#endif

layout(location = 0) out vec2 uv;

void main() {
	uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
#ifdef USE_MULTIVIEW
	view_index = gl_ViewIndex;
#endif
	gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}

#[fragment]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

#include "../oct_inc.glsl"

#ifdef USE_MULTIVIEW
layout(location = 1) flat in uint view_index;
#endif
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

#if !defined(DEBUG_EMPTY) || defined(USE_MULTIVIEW)
layout(push_constant, std430) uniform DebugPush {
	vec4 source_region;
	uint eye;
	uint option;
	uint pad_cache;
	uint pad;
} params;
#endif

#ifdef MULTISAMPLED
#define DEBUG_TEXTURE texture2DMS
#define DEBUG_UINT_TEXTURE utexture2DMS
#define IMAGE_SIZE(image) textureSize(image)
#define SAMPLE_COUNT(image) textureSamples(image)
#define FETCH(image, pixel, sample_index) texelFetch(image, pixel, sample_index)
#else
#define DEBUG_TEXTURE texture2D
#define DEBUG_UINT_TEXTURE utexture2D
#define IMAGE_SIZE(image) textureSize(image, 0)
#define SAMPLE_COUNT(image) 1
#define FETCH(image, pixel, sample_index) texelFetch(image, pixel, 0)
#endif

#if defined(DEBUG_GBUFFER)
layout(set = 0, binding = 0) uniform DEBUG_TEXTURE gbuffer;
layout(set = 0, binding = 1) uniform DEBUG_UINT_TEXTURE metadata;
#elif defined(DEBUG_ROUTE)
layout(set = 0, binding = 0) uniform DEBUG_TEXTURE scene_depth;
layout(set = 0, binding = 1) uniform DEBUG_TEXTURE transparent_coverage;
#ifdef HAS_GBUFFER
layout(set = 0, binding = 2) uniform DEBUG_UINT_TEXTURE metadata;
#endif
#elif defined(DEBUG_CACHE)
layout(set = 0, binding = 0) uniform texture3D cache_radiance;
layout(set = 0, binding = 1, std140) uniform DebugCache {
	ivec4 origin[4];
} cache_frame;
#elif defined(DEBUG_HIZ) || defined(DEBUG_SIGNAL) || defined(DEBUG_CONFIDENCE)
layout(set = 0, binding = 0) uniform texture2D signal_texture;
#ifdef DEBUG_CONFIDENCE
layout(set = 0, binding = 1) uniform texture2D specular_confidence;
#endif
#endif

ivec2 pixel_at(vec2 image_uv, ivec2 size) {
	return clamp(ivec2(image_uv * vec2(size)), ivec2(0), size - 1);
}

vec3 display_radiance(vec3 radiance) {
	radiance = max(radiance, vec3(0.0));
	return sqrt(radiance / (1.0 + radiance));
}

void main() {
#ifdef USE_MULTIVIEW
	if (view_index != params.eye) {
		discard;
	}
#endif
#ifndef DEBUG_EMPTY
	vec2 source_uv = params.source_region.xy + uv * params.source_region.zw;
#endif
	vec3 result = vec3(0.0);
#if defined(DEBUG_GBUFFER)
	ivec2 pixel = pixel_at(source_uv, IMAGE_SIZE(gbuffer));
	int samples = SAMPLE_COUNT(gbuffer);
	for (int i = 0; i < samples; i++) {
		if (FETCH(metadata, pixel, i).r != 0u) {
			vec4 value = FETCH(gbuffer, pixel, i);
			result += params.option != 0u ? oct_to_vec3(value.xy * 2.0 - 1.0) * 0.5 + 0.5 : clamp(value.rgb, 0.0, 1.0);
		}
	}
	result /= float(samples);
#elif defined(DEBUG_ROUTE)
	ivec2 pixel = pixel_at(source_uv, IMAGE_SIZE(scene_depth));
	int samples = SAMPLE_COUNT(scene_depth);
	for (int i = 0; i < samples; i++) {
		if (FETCH(transparent_coverage, pixel, i).r > 0.0) {
			result += vec3(1.0, 0.12, 0.8);
#ifdef HAS_GBUFFER
		} else if (FETCH(metadata, pixel, i).r != 0u) {
			result += vec3(0.1, 0.85, 0.35);
#endif
		} else if (FETCH(scene_depth, pixel, i).r > 0.0) {
			result += vec3(1.0, 0.62, 0.1);
		}
	}
	result /= float(samples);
#elif defined(DEBUG_HIZ)
	// Top left to bottom right: mip 0, 2, 4, 6 (clamped to the available levels).
	vec2 tiled = uv * 2.0;
	ivec2 tile = clamp(ivec2(tiled), ivec2(0), ivec2(1));
	int mip = min(2 * (tile.x + tile.y * 2), int(params.option));
	vec2 mip_uv = params.source_region.xy + fract(tiled) * params.source_region.zw;
	float reverse_depth = texelFetch(signal_texture, pixel_at(mip_uv, textureSize(signal_texture, mip)), mip).r;
	result = vec3(pow(clamp(reverse_depth, 0.0, 1.0), 0.25));
#elif defined(DEBUG_CACHE)
	vec2 tiled = uv * 2.0;
	ivec2 tile = clamp(ivec2(tiled), ivec2(0), ivec2(1));
	int cascade = tile.x + tile.y * 2;
	// Each cascade shows XZ (above) and XY (front), projecting all depth
	// layers. Alpha marks captured surfaces even when their radiance is zero.
	int side = textureSize(cache_radiance, 0).y;
	vec2 panel = fract(tiled) * vec2(1.0, 2.0);
	bool top = panel.y < 1.0;
	ivec2 uv_cell = pixel_at(fract(panel), ivec2(side));
	vec3 brightest = vec3(0.0);
	float best = -1.0;
	for (int i = 0; i < side; ++i) {
		ivec3 cell = top ? ivec3(uv_cell.x, i, uv_cell.y) : ivec3(uv_cell.x, side - 1 - uv_cell.y, i);
		ivec3 address = ((cell + cache_frame.origin[cascade].xyz) & (side - 1)) + ivec3(0, 0, cascade * side);
		for (int j = 0; j < 2; ++j) {
			vec4 value = texelFetch(cache_radiance, address + ivec3(j * side, 0, 0), 0);
			float luminance = dot(value.rgb, vec3(0.2126, 0.7152, 0.0722));
			if (value.a > 0.0 && luminance > best) {
				best = luminance;
				brightest = value.rgb;
			}
		}
	}
	result = best >= 0.0 ? max(display_radiance(brightest), vec3(0.08)) : vec3(0.0);
#elif defined(DEBUG_SIGNAL)
	result = display_radiance(texelFetch(signal_texture, pixel_at(source_uv, textureSize(signal_texture, 0)), 0).rgb);
#elif defined(DEBUG_CONFIDENCE)
	ivec2 pixel = pixel_at(source_uv, textureSize(signal_texture, 0));
	result.rg = clamp(vec2(texelFetch(signal_texture, pixel, 0).b, texelFetch(specular_confidence, pixel, 0).b) / 32.0, 0.0, 1.0);
#endif
	color = vec4(result, 1.0);
}
