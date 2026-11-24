#include "webgpu_shader_resources.h"
#include "webgpu_perf_stats.h"
#include "webgpu_shader_plan_cache.h"

#include "core/object/worker_thread_pool.h"

#include <chrono>
#include <atomic>
#include <cstring>

using namespace godot::webgpu;

namespace godot::webgpu {

CompileOptions shader_variant_options(const ShaderResource &p_shader, VectorView<RDD::PipelineSpecializationConstant> p_constants, CompileOptions options) {
	for (uint32_t i = 0; i < p_constants.size(); ++i) {
		const auto &value = p_constants[i];
		uint32_t bits = value.int_value;
		if (value.type == RDD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_BOOL) {
			bits = value.bool_value;
		} else if (value.type == RDD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_FLOAT) {
			std::memcpy(&bits, &value.float_value, sizeof(bits));
		}
		options.specialization[value.constant_id] = bits;
	}
	// Reuse sampler descriptors only when they are the same native immutable sampler object.
	std::map<const SamplerResource *, uint32_t> equivalence;
	for (const auto &[key, sampler] : p_shader.immutable) {
		auto descriptor = equivalence.try_emplace(sampler.get(), equivalence.size());
		options.immutable_samplers[key] = descriptor.first->second;
	}
	return options;
}

namespace {

std::atomic<uint32_t> pending_shader_prepares{ 0 };
std::atomic<uint32_t> completed_shader_prepares{ 0 };
std::atomic<uint32_t> total_shader_prepares{ 0 };

CompileOptions variant_options(const ShaderResource &p_shader, VectorView<RDD::PipelineSpecializationConstant> p_constants, CompileOptions options) {
	return shader_variant_options(p_shader, p_constants, std::move(options));
}

struct PrepareJob {
	Ref<RenderingShaderContainerWebGPU> source;
	CompileOptions options;
	std::shared_ptr<PrepareJobState> state;
	static void run(void *p_data) {
		std::unique_ptr<PrepareJob> job(static_cast<PrepareJob *>(p_data));
		const auto start = std::chrono::steady_clock::now();
		auto prepared = job->source->prepare(job->options);
		const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
		webgpu_perf_add_worker_tint_us(static_cast<uint64_t>(elapsed_us));
		job->source->complete_prepare(job->options, job->state, std::move(prepared));
		pending_shader_prepares.fetch_sub(1, std::memory_order_acq_rel);
		completed_shader_prepares.fetch_add(1, std::memory_order_release);
	}
};

#ifdef THREADS_ENABLED
WorkerThreadPool *get_prepare_pool() {
	WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
	return pool && pool->get_thread_count() > 0 ? pool : nullptr;
}

int64_t enqueue_prepare_job(WorkerThreadPool *p_pool, const Ref<RenderingShaderContainerWebGPU> &p_source, const CompileOptions &p_options,
		const PrepareRequest &p_request, bool p_high_priority) {
	if (!p_request.state) {
		return -1;
	}
	webgpu_perf_set_worker_count(p_pool->get_thread_count());
	if (p_request.enqueue) {
		pending_shader_prepares.fetch_add(1, std::memory_order_acq_rel);
		total_shader_prepares.fetch_add(1, std::memory_order_acq_rel);
		const int64_t task_id = p_pool->add_native_task(PrepareJob::run,
				new PrepareJob{ p_source, p_options, p_request.state }, p_high_priority, "Prepare WebGPU shader");
		if (task_id < 0) {
			pending_shader_prepares.fetch_sub(1, std::memory_order_acq_rel);
			total_shader_prepares.fetch_sub(1, std::memory_order_acq_rel);
		}
		p_request.state->task_id.store(task_id, std::memory_order_release);
	}
	return p_request.state->task_id.load(std::memory_order_acquire);
}
#endif

int64_t queue_shader_prepare(const Ref<RenderingShaderContainerWebGPU> &p_source, const CompileOptions &p_options) {
#ifdef THREADS_ENABLED
	WorkerThreadPool *pool = get_prepare_pool();
	if (!pool) {
		return -1;
	}
	if (p_source->ensure_embedded_plan(p_options)) {
		return -1;
	}
	const PrepareRequest request = p_source->acquire_prepare(p_options, true);
	if (request.cached || !request.state) {
		return -1;
	}
	return enqueue_prepare_job(pool, p_source, p_options, request, false);
#else
	return -1;
#endif
}

std::shared_ptr<const PreparedShader> prepare_shader_plan(const Ref<RenderingShaderContainerWebGPU> &p_source, const CompileOptions &p_options) {
#ifdef THREADS_ENABLED
	if (p_source->ensure_embedded_plan(p_options)) {
		return p_source->prepare(p_options);
	}
	// Only join an already in-flight worker preparation; if none was scheduled yet,
	// compile directly here rather than queueing behind low-priority background work.
	const PrepareRequest request = p_source->acquire_prepare(p_options, false);
	if (request.cached) {
		return p_source->prepare(p_options);
	}
	if (request.state) {
		return p_source->wait_prepare(request.state);
	}
#endif
	const auto start = std::chrono::steady_clock::now();
	auto prepared = p_source->prepare(p_options);
	if (webgpu_perf_init_owner() && webgpu_perf_stats.in_raf) {
		webgpu_perf_stats.frame.work.tint_calls++;
		webgpu_perf_stats.frame.work.tint_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	}
	return prepared;
}

} // namespace

uint32_t webgpu_pending_shader_prepares() {
	return pending_shader_prepares.load(std::memory_order_acquire);
}

uint32_t webgpu_completed_shader_prepares() {
	return completed_shader_prepares.load(std::memory_order_acquire);
}

uint32_t webgpu_total_shader_prepares() {
	return total_shader_prepares.load(std::memory_order_acquire);
}

const StageOutput &ShaderVariant::stage(Stage p_stage) const {
	for (const StageOutput &stage : prepared->plan.stages) {
		if (stage.stage == p_stage) {
			return stage;
		}
	}
	CRASH_NOW_MSG("WebGPU pipeline has no requested shader stage.");
}

int64_t schedule_shader_prepare_resource(const std::shared_ptr<ShaderResource> &p_shader, VectorView<RDD::PipelineSpecializationConstant> p_constants, const CompileOptions &p_options) {
	if (!p_shader) {
		return -1;
	}
	return queue_shader_prepare(p_shader->source, variant_options(*p_shader, p_constants, p_options));
}

} // namespace godot::webgpu

