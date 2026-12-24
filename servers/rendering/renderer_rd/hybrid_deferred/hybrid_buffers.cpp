/**************************************************************************/
/*  hybrid_buffers.cpp                                                    */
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

#include "hybrid_buffers.h"

#include "radiance_gi.h"

#include "core/math/math_funcs_binary.h"
#include "servers/rendering/renderer_rd/framebuffer_cache_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_buffers_rd.h"

namespace RendererRD {

bool HybridBuffers::same_camera(const RenderDataRD &p_data) {
	// The culler aliases the previous camera to the current one on a temporal reset.
	const auto *current_camera = p_data.camera_data;
	const auto *previous_camera = p_data.prev_camera_data;
	return current_camera && previous_camera && current_camera != previous_camera &&
			current_camera->camera == previous_camera->camera && current_camera->scenario == previous_camera->scenario &&
			current_camera->view_count == previous_camera->view_count && current_camera->temporal_history_version == previous_camera->temporal_history_version;
}

bool HybridBuffers::supports_samples(RD::TextureSamples p_samples) {
	if (p_samples == RD::TEXTURE_SAMPLES_1) {
		return true;
	}
	for (RD::DataFormat format : { FORMATS[ALBEDO_METALLIC], FORMATS[NORMALS], RADIANCE_FORMAT, FORMATS[INDEX_EMISSION], FORMATS[VELOCITY] }) {
		if (!RD::get_singleton()->texture_supports_sampled_color_samples(format, p_samples)) {
			return false;
		}
	}
	return p_samples <= RD::TEXTURE_SAMPLES_8;
}

bool HybridBuffers::supports_direct_subpass() {
	// Metal 3 ends the encoder between RD subpasses; D3D12 binds SRVs.
	// Neither can read memoryless inputs across that boundary.
	RD *rd = RD::get_singleton();
	return rd->get_device_api_name() == "Vulkan" && rd->get_driver_trait(RDD::API_TRAIT_SUPPORTS_INPUT_ATTACHMENTS) &&
			rd->texture_is_format_supported_for_usage(RD::DATA_FORMAT_R32G32B32A32_UINT, MRT_USAGE) &&
			RenderSceneBuffersRD::get_depth_format(false, false, true) == RD::DATA_FORMAT_D32_SFLOAT_S8_UINT;
}

RD::AttachmentFormat HybridBuffers::get_material_format(uint32_t p_index, RD::TextureSamples p_samples, bool p_subpass) {
	RD::AttachmentFormat attachment;
	attachment.samples = p_samples;
	attachment.format = FORMATS[p_index];
	attachment.usage_flags = MRT_USAGE;
	if (!p_subpass && p_samples == RD::TEXTURE_SAMPLES_1 &&
			RD::get_singleton()->texture_is_format_supported_for_usage(attachment.format, MRT_USAGE | RD::TEXTURE_USAGE_STORAGE_BIT)) {
		attachment.usage_flags |= RD::TEXTURE_USAGE_STORAGE_BIT;
	}
	if (p_subpass) {
		// RD also requires SAMPLING_BIT for input uniforms. Vulkan strips it
		// on lazy allocations. Only surface has no debug-view consumer.
		attachment.usage_flags |= RD::TEXTURE_USAGE_INPUT_ATTACHMENT_BIT;
		if (p_index == SURFACE) {
			attachment.usage_flags |= RD::TEXTURE_USAGE_TRANSIENT_BIT;
		} else if (p_index == INDEX_EMISSION) {
			attachment.format = RD::DATA_FORMAT_R32G32B32A32_UINT; // Z holds the depth-equal fragment's D32 bits.
		}
	}
	return attachment;
}

Vector<RD::FramebufferPass> HybridBuffers::get_direct_passes(bool p_split) {
	RD::FramebufferPass geometry;
	geometry.color_attachments = { ALBEDO_METALLIC, NORMALS, SURFACE, INDEX_EMISSION, VELOCITY };
	geometry.depth_attachment = MRT_COUNT;
	RD::FramebufferPass direct;
	direct.input_attachments = { ALBEDO_METALLIC, NORMALS, SURFACE, INDEX_EMISSION };
	direct.preserve_attachments = { VELOCITY, MRT_COUNT };
	direct.color_attachments = { MRT_COUNT + 1 };
	if (p_split) {
		direct.color_attachments.push_back(MRT_COUNT + 2);
	}
	return { geometry, direct };
}

RD::FramebufferFormatID HybridBuffers::get_pipeline_format(RD::TextureSamples p_samples, uint32_t p_views, bool p_storage, RD::DataFormat p_color, RD::DataFormat p_specular) {
	const bool subpass = p_color != RD::DATA_FORMAT_MAX;
	const bool msaa = p_samples != RD::TEXTURE_SAMPLES_1;
	Vector<RD::AttachmentFormat> attachments;
	for (uint32_t i = 0; i < VELOCITY; i++) {
		attachments.push_back(get_material_format(i, p_samples, subpass));
	}
	RD::AttachmentFormat attachment;
	attachment.samples = p_samples;
	attachment.format = FORMATS[VELOCITY];
	attachment.usage_flags = RenderSceneBuffersRD::get_velocity_usage_bits(false, msaa, p_storage);
	attachments.push_back(attachment);
	attachment.format = RenderSceneBuffersRD::get_depth_format(false, msaa, p_storage);
	attachment.usage_flags = RenderSceneBuffersRD::get_depth_usage_bits(false, msaa, p_storage);
	attachments.push_back(attachment);
	if (!subpass) {
		return RD::get_singleton()->framebuffer_format_create(attachments, p_views);
	}
	attachment.format = p_color;
	attachment.usage_flags = RenderSceneBuffersRD::get_color_usage_bits(false, false, p_storage);
	attachments.push_back(attachment);
	if (p_specular != RD::DATA_FORMAT_MAX) {
		attachment.format = p_specular;
		attachments.push_back(attachment);
	}
	return RD::get_singleton()->framebuffer_format_create_multipass(attachments, get_direct_passes(p_specular != RD::DATA_FORMAT_MAX));
}

void HybridBuffers::configure(RenderSceneBuffersRD *p_buffers) {
	free_data();
	ERR_FAIL_NULL(p_buffers);
	if (p_buffers->get_render_target().is_null()) {
		return; // Reflection probes have no viewport depth target.
	}
	if (!supports_samples(p_buffers->get_texture_samples())) {
		WARN_PRINT_ONCE("Hybrid Deferred: exact sampled MRT sample count unavailable; keeping this viewport on clustered forward shading.");
		return;
	}
	if (RadianceGI::is_enabled()) {
		world_cache.instantiate();
	}
	buffers = p_buffers;
	views.resize(buffers->get_view_count());
	// GI needs current roughness before lighting; MSAA needs the quad classifier.
	// The mono path has no intervening compute, per-eye outputs or VRS rate changes.
	direct_subpass = world_cache.is_null() && buffers->get_texture_samples() == RD::TEXTURE_SAMPLES_1 && views.size() == 1 &&
			!buffers->has_texture(RB_SCOPE_VRS, RB_TEXTURE) && supports_direct_subpass();
	const StringName labels[VELOCITY] = { SNAME("albedo_metallic"), SNAME("normals"), SNAME("surface"), SNAME("index_emission") };
	for (uint32_t i = 0; i < VELOCITY; i++) {
		// The graph promotes discardable stores if a debug draw reads them.
		const RD::AttachmentFormat attachment = get_material_format(i, buffers->get_texture_samples(), direct_subpass);
		layered_mrt[i] = buffers->create_texture(RB_SCOPE_HYBRID_DEFERRED, labels[i], attachment.format, attachment.usage_flags, attachment.samples, Size2i(), 0, 1, true, direct_subpass);
		// RD can normalize a request to a lower sample count. Never mix it with the prepass depth.
		if (layered_mrt[i].is_null() || RD::get_singleton()->texture_get_format(layered_mrt[i]).samples != buffers->get_texture_samples()) {
			free_data();
			return;
		}
	}
	if (buffers->get_texture_samples() != RD::TEXTURE_SAMPLES_1) {
		msaa_reuse_mask = buffers->create_texture(RB_SCOPE_HYBRID_DEFERRED, SNAME("msaa_reuse_mask"), RD::DATA_FORMAT_R32_UINT, HISTORY_USAGE, RD::TEXTURE_SAMPLES_1, Size2i(), 1);
		if (msaa_reuse_mask.is_null()) {
			free_data();
			return;
		}
	}
	if (!upload_metadata()) {
		free_data();
	}
}

RID HybridBuffers::allocate_hiz(const StringName &p_name, Size2i p_size, LocalVector<RID> &r_mips) {
	const uint32_t mip_count = Image::get_image_required_mipmaps(p_size.x, p_size.y, Image::FORMAT_RF) + 1;
	const RID texture = buffers->create_texture(RB_SCOPE_HYBRID_DEFERRED, p_name, RD::DATA_FORMAT_R32_SFLOAT, HISTORY_USAGE, RD::TEXTURE_SAMPLES_1, p_size, 1, mip_count);
	if (texture.is_null()) {
		return RID();
	}
	r_mips.resize(mip_count);
	for (uint32_t mip = 0; mip < mip_count; ++mip) {
		r_mips[mip] = buffers->get_texture_slice(RB_SCOPE_HYBRID_DEFERRED, p_name, 0, mip);
		if (r_mips[mip].is_null()) {
			return RID();
		}
	}
	return texture;
}

RID HybridBuffers::get_or_create_occlusion_hiz(uint32_t p_view) {
	View &view = views[p_view];
	if (view.occlusion_hiz.is_null()) {
		view.occlusion_hiz = allocate_hiz("occlusion_hiz_eye_" + itos(p_view), (buffers->get_internal_size() / 2).maxi(1), view.occlusion_mips);
	}
	return view.occlusion_hiz;
}

bool HybridBuffers::allocate_radiance(uint32_t p_view, bool p_half_resolution) {
	View &view = views[p_view];
	const Size2i size = buffers->get_internal_size();
	const uint32_t target_scale = p_half_resolution && size.x >= 2 && size.y >= 2 ? 2 : 1;
	const Size2i target_signal_size = target_scale == 2 ? Size2i((size.x + 1) / 2, (size.y + 1) / 2) : size;
	if (view.allocated && view.signal_scale == target_scale && view.signal_size == target_signal_size) {
		return true;
	}
	const Size2i probe_tiles = (target_signal_size + Size2i(15, 15)) / 16;
	const Size2i signal_groups = (target_signal_size + Size2i(7, 7)) / 8;
	const String prefix = "radiance_eye_" + itos(p_view) + "_";
	const String sig_prefix = prefix + (target_scale == 2 ? "h_" : "f_");
	const auto texture = [&](const String &p_prefix, const String &p_name, RD::DataFormat p_format = RD::DATA_FORMAT_R16G16B16A16_SFLOAT, Size2i p_size = Size2i(), uint32_t p_layers = 1, uint32_t p_mips = 1, uint32_t p_usage = HISTORY_USAGE) {
		const StringName name = p_prefix + p_name;
		return buffers->has_texture(RB_SCOPE_HYBRID_DEFERRED, name) ? buffers->get_texture(RB_SCOPE_HYBRID_DEFERRED, name) :
				buffers->create_texture(RB_SCOPE_HYBRID_DEFERRED, name, p_format, p_usage, RD::TEXTURE_SAMPLES_1, p_size, p_layers, p_mips);
	};
	if (!view.allocated) {
		view.hiz = allocate_hiz(prefix + "hiz", size, view.hiz_mips);
		if (view.hiz.is_null()) {
			return false;
		}
		const bool msaa = buffers->get_texture_samples() != RD::TEXTURE_SAMPLES_1;
		if (msaa && msaa_radiance.is_null()) {
			// Resolve radiance by geometry ownership rather than averaging silhouettes.
			msaa_radiance = buffers->create_texture(RB_SCOPE_HYBRID_DEFERRED, SNAME("msaa_radiance"), RADIANCE_FORMAT, MRT_USAGE, buffers->get_texture_samples(), size, 1);
			if (msaa_radiance.is_null()) {
				return false;
			}
		}
		// Mono single-sample already has a 2D velocity SRV. MSAA needs the
		// selected sample index, and XR inputs are array SRVs even per eye.
		if (msaa || views.size() > 1) {
			view.motion = texture(prefix, "motion");
		}
		if (view.frame_uniforms.is_null()) {
			view.frame_uniforms = RD::get_singleton()->uniform_buffer_create(sizeof(HybridGPU::RadianceGIUniforms));
		}
		if (view.probe_indirect.is_null()) {
			view.probe_indirect = RD::get_singleton()->storage_buffer_create(16, {}, RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
		}
		if (((msaa || views.size() > 1) && view.motion.is_null()) || view.frame_uniforms.is_null() || view.probe_indirect.is_null()) {
			return false;
		}
		for (uint32_t i = 0; i < 2; ++i) {
			History &history = view.history[i];
			const String index = itos(i);
			// Single-sample writes the original packed capture format directly.
			// Only the nearest-sample MSAA resolve needs storage image support.
			history.radiance = msaa ? texture(prefix, "scene_" + index) :
					texture(prefix, "scene_" + index, RADIANCE_FORMAT, size, 1, 1, MRT_USAGE);
			history.geometry = texture(prefix, "geometry_" + index, RD::DATA_FORMAT_R32G32B32A32_UINT);
			if (history.radiance.is_null() || history.geometry.is_null()) {
				return false;
			}
		}
	}
	// One resolved grid followed by a ring of unfiltered quadrature batches.
	// Keep eight array layers (two anchors x four coefficients) on all devices.
	// Stack the visible environment and the premultiplied local field in Y.
	const Size2i fields(probe_tiles.x, probe_tiles.y * 2);
	const Size2i atlas(fields.x * (1 + PROBE_BATCHES), fields.y);
	view.filtered_probes = texture(sig_prefix, "filtered_probes", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, fields, 8);
	view.probe_tiles = probe_tiles;
	if (view.probe_list.is_valid()) {
		RD::get_singleton()->free_rid(view.probe_list);
	}
	const uint32_t max_probes = uint32_t(probe_tiles.x * probe_tiles.y * 2);
	view.probe_list = RD::get_singleton()->storage_buffer_create(max_probes * sizeof(uint32_t));
	if (view.filtered_probes.is_null() || view.probe_list.is_null()) {
		return false;
	}
	if (view.reflection_tiles.is_valid()) {
		RD::get_singleton()->free_rid(view.reflection_tiles);
		view.reflection_tiles = RID();
	}
	const uint32_t max_refl_tiles = MAX(1u, uint32_t(signal_groups.x * signal_groups.y));
	view.reflection_tiles = RD::get_singleton()->storage_buffer_create(max_refl_tiles * sizeof(uint32_t));
	if (view.reflection_indirect.is_null()) {
		view.reflection_indirect = RD::get_singleton()->storage_buffer_create(16, {}, RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
	}
	view.reflection = texture(sig_prefix, "reflection", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, target_signal_size);
	view.hit_distance = texture(sig_prefix, "hit_distance", RD::DATA_FORMAT_R32_SFLOAT, target_signal_size);
	view.wavelet = texture(sig_prefix, "wavelet", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, target_signal_size);
	if (view.reflection.is_null() || view.wavelet.is_null() || view.hit_distance.is_null() || view.reflection_tiles.is_null() || view.reflection_indirect.is_null()) {
		return false;
	}
	for (uint32_t i = 0; i < 2; ++i) {
		History &history = view.history[i];
		const String index = itos(i);
		history.placement = texture(sig_prefix, "placement_" + index, RD::DATA_FORMAT_R32_UINT, probe_tiles, 2);
		// Reprojection can follow an anchor into another tile or layer. Never
		// race a neighboring workgroup overwriting the previous frame's ring.
		history.probe_batches = texture(sig_prefix, "probe_batches_" + index, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, atlas, 8);
		history.probe_guide = texture(sig_prefix, "probe_guide_" + index, RD::DATA_FORMAT_R8G8B8A8_UNORM, probe_tiles, 8);
		history.broad = texture(sig_prefix, "broad_" + index, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, target_signal_size);
		view.raw[i] = texture(sig_prefix, "raw_" + index, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, target_signal_size);
		for (uint32_t j = 0; j < 2; ++j) {
			const String suffix = index + "_" + itos(j);
			history.signal[j] = texture(sig_prefix, "signal_" + suffix, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, target_signal_size);
			history.moments[j] = texture(sig_prefix, "moments_" + suffix, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, target_signal_size);
			if (history.signal[j].is_null() || history.moments[j].is_null()) {
				return false;
			}
		}
		if (view.raw[i].is_null() || history.placement.is_null() || history.probe_batches.is_null() || history.probe_guide.is_null() || history.broad.is_null()) {
			return false;
		}
	}
	if (view.allocated && view.signal_scale != target_scale) {
		view.history_valid = false;
	}
	view.signal_scale = target_scale;
	view.signal_size = target_signal_size;
	view.allocated = true;
	return true;
}

RID HybridBuffers::get_radiance_diffuse(uint32_t p_view) const {
	return p_view < views.size() && views[p_view].history_valid ? views[p_view].filtered[0] : RID();
}

RID HybridBuffers::get_radiance_specular(uint32_t p_view) const {
	return p_view < views.size() && views[p_view].history_valid ? views[p_view].filtered[1] : RID();
}

RID HybridBuffers::get_radiance_geometry(uint32_t p_view) const {
	if (p_view >= views.size() || !views[p_view].history_valid) {
		return RID();
	}
	const View &view = views[p_view];
	return view.history[view.read_index].geometry;
}

RID HybridBuffers::get_radiance_hiz(uint32_t p_view) const {
	return p_view < views.size() && views[p_view].history_valid ? views[p_view].hiz : RID();
}

RID HybridBuffers::get_radiance_confidence(uint32_t p_view, bool p_specular) const {
	return p_view < views.size() && views[p_view].history_valid ? views[p_view].history[views[p_view].read_index].moments[p_specular] : RID();
}

void HybridBuffers::free_data() {
	world_cache.unref();
	if (metadata.is_valid()) {
		RD::get_singleton()->free_rid(metadata);
		metadata = RID();
	}
	metadata_staging.reset();
	metadata_capacity = 0;
	metadata_count = 0;
	for (const View &view : views) {
		for (RID id : { view.frame_uniforms, view.probe_list, view.probe_indirect, view.reflection_tiles, view.reflection_indirect }) {
			if (id.is_valid()) {
				RD::get_singleton()->free_rid(id);
			}
		}
	}
	views.clear();
	msaa_reuse_mask = RID();
	msaa_radiance = RID();
	for (RID &attachment : layered_mrt) {
		attachment = RID();
	}
	if (buffers) {
		// Invalidates all dependent FramebufferCacheRD entries.
		buffers->clear_context(RB_SCOPE_HYBRID_DEFERRED);
		buffers = nullptr;
	}
}

// Query depth at draw time: an XR swapchain can replace the depth override.
RID HybridBuffers::get_sampled_depth(RenderSceneBuffersRD &p_buffers, bool p_require_d32) {
	const RD::TextureSamples samples = p_buffers.get_texture_samples();
	const RID depth = samples == RD::TEXTURE_SAMPLES_1 ? p_buffers.get_depth_texture() : p_buffers.get_depth_msaa();
	if (depth.is_null()) {
		return RID();
	}
	const RD::TextureFormat format = RD::get_singleton()->texture_get_format(depth);
	const Size2i size = p_buffers.get_internal_size();
	const uint32_t views = p_buffers.get_view_count();
	// The shader variant reflects the view dimension, not just the layer count.
	if ((p_require_d32 && format.format != RD::DATA_FORMAT_D32_SFLOAT_S8_UINT) ||
			format.texture_type != (views > 1 ? RD::TEXTURE_TYPE_2D_ARRAY : RD::TEXTURE_TYPE_2D) ||
			!(format.usage_bits & RD::TEXTURE_USAGE_SAMPLING_BIT) || !(format.usage_bits & RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) ||
			format.samples != samples || format.array_layers != views || format.width != uint32_t(size.x) || format.height != uint32_t(size.y)) {
		return RID();
	}
	return depth;
}

RID HybridBuffers::get_mrt(Attachment p_attachment) const {
	return p_attachment == VELOCITY ? buffers->get_velocity_buffer(buffers->get_texture_samples() != RD::TEXTURE_SAMPLES_1) : layered_mrt[p_attachment];
}

RID HybridBuffers::get_framebuffer(RID p_specular) const {
	ERR_FAIL_NULL_V(buffers, RID());
	const RID depth = get_sampled_depth(*buffers, direct_subpass);
	const RID velocity = get_mrt(VELOCITY);
	if (depth.is_null() || velocity.is_null()) {
		return RID();
	}
	if (direct_subpass) {
		Vector<RID> targets = { layered_mrt[ALBEDO_METALLIC], layered_mrt[NORMALS], layered_mrt[SURFACE], layered_mrt[INDEX_EMISSION], velocity, depth, buffers->get_internal_texture() };
		if (p_specular.is_valid()) {
			targets.push_back(p_specular);
		}
		return FramebufferCacheRD::get_singleton()->get_cache_multipass(targets, get_direct_passes(p_specular.is_valid()));
	}
	if (buffers->has_texture(RB_SCOPE_VRS, RB_TEXTURE)) {
		return FramebufferCacheRD::get_singleton()->get_cache_multiview(views.size(), layered_mrt[ALBEDO_METALLIC], layered_mrt[NORMALS],
				layered_mrt[SURFACE], layered_mrt[INDEX_EMISSION], velocity, depth, buffers->get_texture(RB_SCOPE_VRS, RB_TEXTURE));
	}
	return FramebufferCacheRD::get_singleton()->get_cache_multiview(views.size(), layered_mrt[ALBEDO_METALLIC], layered_mrt[NORMALS],
			layered_mrt[SURFACE], layered_mrt[INDEX_EMISSION], velocity, depth);
}

void HybridBuffers::commit_history(uint32_t p_view) {
	ERR_FAIL_UNSIGNED_INDEX(p_view, views.size());
	views[p_view].read_index ^= 1;
	views[p_view].history_valid = true;
}

void HybridBuffers::invalidate_history() {
	for (View &view : views) {
		view.occlusion_frame = UINT64_MAX;
		view.history_valid = false;
		view.read_index = 0;
	}
}

HybridGPU::Metadata *HybridBuffers::begin_metadata(uint32_t p_count) {
	metadata_count = 0;
	metadata_staging.resize_uninitialized(p_count);
	return metadata_staging.ptr();
}

bool HybridBuffers::upload_metadata() {
	metadata_count = 0;
	ERR_FAIL_NULL_V(buffers, false);
	ERR_FAIL_COND_V(metadata_staging.size() > UINT32_MAX / sizeof(HybridGPU::Metadata), false);
	const uint32_t count = metadata_staging.size();
	RD *rd = RD::get_singleton();
	if (metadata.is_null() || count > metadata_capacity) {
		// Grow geometrically, but never overflow the RD byte-size argument.
		const uint32_t max_count = UINT32_MAX / sizeof(HybridGPU::Metadata);
		const uint32_t capacity = MIN(max_count, Math::nearest_power_of_2_templated(MAX(1u, count)));
		RID replacement = rd->storage_buffer_create(capacity * sizeof(HybridGPU::Metadata));
		ERR_FAIL_COND_V(replacement.is_null(), false);
		if (metadata.is_valid()) {
			rd->free_rid(metadata);
		}
		metadata = replacement;
		metadata_capacity = capacity;
	}
	if (count && rd->buffer_update(metadata, 0, count * sizeof(HybridGPU::Metadata), metadata_staging.ptr()) != OK) {
		return false;
	}
	metadata_count = count;
	return true;
}

} // namespace RendererRD
