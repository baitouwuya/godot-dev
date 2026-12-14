#include "rendering_shader_container_webgpu.h"

#include "tint_wrapper.h"
#include "webgpu_shader_plan_cache.h"

#include <algorithm>
#include <optional>

#ifdef WEBGPU_PRECOMPILED_SHADERS
#include "core/crypto/crypto_core.h"
#endif

using namespace godot::webgpu;

namespace godot::webgpu {
namespace {

auto exact_fields(const CompileOptions &p) {
	return std::tie(p.specialization, p.raw_depth, p.unfilterable_float, p.atomic_images, p.immutable_samplers,
			p.uniform_memory_fences, p.texture_barrier, p.promote_narrow_storage, p.non_uniform_derivatives, p.flip_vertex_y, p.subgroup_lowering);
}

bool contains_storage_formats(const CompileOptions &p_requested, const CompileOptions &p_compiled) {
	// lower_images() only uses storage_formats for formatless storage images, and fails
	// if a needed format is missing. With identical SPIR-V and other options, a successful
	// plan can therefore accept extra entries, but not a changed or missing supplied format.
	return std::includes(p_requested.storage_formats.begin(), p_requested.storage_formats.end(),
			p_compiled.storage_formats.begin(), p_compiled.storage_formats.end());
}

using Common = RenderingDeviceCommons;
std::optional<Stage> shader_stage(Common::ShaderStage p_stage) {
	switch (p_stage) {
		case Common::SHADER_STAGE_VERTEX:
			return Stage::VERTEX;
		case Common::SHADER_STAGE_FRAGMENT:
			return Stage::FRAGMENT;
		case Common::SHADER_STAGE_COMPUTE:
			return Stage::COMPUTE;
		default:
			return {};
	}
}

} // namespace

CompileKey::CompileKey(CompileOptions p_options) : options(std::move(p_options)) {
	for (auto *keys : { &options.raw_depth, &options.unfilterable_float }) {
		for (BindingKey &key : *keys) {
			key.role = Role::TEXTURE;
		}
		std::sort(keys->begin(), keys->end());
		keys->erase(std::unique(keys->begin(), keys->end()), keys->end());
	}
}

bool CompileKey::operator<(const CompileKey &p_other) const {
	const auto left = exact_fields(options);
	const auto right = exact_fields(p_other.options);
	return std::tie(left, options.storage_formats) < std::tie(right, p_other.options.storage_formats);
}

} // namespace godot::webgpu

std::shared_ptr<const godot::webgpu::PreparedShader> RenderingShaderContainerWebGPU::find_prepared_locked(const godot::webgpu::CompileKey &p_key) const {
	if (const auto cached = prepared.find(p_key); cached != prepared.end()) {
		return cached->second;
	}
	if (!p_key.options.storage_formats.empty() && !prepared.empty()) {
		godot::webgpu::CompileKey first = p_key;
		first.options.storage_formats.clear();
		for (auto it = prepared.lower_bound(first);
				it != prepared.end() && exact_fields(it->first.options) == exact_fields(p_key.options); ++it) {
			if (it->second->plan.ok() && contains_storage_formats(p_key.options, it->first.options)) {
				return it->second;
			}
		}
	}
	return {};
}

std::shared_ptr<const godot::webgpu::ImmutableShaderData> RenderingShaderContainerWebGPU::get_immutable_data() const {
	std::lock_guard<std::mutex> lock(immutable_data_mutex);
	if (immutable_data) {
		return immutable_data;
	}

	auto data = std::make_shared<godot::webgpu::ImmutableShaderData>();
	for (const Shader &shader : shaders) {
		const auto stage = shader_stage(shader.shader_stage);
		if (!stage || shader.code_decompressed_size % sizeof(uint32_t) || !shader.code_decompressed_size || shader.code_compressed_bytes.is_empty() ||
				(!shader.code_compression_flags && shader.code_compressed_bytes.size() != shader.code_decompressed_size)) {
			data->diagnostic = "Invalid SPIR-V stage in WebGPU shader container";
			break;
		}
		StageInput input{ *stage, std::vector<uint32_t>(shader.code_decompressed_size / sizeof(uint32_t)) };
		if (!decompress_code(shader.code_compressed_bytes.ptr(), shader.code_compressed_bytes.size(), shader.code_compression_flags,
				reinterpret_cast<uint8_t *>(input.spirv.data()), input.spirv.size() * sizeof(uint32_t))) {
			data->diagnostic = "Cannot decode WebGPU shader container bytecode";
			break;
		}
		data->stages.push_back(std::move(input));
	}
	immutable_data = data;
	return immutable_data;
}