RDD::ShaderID RenderingDeviceDriverWebGPU::shader_create_from_container(const Ref<RenderingShaderContainer> &p_container, const Vector<ImmutableSampler> &p_samplers) {
	auto shader = std::make_shared<ShaderResource>();
	shader->source = p_container;
	ERR_FAIL_COND_V(shader->source.is_null(), {});
	shader->reflection = p_container->get_shader_reflection();
	const String name = String::utf8(p_container->shader_name.get_data());
	const String shader_class = name.get_slicec(':', 0);
	shader->options.non_uniform_derivatives = shader_class.ends_with("ShaderRD");
	if (shader_class == "SceneForwardClusteredShaderRD") {
		shader->options.subgroup_lowering = SubgroupLowering::CLUSTERED_SCENE;
	} else if (shader_class == "ClusterRenderShaderRD") {
		shader->options.subgroup_lowering = SubgroupLowering::CLUSTER_RASTER;
		shader->options.specialization[0] = 0; // WGSL has no HelperInvocation builtin.
	} else if (shader_class == "SdfgiPreprocessShaderRD") {
		shader->options.texture_barrier = state->has_read_write_storage_textures;
	}
	for (const auto &sampler : p_samplers) {
		std::optional<uint32_t> found_set;
		for (uint32_t s = 0; s < shader->reflection.uniform_sets.size(); ++s) {
			for (const auto &uniform : shader->reflection.uniform_sets[s]) {
				if (uniform.binding == sampler.binding && uniform.type == sampler.type) {
					ERR_FAIL_COND_V_MSG(found_set, {}, "Immutable sampler is ambiguous across logical sets; Godot's driver descriptor does not contain a set index.");
					found_set = s;
				}
			}
		}
		ERR_FAIL_COND_V_MSG(!found_set, {}, "Immutable sampler does not match shader reflection.");
		for (uint32_t i = 0; i < sampler.ids.size(); ++i) {
			shader->immutable[{ *found_set, sampler.binding, i, Role::SAMPLER }] = resource<SamplerResource>(sampler.ids[i]);
		}
	}
	// Defer CPU shader preparation until a pipeline specifies real specialization
	// constants or override options; scheduling {} for every created shader floods
	// the worker pool with unused permutations during startup.
	if (Thread::get_caller_id() == state->owner_thread) {
		webgpu_perf_init_owner();
	}
	return resource_id<ShaderID>(std::move(shader));
}

Error RenderingDeviceDriverWebGPU::set_shader_compile_options(ShaderID p_shader, const CompileOptions &p_options) {
	state->assert_owner();
	auto &shader = *resource<ShaderResource>(p_shader);
	shader.options = p_options;
	return OK;
}

int64_t RenderingDeviceDriverWebGPU::schedule_shader_prepare(ShaderID p_shader, VectorView<PipelineSpecializationConstant> p_constants) {
	const auto &shader = *resource<ShaderResource>(p_shader);
	return schedule_shader_prepare_with_options(p_shader, p_constants, shader.options);
}

