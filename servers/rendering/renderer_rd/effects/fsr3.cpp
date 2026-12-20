/**************************************************************************/
/*  fsr3.cpp                                                                */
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

#include "fsr3.h"

#include "fsr3_ffx_api.h"

#ifdef FSR3_NATIVE_ENABLED

#include "fsr3_frame.h"

#include "core/config/project_settings.h"
#include "core/math/math_funcs_binary.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_accumulate_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_autogen_reactive_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_clear_uint.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_debug_view_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_exposure.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_luma_instability_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_luma_pyramid_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_prepare_inputs_godot.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_prepare_inputs_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_prepare_reactivity_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_rcas_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_shading_change_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_shading_change_pyramid_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"
#include "servers/rendering/rendering_device.h"

#include <FidelityFX/host/ffx_fsr3upscaler.h>
#include <ffx_fsr3upscaler_private.h>

#include <algorithm>
#include <cstddef>
#include <cwchar>
#include <iterator>

namespace RendererRD {

namespace {

constexpr uint32_t MAIN_CONSTANT_BYTES = 160;
constexpr uint32_t POINT_SAMPLER = 30;
constexpr uint32_t LINEAR_SAMPLER = 31;
constexpr Size2i MINIMUM_RENDER_SIZE(2, 2); // The SDK allocates half-resolution textures.

static_assert(sizeof(Fsr3UpscalerConstants) == 148);
static_assert(offsetof(Fsr3UpscalerConstants, renderSize) == 0);
static_assert(offsetof(Fsr3UpscalerConstants, previousFrameRenderSize) == 8);
static_assert(offsetof(Fsr3UpscalerConstants, upscaleSize) == 16);
static_assert(offsetof(Fsr3UpscalerConstants, previousFrameUpscaleSize) == 24);
static_assert(offsetof(Fsr3UpscalerConstants, maxRenderSize) == 32);
static_assert(offsetof(Fsr3UpscalerConstants, maxUpscaleSize) == 40);
static_assert(offsetof(Fsr3UpscalerConstants, deviceToViewDepth) == 48);
static_assert(offsetof(Fsr3UpscalerConstants, jitterOffset) == 64);
static_assert(offsetof(Fsr3UpscalerConstants, previousFrameJitterOffset) == 72);
static_assert(offsetof(Fsr3UpscalerConstants, motionVectorScale) == 80);
static_assert(offsetof(Fsr3UpscalerConstants, downscaleFactor) == 88);
static_assert(offsetof(Fsr3UpscalerConstants, motionVectorJitterCancellation) == 96);
static_assert(offsetof(Fsr3UpscalerConstants, tanHalfFOV) == 104);
static_assert(offsetof(Fsr3UpscalerConstants, jitterPhaseCount) == 108);
static_assert(offsetof(Fsr3UpscalerConstants, deltaTime) == 112);
static_assert(offsetof(Fsr3UpscalerConstants, deltaPreExposure) == 116);
static_assert(offsetof(Fsr3UpscalerConstants, viewSpaceToMetersFactor) == 120);
static_assert(offsetof(Fsr3UpscalerConstants, frameIndex) == 124);
static_assert(offsetof(Fsr3UpscalerConstants, velocityFactor) == 128);
static_assert(offsetof(Fsr3UpscalerConstants, reactivenessScale) == 132);
static_assert(offsetof(Fsr3UpscalerConstants, shadingChangeScale) == 136);
static_assert(offsetof(Fsr3UpscalerConstants, accumulationAddedPerFrame) == 140);
static_assert(offsetof(Fsr3UpscalerConstants, minDisocclusionAccumulation) == 144);
static_assert(sizeof(Fsr3UpscalerSpdConstants) == 24);
static_assert(offsetof(Fsr3UpscalerSpdConstants, mips) == 0);
static_assert(offsetof(Fsr3UpscalerSpdConstants, numworkGroups) == 4);
static_assert(offsetof(Fsr3UpscalerSpdConstants, workGroupOffset) == 8);
static_assert(offsetof(Fsr3UpscalerSpdConstants, renderSize) == 16);
static_assert(sizeof(FfxRcasConstants) == 16 && offsetof(FfxRcasConstants, rcasConfig) == 0);
static_assert(sizeof(Fsr3UpscalerGenerateReactiveConstants) == 16);
static_assert(offsetof(Fsr3UpscalerGenerateReactiveConstants, scale) == 0);
static_assert(offsetof(Fsr3UpscalerGenerateReactiveConstants, threshold) == 4);
static_assert(offsetof(Fsr3UpscalerGenerateReactiveConstants, binaryValue) == 8);
static_assert(offsetof(Fsr3UpscalerGenerateReactiveConstants, flags) == 12);

struct FormatMapping {
	FfxSurfaceFormat sdk;
	RD::DataFormat rd;
};

constexpr FormatMapping FORMATS[] = {
	{ FFX_SURFACE_FORMAT_R8_UNORM, RD::DATA_FORMAT_R8_UNORM },
	{ FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, RD::DATA_FORMAT_R8G8B8A8_UNORM },
	{ FFX_SURFACE_FORMAT_R16_FLOAT, RD::DATA_FORMAT_R16_SFLOAT },
	{ FFX_SURFACE_FORMAT_R16_SNORM, RD::DATA_FORMAT_R16_SNORM },
	{ FFX_SURFACE_FORMAT_R16G16_FLOAT, RD::DATA_FORMAT_R16G16_SFLOAT },
	{ FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT, RD::DATA_FORMAT_R16G16B16A16_SFLOAT },
	{ FFX_SURFACE_FORMAT_R32_UINT, RD::DATA_FORMAT_R32_UINT },
	{ FFX_SURFACE_FORMAT_R32_FLOAT, RD::DATA_FORMAT_R32_SFLOAT },
	{ FFX_SURFACE_FORMAT_R32G32_FLOAT, RD::DATA_FORMAT_R32G32_SFLOAT },
	{ FFX_SURFACE_FORMAT_R32G32B32A32_FLOAT, RD::DATA_FORMAT_R32G32B32A32_SFLOAT },
};

FfxSurfaceFormat to_sdk_format(RD::DataFormat p_format) {
	for (const FormatMapping &mapping : FORMATS) {
		if (mapping.rd == p_format) {
			return mapping.sdk;
		}
	}
	// The SDK samples the depth aspect as a float.
	if (p_format == RD::DATA_FORMAT_D16_UNORM || p_format == RD::DATA_FORMAT_X8_D24_UNORM_PACK32 ||
			p_format == RD::DATA_FORMAT_D32_SFLOAT || p_format == RD::DATA_FORMAT_D24_UNORM_S8_UINT ||
			p_format == RD::DATA_FORMAT_D32_SFLOAT_S8_UINT) {
		return FFX_SURFACE_FORMAT_R32_FLOAT;
	}
	return FFX_SURFACE_FORMAT_UNKNOWN;
}

BitField<RD::TextureUsageBits> get_texture_usage(FfxSurfaceFormat p_format, bool p_storage, bool p_initial_data) {
	BitField<RD::TextureUsageBits> usage = RD::TEXTURE_USAGE_SAMPLING_BIT;
	if (p_storage) {
		usage.set_flag(RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT);
		if (p_format == FFX_SURFACE_FORMAT_R32_UINT) {
			usage.set_flag(RD::TEXTURE_USAGE_STORAGE_ATOMIC_BIT);
		}
	}
	if (p_initial_data) {
		usage.set_flag(RD::TEXTURE_USAGE_CAN_UPDATE_BIT);
	}
	return usage;
}

RD::TextureFormat get_rd_format(const FfxResourceDescription &p_desc, bool p_initial_data) {
	RD::TextureFormat format;
	format.format = RD::DATA_FORMAT_MAX;
	for (const FormatMapping &mapping : FORMATS) {
		if (mapping.sdk == p_desc.format) {
			format.format = mapping.rd;
			break;
		}
	}
	format.width = p_desc.width;
	format.height = p_desc.height;
	uint32_t max_mips = 1;
	uint32_t mw = MAX(1u, p_desc.width);
	uint32_t mh = MAX(1u, p_desc.height);
	while (mw > 1u || mh > 1u) {
		mw = MAX(1u, mw >> 1u);
		mh = MAX(1u, mh >> 1u);
		++max_mips;
	}
	format.mipmaps = p_desc.mipCount == 0 ? max_mips : MIN(p_desc.mipCount, max_mips);
	format.usage_bits = get_texture_usage(p_desc.format, (p_desc.usage & FFX_RESOURCE_USAGE_UAV) != 0, p_initial_data);
	return format;
}

FfxResource wrap_texture(const RID &p_texture, const RD::TextureFormat &p_format) {
	FfxResource resource = {};
	if (p_texture.is_valid()) {
		resource.resource = const_cast<RID *>(&p_texture);
		resource.description = { FFX_RESOURCE_TYPE_TEXTURE2D, to_sdk_format(p_format.format), { p_format.width }, { p_format.height }, { 1 }, p_format.mipmaps,
			FFX_RESOURCE_FLAGS_NONE, (p_format.usage_bits & RD::TEXTURE_USAGE_STORAGE_BIT) ? FFX_RESOURCE_USAGE_UAV : FFX_RESOURCE_USAGE_READ_ONLY };
	}
	return resource;
}

// These bindings match unoptimized Godot GLSL reflection. The SDK resolves
// resource identifiers from the variable names in its binding tables.
struct Binding {
	RD::UniformType type;
	uint32_t index;
	const wchar_t *name;
};

constexpr Binding ACCUMULATE[] = {
	{ RD::UNIFORM_TYPE_TEXTURE, 0, L"r_input_exposure" },
	{ RD::UNIFORM_TYPE_TEXTURE, 1, L"r_dilated_reactive_masks" },
	{ RD::UNIFORM_TYPE_TEXTURE, 2, L"r_dilated_motion_vectors" },
	{ RD::UNIFORM_TYPE_TEXTURE, 3, L"r_internal_upscaled_color" },
	{ RD::UNIFORM_TYPE_TEXTURE, 4, L"r_lanczos_lut" },
	{ RD::UNIFORM_TYPE_TEXTURE, 5, L"r_farthest_depth_mip1" },
	{ RD::UNIFORM_TYPE_TEXTURE, 6, L"r_current_luma" },
	{ RD::UNIFORM_TYPE_TEXTURE, 7, L"r_luma_instability" },
	{ RD::UNIFORM_TYPE_TEXTURE, 8, L"r_input_color_jittered" },
	{ RD::UNIFORM_TYPE_IMAGE, 9, L"rw_internal_upscaled_color" },
	{ RD::UNIFORM_TYPE_IMAGE, 10, L"rw_upscaled_output" },
	{ RD::UNIFORM_TYPE_IMAGE, 11, L"rw_new_locks" },
	{ RD::UNIFORM_TYPE_UNIFORM_BUFFER, 12, L"cbFSR3Upscaler" },
};

constexpr Binding AUTOGEN_REACTIVE[] = {
	{ RD::UNIFORM_TYPE_TEXTURE, 0, L"r_input_opaque_only" },
	{ RD::UNIFORM_TYPE_TEXTURE, 1, L"r_input_color_jittered" },
	{ RD::UNIFORM_TYPE_IMAGE, 2, L"rw_output_autoreactive" },
	{ RD::UNIFORM_TYPE_UNIFORM_BUFFER, 5, L"cbGenerateReactive" },
};

constexpr Binding DEBUG_VIEW[] = {
	{ RD::UNIFORM_TYPE_TEXTURE, 0, L"r_dilated_reactive_masks" },
	{ RD::UNIFORM_TYPE_TEXTURE, 1, L"r_dilated_motion_vectors" },
	{ RD::UNIFORM_TYPE_TEXTURE, 2, L"r_dilated_depth" },
	{ RD::UNIFORM_TYPE_TEXTURE, 3, L"r_internal_upscaled_color" },
	{ RD::UNIFORM_TYPE_TEXTURE, 4, L"r_input_exposure" },
	{ RD::UNIFORM_TYPE_IMAGE, 5, L"rw_upscaled_output" },
	{ RD::UNIFORM_TYPE_UNIFORM_BUFFER, 6, L"cbFSR3Upscaler" },
};

constexpr Binding LUMA_INSTABILITY[] = {
	{ RD::UNIFORM_TYPE_TEXTURE, 0, L"r_input_exposure" },
	{ RD::UNIFORM_TYPE_TEXTURE, 1, L"r_dilated_reactive_masks" },
	{ RD::UNIFORM_TYPE_TEXTURE, 2, L"r_dilated_motion_vectors" },
	{ RD::UNIFORM_TYPE_TEXTURE, 3, L"r_frame_info" },
	{ RD::UNIFORM_TYPE_TEXTURE, 4, L"r_luma_history" },
	{ RD::UNIFORM_TYPE_TEXTURE, 5, L"r_farthest_depth_mip1" },
	{ RD::UNIFORM_TYPE_TEXTURE, 6, L"r_current_luma" },
	{ RD::UNIFORM_TYPE_IMAGE, 7, L"rw_luma_history" },
	{ RD::UNIFORM_TYPE_IMAGE, 8, L"rw_luma_instability" },
	{ RD::UNIFORM_TYPE_UNIFORM_BUFFER, 9, L"cbFSR3Upscaler" },
};

constexpr Binding LUMA_PYRAMID[] = {
	{ RD::UNIFORM_TYPE_TEXTURE, 0, L"r_current_luma" },
	{ RD::UNIFORM_TYPE_TEXTURE, 1, L"r_farthest_depth" },
	{ RD::UNIFORM_TYPE_IMAGE, 2, L"rw_spd_global_atomic" },
	{ RD::UNIFORM_TYPE_IMAGE, 3, L"rw_frame_info" },
	{ RD::UNIFORM_TYPE_IMAGE, 4, L"rw_spd_mip0" },
	{ RD::UNIFORM_TYPE_IMAGE, 5, L"rw_spd_mip1" },
	{ RD::UNIFORM_TYPE_IMAGE, 6, L"rw_spd_mip2" },
	{ RD::UNIFORM_TYPE_IMAGE, 7, L"rw_spd_mip3" },
	{ RD::UNIFORM_TYPE_IMAGE, 8, L"rw_spd_mip4" },
	{ RD::UNIFORM_TYPE_IMAGE, 9, L"rw_spd_mip5" },
	{ RD::UNIFORM_TYPE_IMAGE, 10, L"rw_farthest_depth_mip1" },
	{ RD::UNIFORM_TYPE_UNIFORM_BUFFER, 11, L"cbFSR3Upscaler" },
	{ RD::UNIFORM_TYPE_UNIFORM_BUFFER, 12, L"cbSPD" },
};

constexpr Binding PREPARE_INPUTS[] = {
	{ RD::UNIFORM_TYPE_TEXTURE, 0, L"r_input_motion_vectors" },
	{ RD::UNIFORM_TYPE_TEXTURE, 1, L"r_input_depth" },
	{ RD::UNIFORM_TYPE_TEXTURE, 2, L"r_input_color_jittered" },
	{ RD::UNIFORM_TYPE_IMAGE, 3, L"rw_dilated_motion_vectors" },
	{ RD::UNIFORM_TYPE_IMAGE, 4, L"rw_dilated_depth" },
	{ RD::UNIFORM_TYPE_IMAGE, 5, L"rw_reconstructed_previous_nearest_depth" },
	{ RD::UNIFORM_TYPE_IMAGE, 6, L"rw_farthest_depth" },
	{ RD::UNIFORM_TYPE_IMAGE, 7, L"rw_current_luma" },
	{ RD::UNIFORM_TYPE_UNIFORM_BUFFER, 8, L"cbFSR3Upscaler" },
};

constexpr Binding PREPARE_REACTIVITY[] = {
	{ RD::UNIFORM_TYPE_TEXTURE, 0, L"r_reconstructed_previous_nearest_depth" },
	{ RD::UNIFORM_TYPE_TEXTURE, 1, L"r_dilated_motion_vectors" },
	{ RD::UNIFORM_TYPE_TEXTURE, 2, L"r_dilated_depth" },
	{ RD::UNIFORM_TYPE_TEXTURE, 3, L"r_reactive_mask" },
	{ RD::UNIFORM_TYPE_TEXTURE, 4, L"r_transparency_and_composition_mask" },
	{ RD::UNIFORM_TYPE_TEXTURE, 5, L"r_accumulation" },
	{ RD::UNIFORM_TYPE_TEXTURE, 6, L"r_shading_change" },
	{ RD::UNIFORM_TYPE_TEXTURE, 7, L"r_current_luma" },
	{ RD::UNIFORM_TYPE_TEXTURE, 8, L"r_input_exposure" },
	{ RD::UNIFORM_TYPE_IMAGE, 9, L"rw_dilated_reactive_masks" },
	{ RD::UNIFORM_TYPE_IMAGE, 10, L"rw_new_locks" },
	{ RD::UNIFORM_TYPE_IMAGE, 11, L"rw_accumulation" },
	{ RD::UNIFORM_TYPE_UNIFORM_BUFFER, 12, L"cbFSR3Upscaler" },
};

constexpr Binding RCAS[] = {
	{ RD::UNIFORM_TYPE_TEXTURE, 0, L"r_input_exposure" },
	{ RD::UNIFORM_TYPE_TEXTURE, 1, L"r_rcas_input" },
	{ RD::UNIFORM_TYPE_IMAGE, 2, L"rw_upscaled_output" },
	{ RD::UNIFORM_TYPE_UNIFORM_BUFFER, 3, L"cbFSR3Upscaler" },
	{ RD::UNIFORM_TYPE_UNIFORM_BUFFER, 4, L"cbRCAS" },
};

constexpr Binding SHADING_CHANGE[] = {
	{ RD::UNIFORM_TYPE_TEXTURE, 0, L"r_spd_mips" },
	{ RD::UNIFORM_TYPE_IMAGE, 1, L"rw_shading_change" },
	{ RD::UNIFORM_TYPE_UNIFORM_BUFFER, 2, L"cbFSR3Upscaler" },
};

constexpr Binding SHADING_CHANGE_PYRAMID[] = {
	{ RD::UNIFORM_TYPE_TEXTURE, 0, L"r_current_luma" },
	{ RD::UNIFORM_TYPE_TEXTURE, 1, L"r_previous_luma" },
	{ RD::UNIFORM_TYPE_TEXTURE, 2, L"r_dilated_motion_vectors" },
	{ RD::UNIFORM_TYPE_TEXTURE, 3, L"r_input_exposure" },
	{ RD::UNIFORM_TYPE_IMAGE, 4, L"rw_spd_global_atomic" },
	{ RD::UNIFORM_TYPE_IMAGE, 5, L"rw_spd_mip0" },
	{ RD::UNIFORM_TYPE_IMAGE, 6, L"rw_spd_mip1" },
	{ RD::UNIFORM_TYPE_IMAGE, 7, L"rw_spd_mip2" },
	{ RD::UNIFORM_TYPE_IMAGE, 8, L"rw_spd_mip3" },
	{ RD::UNIFORM_TYPE_IMAGE, 9, L"rw_spd_mip4" },
	{ RD::UNIFORM_TYPE_IMAGE, 10, L"rw_spd_mip5" },
	{ RD::UNIFORM_TYPE_UNIFORM_BUFFER, 11, L"cbFSR3Upscaler" },
	{ RD::UNIFORM_TYPE_UNIFORM_BUFFER, 12, L"cbSPD" },
};

} // namespace

struct FSR3Effect::Pipelines : RefCounted {
	struct Pass {
		ShaderRD *owner = nullptr;
		RID version;
		RID shader;
		RID pipeline;
		Span<const Binding> bindings;
	};

