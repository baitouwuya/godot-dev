/**************************************************************************/
/*  hybrid_device_preflight.h                                            */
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

#include "hybrid_buffers.h"
#include "radiance_cache.h"

#include "servers/rendering/renderer_rd/storage_rd/render_scene_data_rd.h"

namespace RendererRD {

// Optional bridge limits must never disable the hardware G-buffer.
template <typename Device>
bool supports_visbuffer_bridge(const Device &p_rd) {
	if (p_rd.limit_get(RD::LIMIT_MAX_STORAGE_IMAGES_PER_SHADER_STAGE) < HybridBuffers::MRT_COUNT + 1 ||
			p_rd.limit_get(RD::LIMIT_MAX_STORAGE_IMAGES_PER_UNIFORM_SET) < HybridBuffers::MRT_COUNT + 1 ||
			p_rd.limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_X) < 64 ||
			!p_rd.get_driver_trait(RDD::API_TRAIT_SUPPORTS_EXTENDED_STORAGE_FORMATS_READ_WRITE) ||
			!p_rd.texture_is_format_supported_for_usage(RD::DATA_FORMAT_R32_UINT, HybridBuffers::MRT_USAGE)) {
		return false;
	}
	for (RD::DataFormat format : HybridBuffers::FORMATS) {
		if (!p_rd.texture_is_format_supported_for_usage(format, HybridBuffers::MRT_USAGE | RD::TEXTURE_USAGE_STORAGE_BIT)) {
			return false;
		}
	}
	return true;
}

