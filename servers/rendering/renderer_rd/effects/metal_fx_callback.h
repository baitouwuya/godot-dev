/**************************************************************************/
/*  metal_fx_callback.h                                                   */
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

#include "drivers/metal/rendering_device_driver_metal3.h"
#include "servers/rendering/rendering_device.h"

#include <MetalFX/MetalFX.hpp>

namespace RendererRD::MetalFXCallback {

inline MTL::Texture *texture(RID p_rid) {
	return reinterpret_cast<MTL::Texture *>(RD::get_singleton()->get_driver_resource(RDC::DRIVER_RESOURCE_TEXTURE, p_rid));
}

// The graph owns the pending call, not the viewport or the effect that recorded it.
// Keep the scaler alive until after the associated interpolator in both ownership phases.
template <typename Effect, typename Bind>
Error enqueue(Effect *p_effect, VectorView<RD::CallbackResource> p_resources, Bind p_bind, MTLFX::FrameInterpolatableScaler *p_attached = nullptr) {
	struct Pending {
		NS::SharedPtr<MTLFX::FrameInterpolatableScaler> attached;
		NS::SharedPtr<Effect> effect;
		Bind bind;
	};
	Pending *pending = memnew(Pending({ NS::RetainPtr(p_attached), NS::RetainPtr(p_effect), p_bind }));
	RDD::DriverCallback callback = [](RDD *, RDD::CommandBufferID p_command_buffer, void *p_userdata) {
		Pending *call = static_cast<Pending *>(p_userdata);
		MTL3::MDCommandBuffer *cmd = reinterpret_cast<MTL3::MDCommandBuffer *>(p_command_buffer.id);
		cmd->end();
		Effect *effect = call->effect.get();
		effect->setFence(cmd->external_pass_fence());
		call->bind(effect);
		effect->encodeToCommandBuffer(cmd->get_or_create_command_buffer());
		cmd->retain_resource(effect);
		if (call->attached) {
			cmd->retain_resource(call->attached.get());
		}
		memdelete(call);
	};
	const Error error = RD::get_singleton()->driver_callback_add(callback, pending, p_resources, RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT);
	if (error != OK) {
		memdelete(pending);
	}
	return error;
}

} // namespace RendererRD::MetalFXCallback
