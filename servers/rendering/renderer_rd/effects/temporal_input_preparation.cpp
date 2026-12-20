/**************************************************************************/
/*  temporal_input_preparation.cpp                                        */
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

#include "temporal_input_preparation.h"

#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

// Only the shader's constant layout and flag definitions, not the SDK host API.
#include <ffx_fsr3upscaler_constants.h>
#define FFX_CPU
#include <FidelityFX/gpu/fsr3upscaler/ffx_fsr3upscaler_resources.h>
#undef FFX_CPU

namespace RendererRD {

namespace {

RID create_image(Size2i p_size, RD::DataFormat p_format, uint32_t p_usage, const char *p_name) {
	RD::TextureFormat format;
	format.width = p_size.x;
	format.height = p_size.y;
	format.format = p_format;
	format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | p_usage;
	RD *rd = RD::get_singleton();
	RID image = rd->texture_create(format, RD::TextureView());
	if (image.is_valid()) {
		rd->set_resource_name(image, p_name);
	}
	return image;
}

} // namespace

TemporalInputPreparation::Buffers::~Buffers() {
	for (RID texture : { velocity, depth, reactive_r32, reactive_r8, zero_mask }) {
		if (texture.is_valid()) {
			RD::get_singleton()->free_rid(texture);
		}
	}
}

bool TemporalInputPreparation::is_depth_format(RD::DataFormat p_format) {
	return p_format == RD::DATA_FORMAT_D16_UNORM || p_format == RD::DATA_FORMAT_X8_D24_UNORM_PACK32 ||
			p_format == RD::DATA_FORMAT_D32_SFLOAT || p_format == RD::DATA_FORMAT_D24_UNORM_S8_UINT ||
			p_format == RD::DATA_FORMAT_D32_SFLOAT_S8_UINT;
}

RID TemporalInputPreparation::create_zero_mask(Size2i p_size) {
	RID mask = create_image(p_size, RD::DATA_FORMAT_R8_UNORM, RD::TEXTURE_USAGE_CAN_COPY_TO_BIT, "Temporal Zero Mask");
	if (mask.is_valid() && RD::get_singleton()->texture_clear(mask, Color(0, 0, 0, 0), 0, 1, 0, 1) != OK) {
		RD::get_singleton()->free_rid(mask);
		return RID();
	}
	return mask;
}

bool TemporalInputPreparation::initialize() {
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

	auto init_pass = [rd](Pass &r_pass, ShaderRD &p_shader, RID p_version, int p_variant) {
		r_pass.shader = p_shader.version_get_shader(p_version, p_variant);
		if (r_pass.shader.is_valid()) {
			r_pass.pipeline = rd->compute_pipeline_create(r_pass.shader);
		}
		return r_pass.pipeline.is_valid();
	};
	velocity_shader.initialize(Vector<String>({ "", "#define RESOLVE_MSAA\n", "#define COPY_DEPTH\n" }));
	velocity_version = velocity_shader.version_create();
	reactive_shader.initialize(Vector<String>({ "", "#define FSR3UPSCALER_GODOT_REACTIVE_R8\n" }), "#define FFX_GPU 1\n#define FFX_GLSL 1\n#define FFX_HALF 0\n");
	reactive_version = reactive_shader.version_create();
	if (rd->texture_is_format_supported_for_usage(RD::DATA_FORMAT_R8_UNORM, RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT)) {
		init_pass(reactive_r8, reactive_shader, reactive_version, 1);
	}
	init_pass(velocity_and_depth, velocity_shader, velocity_version, 2);
	return init_pass(reactive_r32, reactive_shader, reactive_version, 0) &&
			init_pass(velocity, velocity_shader, velocity_version, 0) &&
			init_pass(velocity_msaa, velocity_shader, velocity_version, 1);
}

TemporalInputPreparation::~TemporalInputPreparation() {
	RD *rd = RD::get_singleton();
	for (RID resource : { reactive_r32.pipeline, reactive_r8.pipeline, velocity.pipeline, velocity_msaa.pipeline, velocity_and_depth.pipeline, reactive_constants, point_sampler, linear_sampler }) {
		if (resource.is_valid()) {
			rd->free_rid(resource);
		}
	}
	if (reactive_version.is_valid()) {
		reactive_shader.version_free(reactive_version);
	}
	if (velocity_version.is_valid()) {
		velocity_shader.version_free(velocity_version);
	}
}

Error TemporalInputPreparation::prepare_reactive(Buffers &p_buffers, RID p_opaque, RID p_color, RD::DataFormat p_format, RID &r_mask) {
	RD *rd = RD::get_singleton();
	const bool r8 = p_format == RD::DATA_FORMAT_R8_UNORM;
	ERR_FAIL_COND_V(!r8 && p_format != RD::DATA_FORMAT_R32_SFLOAT, ERR_INVALID_PARAMETER);
	if (r8 && p_opaque.is_null()) {
		if (p_buffers.zero_mask.is_null()) {
			p_buffers.zero_mask = create_zero_mask(p_buffers.size);
		}
		r_mask = p_buffers.zero_mask;
		return r_mask.is_valid() ? OK : ERR_CANT_CREATE;
	}
	const Pass &pass = r8 ? reactive_r8 : reactive_r32;
	ERR_FAIL_COND_V(pass.pipeline.is_null(), ERR_UNAVAILABLE);
	RID &mask = r8 ? p_buffers.reactive_r8 : p_buffers.reactive_r32;
	if (mask.is_null()) {
		mask = create_image(p_buffers.size, p_format, RD::TEXTURE_USAGE_STORAGE_BIT, "Temporal Reactive Mask");
		ERR_FAIL_COND_V(mask.is_null(), ERR_CANT_CREATE);
	}
	if (reactive_constants.is_null()) {
		const Fsr3UpscalerGenerateReactiveConstants constants = { 0.9f, 0.0f, 0.0f,
			FFX_FSR3UPSCALER_AUTOREACTIVEFLAGS_APPLY_TONEMAP | FFX_FSR3UPSCALER_AUTOREACTIVEFLAGS_USE_COMPONENTS_MAX };
		reactive_constants = rd->uniform_buffer_create(sizeof(constants), Span(reinterpret_cast<const uint8_t *>(&constants), sizeof(constants)));
		ERR_FAIL_COND_V(reactive_constants.is_null(), ERR_CANT_CREATE);
	}
	RD::Uniform opaque(RD::UNIFORM_TYPE_TEXTURE, 0, p_opaque);
	RD::Uniform color(RD::UNIFORM_TYPE_TEXTURE, 1, p_color);
	RD::Uniform output(RD::UNIFORM_TYPE_IMAGE, 2, mask);
	RD::Uniform constants(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 5, reactive_constants);
	RD::Uniform point(RD::UNIFORM_TYPE_SAMPLER, 30, point_sampler);
	RD::Uniform linear(RD::UNIFORM_TYPE_SAMPLER, 31, linear_sampler);
	RID set = UniformSetCacheRD::get_singleton()->get_cache(pass.shader, 0, opaque, color, output, constants, point, linear);
	ERR_FAIL_COND_V(set.is_null(), ERR_CANT_CREATE);
	RD::ComputeListID list = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(list, pass.pipeline);
	rd->compute_list_bind_uniform_set(list, set, 0);
	rd->compute_list_dispatch_threads(list, p_buffers.size.x, p_buffers.size.y, 1);
	rd->compute_list_end();
	r_mask = mask;
	return OK;
}

Error TemporalInputPreparation::prepare_motion(Buffers &p_buffers, const TemporalUpscalerParameters &p_params, bool p_copy_depth, RID &r_velocity, RID &r_depth) {
	RD *rd = RD::get_singleton();
	const bool msaa = p_params.multisampled_velocity.is_valid();
	ERR_FAIL_COND_V(msaa != p_params.multisampled_depth.is_valid(), ERR_INVALID_PARAMETER);
	// The resolve shader reads the same sample index in both per-eye 2D views.
	int samples = 1;
	if (msaa) {
		ERR_FAIL_COND_V(!rd->texture_is_valid(p_params.multisampled_depth) || !rd->texture_is_valid(p_params.multisampled_velocity), ERR_INVALID_PARAMETER);
		const RD::TextureFormat ms_depth = rd->texture_get_format(p_params.multisampled_depth);
		const RD::TextureFormat ms_motion = rd->texture_get_format(p_params.multisampled_velocity);
		const auto valid_msaa_input = [&p_buffers](const RD::TextureFormat &p_format) {
			return p_format.texture_type == RD::TEXTURE_TYPE_2D && p_format.array_layers == 1 && p_format.mipmaps == 1 &&
					p_format.width == uint32_t(p_buffers.size.x) && p_format.height == uint32_t(p_buffers.size.y) &&
					(p_format.usage_bits & RD::TEXTURE_USAGE_SAMPLING_BIT) != 0;
		};
		ERR_FAIL_COND_V(!valid_msaa_input(ms_depth) || (ms_depth.format != RD::DATA_FORMAT_R32_SFLOAT && !is_depth_format(ms_depth.format)) ||
						!valid_msaa_input(ms_motion) || ms_motion.format != RD::DATA_FORMAT_R16G16_SFLOAT ||
						ms_depth.samples == RD::TEXTURE_SAMPLES_1 || ms_depth.samples >= RD::TEXTURE_SAMPLES_MAX || ms_motion.samples != ms_depth.samples,
				ERR_INVALID_PARAMETER);
		samples = 1 << ms_depth.samples;
	}
	if (p_buffers.velocity.is_null()) {
		p_buffers.velocity = create_image(p_buffers.size, RD::DATA_FORMAT_R16G16_SFLOAT, RD::TEXTURE_USAGE_STORAGE_BIT, "Temporal Prepared Velocity");
		ERR_FAIL_COND_V(p_buffers.velocity.is_null(), ERR_CANT_CREATE);
	}
	if ((msaa || p_copy_depth) && p_buffers.depth.is_null()) {
		p_buffers.depth = create_image(p_buffers.size, RD::DATA_FORMAT_R32_SFLOAT, RD::TEXTURE_USAGE_STORAGE_BIT, "Temporal Prepared Depth");
		ERR_FAIL_COND_V(p_buffers.depth.is_null(), ERR_CANT_CREATE);
	}
	const Pass &pass = msaa ? velocity_msaa : (p_copy_depth ? velocity_and_depth : velocity);
	ERR_FAIL_COND_V(pass.pipeline.is_null(), ERR_UNAVAILABLE);
	RD::Uniform depth(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, Vector<RID>({ point_sampler, p_params.depth }));
	RD::Uniform motion(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 1, Vector<RID>({ point_sampler, p_params.velocity }));
	RD::Uniform output(RD::UNIFORM_TYPE_IMAGE, 2, p_buffers.velocity);
	RID set;
	if (msaa) {
		RD::Uniform ms_depth(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 3, Vector<RID>({ point_sampler, p_params.multisampled_depth }));
		RD::Uniform ms_motion(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 4, Vector<RID>({ point_sampler, p_params.multisampled_velocity }));
		RD::Uniform out_depth(RD::UNIFORM_TYPE_IMAGE, 5, p_buffers.depth);
		set = UniformSetCacheRD::get_singleton()->get_cache(pass.shader, 0, output, ms_depth, ms_motion, out_depth);
	} else if (p_copy_depth) {
		RD::Uniform out_depth(RD::UNIFORM_TYPE_IMAGE, 5, p_buffers.depth);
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
	rd->compute_list_dispatch_threads(list, p_buffers.size.x, p_buffers.size.y, 1);
	rd->compute_list_end();
	r_velocity = p_buffers.velocity;
	r_depth = (msaa || p_copy_depth) ? p_buffers.depth : p_params.depth;
	return OK;
}

} // namespace RendererRD
