#pragma once

#include "webgpu_shader_resources.h"

#include "core/templates/a_hash_map.h"

#include <cstdint>
#include <cstring>
#include <utility>

#if defined(WEB_ENABLED) && !defined(__wasm64__)
static_assert(sizeof(uintptr_t) == 4);
static_assert(sizeof(WGPURenderPassEncoder) == sizeof(uintptr_t));
static_assert(sizeof(WGPURenderPipeline) == sizeof(uintptr_t));
static_assert(sizeof(WGPUBindGroup) == sizeof(uintptr_t));
static_assert(sizeof(WGPUBuffer) == sizeof(uintptr_t));
extern "C" void godot_webgpu_replay_render_pass(WGPURenderPassEncoder p_pass, const uint32_t *p_words, uint32_t p_word_count);
#endif

namespace godot::webgpu {

#if defined(WEB_ENABLED) && !defined(__wasm64__)
inline constexpr bool render_batch_enabled = true;
#else
inline constexpr bool render_batch_enabled = false;
#endif

enum RenderBatchOp : uint32_t {
	OP_SET_PIPELINE = 1,
	OP_SET_BIND_GROUP,
	OP_SET_VERTEX_BUFFER,
	OP_SET_INDEX_BUFFER,
	OP_SET_VIEWPORT,
	OP_SET_SCISSOR,
	OP_SET_BLEND_CONSTANT,
	OP_SET_STENCIL_REF,
	OP_DRAW,
	OP_DRAW_INDEXED,
	OP_DRAW_INDIRECT,
	OP_DRAW_INDEXED_INDIRECT,
};

struct PushPage : GpuUse {
	std::shared_ptr<BufferResource> gpu;
	std::vector<uint8_t> bytes;
	uint32_t used = 0;
};

struct Fence {
	SubmitSerial serial = 0;
	std::vector<std::shared_ptr<BufferResource>> downloads;
};

struct TimestampCapture : GpuUse {
	QuerySetHandle queries;
	BufferHandle resolve;
	std::shared_ptr<BufferResource> download;
	uint32_t count = 0;
};
struct TimestampPool {
	uint32_t capacity = 0;
	std::shared_ptr<TimestampCapture> latest;
};

struct VertexBufferBinding {
	std::shared_ptr<BufferResource> buffer;
	uint64_t offset = 0;
	uint32_t frame = 0;
};

struct ActiveBufferBinding {
	WGPUBuffer buffer = nullptr;
	uint64_t offset = 0;
	uint64_t size = 0;
	bool operator==(const ActiveBufferBinding &p_other) const {
		return buffer == p_other.buffer && offset == p_other.offset && size == p_other.size;
	}
};

struct ActiveIndexBinding {
	ActiveBufferBinding buffer;
	WGPUIndexFormat format = WGPUIndexFormat_Undefined;
	bool operator==(const ActiveIndexBinding &p_other) const {
		return buffer == p_other.buffer && format == p_other.format;
	}
};

struct ActiveBindGroup {
	WGPUBindGroup handle = nullptr;
	std::vector<uint32_t> offsets;
};

struct CommandRecording {
	static constexpr size_t RENDER_BATCH_INITIAL_CAPACITY = 4096;

