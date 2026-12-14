#[vertex]

#version 450

#VERSION_DEFINES

// RD set compatibility includes stage visibility, not only binding numbers.
// Declare the clustered sets in BOTH stages, as in the geometry pipeline.
#define DEFERRED_DIRECT
#include "../half_inc.glsl"
#include "../forward_clustered/scene_forward_clustered_inc.glsl"

layout(location = 0) out vec2 viewport_uv;

void main() {
	viewport_uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
	gl_Position = vec4(viewport_uv * 2.0 - 1.0, 0.0, 1.0);
}

#[fragment]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

// Sets 0 and 1 are layout-compatible with the opaque clustered pass (including
// dynamic instance binding 1:2). Set 2 replaces skeletons and user materials.
#define DEFERRED_DIRECT
#undef USE_VERTEX_LIGHTING
#define SPECULAR_SCHLICK_GGX
#define DIFFUSE_BURLEY
#define ViewIndex params.view_index
#include "../half_inc.glsl"
// Cache traversal and clustered ambient sampling share the plane decoder.
#include "../oct_inc.glsl"
#include "cache_plane_inc.glsl"
#include "../forward_clustered/scene_forward_clustered_inc.glsl"
#include "../scene_forward_gi_inc.glsl"
#include "../scene_forward_lights_inc.glsl"
// The inverse view is stored as a transposed affine 3x4. Use the same world
// space for height fog and world-cache lookups; no extra eye offset.
vec3 deferred_world_position(vec3 view_position) {
	return vec4(view_position, 1.0) * scene_data_block.data.inv_view_matrix;
}

#include "../clustered_fog_inc.glsl"

layout(location = 0) in vec2 viewport_uv;
#ifdef MULTISAMPLED
layout(location = 0) out vec4 diffuse_transmittance;
layout(location = 1) out vec4 specular_metallic;
layout(location = 2) out vec4 motion_coverage;
#ifdef WRITE_RADIANCE
layout(location = 3) out vec4 scene_radiance;
#endif
#else
layout(location = 0) out vec4 color_out;
#ifdef MODE_SEPARATE_SPECULAR
layout(location = 1) out vec4 specular_out;
layout(location = 2) out vec2 velocity_out;
#ifdef WRITE_RADIANCE
layout(location = 3) out vec4 scene_radiance;
#endif
#else
layout(location = 1) out vec2 velocity_out;
#ifdef WRITE_RADIANCE
layout(location = 2) out vec4 scene_radiance;
#endif
#endif
#endif

#include "gbuffer_read_inc.glsl"
#include "gi_surface_inc.glsl"
#include "gi_resolve_inc.glsl"
#ifdef WRITE_RADIANCE
#include "cache_trace_inc.glsl"
#include "cache_receiver_inc.glsl"
#undef cache_frame
#undef cache_surface
#undef cache_radiance
#undef cache_sky
#endif

layout(set = 2, binding = 0) uniform GBUFFER_TEXTURE rt_albedo;
layout(set = 2, binding = 1) uniform GBUFFER_TEXTURE rt_normals;
layout(set = 2, binding = 2) uniform GBUFFER_TEXTURE rt_surface;
layout(set = 2, binding = 3) uniform GBUFFER_TEXTURE rt_emission;
layout(set = 2, binding = 4) uniform GBUFFER_UINT rt_index;
layout(set = 2, binding = 5) uniform GBUFFER_TEXTURE rt_motion;
layout(set = 2, binding = 6) uniform GBUFFER_TEXTURE rt_depth;

struct Metadata {
	uint layer_mask;
	uint instance_id_low;
	uint instance_id_high;
	uint flags;
};
layout(set = 2, binding = 7, std430) restrict readonly buffer MetadataTable {
	Metadata data[];
} metadata;
#ifdef WRITE_RADIANCE
layout(set = 2, binding = 8) uniform texture2D radiance_diffuse;
layout(set = 2, binding = 9) uniform texture2D radiance_specular;
layout(set = 2, binding = 10) uniform utexture2D radiance_geometry;
#endif

#define scene_data scene_data_block.data

