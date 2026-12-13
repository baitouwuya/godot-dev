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

namespace RendererRD {

class RadianceGI;

class HybridBuffers : public RenderBufferCustomDataRD {
	GDCLASS(HybridBuffers, RenderBufferCustomDataRD);
	friend class RadianceGI;

public:
	enum Attachment {
		ALBEDO_METALLIC,
		NORMALS,
		SURFACE,
		EMISSION,
		METADATA_INDEX,
		VELOCITY,
		MRT_COUNT,
	};
	static_assert(MRT_COUNT == 6);
	static constexpr RD::DataFormat FORMATS[MRT_COUNT] = {
		RD::DATA_FORMAT_R8G8B8A8_UNORM,
		RD::DATA_FORMAT_R16G16B16A16_UNORM,
		RD::DATA_FORMAT_R8G8B8A8_UNORM,
		RD::DATA_FORMAT_B10G11R11_UFLOAT_PACK32,
		RD::DATA_FORMAT_R32_UINT,
		RD::DATA_FORMAT_R16G16_SFLOAT,
	};
	static constexpr uint32_t MRT_USAGE = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
	static constexpr uint32_t HISTORY_USAGE = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;

	// Single-sample scratch reused after each masked composite, including between eyes.
	struct LightingTargets {
		RID diffuse_transmittance;
		RID specular_metallic;
		RID motion_coverage;
		RID scene_radiance;
	};
	struct History {
		RID radiance;
		RID geometry;
		RID placement;
		RID signal[2]; // Diffuse, specular.
		RID moments[2];
	};
	struct View {
		RID mrt[MRT_COUNT];
		History history[2];
		RID hiz;
		LocalVector<RID> hiz_mips;
		RID frame_uniforms;
		RID motion;
		RID probe_sh[2];
		RID probe_list;
		RID probe_indirect;
		RID reflection_tiles;
		RID reflection_indirect;
		RID hit_distance;
		RID raw[2];
		RID wavelet; // Intermediate only; the last pass reuses raw[signal].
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
	};

private:
	Ref<RadianceCache> world_cache;
	RenderSceneBuffersRD *buffers = nullptr;
	LocalVector<View> views;
	RID layered_mrt[MRT_COUNT];
	LightingTargets lighting;
	// Multiview draws share one instance stream and thus one metadata table.
	LocalVector<HybridGPU::Metadata> metadata_staging;
	RID metadata;
	RID empty_geometry;
	uint32_t metadata_capacity = 0;
	uint32_t metadata_count = 0;

	bool allocate_radiance(uint32_t p_view, bool p_half_resolution);
	static RID _get_framebuffer(uint32_t p_views, const RID *p_mrt, RID p_depth);

public:
	~HybridBuffers() override { free_data(); }
	void configure(RenderSceneBuffersRD *p_buffers) override;
	void free_data() override;
	RadianceCache *get_world_cache() const { return world_cache.ptr(); }
	bool is_configured() const { return buffers != nullptr; }
	static bool supports_samples(RD::TextureSamples p_samples);
	static RD::FramebufferFormatID get_pipeline_format(RD::TextureSamples p_samples, uint32_t p_views, bool p_storage);
	RID get_framebuffer() const;
	RID get_mrt(Attachment p_attachment) const { return layered_mrt[p_attachment]; }
	const LightingTargets &get_lighting() const { return lighting; }
	RID get_view_framebuffer(uint32_t p_view) const;
	const View &get_view(uint32_t p_view) const { return views[p_view]; }
	RID get_radiance_diffuse(uint32_t p_view) const;
	RID get_radiance_specular(uint32_t p_view) const;
	RID get_radiance_hiz(uint32_t p_view) const;
	// RG = log luminance moments, B = accepted history length, A = specular hit distance.
	RID get_radiance_confidence(uint32_t p_view, bool p_specular = false) const;
	void commit_history(uint32_t p_view);
	void invalidate_history();
	void invalidate_history(uint32_t p_view) { views[p_view].history_valid = false; }
	RID get_empty_geometry() const { return empty_geometry; }
	HybridGPU::Metadata *begin_metadata(uint32_t p_count);
	bool upload_metadata();
	RID get_metadata_buffer() const { return metadata; }
	uint32_t get_metadata_count() const { return metadata_count; }
};

} // namespace RendererRD