	CommandEncoderHandle encoder;
	CommandBufferHandle finished;
	RenderPassEncoderHandle render;
	ComputePassEncoderHandle compute;
	std::shared_ptr<RenderPassLayout> layout;
	std::shared_ptr<FramebufferResource> framebuffer;
	std::vector<RDD::RenderPassClearValue> clear_values;
	std::vector<bool> attachment_started;
	uint32_t subpass = 0;
	uint32_t render_samples = 1;
	Rect2i area, viewport, scissor;
	UsageScope scope, attachments;
	uint64_t render_scope_epoch = 0;
	std::shared_ptr<PipelineResource> pipeline;
	// Resolved descriptors are independent of encoder state. A new pass must still
	// apply and validate them against its own accumulated usages and attachments.
	std::shared_ptr<PipelineResource> resolved_pipeline;
	LogicalUniformSets sets;
	std::array<uint32_t, Rdc::MAX_UNIFORM_SETS> frames{};
	uint32_t changed_sets = 0;
	bool push_binding_changed = false;
	std::vector<VertexBufferBinding> vertex;
	VertexBufferBinding index;
	WGPUIndexFormat index_format = WGPUIndexFormat_Undefined;
	std::optional<Color> blend;
	std::array<uint8_t, MAX_PUSH_CONSTANT_BYTES> push_data{};
	PushConstantSlice push;
	std::vector<std::shared_ptr<PushPage>> push_pages;
	std::vector<std::shared_ptr<BufferResource>> downloads;
	std::vector<ReadbackTicket> tickets;
	std::map<TimestampPool *, std::shared_ptr<TimestampCapture>> timestamps;
	std::vector<std::string> labels;
	UseList uses;
	AHashMap<const GpuUse *, uint64_t> referenced; // Zero or the last render usage scope epoch.
	BindGroupScratch bind_group_scratch;
	std::vector<PhysicalBindGroup> draw_groups;
	WGPURenderPipeline active_render_pipeline = nullptr;
	WGPUComputePipeline active_compute_pipeline = nullptr;
	// Actual slot extent, even when a utility draw invalidates the cached state below.
	uint32_t bound_render_groups = 0, bound_render_vertices = 0;
	std::vector<ActiveBindGroup> active_bind_groups;
	std::optional<Rect2i> active_viewport, active_scissor;
	std::optional<Color> active_blend;
	std::optional<uint32_t> active_stencil_reference;
	std::vector<ActiveBufferBinding> active_vertex_buffers;
	ActiveIndexBinding active_index_buffer;
	std::vector<uint32_t> render_batch;
	double record_start_ms = -1.0;

	void reset();

	inline void emit_u32(uint32_t p_value) {
		render_batch.push_back(p_value);
	}
	inline void emit_f32(float p_value) {
		uint32_t bits;
		std::memcpy(&bits, &p_value, sizeof(bits));
		emit_u32(bits);
	}
	inline void emit_u64(uint64_t p_value) {
		emit_u32(static_cast<uint32_t>(p_value));
		emit_u32(static_cast<uint32_t>(p_value >> 32));
	}
	inline void emit_ptr(const void *p_value) {
		emit_u32(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p_value)));
	}
	void flush_render_batch();

	void open_render(VectorView<RDD::AttachmentClear> p_clears = {});
	void end_render();
	void open_compute();
	void end_compute();
	void outside_pass();
	void reset_encoder_state();
	void trim_render_slots(uint32_t p_groups, uint32_t p_vertices, uint32_t p_limit);
	// operator[] inserts a zero epoch. The reference is valid only until the
	// next insertion; consume it before retaining a group's child resources.
	std::pair<uint64_t &, bool> reference(const GpuUse *p_use) {
		const uint32_t before = referenced.size();
		uint64_t &epoch = referenced[p_use];
		return { epoch, referenced.size() != before };
	}
	template <typename T>
	void keep(const std::shared_ptr<T> &p_use) {
		if (reference(p_use.get()).second) {
			uses.push_back(p_use);
		}
	}
	bool scoped(const GpuUse *p_use) const {
		const uint64_t *epoch = referenced.getptr(p_use);
		return epoch && *epoch == render_scope_epoch;
	}
	void keep_render_read(const std::shared_ptr<BufferResource> &p_buffer);
	void keep_bind_group(const std::shared_ptr<BindGroupResource> &p_group, bool p_render);
	void download(const std::shared_ptr<BufferResource> &p_buffer);
};

struct CommandPool {
	std::vector<std::unique_ptr<CommandRecording>> buffers;
};

inline CommandRecording &recording(const DeviceState &p_state, RDD::CommandBufferID p_id) {
	p_state.assert_owner();
	DEV_ASSERT(p_id);
	return *reinterpret_cast<CommandRecording *>(p_id.id);
}

inline WGPUColor wg_color(const Color &p_color) {
	return { p_color.r, p_color.g, p_color.b, p_color.a };
}

TextureViewHandle single_attachment(const TextureResource &p_texture, uint32_t p_mip, uint32_t p_layer, WGPUTextureAspect p_aspect = WGPUTextureAspect_All);
std::shared_ptr<BufferResource> make_transfer_buffer(DeviceState &p_state, uint64_t p_size, WGPUBufferUsage p_usage, bool p_mapped = false);

} // namespace godot::webgpu
