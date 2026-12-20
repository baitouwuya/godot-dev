/**************************************************************************/
/*  rendering_device_driver_metal3.cpp                                    */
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

#include "rendering_device_driver_metal3.h"

#include "core/config/project_settings.h"
#include "core/os/os.h"
#include "core/string/ustring.h"
#include "drivers/metal/pixel_formats.h"
#include "drivers/metal/rendering_context_driver_metal.h"

namespace MTL3 {

#pragma mark - Fence

void RenderingDeviceDriverMetal::Fence::signal(MTL::CommandBuffer *p_cb) {
	if (p_cb) {
		present = {};
		value++;
		p_cb->encodeSignalEvent(event.get(), value);
	}
}

Error RenderingDeviceDriverMetal::Fence::wait(uint32_t p_timeout_ms) {
	if (unlikely(!present.event && value == 0)) {
		WARN_PRINT_ONCE("Never signaled fence.");
		return OK;
	}
	bool signaled = present.event ? present.event->waitUntilSignaledValue(present.value, p_timeout_ms) : event->waitUntilSignaledValue(value, p_timeout_ms);
	if (!signaled) {
#ifdef DEBUG_ENABLED
		ERR_PRINT("timeout waiting for fence");
#endif
		return ERR_TIMEOUT;
	}
	return OK;
}

#pragma mark - Constructor / Destructor

RenderingDeviceDriverMetal::RenderingDeviceDriverMetal(RenderingContextDriverMetal *p_context_driver) :
		::RenderingDeviceDriverMetal(p_context_driver) {
}

RenderingDeviceDriverMetal::~RenderingDeviceDriverMetal() {
	for (MDCommandBuffer *cb : command_buffers) {
		memdelete(cb);
	}
}

#pragma mark - Initialization

Error RenderingDeviceDriverMetal::_create_device() {
	Error err = ::RenderingDeviceDriverMetal::_create_device();
	ERR_FAIL_COND_V(err, err);

	device_queue = NS::TransferPtr(device->newCommandQueue());
	ERR_FAIL_NULL_V(device_queue.get(), ERR_CANT_CREATE);
	device_queue->setLabel(MTLSTR("Godot Main Command Queue"));

	return OK;
}

void RenderingDeviceDriverMetal::_resolve_sync_mode() {
	if (sync_mode == Barriers) {
		print_verbose("Metal 3: Barrier synchronization enabled.");
		base_hazard_tracking = MTL::ResourceHazardTrackingModeUntracked;
		// Apple GPUs only sample counters at stage boundaries, which is all the
		// timestamp encoders rely on.
		timestamp_queries_supported = device->supportsCounterSampling(MTL::CounterSamplingPointAtStageBoundary);
		if (timestamp_queries_supported) {
			timestamp_fence = NS::TransferPtr(device->newFence());
		}
	} else {
		print_verbose("Metal 3: Native hazard tracking enabled.");
	}
}

Error RenderingDeviceDriverMetal::initialize(uint32_t p_device_index, uint32_t p_frame_count) {
	Error err = _initialize(p_device_index, p_frame_count);
	ERR_FAIL_COND_V(err, err);
	if (device_properties->features.metal_fx_frame_interpolation) {
		present_event = NS::TransferPtr(device->newSharedEvent());
		ERR_FAIL_NULL_V(present_event.get(), ERR_CANT_CREATE);
	}

	return OK;
}

#pragma mark - Residency

void RenderingDeviceDriverMetal::add_residency_set_to_main_queue(MTL::ResidencySet *p_set) {
}

void RenderingDeviceDriverMetal::remove_residency_set_to_main_queue(MTL::ResidencySet *p_set) {
}

#pragma mark - Fences

RDD::FenceID RenderingDeviceDriverMetal::fence_create() {
	MTL::SharedEvent *event = device->newSharedEvent();
	ERR_FAIL_NULL_V_MSG(event, FenceID(), "Couldn't create Metal shared event.");
	Fence *fence = memnew(Fence(NS::TransferPtr(event)));
	return FenceID(fence);
}

Error RenderingDeviceDriverMetal::fence_wait(FenceID p_fence) {
	Fence *fence = (Fence *)(p_fence.id);
	return fence->wait(2000);
}

void RenderingDeviceDriverMetal::fence_free(FenceID p_fence) {
	Fence *fence = (Fence *)(p_fence.id);
	memdelete(fence);
}

#pragma mark - Semaphores

RDD::SemaphoreID RenderingDeviceDriverMetal::semaphore_create() {
	if (sync_mode != HazardTracking) {
		Semaphore *sem = memnew(Semaphore(NS::TransferPtr(device->newEvent())));
		return SemaphoreID(sem);
	}
	return SemaphoreID(1);
}

void RenderingDeviceDriverMetal::semaphore_free(SemaphoreID p_semaphore) {
	if (sync_mode != HazardTracking) {
		Semaphore *sem = (Semaphore *)(p_semaphore.id);
		memdelete(sem);
	}
}

#pragma mark - Command Queues

RDD::CommandQueueID RenderingDeviceDriverMetal::command_queue_create(CommandQueueFamilyID p_cmd_queue_family, bool p_identify_as_main_queue) {
	return CommandQueueID(1);
}

void RenderingDeviceDriverMetal::_execute_and_present(VectorView<SemaphoreID> p_wait_sem, VectorView<CommandBufferID> p_cmd_buffers, VectorView<SemaphoreID> p_cmd_sem, FenceID p_cmd_fence, VectorView<SwapChainID> p_swap_chains) {
	const bool barriers = sync_mode != HazardTracking;
	const uint32_t size = p_cmd_buffers.size();

	if (barriers && p_wait_sem.size() > 0) {
		MTL::CommandBuffer *cb = device_queue->commandBuffer();
#ifdef DEV_ENABLED
		cb->setLabel(MTLSTR("Wait Command Buffer"));
#endif
		for (uint32_t i = 0; i < p_wait_sem.size(); i++) {
			Semaphore *sem = (Semaphore *)p_wait_sem[i].id;
			if (sem->present.event) {
				cb->encodeWait(sem->present.event, sem->present.value);
			} else {
				cb->encodeWait(sem->event.get(), sem->value);
			}
		}
		cb->commit();
	}

	for (uint32_t i = 0; i < size - 1; i++) {
		MDCommandBuffer *cmd_buffer = (MDCommandBuffer *)(p_cmd_buffers[i].id);
		cmd_buffer->commit();
	}

	MDCommandBuffer *cmd_buffer = (MDCommandBuffer *)(p_cmd_buffers[size - 1].id);
	Fence *fence = (Fence *)(p_cmd_fence.id);
	if (fence || p_swap_chains.size() > 0) {
		cmd_buffer->end();
	}
	if (p_swap_chains.size() > 0) {
		// The last graph continuation may be empty, even with a queued window.
		cmd_buffer->get_or_create_command_buffer();
	}
	LocalVector<MetalFramePresenter::Pair> pairs;
	for (uint32_t i = 0; i < p_swap_chains.size(); i++) {
		SwapChain *swap_chain = (SwapChain *)(p_swap_chains[i].id);
		auto *surface = reinterpret_cast<RenderingContextDriverMetal::Surface *>(swap_chain->surface);
		surface->present(cmd_buffer, pairs);
	}

	if (!pairs.is_empty()) {
		cmd_buffer->get_command_buffer()->encodeSignalEvent(present_event.get(), ++present_value);
		cmd_buffer->commit();

		for (const MetalFramePresenter::Pair &pair : pairs) {
			presenter.present(device_queue.get(), pair, present_event.get(), present_value, barriers ? &main_level_fences : nullptr);
		}
		if (barriers) {
			main_level_fences.advance();
		}

		// We cannot know whether the next drawable exists until after commit.
		// Only publish the last committed timeline point to RD: real, interpolated,
		// or the primary submission if neither drawable was available.
		if (fence) {
			fence->present = { present_event.get(), present_value };
		}
		if (barriers) {
			for (uint32_t i = 0; i < p_cmd_sem.size(); i++) {
				Semaphore *sem = (Semaphore *)p_cmd_sem[i].id;
				sem->present = { present_event.get(), present_value };
			}
		}
	} else {
		if (fence) {
			fence->signal(cmd_buffer->get_command_buffer());
		}
		cmd_buffer->commit();

		if (barriers && p_cmd_sem.size() > 0) {
			MTL::CommandBuffer *cb = device_queue->commandBuffer();
			for (uint32_t i = 0; i < p_cmd_sem.size(); i++) {
				Semaphore *sem = (Semaphore *)p_cmd_sem[i].id;
				sem->present = {};
				cb->encodeSignalEvent(sem->event.get(), ++sem->value);
			}
			cb->commit();
		}
	}
}

Error RenderingDeviceDriverMetal::command_queue_execute_and_present(CommandQueueID p_cmd_queue, VectorView<SemaphoreID> p_wait_sem, VectorView<CommandBufferID> p_cmd_buffers, VectorView<SemaphoreID> p_cmd_sem, FenceID p_cmd_fence, VectorView<SwapChainID> p_swap_chains) {
	if (p_cmd_buffers.size() > 0) {
		_execute_and_present(p_wait_sem, p_cmd_buffers, p_cmd_sem, p_cmd_fence, p_swap_chains);
	}

	if (p_swap_chains.size() > 0) {
		// Used as a signal that we're presenting, so this is the end of a frame.
		MTL::CaptureScope *scope = device_scope.get();
		scope->endScope();
		scope->beginScope();
	}

	return OK;
}

void RenderingDeviceDriverMetal::command_queue_free(CommandQueueID p_cmd_queue) {
}

#pragma mark - Command Pools

RDD::CommandPoolID RenderingDeviceDriverMetal::command_pool_create(CommandQueueFamilyID p_cmd_queue_family, CommandBufferType p_cmd_buffer_type) {
	DEV_ASSERT(p_cmd_buffer_type == COMMAND_BUFFER_TYPE_PRIMARY);
	// There is one queue, so the pool only records the family.
	return CommandPoolID(p_cmd_queue_family.id);
}

bool RenderingDeviceDriverMetal::command_pool_reset(CommandPoolID p_cmd_pool) {
	return true;
}

void RenderingDeviceDriverMetal::command_pool_free(CommandPoolID p_cmd_pool) {
	// Nothing to free - the device_queue is managed by SharedPtr.
}

#pragma mark - Timestamp

RDD::QueryPoolID RenderingDeviceDriverMetal::timestamp_query_pool_create(uint32_t p_query_count) {
	if (timestamp_queries_supported) {
		QueryPool *pool = QueryPool::create(device, p_query_count);
		if (pool != nullptr) {
			return QueryPoolID(pool);
		}
		WARN_PRINT_ONCE("Metal 3: The device does not expose the timestamp counter set; GPU timestamps are unavailable.");
		timestamp_queries_supported = false;
	}
	return ::RenderingDeviceDriverMetal::timestamp_query_pool_create(p_query_count);
}

void RenderingDeviceDriverMetal::timestamp_query_pool_free(QueryPoolID p_pool_id) {
	if (!timestamp_queries_supported) {
		return ::RenderingDeviceDriverMetal::timestamp_query_pool_free(p_pool_id);
	}
	QueryPool *pool = (QueryPool *)(p_pool_id.id);
	memdelete(pool);
}

void RenderingDeviceDriverMetal::timestamp_query_pool_get_results(QueryPoolID p_pool_id, uint32_t p_query_count, uint64_t *r_results) {
	if (!timestamp_queries_supported) {
		return ::RenderingDeviceDriverMetal::timestamp_query_pool_get_results(p_pool_id, p_query_count, r_results);
	}
	QueryPool *pool = (QueryPool *)(p_pool_id.id);
	pool->get_results(p_query_count, r_results);
}

uint64_t RenderingDeviceDriverMetal::timestamp_query_result_to_time(uint64_t p_result) {
	return p_result; // Already converted to nanoseconds in get_results.
}

void RenderingDeviceDriverMetal::command_timestamp_write(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_index) {
	if (!timestamp_queries_supported) {
		return ::RenderingDeviceDriverMetal::command_timestamp_write(p_cmd_buffer, p_pool_id, p_index);
	}
	MDCommandBuffer *cmd = (MDCommandBuffer *)(p_cmd_buffer.id);
	QueryPool *pool = (QueryPool *)(p_pool_id.id);
	cmd->timestamp_write(pool, p_index, timestamp_fence.get());
}

#pragma mark - Command Buffers

RDD::CommandBufferID RenderingDeviceDriverMetal::command_buffer_create(CommandPoolID p_cmd_pool) {
	// Transfer workers record concurrently and are ordered by semaphores, so they use no level fences.
	bool use_level_fences = sync_mode != HazardTracking && p_cmd_pool.id == COMMAND_QUEUE_FAMILY_GRAPHICS_BIT;
	MDLevelFences *level_fences = use_level_fences ? &main_level_fences : nullptr;
	MDCommandBuffer *obj = memnew(MDCommandBuffer(device_queue.get(), this, level_fences));
	command_buffers.push_back(obj);
	return CommandBufferID(obj);
}

} // namespace MTL3