	Pass passes[FFX_FSR3UPSCALER_PASS_COUNT];
	Pass reactive_r8;
	Pass prepare_velocity;
	Pass prepare_velocity_msaa;
	Pass prepare_velocity_and_depth;
	Pass exposure;
	Pass clear_uint;
	RID point_sampler;
	RID linear_sampler;

	Fsr3PrepareInputsPassShaderRD prepare_inputs_shader;
	Fsr3LumaPyramidPassShaderRD luma_pyramid_shader;
	Fsr3ShadingChangePyramidPassShaderRD shading_change_pyramid_shader;
	Fsr3ShadingChangePassShaderRD shading_change_shader;
	Fsr3PrepareReactivityPassShaderRD prepare_reactivity_shader;
	Fsr3LumaInstabilityPassShaderRD luma_instability_shader;
	Fsr3AccumulatePassShaderRD accumulate_shader;
	Fsr3RcasPassShaderRD rcas_shader;
	Fsr3DebugViewPassShaderRD debug_view_shader;
	Fsr3AutogenReactivePassShaderRD reactive_shader;
	Fsr3PrepareInputsGodotShaderRD prepare_velocity_shader;
	Fsr3ExposureShaderRD exposure_shader;
	Fsr3ClearUintShaderRD clear_uint_shader;

