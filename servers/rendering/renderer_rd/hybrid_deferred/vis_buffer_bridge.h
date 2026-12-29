/**************************************************************************/
/*  vis_buffer_bridge.h                                                   */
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

#include "meshlet_culling.h"
#include "vis_material.h"

namespace RendererRD {

class VisBufferBridge {
	struct Pipelines;
	Pipelines *pipelines = nullptr;

	struct Page {
		uint32_t owner;
		uint32_t bin;
		uint32_t first_index;
		uint32_t pad;
		MeshStorage::VisSurface surface;
	};
	static_assert(sizeof(Page) == 32 && offsetof(Page, surface) == 16);
	struct RasterPush {
		uint32_t owner;
		uint32_t first_page;
		uint32_t flip_back;
		uint32_t command_word;
	};
	static_assert(sizeof(RasterPush) == 16);
	struct Draw {
		RID pipeline[2]; // Pulled corners, indexed primitives.
		RID vertex_array;
		uint32_t slot;
		RasterPush push;
	};
	struct Buffer {
		RID rid;
		uint32_t bytes = 0;
		bool reserve(uint32_t p_bytes, bool p_indirect = false);
		~Buffer();
	};
	Buffer page_buffer;
	Buffer material_buffer;
	Buffer bin_buffer;
	Buffer dispatch_buffer;
	Buffer pixel_buffer;
	Buffer command_copy;
	LocalVector<Draw> draws;
	LocalVector<Page> pages;
	LocalVector<VisMaterial> materials;
	LocalVector<RID> texture_sets;
	HashMap<RID, uint32_t> material_bins;
	LocalVector<uint8_t> routed;

	RID framebuffer;
	RID visibility;
	RID depth;
	Rect2i region;
	RID raster_sets[2];
	RID late_depth_framebuffer;
	enum Stage {
		COUNT,
		PREFIX,
		SCATTER,
		SHADE,
		STAGES,
	};
	RID sets[STAGES];

public:
	bool supported = false;
	~VisBufferBridge();
	bool begin(const RenderDataRD &p_data, const HybridBuffers &p_buffers, uint32_t p_elements);
	void add(const MeshletCulling &p_meshlets, uint32_t p_owner, uint32_t p_repeat, void *p_surface, const MaterialStorage::MaterialData &p_material, const MaterialStorage::Samplers &p_samplers, RD::PolygonCullMode p_cull, bool p_flip_back);
	bool prepare(const MeshletCulling &p_meshlets, const HybridBuffers &p_buffers, RID p_scene, RID p_instances, RID p_normal_roughness, RID p_best_fit, RID p_nearest);
	bool owns(uint32_t p_element) const { return routed[p_element]; }
	bool has_hardware_depth() const { return draws.size() < routed.size(); }
	uint32_t get_draw_count() const { return draws.size(); }
	RID get_late_depth_framebuffer() const { return late_depth_framebuffer; }
	void raster(const MeshletCulling &p_meshlets, bool p_late, RD::DrawFlags p_flags) const;
	void shade(bool p_limit_roughness) const;
};

} // namespace RendererRD
