/**************************************************************************/
/*  test_metal_fx.cpp                                                     */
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

#include "core/config/project_settings.h"
#include "core/object/class_db.h"
#include "scene/main/viewport.h"
#include "tests/test_macros.h"

#ifdef RD_ENABLED
#include "servers/rendering/rendering_device.h"
#endif
#if defined(MACOS_ENABLED) && defined(METAL_ENABLED)
#include "drivers/metal/metal_frame_presenter.h"
#include "servers/rendering/renderer_rd/effects/metal_fx_frame_interpolation.h"
#endif

TEST_FORCE_LINK(test_metal_fx)

namespace TestMetalFX {

#ifdef RD_ENABLED
TEST_CASE("[MetalFX] Frame interpolation and reactive mask have distinct RD feature bindings") {
	CHECK(ClassDB::get_integer_constant("RenderingDevice", "SUPPORTS_METALFX_FRAME_INTERPOLATION") == RD::SUPPORTS_METALFX_FRAME_INTERPOLATION);
	CHECK(ClassDB::get_integer_constant("RenderingDevice", "SUPPORTS_METALFX_TEMPORAL_REACTIVE") == RD::SUPPORTS_METALFX_TEMPORAL_REACTIVE);
	CHECK(RD::SUPPORTS_METALFX_FRAME_INTERPOLATION != RD::SUPPORTS_METALFX_TEMPORAL_REACTIVE);
}
#endif

#ifndef _3D_DISABLED
TEST_CASE("[SceneTree][MetalFX] Frame interpolation is opt-in per viewport") {
	const StringName setting = "rendering/scaling_3d/metal_fx_frame_interpolation_enabled";
	ProjectSettings *settings = ProjectSettings::get_singleton();
	REQUIRE(settings->has_setting(setting));
	CHECK(settings->property_get_revert(setting) == Variant(false));

	SubViewport *viewport = memnew(SubViewport);
	CHECK_FALSE(viewport->is_metal_fx_frame_interpolation_enabled());
	viewport->set_metal_fx_frame_interpolation_enabled(true);
	CHECK(viewport->is_metal_fx_frame_interpolation_enabled());
	viewport->set_metal_fx_frame_interpolation_enabled(false);
	CHECK_FALSE(viewport->is_metal_fx_frame_interpolation_enabled());
	memdelete(viewport);
}
#endif

#if defined(MACOS_ENABLED) && defined(METAL_ENABLED)
TEST_CASE("[MetalFX] Pair pacing splits the real frame period and FPS cap") {
	for (double fps : { 30.0, 60.0, 120.0 }) {
		CHECK(MetalFramePresenter::minimum_duration(1.0 / fps, true, 0.0) == doctest::Approx(0.5 / fps));
	}
	CHECK(MetalFramePresenter::minimum_duration(1.0 / 120.0, true, 1.0 / 30.0) == doctest::Approx(1.0 / 60.0));
	CHECK(MetalFramePresenter::minimum_duration(1.0 / 30.0, false, 1.0 / 60.0) == 0.0);
	CHECK(MetalFramePresenter::minimum_duration(2.0, true, 0.0) == doctest::Approx(1.0 / 30.0));
	for (double invalid : { 0.0, -1.0, Math::INF, Math::NaN }) {
		CHECK(MetalFramePresenter::minimum_duration(invalid, true, 0.0) == 0.0);
	}
}

TEST_CASE("[MetalFX] Reset and the next encode do not generate frames") {
	RendererRD::MFXFrameInterpolatorContext::Warmup warmup;
	for (int cycle = 0; cycle < 2; cycle++) {
		CHECK(warmup.needs_reset());
		CHECK_FALSE(warmup.advance());
		CHECK_FALSE(warmup.needs_reset());
		CHECK_FALSE(warmup.advance());
		CHECK(warmup.advance());
		CHECK(warmup.advance());
		warmup = {};
	}
}
#endif

} // namespace TestMetalFX