	bool initialize() {
		RD *rd = RD::get_singleton();
		RD::SamplerState sampler;
		sampler.repeat_u = RD::SAMPLER_REPEAT_MODE_CLAMP_TO_EDGE;
		sampler.repeat_v = RD::SAMPLER_REPEAT_MODE_CLAMP_TO_EDGE;
		sampler.repeat_w = RD::SAMPLER_REPEAT_MODE_CLAMP_TO_EDGE;
		point_sampler = rd->sampler_create(sampler);
		sampler.mag_filter = RD::SAMPLER_FILTER_LINEAR;
		sampler.min_filter = RD::SAMPLER_FILTER_LINEAR;
		sampler.mip_filter = RD::SAMPLER_FILTER_LINEAR;
		linear_sampler = rd->sampler_create(sampler);
		if (point_sampler.is_null() || linear_sampler.is_null()) {
			return false;
		}

		const String defines = R"(
#define FFX_GPU 1
#define FFX_GLSL 1
#define FFX_HALF 0
#define FFX_SPD_NO_WAVE_OPERATIONS 1
#define FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT 1
#define FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS 1
#define FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS 0
#define FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH 1
#define FFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE 2
#define FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE 0
#define FFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF 1
)";
		auto init_shader = [&](ShaderRD &r_shader, uint32_t p_variants) {
			Vector<String> variants;
			variants.push_back("\n#define FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING 0\n");
			if (p_variants == 2) {
				variants.push_back("\n#define FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING 1\n");
			}
			r_shader.initialize(variants, defines);
			return r_shader.version_create();
		};
		auto init_pass = [&](Pass &r_pass, ShaderRD &r_shader, RID p_version, int p_variant, Span<const Binding> p_bindings) {
			r_pass.owner = &r_shader;
			r_pass.version = p_version;
			r_pass.bindings = p_bindings;
			r_pass.shader = r_shader.version_get_shader(p_version, p_variant);
			if (r_pass.shader.is_valid()) {
				r_pass.pipeline = rd->compute_pipeline_create(r_pass.shader);
			}
			return r_pass.pipeline.is_valid();
		};
		auto init = [&](FfxFsr3UpscalerPass p_pass, ShaderRD &r_shader, Span<const Binding> p_bindings) {
			return init_pass(passes[p_pass], r_shader, init_shader(r_shader, 1), 0, p_bindings);
		};
		prepare_velocity_shader.initialize(Vector<String>({ "", "#define RESOLVE_MSAA\n", "#define COPY_DEPTH\n" }));
		reactive_shader.initialize(Vector<String>({ "", "#define FSR3UPSCALER_GODOT_REACTIVE_R8\n" }), defines);
		const RID reactive_version = reactive_shader.version_create();
		passes[FFX_FSR3UPSCALER_PASS_GENERATE_REACTIVE].owner = &reactive_shader;
		passes[FFX_FSR3UPSCALER_PASS_GENERATE_REACTIVE].version = reactive_version;
		const RID velocity_version = prepare_velocity_shader.version_create();
		prepare_velocity.owner = &prepare_velocity_shader;
		prepare_velocity.version = velocity_version;
		if (!(init(FFX_FSR3UPSCALER_PASS_PREPARE_INPUTS, prepare_inputs_shader, PREPARE_INPUTS) &&
					init(FFX_FSR3UPSCALER_PASS_LUMA_PYRAMID, luma_pyramid_shader, LUMA_PYRAMID) &&
					init(FFX_FSR3UPSCALER_PASS_SHADING_CHANGE_PYRAMID, shading_change_pyramid_shader, SHADING_CHANGE_PYRAMID) &&
					init(FFX_FSR3UPSCALER_PASS_SHADING_CHANGE, shading_change_shader, SHADING_CHANGE) &&
					init(FFX_FSR3UPSCALER_PASS_PREPARE_REACTIVITY, prepare_reactivity_shader, PREPARE_REACTIVITY) &&
					init(FFX_FSR3UPSCALER_PASS_LUMA_INSTABILITY, luma_instability_shader, LUMA_INSTABILITY) &&
					init(FFX_FSR3UPSCALER_PASS_RCAS, rcas_shader, RCAS) &&
					init(FFX_FSR3UPSCALER_PASS_DEBUG_VIEW, debug_view_shader, DEBUG_VIEW) &&
					init_pass(passes[FFX_FSR3UPSCALER_PASS_GENERATE_REACTIVE], reactive_shader, reactive_version, 0, AUTOGEN_REACTIVE) &&
					init_pass(prepare_velocity, prepare_velocity_shader, velocity_version, 0, {}) &&
					init_pass(prepare_velocity_msaa, prepare_velocity_shader, velocity_version, 1, {}) &&
					init_pass(exposure, exposure_shader, init_shader(exposure_shader, 1), 0, {}) &&
					init_pass(clear_uint, clear_uint_shader, init_shader(clear_uint_shader, 1), 0, {}))) {
			return false;
		}
		const RID version = init_shader(accumulate_shader, 2);
		Pass &sharpen = passes[FFX_FSR3UPSCALER_PASS_ACCUMULATE_SHARPEN];
		const bool ready = init_pass(passes[FFX_FSR3UPSCALER_PASS_ACCUMULATE], accumulate_shader, version, 0, ACCUMULATE) &&
				init_pass(sharpen, accumulate_shader, version, 1, ACCUMULATE);
		sharpen.version = RID(); // Both permutations share the accumulate version.
#ifdef FSR3_FFX_API_ENABLED
		if (rd->texture_is_format_supported_for_usage(RD::DATA_FORMAT_R8_UNORM, RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT)) {
			init_pass(reactive_r8, reactive_shader, reactive_version, 1, AUTOGEN_REACTIVE);
			init_pass(prepare_velocity_and_depth, prepare_velocity_shader, velocity_version, 2, {});
		}
#endif
		return ready;
	}

	~Pipelines() {
		RD *rd = RD::get_singleton();
		auto free_pass = [rd](const Pass &p_pass) {
			if (p_pass.pipeline.is_valid()) {
				rd->free_rid(p_pass.pipeline);
			}
			if (p_pass.version.is_valid()) {
				p_pass.owner->version_free(p_pass.version);
			}
		};
		if (reactive_r8.pipeline.is_valid()) {
			rd->free_rid(reactive_r8.pipeline);
		}
		// Accumulate and its sharpen permutation share a shader version.
		free_pass(passes[FFX_FSR3UPSCALER_PASS_ACCUMULATE_SHARPEN]);
		for (uint32_t i = 0; i < FFX_FSR3UPSCALER_PASS_COUNT; ++i) {
			if (i != FFX_FSR3UPSCALER_PASS_ACCUMULATE_SHARPEN) {
				free_pass(passes[i]);
			}
		}
		if (prepare_velocity_msaa.pipeline.is_valid()) {
			rd->free_rid(prepare_velocity_msaa.pipeline);
		}
		if (prepare_velocity_and_depth.pipeline.is_valid()) {
			rd->free_rid(prepare_velocity_and_depth.pipeline);
		}
		free_pass(prepare_velocity);
		free_pass(exposure);
		free_pass(clear_uint);
		if (point_sampler.is_valid()) {
			rd->free_rid(point_sampler);
		}
		if (linear_sampler.is_valid()) {
			rd->free_rid(linear_sampler);
		}
	}
};

