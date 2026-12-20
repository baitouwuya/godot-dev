/**************************************************************************/
/*  metal_fx.cpp                                                          */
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

#ifdef METAL_ENABLED

#include "metal_fx.h"

#include "metal_fx_callback.h"
#ifdef MACOS_ENABLED
#include "temporal_input_preparation.h"
#endif

#include "drivers/metal/pixel_formats.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_buffers_rd.h"

using namespace RendererRD;

#pragma mark - Spatial Scaler

MFXSpatialContext::~MFXSpatialContext() {
	if (scaler) {
		scaler->release();
	}
}

void MFXSpatialEffect::ensure_context(Ref<RenderSceneBuffersRD> p_render_buffers) {
	p_render_buffers->ensure_mfx(this);
}

void MFXSpatialEffect::process(Ref<RenderSceneBuffersRD> p_render_buffers, RID p_src, RID p_dst) {
	MFXSpatialContext *ctx = p_render_buffers->get_mfx_spatial_context();
	ERR_FAIL_NULL(ctx);
	RD::CallbackResource resources[] = {
		{ .rid = p_src, .usage = RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE },
		{ .rid = p_dst, .usage = RD::CALLBACK_RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE },
	};
	const Error error = MetalFXCallback::enqueue(ctx->scaler, VectorView<RD::CallbackResource>(resources, 2), [src = MetalFXCallback::texture(p_src), dst = MetalFXCallback::texture(p_dst)](MTLFX::SpatialScaler *p_scaler) {
		p_scaler->setColorTexture(src);
		p_scaler->setOutputTexture(dst);
	});
	ERR_FAIL_COND(error != OK);
}

MFXSpatialContext *MFXSpatialEffect::create_context(CreateParams p_params) const {
	DEV_ASSERT(RD::get_singleton()->has_feature(RD::SUPPORTS_METALFX_SPATIAL));

	RenderingDeviceDriverMetal *rdd = (RenderingDeviceDriverMetal *)RD::get_singleton()->get_device_driver();
	PixelFormats &pf = rdd->get_pixel_formats();
	MTL::Device *dev = rdd->get_device();

	NS::SharedPtr<MTLFX::SpatialScalerDescriptor> desc = NS::TransferPtr(MTLFX::SpatialScalerDescriptor::alloc()->init());
	desc->setInputWidth((NS::UInteger)p_params.input_size.width);
	desc->setInputHeight((NS::UInteger)p_params.input_size.height);

	desc->setOutputWidth((NS::UInteger)p_params.output_size.width);
	desc->setOutputHeight((NS::UInteger)p_params.output_size.height);

	desc->setColorTextureFormat((MTL::PixelFormat)pf.getMTLPixelFormat(p_params.input_format));
	desc->setOutputTextureFormat((MTL::PixelFormat)pf.getMTLPixelFormat(p_params.output_format));
	desc->setColorProcessingMode(MTLFX::SpatialScalerColorProcessingModeLinear);

	MTLFX::SpatialScaler *scaler = desc->newSpatialScaler(dev);
	ERR_FAIL_NULL_V(scaler, nullptr);
	MFXSpatialContext *context = memnew(MFXSpatialContext);
	context->scaler = scaler;

	return context;
}

#ifdef METAL_MFXTEMPORAL_ENABLED

#pragma mark - Temporal Scaler

MTLFX::FrameInterpolatableScaler *MFXTemporalContext::get_frame_interpolatable_scaler() const {
	return scaler;
}

MFXTemporalContext::~MFXTemporalContext() {
	if (scaler) {
		scaler->release();
	}
	if (zero_mask.is_valid()) {
		RD::get_singleton()->free_rid(zero_mask);
	}
}