// Keep device capability checks callable without constructing a GPU device.
template <typename Device>
String get_hybrid_device_unsupported_reason(const Device &p_rd) {
	const String api = p_rd.get_device_api_name();
	if (api != "Vulkan" && api != "D3D12" && api != "Metal") {
		return vformat("unsupported RenderingDevice API '%s'", api);
	}

	// Geometry uses the existing four clustered sets; metadata is read by fullscreen lighting,
	// not bound as another fragment storage buffer alongside five color outputs.
	const uint64_t attachments = p_rd.limit_get(RD::LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS);
	if (attachments < HybridBuffers::MRT_COUNT) {
		return vformat("requires %d simultaneous color attachments, found %d", HybridBuffers::MRT_COUNT, attachments);
	}
	if (p_rd.limit_get(RD::LIMIT_MAX_BOUND_UNIFORM_SETS) < 4 ||
			p_rd.limit_get(RD::LIMIT_MAX_UNIFORM_BUFFER_SIZE) < RenderSceneDataRD::get_uniform_buffer_size_bytes()) {
		return vformat("requires four clustered descriptor sets and a %d-byte scene uniform buffer", RenderSceneDataRD::get_uniform_buffer_size_bytes());
	}
	// Set 1: four atlases, lightmaps, voxel volumes, scene textures (including SSCS), cache volumes.
	// Bindings 42-44: filtered diffuse, specular and receiver geometry for each eye.
	constexpr uint32_t pass_textures = 4 + 16 + 8 + 13 + 2 + 3 * RendererSceneRender::MAX_RENDER_VIEWS;
	constexpr uint32_t lighting_textures = 7 + pass_textures + 9; // Base + pass + lighting (including occupancy).
	// The 11 read-only SSBOs share the D3D12 SRV budget. Capture and material feedback are UAVs.
	if (api == "D3D12") {
		if (p_rd.limit_get(RD::LIMIT_MAX_TEXTURES_PER_SHADER_STAGE) < lighting_textures + 11) {
			return "requires SRVs for clustered textures and read-only storage buffers";
		}
	} else {
		// Peak capture layout: eight base SSBOs, cluster data, feedback, capture and transforms,
		// plus the dynamic instance buffer at 1:2. The dynamic buffer counts against the stage limit.
		// Vulkan's maxDescriptorSet limits apply across the pipeline layout;
		// Metal reports these limits per argument buffer.
		const bool aggregate = api == "Vulkan";
		if (p_rd.limit_get(RD::LIMIT_MAX_STORAGE_BUFFERS_PER_UNIFORM_SET) < (aggregate ? 12u : 8u) ||
				p_rd.limit_get(RD::LIMIT_MAX_STORAGE_BUFFERS_PER_SHADER_STAGE) < 13 ||
				p_rd.limit_get(RD::LIMIT_MAX_TEXTURES_PER_SHADER_STAGE) < lighting_textures ||
				p_rd.limit_get(RD::LIMIT_MAX_TEXTURES_PER_UNIFORM_SET) < (aggregate ? lighting_textures : pass_textures) ||
				p_rd.limit_get(RD::LIMIT_MAX_UNIFORM_BUFFERS_PER_UNIFORM_SET) < (aggregate ? 7u : 4u) ||
				p_rd.limit_get(RD::LIMIT_MAX_UNIFORM_BUFFERS_PER_SHADER_STAGE) < 7 ||
				p_rd.limit_get(RD::LIMIT_MAX_SAMPLERS_PER_UNIFORM_SET) < (aggregate ? 16u : 14u) ||
				p_rd.limit_get(RD::LIMIT_MAX_SAMPLERS_PER_SHADER_STAGE) < 16 ||
				p_rd.limit_get(RD::LIMIT_MAX_PUSH_CONSTANT_SIZE) < sizeof(HybridGPU::LightingPushConstant)) {
			return "insufficient clustered descriptor or lighting push constant limits";
		}
	}
	if (!p_rd.has_feature(RD::SUPPORTS_FRAGMENT_SHADER_WITH_ONLY_SIDE_EFFECTS) ||
			!p_rd.get_driver_trait(RDD::API_TRAIT_SUPPORTS_FRAGMENT_STORAGE_WRITES) ||
			!p_rd.get_driver_trait(RDD::API_TRAIT_SUPPORTS_STORAGE_TEXTURE_BARRIERS)) {
		return "requires fragment SSBO atomics and storage texture barriers";
	}
	if (p_rd.limit_get(RD::LIMIT_MAX_TEXTURE_SIZE_3D) < 256 || p_rd.limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Z) < 4 ||
			p_rd.limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Z) < RadianceCache::BRICKS * 2 ||
			!p_rd.texture_is_format_supported_for_usage(RD::DATA_FORMAT_R32G32B32A32_UINT, HybridBuffers::HISTORY_USAGE) ||
			!p_rd.texture_is_format_supported_for_usage(RD::DATA_FORMAT_R32_UINT, HybridBuffers::HISTORY_USAGE)) {
		return "requires sampleable storage volumes up to 256x64x256 (RGBA32UI, R32UI, RGBA16F) and 4x4x4 compute";
	}
	// Integration writes diffuse and local reflection (two storage images).
	// Four simultaneous Hi-Z mip outputs remain the high-water mark; the
	// two probe fields are stacked vertically, not in extra array layers.
	const uint64_t images = MIN(p_rd.limit_get(RD::LIMIT_MAX_STORAGE_IMAGES_PER_SHADER_STAGE), p_rd.limit_get(RD::LIMIT_MAX_STORAGE_IMAGES_PER_UNIFORM_SET));
	if (images < 4 || p_rd.limit_get(RD::LIMIT_MAX_TEXTURE_ARRAY_LAYERS) < 8) {
		return "requires four storage images per stage and eight texture array layers";
	}
	if (p_rd.limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_INVOCATIONS) < 64 || p_rd.limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_X) < 8 || p_rd.limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Y) < 8) {
		return "requires 8x8 compute workgroups";
	}

	if (!p_rd.texture_is_format_supported_for_usage(HybridBuffers::RADIANCE_FORMAT, HybridBuffers::MRT_USAGE)) {
		return "requires sampleable B10G11R11_UFLOAT radiance attachments";
	}
	for (RD::DataFormat format : HybridBuffers::FORMATS) {
		if (!p_rd.texture_is_format_supported_for_usage(format, HybridBuffers::MRT_USAGE)) {
			return "requires sampleable RGBA8_UNORM, RGBA16_UNORM, RG32_UINT and RG16F color attachments";
		}
	}
	// Retain Phase A's storage checks for normal/roughness, velocity and resolved depth.
	const uint32_t usage = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;
	if (!p_rd.texture_is_format_supported_for_usage(RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage)) {
		return "requires sampleable RGBA16F color and storage images";
	}
	if (!p_rd.texture_is_format_supported_for_usage(RD::DATA_FORMAT_R8G8B8A8_UNORM, usage)) {
		return "requires sampleable RGBA8 normal/roughness color and storage images";
	}
	if (!p_rd.texture_is_format_supported_for_usage(RD::DATA_FORMAT_R16G16_SFLOAT, usage)) {
		return "requires sampleable RG16F velocity color and storage images";
	}
	if (!p_rd.texture_is_format_supported_for_usage(RD::DATA_FORMAT_R32_SFLOAT, HybridBuffers::HISTORY_USAGE)) {
		return "requires sampleable R32F storage images for resolved depth";
	}
	return String();
}

} // namespace RendererRD