struct FSR3Context::NativeProvider {
	struct Resource {
		RID texture;
		FfxResourceDescription description = {};
		LocalVector<RID> mip_views;
		bool owned = false;
	};

	struct Constants {
		uint32_t data[MAIN_CONSTANT_BYTES / sizeof(uint32_t)] = {};
		RID buffer;
		uint32_t size = 0;
	};

	// Distinct wrapper avoids C++ template ODR collision with FSR 2's
	// LocalVector<FfxGpuJobDescription> (different struct size/layout).
	struct Job {
		FfxGpuJobDescription desc;
	};

	RD *rd = RD::get_singleton();
	Ref<FSR3Effect::Pipelines> pipelines;
	alignas(FfxFsr3UpscalerContext_Private) FfxFsr3UpscalerContext sdk_context = {};
	Size2i render_size;
	Size2i target_size;
	LocalVector<Resource> resources;
	LocalVector<Job> jobs;
	Constants constants[FFX_MAX_NUM_CONST_BUFFERS];
	uint32_t constant_count = 0;
	uint32_t owned_count = 1;
	RID dilated_depth;
	RID dilated_motion;
	RID reconstructed_depth;
	bool initialized = false;
	bool reset_pending = true;
	FfxErrorCode callback_error = FFX_OK;

	NativeProvider(const Ref<FSR3Effect::Pipelines> &p_pipelines, Size2i p_render_size, Size2i p_target_size) :
			pipelines(p_pipelines), render_size(p_render_size), target_size(p_target_size) {
		resources.push_back(Resource()); // Index zero represents a null SDK resource.
	}

	~NativeProvider() {
		if (initialized) {
			ffxFsr3UpscalerContextDestroy(&sdk_context);
		}
		for (uint32_t i = 1; i < owned_count; ++i) {
			release_resource(resources[i]);
		}
		for (const Constants &cb : constants) {
			if (cb.buffer.is_valid()) {
				rd->free_rid(cb.buffer);
			}
		}
	}

	void release_resource(Resource &r_resource) {
		for (const RID &view : r_resource.mip_views) {
			if (view.is_valid()) {
				rd->free_rid(view);
			}
		}
		if (r_resource.owned && r_resource.texture.is_valid()) {
			rd->free_rid(r_resource.texture);
		}
		r_resource = Resource();
	}

	Resource *resolve(FfxResourceInternal p_resource) {
		if (p_resource.internalIndex <= 0 || uint32_t(p_resource.internalIndex) >= resources.size()) {
			return nullptr;
		}
		Resource &entry = resources[p_resource.internalIndex];
		return entry.texture.is_valid() ? &entry : nullptr;
	}

	static NativeProvider &get(FfxInterface *p_interface) {
		return *static_cast<NativeProvider *>(p_interface->device);
	}

	FfxErrorCode fail(FfxErrorCode p_error) {
		if (callback_error == FFX_OK) {
			callback_error = p_error;
		}
		return p_error;
	}

	static FfxErrorCode create_resource(FfxInterface *p_interface, const FfxCreateResourceDescription *p_create, FfxUInt32, FfxResourceInternal *r_resource) {
		NativeProvider &self = get(p_interface);
		const auto &data = p_create->initData;
		const bool has_data = data.type == FFX_RESOURCE_INIT_DATA_TYPE_BUFFER || data.type == FFX_RESOURCE_INIT_DATA_TYPE_VALUE;
		// Initial data also suppresses RD's implicit float clear on D3D12.
		const bool initialize_uint = !has_data && p_create->resourceDescription.format == FFX_SURFACE_FORMAT_R32_UINT &&
				self.rd->get_driver_trait(RDD::API_TRAIT_TEXTURE_OUTPUTS_REQUIRE_CLEARS);
		RD::TextureFormat format = get_rd_format(p_create->resourceDescription, has_data || initialize_uint);
		ERR_FAIL_COND_V(p_create->resourceDescription.type != FFX_RESOURCE_TYPE_TEXTURE2D || format.format == RD::DATA_FORMAT_MAX || format.width == 0 || format.height == 0, self.fail(FFX_ERROR_INVALID_ARGUMENT));
		Vector<Vector<uint8_t>> texture_data;
		if (has_data || initialize_uint) {
			const size_t expected = size_t(format.width) * format.height * RD::get_image_format_pixel_size(format.format);
			ERR_FAIL_COND_V(format.mipmaps != 1 || (has_data && data.size != expected), self.fail(FFX_ERROR_INVALID_ARGUMENT));
			Vector<uint8_t> bytes;
			bytes.resize(expected);
			if (initialize_uint) {
				memset(bytes.ptrw(), 0, expected);
			} else if (data.type == FFX_RESOURCE_INIT_DATA_TYPE_VALUE) {
				memset(bytes.ptrw(), data.value, data.size);
			} else {
				memcpy(bytes.ptrw(), data.buffer, data.size);
			}
			texture_data.push_back(bytes);
		}
		Resource entry;
		entry.texture = self.rd->texture_create(format, RD::TextureView(), texture_data);
		ERR_FAIL_COND_V(entry.texture.is_null(), self.fail(FFX_ERROR_BACKEND_API_ERROR));
		self.rd->set_resource_name(entry.texture, String(p_create->name));
		entry.description = p_create->resourceDescription;
		entry.description.mipCount = format.mipmaps;
		entry.owned = true;
		r_resource->internalIndex = self.resources.size();
		self.resources.push_back(std::move(entry));
		self.owned_count = self.resources.size();
		return FFX_OK;
	}

	static FfxErrorCode destroy_resource(FfxInterface *p_interface, FfxResourceInternal p_resource, FfxUInt32) {
		NativeProvider &self = get(p_interface);
		Resource *resource = self.resolve(p_resource);
		if (resource && resource->owned) {
			self.release_resource(*resource);
		}
		return FFX_OK;
	}

	static FfxErrorCode register_resource(FfxInterface *p_interface, const FfxResource *p_resource, FfxUInt32, FfxResourceInternal *r_resource) {
		NativeProvider &self = get(p_interface);
		*r_resource = {};
		if (!p_resource->resource) {
			return FFX_OK;
		}
		Resource entry;
		entry.texture = *static_cast<const RID *>(p_resource->resource);
		entry.description = p_resource->description;
		ERR_FAIL_COND_V(!self.rd->texture_is_valid(entry.texture), self.fail(FFX_ERROR_INVALID_ARGUMENT));
		r_resource->internalIndex = self.resources.size();
		self.resources.push_back(std::move(entry));
		return FFX_OK;
	}

	static FfxErrorCode unregister_resources(FfxInterface *p_interface, FfxCommandList, FfxUInt32) {
		NativeProvider &self = get(p_interface);
		for (uint32_t i = self.owned_count; i < self.resources.size(); ++i) {
			self.release_resource(self.resources[i]);
		}
		self.resources.resize(self.owned_count);
		self.constant_count = 0;
		return FFX_OK;
	}

	static FfxResourceDescription resource_description(FfxInterface *p_interface, FfxResourceInternal p_resource) {
		Resource *resource = get(p_interface).resolve(p_resource);
		return resource ? resource->description : FfxResourceDescription{};
	}

	static FfxErrorCode create_pipeline(FfxInterface *p_interface, FfxEffect p_effect, FfxPass p_pass, uint32_t, const FfxPipelineDescription *p_description, FfxUInt32, FfxPipelineState *r_state) {
		NativeProvider &self = get(p_interface);
		ERR_FAIL_COND_V(p_effect != FFX_EFFECT_FSR3UPSCALER || p_pass >= FFX_FSR3UPSCALER_PASS_COUNT, self.fail(FFX_ERROR_INVALID_ARGUMENT));
		const auto &pass = self.pipelines->passes[p_pass];
		ERR_FAIL_COND_V(pass.pipeline.is_null(), self.fail(FFX_ERROR_BACKEND_API_ERROR));
		*r_state = {};
		r_state->pipeline = const_cast<FSR3Effect::Pipelines::Pass *>(&pass);
		r_state->passId = p_pass;
		std::wmemcpy(r_state->name, p_description->name, std::size(r_state->name));
		for (const Binding &binding : pass.bindings) {
			FfxResourceBinding *destination = nullptr;
			switch (binding.type) {
				case RD::UNIFORM_TYPE_TEXTURE:
					destination = &r_state->srvTextureBindings[r_state->srvTextureCount++];
					break;
				case RD::UNIFORM_TYPE_IMAGE:
					destination = &r_state->uavTextureBindings[r_state->uavTextureCount++];
					break;
				case RD::UNIFORM_TYPE_UNIFORM_BUFFER:
					destination = &r_state->constantBufferBindings[r_state->constCount++];
					break;
				default:
					return self.fail(FFX_ERROR_INVALID_ARGUMENT);
			}
			destination->slotIndex = binding.index;
			std::wmemcpy(destination->name, binding.name, std::wcslen(binding.name) + 1);
		}
		return FFX_OK;
	}