uint32_t RenderingShaderContainerWebGPU::_format() const {
	// The 4.8 ReflectionData/ReflectionBindingData wire layout changed without a base version bump.
	// Reject old WebGPU containers before the base deserializer reads their reflection.
	return 0x32504757u; // WGP2 fourcc.
}

uint32_t RenderingShaderContainerWebGPU::_format_version() const {
	return SHADER_PLAN_VERSION;
}

bool RenderingShaderContainerWebGPU::_set_code_from_spirv(const ReflectShader &p_shader) {
	ERR_FAIL_COND_V_MSG(p_shader.has_physical_storage_buffer_addresses, false, "WebGPU does not support physical storage buffer addresses.");
	// Keep base-container reflection in logical RD formats. WGSL storage format
	// promotion only affects the prepared shader plan and WebGPU texture backing.
	for (const auto &stage : p_shader.shader_stages) {
		ERR_FAIL_COND_V_MSG(!shader_stage(stage.shader_stage), false, "The WebGPU backend supports only vertex, fragment and compute SPIR-V stages.");
	}
	{
		std::lock_guard<std::mutex> lock(prepared_mutex);
		prepared.clear();
	}
	{
		std::lock_guard<std::mutex> lock(immutable_data_mutex);
		immutable_data.reset();
	}
	shaders.resize(p_shader.shader_stages.size());
	for (uint32_t i = 0; i < p_shader.shader_stages.size(); ++i) {
		const auto &input = p_shader.shader_stages[i];
		Shader &output = shaders.write[i];
		output.shader_stage = input.shader_stage;
		output.code_compressed_bytes = input.spirv_data();
		output.code_compression_flags = 0;
		output.code_decompressed_size = output.code_compressed_bytes.size();
	}
	return true;
}

std::shared_ptr<const PreparedShader> RenderingShaderContainerWebGPU::prepare(const CompileOptions &p_options) const {
	CompileKey key(p_options);
	{
		std::lock_guard<std::mutex> lock(prepared_mutex);
		if (const auto cached = find_prepared_locked(key)) {
			return cached;
		}
	}
	const auto bytecode = get_immutable_data();
	ShaderPlan result;
	result.diagnostic = bytecode->diagnostic;
	if (result.ok()) {
		if (ensure_embedded_plan(key.options)) {
			std::lock_guard<std::mutex> lock(prepared_mutex);
			return find_prepared_locked(key);
		}
		result = compile_shader(bytecode->stages, key.options);
		if (result.ok()) {
			const std::string cache_key = godot::webgpu_shader_plan_cache::make_key(bytecode->stages, key.options);
			if (!cache_key.empty()) {
				godot::webgpu_shader_plan_cache::store_plan(cache_key, result);
			}
		}
	}
	auto value = std::make_shared<const PreparedShader>(PreparedShader{ std::move(result), key });
	std::lock_guard<std::mutex> lock(prepared_mutex);
	if (const auto cached = find_prepared_locked(key)) {
		return cached;
	}
	return prepared.emplace(std::move(key), std::move(value)).first->second;
}

