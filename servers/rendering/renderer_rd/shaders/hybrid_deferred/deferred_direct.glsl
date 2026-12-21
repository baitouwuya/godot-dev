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
// Keep the shared omni/spot PCF implementation, but expose its loop
// bound to the pipeline compiler. The other shadow kernels stay dynamic.
layout(constant_id = 5) const uint deferred_pcf_samples = 0u;
#define sc_soft_shadow_samples() deferred_pcf_samples
#include "../scene_forward_lights_inc.glsl"
#undef sc_soft_shadow_samples
// The inverse view is stored as a transposed affine 3x4. Use the same world
// space for height fog and world-cache lookups; no extra eye offset.
vec3 deferred_world_position(vec3 view_position) {
	return vec4(view_position, 1.0) * scene_data_block.data.inv_view_matrix;
}

#include "../clustered_fog_inc.glsl"

layout(location = 0) in vec2 viewport_uv;
#ifdef MULTISAMPLED
layout(r32ui, set = 2, binding = 12) uniform restrict readonly uimage2D reuse_mask;
#endif
layout(location = 0) out vec4 color_out;
#ifdef MODE_SEPARATE_SPECULAR
layout(location = 1) out vec4 specular_out;
#ifdef WRITE_RADIANCE
layout(location = 2) out vec4 scene_radiance;
#endif
#elif defined(WRITE_RADIANCE)
layout(location = 1) out vec4 scene_radiance;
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

#define GBUFFER_SET 2
#include "lighting_inputs_inc.glsl"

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
layout(constant_id = 4) const bool full_rate = false;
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
#ifdef MULTISAMPLED
	// Output coverage translates to [[sample_mask]] in MSL. No reliance on
	// a fixed pipeline sample mask (unavailable on Metal) or sample shading.
	uint reuse = imageLoad(reuse_mask, pixel).r;
	bool planar = (reuse & MSAA_PLANE_BIT) != 0u;
	uint mask = planar ? 15u : reuse;
	uint bit = 1u << params.sample_index;
	if (params.sample_index != 0u && (mask & bit) != 0u) {
		// discard_fragment() alone can keep executing as a helper on
		// Metal. The classifier guarantees a quad-uniform early return.
		gl_SampleMask[0] = 0;
		return;
	}
	gl_SampleMask[0] = int(params.sample_index == 0u ? mask : bit);
	float depth = planar ? uintBitsToFloat(reuse & ~MSAA_PLANE_BIT) : FETCH(rt_depth).r;
#elif defined(DIRECT_SUBPASS)
	float depth = uintBitsToFloat(FETCH(rt_index_emission).z);
#else
	float depth = FETCH(rt_depth).r;
#endif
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

	uint raw_index = FETCH(rt_index_emission).x;
	uint instance_index;
	if (!gbuffer_unpack_index(raw_index, params.metadata_count, instance_index)) {
		// Preserve BG_KEEP, clear color and the upscaler's velocity sentinel.
		discard;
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
		ivec2 sig_size = textureSize(radiance_diffuse, 0);
		uvec2 expected_id = uvec2(selected.instance_id_low, selected.instance_id_high);
		vec2 support = vec2(1.0);
		if (full_rate || all(equal(pixel & 1, ivec2(0)))) {
			ivec2 exact = full_rate ? pixel : pixel / 2;
			// A single sample or a verified plane has just one receiver,
			// independent of which reverse-Z sample supplied the history.
			bool matches = depth > 0.0 && any(notEqual(expected_id, uvec2(0)));
			bool same_lobe = true;
#ifdef MULTISAMPLED
			if (!planar) {
				// Another face of the same mesh can also cover this pixel.
				uvec4 chosen = texelFetch(radiance_geometry, pixel, 0);
				vec4 selected_h = inv_proj * vec4(viewport_uv * 2.0 - 1.0, gi_depth(chosen), 1.0);
				vec3 world_normal = normalize(vec4(geo_normal, 0.0) * scene_data.inv_view_matrix);
				float tolerance = max(0.005, 2.0 * abs(inv_proj[1][1]) * viewport_pixel.y / h.w);
				matches = gi_valid(chosen) && all(equal(chosen.xy, expected_id)) && dot(world_normal, gi_normal(chosen)) > 0.85 &&
						abs(selected_h.z / max(selected_h.w, 1e-8) - vertex.z) <= tolerance;
				same_lobe = gi_same_lobe(roughness, gi_roughness(chosen));
			}
#endif
			if (matches) {
				gi_diffuse = texelFetch(radiance_diffuse, exact, 0);
				if (same_lobe) {
					gi_specular = texelFetch(radiance_specular, exact, 0);
				}
			}
		} else {
			support = gi_gather_half(radiance_diffuse, radiance_specular, radiance_geometry, pixel, sig_size, expected_id,
					(selected.flags & INSTANCE_FLAGS_DYNAMIC) != 0u, geo_normal, vertex, viewport_pixel,
					inv_proj, depth, h.w, roughness, gi_diffuse, gi_specular);
		}
		// A thin receiver can lose all compatible half-rate neighbors as
		// the grid slides. Blend supported cache faces before that limit.
		// Sharp lobes never borrow diffuse transport from another receiver.
		bool broad = gi_broad_weight(roughness) >= 1.0;
		if (gi_diffuse.a <= 0.0) {
			support = vec2(0.0);
		}
		if ((support.x < 1.0 || (broad && support.y < 1.0)) && hybrid_cache.ambient_scale > 0.0) {
			vec3 world = deferred_world_position(vertex);
			vec3 receiver_n = normalize(vec4(geo_normal, 0.0) * scene_data.inv_view_matrix);
			vec4 cached = hybrid_receiver_irradiance(world, receiver_n);
			if (cached.a > 0.0) {
				gi_diffuse = mix(cached, gi_diffuse, support.x);
				vec4 local;
				if (broad && support.y < 1.0 && hybrid_receiver_local(cached, local)) {
					gi_specular = mix(local, gi_specular, support.y);
				}
			}
		}
	}
#endif
#include "../clustered_lighting_inc.glsl"

	fog = vec4(unpackHalf2x16(fog_rg), unpackHalf2x16(fog_ba));
	vec3 diffuse = (diffuse_light * albedo * ao + ambient_light) * (1.0 - metallic);
	// Decode emission here, not across the entire clustered light loop.
	vec3 emission = gbuffer_unpack_emission(FETCH(rt_index_emission).y);
	vec3 reflected = (direct_specular_light * ao + indirect_specular_light) * fog.a;
#ifdef WRITE_RADIANCE
	// Match cache transport, without camera specular, fog or display gain.
	vec3 reflectance = gi_transport_reflectance(albedo, metallic, specular, roughness);
	vec3 recursive = gi_recursive_reflectance(reflectance, hybrid_cache.bounce_intensity);
	vec3 outgoing = fma(diffuse_light * ao, reflectance, emission);
	vec3 feedback = outgoing + feedback_indirect * recursive;
	// Finite maxima of R11G11B10F (also the MSAA capture source).
	scene_radiance = vec4(clamp(feedback, vec3(0.0), vec3(65024.0, 65024.0, 64512.0)), 1.0);
#endif
	vec3 transmitted = (diffuse + emission) * fog.a + fog.rgb;
#ifdef MODE_SEPARATE_SPECULAR
	color_out = vec4(transmitted, 0.0); // No SSS for deferred pixels.
	specular_out = vec4(reflected, metallic);
#else
	color_out = vec4(transmitted + reflected, scene_data.pass_alpha_multiplier);
#endif
}
