#pragma once

#include "webgpu_shader_plan.h"

#include "servers/rendering/rendering_shader_container.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace godot::webgpu {

struct CompileKey {
	CompileOptions options;
	explicit CompileKey(CompileOptions p_options);
	bool operator<(const CompileKey &p_other) const;
};

struct PreparedShader {
	const ShaderPlan plan;
	const CompileKey key;
};

struct ImmutableShaderData {
	std::vector<StageInput> stages;
	std::string diagnostic;
};

struct PrepareJobState {
	std::mutex mutex;
	std::condition_variable condition;
	bool completed = false;
	std::shared_ptr<const PreparedShader> result;
	std::atomic<int64_t> task_id{ -1 };
};

struct PrepareRequest {
	std::shared_ptr<PrepareJobState> state;
	bool cached = false;
	bool enqueue = false;
	bool failed = false; // A diagnostic is cached too, but cannot be sent to Dawn.
};

} // namespace godot::webgpu

class RenderingShaderContainerWebGPU final : public RenderingShaderContainer {
	GDSOFTCLASS(RenderingShaderContainerWebGPU, RenderingShaderContainer);

	mutable std::mutex prepared_mutex;
	mutable std::map<godot::webgpu::CompileKey, std::shared_ptr<const godot::webgpu::PreparedShader>> prepared;
	mutable std::map<godot::webgpu::CompileKey, std::shared_ptr<godot::webgpu::PrepareJobState>> preparing;
	mutable std::mutex immutable_data_mutex;
	mutable std::shared_ptr<const godot::webgpu::ImmutableShaderData> immutable_data;

	std::shared_ptr<const godot::webgpu::PreparedShader> find_prepared_locked(const godot::webgpu::CompileKey &p_key) const;
	std::shared_ptr<const godot::webgpu::ImmutableShaderData> get_immutable_data() const;

protected:
	uint32_t _format() const override;
	uint32_t _format_version() const override;
	bool _set_code_from_spirv(const ReflectShader &p_shader) override;

public:
	// Pure CPU operation. Capture a Ref when scheduling on WorkerThreadPool;
	// no context/device is needed, and the result may cross threads.
	std::shared_ptr<const godot::webgpu::PreparedShader> prepare(const godot::webgpu::CompileOptions &p_options) const;
	// Seed a verified embedded plan without dispatching a worker or invoking Tint.
	bool ensure_embedded_plan(const godot::webgpu::CompileOptions &p_options) const;
	// Deduplicate a CPU preparation by its normalized compile key. The caller
	// queues a worker only when enqueue is true; no lock is held during compile.
	godot::webgpu::PrepareRequest acquire_prepare(const godot::webgpu::CompileOptions &p_options, bool p_allow_enqueue) const;
	void complete_prepare(const godot::webgpu::CompileOptions &p_options, const std::shared_ptr<godot::webgpu::PrepareJobState> &p_state,
			std::shared_ptr<const godot::webgpu::PreparedShader> p_result) const;
	std::shared_ptr<const godot::webgpu::PreparedShader> wait_prepare(const std::shared_ptr<godot::webgpu::PrepareJobState> &p_state) const;
	// The precompiled loader must validate the exact input SPIR-V SHA-256s and
	// compiler fingerprint against its manifest before installing a candidate.
	void seed_verified_plan(const godot::webgpu::CompileOptions &p_options, godot::webgpu::ShaderPlan p_plan) const;
};

class RenderingShaderContainerFormatWebGPU final : public RenderingShaderContainerFormat {
	GDSOFTCLASS(RenderingShaderContainerFormatWebGPU, RenderingShaderContainerFormat);

public:
	Ref<RenderingShaderContainer> create_container() const override;
	ShaderLanguageVersion get_shader_language_version() const override { return SHADER_LANGUAGE_VULKAN_VERSION_1_1; }
	ShaderSpirvVersion get_shader_spirv_version(ShaderStage) const override { return SHADER_SPIRV_VERSION_1_3; }
};
