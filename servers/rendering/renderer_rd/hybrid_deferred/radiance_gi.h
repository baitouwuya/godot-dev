/**************************************************************************/
/*  radiance_gi.h                                                         */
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
#include "servers/rendering/rendering_device.h"

class RenderDataRD;

namespace RendererRD {

class HybridBuffers;
class RadianceCache;

// Owns immutable shader variants and pipelines. Viewport resources belong to HybridBuffers.
class RadianceGI {
	struct Kernels;
	Kernels *kernels = nullptr;

public:
	static Projection get_view_projection(const Projection &p_projection, const Transform3D &p_camera,
			const Vector3 &p_world_origin = Vector3()) {
		// Subtract origins before uploading floats; history compares millimetre-scale gaps.
		const Transform3D relative_camera(p_camera.basis, p_camera.origin - p_world_origin);
		return p_projection * Projection(relative_camera.affine_inverse());
	}

	static bool is_enabled();
	static int quality();
	static bool is_half_resolution();
	static float max_trace_distance();
	static float indirect_energy();
	static float bounce_intensity();
	void init(bool p_sky_array);
	void free();
	bool render(HybridBuffers &p_buffers, const RenderDataRD &p_data, uint32_t p_eye, RID p_depth, RID p_normal_roughness);
	bool capture(HybridBuffers &p_buffers, uint32_t p_eye, uint32_t p_sample);
};

} // namespace RendererRD