	static FfxErrorCode stage_constants(FfxInterface *p_interface, void *p_data, FfxUInt32 p_size, FfxConstantBuffer *r_constant) {
		NativeProvider &self = get(p_interface);
		*r_constant = {};
		ERR_FAIL_COND_V(self.constant_count >= std::size(self.constants) || p_size == 0 || p_size > MAIN_CONSTANT_BYTES || (p_size % sizeof(uint32_t)) != 0, self.fail(FFX_ERROR_INVALID_ARGUMENT));
		Constants &cb = self.constants[self.constant_count++];
		cb.size = p_size;
		memset(cb.data, 0, sizeof(cb.data));
		memcpy(cb.data, p_data, p_size);
		*r_constant = { uint32_t(p_size / sizeof(uint32_t)), cb.data };
		return FFX_OK;
	}

	Error upload_constants() {
		for (uint32_t i = 0; i < constant_count; ++i) {
			Constants &cb = constants[i];
			const uint32_t padded = (cb.size + 15) & ~15u;
			if (cb.buffer.is_null()) {
				// Any SDK block may occupy this slot (including a standalone mask job).
				cb.buffer = rd->uniform_buffer_create(MAIN_CONSTANT_BYTES);
				ERR_FAIL_COND_V(cb.buffer.is_null(), ERR_CANT_CREATE);
			}
			const Error error = rd->buffer_update(cb.buffer, 0, padded, cb.data);
			if (error != OK) {
				return error;
			}
		}
		return OK;
	}

	RID storage_view(Resource &r_resource, uint32_t p_mip) {
		const uint32_t mip_count = r_resource.description.mipCount;
		if (mip_count <= 1) {
			return r_resource.texture;
		}
		// The SDK binds all six SPD descriptors. The tail binds the last real mip
		// when an input is small, just as in the SDK Vulkan backend.
		const uint32_t mip = MIN(p_mip, mip_count - 1);
		if (r_resource.mip_views.is_empty()) {
			r_resource.mip_views.resize(mip_count);
		}
		RID &view = r_resource.mip_views[mip];
		if (view.is_null()) {
			view = rd->texture_create_shared_from_slice(RD::TextureView(), r_resource.texture, 0, mip);
		}
		return view;
	}

	Error execute_compute(const FfxComputeJobDescription &p_job) {
		const auto &pass = *static_cast<const FSR3Effect::Pipelines::Pass *>(p_job.pipeline.pipeline);
		LocalVector<RD::Uniform> uniforms;
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, POINT_SAMPLER, pipelines->point_sampler));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, LINEAR_SAMPLER, pipelines->linear_sampler));
		for (uint32_t i = 0; i < p_job.pipeline.srvTextureCount; ++i) {
			Resource *resource = resolve(p_job.srvTextures[i].resource);
			ERR_FAIL_NULL_V(resource, ERR_INVALID_PARAMETER);
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, p_job.pipeline.srvTextureBindings[i].slotIndex, resource->texture));
		}
		for (uint32_t i = 0; i < p_job.pipeline.uavTextureCount; ++i) {
			Resource *resource = resolve(p_job.uavTextures[i].resource);
			ERR_FAIL_NULL_V(resource, ERR_INVALID_PARAMETER);
			const RID view = storage_view(*resource, p_job.uavTextures[i].mip);
			ERR_FAIL_COND_V(view.is_null(), ERR_CANT_CREATE);
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, p_job.pipeline.uavTextureBindings[i].slotIndex, view));
		}
		for (uint32_t i = 0; i < p_job.pipeline.constCount; ++i) {
			RID buffer;
			for (uint32_t j = 0; j < constant_count; ++j) {
				if (p_job.cbs[i].data == constants[j].data) {
					buffer = constants[j].buffer;
					break;
				}
			}
			ERR_FAIL_COND_V(buffer.is_null(), ERR_INVALID_DATA);
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, p_job.pipeline.constantBufferBindings[i].slotIndex, buffer));
		}
		RID set = UniformSetCacheRD::get_singleton()->get_cache_vec(pass.shader, 0, uniforms);
		ERR_FAIL_COND_V(set.is_null(), ERR_CANT_CREATE);
		RD::ComputeListID list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, pass.pipeline);
		rd->compute_list_bind_uniform_set(list, set, 0);
		rd->compute_list_dispatch(list, p_job.dimensions[0], p_job.dimensions[1], p_job.dimensions[2]);
		rd->compute_list_end();
		return OK;
	}

	Error clear_uint(const Resource &p_resource) {
		// RD's D3D12 color-clear path uses ClearUnorderedAccessViewFloat.
		// The SPD counter and reconstructed depth require integer stores.
		const auto &pass = pipelines->clear_uint;
		const RD::Uniform image(RD::UNIFORM_TYPE_IMAGE, 0, p_resource.texture);
		const RID set = UniformSetCacheRD::get_singleton()->get_cache(pass.shader, 0, image);
		ERR_FAIL_COND_V(set.is_null(), ERR_CANT_CREATE);
		RD::ComputeListID list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, pass.pipeline);
		rd->compute_list_bind_uniform_set(list, set, 0);
		rd->compute_list_dispatch_threads(list, p_resource.description.width, p_resource.description.height, 1);
		rd->compute_list_end();
		return OK;
	}

	Error execute_job(const FfxGpuJobDescription &p_job) {
		switch (p_job.jobType) {
			case FFX_GPU_JOB_CLEAR_FLOAT: {
				Resource *resource = resolve(p_job.clearJobDescriptor.target);
				ERR_FAIL_NULL_V(resource, ERR_INVALID_PARAMETER);
				const float *color = p_job.clearJobDescriptor.color;
				if (resource->description.format == FFX_SURFACE_FORMAT_R32_UINT) {
					// Both SDK R32_UINT resources are single-mip and clear to zero under reverse Z.
					ERR_FAIL_COND_V(color[0] != 0.0f || resource->description.mipCount != 1, ERR_INVALID_DATA);
					return clear_uint(*resource);
				}
				return rd->texture_clear(resource->texture, Color(color[0], color[1], color[2], color[3]), 0, resource->description.mipCount, 0, 1);
			}
			case FFX_GPU_JOB_COPY: {
				const auto &copy = p_job.copyJobDescriptor;
				Resource *source = resolve(copy.src);
				Resource *destination = resolve(copy.dst);
				ERR_FAIL_COND_V(!source || !destination || copy.srcOffset != 0 || copy.dstOffset != 0 || copy.size != 0, ERR_INVALID_PARAMETER);
				const auto &from = source->description;
				const auto &to = destination->description;
				ERR_FAIL_COND_V(from.format != to.format || from.width != to.width || from.height != to.height || from.mipCount != to.mipCount, ERR_INVALID_PARAMETER);
				for (uint32_t mip = 0; mip < from.mipCount; ++mip) {
					Vector3 extent(MAX(1u, from.width >> mip), MAX(1u, from.height >> mip), 1);
					const Error error = rd->texture_copy(source->texture, destination->texture, Vector3(), Vector3(), extent, mip, mip, 0, 0);
					if (error != OK) {
						return error;
					}
				}
				return OK;
			}
			case FFX_GPU_JOB_COMPUTE:
				return execute_compute(p_job.computeJobDescriptor);
			case FFX_GPU_JOB_DISCARD:
				// RD uses separate allocations for SDK aliasable resources. Discard
				// is only an alias lifetime hint and subsequent RD uses are tracked.
				return OK;
			default:
				return ERR_UNAVAILABLE;
		}
	}

	static FfxErrorCode execute_jobs(FfxInterface *p_interface, FfxCommandList, FfxUInt32) {
		NativeProvider &self = get(p_interface);
		Error error = self.callback_error == FFX_OK ? self.upload_constants() : FAILED;
		for (const Job &job : self.jobs) {
			if (error != OK) {
				break;
			}
			error = self.execute_job(job.desc);
		}
		self.jobs.clear();
		return error == OK ? FFX_OK : self.fail(FFX_ERROR_BACKEND_API_ERROR);
	}

	bool initialize() {
		FfxFsr3UpscalerContextDescription desc = {};
		desc.flags = FFX_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE | FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED;
		desc.maxRenderSize = { uint32_t(render_size.x), uint32_t(render_size.y) };
		desc.maxUpscaleSize = { uint32_t(target_size.x), uint32_t(target_size.y) };
		FfxInterface &backend = desc.backendInterface;
		backend.device = this;
		backend.fpGetSDKVersion = [](FfxInterface *) -> FfxVersionNumber { return FFX_SDK_MAKE_VERSION(1, 1, 4); };
		backend.fpCreateBackendContext = [](FfxInterface *, FfxEffect p_effect, FfxEffectBindlessConfig *p_bindless, FfxUInt32 *r_id) -> FfxErrorCode {
			if (p_effect != FFX_EFFECT_FSR3UPSCALER || p_bindless) {
				return FFX_ERROR_INVALID_ARGUMENT;
			}
			*r_id = 0; // The interface is unique to this effect context.
			return FFX_OK;
		};
		backend.fpDestroyBackendContext = [](FfxInterface *, FfxUInt32) -> FfxErrorCode { return FFX_OK; };
		backend.fpGetDeviceCapabilities = [](FfxInterface *p_interface, FfxDeviceCapabilities *r_caps) -> FfxErrorCode {
			RD *device = get(p_interface).rd;
			*r_caps = {};
			r_caps->maximumSupportedShaderModel = FFX_SHADER_MODEL_5_1;
			r_caps->waveLaneCountMin = device->limit_get(RD::LIMIT_SUBGROUP_MIN_SIZE);
			r_caps->waveLaneCountMax = device->limit_get(RD::LIMIT_SUBGROUP_MAX_SIZE);
			// This provider deliberately uses FP32 and the LDS SPD permutation.
			return FFX_OK;
		};
		backend.fpCreateResource = create_resource;
		backend.fpDestroyResource = destroy_resource;
		backend.fpRegisterResource = register_resource;
		backend.fpUnregisterResources = unregister_resources;
		backend.fpGetResourceDescription = resource_description;
		backend.fpGetEffectGpuMemoryUsage = [](FfxInterface *p_interface, FfxUInt32, FfxEffectMemoryUsage *r_usage) -> FfxErrorCode {
			NativeProvider &self = get(p_interface);
			*r_usage = {};
			for (uint32_t i = 1; i < self.owned_count; ++i) {
				if (self.resources[i].texture.is_null()) {
					continue;
				}
				const auto &d = self.resources[i].description;
				const auto fmt = get_rd_format(d, false).format;
				const uint32_t texel_bytes = RD::get_image_format_pixel_size(fmt);
				for (uint32_t mip = 0; mip < d.mipCount; ++mip) {
					r_usage->totalUsageInBytes += uint64_t(MAX(1u, d.width >> mip)) * MAX(1u, d.height >> mip) * texel_bytes;
				}
			}
			return FFX_OK;
		};
		backend.fpCreatePipeline = create_pipeline;
		backend.fpDestroyPipeline = [](FfxInterface *, FfxPipelineState *r_pipeline, FfxUInt32) -> FfxErrorCode {
			// The shared pipeline bank owns the RD pipelines.
			r_pipeline->pipeline = nullptr;
			return FFX_OK;
		};
		backend.fpStageConstantBufferDataFunc = stage_constants;
		backend.fpScheduleGpuJob = [](FfxInterface *p_interface, const FfxGpuJobDescription *p_job) -> FfxErrorCode {
			NativeProvider &self = get(p_interface);
			// The pointers to staged constants remain valid through ExecuteGpuJobs.
			const uint32_t index = self.jobs.size();
			self.jobs.resize_uninitialized(index + 1);
			memcpy(&self.jobs[index].desc, p_job, sizeof(FfxGpuJobDescription));
			return FFX_OK;
		};
		backend.fpExecuteGpuJobs = execute_jobs;

		const FfxErrorCode result = ffxFsr3UpscalerContextCreate(&sdk_context, &desc);
		ERR_FAIL_COND_V_MSG(result != FFX_OK || callback_error != FFX_OK, false, "FSR 3.1.4 context creation failed.");
		initialized = true;
		FfxFsr3UpscalerSharedResourceDescriptions shared = {};
		ERR_FAIL_COND_V(ffxFsr3UpscalerGetSharedResourceDescriptions(&sdk_context, &shared) != FFX_OK, false);
		auto create_shared = [&](const FfxCreateResourceDescription &p_description, RID &r_texture) {
			FfxResourceInternal internal = {};
			if (create_resource(&backend, &p_description, 0, &internal) != FFX_OK) {
				return false;
			}
			r_texture = resources[internal.internalIndex].texture;
			return true;
		};
		return create_shared(shared.dilatedDepth, dilated_depth) && create_shared(shared.dilatedMotionVectors, dilated_motion) &&
				create_shared(shared.reconstructedPrevNearestDepth, reconstructed_depth);
	}

	Error upscale(const TemporalUpscalerParameters &p_params) {
		if (!initialized && !initialize()) {
			return ERR_CANT_CREATE;
		}
		auto wrap = [&](const RID &p_texture) {
			return p_texture.is_valid() ? wrap_texture(p_texture, rd->texture_get_format(p_texture)) : FfxResource();
		};

		FfxFsr3UpscalerDispatchDescription dispatch = {};
		dispatch.commandList = this; // RD records each job into its own graph command.
		dispatch.color = wrap(p_params.color);
		dispatch.depth = wrap(p_params.depth);
		dispatch.motionVectors = wrap(p_params.velocity);
		dispatch.reactive = wrap(p_params.reactive);
		dispatch.transparencyAndComposition = wrap(p_params.transparency_and_composition);
		dispatch.exposure = wrap(p_params.exposure);
		dispatch.output = wrap(p_params.output);
		dispatch.dilatedDepth = wrap_texture(dilated_depth, rd->texture_get_format(dilated_depth));
		dispatch.dilatedMotionVectors = wrap_texture(dilated_motion, rd->texture_get_format(dilated_motion));
		dispatch.reconstructedPrevNearestDepth = wrap_texture(reconstructed_depth, rd->texture_get_format(reconstructed_depth));
		dispatch.renderSize = { uint32_t(render_size.x), uint32_t(render_size.y) };
		dispatch.upscaleSize = { uint32_t(target_size.x), uint32_t(target_size.y) };
		dispatch.jitterOffset = { float(p_params.jitter_pixels.x), float(p_params.jitter_pixels.y) };
		const Vector2 scale = FSR3Frame::motion_vector_scale(render_size);
		dispatch.motionVectorScale = { float(scale.x), float(scale.y) };
		dispatch.cameraNear = p_params.z_far; // The SDK takes the order of the depth endpoints for reverse Z.
		dispatch.cameraFar = p_params.z_near;
		dispatch.cameraFovAngleVertical = p_params.vertical_fov_radians;
		dispatch.viewSpaceToMetersFactor = 1.0f;
		dispatch.frameTimeDelta = p_params.delta_time_seconds * 1000.0f;
		dispatch.preExposure = p_params.pre_exposure;
		dispatch.sharpness = CLAMP(p_params.sharpness, 0.0f, 1.0f);
		dispatch.enableSharpening = dispatch.sharpness > 0.0f;
		dispatch.reset = reset_pending || p_params.reset_accumulation;

		callback_error = FFX_OK;
		const FfxErrorCode result = ffxFsr3UpscalerContextDispatch(&sdk_context, &dispatch);
		reset_pending = result != FFX_OK || callback_error != FFX_OK;
		ERR_FAIL_COND_V_MSG(reset_pending, FAILED, "FSR 3.1.4 dispatch failed (SDK " + itos(result) + ", RD callback " + itos(callback_error) + ").");
		return OK;
	}
};