int64_t RenderingDeviceDriverWebGPU::schedule_shader_prepare_options(ShaderID p_shader, const CompileOptions &p_options) {
	if (Thread::get_caller_id() == state->owner_thread) {
		webgpu_perf_init_owner();
	}
	const auto &shader = *resource<ShaderResource>(p_shader);
	return queue_shader_prepare(shader.source, variant_options(shader, {}, p_options));
}

int64_t RenderingDeviceDriverWebGPU::schedule_shader_prepare_with_options(ShaderID p_shader, VectorView<PipelineSpecializationConstant> p_constants,
		const CompileOptions &p_options) {
	if (Thread::get_caller_id() == state->owner_thread) {
		webgpu_perf_init_owner();
	}
	const auto &shader = *resource<ShaderResource>(p_shader);
	return queue_shader_prepare(shader.source, variant_options(shader, p_constants, p_options));
}

std::shared_ptr<ShaderVariant> RenderingDeviceDriverWebGPU::realize_shader(const std::shared_ptr<ShaderResource> &p_shader, VectorView<PipelineSpecializationConstant> p_constants, const CompileOptions &p_options) {
	state->assert_owner();
	const CompileKey key(variant_options(*p_shader, p_constants, p_options));
	if (auto it = p_shader->variants.find(key); it != p_shader->variants.end()) {
		return it->second;
	}
#ifdef WEB_ENABLED
	const bool perf_active = webgpu_perf_init_owner() && webgpu_perf_stats.in_raf;
	const double perf_start_ms = perf_active ? emscripten_get_now() : 0.0;
#endif
	auto prepared = prepare_shader_plan(p_shader->source, key.options);
	const ShaderPlan &plan = prepared->plan;
	ERR_FAIL_COND_V_MSG(!plan.ok(), {}, String::utf8(plan.diagnostic.c_str()));
	if (auto it = p_shader->variants.find(prepared->key); it != p_shader->variants.end()) {
		return p_shader->variants.try_emplace(key, it->second).first->second;
	}
	auto variant = std::make_shared<ShaderVariant>();
	variant->prepared = std::move(prepared);
	variant->immutable = p_shader->immutable;
	for (uint32_t s = 0; s < p_shader->reflection.uniform_sets.size(); ++s) {
		for (const auto &uniform : p_shader->reflection.uniform_sets[s]) {
			if (uniform.type == UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC || uniform.type == UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC) {
				variant->dynamic_buffers.insert({ s, uniform.binding, 0, uniform.type == UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC ? Role::UNIFORM_BUFFER : Role::STORAGE_BUFFER });
			}
		}
	}
	if (!create_pipeline_layout(*state, *variant)) {
		return {};
	}
	for (const StageOutput &stage : plan.stages) {
		WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
		wgsl.code = wg_string(stage.wgsl);
		WGPUShaderModuleDescriptor desc = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
		desc.nextInChain = &wgsl.chain;
		desc.label = wg_string(p_shader->label);
		desc.label = { p_shader->source->shader_name.get_data(), static_cast<size_t>(p_shader->source->shader_name.length()) };
		auto &module = variant->modules[static_cast<size_t>(stage.stage)];
	#ifdef WEB_ENABLED
		const double module_start_ms = perf_active ? emscripten_get_now() : 0.0;
	#endif
		module.reset(wgpuDeviceCreateShaderModule(state->device.get(), &desc));
	#ifdef WEB_ENABLED
		if (perf_active) {
			webgpu_perf_stats.frame.work.module_ms += emscripten_get_now() - module_start_ms;
		}
	#endif
		ERR_FAIL_COND_V(!module, {});
	}
#ifdef WEB_ENABLED
	if (perf_active) {
		webgpu_perf_stats.frame.work.shader_module_calls++;
		webgpu_perf_stats.frame.work.shader_module_ms += emscripten_get_now() - perf_start_ms;
	}
#endif
	p_shader->variants.try_emplace(variant->prepared->key, variant);
	p_shader->variants.try_emplace(key, variant);
	return variant;
}

void RenderingDeviceDriverWebGPU::shader_destroy_modules(ShaderID p_shader) {
	state->assert_owner();
	resource<ShaderResource>(p_shader)->variants.clear(); // Live pipelines hold their own variant lease.
}

void RenderingDeviceDriverWebGPU::shader_free(ShaderID p_shader) {
	state->assert_owner();
	free_id<ShaderResource>(p_shader);
}

const RenderingShaderContainerFormat &RenderingDeviceDriverWebGPU::get_shader_container_format() const {
	static const RenderingShaderContainerFormatWebGPU format;
	return format;
}
