/**************************************************************************/
/*  hybrid_deferred_rd.h                                                  */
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
#include "radiance_cache.h"
#include "radiance_gi.h"
#include "vis_buffer_bridge.h"

#include "core/string/ustring.h"
#include "servers/rendering/rendering_device.h"

class RenderDataRD;
class RenderSceneBuffersRD;

namespace RendererRD {

// Owned by the clustered renderer. Borrowed frame inputs must not outlive the render call.
class HybridDeferredRD {
	struct Pipelines;
	RadianceCache::Kernels *cache_kernels = nullptr;
	Pipelines *pipelines = nullptr;
	RadianceGI radiance_gi;
	RID cache_capture_records;
	uint32_t supported_sample_mask = 0;
	bool direct_subpass_supported = false;
	RenderingDevice *rd = nullptr;

public:
	MeshletCulling meshlets;
	VisBufferBridge bridge;

	struct ViewInput {
		RID specular_target;
	};
	struct FrameInput {
		const RenderDataRD &render_data;
		RID scene_set;
		RID pass_set;
		uint32_t sc_packed_0;
		uint32_t sc_packed_1;
		RID normal_roughness;
		uint32_t empty_cluster_flags = 0;
		ViewInput views[RendererSceneRender::MAX_RENDER_VIEWS] = {};
	};

	static String get_unsupported_reason(const RenderingDevice &p_rd);

	void init(RenderingDevice &p_rd, String &r_scene_defines);
	void free();
	RadianceCache *get_world_cache(const Ref<RenderSceneBuffers> &p_buffers) const;
	void append_cache_uniforms(LocalVector<RD::Uniform> &r_uniforms, const RenderDataRD *p_render_data, RID p_empty_frame, RID p_empty_surface, const HybridBuffers *p_receivers) const;
	RID begin_cache_capture(RadianceCache &p_cache, uint64_t p_pass);
	void update_and_relight(RadianceCache &p_cache, RID p_environment, RID p_sky, const Color &p_background, float p_exposure = 1.0f);
	void configure_render_buffers(RenderSceneBuffersRD &p_buffers);
	// Call after the current depth prepass, outside draw lists. Only the returned
	// RID is valid for occlusion this frame. Null means skip the occlusion test.
	RID build_occlusion_hiz(const RenderDataRD &p_render_data, uint32_t p_view, RID p_refresh = RID());
	bool supports_samples(RD::TextureSamples p_samples) const { return supported_sample_mask & (1u << p_samples); }
	bool prewarm_direct_subpass() const { return direct_subpass_supported && !cache_kernels; }
	bool render_lighting(const FrameInput &p_frame, BitField<RD::DrawFlags> p_flags, const Vector<Color> &p_clear, RID p_subpass_framebuffer, RD::DrawListID p_subpass_draw);
	void resolve_velocity(const RenderDataRD &p_render_data);
	RID get_debug_route_framebuffer(RenderSceneBuffersRD &p_buffers) const;
	void render_debug(const RenderDataRD &p_render_data, RSE::ViewportDebugDraw p_mode, bool p_gbuffer_drawn, bool p_route_drawn);
};

} // namespace RendererRD
