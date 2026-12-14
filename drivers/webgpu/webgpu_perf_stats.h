#pragma once

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <type_traits>

#ifdef WEB_ENABLED
#include <emscripten/emscripten.h>
#endif

namespace godot::webgpu {

// Cached flag: initialize on the browser owner thread (e.g. via webgpu_perf_init_owner()).
// Worker pthreads only read the atomic flag and never invoke EM_ASM.
inline std::atomic<int8_t> webgpu_perf_enabled_cache{-1};
inline std::atomic<uint64_t> webgpu_perf_worker_tint_us{0};
inline std::atomic<uint64_t> webgpu_perf_worker_tint_calls{0};
inline std::atomic<uint32_t> webgpu_perf_worker_count{0};
inline std::atomic<uint64_t> webgpu_perf_buffer_bytes{0};
inline std::atomic<uint64_t> webgpu_perf_texture_bytes{0};
// Recipe creation can run on workers; frame counters themselves are owner-only.
inline std::atomic<bool> webgpu_perf_first_frame_started{false};

inline bool webgpu_perf_init_owner() {
	int8_t v = webgpu_perf_enabled_cache.load(std::memory_order_acquire);
	if (v >= 0) {
		return v != 0;
	}
#ifdef WEB_ENABLED
	const int8_t enabled = EM_ASM_INT({
		return (typeof location !== 'undefined' && new URLSearchParams(location.search).get('webgpu_perf') === '1') ? 1 : 0;
	}) ? 1 : 0;
#else
	const int8_t enabled = 0;
#endif
	webgpu_perf_enabled_cache.store(enabled, std::memory_order_release);
	return enabled != 0;
}

inline bool webgpu_perf_is_enabled() {
	int8_t v = webgpu_perf_enabled_cache.load(std::memory_order_acquire);
	if (v >= 0) {
		return v != 0;
	}
#ifdef THREADS_ENABLED
	// Avoid invoking EM_ASM from a worker thread before owner initialization.
	return false;
#else
	return webgpu_perf_init_owner();
#endif
}

inline void webgpu_perf_add_worker_tint_us(uint64_t p_us) {
	if (webgpu_perf_enabled_cache.load(std::memory_order_relaxed) == 1) {
		webgpu_perf_worker_tint_us.fetch_add(p_us, std::memory_order_relaxed);
		webgpu_perf_worker_tint_calls.fetch_add(1, std::memory_order_relaxed);
	}
}

inline void webgpu_perf_set_worker_count(uint32_t p_workers) {
	webgpu_perf_worker_count.store(p_workers, std::memory_order_relaxed);
}

// One inventory for per-tick work, its sum, and its per-tick maximum.
#define WEBGPU_PERF_COUNTERS(m_field) \
	m_field(uint64_t, draws) \
	m_field(uint64_t, dispatches) \
	m_field(uint64_t, render_passes) \
	m_field(uint64_t, render_pass_splits_alias) \
	m_field(uint64_t, render_pass_splits_other) \
	m_field(uint64_t, compute_passes) \
	m_field(uint64_t, write_buffer_calls) \
	m_field(uint64_t, write_buffer_bytes) \
	m_field(uint64_t, push_write_calls) \
	m_field(uint64_t, push_write_bytes) \
	m_field(uint64_t, tint_calls) \
	m_field(double, tint_ms) \
	m_field(uint64_t, worker_tint_calls) \
	m_field(double, worker_tint_ms) \
	m_field(uint64_t, shader_module_calls) \
	m_field(double, shader_module_ms) \
	m_field(double, module_ms) \
	m_field(uint64_t, render_pso_calls) \
	m_field(double, render_pso_ms) \
	m_field(uint64_t, rpso_late) \
	m_field(uint64_t, rpso_queued) \
	m_field(uint64_t, rpso_inflight) \
	m_field(uint64_t, rpso_spec) \
	m_field(uint64_t, rpso_image) \
	m_field(uint64_t, async_pso_kicks) \
	m_field(uint64_t, async_pso_done) \
	m_field(uint64_t, compute_pso_calls) \
	m_field(double, compute_pso_ms) \
	m_field(double, cull_ms) \
	m_field(double, shadow_ms) \
	m_field(double, rlist_ms) \
	m_field(double, cluster_ms) \
	m_field(double, record_ms) \
	m_field(double, draw_prep_ms) \
	m_field(double, js_replay_ms) \
	m_field(double, pass_ms) \
	m_field(double, submit_ms) \
	m_field(double, prewarm_ms) \
	m_field(double, raf_gap_ms) \
	m_field(uint64_t, bg_lookups) \
	m_field(uint64_t, upgrade_count) \
	m_field(uint64_t, upgrade_bytes) \
	m_field(uint64_t, buffer_creates) \
	m_field(uint64_t, texture_creates) \
	m_field(uint64_t, bind_group_creates)

struct WebGPUPerfCounters {
#define WEBGPU_PERF_DECLARE(m_type, m_name) m_type m_name;
	WEBGPU_PERF_COUNTERS(WEBGPU_PERF_DECLARE)
#undef WEBGPU_PERF_DECLARE
};

struct WebGPUPerfFrame {
	WebGPUPerfCounters work;
	double raf_start_ms, iter_ms, pack_upgrade_ms, submit_to_done_ms;
	bool admitted, busy_serial, busy_map;
};

struct WebGPUPerfWindow {
	WebGPUPerfCounters sum, max;
	uint64_t raf_ticks, admitted_iters, skipped_serial_busy, skipped_map_busy, work_done_callbacks;
	double sum_iter_ms, max_iter_ms, sum_upgrade_ms, max_upgrade_ms, sum_submit_done_ms, max_submit_done_ms;
};

enum class WebGPUPerfBusy { SERIAL, MAP };

struct WebGPUPerfStats {
	WebGPUPerfFrame frame;
	WebGPUPerfWindow window;
	double window_start_ms, last_raf_end_ms;
	WebGPUPerfBusy last_busy; // Consumed only when the admission poll itself returns ERR_BUSY.
	bool armed, in_raf;
};

static_assert(std::is_trivial_v<WebGPUPerfStats> && std::is_standard_layout_v<WebGPUPerfStats>);
inline WebGPUPerfStats webgpu_perf_stats{}; // One instance across TUs; browser device owner thread only.

// No clock imports outside measured RAF callbacks. Time groups of operations,
// never individual bindings, dynamic offsets, or words in the replay stream.
inline double webgpu_perf_start_ms() {
#ifdef WEB_ENABLED
	if (webgpu_perf_stats.in_raf && webgpu_perf_is_enabled()) {
		return emscripten_get_now();
	}
#endif
	return -1.0;
}

inline void webgpu_perf_finish_ms(double p_start, double &r_total) {
#ifdef WEB_ENABLED
	if (p_start >= 0.0) {
		r_total += emscripten_get_now() - p_start;
	}
#endif
}

struct WebGPUPerfTimer {
	double &total;
	double start = webgpu_perf_start_ms();
	explicit WebGPUPerfTimer(double &r_total) : total(r_total) {}
	~WebGPUPerfTimer() { webgpu_perf_finish_ms(start, total); }
};

void webgpu_perf_install_raf_hooks();

inline void webgpu_perf_on_raf_begin(double p_now_ms) {
	auto &s = webgpu_perf_stats;
	const double last_done_ms = s.frame.submit_to_done_ms;
	s.frame = {};
	s.frame.raf_start_ms = p_now_ms;
	if (s.last_raf_end_ms > 0.0) {
		s.frame.work.raf_gap_ms = p_now_ms - s.last_raf_end_ms;
	}
	s.frame.submit_to_done_ms = last_done_ms;
	s.in_raf = true;
}

inline void webgpu_perf_on_work_done(double p_latency_ms) {
	// Spontaneous completions usually land between ticks. Do not count one sample per frame.
	auto &s = webgpu_perf_stats;
	s.frame.submit_to_done_ms = p_latency_ms;
	s.window.work_done_callbacks++;
	s.window.sum_submit_done_ms += p_latency_ms;
	s.window.max_submit_done_ms = std::max(s.window.max_submit_done_ms, p_latency_ms);
}

inline void webgpu_perf_accumulate(WebGPUPerfWindow &w, const WebGPUPerfFrame &f) {
	w.raf_ticks++;
	w.admitted_iters += f.admitted;
	w.skipped_serial_busy += f.busy_serial;
	w.skipped_map_busy += f.busy_map;
	w.sum_iter_ms += f.iter_ms;
	w.max_iter_ms = std::max(w.max_iter_ms, f.iter_ms);
	w.sum_upgrade_ms += f.pack_upgrade_ms;
	w.max_upgrade_ms = std::max(w.max_upgrade_ms, f.pack_upgrade_ms);
#define WEBGPU_PERF_ACCUMULATE(m_type, m_name) \
	w.sum.m_name += f.work.m_name; \
	w.max.m_name = std::max(w.max.m_name, f.work.m_name);
	WEBGPU_PERF_COUNTERS(WEBGPU_PERF_ACCUMULATE)
#undef WEBGPU_PERF_ACCUMULATE
}
#undef WEBGPU_PERF_COUNTERS

inline void webgpu_perf_on_raf_end(double p_now_ms) {
	auto &s = webgpu_perf_stats;
	auto &f = s.frame;
	auto &c = f.work;
	auto &w = s.window;
	c.worker_tint_ms += webgpu_perf_worker_tint_us.exchange(0, std::memory_order_relaxed) / 1000.0;
	c.worker_tint_calls += webgpu_perf_worker_tint_calls.exchange(0, std::memory_order_relaxed);
	s.in_raf = false;
	s.last_raf_end_ms = p_now_ms;
	webgpu_perf_accumulate(w, f);

	const uint32_t workers = webgpu_perf_worker_count.load(std::memory_order_relaxed);
	const double raf_ms = p_now_ms - f.raf_start_ms;
	if (raf_ms >= 40.0 || c.raf_gap_ms >= 100.0) {
		std::printf("[WebGPU-Hitch] {\"raf_ms\":%.2f,\"iter_ms\":%.2f,\"upgrade_ms\":%.2f,\"upg_n\":%" PRIu64 ",\"upg_kb\":%.2f,"
				"\"cull_ms\":%.2f,\"shadow_ms\":%.2f,\"rlist_ms\":%.2f,\"cluster_ms\":%.2f,"
				"\"record_ms\":%.2f,\"draw_prep_ms\":%.2f,\"js_replay_ms\":%.2f,\"pass_ms\":%.2f,\"submit_ms\":%.2f,\"prewarm_ms\":%.2f,\"raf_gap_ms\":%.2f,"
				"\"rpso_late\":%" PRIu64 ",\"rpso_queued\":%" PRIu64 ",\"rpso_inflight\":%" PRIu64 ",\"rpso_spec\":%" PRIu64 ",\"rpso_image\":%" PRIu64 ","
				"\"tint_n\":%" PRIu64 ",\"tint_ms\":%.2f,\"wtint_n\":%" PRIu64 ",\"wtint_ms\":%.2f,\"module_ms\":%.2f,\"pipe_ms\":%.2f,"
				"\"draws\":%" PRIu64 ",\"rpass\":%" PRIu64 ",\"cpass\":%" PRIu64 ",\"wbuf_n\":%" PRIu64 ",\"wbuf_kb\":%.2f,"
				"\"shdr_n\":%" PRIu64 ",\"shdr_ms\":%.2f,\"rpso_n\":%" PRIu64 ",\"rpso_ms\":%.2f,\"cpso_n\":%" PRIu64 ",\"cpso_ms\":%.2f,"
				"\"buf_c\":%" PRIu64 ",\"tex_c\":%" PRIu64 ",\"bg_c\":%" PRIu64 ",\"workers\":%" PRIu32 ",\"admitted\":%s}\n",
				raf_ms, f.iter_ms, f.pack_upgrade_ms, c.upgrade_count, c.upgrade_bytes / 1024.0,
				c.cull_ms, c.shadow_ms, c.rlist_ms, c.cluster_ms,
				c.record_ms, c.draw_prep_ms, c.js_replay_ms, c.pass_ms, c.submit_ms, c.prewarm_ms, c.raf_gap_ms,
				c.rpso_late, c.rpso_queued, c.rpso_inflight, c.rpso_spec, c.rpso_image,
				c.tint_calls, c.tint_ms, c.worker_tint_calls, c.worker_tint_ms, c.module_ms, c.render_pso_ms + c.compute_pso_ms,
				c.draws, c.render_passes, c.compute_passes, c.write_buffer_calls, c.write_buffer_bytes / 1024.0,
				c.shader_module_calls, c.shader_module_ms, c.render_pso_calls, c.render_pso_ms, c.compute_pso_calls, c.compute_pso_ms,
				c.buffer_creates, c.texture_creates, c.bind_group_creates, workers, f.admitted ? "true" : "false");
	}

	const double elapsed_ms = p_now_ms - s.window_start_ms;
	if (elapsed_ms < 1000.0) {
		return;
	}
	const double hz = 1000.0 / elapsed_ms;
	const double pf = w.admitted_iters ? 1.0 / w.admitted_iters : 0.0;
	const auto &sum = w.sum;
	const double buf_mb = webgpu_perf_buffer_bytes.load(std::memory_order_relaxed) / (1024.0 * 1024.0);
	const double tex_mb = webgpu_perf_texture_bytes.load(std::memory_order_relaxed) / (1024.0 * 1024.0);
	std::printf("[WebGPU-Perf] {\"raf_hz\":%.2f,\"fps_admitted\":%.2f,\"workers\":%" PRIu32 ",\"skip_serial\":%" PRIu64 ",\"skip_map\":%" PRIu64 ","
			"\"iter_avg_ms\":%.2f,\"iter_max_ms\":%.2f,\"upgrade_ms\":%.2f,\"upg_max_ms\":%.2f,\"done_avg_ms\":%.2f,\"done_max_ms\":%.2f,\"done_n\":%" PRIu64 ","
			"\"cull_ms\":%.2f,\"shadow_ms\":%.2f,\"rlist_ms\":%.2f,\"cluster_ms\":%.2f,"
			"\"record_ms\":%.2f,\"draw_prep_ms\":%.2f,\"js_replay_ms\":%.2f,\"pass_ms\":%.2f,\"submit_ms\":%.2f,\"prewarm_ms\":%.2f,\"raf_gap_max_ms\":%.2f,\"bg_lookup_pf\":%.2f,"
			"\"rpso_late\":%" PRIu64 ",\"rpso_queued\":%" PRIu64 ",\"rpso_inflight\":%" PRIu64 ",\"rpso_spec\":%" PRIu64 ",\"rpso_image\":%" PRIu64 ","
			"\"tint_ms\":%.2f,\"wtint_ms\":%.2f,\"module_ms\":%.2f,\"pipe_ms\":%.2f,"
			"\"draws_pf\":%.2f,\"disp_pf\":%.2f,\"rpass_pf\":%.2f,\"rpass_split_alias_pf\":%.2f,\"rpass_split_other_pf\":%.2f,\"cpass_pf\":%.2f,"
			"\"wbuf_pf\":%.2f,\"wbuf_kb_pf\":%.2f,\"push_pf\":%.2f,\"push_kb_pf\":%.2f,"
			"\"rpso_n\":%" PRIu64 ",\"rpso_ms\":%.2f,\"apso_k\":%" PRIu64 ",\"apso_d\":%" PRIu64 ",\"cpso_n\":%" PRIu64 ",\"cpso_ms\":%.2f,\"shdr_n\":%" PRIu64 ",\"shdr_ms\":%.2f,"
			"\"buf_c\":%" PRIu64 ",\"tex_c\":%" PRIu64 ",\"bg_c\":%" PRIu64 ",\"vram_mb\":%.1f,\"tex_mb\":%.1f,\"buf_mb\":%.1f}\n",
			w.raf_ticks * hz, w.admitted_iters * hz, workers, w.skipped_serial_busy, w.skipped_map_busy,
			w.sum_iter_ms * pf, w.max_iter_ms, w.sum_upgrade_ms * pf, w.max_upgrade_ms, w.work_done_callbacks ? w.sum_submit_done_ms / w.work_done_callbacks : 0.0, w.max_submit_done_ms, w.work_done_callbacks,
			sum.cull_ms * pf, sum.shadow_ms * pf, sum.rlist_ms * pf, sum.cluster_ms * pf,
			sum.record_ms * pf, sum.draw_prep_ms * pf, sum.js_replay_ms * pf, sum.pass_ms * pf, sum.submit_ms * pf, sum.prewarm_ms * pf, w.max.raf_gap_ms, sum.bg_lookups * pf,
			sum.rpso_late, sum.rpso_queued, sum.rpso_inflight, sum.rpso_spec, sum.rpso_image,
			sum.tint_ms, sum.worker_tint_ms, sum.module_ms, sum.render_pso_ms + sum.compute_pso_ms,
			sum.draws * pf, sum.dispatches * pf, sum.render_passes * pf, sum.render_pass_splits_alias * pf, sum.render_pass_splits_other * pf, sum.compute_passes * pf,
			sum.write_buffer_calls * pf, sum.write_buffer_bytes * pf / 1024.0, sum.push_write_calls * pf, sum.push_write_bytes * pf / 1024.0,
			sum.render_pso_calls, sum.render_pso_ms, sum.async_pso_kicks, sum.async_pso_done, sum.compute_pso_calls, sum.compute_pso_ms, sum.shader_module_calls, sum.shader_module_ms, sum.buffer_creates, sum.texture_creates, sum.bind_group_creates,
			buf_mb + tex_mb, tex_mb, buf_mb);
	s.window_start_ms = p_now_ms;
	w = {};
}

} // namespace godot::webgpu
