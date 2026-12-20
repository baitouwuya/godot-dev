/**************************************************************************/
/*  metal_fx_frame_interpolation.h                                        */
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

#if defined(MACOS_ENABLED) && defined(METAL_ENABLED)

#include "core/error/error_list.h"
#include "core/math/vector2.h"
#include "core/math/vector2i.h"
#include "core/templates/rid.h"

namespace MTLFX {
class FrameInterpolatableScaler;
}

namespace RendererRD {

// One context per viewport eye. The context owns all RIDs returned by process().
class MFXFrameInterpolatorContext {
	friend class MFXFrameInterpolatorEffect;
	struct State;
	State *state = nullptr;

public:
	// On M5 the reset encode and its successor both copy the current frame.
	class Warmup {
		uint32_t prior_encodes = 0;

	public:
		bool needs_reset() const { return prior_encodes == 0; }
		bool advance() {
			if (prior_encodes < 2) {
				prior_encodes++;
				return false;
			}
			return true;
		}
	};

	MFXFrameInterpolatorContext() = default;
	MFXFrameInterpolatorContext(const MFXFrameInterpolatorContext &) = delete;
	MFXFrameInterpolatorContext &operator=(const MFXFrameInterpolatorContext &) = delete;
	~MFXFrameInterpolatorContext();
	void detach_scaler();
};

class MFXFrameInterpolatorEffect {
public:
	struct Params {
		Size2i input_size; // Depth and motion resolution.
		Size2i output_size; // Clean color, optional UI and output resolution.
		RID cur_color; // Single-sample, HUD-less, CAN_COPY_FROM.
		RID depth;
		RID motion;
		RID ui_texture;
		bool ui_composited = false;
		float delta_time_sec = 0.0f;
		float near_plane = 0.0f;
		float far_plane = 0.0f;
		float vertical_fov_deg = 0.0f;
		float aspect_ratio = 0.0f;
		Vector2 jitter_offset;
		bool depth_reversed = true;
		bool reset_history = false;
		// Only for the temporal scaler that produced this frame's color.
		MTLFX::FrameInterpolatableScaler *attached_scaler = nullptr;
	};

	struct Result {
		RID output;
		bool generated_valid_frame = false; // False during reset and the following encode.
	};

	static Error process(MFXFrameInterpolatorContext &p_ctx, const Params &p_params, Result &r_result);
};

} // namespace RendererRD

#endif // MACOS_ENABLED && METAL_ENABLED