struct FSR3Context::FramePreparation {
	RD *rd = RD::get_singleton();
	Ref<FSR3Effect::Pipelines> pipelines;
	Size2i render_size;
	Size2i target_size;
	RID prepared_velocity;
	RID prepared_depth;
	RID converted_exposure;
	RID generated_reactive;
	RID generated_reactive_r8;
	RID reactive_constants;

	~FramePreparation() {
		for (RID texture : { prepared_velocity, prepared_depth, converted_exposure, generated_reactive, generated_reactive_r8, reactive_constants }) {
			if (texture.is_valid()) {
				rd->free_rid(texture);
			}
		}
	}

	bool validate_texture(RID p_texture, Size2i p_size, RD::TextureUsageBits p_usage, RD::TextureFormat &r_format) const {
		if (!rd->texture_is_valid(p_texture)) {
			return false;
		}
		r_format = rd->texture_get_format(p_texture);
		return r_format.texture_type == RD::TEXTURE_TYPE_2D && r_format.array_layers == 1 && r_format.samples == RD::TEXTURE_SAMPLES_1 &&
				r_format.width == uint32_t(p_size.x) && r_format.height == uint32_t(p_size.y) && (r_format.usage_bits & p_usage) &&
				to_sdk_format(r_format.format) != FFX_SURFACE_FORMAT_UNKNOWN;
	}

	bool ensure_r32_image(RID &r_texture, Size2i p_size, const char *p_name) {
		if (r_texture.is_null()) {
			RD::TextureFormat format;
			format.width = p_size.x;
			format.height = p_size.y;
			format.format = RD::DATA_FORMAT_R32_SFLOAT;
			format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;
			r_texture = rd->texture_create(format, RD::TextureView());
			if (r_texture.is_valid()) {
				rd->set_resource_name(r_texture, p_name);
			}
		}
		return r_texture.is_valid();
	}

