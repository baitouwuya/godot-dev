/**************************************************************************/
/*  temporal_input_preparation.h                                          */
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

#include "temporal_upscaler.h"

#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_autogen_reactive_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_prepare_inputs_godot.glsl.gen.h"
#include "servers/rendering/rendering_device.h"

namespace RendererRD {

// Share pipelines across views, but never share writable textures between eyes.
class TemporalInputPreparation {
public:
	struct Buffers {
		const Size2i size;
		RID velocity;
		RID depth;
		RID reactive_r32;
		RID reactive_r8;
		RID zero_mask;

		explicit Buffers(Size2i p_size) : size(p_size) {}
		Buffers(const Buffers &) = delete;
		Buffers &operator=(const Buffers &) = delete;
		~Buffers();
	};

	struct Pass {
		RID shader;
		RID pipeline;
	};

	bool initialize();
	~TemporalInputPreparation();
	const Pass &get_reactive_r32_pass() const { return reactive_r32; }
	bool supports_r8() const { return reactive_r8.pipeline.is_valid(); }
	bool supports_depth_copy() const { return velocity_and_depth.pipeline.is_valid(); }
	RID get_point_sampler() const { return point_sampler; }
	RID get_linear_sampler() const { return linear_sampler; }

	static bool is_depth_format(RD::DataFormat p_format);
	static RID create_zero_mask(Size2i p_size);
	Error prepare_reactive(Buffers &p_buffers, RID p_opaque, RID p_color, RD::DataFormat p_format, RID &r_mask);
	Error prepare_motion(Buffers &p_buffers, const TemporalUpscalerParameters &p_params, bool p_copy_depth, RID &r_velocity, RID &r_depth);

private:
	Fsr3AutogenReactivePassShaderRD reactive_shader;
	Fsr3PrepareInputsGodotShaderRD velocity_shader;
	RID reactive_version;
	RID velocity_version;
	Pass reactive_r32;
	Pass reactive_r8;
	Pass velocity;
	Pass velocity_msaa;
	Pass velocity_and_depth;
	RID point_sampler;
	RID linear_sampler;
	RID reactive_constants;
};

} // namespace RendererRD
