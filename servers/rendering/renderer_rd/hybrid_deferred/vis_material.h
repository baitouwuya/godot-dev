/**************************************************************************/
/*  vis_material.h                                                        */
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

#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"

namespace RendererRD {

// std430 array element in vis_shade.glsl. Texture views stay in set 1.
struct alignas(16) VisMaterial {
	enum Flags : uint32_t {
		ORM = 1u,
		NORMAL_MAP = 2u,
		AO = 4u,
		EMISSION = 8u,
		MULTIPLY = 16u,
		VERTEX_COLOR = 32u,
		VERTEX_SRGB = 64u,
		BURLEY = 1u << 31,
	};
	float albedo_specular[4];
	float emission_energy[4];
	float metal_rough_normal_ao[4];
	float uv_transform[4];
	float metal_channel[4];
	float rough_channel[4];
	float ao_channel[4];
	uint32_t flags;

	RID prepare(const MaterialStorage::MaterialData &p_material, const MaterialStorage::Samplers &p_samplers, RID p_shader);
};
static_assert(sizeof(VisMaterial) == 128 && offsetof(VisMaterial, flags) == 112);

} // namespace RendererRD
