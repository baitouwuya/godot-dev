#[compute]

#version 450

#VERSION_DEFINES

#include "vis_scene_inc.glsl"
#include "vis_geometry_inc.glsl"
#include "vis_vertices_inc.glsl"
#include "gbuffer_inc.glsl"
#include "../forward_clustered/material_normals_inc.glsl"

layout(local_size_x = 64) in;

struct Material {
	vec4 albedo_specular;
	vec4 emission_energy;
	vec4 metal_rough_normal_ao;
	vec4 uv_transform;
	vec4 metal_channel;
	vec4 rough_channel;
	vec4 ao_channel;
	uint flags;
};

const uint ORM = 1u;
const uint NORMAL_MAP = 2u;
const uint AO = 4u;
const uint EMISSION = 8u;
const uint MULTIPLY = 16u;
const uint VERTEX_COLOR = 32u;
const uint VERTEX_SRGB = 64u;

layout(set = 0, binding = 6, std430) restrict readonly buffer Materials {
	Material data[];
} materials;
layout(set = 0, binding = 7, std430) restrict readonly buffer Bins {
	uvec4 data[];
} bins;
layout(set = 0, binding = 8, std430) restrict readonly buffer Pixels {
	uvec2 data[];
} pixels;

layout(rgba8, set = 0, binding = 9) uniform restrict writeonly image2D albedo_metallic;
layout(rgba16, set = 0, binding = 10) uniform restrict writeonly image2D normals;
layout(rgba8, set = 0, binding = 11) uniform restrict writeonly image2D surface_params;
layout(rg32ui, set = 0, binding = 12) uniform restrict writeonly uimage2D index_emission;
layout(rg16f, set = 0, binding = 13) uniform restrict writeonly image2D velocity;
layout(rgba8, set = 0, binding = 14) uniform restrict writeonly image2D normal_roughness;
layout(set = 0, binding = 15) uniform texture2D best_fit_normal_texture;
layout(set = 0, binding = 16) uniform sampler SAMPLER_NEAREST_CLAMP;
#include "../forward_clustered/normal_roughness_inc.glsl"

layout(set = 1, binding = 0) uniform sampler material_sampler;
layout(set = 1, binding = 1) uniform texture2D tex_albedo;
layout(set = 1, binding = 2) uniform texture2D tex_metal_or_orm;
layout(set = 1, binding = 3) uniform texture2D tex_rough;
layout(set = 1, binding = 4) uniform texture2D tex_normal;
layout(set = 1, binding = 5) uniform texture2D tex_ao;
layout(set = 1, binding = 6) uniform texture2D tex_emission;

layout(push_constant, std430) uniform Shade {
	ivec2 origin;
	ivec2 size;
	uint bin;
	uint limit_roughness;
} params;

struct Triangle {
	mat3x4 current;
	mat3x4 previous;
	mat3 n;
	mat3 t;
	mat3 b;
	mat3x2 uv;
	mat3 color;
};

Triangle load_triangle(Page page, uint tri, Material material) {
	InstanceData inst = instances.data[page.owner];
	mat4 model = affine_matrix(inst.transform);
	mat4 modelview = rigid_model_view(model, inst, false);
	mat4 history = rigid_model_view(affine_matrix(inst.prev_transform), inst, true);
	mat3 model_normal = mat3(model);
	if (bool(inst.flags & INSTANCE_FLAGS_NON_UNIFORM_SCALE)) {
		model_normal = transpose(inverse(model_normal));
	}
	mat3 normal_matrix = mat3(affine_matrix(scene.current.view_matrix)) * model_normal;
	uvec4 surface = page.surface;
	bool compressed = bool(surface.w & 1u);
	bool tangent = bool(surface.w & 2u);
	bool color = bool(surface.w & 4u);
	Triangle result;
	for (uint i = 0u; i < 3u; ++i) {
		uint v = indices.data[page.first_index + 3u * tri + i];
		vec4 position = load_position(surface, v);
		uint axis = surface.y + v * (compressed || !tangent ? 1u : 2u);
		vec4 nt = vec4(unpackUnorm2x16(vertices.data[axis]), 0.0, 1.0);
		if (!compressed) {
			// The last tangent-less normal has a padded word, as in MeshStorage.
			nt.zw = unpackUnorm2x16(vertices.data[axis + 1u]);
		}
		vec3 n, t, b, vertex;
		_unpack_vertex_attributes(position, inst.compressed_aabb_position_pad.xyz, inst.compressed_aabb_size_pad.xyz, nt, n, t, b, vertex);
		result.current[i] = rigid_clip(scene.current.projection_matrix, modelview, vertex);
		result.previous[i] = rigid_clip(scene.previous.projection_matrix, history, vertex);
		result.n[i] = normalize(normal_matrix * n);
		result.t[i] = normalize(mat3(modelview) * t);
		result.b[i] = normalize(mat3(modelview) * b);

		uint attr = surface.z + v * (surface.w >> 4u);
		vec3 tint = vec3(1.0);
		if (color && bool(material.flags & VERTEX_COLOR)) {
			tint = unpackUnorm4x8(vertices.data[attr]).rgb;
			if (bool(material.flags & VERTEX_SRGB)) {
				tint = mix(pow((tint + 0.055) * (1.0 / 1.055), vec3(2.4)), tint * (1.0 / 12.92), lessThan(tint, vec3(0.04045)));
			}
		}
		result.color[i] = tint;
		vec2 uv = vec2(0.0);
		if (bool(surface.w & 8u)) {
			attr += uint(color);
			uv = compressed ? unpackUnorm2x16(vertices.data[attr]) : uintBitsToFloat(uvec2(vertices.data[attr], vertices.data[attr + 1u]));
		}
		if (inst.uv_scale != vec4(0.0)) {
			uv = (uv - 0.5) * inst.uv_scale.xy;
		}
		result.uv[i] = uv * material.uv_transform.xy + material.uv_transform.zw;
	}
	return result;
}

