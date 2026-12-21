/**************************************************************************/
/*  hybrid_rt_scene.h                                                     */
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

#pragma once

#include "servers/rendering/renderer_scene_render.h"

namespace RendererRD {

// One scene per viewport, shared by both eyes. MeshStorage owns the BLASes.
class HybridRTScene {
	RID tlas;
	RID instance_data_buffer;
	uint32_t capacity = 0;
	uint32_t instance_count = 0;
	uint64_t blas_invalidation = 0;

public:
	// std430: struct RTInstanceData { vec4 albedo_roughness; vec4 emission_metallic; };
	// layout(std430, ...) readonly buffer RTInstances { RTInstanceData rt_instances[]; };
	// For a committed triangle, index with rayQueryGetIntersectionInstanceCustomIndexEXT(q, true).
	// One record per opaque surface per transform. RGB is scene-linear, before exposure.
	struct alignas(16) RTInstanceData {
		float albedo_roughness[4] = { 1, 1, 1, 1 };
		float emission_metallic[4] = {};
	};
	static_assert(sizeof(RTInstanceData) == 32 && alignof(RTInstanceData) == 16);
	static_assert(offsetof(RTInstanceData, albedo_roughness) == 0 && offsetof(RTInstanceData, emission_metallic) == 16);

	HybridRTScene() = default;
	HybridRTScene(const HybridRTScene &) = delete;
	HybridRTScene &operator=(const HybridRTScene &) = delete;
	~HybridRTScene();

	static bool is_supported();
	// Call on the render thread outside command lists, before binding either resource.
	// Transforms and query rays use world space. No geometry pointers are retained.
	void update(const LocalVector<RendererSceneRender::WorldRegionGeometry> &p_geometry, const Vector3 &p_camera, float p_max_distance);
	void clear();
	bool is_valid() const;
	RID get_tlas() const { return is_valid() ? tlas : RID(); }
	RID get_instance_data_buffer() const { return is_valid() ? instance_data_buffer : RID(); }
	uint32_t get_instance_count() const { return is_valid() ? instance_count : 0; }
};

} // namespace RendererRD
