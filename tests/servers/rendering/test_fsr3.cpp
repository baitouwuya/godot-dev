/**************************************************************************/
/*  test_fsr3.cpp                                                          */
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

#include "thirdparty/amd-fsr3/ffx_fsr3upscaler_constants.h"

#include "core/config/project_settings.h"
#include "scene/main/viewport.h"
#include "servers/rendering/renderer_rd/effects/fsr3.h"
#include "servers/rendering/renderer_rd/effects/fsr3_ffx_api.h"
#include "servers/rendering/renderer_rd/effects/fsr3_frame.h"
#include "tests/test_macros.h"

#include <cstddef>
#include <type_traits>

TEST_FORCE_LINK(test_fsr3)

#ifdef FSR3_FFX_API_ENABLED
namespace RendererRD {
bool fsr3_ffx_api_can_load_for_tests(const wchar_t *p_name);
}
#endif

namespace TestFSR3 {

using namespace RendererRD;

TEST_CASE("[FSR3] Public viewport enum and mode routing preserve existing values") {
	static_assert(int(Viewport::SCALING_3D_MODE_FSR3) == int(RSE::VIEWPORT_SCALING_3D_MODE_FSR3));
	static_assert(int(Viewport::SCALING_3D_MODE_MAX) == int(RSE::VIEWPORT_SCALING_3D_MODE_MAX));
	CHECK(int(Viewport::SCALING_3D_MODE_BILINEAR) == 0);
	CHECK(int(Viewport::SCALING_3D_MODE_FSR) == 1);
	CHECK(int(Viewport::SCALING_3D_MODE_FSR2) == 2);
	CHECK(int(Viewport::SCALING_3D_MODE_METALFX_SPATIAL) == 3);
	CHECK(int(Viewport::SCALING_3D_MODE_METALFX_TEMPORAL) == 4);
	CHECK(int(Viewport::SCALING_3D_MODE_NEAREST) == 5);
	CHECK(int(Viewport::SCALING_3D_MODE_FSR3) == 6);
	CHECK(int(Viewport::SCALING_3D_MODE_MAX) == 7);
	CHECK(int(RSE::VIEWPORT_SCALING_3D_MODE_OFF) == 255);
	for (int i = 0; i < RSE::VIEWPORT_SCALING_3D_MODE_MAX; i++) {
		const auto mode = RSE::ViewportScaling3DMode(i);
		const bool temporal = i == 2 || i == 4 || i == 6;
		CHECK(RSE::scaling_3d_mode_type(mode) == (temporal ? RSE::VIEWPORT_SCALING_3D_TYPE_TEMPORAL : RSE::VIEWPORT_SCALING_3D_TYPE_SPATIAL));
		CHECK(RSE::scaling_3d_mode_uses_temporal_upscaler(mode) == (i == 6));
	}
	CHECK(RSE::scaling_3d_mode_type(RSE::VIEWPORT_SCALING_3D_MODE_OFF) == RSE::VIEWPORT_SCALING_3D_TYPE_NONE);
}

TEST_CASE("[FSR3] Viewport capabilities gate fallback and native-resolution use") {
	const TemporalUpscalerCapabilities unavailable;
	CHECK_FALSE(unavailable.supports_viewport(false));
	CHECK_FALSE(unavailable.supports_size(Size2i(640, 360), Size2i(1280, 720)));
	const TemporalUpscalerCapabilities capabilities = { true, Size2i(2, 2), 4096 };
	CHECK(capabilities.supports_viewport(false));
	CHECK_FALSE(capabilities.supports_viewport(true));
	CHECK_FALSE(capabilities.supports_orthographic_cameras);
	CHECK(capabilities.supports_size(Size2i(640, 360), Size2i(1280, 720)));
	CHECK(capabilities.supports_size(Size2i(1280, 720), Size2i(1280, 720)));
	CHECK_FALSE(capabilities.supports_size(Size2i(1, 360), Size2i(1280, 720)));
	CHECK_FALSE(capabilities.supports_size(Size2i(640, 1), Size2i(1280, 720)));
	CHECK_FALSE(capabilities.supports_size(Size2i(1281, 720), Size2i(1280, 720)));
	CHECK_FALSE(capabilities.supports_size(Size2i(1280, 721), Size2i(1280, 720)));
	CHECK_FALSE(capabilities.supports_size(Size2i(1280, 720), Size2i(4097, 720)));
}

TEST_CASE("[FSR3] Viewport admission follows the scene provider and its capabilities") {
	struct TestProvider final : TemporalUpscaler {
		TemporalUpscalerCapabilities capabilities = { true, Size2i(2, 2), 4096 };
		TemporalUpscalerCapabilities get_capabilities() const override { return capabilities; }
		int get_jitter_phase_count(int, int) const override { return 0; }
		Vector2 get_jitter_offset(uint64_t, int) const override { return {}; }
		float get_mipmap_bias(int, int) const override { return 0.0f; }
		TemporalUpscalerContext *create_context(Size2i, Size2i) override { return nullptr; }
		void destroy_context(TemporalUpscalerContext *) override {}
	} provider;

	CHECK_FALSE(get_temporal_upscaler_viewport_capabilities(nullptr, false).supported);
	CHECK(get_temporal_upscaler_viewport_capabilities(&provider, false).supports_size(Size2i(640, 360), Size2i(1280, 720)));
	CHECK_FALSE(get_temporal_upscaler_viewport_capabilities(&provider, true).supported);
	provider.capabilities.supports_transparent_viewports = true;
	CHECK(get_temporal_upscaler_viewport_capabilities(&provider, true).supported);
	provider.capabilities.supported = false;
	CHECK_FALSE(get_temporal_upscaler_viewport_capabilities(&provider, false).supported);
}

TEST_CASE("[FSR3] AMD jitter phase count and Halton indices") {
	CHECK(FSR3Frame::jitter_phase_count(1920, 1920) == 8);
	CHECK(FSR3Frame::jitter_phase_count(1280, 1920) == 18);
	CHECK(FSR3Frame::jitter_phase_count(960, 1920) == 32);
	CHECK(FSR3Frame::jitter_phase_count(853, 1280) == 18);
	CHECK(FSR3Frame::jitter_phase_count(0, 1920) == 0);
	CHECK(FSR3Frame::jitter_phase_count(960, -1) == 0);
	CHECK(FSR3Frame::jitter_phase_count(1, INT32_MAX) == INT32_MAX);

	const Vector2 first = FSR3Frame::jitter_offset(0, 8);
	const Vector2 second = FSR3Frame::jitter_offset(1, 8);
	const Vector2 third = FSR3Frame::jitter_offset(2, 8);
	CHECK(first.x == 0.0f);
	CHECK(first.y == doctest::Approx(-1.0 / 6.0));
	CHECK(second.x == -0.25f);
	CHECK(second.y == doctest::Approx(1.0 / 6.0));
	CHECK(third.x == 0.25f);
	CHECK(third.y == doctest::Approx(-7.0 / 18.0));
	CHECK((FSR3Frame::jitter_offset(8, 8) == first));
	CHECK((FSR3Frame::jitter_offset(UINT64_MAX, 8) == FSR3Frame::jitter_offset(7, 8)));
	CHECK((FSR3Frame::jitter_offset(123, 0) == Vector2()));
	for (int frame = 0; frame < 32; ++frame) {
		const Vector2 offset = FSR3Frame::jitter_offset(frame, 32);
		CHECK(offset.x >= -0.5f);
		CHECK(offset.x < 0.5f);
		CHECK(offset.y >= -0.5f);
		CHECK(offset.y < 0.5f);
	}
}

TEST_CASE("[FSR3] Projection jitter, motion-vector scale and mip bias") {
	const Size2i render_size(960, 540);
	const Vector2 jitter(-0.25f, 0.375f);
	const Vector2 ndc = FSR3Frame::pixels_to_ndc(jitter, render_size);
	CHECK(ndc.x == doctest::Approx(-0.5 / 960.0));
	CHECK(ndc.y == doctest::Approx(0.75 / 540.0));
	const Vector2 pixels = FSR3Frame::ndc_to_pixels(ndc, render_size);
	CHECK(pixels.x == doctest::Approx(jitter.x));
	CHECK(pixels.y == doctest::Approx(jitter.y));
	CHECK((FSR3Frame::pixels_to_ndc(jitter, Size2i()) == Vector2()));
	const Vector2 previous_minus_current(-0.25f, 0.5f);
	const Vector2 motion = previous_minus_current * FSR3Frame::motion_vector_scale(render_size);
	CHECK(motion.x == -240.0f);
	CHECK(motion.y == 270.0f);
	CHECK(FSR3Frame::mipmap_bias(1920, 1920) == -1.0f);
	CHECK(FSR3Frame::mipmap_bias(960, 1920) == -2.0f);
	CHECK(FSR3Frame::mipmap_bias(1280, 1920) == doctest::Approx(-1.5849625));
	CHECK(FSR3Frame::mipmap_bias(0, 1920) == 0.0f);
}

TEST_CASE("[FSR3] Temporal history invalidation is per context") {
	TemporalUpscalerFrameKey key;
	key.camera = RID::from_uint64(1);
	key.scenario = RID::from_uint64(2);
	key.render_size = Size2i(640, 360);
	key.target_size = Size2i(1280, 720);
	key.region = Rect2i(Point2i(), key.render_size);
	key.frame = 100;
	key.view_count = 2;
	TemporalUpscalerHistory left;
	TemporalUpscalerHistory right;
	CHECK(left.needs_reset(key));
	left.commit(key);
	CHECK(left.needs_reset(key));
	++key.frame;
	CHECK_FALSE(left.needs_reset(key));
	CHECK(left.needs_reset(key, true));
	CHECK(right.needs_reset(key));

	TemporalUpscalerFrameKey changed = key;
	SUBCASE("Same-camera cut was requested") {
		changed.camera_cut_version++;
	}
	SUBCASE("Camera changed") {
		changed.camera = RID::from_uint64(3);
	}
	SUBCASE("Scenario changed") {
		changed.scenario = RID::from_uint64(4);
	}
	SUBCASE("Frame skipped") {
		++changed.frame;
	}
	SUBCASE("Frame moved backwards") {
		changed.frame -= 2;
	}
	SUBCASE("Region changed") {
		changed.region.position.x++;
	}
	SUBCASE("Render size changed") {
		changed.render_size.x++;
	}
	SUBCASE("Target size changed") {
		changed.target_size.x++;
	}
	SUBCASE("View count changed") {
		changed.view_count++;
	}
	SUBCASE("Eye changed") {
		changed.eye++;
	}
	SUBCASE("Provider changed") {
		changed.backend++;
	}
	CHECK(left.needs_reset(changed));
	CHECK_FALSE(left.needs_reset(key)); // A rejected frame never advances history.
	left.invalidate();
	CHECK(left.needs_reset(key));
	left.commit(key);
	++key.frame;
	CHECK_FALSE(left.needs_reset(key));
}

TEST_CASE("[FSR3] SDK constant buffer ABI matches GLSL std140 offsets") {
	CHECK(sizeof(Fsr3UpscalerConstants) == 148);
	CHECK(offsetof(Fsr3UpscalerConstants, deviceToViewDepth) == 48);
	CHECK(offsetof(Fsr3UpscalerConstants, jitterOffset) == 64);
	CHECK(offsetof(Fsr3UpscalerConstants, motionVectorJitterCancellation) == 96);
	CHECK(offsetof(Fsr3UpscalerConstants, minDisocclusionAccumulation) == 144);
	CHECK(sizeof(Fsr3UpscalerSpdConstants) == 24);
	CHECK(offsetof(Fsr3UpscalerSpdConstants, workGroupOffset) == 8);
	CHECK(offsetof(Fsr3UpscalerSpdConstants, renderSize) == 16);
	CHECK(sizeof(FfxRcasConstants) == 16);
	CHECK(offsetof(FfxRcasConstants, rcasConfig) == 0);
	CHECK(sizeof(Fsr3UpscalerGenerateReactiveConstants) == 16);
	CHECK(offsetof(Fsr3UpscalerGenerateReactiveConstants, flags) == 12);
}

static_assert(std::has_virtual_destructor_v<TemporalUpscaler>);
static_assert(std::has_virtual_destructor_v<TemporalUpscalerContext>);

#ifdef FSR3_NATIVE_ENABLED
static_assert(std::is_base_of_v<TemporalUpscaler, FSR3Effect> && !std::is_abstract_v<FSR3Effect>);
static_assert(std::is_base_of_v<TemporalUpscalerContext, FSR3Context> && !std::is_abstract_v<FSR3Context>);
#endif

#if defined(RD_ENABLED) && defined(MACOS_ENABLED) && defined(METAL_ENABLED)
TEST_CASE("[FSR3] macOS Metal admits the native upscaler without the external provider") {
	CHECK(FSR3Effect::is_api_supported("Metal"));
	CHECK_FALSE(FSR3Effect::is_api_supported("WebGPU"));
#ifndef VULKAN_ENABLED
	CHECK_FALSE(ProjectSettings::get_singleton()->has_setting("rendering/scaling_3d/fsr3_use_ffx_api"));
#endif
}
#endif

TEST_CASE("[FSR3] Interface can dispatch and destroy independent eye contexts") {
	struct TestContext final : TemporalUpscalerContext {
		bool &destroyed;
		RID last_output;
		TestContext(bool &r_destroyed) : destroyed(r_destroyed) {}
		~TestContext() override { destroyed = true; }
		Error upscale(const TemporalUpscalerParameters &p_params) override {
			last_output = p_params.output;
			return last_output.is_valid() ? OK : ERR_INVALID_PARAMETER;
		}
	};
	struct TestBackend final : TemporalUpscaler {
		bool destroyed[2] = {};
		int contexts = 0;
		TemporalUpscalerCapabilities get_capabilities() const override { return { true, Size2i(2, 2) }; }
		int get_jitter_phase_count(int p_render, int p_target) const override { return FSR3Frame::jitter_phase_count(p_render, p_target); }
		Vector2 get_jitter_offset(uint64_t p_frame, int p_count) const override { return FSR3Frame::jitter_offset(p_frame, p_count); }
		float get_mipmap_bias(int p_render, int p_target) const override { return FSR3Frame::mipmap_bias(p_render, p_target); }
		TemporalUpscalerContext *create_context(Size2i, Size2i) override { return new TestContext(destroyed[contexts++]); }
		void destroy_context(TemporalUpscalerContext *p_context) override { delete p_context; }
	} implementation;

	TemporalUpscaler &backend = implementation;
	CHECK(backend.get_capabilities().supported);
	CHECK(backend.get_jitter_phase_count(960, 1920) == 32);
	CHECK(backend.get_jitter_offset(0, 32).y == doctest::Approx(-1.0 / 6.0));
	CHECK(backend.get_mipmap_bias(960, 1920) == -2.0f);
	TemporalUpscalerContext *left = backend.create_context(Size2i(960, 540), Size2i(1920, 1080));
	TemporalUpscalerContext *right = backend.create_context(Size2i(960, 540), Size2i(1920, 1080));
	TemporalUpscalerParameters parameters;
	CHECK(right->upscale(parameters) == ERR_INVALID_PARAMETER);
	parameters.output = RID::from_uint64(7);
	CHECK(left->upscale(parameters) == OK);
	CHECK(static_cast<TestContext *>(left)->last_output.get_id() == 7);
	CHECK(static_cast<TestContext *>(right)->last_output.is_null());
	backend.destroy_context(left);
	CHECK(implementation.destroyed[0]);
	CHECK_FALSE(implementation.destroyed[1]);
	backend.destroy_context(right);
	CHECK(implementation.destroyed[1]);
}

#if defined(RD_ENABLED) && !defined(WEB_ENABLED) && (defined(VULKAN_ENABLED) || defined(D3D12_ENABLED))
TEST_CASE("[FSR3] ffx_api project setting defaults on and accepts overrides") {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	const StringName name = "rendering/scaling_3d/fsr3_use_ffx_api";
	REQUIRE(settings->has_setting(name));
	CHECK(settings->property_get_revert(name) == Variant(true));
	const Variant previous = settings->get_setting(name);
	settings->set_setting(name, false);
	CHECK(settings->get_setting_with_override(name) == Variant(false));
	settings->set_setting(name, true);
	CHECK(settings->get_setting_with_override(name) == Variant(true));
	settings->set_setting(name, previous);
}
#endif

TEST_CASE("[FSR3] ffx_api orders compatible versions independently of provider IDs") {
	const uint64_t native_effect = uint64_t(0xf5a5ca1e) << 32;
	const uint64_t v314 = native_effect | (3 << 22) | (1 << 12) | 4;
	const uint64_t v316 = native_effect | (3 << 22) | (1 << 12) | 6;
	const uint64_t v4 = ((native_effect >> 1) & 0xffffffff00000000ULL) | (4 << 22);
	const uint64_t driver_bit = 0x80000000u;
	CHECK(FSR3ProviderPolicy::is_compatible(v314));
	CHECK(FSR3ProviderPolicy::is_compatible(v4 | driver_bit));
	CHECK(FSR3ProviderPolicy::prefer(v4 | driver_bit, v316));
	CHECK(FSR3ProviderPolicy::prefer(v316, v314 | driver_bit));
	CHECK(FSR3ProviderPolicy::prefer(v316, v316 | driver_bit));
	CHECK_FALSE(FSR3ProviderPolicy::prefer(v316 | driver_bit, v316));
	CHECK_FALSE(FSR3ProviderPolicy::is_compatible(0));
	CHECK_FALSE(FSR3ProviderPolicy::is_compatible(v314 - 1));
	CHECK_FALSE(FSR3ProviderPolicy::is_compatible(4 << 22));
	CHECK_FALSE(FSR3ProviderPolicy::is_compatible(native_effect | (127 << 22)));
	CHECK_FALSE(FSR3ProviderPolicy::can_use_on_vulkan(v316, true, true));
	CHECK_FALSE(FSR3ProviderPolicy::can_use_on_vulkan(v4, true, false));
	CHECK_FALSE(FSR3ProviderPolicy::can_use_on_vulkan(v4, false, true));
	CHECK(FSR3ProviderPolicy::can_use_on_vulkan(v4, true, true));
}

TEST_CASE("[FSR3] Provider failure discards external history and dispatches Native RD that frame") {
	bool external = false;
	bool reset = false;
	Error external_result = OK;
	SUBCASE("Provider is missing or disabled") {}
	SUBCASE("Explicit camera cut with no external provider") {
		reset = true;
	}
	SUBCASE("External provider succeeds") {
		external = true;
	}
	SUBCASE("External provider rejects dispatch") {
		external = true;
		external_result = FAILED;
	}
	int external_calls = 0;
	int native_calls = 0;
	bool retired = false;
	const Error result = FSR3ProviderPolicy::dispatch(external, reset, [&](bool p_reset) {
				CHECK(p_reset == reset);
				external_calls++;
				return external_result; }, [&]() { retired = true; }, [&](bool p_reset) {
				CHECK(p_reset == (reset || external));
				CHECK(retired == external);
				native_calls++;
				return OK; });
	CHECK(result == OK);
	CHECK(external_calls == int(external));
	CHECK(native_calls == int(!external || external_result != OK));
	CHECK(retired == (external && external_result != OK));
}

#ifdef FSR3_FFX_API_ENABLED
TEST_CASE("[FSR3] Missing DLL and system DLL without AMD exports are rejected") {
	CHECK_FALSE(fsr3_ffx_api_can_load_for_tests(L"godot_test_no_fidelityfx_runtime_a75c55.dll"));
	CHECK_FALSE(fsr3_ffx_api_can_load_for_tests(L"kernel32.dll"));
}
#endif

} // namespace TestFSR3