// Solve sum(lambda * (clip.xy - ndc * clip.w)) == 0 and sum(lambda) == 1.
// Homogeneous edge equations also work for triangles crossing the near plane.
vec3 plane_weights(mat3x4 clip, vec2 ndc) {
	vec3 w = vec3(clip[0].w, clip[1].w, clip[2].w);
	vec3 x = vec3(clip[0].x, clip[1].x, clip[2].x) - ndc.x * w;
	vec3 y = vec3(clip[0].y, clip[1].y, clip[2].y) - ndc.y * w;
	vec3 edges = cross(x, y);
	return edges / dot(edges, vec3(1.0));
}

#define SAMPLE(tex, coord) textureGrad(sampler2D(tex, material_sampler), coord, dx, dy)

vec3 shading_normal(Triangle tri, vec3 weights, vec2 uv, vec2 dx, vec2 dy, float side, Material material) {
	vec3 n = (tri.n * weights) * side;
	if (!bool(material.flags & NORMAL_MAP)) {
		return normalize(n);
	}
	return apply_normal_map(n, tri.t * weights, tri.b * weights, SAMPLE(tex_normal, uv).rg, material.metal_rough_normal_ao.z);
}

void main() {
	uvec4 range = bins.data[params.bin];
	uint invocation = gl_GlobalInvocationID.x + gl_WorkGroupID.y * range.z;
	if (invocation >= range.x) {
		return;
	}
	uvec2 pixel = pixels.data[range.y + invocation];
	ivec2 p = ivec2(pixel.x & 0xffffu, pixel.x >> 16u);
	Page page = pages.data[page_index(pixel.y)];
	float side = (pixel.y & 0x80000000u) != 0u ? -1.0 : 1.0;
	Material material = materials.data[params.bin];
	Triangle tri = load_triangle(page, pixel.y & 0xffffu, material);

	vec2 step_ndc = 2.0 / vec2(params.size);
	vec2 ndc = (vec2(p - params.origin) + 0.5) * step_ndc - 1.0;
	vec3 center = plane_weights(tri.current, ndc);
	vec3 right = plane_weights(tri.current, ndc + vec2(step_ndc.x, 0.0));
	vec3 down = plane_weights(tri.current, ndc + vec2(0.0, step_ndc.y));
	vec2 uv = tri.uv * center;
	vec2 dx = tri.uv * right - uv;
	vec2 dy = tri.uv * down - uv;

	vec3 albedo = material.albedo_specular.rgb * (SAMPLE(tex_albedo, uv).rgb * (tri.color * center));
	vec4 mr = SAMPLE(tex_metal_or_orm, uv);
	bool orm = bool(material.flags & ORM);
	float metallic = orm ? mr.b : dot(mr, material.metal_channel) * material.metal_rough_normal_ao.x;
	float roughness = orm ? mr.g : dot(SAMPLE(tex_rough, uv), material.rough_channel) * material.metal_rough_normal_ao.y;
	float ao = 1.0;
	if (bool(material.flags & AO)) {
		ao = orm ? mr.r : dot(SAMPLE(tex_ao, uv), material.ao_channel);
	}
	vec3 emission = vec3(0.0);
	if (bool(material.flags & EMISSION)) {
		vec3 e = SAMPLE(tex_emission, uv).rgb;
		vec3 base = material.emission_energy.rgb;
		emission = (bool(material.flags & MULTIPLY) ? base * e : base + e) * material.emission_energy.a;
	}
	vec3 geometric = normalize((tri.n * center) * side);
	vec3 normal = shading_normal(tri, center, uv, dx, dy, side, material);
	imageStore(normal_roughness, p, pack_normal_roughness(normal, roughness, instances.data[page.owner].flags));
	if (params.limit_roughness != 0u) {
		vec3 dndu = shading_normal(tri, right, tri.uv * right, dx, dy, side, material) - normal;
		vec3 dndv = shading_normal(tri, down, tri.uv * down, dx, dy, side, material) - normal;
		roughness = limit_normal_roughness(roughness, dndu, dndv, scene.current.roughness_limiter_amount, scene.current.roughness_limiter_limit);
	}

	vec4 current = tri.current * center;
	vec4 history = tri.previous * center;
	vec2 motion = 0.5 * ((history.xy / history.w - scene.previous.taa_jitter) - (current.xy / current.w - scene.current.taa_jitter));
	uint owner = gbuffer_pack_index(page.owner, bool(material.flags & GBUFFER_BURLEY_BIT));
	uint light = gbuffer_pack_emission(emission * scene.current.emissive_exposure_normalization);
	imageStore(albedo_metallic, p, gbuffer_pack_albedo_metallic(albedo, metallic));
	imageStore(normals, p, gbuffer_pack_normals(normal, geometric));
	imageStore(surface_params, p, clamp(vec4(roughness, material.albedo_specular.a, ao, material.metal_rough_normal_ao.w), 0.0, 1.0));
	imageStore(index_emission, p, uvec4(owner, light, 0u, 0u));
	imageStore(velocity, p, vec4(motion, 0.0, 0.0));
}
