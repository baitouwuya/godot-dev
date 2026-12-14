/**************************************************************************/
/*  temporal_upscaler.h                                                   */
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

#include "core/math/projection.h"
#include "core/math/rect2i.h"
#include "core/math/vector2.h"
#include "core/templates/rid.h"

namespace RendererRD {

struct TemporalUpscalerCapabilities {
	bool supported = false;
	Size2i minimum_render_size;
	int maximum_texture_size = INT32_MAX;
	bool supports_transparent_viewports = false;
	bool supports_orthographic_cameras = false;
	bool wants_opaque_color_for_reactivity = false;

	bool supports_viewport(bool p_transparent) const {
		return supported && (!p_transparent || supports_transparent_viewports);
	}

	bool supports_size(Size2i p_render, Size2i p_target) const {
		return supported && p_render.x >= minimum_render_size.x && p_render.y >= minimum_render_size.y &&
				p_target.x >= p_render.x && p_target.y >= p_render.y && p_target.x <= maximum_texture_size && p_target.y <= maximum_texture_size;
	}
};

inline Vector2 jitter_pixels_to_ndc(Vector2 p_jitter, Size2i p_render_size) {
	return p_render_size.x > 0 && p_render_size.y > 0 ? p_jitter * 2.0f / Vector2(p_render_size.x, p_render_size.y) : Vector2();
}

struct TemporalUpscalerParameters {
	RID color;
	RID depth;
	RID velocity;
	RID multisampled_depth; // Optional matching MSAA pair for nearest-depth velocity resolve.
	RID multisampled_velocity;
	RID reactive;
	RID transparency_and_composition;
	RID exposure; // Optional exposure multiplier (1x1).
	RID average_luminance; // Optional engine luminance (1x1), used when exposure is absent.
	float auto_exposure_scale = 1.0f;
	RID opaque_color; // Optional pre-transparency color for generating a reactive mask.
	RID output;
	Size2i internal_size;
	Projection reprojection; // Unjittered current to previous clip space, with Z in [-1, 1].
	Vector2 jitter_pixels; // Pixel offset, positive X right and Y down.
	float z_near = 0.0f;
	float z_far = 0.0f;
	float vertical_fov_radians = 0.0f;
	float delta_time_seconds = 0.0f;
	float pre_exposure = 1.0f;
	float sharpness = 0.0f;
	bool reset_accumulation = false;
	// The input velocity is unjittered previous UV minus current UV. Resolve
	// render samples before dispatch. Enable this for inputs with (-1, -1) holes.
	bool reconstruct_missing_velocity = false;
};

// Track successfully recorded frames independently for each viewport and eye.
struct TemporalUpscalerFrameKey {
	RID camera;
	RID scenario;
	Rect2i region;
	Size2i render_size;
	Size2i target_size;
	uint64_t frame = 0;
	uint64_t backend = 0;
	uint64_t camera_cut_version = 0;
	uint32_t eye = 0;
	uint32_t view_count = 1;
};

class TemporalUpscalerHistory {
	TemporalUpscalerFrameKey previous;
	bool valid = false;

public:
	bool needs_reset(const TemporalUpscalerFrameKey &p_frame, bool p_camera_cut = false) const {
		return !valid || p_camera_cut || p_frame.frame <= previous.frame || p_frame.frame - previous.frame != 1 ||
				p_frame.camera != previous.camera || p_frame.scenario != previous.scenario || p_frame.region != previous.region ||
				p_frame.render_size != previous.render_size || p_frame.target_size != previous.target_size || p_frame.eye != previous.eye ||
				p_frame.view_count != previous.view_count || p_frame.backend != previous.backend || p_frame.camera_cut_version != previous.camera_cut_version;
	}

	void commit(const TemporalUpscalerFrameKey &p_frame) {
		previous = p_frame;
		valid = true;
	}

	void invalidate() { valid = false; }
};

// Each context owns the temporal history of one eye for one viewport.
class TemporalUpscalerContext {
public:
	virtual ~TemporalUpscalerContext() = default;
	virtual Error upscale(const TemporalUpscalerParameters &p_params) = 0;
	virtual String get_active_backend_name() const { return String(); }
};

class TemporalUpscaler {
public:
	virtual ~TemporalUpscaler() = default;
	virtual TemporalUpscalerCapabilities get_capabilities() const = 0;
	virtual int get_jitter_phase_count(int p_render_width, int p_target_width) const = 0;
	virtual Vector2 get_jitter_offset(uint64_t p_frame, int p_phase_count) const = 0;
	virtual float get_mipmap_bias(int p_render_width, int p_target_width) const = 0;
	virtual TemporalUpscalerContext *create_context(Size2i p_internal_size, Size2i p_target_size) = 0;
	virtual void destroy_context(TemporalUpscalerContext *p_context) = 0;
};

// A renderer opts in by providing an upscaler. Its capabilities then gate viewport use.
inline TemporalUpscalerCapabilities get_temporal_upscaler_viewport_capabilities(const TemporalUpscaler *p_upscaler, bool p_transparent) {
	if (p_upscaler) {
		const auto capabilities = p_upscaler->get_capabilities();
		if (capabilities.supports_viewport(p_transparent)) {
			return capabilities;
		}
	}
	return {};
}

} // namespace RendererRD
