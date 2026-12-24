/**************************************************************************/
/*  hybrid_rt_scene.cpp                                                   */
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

#include "hybrid_rt_scene.h"

#include "servers/rendering/renderer_geometry_instance.h"
#include "servers/rendering/renderer_rd/forward_clustered/scene_shader_forward_clustered.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/storage/variant_converters.h"

namespace RendererRD {

namespace {

using RTInstanceData = HybridRTScene::RTInstanceData;
using SceneShader = RendererSceneRenderImplementation::SceneShaderForwardClustered;

struct RTSurface {
	RID blas;
	RTInstanceData card;
};

bool get_opaque_card(RID p_material, RTInstanceData &r_card) {
	if (p_material.is_null()) {
		return true; // Default opaque white material.
	}
	MaterialStorage *materials = MaterialStorage::get_singleton();
	const auto *material = static_cast<const SceneShader::MaterialData *>(materials->material_get_data(p_material, MaterialStorage::SHADER_TYPE_3D));
	if (!material) {
		return false;
	}
	const SceneShader::ShaderData *shader = material->shader_data;
	// Raster cutouts may be deferred-eligible, but opaque ray queries cannot test their alpha.
	constexpr uint32_t reject = SceneShader::ShaderData::REJECT_INVALID_SHADER | SceneShader::ShaderData::REJECT_TRANSPARENCY |
			SceneShader::ShaderData::REJECT_CUSTOM_POSITION | SceneShader::ShaderData::REJECT_SCREEN_READ | SceneShader::ShaderData::REJECT_RASTER_MODE;
	if ((shader->deferred_rejections & reject) || shader->uses_alpha_clip || shader->writes_vertex_position()) {
		return false;
	}

	// Only sample uniforms declared by the current shader (e.g. emission can be disabled
	// while its old StandardMaterial3D parameter is still present in storage).
	auto param = [&](const StringName &p_name) -> Variant {
		if (!shader->uniforms.has(p_name)) {
			return Variant();
		}
		Variant value = materials->material_get_param(p_material, p_name);
		return value.get_type() == Variant::NIL ? shader->get_default_parameter(p_name) : value;
	};
	// Match the material UBO conversion: source colors are sRGB, plain vec3/vec4
	// ShaderMaterial uniforms are already linear. Texture detail lives in the cache.
	auto store_rgb = [&](const StringName &p_name, float *r_rgb, float p_scale) {
		const Variant value = param(p_name);
		if (value.get_type() != Variant::COLOR && value.get_type() != Variant::VECTOR3 && value.get_type() != Variant::VECTOR4) {
			return;
		}
		const bool linearize = shader->uniforms[p_name].hint != ShaderLanguage::ShaderNode::Uniform::HINT_COLOR_CONVERSION_DISABLED;
		const Vector4 color = convert_to_vector<Vector4>(value, linearize);
		for (int i = 0; i < 3; ++i) {
			r_rgb[i] = color[i] * p_scale;
		}
	};
	const Variant energy = param(SNAME("emission_energy"));
	store_rgb(SNAME("albedo"), r_card.albedo_roughness, 1.0f);
	store_rgb(SNAME("emission"), r_card.emission_metallic, energy.is_num() ? float(energy) : 1.0f);
	const Variant roughness = param(SNAME("roughness"));
	const Variant metallic = param(SNAME("metallic"));
	if (roughness.is_num()) {
		r_card.albedo_roughness[3] = roughness;
	}
	if (metallic.is_num()) {
		r_card.emission_metallic[3] = metallic;
	}
	return true;
}

void gather_surfaces(RID p_mesh, const RenderGeometryInstanceBase::Data &p_data, LocalVector<RTSurface> &r_surfaces) {
	MeshStorage *meshes = MeshStorage::get_singleton();
	uint32_t count = 0;
	const RID *materials = meshes->mesh_get_surface_count_and_materials(p_mesh, count);
	for (uint32_t i = 0; i < count; ++i) {
		RID material = p_data.material_override;
		if (material.is_null() && i < uint32_t(p_data.surface_materials.size())) {
			material = p_data.surface_materials[i];
		}
		RTSurface surface;
		if (!get_opaque_card(material.is_valid() ? material : materials[i], surface.card)) {
			continue;
		}
		surface.blas = meshes->mesh_surface_get_or_build_blas(p_mesh, i);
		if (surface.blas.is_valid()) {
			r_surfaces.push_back(surface);
		}
	}
}

} // namespace

HybridRTScene::~HybridRTScene() {
	clear();
}

void HybridRTScene::clear() {
	if (tlas.is_valid()) {
		RD::get_singleton()->free_rid(tlas);
		tlas = RID();
	}
	if (instance_data_buffer.is_valid()) {
		RD::get_singleton()->free_rid(instance_data_buffer);
		instance_data_buffer = RID();
	}
	capacity = 0;
	instance_count = 0;
}

bool HybridRTScene::is_supported() {
	return MeshStorage::supports_ray_query();
}

bool HybridRTScene::is_valid() const {
	// RD invalidates weak BLAS links without freeing the TLAS RID. Do not expose
	// a stale snapshot between mesh edits and the next update.
	return instance_count != 0 && blas_invalidation == MeshStorage::get_singleton()->get_blas_invalidation();
}

void HybridRTScene::update(const LocalVector<RendererSceneRender::WorldRegionGeometry> &p_geometry, const Vector3 &p_camera, float p_max_distance) {
	instance_count = 0;
	if (p_geometry.is_empty() || !is_supported() || p_max_distance <= 0.0f) {
		clear();
		return;
	}

	MeshStorage *meshes = MeshStorage::get_singleton();
	const real_t radius_squared = real_t(p_max_distance) * p_max_distance;
	auto nearby = [&](const AABB &p_bounds) {
		return p_camera.distance_squared_to(p_camera.clamp(p_bounds.position, p_bounds.get_end())) <= radius_squared;
	};
	LocalVector<RD::AccelerationStructureInstance> instances;
	LocalVector<RTInstanceData> cards;
	LocalVector<RTSurface> surfaces;
	for (const auto &entry : p_geometry) {
		const auto *geometry = static_cast<const RenderGeometryInstanceBase *>(entry.geometry);
		const RenderGeometryInstanceBase::Data &data = *geometry->data;
		const bool multi = data.base_type == RSE::INSTANCE_MULTIMESH;
		if ((!multi && data.base_type != RSE::INSTANCE_MESH) || geometry->mesh_instance.is_valid() || data.skeleton.is_valid() ||
				geometry->force_alpha < 1.0f || geometry->parent_fade_alpha < 1.0f || !nearby(entry.bounds)) {
			continue;
		}
		if (geometry->fade_near || geometry->fade_far) {
			const real_t distance = p_camera.distance_to(entry.bounds.get_center());
			if ((geometry->fade_near && distance < geometry->fade_near_end) || (geometry->fade_far && distance > geometry->fade_far_begin)) {
				continue;
			}
		}
		const RID mesh = multi ? meshes->multimesh_get_mesh(data.base) : data.base;
		if (mesh.is_null()) {
			continue;
		}
		const uint32_t copies = multi ? meshes->multimesh_get_instances_to_draw(data.base) : 1;
		const AABB bounds = multi ? meshes->mesh_get_aabb(mesh) : AABB();
		surfaces.clear();
		for (uint32_t j = 0; j < copies; ++j) {
			RD::AccelerationStructureInstance instance;
			instance.transform = geometry->transform;
			Color tint(1, 1, 1);
			if (multi) {
				Transform3D local;
				if (!meshes->multimesh_get_rt_instance(data.base, j, local, tint)) {
					break;
				}
				instance.transform *= local;
			}
			if (!instance.transform.is_finite() || instance.transform.basis.determinant() == 0) {
				continue; // Includes uninitialized (zero-scale) MultiMesh slots.
			}
			if (multi && !nearby(instance.transform.xform(bounds))) {
				continue;
			}
			if (surfaces.is_empty()) {
				gather_surfaces(mesh, data, surfaces);
				if (surfaces.is_empty()) {
					break;
				}
			}
			for (const RTSurface &surface : surfaces) {
				ERR_FAIL_COND_MSG(instances.size() >= (1u << 24), "RT scene exceeds the 24-bit instance ID range.");
				instance.id = instances.size();
				instance.blas = surface.blas;
				instances.push_back(instance);
				RTInstanceData card = surface.card;
				for (int channel = 0; channel < 3; ++channel) {
					card.albedo_roughness[channel] *= tint[channel];
				}
				cards.push_back(card);
			}
		}
	}

	if (instances.is_empty()) {
		clear();
		return;
	}
	RD *rd = RD::get_singleton();
	if (instances.size() > capacity) {
		clear();
		const uint32_t new_capacity = Math::next_power_of_2(instances.size());
		tlas = rd->tlas_create(new_capacity, RD::ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT);
		ERR_FAIL_COND(tlas.is_null());
		instance_data_buffer = rd->storage_buffer_create(new_capacity * sizeof(RTInstanceData));
		if (instance_data_buffer.is_null()) {
			clear();
			ERR_FAIL_MSG("Could not allocate RT instance data.");
		}
		capacity = new_capacity;
	}
	ERR_FAIL_COND(rd->buffer_update(instance_data_buffer, 0, cards.size() * sizeof(RTInstanceData), cards.ptr()) != OK);
	ERR_FAIL_COND(rd->tlas_build(tlas, instances) != OK);
	blas_invalidation = meshes->get_blas_invalidation();
	instance_count = instances.size();
}

} // namespace RendererRD
