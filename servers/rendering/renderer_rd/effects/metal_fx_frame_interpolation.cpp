/**************************************************************************/
/*  metal_fx_frame_interpolation.cpp                                      */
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

#include "metal_fx_frame_interpolation.h"

#if defined(MACOS_ENABLED) && defined(METAL_ENABLED)

#include "metal_fx_callback.h"

namespace RendererRD {

namespace {

struct InterpolatorSignature {
	Size2i input_size;
	Size2i output_size;
	MTL::PixelFormat color;
	MTL::PixelFormat depth;
	MTL::PixelFormat motion;
	MTL::PixelFormat ui;
	MTLFX::FrameInterpolatableScaler *scaler;

	bool operator==(const InterpolatorSignature &p_other) const {
		return input_size == p_other.input_size && output_size == p_other.output_size &&
				color == p_other.color && depth == p_other.depth && motion == p_other.motion && ui == p_other.ui && scaler == p_other.scaler;
	}
};

bool matches_size(MTL::Texture *p_texture, Size2i p_size) {
	return p_texture && p_texture->textureType() == MTL::TextureType2D &&
			p_texture->width() == NS::UInteger(p_size.x) && p_texture->height() == NS::UInteger(p_size.y);
}

bool has_usage(MTL::Texture *p_texture, MTL::TextureUsage p_required) {
	return p_texture && (p_texture->usage() & p_required) == p_required;
}

RID create_color_texture(RD::DataFormat p_format, Size2i p_size, MTL::TextureUsage p_usage, bool p_history) {
	RD::TextureFormat format;
	format.format = p_format;
	format.width = p_size.x;
	format.height = p_size.y;
	format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT;
	if (p_history) {
		format.usage_bits |= RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
	}
	// The generated image also receives the foreground canvas. History stays HUD-less.
	if (!p_history || (p_usage & MTL::TextureUsageRenderTarget)) {
		format.usage_bits |= RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT;
	}
	if (p_usage & MTL::TextureUsageShaderWrite) {
		format.usage_bits |= RD::TEXTURE_USAGE_STORAGE_BIT;
	}
	RD *rd = RD::get_singleton();
	RID rid = rd->texture_create(format, RD::TextureView());
	ERR_FAIL_COND_V(rid.is_null(), RID());
	MTL::Texture *texture = MetalFXCallback::texture(rid);
	if (!has_usage(texture, p_usage) || texture->storageMode() != MTL::StorageModePrivate) {
		rd->free_rid(rid);
		ERR_FAIL_V_MSG(RID(), "MetalFX frame interpolation requires a private texture with the requested usage.");
	}
	rd->set_resource_name(rid, p_history ? "MetalFX Frame History" : "MetalFX Interpolated Frame");
	return rid;
}

} // namespace

struct MFXFrameInterpolatorContext::State {
	InterpolatorSignature signature;
	NS::SharedPtr<MTLFX::FrameInterpolatableScaler> attached;
	NS::SharedPtr<MTLFX::FrameInterpolator> interpolator;
	RID prev_color;
	RID cur_color;
	RID output;
	uint32_t prior_encodes = 0;

	explicit State(const InterpolatorSignature &p_signature) :
			signature(p_signature), attached(NS::RetainPtr(p_signature.scaler)) {}

	~State() {
		interpolator.reset();
		attached.reset();
		for (RID texture : { prev_color, cur_color, output }) {
			if (texture.is_valid()) {
				RD::get_singleton()->free_rid(texture);
			}
		}
	}