	Error prepare_exposure(RID p_luminance, float p_scale) {
		RD::TextureFormat format;
		ERR_FAIL_COND_V(!validate_texture(p_luminance, Size2i(1, 1), RD::TEXTURE_USAGE_SAMPLING_BIT, format) ||
						format.format != RD::DATA_FORMAT_R32_SFLOAT || !Math::is_finite(p_scale) || p_scale <= 0.0f,
				ERR_INVALID_PARAMETER);
		ERR_FAIL_COND_V(!ensure_r32_image(converted_exposure, Size2i(1, 1), "FSR3 Exposure"), ERR_CANT_CREATE);
		const auto &pass = pipelines->exposure;
		RD::Uniform input(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, Vector<RID>({ pipelines->point_sampler, p_luminance }));
		RD::Uniform output(RD::UNIFORM_TYPE_IMAGE, 1, converted_exposure);
		RID set = UniformSetCacheRD::get_singleton()->get_cache(pass.shader, 0, input, output);
		ERR_FAIL_COND_V(set.is_null(), ERR_CANT_CREATE);
		const float scale[4] = { p_scale, 0.0f, 0.0f, 0.0f };
		RD::ComputeListID list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, pass.pipeline);
		rd->compute_list_bind_uniform_set(list, set, 0);
		rd->compute_list_set_push_constant(list, scale, sizeof(scale));
		rd->compute_list_dispatch(list, 1, 1, 1);
		rd->compute_list_end();
		return OK;
	}

	Error prepare_reactive(RID p_opaque, RID p_color, bool p_r8) {
		RD::TextureFormat opaque_format;
		ERR_FAIL_COND_V(!validate_texture(p_opaque, render_size, RD::TEXTURE_USAGE_SAMPLING_BIT, opaque_format) || opaque_format.format != RD::DATA_FORMAT_R16G16B16A16_SFLOAT, ERR_INVALID_PARAMETER);
		RID &mask = p_r8 ? generated_reactive_r8 : generated_reactive;
		if (mask.is_null()) {
			RD::TextureFormat format;
			format.width = render_size.x;
			format.height = render_size.y;
			format.format = p_r8 ? RD::DATA_FORMAT_R8_UNORM : RD::DATA_FORMAT_R32_SFLOAT;
			format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;
			mask = rd->texture_create(format, RD::TextureView());
			ERR_FAIL_COND_V(mask.is_null(), ERR_CANT_CREATE);
			rd->set_resource_name(mask, "FSR3 Reactive Mask");
		}
		if (reactive_constants.is_null()) {
			const Fsr3UpscalerGenerateReactiveConstants constants = { 0.9f, 0.0f, 0.0f,
				FFX_FSR3UPSCALER_AUTOREACTIVEFLAGS_APPLY_TONEMAP | FFX_FSR3UPSCALER_AUTOREACTIVEFLAGS_USE_COMPONENTS_MAX };
			reactive_constants = rd->uniform_buffer_create(sizeof(constants), Span(reinterpret_cast<const uint8_t *>(&constants), sizeof(constants)));
			ERR_FAIL_COND_V(reactive_constants.is_null(), ERR_CANT_CREATE);
		}
		const auto &pass = p_r8 ? pipelines->reactive_r8 : pipelines->passes[FFX_FSR3UPSCALER_PASS_GENERATE_REACTIVE];
		RD::Uniform opaque(RD::UNIFORM_TYPE_TEXTURE, 0, p_opaque);
		RD::Uniform color(RD::UNIFORM_TYPE_TEXTURE, 1, p_color);
		RD::Uniform output(RD::UNIFORM_TYPE_IMAGE, 2, mask);
		RD::Uniform constants(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 5, reactive_constants);
		RD::Uniform point(RD::UNIFORM_TYPE_SAMPLER, POINT_SAMPLER, pipelines->point_sampler);
		RD::Uniform linear(RD::UNIFORM_TYPE_SAMPLER, LINEAR_SAMPLER, pipelines->linear_sampler);
		RID set = UniformSetCacheRD::get_singleton()->get_cache(pass.shader, 0, opaque, color, output, constants, point, linear);
		ERR_FAIL_COND_V(set.is_null(), ERR_CANT_CREATE);
		RD::ComputeListID list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, pass.pipeline);
		rd->compute_list_bind_uniform_set(list, set, 0);
		rd->compute_list_dispatch_threads(list, render_size.x, render_size.y, 1);
		rd->compute_list_end();
		return OK;
	}

	Error prepare_motion(const TemporalUpscalerParameters &p_params, bool p_copy_depth) {
		if (prepared_velocity.is_null()) {
			RD::TextureFormat format;
			format.width = render_size.x;
			format.height = render_size.y;
			format.format = RD::DATA_FORMAT_R16G16_SFLOAT;
			format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;
			prepared_velocity = rd->texture_create(format, RD::TextureView());
			ERR_FAIL_COND_V(prepared_velocity.is_null(), ERR_CANT_CREATE);
			rd->set_resource_name(prepared_velocity, "FSR3 Prepared Velocity");
		}
		const bool msaa = p_params.multisampled_velocity.is_valid();
		int samples = 1;
		if (msaa) {
			ERR_FAIL_COND_V(!rd->texture_is_valid(p_params.multisampled_depth) || !rd->texture_is_valid(p_params.multisampled_velocity), ERR_INVALID_PARAMETER);
			const RD::TextureFormat ms_depth = rd->texture_get_format(p_params.multisampled_depth);
			const RD::TextureFormat ms_motion = rd->texture_get_format(p_params.multisampled_velocity);
			const auto valid_msaa_input = [this](const RD::TextureFormat &p_format) {
				return p_format.texture_type == RD::TEXTURE_TYPE_2D && p_format.array_layers == 1 && p_format.mipmaps == 1 &&
						p_format.width == uint32_t(render_size.x) && p_format.height == uint32_t(render_size.y) &&
						(p_format.usage_bits & RD::TEXTURE_USAGE_SAMPLING_BIT) != 0;
			};
			ERR_FAIL_COND_V(!valid_msaa_input(ms_depth) || to_sdk_format(ms_depth.format) != FFX_SURFACE_FORMAT_R32_FLOAT ||
							!valid_msaa_input(ms_motion) || ms_motion.format != RD::DATA_FORMAT_R16G16_SFLOAT ||
							ms_depth.samples == RD::TEXTURE_SAMPLES_1 || ms_depth.samples >= RD::TEXTURE_SAMPLES_MAX || ms_motion.samples != ms_depth.samples,
					ERR_INVALID_PARAMETER);
			samples = 1 << ms_depth.samples;
		}
		if (msaa || p_copy_depth) {
			ERR_FAIL_COND_V(!ensure_r32_image(prepared_depth, render_size, "FSR3 Prepared Depth"), ERR_CANT_CREATE);
		}
		const auto &pass = msaa ? pipelines->prepare_velocity_msaa : (p_copy_depth ? pipelines->prepare_velocity_and_depth : pipelines->prepare_velocity);
		RD::Uniform depth(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, Vector<RID>({ pipelines->point_sampler, p_params.depth }));
		RD::Uniform motion(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 1, Vector<RID>({ pipelines->point_sampler, p_params.velocity }));
		RD::Uniform output(RD::UNIFORM_TYPE_IMAGE, 2, prepared_velocity);
		RID set;
		if (msaa) {
			RD::Uniform ms_depth(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 3, Vector<RID>({ pipelines->point_sampler, p_params.multisampled_depth }));
			RD::Uniform ms_motion(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 4, Vector<RID>({ pipelines->point_sampler, p_params.multisampled_velocity }));
			RD::Uniform out_depth(RD::UNIFORM_TYPE_IMAGE, 5, prepared_depth);
			set = UniformSetCacheRD::get_singleton()->get_cache(pass.shader, 0, output, ms_depth, ms_motion, out_depth);
		} else if (p_copy_depth) {
			RD::Uniform out_depth(RD::UNIFORM_TYPE_IMAGE, 5, prepared_depth);
			set = UniformSetCacheRD::get_singleton()->get_cache(pass.shader, 0, depth, motion, output, out_depth);
		} else {
			set = UniformSetCacheRD::get_singleton()->get_cache(pass.shader, 0, depth, motion, output);
		}
		ERR_FAIL_COND_V(set.is_null(), ERR_CANT_CREATE);
		struct {
			float reprojection[16];
			float jitter_pixels[2];
			int32_t samples;
			int32_t padding;
		} push = {};
		static_assert(sizeof(push) == 80);
		MaterialStorage::store_camera(p_params.reprojection, push.reprojection);
		push.jitter_pixels[0] = p_params.jitter_pixels.x;
		push.jitter_pixels[1] = p_params.jitter_pixels.y;
		push.samples = samples;
		RD::ComputeListID list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, pass.pipeline);
		rd->compute_list_bind_uniform_set(list, set, 0);
		rd->compute_list_set_push_constant(list, &push, sizeof(push));
		rd->compute_list_dispatch_threads(list, render_size.x, render_size.y, 1);
		rd->compute_list_end();
		return OK;
	}

	Error prepare(const TemporalUpscalerParameters &p_params, TemporalUpscalerParameters &r_prepared, bool p_external) {
		ERR_FAIL_COND_V(p_params.internal_size != render_size || !p_params.jitter_pixels.is_finite() ||
						!Math::is_finite(p_params.z_near) || !Math::is_finite(p_params.z_far) || p_params.z_near <= 0.0f || p_params.z_far <= p_params.z_near ||
						!Math::is_finite(p_params.vertical_fov_radians) || p_params.vertical_fov_radians <= 0.0f || p_params.vertical_fov_radians >= Math::PI ||
						!Math::is_finite(p_params.delta_time_seconds) || p_params.delta_time_seconds < 0.0f || !Math::is_finite(p_params.delta_time_seconds * 1000.0f) ||
						!Math::is_finite(p_params.pre_exposure) || p_params.pre_exposure <= 0.0f || !Math::is_finite(p_params.sharpness),
				ERR_INVALID_PARAMETER);
		RD::TextureFormat color, depth, motion, reactive, composition, exposure, output;
		ERR_FAIL_COND_V(!validate_texture(p_params.color, render_size, RD::TEXTURE_USAGE_SAMPLING_BIT, color) || color.format != RD::DATA_FORMAT_R16G16B16A16_SFLOAT ||
						!validate_texture(p_params.depth, render_size, RD::TEXTURE_USAGE_SAMPLING_BIT, depth) || to_sdk_format(depth.format) != FFX_SURFACE_FORMAT_R32_FLOAT ||
						!validate_texture(p_params.velocity, render_size, RD::TEXTURE_USAGE_SAMPLING_BIT, motion) || motion.format != RD::DATA_FORMAT_R16G16_SFLOAT ||
						!validate_texture(p_params.output, target_size, RD::TEXTURE_USAGE_STORAGE_BIT, output) || output.format != RD::DATA_FORMAT_R16G16B16A16_SFLOAT ||
						p_params.color == p_params.output,
				ERR_INVALID_PARAMETER);
		ERR_FAIL_COND_V(p_params.reactive.is_valid() && (!validate_texture(p_params.reactive, render_size, RD::TEXTURE_USAGE_SAMPLING_BIT, reactive) || (reactive.format != RD::DATA_FORMAT_R8_UNORM && reactive.format != RD::DATA_FORMAT_R32_SFLOAT)), ERR_INVALID_PARAMETER);
		ERR_FAIL_COND_V(p_params.transparency_and_composition.is_valid() && (!validate_texture(p_params.transparency_and_composition, render_size, RD::TEXTURE_USAGE_SAMPLING_BIT, composition) || composition.format != RD::DATA_FORMAT_R8_UNORM), ERR_INVALID_PARAMETER);
		ERR_FAIL_COND_V(p_params.exposure.is_valid() && (!validate_texture(p_params.exposure, Size2i(1, 1), RD::TEXTURE_USAGE_SAMPLING_BIT, exposure) || (exposure.format != RD::DATA_FORMAT_R32_SFLOAT && exposure.format != RD::DATA_FORMAT_R32G32_SFLOAT)), ERR_INVALID_PARAMETER);

		// The resolve shader reads the same sample index in both per-eye 2D views.
		const bool msaa = p_params.multisampled_velocity.is_valid();
		ERR_FAIL_COND_V(msaa != p_params.multisampled_depth.is_valid(), ERR_INVALID_PARAMETER);
		r_prepared = p_params;
		if (msaa || p_params.reconstruct_missing_velocity) {
			const Error error = prepare_motion(p_params, p_external);
			if (error != OK) {
				return error;
			}
			r_prepared.velocity = prepared_velocity;
			if (p_external || msaa) {
				r_prepared.depth = prepared_depth;
			}
		}
		if (r_prepared.reactive.is_null() && p_params.opaque_color.is_valid()) {
			const Error error = prepare_reactive(p_params.opaque_color, p_params.color, p_external);
			if (error != OK) {
				return error;
			}
			r_prepared.reactive = p_external ? generated_reactive_r8 : generated_reactive;
		}
		if (r_prepared.exposure.is_null() && p_params.average_luminance.is_valid()) {
			const Error error = prepare_exposure(p_params.average_luminance, p_params.auto_exposure_scale);
			if (error != OK) {
				return error;
			}
			r_prepared.exposure = converted_exposure;
		}
		return OK;
	}
};

