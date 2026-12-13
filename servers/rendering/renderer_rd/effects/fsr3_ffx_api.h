/**************************************************************************/
/*  fsr3_ffx_api.h                                                        */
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

#include "core/error/error_list.h"
#include "core/typedefs.h"

namespace RendererRD {

namespace FSR3ProviderPolicy {

// v2.4.0 ffx_provider.h: the low 31 bits are the SDK version, bit 31 marks
// driver providers, and the high 32 bits identify the effect. Never sort by
// provider ID or parse the display name as a version number.
constexpr uint32_t version(uint64_t p_id) {
	return uint32_t(p_id) & 0x7fffffffu;
}
constexpr bool is_compatible(uint64_t p_id) {
	const uint32_t v = version(p_id);
	return (p_id >> 32) != 0 && ((v >= ((3u << 22) | (1u << 12) | 4u) && (v >> 22) == 3) || (v >> 22) == 4);
}
constexpr bool can_use_on_vulkan(uint64_t p_id, bool p_linear_derivative_groups, bool p_cooperative_matrix) {
	const uint32_t v = version(p_id);
	// The signed 3.1.6 Vulkan provider binds R16F/RG16F internal resources to
	// R32F/RG32F storage declarations on its FP32 path, even on successful dispatch.
	return is_compatible(p_id) && p_linear_derivative_groups && v != ((3u << 22) | (1u << 12) | 6u) &&
			((v >> 22) < 4 || p_cooperative_matrix);
}
constexpr bool prefer(uint64_t p_a, uint64_t p_b) {
	return version(p_a) != version(p_b) ? version(p_a) > version(p_b) : (p_a & 0x80000000u) < (p_b & 0x80000000u);
}

// A failed isolated dispatch did not write the graph output. Retire the failed
// context before recording Native RD on the same frame with fresh history.
template <typename External, typename Retire, typename Native>
inline Error dispatch(bool p_external, bool p_reset, External p_run_external, Retire p_retire_external, Native p_run_native) {
	if (p_external) {
		if (p_run_external(p_reset) == OK) {
			return OK;
		}
		p_retire_external();
		p_reset = true;
	}
	return p_run_native(p_reset);
}

} // namespace FSR3ProviderPolicy

} // namespace RendererRD

#if defined(WINDOWS_ENABLED) && (defined(_M_X64) || defined(__x86_64__)) && defined(RD_ENABLED) && (defined(VULKAN_ENABLED) || defined(D3D12_ENABLED))
#define FSR3_FFX_API_ENABLED

#include "temporal_upscaler.h"

#include "core/object/ref_counted.h"

namespace RendererRD {

class FFXApiProvider : public RefCounted {
	struct State;
	State *state = nullptr;

public:
	~FFXApiProvider() override;
	static Ref<FFXApiProvider> create(Size2i p_render_size, Size2i p_target_size);
	Error upscale(const TemporalUpscalerParameters &p_prepared);
	String get_name() const;
};

} // namespace RendererRD
#endif // FSR3_FFX_API_ENABLED