bool RenderingShaderContainerWebGPU::ensure_embedded_plan(const CompileOptions &p_options) const {
	const CompileKey key(p_options);
	{
		std::lock_guard<std::mutex> lock(prepared_mutex);
		if (find_prepared_locked(key)) {
			return true;
		}
	}
	const auto bytecode = get_immutable_data();
	if (!bytecode->diagnostic.empty()) {
		return false;
	}
	const std::string cache_key = godot::webgpu_shader_plan_cache::make_key(bytecode->stages, key.options);
	if (!cache_key.empty()) {
		ShaderPlan cached;
		if (godot::webgpu_shader_plan_cache::lookup_plan(cache_key, cached)) {
			seed_verified_plan(key.options, std::move(cached));
			return true;
		}
	}
#ifdef WEBGPU_PRECOMPILED_SHADERS
	std::array<std::string, SHADER_STAGE_COUNT> hashes;
	for (const auto &stage : bytecode->stages) {
		uint8_t digest[32];
		const auto *data = reinterpret_cast<const uint8_t *>(stage.spirv.data());
		const Error err = CryptoCore::sha256(data, stage.spirv.size() * sizeof(uint32_t), digest);
		DEV_ASSERT(err == OK);
		(void)err;
		const CharString hex = String::hex_encode_buffer(digest, sizeof(digest)).ascii();
		hashes[static_cast<size_t>(stage.stage)] = hex.get_data();
	}
	CompileOptions compiled_options;
	ShaderPlan embedded_plan;
	if (godot::webgpu_shader_plan_cache::lookup_embedded_plan(hashes, key.options, compiled_options, embedded_plan)) {
		seed_verified_plan(compiled_options, std::move(embedded_plan));
		return true;
	}
#endif
	return false;
}

godot::webgpu::PrepareRequest RenderingShaderContainerWebGPU::acquire_prepare(const CompileOptions &p_options, bool p_allow_enqueue) const {
	const CompileKey key(p_options);
	std::lock_guard<std::mutex> lock(prepared_mutex);
	if (const auto cached = find_prepared_locked(key)) {
		return { {}, true, false, !cached->plan.ok() };
	}
	if (const auto in_flight = preparing.find(key); in_flight != preparing.end()) {
		return { in_flight->second, false };
	}
	if (!p_allow_enqueue) {
		return {};
	}
	auto state = std::make_shared<godot::webgpu::PrepareJobState>();
	preparing.emplace(key, state);
	return { std::move(state), false, true };
}

void RenderingShaderContainerWebGPU::complete_prepare(const CompileOptions &p_options, const std::shared_ptr<PrepareJobState> &p_state,
		std::shared_ptr<const PreparedShader> p_result) const {
	{
		std::lock_guard<std::mutex> lock(p_state->mutex);
		p_state->result = std::move(p_result);
		p_state->completed = true;
	}
	p_state->condition.notify_all();

	const CompileKey key(p_options);
	std::lock_guard<std::mutex> lock(prepared_mutex);
	if (const auto in_flight = preparing.find(key); in_flight != preparing.end() && in_flight->second == p_state) {
		preparing.erase(in_flight);
	}
}

std::shared_ptr<const PreparedShader> RenderingShaderContainerWebGPU::wait_prepare(const std::shared_ptr<PrepareJobState> &p_state) const {
	if (!p_state) {
		return {};
	}
	std::unique_lock<std::mutex> lock(p_state->mutex);
	p_state->condition.wait(lock, [&p_state]() { return p_state->completed; });
	return p_state->result;
}

void RenderingShaderContainerWebGPU::seed_verified_plan(const CompileOptions &p_options, ShaderPlan p_plan) const {
	ERR_FAIL_COND(!p_plan.ok() || p_plan.stages.empty());
	CompileKey key(p_options);
	auto value = std::make_shared<const PreparedShader>(PreparedShader{ std::move(p_plan), key });
	std::lock_guard<std::mutex> lock(prepared_mutex);
	prepared.try_emplace(std::move(key), std::move(value));
}

Ref<RenderingShaderContainer> RenderingShaderContainerFormatWebGPU::create_container() const {
	Ref<RenderingShaderContainerWebGPU> container;
	container.instantiate();
	return container;
}