	Error initialize(RD::DataFormat p_color_format) {
		auto desc = NS::TransferPtr(MTLFX::FrameInterpolatorDescriptor::alloc()->init());
		ERR_FAIL_NULL_V(desc.get(), ERR_CANT_CREATE);
		desc->setInputWidth(signature.input_size.x);
		desc->setInputHeight(signature.input_size.y);
		desc->setOutputWidth(signature.output_size.x);
		desc->setOutputHeight(signature.output_size.y);
		desc->setColorTextureFormat(signature.color);
		desc->setOutputTextureFormat(signature.color);
		desc->setDepthTextureFormat(signature.depth);
		desc->setMotionTextureFormat(signature.motion);
		if (signature.ui != MTL::PixelFormatInvalid) {
			desc->setUITextureFormat(signature.ui);
		}
		if (attached) {
			desc->setScaler(attached.get());
		}
		RenderingDeviceDriverMetal *driver = static_cast<RenderingDeviceDriverMetal *>(RD::get_singleton()->get_device_driver());
		interpolator = NS::TransferPtr(desc->newFrameInterpolator(driver->get_device()));
		ERR_FAIL_NULL_V(interpolator.get(), ERR_CANT_CREATE);
		prev_color = create_color_texture(p_color_format, signature.output_size, interpolator->colorTextureUsage(), true);
		cur_color = create_color_texture(p_color_format, signature.output_size, interpolator->colorTextureUsage(), true);
		output = create_color_texture(p_color_format, signature.output_size, interpolator->outputTextureUsage(), false);
		return prev_color.is_valid() && cur_color.is_valid() && output.is_valid() ? OK : ERR_CANT_CREATE;
	}
};

MFXFrameInterpolatorContext::~MFXFrameInterpolatorContext() {
	if (state) {
		memdelete(state);
	}
}

void MFXFrameInterpolatorContext::detach_scaler() {
	if (state && state->attached) {
		memdelete(state);
		state = nullptr;
	}
}

Error MFXFrameInterpolatorEffect::process(MFXFrameInterpolatorContext &p_ctx, const Params &p_params, Result &r_result) {
	r_result = {};
	RD *rd = RD::get_singleton();
	ERR_FAIL_COND_V(!rd->has_feature(RD::SUPPORTS_METALFX_FRAME_INTERPOLATION), ERR_UNAVAILABLE);
	MTL::Texture *color = MetalFXCallback::texture(p_params.cur_color);
	MTL::Texture *depth = MetalFXCallback::texture(p_params.depth);
	MTL::Texture *motion = MetalFXCallback::texture(p_params.motion);
	MTL::Texture *ui = p_params.ui_texture.is_valid() ? MetalFXCallback::texture(p_params.ui_texture) : nullptr;
	if (!matches_size(color, p_params.output_size) || !matches_size(depth, p_params.input_size) || !matches_size(motion, p_params.input_size) ||
			(p_params.ui_texture.is_valid() && !matches_size(ui, p_params.output_size))) {
		if (p_ctx.state) {
			p_ctx.state->prior_encodes = 0;
		}
		ERR_FAIL_V_MSG(ERR_INVALID_PARAMETER, "MetalFX requires single-sample 2D textures matching the declared input and output sizes.");
	}
	const InterpolatorSignature signature = { p_params.input_size, p_params.output_size, color->pixelFormat(), depth->pixelFormat(), motion->pixelFormat(), ui ? ui->pixelFormat() : MTL::PixelFormatInvalid, p_params.attached_scaler };
	using State = MFXFrameInterpolatorContext::State;
	if (!p_ctx.state || !(p_ctx.state->signature == signature)) {
		if (p_ctx.state) {
			memdelete(p_ctx.state);
		}
		p_ctx.state = memnew(State(signature));
		const Error err = p_ctx.state->initialize(rd->texture_get_format(p_params.cur_color).format);
		if (err != OK) {
			memdelete(p_ctx.state);
			p_ctx.state = nullptr;
			return err;
		}
	}

	State &state = *p_ctx.state;
	MTLFX::FrameInterpolator *fi = state.interpolator.get();
	const uint32_t prior = p_params.reset_history ? 0 : state.prior_encodes;
	// Never advance history across a failed copy or callback registration.
	state.prior_encodes = 0;
	ERR_FAIL_COND_V(!has_usage(depth, fi->depthTextureUsage()) || !has_usage(motion, fi->motionTextureUsage()) ||
					(ui && !has_usage(ui, fi->uiTextureUsage())),
			ERR_INVALID_PARAMETER);
	const bool reset = prior == 0;
	const Vector3 extent(p_params.output_size.x, p_params.output_size.y, 1);
	Error error = rd->texture_copy(p_params.cur_color, state.cur_color, Vector3(), Vector3(), extent, 0, 0, 0, 0);
	if (error != OK) {
		return error;
	}
	if (reset) {
		// The macOS 26 contract requires a valid previous texture even on reset.
		error = rd->texture_copy(p_params.cur_color, state.prev_color, Vector3(), Vector3(), extent, 0, 0, 0, 0);
		if (error != OK) {
			return error;
		}
	}

	RD::CallbackResource resources[6] = {
		{ .rid = state.cur_color, .usage = RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE },
		{ .rid = state.prev_color, .usage = RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE },
		{ .rid = p_params.depth, .usage = RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE },
		{ .rid = p_params.motion, .usage = RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE },
		{ .rid = state.output, .usage = (fi->outputTextureUsage() & MTL::TextureUsageShaderWrite) ? RD::CALLBACK_RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE : RD::CALLBACK_RESOURCE_USAGE_ATTACHMENT_COLOR_READ_WRITE },
	};
	uint32_t count = 5;
	if (ui) {
		resources[count++] = { .rid = p_params.ui_texture, .usage = RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE };
	}
	MTL::Texture *current = MetalFXCallback::texture(state.cur_color);
	MTL::Texture *previous = MetalFXCallback::texture(state.prev_color);
	MTL::Texture *output = MetalFXCallback::texture(state.output);
	auto bind = [current, previous, depth, motion, ui, output, reset, p_params](MTLFX::FrameInterpolator *p_fi) {
		p_fi->setColorTexture(current);
		p_fi->setPrevColorTexture(previous);
		p_fi->setDepthTexture(depth);
		p_fi->setMotionTexture(motion);
		p_fi->setUITexture(ui);
		p_fi->setIsUITextureComposited(ui && p_params.ui_composited);
		p_fi->setOutputTexture(output);
		// Godot stores unjittered previous UV minus current UV. MetalFX uses
		// depth/motion pixels even when the clean color has been upscaled.
		p_fi->setMotionVectorScaleX(float(p_params.input_size.x));
		p_fi->setMotionVectorScaleY(float(p_params.input_size.y));
		p_fi->setDeltaTime(p_params.delta_time_sec);
		p_fi->setNearPlane(p_params.near_plane);
		p_fi->setFarPlane(p_params.far_plane);
		p_fi->setFieldOfView(p_params.vertical_fov_deg);
		p_fi->setAspectRatio(p_params.aspect_ratio);
		p_fi->setJitterOffsetX(float(p_params.jitter_offset.x));
		p_fi->setJitterOffsetY(float(p_params.jitter_offset.y));
		p_fi->setDepthReversed(p_params.depth_reversed);
		p_fi->setShouldResetHistory(reset);
	};
	error = MetalFXCallback::enqueue(fi, VectorView<RD::CallbackResource>(resources, count), bind, state.attached.get());
	if (error != OK) {
		return error;
	}
	SWAP(state.prev_color, state.cur_color);
	// On M5 the reset encode and its successor both copy the current frame.
	state.prior_encodes = MIN(prior + 1, 2u);
	r_result.output = state.output;
	r_result.generated_valid_frame = prior >= 2;
	return OK;
}

} // namespace RendererRD

#endif // MACOS_ENABLED && METAL_ENABLED
