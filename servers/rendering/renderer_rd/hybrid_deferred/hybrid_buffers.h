/**************************************************************************/
/*  hybrid_buffers.h                                                      */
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

#include "hybrid_gpu_layout.h"
#include "radiance_cache.h"

#include "core/templates/local_vector.h"
#include "servers/rendering/renderer_rd/storage_rd/render_buffer_custom_data_rd.h"
#include "servers/rendering/rendering_device.h"

#define RB_SCOPE_HYBRID_DEFERRED SNAME("hybrid_deferred")

class RenderDataRD;

namespace RendererRD {

class RadianceGI;

class HybridBuffers : public RenderBufferCustomDataRD {
	GDCLASS(HybridBuffers, RenderBufferCustomDataRD);
	friend class RadianceGI;
	friend class HybridDeferredRD;

	static constexpr int PROBE_BATCHES = 8;

public:
	enum Attachment {
		ALBEDO_METALLIC,
		NORMALS,
		SURFACE,
		INDEX_EMISSION,
		VELOCITY,
		MRT_COUNT,
	};
	static_assert(MRT_COUNT == 5);
	static constexpr RD::DataFormat RADIANCE_FORMAT = RD::DATA_FORMAT_B10G11R11_UFLOAT_PACK32;
	static constexpr RD::DataFormat FORMATS[MRT_COUNT] = {
		RD::DATA_FORMAT_R8G8B8A8_UNORM,
		RD::DATA_FORMAT_R16G16B16A16_UNORM,
		RD::DATA_FORMAT_R8G8B8A8_UNORM,
		RD::DATA_FORMAT_R32G32_UINT,
		RD::DATA_FORMAT_R16G16_SFLOAT,
	};
	static constexpr uint32_t MRT_USAGE = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
	static constexpr uint32_t HISTORY_USAGE = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;

	struct History {
		RID radiance;
		RID geometry;
		RID placement;
		RID probe_batches;
		RID probe_guide; // Four RGBA8 rows of log luminance per anchor.
		RID signal[2]; // Diffuse, glossy.
		RID broad; // Premultiplied local lobe, accumulated with diffuse.
		RID moments[2];
	};
	struct View {
		History history[2];
		RID hiz;
		LocalVector<RID> hiz_mips;
		RID occlusion_hiz; // Reverse-Z minimum, independent of RadianceGI history.
		LocalVector<RID> occlusion_mips;
		uint64_t occlusion_frame = UINT64_MAX;
		Rect2i occlusion_region;
		RID frame_uniforms;
		RID motion;
		RID filtered_probes;
		RID probe_list;
		RID probe_indirect;
		RID reflection_tiles;
		RID reflection_indirect;
		RID reflection; // Broad and glossy composition, not temporal history.
		RID hit_distance;
		RID raw[2];
		RID wavelet; // Diffuse scratch, then glossy trace and wavelet scratch.
		RID filtered[2];
		Projection previous_projection;
		Projection previous_unjittered;
		Transform3D previous_camera;
		Rect2i previous_region;
		Vector2 previous_jitter;
		float previous_exposure = 1.0f;
		uint64_t last_frame = 0;
		Size2i probe_tiles;
		Size2i signal_size;
		uint32_t signal_scale = 1;
		bool allocated = false;
		uint32_t read_index = 0;
		bool history_valid = false;
		bool previous_hwrt = false;
	};

private:
	Ref<RadianceCache> world_cache;
	RenderSceneBuffersRD *buffers = nullptr;
	LocalVector<View> views;
	bool direct_subpass = false;
	RID layered_mrt[VELOCITY]; // Velocity belongs to RenderSceneBuffersRD.
	RID msaa_reuse_mask;
	RID msaa_radiance;
	// Multiview draws share one instance stream and thus one metadata table.
	LocalVector<HybridGPU::Metadata> metadata_staging;
	RID metadata;
	uint32_t metadata_capacity = 0;
	uint32_t metadata_count = 0;

	static RD::AttachmentFormat get_material_format(uint32_t p_index, RD::TextureSamples p_samples, bool p_subpass);
	static Vector<RD::FramebufferPass> get_direct_passes(bool p_split);
	RID allocate_hiz(const StringName &p_name, Size2i p_size, LocalVector<RID> &r_mips);
	bool allocate_radiance(uint32_t p_view, bool p_half_resolution);

public:
	~HybridBuffers() override { free_data(); }
	void configure(RenderSceneBuffersRD *p_buffers) override;
	void free_data() override;
	RadianceCache *get_world_cache() const { return world_cache.ptr(); }
	bool is_configured() const { return buffers != nullptr; }
	static bool same_camera(const RenderDataRD &p_data);
	static bool supports_samples(RD::TextureSamples p_samples);
	static bool supports_direct_subpass();
	static RD::FramebufferFormatID get_pipeline_format(RD::TextureSamples p_samples, uint32_t p_views, bool p_storage, RD::DataFormat p_color, RD::DataFormat p_specular);
	bool uses_direct_subpass() const { return direct_subpass; }
	RID get_framebuffer(RID p_specular) const;
	RID get_mrt(Attachment p_attachment) const;
	RID get_msaa_reuse_mask() const { return msaa_reuse_mask; }
	RID get_msaa_radiance() const { return msaa_radiance; }
	static RID get_sampled_depth(RenderSceneBuffersRD &p_buffers, bool p_require_d32 = false);
	RID get_or_create_occlusion_hiz(uint32_t p_view);
	const View &get_view(uint32_t p_view) const { return views[p_view]; }
	RID get_radiance_diffuse(uint32_t p_view) const;
	RID get_radiance_specular(uint32_t p_view) const;
	RID get_radiance_geometry(uint32_t p_view) const;
	RID get_radiance_hiz(uint32_t p_view) const;
	// RG = log luminance moments, B = accepted history length, A = specular hit distance.
	RID get_radiance_confidence(uint32_t p_view, bool p_specular = false) const;
	void commit_history(uint32_t p_view);
	void invalidate_history();
	void invalidate_history(uint32_t p_view) { views[p_view].history_valid = false; }
	HybridGPU::Metadata *begin_metadata(uint32_t p_count);
	bool upload_metadata();
	RID get_metadata_buffer() const { return metadata; }
	uint32_t get_metadata_count() const { return metadata_count; }
};

} // namespace RendererRD