MFXTemporalContext *MFXTemporalEffect::create_context(CreateParams p_params) const {
	DEV_ASSERT(RD::get_singleton()->has_feature(RD::SUPPORTS_METALFX_TEMPORAL));

	RenderingDeviceDriverMetal *rdd = (RenderingDeviceDriverMetal *)RD::get_singleton()->get_device_driver();
	PixelFormats &pf = rdd->get_pixel_formats();
	MTL::Device *dev = rdd->get_device();

	NS::SharedPtr<MTLFX::TemporalScalerDescriptor> desc = NS::TransferPtr(MTLFX::TemporalScalerDescriptor::alloc()->init());
	desc->setInputWidth((NS::UInteger)p_params.input_size.width);
	desc->setInputHeight((NS::UInteger)p_params.input_size.height);

	desc->setOutputWidth((NS::UInteger)p_params.output_size.width);
	desc->setOutputHeight((NS::UInteger)p_params.output_size.height);

	desc->setColorTextureFormat((MTL::PixelFormat)pf.getMTLPixelFormat(p_params.input_format));
	desc->setDepthTextureFormat((MTL::PixelFormat)pf.getMTLPixelFormat(p_params.depth_format));
	desc->setMotionTextureFormat((MTL::PixelFormat)pf.getMTLPixelFormat(p_params.motion_format));
	desc->setAutoExposureEnabled(true);
	const bool reactive_enabled = rdd->has_feature(RD::SUPPORTS_METALFX_TEMPORAL_REACTIVE);
	if (reactive_enabled) {
		desc->setReactiveMaskTextureEnabled(true);
		desc->setReactiveMaskTextureFormat(MTL::PixelFormatR8Unorm);
	}

	desc->setOutputTextureFormat((MTL::PixelFormat)pf.getMTLPixelFormat(p_params.output_format));

	MTLFX::TemporalScaler *scaler = desc->newTemporalScaler(dev);
	ERR_FAIL_NULL_V(scaler, nullptr);
	MFXTemporalContext *context = memnew(MFXTemporalContext);
	context->scaler = scaler;
	context->reactive_enabled = reactive_enabled;
	context->scaler->setMotionVectorScaleX(p_params.motion_vector_scale.x);
	context->scaler->setMotionVectorScaleY(p_params.motion_vector_scale.y);
	context->scaler->setDepthReversed(true); // Godot uses reverse Z per https://github.com/godotengine/godot/pull/88328

	return context;
}

Error MFXTemporalEffect::process(MFXTemporalContext *p_ctx, const Params &p_params) {
	ERR_FAIL_NULL_V(p_ctx, ERR_CANT_CREATE);
	RD::CallbackResource resources[5] = {
		{ .rid = p_params.src, .usage = RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE },
		{ .rid = p_params.depth, .usage = RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE },
		{ .rid = p_params.motion, .usage = RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE },
		{ .rid = p_params.dst, .usage = RD::CALLBACK_RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE },
	};
	uint32_t count = 4;
	MTL::Texture *reactive = nullptr;
#ifdef MACOS_ENABLED
	if (p_ctx->reactive_enabled) {
		RID mask = p_params.reactive;
		if (mask.is_null()) {
			if (p_ctx->zero_mask.is_null()) {
				p_ctx->zero_mask = TemporalInputPreparation::create_zero_mask(Size2i(p_ctx->scaler->inputWidth(), p_ctx->scaler->inputHeight()));
				ERR_FAIL_COND_V(p_ctx->zero_mask.is_null(), ERR_CANT_CREATE);
			}
			mask = p_ctx->zero_mask;
		}
		reactive = MetalFXCallback::texture(mask);
		resources[count++] = { .rid = mask, .usage = RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE };
	}
#endif
	MTL::Texture *src = MetalFXCallback::texture(p_params.src);
	MTL::Texture *depth = MetalFXCallback::texture(p_params.depth);
	MTL::Texture *motion = MetalFXCallback::texture(p_params.motion);
	MTL::Texture *dst = MetalFXCallback::texture(p_params.dst);
	return MetalFXCallback::enqueue(p_ctx->scaler, VectorView<RD::CallbackResource>(resources, count), [src, depth, motion, dst, reactive, jitter = p_params.jitter_offset, reset = p_params.reset](MTLFX::TemporalScaler *p_scaler) {
		p_scaler->setReset(reset);
		p_scaler->setColorTexture(src);
		p_scaler->setDepthTexture(depth);
		p_scaler->setMotionTexture(motion);
		if (reactive) {
			p_scaler->setReactiveMaskTexture(reactive);
		}
		p_scaler->setJitterOffsetX(float(jitter.x));
		p_scaler->setJitterOffsetY(float(jitter.y));
		p_scaler->setOutputTexture(dst);
	});
}

#endif // METAL_MFXTEMPORAL_ENABLED

#endif // METAL_ENABLED