void main() {
	ivec2 pixel = ivec2(gl_FragCoord.xy);
	// Viewport-local pixel centers for the projection; absolute texels for the
	// render buffers. The corrected inverse already includes jitter and Y flip.
#ifdef USE_MULTIVIEW
	mat4 inv_proj = scene_data.inv_projection_matrix_view[ViewIndex];
	vec3 eye_offset = scene_data.eye_offset[ViewIndex].xyz;
#else
	mat4 inv_proj = scene_data.inv_projection_matrix;
	vec3 eye_offset = vec3(0.0);
#endif
	float depth = FETCH(rt_depth).r;
	vec4 h = inv_proj * vec4(viewport_uv * 2.0 - 1.0, depth, 1.0);
	// A sky sample on an infinite far plane can have h.w == 0. Keep helper
	// lanes finite for gradients even though these pixels are never shaded.
	vec3 vertex = h.xyz / max(h.w, 1e-8);
	vec2 screen_uv = gl_FragCoord.xy * scene_data.screen_pixel_size;
	vec2 viewport_pixel = fwidth(viewport_uv);
#ifdef USE_MULTIVIEW
	vec4 combined = scene_data.projection_matrix * vec4(vertex, 1.0);
	vec2 combined_uv = combined.xy / combined.w * 0.5 + 0.5;
#endif
#include "../clustered_coordinates_inc.glsl"

	uint raw_index = FETCH(rt_index).r;
	uint instance_index;
	if (!gbuffer_unpack_index(raw_index, params.metadata_count, instance_index)) {
#ifdef MULTISAMPLED
		motion_coverage = vec4(0.0);
		diffuse_transmittance = vec4(0.0);
		specular_metallic = vec4(0.0);
#ifdef WRITE_RADIANCE
		scene_radiance = vec4(0.0);
#endif
		return;
#else
		// Preserve BG_KEEP, clear color and the upscaler's velocity sentinel.
		// Previous radiance is only read behind a valid geometry ID.
		discard;
#endif
	}

	Metadata selected = metadata.data[instance_index];
	vec3 albedo;
	float metallic;
	gbuffer_unpack_albedo_metallic(FETCH(rt_albedo), albedo, metallic);
	vec4 surface = FETCH(rt_surface);
	float roughness = surface.x;
	float specular = surface.y;
	float ao = surface.z;
	float ao_light_affect = surface.w;
	float alpha = 1.0;
	vec3 normal, geo_normal;
	gbuffer_unpack_normals(FETCH(rt_normals), normal, geo_normal);
	deferred_geometric_normal = geo_normal;
	deferred_burley = gbuffer_is_burley(raw_index);
	vec3 view = inv_proj[2][3] == 0.0 ? vec3(0.0, 0.0, 1.0) : -normalize(vertex - eye_offset);
	vec4 fog = vec4(0.0, 0.0, 0.0, 1.0);
#include "../clustered_fog_apply_inc.glsl"
	vec3 energy_compensation = vec3(1.0);
	vec3 direct_specular_light = vec3(0.0);
	vec3 indirect_specular_light = vec3(0.0);
	vec3 diffuse_light = vec3(0.0);
	vec3 ambient_light = vec3(0.0);
	vec3 feedback_indirect = vec3(0.0);
	vec4 gi_diffuse = vec4(0.0);
	vec4 gi_specular = vec4(0.0);
#ifdef WRITE_RADIANCE
	{
		ivec2 full_size = textureSize(radiance_geometry, 0);
		ivec2 sig_size = textureSize(radiance_diffuse, 0);
		uvec2 expected_id = uvec2(selected.instance_id_low, selected.instance_id_high);
		bool full_rate = all(equal(sig_size, full_size));
		bool exact_receiver = false;
		bool spec_supported = false;
#ifndef MULTISAMPLED
		// The same single-sample G-buffer generated this exact signal texel.
		// Only interpolated pixels need to fetch and validate neighboring IDs.
		if (full_rate || all(equal(pixel & 1, ivec2(0)))) {
			ivec2 exact = full_rate ? pixel : pixel / 2;
			exact_receiver = depth > 0.0 && any(notEqual(expected_id, uvec2(0)));
			if (exact_receiver) {
				gi_diffuse = texelFetch(radiance_diffuse, exact, 0);
				gi_specular = texelFetch(radiance_specular, exact, 0);
				spec_supported = true;
			}
#else
		if (full_rate) {
			uvec4 chosen = texelFetch(radiance_geometry, pixel, 0);
			bool matches = gi_valid(chosen) && all(equal(chosen.xy, expected_id));
			// The history represents the closest covered sample. A different
			// face of that mesh may also cover the pixel at a different depth.
			vec4 selected_h = inv_proj * vec4(viewport_uv * 2.0 - 1.0, gi_depth(chosen), 1.0);
			vec3 world_normal = normalize(vec4(geo_normal, 0.0) * scene_data.inv_view_matrix);
			float tolerance = max(0.005, 2.0 * abs(inv_proj[1][1]) * viewport_pixel.y / h.w);
			matches = matches && dot(world_normal, gi_normal(chosen)) > 0.85 &&
					abs(selected_h.z / max(selected_h.w, 1e-8) - vertex.z) <= tolerance;
			exact_receiver = matches;
			if (matches) {
				gi_diffuse = texelFetch(radiance_diffuse, pixel, 0);
				if (gi_same_lobe(roughness, gi_roughness(chosen))) {
					gi_specular = texelFetch(radiance_specular, pixel, 0);
					spec_supported = true;
				}
			}
#endif
		} else {
			vec3 world_normal = normalize(vec4(geo_normal, 0.0) * scene_data.inv_view_matrix);
			gi_gather_half(radiance_diffuse, radiance_specular, radiance_geometry, pixel, sig_size, expected_id,
					(selected.flags & INSTANCE_FLAGS_DYNAMIC) != 0u, world_normal, vertex, viewport_uv, viewport_pixel,
					inv_proj, h.w, roughness, gi_diffuse, gi_specular, spec_supported);
		}
		// Integration already tried both the four-ray fallback and the face
		// cache for an exact receiver. Repeating them cannot add support.
		// Keep full-res deferred shading free of per-pixel DDA raymarching
		// (trace_missing_lobes) to avoid warp stalls and VGPR spilling; use O(1)
		// face-cache irradiance for diffuse seams and full-res env IBL for
		// unsupported specular seams.
		if (!exact_receiver && gi_diffuse.a <= 0.0 && hybrid_cache.ambient_scale > 0.0) {
			vec3 world = deferred_world_position(vertex);
			vec3 receiver_n = normalize(vec4(geo_normal, 0.0) * scene_data.inv_view_matrix);
			gi_diffuse = hybrid_receiver_irradiance(world, receiver_n);
		}
	}
#endif
#include "../clustered_lighting_inc.glsl"

	fog = vec4(unpackHalf2x16(fog_rg), unpackHalf2x16(fog_ba));
	vec3 diffuse = (diffuse_light * albedo * ao + ambient_light) * (1.0 - metallic);
	vec3 emission = FETCH(rt_emission).rgb;
	vec3 reflected = (direct_specular_light * ao + indirect_specular_light) * fog.a;
#ifdef WRITE_RADIANCE
	// Match cache transport, without camera specular, fog or display gain.
	vec3 reflectance = gi_transport_reflectance(albedo, metallic, specular, roughness);
	vec3 recursive = gi_recursive_reflectance(reflectance, hybrid_cache.bounce_intensity);
	vec3 feedback = diffuse_light * ao * reflectance + feedback_indirect * recursive + emission;
	// Finite maxima of R11G11B10F (also the MSAA capture source).
	scene_radiance = vec4(clamp(feedback, vec3(0.0), vec3(65024.0, 65024.0, 64512.0)), 1.0);
#endif
#ifdef MULTISAMPLED
	diffuse_transmittance = vec4(diffuse * fog.a + fog.rgb, fog.a);
	specular_metallic = vec4(reflected, metallic);
	// Opaque color alpha is also the upscaler reactive-mask input.
	motion_coverage = vec4(FETCH(rt_motion).xy, scene_data.pass_alpha_multiplier, 1.0);
#else
	vec3 transmitted = (diffuse + emission) * fog.a + fog.rgb;
#ifdef MODE_SEPARATE_SPECULAR
	color_out = vec4(transmitted, 0.0); // No SSS for deferred pixels.
	specular_out = vec4(reflected, metallic);
#else
	color_out = vec4(transmitted + reflected, scene_data.pass_alpha_multiplier);
#endif
	velocity_out = FETCH(rt_motion).xy;
#endif
}
