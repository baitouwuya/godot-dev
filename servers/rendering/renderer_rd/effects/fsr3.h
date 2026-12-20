/**************************************************************************/
/*  fsr3.h                                                                */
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

#if defined(RD_ENABLED) && !defined(WEB_ENABLED) && (defined(VULKAN_ENABLED) || defined(D3D12_ENABLED) || (defined(MACOS_ENABLED) && defined(METAL_ENABLED)))
#define FSR3_NATIVE_ENABLED

#include "core/object/ref_counted.h"

class RenderingDevice;

namespace RendererRD {

class FSR3Effect;

class FSR3Context final : public TemporalUpscalerContext {
	friend class FSR3Effect;
	struct NativeProvider;
	struct FramePreparation;
	struct State;
	State *state = nullptr;

	FSR3Context() = default;
	FSR3Context(const FSR3Context &) = delete;
	FSR3Context &operator=(const FSR3Context &) = delete;

public:
	~FSR3Context() override;
	Error upscale(const TemporalUpscalerParameters &p_params) override;
	String get_active_backend_name() const override;
};

class FSR3Effect final : public TemporalUpscaler {
	friend class FSR3Context;
	struct Pipelines;
	Ref<Pipelines> pipelines;

public:
	FSR3Effect();
	~FSR3Effect() override;
	static bool is_api_supported(const String &p_api);
	static bool is_device_supported(const RenderingDevice *p_rd);
	TemporalUpscalerCapabilities get_capabilities() const override;
	int get_jitter_phase_count(int p_render_width, int p_target_width) const override;
	Vector2 get_jitter_offset(uint64_t p_frame, int p_phase_count) const override;
	float get_mipmap_bias(int p_render_width, int p_target_width) const override;
	FSR3Context *create_context(Size2i p_internal_size, Size2i p_target_size) override;
	void destroy_context(TemporalUpscalerContext *p_context) override;
};

} // namespace RendererRD

#endif