struct FSR3Context::State {
	FramePreparation preparation;
	NativeProvider *native = nullptr;
#ifdef FSR3_FFX_API_ENABLED
	Ref<FFXApiProvider> external;
#endif

	State(const Ref<FSR3Effect::Pipelines> &p_pipelines, Size2i p_render_size, Size2i p_target_size) :
			preparation{ RD::get_singleton(), p_pipelines, p_render_size, p_target_size } {}

	~State() {
		if (native) {
			memdelete(native);
		}
	}

	bool has_external() const {
#ifdef FSR3_FFX_API_ENABLED
		return external.is_valid();
#else
		return false;
#endif
	}

	bool create_native() {
		DEV_ASSERT(!native);
		NativeProvider *provider = memnew(NativeProvider(preparation.pipelines, preparation.render_size, preparation.target_size));
		if (!provider->initialize()) {
			memdelete(provider);
			return false;
		}
		native = provider;
		print_verbose("FSR 3 active provider: Native RD 3.1.4");
		return true;
	}
};

FSR3Context::~FSR3Context() {
	memdelete(state);
}

String FSR3Context::get_active_backend_name() const {
#ifdef FSR3_FFX_API_ENABLED
	if (state->external.is_valid()) {
		return state->external->get_name();
	}
#endif
	return "Native RD 3.1.4";
}

Error FSR3Context::upscale(const TemporalUpscalerParameters &p_params) {
	TemporalUpscalerParameters prepared;
	const bool use_external = state->has_external();
	const Error preparation_error = state->preparation.prepare(p_params, prepared, use_external);
	if (!use_external && preparation_error != OK) {
		return preparation_error;
	}
	auto run_native = [&](bool p_reset) {
		if (preparation_error != OK) {
			const Error error = state->preparation.prepare(p_params, prepared, false);
			if (error != OK) {
				return error;
			}
		}
		prepared.reset_accumulation = p_reset;
		if (!state->native && !state->create_native()) {
			return ERR_CANT_CREATE;
		}
		return state->native->upscale(prepared);
	};
#ifdef FSR3_FFX_API_ENABLED
	return FSR3ProviderPolicy::dispatch(use_external, p_params.reset_accumulation, [&](bool p_reset) {
				if (preparation_error != OK) {
					return preparation_error;
				}
				prepared.reset_accumulation = p_reset;
				return state->external->upscale(prepared); }, [&]() {
				print_verbose("FSR 3: ffx_api unavailable for this context; switching to Native RD.");
				state->external.unref(); }, run_native);
#else
	return run_native(prepared.reset_accumulation);
#endif
}

FSR3Effect::FSR3Effect() = default;
FSR3Effect::~FSR3Effect() = default;

bool FSR3Effect::is_api_supported(const String &p_api) {
#if defined(MACOS_ENABLED) && defined(METAL_ENABLED)
	if (p_api == "Metal") {
		return true;
	}
#endif
	return p_api == "Vulkan" || p_api == "D3D12";
}

bool FSR3Effect::is_device_supported(const RenderingDevice *p_rd) {
	if (!p_rd || !is_api_supported(p_rd->get_device_api_name())) {
		return false;
	}
	for (const FormatMapping &format : FORMATS) {
		const bool read_only = format.sdk == FFX_SURFACE_FORMAT_R16_SNORM || format.sdk == FFX_SURFACE_FORMAT_R32G32_FLOAT;
		const bool has_initial_data = read_only || format.sdk == FFX_SURFACE_FORMAT_R8_UNORM || format.sdk == FFX_SURFACE_FORMAT_R32_UINT;
		const auto usage = get_texture_usage(format.sdk, !read_only, has_initial_data);
		if (!p_rd->texture_is_format_supported_for_usage(format.rd, usage)) {
			return false;
		}
	}
	return true;
}

TemporalUpscalerCapabilities FSR3Effect::get_capabilities() const {
	const RD *rd = RD::get_singleton();
	TemporalUpscalerCapabilities caps;
	caps.supported = is_device_supported(rd);
	caps.minimum_render_size = MINIMUM_RENDER_SIZE;
	caps.maximum_texture_size = caps.supported ? int(rd->limit_get(RD::LIMIT_MAX_TEXTURE_SIZE_2D)) : 0;
	caps.wants_opaque_color_for_reactivity = true;
	return caps;
}

int FSR3Effect::get_jitter_phase_count(int p_render_width, int p_target_width) const {
	return FSR3Frame::jitter_phase_count(p_render_width, p_target_width);
}

Vector2 FSR3Effect::get_jitter_offset(uint64_t p_frame, int p_phase_count) const {
	return FSR3Frame::jitter_offset(p_frame, p_phase_count);
}

float FSR3Effect::get_mipmap_bias(int p_render_width, int p_target_width) const {
	return FSR3Frame::mipmap_bias(p_render_width, p_target_width);
}

FSR3Context *FSR3Effect::create_context(Size2i p_internal_size, Size2i p_target_size) {
	if (!get_capabilities().supports_size(p_internal_size, p_target_size)) {
		return nullptr;
	}
	if (pipelines.is_null()) {
		Ref<Pipelines> new_pipelines;
		new_pipelines.instantiate();
		if (!new_pipelines->initialize()) {
			return nullptr;
		}
		pipelines = new_pipelines;
	}
	FSR3Context *context = memnew(FSR3Context);
	context->state = memnew(FSR3Context::State(pipelines, p_internal_size, p_target_size));
#ifdef FSR3_FFX_API_ENABLED
	if (pipelines->reactive_r8.pipeline.is_valid() && pipelines->prepare_velocity_and_depth.pipeline.is_valid() && GLOBAL_GET("rendering/scaling_3d/fsr3_use_ffx_api")) {
		context->state->external = FFXApiProvider::create(p_internal_size, p_target_size);
	}
#endif
	if (!context->state->has_external() && !context->state->create_native()) {
		memdelete(context);
		return nullptr;
	}
	return context;
}

void FSR3Effect::destroy_context(TemporalUpscalerContext *p_context) {
	if (p_context) {
		memdelete(p_context);
	}
}

} // namespace RendererRD

#endif
