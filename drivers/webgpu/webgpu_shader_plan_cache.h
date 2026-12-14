#pragma once

#include "webgpu_shader_plan.h"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace godot::webgpu_shader_plan_cache {

// Same fourcc as RenderingShaderContainerWebGPU::_format(), independent of GDWGCACH's wire version.
inline constexpr std::string_view CONTAINER_TAG = "WGP2";

// The key is derived from the normalized CompileKey and the source SPIR-V.
// An empty key means that the source contained an invalid or duplicate stage.
std::string make_key(const std::vector<webgpu::StageInput> &p_stages, const webgpu::CompileOptions &p_options);

// These functions are safe to call from worker threads. They never call into
// JavaScript; IndexedDB work is deferred to flush_pending_writes().
bool lookup_plan(const std::string &p_key, webgpu::ShaderPlan &r_out);
bool lookup_embedded_plan(const std::array<std::string, webgpu::SHADER_STAGE_COUNT> &p_hashes,
		const webgpu::CompileOptions &p_options, webgpu::CompileOptions &r_compiled_options, webgpu::ShaderPlan &r_out);
void store_plan(const std::string &p_key, const webgpu::ShaderPlan &p_plan);

// Must be called once by the browser owner thread after Module has been
// initialized and before setup2 starts. The JS preload is copied into RAM.
void hydrate_from_js();

// Must only be called by the browser owner thread. It drains the pending write
// queue and invokes the asynchronous JS IndexedDB bridge.
void flush_pending_writes();

} // namespace godot::webgpu_shader_plan_cache

namespace godot::webgpu {

uint32_t webgpu_pending_shader_prepares();
uint32_t webgpu_completed_shader_prepares();
uint32_t webgpu_total_shader_prepares();
void webgpu_flush_shader_cache_writes();
void webgpu_pump_prewarm(uint32_t p_max_kicks = 12);
uint32_t webgpu_pending_async_pipelines();
uint32_t webgpu_prewarm_queue_size();

} // namespace godot::webgpu

extern "C" {
void godot_webgpu_shader_cache_install(const char *p_key, const uint8_t *p_data, uint32_t p_size);
}
