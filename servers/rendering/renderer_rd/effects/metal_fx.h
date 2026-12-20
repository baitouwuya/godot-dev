/**************************************************************************/
/*  metal_fx.h                                                            */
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

#if defined(METAL_ENABLED) && !defined(VISIONOS_ENABLED)
#define METAL_MFXTEMPORAL_ENABLED
#endif

#ifdef METAL_ENABLED

#include "servers/rendering/renderer_rd/effects/spatial_upscaler.h"
#include "servers/rendering/renderer_scene_render.h"
#include "servers/rendering/rendering_device_driver.h"

namespace MTLFX {
class FrameInterpolatableScaler;
class SpatialScaler;
class TemporalScaler;
} //namespace MTLFX

namespace RendererRD {

struct MFXSpatialContext {
	MTLFX::SpatialScaler *scaler = nullptr;
	MFXSpatialContext() = default;
	MFXSpatialContext(const MFXSpatialContext &) = delete;
	MFXSpatialContext &operator=(const MFXSpatialContext &) = delete;
	~MFXSpatialContext();
};

class MFXSpatialEffect : public SpatialUpscaler {
public:
	virtual const Span<char> get_label() const final { return "MetalFX Spatial Upscale"; }
	virtual void ensure_context(Ref<RenderSceneBuffersRD> p_render_buffers) final;
	virtual void process(Ref<RenderSceneBuffersRD> p_render_buffers, RID p_src, RID p_dst) final;

	struct CreateParams {
		Vector2i input_size;
		Vector2i output_size;
		RDD::DataFormat input_format;
		RDD::DataFormat output_format;
	};

	MFXSpatialContext *create_context(CreateParams p_params) const;
};

#ifdef METAL_MFXTEMPORAL_ENABLED

struct MFXTemporalContext {
	MTLFX::TemporalScaler *scaler = nullptr;
	bool reactive_enabled = false;
	RID zero_mask;

	// Borrowed. Attach only when this scaler is encoded before FI in the same frame.
	MTLFX::FrameInterpolatableScaler *get_frame_interpolatable_scaler() const;
	MFXTemporalContext() = default;
	MFXTemporalContext(const MFXTemporalContext &) = delete;
	MFXTemporalContext &operator=(const MFXTemporalContext &) = delete;
	~MFXTemporalContext();
};

class MFXTemporalEffect {
public:
	struct CreateParams {
		Vector2i input_size;
		Vector2i output_size;
		RDD::DataFormat input_format;
		RDD::DataFormat depth_format;
		RDD::DataFormat motion_format;
		RDD::DataFormat reactive_format;
		RDD::DataFormat output_format;
		Vector2 motion_vector_scale;
	};

	MFXTemporalContext *create_context(CreateParams p_params) const;

	struct Params {
		RID src;
		RID depth;
		RID motion;
		RID exposure; // Supplied by the current Forward+ caller; not a MetalFX exposure multiplier.
		RID reactive;
		RID dst;
		Vector2 jitter_offset;
		bool reset = false;
	};

	Error process(MFXTemporalContext *p_ctx, const Params &p_params);
};

#endif

} //namespace RendererRD

#endif // METAL_ENABLED
