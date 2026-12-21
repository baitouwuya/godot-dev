/**************************************************************************/
/*  metal_acceleration_structure.h                                        */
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

#include "core/templates/local_vector.h"

#include <Metal/Metal.hpp>

struct MDAccelerationStructure {
	NS::SharedPtr<MTL::AccelerationStructure> structure;
	NS::SharedPtr<MTL::AccelerationStructureDescriptor> descriptor;
	uint32_t scratch_size = 0;

	// Only accessed during serial graph encoding. The TLAS descriptor retains
	// these BLASes; the command buffer retains each bound snapshot across rebuilds.
	LocalVector<MTL::Resource *> bottom_levels;

	template <typename Encoder, typename... Args>
	void use_bottom_levels(Encoder *p_encoder, Args... p_args) const {
		if (!bottom_levels.is_empty()) {
			p_encoder->useResources(bottom_levels.ptr(), bottom_levels.size(), MTL::ResourceUsageRead, p_args...);
		}
	}
};

// RD suballocates instance buffers by record size. Every start offset must be
// 64-byte aligned. Metal only reads the native prefix; the CPU resolves the
// trailing BLAS reference to a per-build accelerationStructureIndex.
struct alignas(64) MDAccelerationStructureInstance {
	MTL::AccelerationStructureUserIDInstanceDescriptor descriptor;
	MTL::AccelerationStructure *blas = nullptr;
};
