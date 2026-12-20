/**************************************************************************/
/*  metal_frame_presenter.cpp                                             */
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

#include "metal_frame_presenter.h"

#include "core/math/math_funcs.h"
#include "drivers/metal/metal_objects_shared.h"

static constexpr char COPY_SHADER[] = R"(
#include <metal_stdlib>
using namespace metal;

vertex float4 copy_vertex(uint id [[vertex_id]]) {
	float2 p[] = { float2(-1, -1), float2(3, -1), float2(-1, 3) };
	return float4(p[id], 0, 1);
}

fragment float4 copy_fragment(float4 position [[position]], texture2d<float, access::read> color [[texture(0)]]) {
	return color.read(uint2(position.xy));
}
)";

MTL::RenderPipelineState *MetalFramePresenter::_get_pipeline(MTL::Device *p_device, MTL::PixelFormat p_format) {
	if (const auto *cached = pipelines.getptr(p_format)) {
		return cached->get();
	}

	NS::Error *error = nullptr;
	if (!library) {
		library = NS::TransferPtr(p_device->newLibrary(NS::String::string(COPY_SHADER, NS::UTF8StringEncoding), nullptr, &error));
		ERR_FAIL_COND_V_MSG(!library, nullptr, error->localizedDescription()->utf8String());
	}
	auto vertex = NS::TransferPtr(library->newFunction(MTLSTR("copy_vertex")));
	auto fragment = NS::TransferPtr(library->newFunction(MTLSTR("copy_fragment")));
	auto descriptor = NS::TransferPtr(MTL::RenderPipelineDescriptor::alloc()->init());
	descriptor->setVertexFunction(vertex.get());
	descriptor->setFragmentFunction(fragment.get());
	descriptor->colorAttachments()->object(0)->setPixelFormat(p_format);
	auto state = NS::TransferPtr(p_device->newRenderPipelineState(descriptor.get(), &error));
	ERR_FAIL_COND_V_MSG(!state, nullptr, error->localizedDescription()->utf8String());
	pipelines.insert(p_format, state);
	return state.get();
}

double MetalFramePresenter::minimum_duration(double p_frame_interval_sec, bool p_vsync, double p_present_minimum_duration) {
	if (!p_vsync) {
		return 0.0;
	}
	// max_fps limits real frames. Split its period across both flips, and don't
	// propagate a long pause (e.g. a resize) into the next display interval.
	const double half_interval = Math::is_finite(p_frame_interval_sec) ? CLAMP(p_frame_interval_sec * 0.5, 0.0, 1.0 / 30.0) : 0.0;
	return MAX(half_interval, p_present_minimum_duration * 0.5);
}

void MetalFramePresenter::present(MTL::CommandQueue *p_queue, const Pair &p_pair, MTL::SharedEvent *p_event, uint64_t &r_value, MDLevelFences *p_level_fences) {
	MTL::RenderPipelineState *pipeline = _get_pipeline(p_queue->device(), p_pair.interpolated->pixelFormat());
	if (!pipeline) {
		return;
	}

	// The first drawable must be committed and its autorelease pool drained
	// before nextDrawable can make progress on a two-drawable layer.
	for (MTL::Texture *source : { p_pair.interpolated.get(), p_pair.real.get() }) {
		auto pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		CA::MetalDrawable *drawable = p_pair.layer->nextDrawable();
		if (!drawable) {
			continue;
		}
		MTL::Texture *target = drawable->texture();
		if (target->width() != source->width() || target->height() != source->height() || target->pixelFormat() != source->pixelFormat()) {
			return; // The layer changed since composition.
		}

		// commandBuffer retains directly bound textures through GPU completion.
		MTL::CommandBuffer *cb = p_queue->commandBuffer();
		ERR_FAIL_NULL(cb);
		cb->encodeWait(p_event, r_value);
		MTL::RenderPassDescriptor *pass = MTL::RenderPassDescriptor::renderPassDescriptor();
		MTL::RenderPassColorAttachmentDescriptor *attachment = pass->colorAttachments()->object(0);
		attachment->setTexture(target);
		attachment->setLoadAction(MTL::LoadActionDontCare);
		attachment->setStoreAction(MTL::StoreActionStore);
		MTL::RenderCommandEncoder *encoder = cb->renderCommandEncoder(pass);
		ERR_FAIL_NULL(encoder);
		encoder->setRenderPipelineState(pipeline);
		encoder->setFragmentTexture(source, 0);
		encoder->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger(0), NS::UInteger(3));
		if (p_level_fences) {
			// The next RD frame can start before this frame's CPU fence is waited.
			encoder->updateFence(p_level_fences->to_update(), MTL::RenderStageFragment);
		}
		encoder->endEncoding();
		cb->encodeSignalEvent(p_event, ++r_value);
		// afterMinimumDuration holds the *previous* drawable, including the
		// interpolated drawable when scheduling the real image.
		if (p_pair.minimum_duration > 0.0) {
			cb->presentDrawableAfterMinimumDuration(drawable, p_pair.minimum_duration);
		} else {
			cb->presentDrawable(drawable);
		}
		cb->commit();
	}
}
