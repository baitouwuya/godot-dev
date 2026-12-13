/**************************************************************************/
/*  fsr3_frame.h                                                          */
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

#include "core/math/math_funcs.h"

namespace RendererRD::FSR3Frame {

inline int jitter_phase_count(int p_render_width, int p_target_width) {
	if (p_render_width <= 0 || p_target_width <= 0) {
		return 0;
	}
	const float ratio = float(p_target_width) / float(p_render_width);
	const float count = 8.0f * Math::pow(ratio, 2.0f);
	return count >= float(INT32_MAX) ? INT32_MAX : int(count);
}

template <uint32_t Base>
inline float halton(uint32_t p_index) {
	static_assert(Base >= 2);
	float result = 0.0f;
	float factor = 1.0f;
	for (uint32_t i = p_index; i > 0; i /= Base) {
		factor /= Base;
		result += factor * (i % Base);
	}
	return result;
}

inline Vector2 jitter_offset(uint64_t p_frame, int p_phase_count) {
	if (p_phase_count <= 0) {
		return Vector2();
	}
	const uint32_t index = uint32_t(p_frame % uint64_t(p_phase_count)) + 1;
	return Vector2(halton<2>(index) - 0.5f, halton<3>(index) - 0.5f);
}

inline Vector2 motion_vector_scale(Size2i p_render_size) {
	return Vector2(p_render_size.x, p_render_size.y);
}

inline Vector2 pixels_to_ndc(Vector2 p_jitter, Size2i p_render_size) {
	return jitter_pixels_to_ndc(p_jitter, p_render_size);
}

inline Vector2 ndc_to_pixels(Vector2 p_jitter, Size2i p_render_size) {
	return p_jitter * motion_vector_scale(p_render_size) * 0.5f;
}

inline float mipmap_bias(int p_render_width, int p_target_width) {
	return p_render_width > 0 && p_target_width > 0 ? Math::log2(float(p_render_width) / float(p_target_width)) - 1.0f : 0.0f;
}

} // namespace RendererRD::FSR3Frame
