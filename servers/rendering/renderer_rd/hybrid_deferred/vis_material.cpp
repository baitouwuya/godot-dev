/**************************************************************************/
/*  vis_material.cpp                                                      */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "vis_material.h"

#include "servers/rendering/renderer_rd/forward_clustered/scene_shader_forward_clustered.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

namespace RendererRD {

RID VisMaterial::prepare(const MaterialStorage::MaterialData &p_material, const MaterialStorage::Samplers &p_samplers, RID p_shader) {
	using SceneShader = RendererSceneRenderImplementation::SceneShaderForwardClustered;
	const auto &material = static_cast<const SceneShader::MaterialData &>(p_material);
	const SceneShader::ShaderData &shader = *material.shader_data;
	MaterialStorage *storage = MaterialStorage::get_singleton();
	const RID rid = material.get_material_rid();
	const Variant marker = storage->material_get_param(rid, SNAME("_hybrid_base_material"));
	if (marker.get_type() != Variant::VECTOR4I || material.next_pass.is_valid() || material.material_feedback_rid.is_valid() ||
			!material.render_target_cache.is_empty() || shader.uses_alpha_clip || !shader.has_gbuffer()) {
		return RID();
	}
	const Vector4i signature = marker;
	if (uint32_t(signature.x) != storage->material_get_shader_id(rid) || shader.uniforms.has(SNAME("_hybrid_base_material"))) {
		return RID();
	}
	// Read the exact linearized std140 values and resolved RD texture views,
	// including hint defaults, from the same update that built the hardware set.
	const Vector<uint8_t> &ubo = material.get_linear_uniform_data();
	const Vector<RID> &textures = material.get_texture_cache();
	if (ubo.is_empty() || textures.size() != shader.texture_uniforms.size()) {
		return RID();
	}
	auto copy = [&](const StringName &p_name, float *p_dst, int p_count) {
		const uint32_t offset = shader.ubo_offsets[shader.uniforms[p_name].order];
		memcpy(p_dst, ubo.ptr() + offset, sizeof(float) * p_count);
	};
	auto texture = [&](const StringName &p_name) {
		return textures[shader.uniforms[p_name].texture_order];
	};

	flags = shader.diffuse_burley ? BURLEY : 0u;
	flags |= signature.y ? VERTEX_COLOR : 0u;
	flags |= signature.z ? VERTEX_SRGB : 0u;
	flags |= signature.w ? MULTIPLY : 0u;
	copy(SNAME("albedo"), albedo_specular, 3);
	copy(SNAME("uv1_scale"), uv_transform, 2);
	copy(SNAME("uv1_offset"), uv_transform + 2, 2);

	const auto &albedo = shader.uniforms[SNAME("texture_albedo")];
	static_assert(int(ShaderLanguage::FILTER_LINEAR_MIPMAP_ANISOTROPIC) + int(RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST) == int(RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS_ANISOTROPIC));
	const auto filter = RSE::CanvasItemTextureFilter(int(RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST) + int(albedo.filter));
	const RID sampler = p_samplers.get_sampler(filter, albedo.repeat == ShaderLanguage::REPEAT_ENABLE ? RSE::CANVAS_ITEM_TEXTURE_REPEAT_ENABLED : RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	const RID color = texture(SNAME("texture_albedo"));
	RID metal;
	// Inactive bindings must still name a valid sampled image.
	RID rough = color;
	RID normal = color;
	RID ao = color;
	RID emission = color;
	if (shader.uniforms.has(SNAME("texture_orm"))) {
		flags |= ORM;
		metal = texture(SNAME("texture_orm"));
		albedo_specular[3] = 0.5f; // Default SPECULAR, ORM writes only G and B.
	} else {
		copy(SNAME("specular"), albedo_specular + 3, 1);
		copy(SNAME("metallic"), metal_rough_normal_ao, 1);
		copy(SNAME("roughness"), metal_rough_normal_ao + 1, 1);
		copy(SNAME("metallic_texture_channel"), metal_channel, 4);
		metal = texture(SNAME("texture_metallic"));
		rough = texture(SNAME("texture_roughness"));
		// BaseMaterial3D compiles this channel as a constant, unlike metallic.
		using Uniform = ShaderLanguage::ShaderNode::Uniform;
		const auto hint = shader.uniforms[SNAME("texture_roughness")].hint;
		if (hint == Uniform::HINT_ROUGHNESS_GRAY) {
			rough_channel[0] = rough_channel[1] = rough_channel[2] = 0.333333f;
		} else if (hint >= Uniform::HINT_ROUGHNESS_R && hint <= Uniform::HINT_ROUGHNESS_A) {
			rough_channel[hint - Uniform::HINT_ROUGHNESS_R] = 1.0f;
		} else {
			return RID();
		}
	}
	if (shader.uniforms.has(SNAME("normal_scale"))) {
		flags |= NORMAL_MAP;
		copy(SNAME("normal_scale"), metal_rough_normal_ao + 2, 1);
		normal = texture(SNAME("texture_normal"));
	}
	if (shader.uniforms.has(SNAME("ao_light_affect"))) {
		flags |= AO;
		copy(SNAME("ao_light_affect"), metal_rough_normal_ao + 3, 1);
		if (!(flags & ORM)) {
			copy(SNAME("ao_texture_channel"), ao_channel, 4);
			ao = texture(SNAME("texture_ambient_occlusion"));
		}
	}
	if (shader.uniforms.has(SNAME("emission_energy"))) {
		flags |= EMISSION;
		copy(SNAME("emission"), emission_energy, 3);
		copy(SNAME("emission_energy"), emission_energy + 3, 1);
		emission = texture(SNAME("texture_emission"));
	}

	return UniformSetCacheRD::get_singleton()->get_cache(p_shader, 1,
			RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 0, sampler),
			RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 1, color),
			RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 2, metal),
			RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 3, rough),
			RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 4, normal),
			RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 5, ao),
			RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 6, emission));
}

} // namespace RendererRD
