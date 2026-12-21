/**************************************************************************/
/*  test_rendering_device_graph.cpp                                       */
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

#include "tests/test_macros.h"

TEST_FORCE_LINK(test_rendering_device_graph)

#if defined(MACOS_ENABLED) && defined(METAL_ENABLED)
#include "drivers/metal/rendering_context_driver_metal.h"
#include "drivers/metal/rendering_device_driver_metal3.h"
#include "servers/rendering/rendering_device_graph.h"

TEST_CASE("[RenderingDeviceGraph][Metal] Concurrent compute lists preserve dependencies and timestamps") {
	auto pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	if (!NS::TransferPtr(MTL::CreateSystemDefaultDevice())) {
		MESSAGE("No Metal device available; GPU test skipped.");
		return;
	}

	RenderingContextDriverMetal context;
	REQUIRE(context.initialize() == OK);
	MTL3::RenderingDeviceDriverMetal driver(&context);
	REQUIRE(driver.initialize(0, 1) == OK);
	MTL::Device *device = driver.get_device();

	// Six disjoint buffers per level. The next level consumes all of the
	// previous level's results with different push constants and bindings.
	const char *source = R"(
		#include <metal_stdlib>
		using namespace metal;
		kernel void step_value(device uint *values [[buffer(0)]], constant uint &salt [[buffer(1)]], uint i [[thread_position_in_grid]]) {
			values[i] = values[i] * 3u + salt;
		}
	)";
	NS::Error *error = nullptr;
	auto library = NS::TransferPtr(device->newLibrary(NS::String::string(source, NS::UTF8StringEncoding), nullptr, &error));
	REQUIRE_MESSAGE(library.get(), (error ? error->localizedDescription()->utf8String() : "No library"));
	auto kernel = NS::TransferPtr(library->newFunction(MTLSTR("step_value")));
	REQUIRE(kernel.get());
	MDComputePipeline pipeline(NS::TransferPtr(device->newComputePipelineState(kernel.get(), &error)));
	REQUIRE_MESSAGE(pipeline.state.get(), (error ? error->localizedDescription()->utf8String() : "No pipeline"));
	MDComputeShader shader({}, {}, false, nullptr);
	UniformInfo binding = {};
	binding.slot.buffer = 0;
	shader.sets.resize(1);
	shader.sets.write[0].uniforms.push_back(binding);
	shader.push_constants.stage_binding.set(RDD::SHADER_STAGE_COMPUTE, 1);
	pipeline.shader = &shader;
	pipeline.compute_state.local = MTL::Size(32, 1, 1);

	constexpr uint32_t WIDTH = 6;
	constexpr uint32_t COUNT = 1024;
	RDG::ResourceTracker trackers[WIDTH];
	MDUniformSet sets[WIDTH];
	for (uint32_t i = 0; i < WIDTH; i++) {
		RDD::BufferID buffer = driver.buffer_create(COUNT * sizeof(uint32_t), RDD::BUFFER_USAGE_STORAGE_BIT, RDD::MEMORY_ALLOCATION_TYPE_CPU, 0);
		REQUIRE(buffer.id != 0);
		trackers[i].buffer_driver_id = buffer;
		sets[i].uniforms.resize(1);
		sets[i].uniforms.write[0].type = RDD::UNIFORM_TYPE_STORAGE_BUFFER;
		sets[i].uniforms.write[0].ids.push_back(buffer);
	}

	RDG graph;
	graph.initialize(&driver, [](RDD *, VectorView<RDD::AttachmentLoadOp>, VectorView<RDD::AttachmentStoreOp>, void *) { return RDD::RenderPassID(); }, 1, {}, 0);
	RDG::CommandBufferPool buffers;
	const RDD::CommandQueueFamilyID family = driver.command_queue_family_get(RDD::COMMAND_QUEUE_FAMILY_GRAPHICS_BIT);
	buffers.pool = driver.command_pool_create(family, RDD::COMMAND_BUFFER_TYPE_PRIMARY);
	RDD::CommandBufferID cb = driver.command_buffer_create(buffers.pool);
	const RDD::QueryPoolID queries = driver.timestamp_query_pool_create(3);
	for (bool reorder : { false, true }) {
		for (const RDG::ResourceTracker &tracker : trackers) {
			memset(driver.buffer_map(tracker.buffer_driver_id), 0, COUNT * sizeof(uint32_t));
			driver.buffer_unmap(tracker.buffer_driver_id);
		}
		REQUIRE(driver.command_buffer_begin(cb));
		graph.begin();
		graph.add_capture_timestamp(queries, 0);
		uint32_t expected[WIDTH] = {};
		for (uint32_t level = 0; level < 5; level++) {
			if (level == 2) {
				graph.add_capture_timestamp(queries, 1);
			}
			for (uint32_t i = 0; i < WIDTH; i++) {
				const uint32_t salt = level * WIDTH + i + 1;
				expected[i] = expected[i] * 3 + salt;
				graph.add_compute_list_begin();
				graph.add_compute_list_bind_pipeline(RDD::PipelineID(&pipeline));
				graph.add_compute_list_bind_uniform_set(RDD::ShaderID(&shader), RDD::UniformSetID(&sets[i]), 0);
				graph.add_compute_list_set_push_constant(RDD::ShaderID(&shader), &salt, sizeof(salt));
				graph.add_compute_list_usage(&trackers[i], RDG::RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE);
				graph.add_compute_list_dispatch(COUNT / 32, 1, 1);
				graph.add_compute_list_end();
			}
		}
		graph.add_capture_timestamp(queries, 2);
		graph.end(reorder, false, cb, buffers);
		driver.command_buffer_end(cb);
		auto *cmd = reinterpret_cast<MTL3::MDCommandBuffer *>(cb.id);
		auto native = NS::RetainPtr(cmd->get_command_buffer());
		cmd->commit();
		native->waitUntilCompleted();
		REQUIRE(native->status() == MTL::CommandBufferStatusCompleted);
		uint64_t times[3] = {};
		driver.timestamp_query_pool_get_results(queries, 3, times);
		if (driver.uses_command_group_barriers() && device->supportsCounterSampling(MTL::CounterSamplingPointAtStageBoundary)) {
			CHECK(times[0] != 0);
			CHECK(times[0] < times[1]);
			CHECK(times[1] < times[2]);
		}
		for (uint32_t i = 0; i < WIDTH; i++) {
			const auto *values = reinterpret_cast<const uint32_t *>(driver.buffer_map(trackers[i].buffer_driver_id));
			for (uint32_t j = 0; j < COUNT; j++) {
				REQUIRE(values[j] == expected[i]);
			}
			driver.buffer_unmap(trackers[i].buffer_driver_id);
		}
	}
	graph.finalize();
	driver.timestamp_query_pool_free(queries);
	driver.command_pool_free(buffers.pool);
	for (const RDG::ResourceTracker &tracker : trackers) {
		driver.buffer_free(tracker.buffer_driver_id);
	}
}
#endif
