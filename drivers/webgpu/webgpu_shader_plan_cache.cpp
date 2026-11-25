#include "webgpu_shader_plan_cache.h"

#include "core/crypto/crypto_core.h"
#include "core/io/compression.h"
#include "core/os/mutex.h"
#include "core/templates/vector.h"
#include "core/version.h"

#include "rendering_shader_container_webgpu.h"

#ifdef WEBGPU_PRECOMPILED_SHADERS
#include "webgpu_shader_cache.gen.h"
#endif

#ifdef WEB_ENABLED
#include <emscripten/emscripten.h>

extern "C" {
int godot_js_shader_cache_take_count();
int godot_js_shader_cache_take_entry(int p_index, char *p_key, uint32_t p_key_capacity, uint8_t *p_data, uint32_t p_data_capacity, uint32_t *r_sizes);
void godot_js_shader_cache_put(const char *p_key, const uint8_t *p_data, uint32_t p_size);
}
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace godot::webgpu_shader_plan_cache {
namespace {

using godot::webgpu::BindingKey;
using godot::webgpu::BindingPlan;
using godot::webgpu::CompileKey;
using godot::webgpu::CompileOptions;
using godot::webgpu::FormatPlan;
using godot::webgpu::ShaderPlan;
using godot::webgpu::Stage;
using godot::webgpu::StageInput;
using godot::webgpu::SHADER_PLAN_VERSION;
using godot::webgpu::SHADER_STAGE_COUNT;

constexpr uint32_t CACHE_RECORD_VERSION = 1;
constexpr size_t MAX_CACHE_ENTRY_BYTES = 512 * 1024;
constexpr size_t MAX_CACHE_BYTES = 64 * 1024 * 1024;
constexpr size_t MAX_CACHE_KEY_BYTES = 8192;
constexpr size_t MAX_COLLECTION_COUNT = 1 << 20;
constexpr size_t MAX_STRING_BYTES = MAX_CACHE_ENTRY_BYTES;
constexpr char CACHE_MAGIC[] = "GDSHPLAN";
constexpr size_t CACHE_MAGIC_BYTES = sizeof(CACHE_MAGIC) - 1;

struct StageHashes {
	std::array<std::array<uint8_t, 32>, SHADER_STAGE_COUNT> bytes{};
	std::array<bool, SHADER_STAGE_COUNT> present{};
};

struct CacheState {
	Mutex mutex;
	std::unordered_map<std::string, Vector<uint8_t>> plans;
	std::vector<std::pair<std::string, Vector<uint8_t>>> pending_writes;
	size_t plan_bytes = 0;
	size_t pending_bytes = 0;
};

CacheState &cache_state() {
	static CacheState state;
	return state;
}

const std::string &compiler_fingerprint() {
#ifdef WEBGPU_PRECOMPILED_SHADERS
	// embedded::compiler hashes all WebGPU/Tint/SPIRV-Tools/glslang sources, so omitting the
	// volatile git commit hash lets precompiled project .wgslcache bundles stay valid across
	// unrelated engine commits while still invalidating on any compiler or plan-format change.
	static const std::string fingerprint = std::string(godot::webgpu::embedded::compiler) + ":plan-" + std::to_string(SHADER_PLAN_VERSION);
#else
	// The generated precompiled header supplies the source-level Tint hash when
	// enabled. The ordinary build still gets a distinct, versioned namespace.
	static const std::string fingerprint = "tint-source-tree:build-" + std::string(GODOT_VERSION_HASH) + ":plan-" + std::to_string(SHADER_PLAN_VERSION);
#endif
	return fingerprint;
}

const char *stage_name(Stage p_stage) {
	switch (p_stage) {
		case Stage::VERTEX: return "vertex";
		case Stage::FRAGMENT: return "fragment";
		case Stage::COMPUTE: return "compute";
	}
	return "invalid";
}

bool valid_stage(Stage p_stage) {
	return p_stage == Stage::VERTEX || p_stage == Stage::FRAGMENT || p_stage == Stage::COMPUTE;
}

bool valid_role(godot::webgpu::Role p_role) {
	return static_cast<uint8_t>(p_role) <= static_cast<uint8_t>(godot::webgpu::Role::PUSH_CONSTANT);
}

bool valid_sample_type(godot::webgpu::SampleType p_type) {
	return static_cast<uint8_t>(p_type) <= static_cast<uint8_t>(godot::webgpu::SampleType::UINT);
}

bool valid_sampler_type(godot::webgpu::SamplerType p_type) {
	return static_cast<uint8_t>(p_type) <= static_cast<uint8_t>(godot::webgpu::SamplerType::COMPARISON);
}

bool valid_image_access(godot::webgpu::ImageAccess p_access) {
	return static_cast<uint8_t>(p_access) <= static_cast<uint8_t>(godot::webgpu::ImageAccess::READ_WRITE);
}

bool valid_format_conversion(godot::webgpu::FormatConversion p_conversion) {
	return static_cast<uint8_t>(p_conversion) <= static_cast<uint8_t>(godot::webgpu::FormatConversion::FLOAT16);
}

bool valid_subgroup_lowering(godot::webgpu::SubgroupLowering p_lowering) {
	return static_cast<uint8_t>(p_lowering) <= static_cast<uint8_t>(godot::webgpu::SubgroupLowering::CLUSTER_RASTER);
}

void append_u8(std::vector<uint8_t> &r_bytes, uint8_t p_value) {
	r_bytes.push_back(p_value);
}

void append_u32(std::vector<uint8_t> &r_bytes, uint32_t p_value) {
	r_bytes.push_back(uint8_t(p_value));
	r_bytes.push_back(uint8_t(p_value >> 8));
	r_bytes.push_back(uint8_t(p_value >> 16));
	r_bytes.push_back(uint8_t(p_value >> 24));
}

bool append_size(std::vector<uint8_t> &r_bytes, size_t p_size) {
	if (p_size > std::numeric_limits<uint32_t>::max()) {
		return false;
	}
	append_u32(r_bytes, static_cast<uint32_t>(p_size));
	return true;
}

void append_raw(std::vector<uint8_t> &r_bytes, const void *p_data, size_t p_size) {
	const auto *bytes = static_cast<const uint8_t *>(p_data);
	r_bytes.insert(r_bytes.end(), bytes, bytes + p_size);
}

bool append_string(std::vector<uint8_t> &r_bytes, std::string_view p_value) {
	if (p_value.size() > MAX_STRING_BYTES || !append_size(r_bytes, p_value.size())) {
		return false;
	}
	append_raw(r_bytes, p_value.data(), p_value.size());
	return true;
}

void append_binding_key(std::string &r_key, const BindingKey &p_binding) {
	r_key += std::to_string(p_binding.set);
	r_key += '.';
	r_key += std::to_string(p_binding.binding);
	r_key += '.';
	r_key += std::to_string(p_binding.element);
	r_key += '.';
	r_key += std::to_string(static_cast<uint8_t>(p_binding.role));
}

void append_binding_list(std::string &r_key, const std::vector<BindingKey> &p_bindings) {
	r_key += '[';
	for (size_t i = 0; i < p_bindings.size(); ++i) {
		if (i) {
			r_key += ',';
		}
		append_binding_key(r_key, p_bindings[i]);
	}
	r_key += ']';
}

void append_binding_map(std::string &r_key, const std::map<BindingKey, uint32_t> &p_bindings) {
	r_key += '[';
	bool first = true;
	for (const auto &[binding, value] : p_bindings) {
		if (!first) {
			r_key += ',';
		}
		first = false;
		append_binding_key(r_key, binding);
		r_key += ':';
		r_key += std::to_string(value);
	}
	r_key += ']';
}

std::string hex_string(const uint8_t *p_bytes, size_t p_size) {
	static constexpr char hex[] = "0123456789abcdef";
	std::string result;
	result.resize(p_size * 2);
	for (size_t i = 0; i < p_size; ++i) {
		result[i * 2] = hex[p_bytes[i] >> 4];
		result[i * 2 + 1] = hex[p_bytes[i] & 0xf];
	}
	return result;
}

bool decode_hex(std::string_view p_hex, uint8_t *r_bytes, size_t p_size) {
	if (p_hex.size() != p_size * 2) {
		return false;
	}
	auto nibble = [](char p_char) -> int {
		if (p_char >= '0' && p_char <= '9') {
			return p_char - '0';
		}
		if (p_char >= 'a' && p_char <= 'f') {
			return p_char - 'a' + 10;
		}
		return -1;
	};
	for (size_t i = 0; i < p_size; ++i) {
		const int high = nibble(p_hex[i * 2]);
		const int low = nibble(p_hex[i * 2 + 1]);
		if (high < 0 || low < 0) {
			return false;
		}
		r_bytes[i] = uint8_t((high << 4) | low);
	}
	return true;
}

bool hash_stage(const StageInput &p_stage, std::array<uint8_t, 32> &r_hash) {
	const uint8_t *data = reinterpret_cast<const uint8_t *>(p_stage.spirv.data());
	return CryptoCore::sha256(data, p_stage.spirv.size() * sizeof(uint32_t), r_hash.data()) == OK;
}

bool parse_key_metadata(std::string_view p_key, StageHashes &r_hashes) {
	if (p_key.empty() || p_key.size() > MAX_CACHE_KEY_BYTES) {
		return false;
	}
	const std::string prefix = "v=" + std::to_string(SHADER_PLAN_VERSION) + ";compiler=" + compiler_fingerprint() + ";stages=";
	if (p_key.substr(0, prefix.size()) != prefix) {
		return false;
	}
	const size_t options_pos = p_key.find(";options=", prefix.size());
	if (options_pos == std::string_view::npos || options_pos == prefix.size()) {
		return false;
	}
	const std::string stages(p_key.substr(prefix.size(), options_pos - prefix.size()));
	size_t begin = 0;
	for (size_t index = 0; index < SHADER_STAGE_COUNT; ++index) {
		const size_t end = stages.find(',', begin);
		const size_t token_end = end == std::string::npos ? stages.size() : end;
		if (token_end <= begin) {
			return false;
		}
		const std::string_view token(stages.data() + begin, token_end - begin);
		const std::string name_prefix = std::string(stage_name(static_cast<Stage>(index))) + ':';
		if (token.substr(0, name_prefix.size()) != name_prefix) {
			return false;
		}
		const std::string_view digest = token.substr(name_prefix.size());
		if (digest == "-") {
			r_hashes.present[index] = false;
		} else {
			if (!decode_hex(digest, r_hashes.bytes[index].data(), r_hashes.bytes[index].size())) {
				return false;
			}
			r_hashes.present[index] = true;
		}
		if (end == std::string::npos) {
			if (index + 1 != SHADER_STAGE_COUNT) {
				return false;
			}
			begin = stages.size();
		} else {
			begin = end + 1;
		}
	}
	return begin == stages.size();
}

void append_options(std::string &r_key, const CompileOptions &p_options) {
	r_key += "spec=[";
	bool first = true;
	for (const auto &[id, value] : p_options.specialization) {
		if (!first) {
			r_key += ',';
		}
		first = false;
		r_key += std::to_string(id);
		r_key += ':';
		r_key += value ? std::to_string(*value) : "-";
	}
	r_key += "];raw=";
	append_binding_list(r_key, p_options.raw_depth);
	r_key += ";unfilterable=";
	append_binding_list(r_key, p_options.unfilterable_float);
	r_key += ";storage=";
	append_binding_map(r_key, p_options.storage_formats);
	r_key += ";atomic=";
	append_binding_map(r_key, p_options.atomic_images);
	r_key += ";immutable=";
	append_binding_map(r_key, p_options.immutable_samplers);
	r_key += ";flags=";
	r_key += p_options.uniform_memory_fences ? '1' : '0';
	r_key += p_options.texture_barrier ? '1' : '0';
	r_key += p_options.promote_narrow_storage ? '1' : '0';
	r_key += p_options.non_uniform_derivatives ? '1' : '0';
	r_key += p_options.flip_vertex_y ? '1' : '0';
	r_key += ";subgroup=";
	r_key += std::to_string(static_cast<uint8_t>(p_options.subgroup_lowering));
}

class Reader {
	const uint8_t *data = nullptr;
	size_t size = 0;
	size_t offset = 0;

public:
	Reader(const uint8_t *p_data, size_t p_size) : data(p_data), size(p_size) {}

	bool bytes(void *r_dst, size_t p_size) {
		if (offset > size || p_size > size - offset) {
			return false;
		}
		memcpy(r_dst, data + offset, p_size);
		offset += p_size;
		return true;
	}

	bool u8(uint8_t &r_value) {
		return bytes(&r_value, sizeof(r_value));
	}

	bool u32(uint32_t &r_value) {
		uint8_t raw[4];
		if (!bytes(raw, sizeof(raw))) {
			return false;
		}
		r_value = uint32_t(raw[0]) | (uint32_t(raw[1]) << 8) | (uint32_t(raw[2]) << 16) | (uint32_t(raw[3]) << 24);
		return true;
	}

	bool string(std::string &r_value, size_t p_max_size = MAX_STRING_BYTES) {
		uint32_t length = 0;
		if (!u32(length) || length > p_max_size || offset > size || length > size - offset) {
			return false;
		}
		r_value.assign(reinterpret_cast<const char *>(data + offset), length);
		offset += length;
		return true;
	}

	bool exhausted() const {
		return offset == size;
	}
};

bool write_binding_key(std::vector<uint8_t> &r_bytes, const BindingKey &p_key) {
	if (!valid_role(p_key.role)) {
		return false;
	}
	append_u32(r_bytes, p_key.set);
	append_u32(r_bytes, p_key.binding);
	append_u32(r_bytes, p_key.element);
	append_u8(r_bytes, static_cast<uint8_t>(p_key.role));
	return true;
}

bool read_binding_key(Reader &r_reader, BindingKey &r_key) {
	uint8_t role = 0;
	if (!r_reader.u32(r_key.set) || !r_reader.u32(r_key.binding) || !r_reader.u32(r_key.element) || !r_reader.u8(role) || !valid_role(godot::webgpu::Role(role))) {
		return false;
	}
	r_key.role = godot::webgpu::Role(role);
	return true;
}

bool write_format(std::vector<uint8_t> &r_bytes, const FormatPlan &p_format) {
	if (!valid_image_access(p_format.access) || !valid_sample_type(p_format.sample_type) || !valid_format_conversion(p_format.conversion)) {
		return false;
	}
	append_u32(r_bytes, p_format.logical_format);
	append_u32(r_bytes, p_format.physical_format);
	append_u32(r_bytes, p_format.dimension);
	append_u8(r_bytes, p_format.arrayed);
	append_u8(r_bytes, p_format.multisampled);
	append_u8(r_bytes, p_format.depth_only_view);
	append_u8(r_bytes, static_cast<uint8_t>(p_format.access));
	append_u8(r_bytes, static_cast<uint8_t>(p_format.sample_type));
	append_u8(r_bytes, static_cast<uint8_t>(p_format.conversion));
	append_u8(r_bytes, p_format.component_bits);
	append_u8(r_bytes, p_format.channels);
	append_u8(r_bytes, p_format.atomic_buffer);
	return true;
}

bool read_format(Reader &r_reader, FormatPlan &r_format) {
	uint8_t arrayed = 0, multisampled = 0, depth_only = 0, access = 0, sample_type = 0, conversion = 0, atomic_buffer = 0;
	if (!r_reader.u32(r_format.logical_format) || !r_reader.u32(r_format.physical_format) || !r_reader.u32(r_format.dimension) ||
			!r_reader.u8(arrayed) || !r_reader.u8(multisampled) || !r_reader.u8(depth_only) || !r_reader.u8(access) || !r_reader.u8(sample_type) ||
			!r_reader.u8(conversion) || !r_reader.u8(r_format.component_bits) || !r_reader.u8(r_format.channels) || !r_reader.u8(atomic_buffer) ||
			arrayed > 1 || multisampled > 1 || depth_only > 1 || atomic_buffer > 1) {
		return false;
	}
	r_format.arrayed = arrayed != 0;
	r_format.multisampled = multisampled != 0;
	r_format.depth_only_view = depth_only != 0;
	r_format.access = godot::webgpu::ImageAccess(access);
	r_format.sample_type = godot::webgpu::SampleType(sample_type);
	r_format.conversion = godot::webgpu::FormatConversion(conversion);
	r_format.atomic_buffer = atomic_buffer != 0;
	return valid_image_access(r_format.access) && valid_sample_type(r_format.sample_type) && valid_format_conversion(r_format.conversion);
}

bool serialize_plan(const std::string &p_key, const ShaderPlan &p_plan, Vector<uint8_t> &r_bytes) {
	StageHashes hashes;
	if (!parse_key_metadata(p_key, hashes)) {
		return false;
	}
	std::vector<uint8_t> bytes;
	bytes.reserve(4096);
	append_raw(bytes, CACHE_MAGIC, CACHE_MAGIC_BYTES);
	append_u32(bytes, CACHE_RECORD_VERSION);
	append_u32(bytes, SHADER_PLAN_VERSION);
	if (!append_string(bytes, compiler_fingerprint()) || !append_string(bytes, p_key)) {
		return false;
	}
	for (size_t i = 0; i < SHADER_STAGE_COUNT; ++i) {
		append_u8(bytes, hashes.present[i] ? 1 : 0);
		append_raw(bytes, hashes.bytes[i].data(), hashes.bytes[i].size());
	}

	if (p_plan.bindings.size() > MAX_COLLECTION_COUNT || !append_size(bytes, p_plan.bindings.size())) {
		return false;
	}
	for (const BindingPlan &binding : p_plan.bindings) {
		if (!write_binding_key(bytes, binding.key) || !valid_sampler_type(binding.sampler_type) || binding.aliases.size() > MAX_COLLECTION_COUNT) {
			return false;
		}
		append_u32(bytes, binding.group);
		append_u32(bytes, binding.binding);
		append_u8(bytes, binding.stages);
		append_u8(bytes, binding.read_only);
		append_u8(bytes, static_cast<uint8_t>(binding.sampler_type));
		if (!write_format(bytes, binding.format)) {
			return false;
		}
		if (!append_size(bytes, binding.aliases.size())) {
			return false;
		}
		for (const BindingKey &alias : binding.aliases) {
			if (!write_binding_key(bytes, alias)) {
				return false;
			}
		}
	}
	for (const auto &limit : p_plan.limits) {
		append_u32(bytes, limit.sampled_textures);
		append_u32(bytes, limit.samplers);
		append_u32(bytes, limit.storage_buffers);
		append_u32(bytes, limit.storage_textures);
		append_u32(bytes, limit.uniform_buffers);
	}
	append_u32(bytes, p_plan.push_constant.size);
	append_u8(bytes, p_plan.push_constant.stages);
	append_u32(bytes, p_plan.push_constant.group);
	append_u32(bytes, p_plan.push_constant.binding);
	append_u8(bytes, p_plan.uses_texture_barrier);
	if (p_plan.stages.size() > MAX_COLLECTION_COUNT || !append_size(bytes, p_plan.stages.size())) {
		return false;
	}
	for (const auto &stage : p_plan.stages) {
		if (!valid_stage(stage.stage) || stage.override_ids.size() > MAX_COLLECTION_COUNT) {
			return false;
		}
		append_u8(bytes, static_cast<uint8_t>(stage.stage));
		if (!append_string(bytes, stage.entry_point) || !append_string(bytes, stage.wgsl) || !append_size(bytes, stage.override_ids.size())) {
			return false;
		}
		for (uint32_t id : stage.override_ids) {
			append_u32(bytes, id);
		}
	}
	if (!append_string(bytes, p_plan.diagnostic) || bytes.size() > MAX_CACHE_ENTRY_BYTES) {
		return false;
	}
	r_bytes.resize(bytes.size());
	if (!bytes.empty()) {
		memcpy(r_bytes.ptrw(), bytes.data(), bytes.size());
	}
	return true;
}

bool deserialize_plan(const std::string &p_key, const Vector<uint8_t> &p_bytes, ShaderPlan &r_plan) {
	if (p_bytes.is_empty() || p_bytes.size() > static_cast<int>(MAX_CACHE_ENTRY_BYTES)) {
		return false;
	}
	Reader reader(p_bytes.ptr(), p_bytes.size());
	char magic[CACHE_MAGIC_BYTES];
	uint32_t record_version = 0;
	uint32_t plan_version = 0;
	std::string fingerprint;
	std::string stored_key;
	if (!reader.bytes(magic, sizeof(magic)) || memcmp(magic, CACHE_MAGIC, CACHE_MAGIC_BYTES) != 0 || !reader.u32(record_version) ||
			record_version != CACHE_RECORD_VERSION || !reader.u32(plan_version) || plan_version != SHADER_PLAN_VERSION ||
			!reader.string(fingerprint) || fingerprint != compiler_fingerprint() || !reader.string(stored_key) || stored_key != p_key) {
		return false;
	}
	StageHashes expected_hashes;
	StageHashes stored_hashes;
	if (!parse_key_metadata(p_key, expected_hashes)) {
		return false;
	}
	for (size_t i = 0; i < SHADER_STAGE_COUNT; ++i) {
		uint8_t present = 0;
		if (!reader.u8(present) || (present != 0 && present != 1) || !reader.bytes(stored_hashes.bytes[i].data(), stored_hashes.bytes[i].size()) ||
				present != (expected_hashes.present[i] ? 1 : 0) || memcmp(stored_hashes.bytes[i].data(), expected_hashes.bytes[i].data(), stored_hashes.bytes[i].size()) != 0) {
			return false;
		}
	}

	uint32_t count = 0;
	if (!reader.u32(count) || count > MAX_COLLECTION_COUNT) {
		return false;
	}
	r_plan = {};
	r_plan.bindings.reserve(count);
	for (uint32_t i = 0; i < count; ++i) {
		BindingPlan binding;
		uint8_t read_only = 0;
		uint8_t sampler_type = 0;
		uint32_t alias_count = 0;
		if (!read_binding_key(reader, binding.key) || !reader.u32(binding.group) || !reader.u32(binding.binding) || !reader.u8(binding.stages) ||
				!reader.u8(read_only) || !reader.u8(sampler_type) || read_only > 1 || !valid_sampler_type(godot::webgpu::SamplerType(sampler_type)) ||
				!read_format(reader, binding.format) || !reader.u32(alias_count) || alias_count > MAX_COLLECTION_COUNT) {
			return false;
		}
		binding.read_only = read_only != 0;
		binding.sampler_type = godot::webgpu::SamplerType(sampler_type);
		binding.aliases.resize(alias_count);
		for (BindingKey &alias : binding.aliases) {
			if (!read_binding_key(reader, alias)) {
				return false;
			}
		}
		r_plan.bindings.push_back(std::move(binding));
	}
	for (auto &limit : r_plan.limits) {
		if (!reader.u32(limit.sampled_textures) || !reader.u32(limit.samplers) || !reader.u32(limit.storage_buffers) ||
				!reader.u32(limit.storage_textures) || !reader.u32(limit.uniform_buffers)) {
			return false;
		}
	}
	if (!reader.u32(r_plan.push_constant.size) || !reader.u8(r_plan.push_constant.stages) || !reader.u32(r_plan.push_constant.group) ||
			!reader.u32(r_plan.push_constant.binding)) {
		return false;
	}
	uint8_t uses_texture_barrier = 0;
	if (!reader.u8(uses_texture_barrier) || uses_texture_barrier > 1) {
		return false;
	}
	r_plan.uses_texture_barrier = uses_texture_barrier != 0;
	if (!reader.u32(count) || count > MAX_COLLECTION_COUNT) {
		return false;
	}
	r_plan.stages.resize(count);
	std::array<bool, SHADER_STAGE_COUNT> seen_stages{};
	for (auto &stage : r_plan.stages) {
		uint8_t stage_id = 0;
		uint32_t override_count = 0;
		if (!reader.u8(stage_id) || stage_id >= SHADER_STAGE_COUNT || !reader.string(stage.entry_point) || !reader.string(stage.wgsl) ||
				!reader.u32(override_count) || override_count > MAX_COLLECTION_COUNT) {
			return false;
		}
		if (seen_stages[stage_id]) {
			return false;
		}
		seen_stages[stage_id] = true;
		stage.stage = Stage(stage_id);
		stage.override_ids.resize(override_count);
		for (uint32_t &id : stage.override_ids) {
			if (!reader.u32(id)) {
				return false;
			}
		}
	}
	if (!reader.string(r_plan.diagnostic) || !reader.exhausted()) {
		return false;
	}
	return true;
}

bool insert_record(const std::string &p_key, const Vector<uint8_t> &p_bytes, bool p_queue_write) {
	if (p_key.empty() || p_key.size() > MAX_CACHE_KEY_BYTES || p_bytes.is_empty() || p_bytes.size() > static_cast<int>(MAX_CACHE_ENTRY_BYTES)) {
		return false;
	}
	CacheState &state = cache_state();
	MutexLock lock(state.mutex);
	const auto existing = state.plans.find(p_key);
	const size_t old_size = existing == state.plans.end() ? 0 : existing->second.size();
	if (state.plan_bytes - old_size + p_bytes.size() > MAX_CACHE_BYTES) {
		return false;
	}
	if (existing != state.plans.end()) {
		existing->second = p_bytes;
	} else {
		state.plans.emplace(p_key, p_bytes);
	}
	state.plan_bytes = state.plan_bytes - old_size + p_bytes.size();
	if (!p_queue_write) {
		return true;
	}
	for (auto &pending : state.pending_writes) {
		if (pending.first == p_key) {
			state.pending_bytes = state.pending_bytes - pending.second.size() + p_bytes.size();
			pending.second = p_bytes;
			return true;
		}
	}
	if (state.pending_bytes + p_bytes.size() > MAX_CACHE_BYTES) {
		return false;
	}
	state.pending_bytes += p_bytes.size();
	state.pending_writes.emplace_back(p_key, p_bytes);
	return true;
}

void erase_record(const std::string &p_key) {
	CacheState &state = cache_state();
	MutexLock lock(state.mutex);
	const auto it = state.plans.find(p_key);
	if (it != state.plans.end()) {
		state.plan_bytes -= it->second.size();
		state.plans.erase(it);
	}
}

} // namespace

std::string make_key(const std::vector<StageInput> &p_stages, const CompileOptions &p_options) {
	std::array<std::string, SHADER_STAGE_COUNT> hashes;
	std::array<bool, SHADER_STAGE_COUNT> seen{};
	for (const StageInput &stage : p_stages) {
		if (!valid_stage(stage.stage)) {
			return {};
		}
		const size_t index = static_cast<size_t>(stage.stage);
		if (seen[index]) {
			return {};
		}
		seen[index] = true;
		std::array<uint8_t, 32> digest;
		if (!hash_stage(stage, digest)) {
			return {};
		}
		hashes[index] = hex_string(digest.data(), digest.size());
	}
	if (!valid_subgroup_lowering(p_options.subgroup_lowering)) {
		return {};
	}
	CompileKey normalized(p_options);
	const CompileOptions &options = normalized.options;
	std::string key = "v=" + std::to_string(SHADER_PLAN_VERSION) + ";compiler=" + compiler_fingerprint() + ";stages=";
	for (size_t i = 0; i < SHADER_STAGE_COUNT; ++i) {
		if (i) {
			key += ',';
		}
		key += stage_name(static_cast<Stage>(i));
		key += ':';
		if (hashes[i].empty()) {
			key += '-';
		} else {
			key += hashes[i];
		}
	}
	key += ";options=";
	append_options(key, options);
	return key.size() <= MAX_CACHE_KEY_BYTES ? key : std::string();
}

bool lookup_plan(const std::string &p_key, ShaderPlan &r_out) {
	if (p_key.empty() || p_key.size() > MAX_CACHE_KEY_BYTES) {
		return false;
	}
	Vector<uint8_t> bytes;
	CacheState &state = cache_state();
	{
		MutexLock lock(state.mutex);
		const auto it = state.plans.find(p_key);
		if (it == state.plans.end()) {
			return false;
		}
		bytes = it->second;
	}
	if (deserialize_plan(p_key, bytes, r_out)) {
		return true;
	}
	erase_record(p_key);
	return false;
}

#ifdef WEBGPU_PRECOMPILED_SHADERS
namespace {

struct EmbeddedEntry {
	std::array<std::string, SHADER_STAGE_COUNT> sha256;
	CompileOptions options;
	std::string key;
	Vector<uint8_t> record;
};

auto embedded_exact_fields(const CompileOptions &p) {
	return std::tie(p.specialization, p.raw_depth, p.unfilterable_float, p.atomic_images, p.immutable_samplers,
			p.uniform_memory_fences, p.texture_barrier, p.promote_narrow_storage, p.non_uniform_derivatives, p.flip_vertex_y, p.subgroup_lowering);
}

bool embedded_contains_storage_formats(const CompileOptions &p_requested, const CompileOptions &p_compiled) {
	return std::includes(p_requested.storage_formats.begin(), p_requested.storage_formats.end(),
			p_compiled.storage_formats.begin(), p_compiled.storage_formats.end());
}

const std::vector<EmbeddedEntry> &embedded_entries() {
	static std::vector<EmbeddedEntry> entries;
	static std::once_flag init_once;
	std::call_once(init_once, []() {
		if (godot::webgpu::embedded::raw_size < 12) {
			return;
		}
		Vector<uint8_t> raw;
		if (raw.resize(godot::webgpu::embedded::raw_size) != OK) {
			return;
		}
		const int64_t decoded = Compression::decompress(
				raw.ptrw(), raw.size(),
				godot::webgpu::embedded::compressed_blob,
				sizeof(godot::webgpu::embedded::compressed_blob),
				Compression::MODE_DEFLATE);
		if (decoded != raw.size() || memcmp(raw.ptr(), "GDWGEMB1", 8) != 0) {
			return;
		}

		size_t pos = 8;
		const size_t total = static_cast<size_t>(raw.size());
		const uint8_t *buf = raw.ptr();

		auto read_u8 = [&](uint8_t &r_val) -> bool {
			if (pos + 1 > total) {
				return false;
			}
			r_val = buf[pos++];
			return true;
		};
		auto read_u32 = [&](uint32_t &r_val) -> bool {
			if (pos + 4 > total) {
				return false;
			}
			r_val = uint32_t(buf[pos]) | (uint32_t(buf[pos + 1]) << 8) | (uint32_t(buf[pos + 2]) << 16) | (uint32_t(buf[pos + 3]) << 24);
			pos += 4;
			return true;
		};
		auto read_binding_key = [&](BindingKey &r_key) -> bool {
			uint8_t role = 0;
			if (!read_u32(r_key.set) || !read_u32(r_key.binding) || !read_u32(r_key.element) || !read_u8(role)) {
				return false;
			}
			r_key.role = static_cast<godot::webgpu::Role>(role);
			return valid_role(r_key.role);
		};

		uint32_t count = 0;
		if (!read_u32(count) || count > 65536) {
			return;
		}
		entries.reserve(count);
		for (uint32_t i = 0; i < count; ++i) {
			EmbeddedEntry entry;
			for (size_t s = 0; s < SHADER_STAGE_COUNT; ++s) {
				uint8_t present = 0;
				if (!read_u8(present)) {
					entries.clear();
					return;
				}
				if (present) {
					if (pos + 32 > total) {
						entries.clear();
						return;
					}
					entry.sha256[s] = hex_string(buf + pos, 32);
					pos += 32;
				}
			}

			uint8_t flags = 0;
			uint8_t subgroup = 0;
			if (!read_u8(flags) || !read_u8(subgroup)) {
				entries.clear();
				return;
			}
			CompileOptions opts;
			opts.uniform_memory_fences = (flags & (1u << 0)) != 0;
			opts.texture_barrier = (flags & (1u << 1)) != 0;
			opts.promote_narrow_storage = (flags & (1u << 2)) != 0;
			opts.non_uniform_derivatives = (flags & (1u << 3)) != 0;
			opts.flip_vertex_y = (flags & (1u << 4)) != 0;
			opts.subgroup_lowering = static_cast<godot::webgpu::SubgroupLowering>(subgroup);

			uint32_t n = 0;
			if (!read_u32(n) || n > 4096) {
				entries.clear();
				return;
			}
			for (uint32_t j = 0; j < n; ++j) {
				uint32_t id = 0;
				uint8_t has_bits = 0;
				uint32_t bits = 0;
				if (!read_u32(id) || !read_u8(has_bits) || !read_u32(bits)) {
					entries.clear();
					return;
				}
				if (has_bits) {
					opts.specialization[id] = bits;
				}
			}

			if (!read_u32(n) || n > 4096) {
				entries.clear();
				return;
			}
			opts.raw_depth.reserve(n);
			for (uint32_t j = 0; j < n; ++j) {
				BindingKey bk;
				if (!read_binding_key(bk)) {
					entries.clear();
					return;
				}
				opts.raw_depth.push_back(bk);
			}

			if (!read_u32(n) || n > 4096) {
				entries.clear();
				return;
			}
			opts.unfilterable_float.reserve(n);
			for (uint32_t j = 0; j < n; ++j) {
				BindingKey bk;
				if (!read_binding_key(bk)) {
					entries.clear();
					return;
				}
				opts.unfilterable_float.push_back(bk);
			}

			if (!read_u32(n) || n > 4096) {
				entries.clear();
				return;
			}
			for (uint32_t j = 0; j < n; ++j) {
				BindingKey bk;
				uint32_t fmt = 0;
				if (!read_binding_key(bk) || !read_u32(fmt)) {
					entries.clear();
					return;
				}
				opts.storage_formats[bk] = fmt;
			}

			if (!read_u32(n) || n > 4096) {
				entries.clear();
				return;
			}
			for (uint32_t j = 0; j < n; ++j) {
				BindingKey bk;
				uint32_t fmt = 0;
				if (!read_binding_key(bk) || !read_u32(fmt)) {
					entries.clear();
					return;
				}
				opts.atomic_images[bk] = fmt;
			}

			if (!read_u32(n) || n > 4096) {
				entries.clear();
				return;
			}
			for (uint32_t j = 0; j < n; ++j) {
				BindingKey bk;
				uint32_t equiv = 0;
				if (!read_binding_key(bk) || !read_u32(equiv)) {
					entries.clear();
					return;
				}
				opts.immutable_samplers[bk] = equiv;
			}

			entry.options = CompileKey(opts).options;

			uint32_t key_len = 0;
			uint32_t rec_len = 0;
			if (!read_u32(key_len) || !read_u32(rec_len) || pos + key_len + rec_len > total) {
				entries.clear();
				return;
			}
			entry.key.assign(reinterpret_cast<const char *>(buf + pos), key_len);
			pos += key_len;
			entry.record.resize(rec_len);
			memcpy(entry.record.ptrw(), buf + pos, rec_len);
			pos += rec_len;

			entries.push_back(std::move(entry));
		}
	});
	return entries;
}

} // namespace
#endif

bool lookup_embedded_plan(const std::array<std::string, SHADER_STAGE_COUNT> &p_hashes,
		const CompileOptions &p_options, CompileOptions &r_compiled_options, ShaderPlan &r_out) {
#ifdef WEBGPU_PRECOMPILED_SHADERS
	const CompileKey requested(p_options);
	for (const EmbeddedEntry &entry : embedded_entries()) {
		if (p_hashes[0] != entry.sha256[0] || p_hashes[1] != entry.sha256[1] || p_hashes[2] != entry.sha256[2]) {
			continue;
		}
		if (embedded_exact_fields(requested.options) == embedded_exact_fields(entry.options) &&
				embedded_contains_storage_formats(requested.options, entry.options)) {
			if (deserialize_plan(entry.key, entry.record, r_out)) {
				r_compiled_options = entry.options;
				return true;
			}
		}
	}
#else
	(void)p_hashes;
	(void)p_options;
	(void)r_compiled_options;
	(void)r_out;
#endif
	return false;
}

void store_plan(const std::string &p_key, const ShaderPlan &p_plan) {
	if (!p_plan.ok() || p_plan.stages.empty()) {
		return;
	}
	Vector<uint8_t> bytes;
	if (!serialize_plan(p_key, p_plan, bytes)) {
		return;
	}
	insert_record(p_key, bytes, true);
}

void install_record(const std::string &p_key, const uint8_t *p_data, uint32_t p_size) {
	if (!p_data || p_size == 0 || p_size > MAX_CACHE_ENTRY_BYTES || p_key.size() > MAX_CACHE_KEY_BYTES) {
		return;
	}
	Vector<uint8_t> bytes;
	bytes.resize(p_size);
	memcpy(bytes.ptrw(), p_data, p_size);
	ShaderPlan ignored;
	if (!deserialize_plan(p_key, bytes, ignored)) {
		return;
	}
	insert_record(p_key, bytes, false);
}

void hydrate_from_js() {
#ifdef WEB_ENABLED
	static std::atomic_bool hydrated = false;
	if (hydrated.exchange(true)) {
		return;
	}
	const int count = godot_js_shader_cache_take_count();
	if (count <= 0) {
		return;
	}
	std::vector<char> key(MAX_CACHE_KEY_BYTES + 1);
	Vector<uint8_t> bytes;
	bytes.resize(MAX_CACHE_ENTRY_BYTES);
	for (int i = 0; i < count; ++i) {
		uint32_t sizes[2] = {};
		if (!godot_js_shader_cache_take_entry(i, key.data(), key.size(), bytes.ptrw(), MAX_CACHE_ENTRY_BYTES, sizes)) {
			continue;
		}
		if (sizes[0] == 0 || sizes[0] > MAX_CACHE_KEY_BYTES || sizes[1] == 0 || sizes[1] > MAX_CACHE_ENTRY_BYTES) {
			continue;
		}
		key[sizes[0]] = '\0';
		install_record(std::string(key.data(), sizes[0]), bytes.ptr(), sizes[1]);
	}
#endif
}

void flush_pending_writes() {
	CacheState &state = cache_state();
	std::vector<std::pair<std::string, Vector<uint8_t>>> pending;
	{
		MutexLock lock(state.mutex);
		pending.swap(state.pending_writes);
		state.pending_bytes = 0;
	}
#ifdef WEB_ENABLED
	for (const auto &entry : pending) {
		godot_js_shader_cache_put(entry.first.c_str(), entry.second.ptr(), entry.second.size());
	}
#else
	(void)pending;
#endif
}

} // namespace godot::webgpu_shader_plan_cache

#ifdef WEB_ENABLED
extern "C" EMSCRIPTEN_KEEPALIVE void godot_webgpu_shader_cache_install(const char *p_key, const uint8_t *p_data, uint32_t p_size) {
#else
extern "C" void godot_webgpu_shader_cache_install(const char *p_key, const uint8_t *p_data, uint32_t p_size) {
#endif
	if (!p_key) {
		return;
	}
	godot::webgpu_shader_plan_cache::install_record(std::string(p_key), p_data, p_size);
}

namespace godot::webgpu {

void webgpu_flush_shader_cache_writes() {
	webgpu_shader_plan_cache::flush_pending_writes();
}

} // namespace godot::webgpu
