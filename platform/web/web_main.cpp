/**************************************************************************/
/*  web_main.cpp                                                          */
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

#include "display_server_web.h"
#include "godot_js.h"
#include "os_web.h"
#include "web_pack_stream.h"
#ifdef WEBGPU_ENABLED
#include "drivers/webgpu/webgpu_perf_stats.h"
#include "drivers/webgpu/webgpu_shader_plan_cache.h"
#endif

#include "core/config/engine.h"
#include "core/io/resource_loader.h"
#include "core/os/main_loop.h"
#include "core/os/os.h"
#include "core/profiling/profiling.h"
#include "main/main.h"

#ifdef TOOLS_ENABLED
#include "core/io/file_access.h"
#include "editor/editor_debugger_server_messageport.h"
#include "editor/editor_node.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h" // SceneTree only forward declares it.
#endif

#include <emscripten/emscripten.h>

#include <cstdlib>

static OS_Web *os = nullptr;
#ifndef PROXY_TO_PTHREAD_ENABLED
static uint64_t target_ticks = 0;
#endif

static bool main_started = false;
static bool shutdown_complete = false;
enum class StartupPhase { SETUP2, START_PREP, SCENE_REQUEST, SCENE_LOAD, START_FINISH, SHADER_PREWARM, FIRST_FRAME, FIRST_FRAME_PREWARM, RUNNING };
static StartupPhase startup_phase = StartupPhase::SETUP2;
#ifdef WEBGPU_ENABLED
static uint32_t shader_prewarm_total_base = 0;
static uint32_t shader_prewarm_completed_base = 0;
static uint64_t shader_prewarm_start_usec = 0;
static uint64_t shader_prewarm_after_draw_start_usec = 0;
static uint32_t shader_prewarm_pso_peak = 0;
static constexpr uint64_t SHADER_PREWARM_TIMEOUT_USEC = 30'000'000;
static constexpr uint64_t SHADER_PREWARM_AFTER_DRAW_CAP_USEC = 2'000'000;
#endif

// The startup progress bridge carries a stage-local ratio and a stage key
// understood by engine.js. Keep the keys in sync with nativeStartupStages.
static constexpr struct {
	Main::WebSetup2Step step;
	const char *stage;
} setup2_steps[] = {
	{ Main::WebSetup2Step::DISPLAY, "setup2_display" },
	{ Main::WebSetup2Step::RENDERING, "setup2_rendering" },
	{ Main::WebSetup2Step::AUDIO_AND_WINDOW, "setup2_audio_and_window" },
	{ Main::WebSetup2Step::TEXT, "setup2_text" },
	{ Main::WebSetup2Step::SCENE, "setup2_scene" },
	{ Main::WebSetup2Step::FINALIZE, "setup2_finalize" },
};
static size_t setup2_step = 0;

void exit_callback() {
	if (!shutdown_complete) {
		return; // Still waiting.
	}
	if (main_started) {
		WebPackStream::clear_upgrades();
		Main::cleanup();
		main_started = false;
	}
	int exit_code = OS_Web::get_singleton()->get_exit_code();
	delete os; // We used a normal new, so it needs a normal delete.
	os = nullptr;
	godot_cleanup_profiler();
	emscripten_force_exit(exit_code); // Exit runtime.
}

void cleanup_after_sync() {
	shutdown_complete = true;
}

static void begin_shutdown() {
	emscripten_cancel_main_loop();
	emscripten_set_main_loop(exit_callback, -1, false);
	godot_js_os_finish_async(cleanup_after_sync);
}

static void abort_startup(int p_exit_code, const char *p_message) {
	os->set_exit_code(p_exit_code);
	godot_js_os_startup_exit(p_exit_code, p_message);
	begin_shutdown();
}

void main_loop_callback() {
#ifdef WEBGPU_ENABLED
	godot::webgpu::webgpu_flush_shader_cache_writes();
#endif
#ifndef PROXY_TO_PTHREAD_ENABLED
	uint64_t current_ticks = os->get_ticks_usec();
#endif

	bool force_draw = DisplayServerWeb::get_singleton()->check_size_force_redraw();
	if (force_draw) {
		Main::force_redraw();
#ifndef PROXY_TO_PTHREAD_ENABLED
	} else if (current_ticks < target_ticks) {
		return; // Skip frame.
#endif
	}

#ifndef PROXY_TO_PTHREAD_ENABLED
	int max_fps = Engine::get_singleton()->get_max_fps();
	if (max_fps > 0) {
		if (current_ticks - target_ticks > 1000000) {
			// When the window loses focus, we stop getting updates and accumulate delay.
			// For this reason, if the difference is too big, we reset target ticks to the current ticks.
			target_ticks = current_ticks;
		}
		target_ticks += (uint64_t)(1000000 / max_fps);
	}
#endif

	if (os->main_loop_iterate()) {
		begin_shutdown();
	}
#ifdef WEBGPU_ENABLED
	godot::webgpu::webgpu_flush_shader_cache_writes();
#endif
}

void print_web_header() {
	// Emscripten.
	char *emscripten_version_char = godot_js_emscripten_get_version();
	String emscripten_version = vformat("Emscripten %s", emscripten_version_char);
	// `free()` is used here because it's not memory that was allocated by Godot.
	free(emscripten_version_char);

	// Build features.
	String thread_support = OS::get_singleton()->has_feature("threads")
			? "multi-threaded"
			: "single-threaded";
	String extensions_support = OS::get_singleton()->has_feature("web_extensions")
			? "GDExtension support"
			: "no GDExtension support";

	Vector<String> build_configuration = { emscripten_version, thread_support, extensions_support };
	print_line(vformat("Build configuration: %s.", String(", ").join(build_configuration)));
}

static void finish_first_frame(bool p_quit) {
	godot_js_os_report_progress(1.0f, "running");
	godot_js_os_first_frame_ready(!p_quit);
	if (p_quit) {
		begin_shutdown();
	} else {
		startup_phase = StartupPhase::RUNNING;
	}
}

static void startup_loop_callback() {
	switch (startup_phase) {
		case StartupPhase::SETUP2: {
			if (Main::web_setup2_step(setup2_steps[setup2_step].step) != OK) {
				abort_startup(EXIT_FAILURE, "Godot failed to initialize servers.");
				return;
			}
			if (++setup2_step < std_size(setup2_steps)) {
				godot_js_os_report_progress(0.0f, setup2_steps[setup2_step].stage);
				return;
			}
			main_started = true;
			print_web_header();
			ResourceLoader::set_abort_on_missing_resources(false);
			startup_phase = StartupPhase::START_PREP;
			godot_js_os_report_progress(0.0f, "start_prep");
			return;
		}
		case StartupPhase::START_PREP: {
			bool load_main_scene = false;
			const int result = Main::web_start_prepare(load_main_scene);
			if (result != EXIT_SUCCESS || !os->get_main_loop()) {
				abort_startup(result, result == EXIT_SUCCESS ? "Godot exited before starting a scene." : "Godot failed to start the scene.");
				return;
			}
			startup_phase = load_main_scene ? StartupPhase::SCENE_REQUEST : StartupPhase::START_FINISH;
			godot_js_os_report_progress(0.0f, load_main_scene ? "scene_load" : "start_finish");
			return;
		}
		case StartupPhase::SCENE_REQUEST: {
			if (Main::web_request_main_scene_load() != OK) {
				abort_startup(EXIT_FAILURE, "Godot failed to request the main scene.");
				return;
			}
			startup_phase = StartupPhase::SCENE_LOAD;
			godot_js_os_report_progress(0.0f, "scene_load");
			return;
		}
		case StartupPhase::SCENE_LOAD: {
			float progress = 0.0f;
			const bool finished = Main::web_poll_main_scene_load(progress);
#ifdef WEBGPU_ENABLED
			// Mesh loader workers publish CPU recipes. Start ready PSOs while the
			// rest of the scene is still loading, on the device owner only.
			godot::webgpu::webgpu_pump_prewarm();
			godot::webgpu::webgpu_flush_shader_cache_writes();
#endif
			godot_js_os_report_progress(progress, "scene_load");
			if (finished) {
				startup_phase = StartupPhase::START_FINISH;
				godot_js_os_report_progress(0.0f, "start_finish");
			}
			return;
		}
		case StartupPhase::START_FINISH: {
			const int result = Main::web_start_finish();
			if (result != EXIT_SUCCESS) {
				abort_startup(result, "Godot failed to start the scene.");
				return;
			}
			os->get_main_loop()->initialize();
#ifdef TOOLS_ENABLED
			if (Engine::get_singleton()->is_project_manager_hint() && FileAccess::exists("/tmp/preload.zip")) {
				PackedStringArray ps;
				ps.push_back("/tmp/preload.zip");
				SceneTree::get_singleton()->get_root()->emit_signal(SNAME("files_dropped"), ps);
			}
#endif
#ifdef WEBGPU_ENABLED
			shader_prewarm_total_base = godot::webgpu::webgpu_total_shader_prepares();
			shader_prewarm_completed_base = godot::webgpu::webgpu_completed_shader_prepares();
			shader_prewarm_start_usec = os->get_ticks_usec();
			shader_prewarm_pso_peak = 0;
			startup_phase = StartupPhase::SHADER_PREWARM;
			godot_js_os_report_progress(0.0f, "shader_prewarm");
#else
			startup_phase = StartupPhase::FIRST_FRAME;
			godot_js_os_report_progress(0.0f, "first_frame");
#endif
			return;
		}
		case StartupPhase::SHADER_PREWARM:
		case StartupPhase::FIRST_FRAME_PREWARM: {
#ifdef WEBGPU_ENABLED
			const bool after_draw = startup_phase == StartupPhase::FIRST_FRAME_PREWARM;
			godot::webgpu::webgpu_pump_prewarm();
			godot::webgpu::webgpu_flush_shader_cache_writes();
			const uint32_t queued = godot::webgpu::webgpu_prewarm_queue_size();
			const uint32_t pending = godot::webgpu::webgpu_pending_shader_prepares();
			const uint32_t in_flight = godot::webgpu::webgpu_pending_async_pipelines();
			const uint32_t remaining_pso = queued + in_flight;
			shader_prewarm_pso_peak = MAX(shader_prewarm_pso_peak, remaining_pso);
			const bool drained = pending == 0 && remaining_pso == 0;
			const uint64_t now_usec = os->get_ticks_usec();
			const uint64_t elapsed_usec = now_usec - shader_prewarm_start_usec;
			const bool timed_out = elapsed_usec >= SHADER_PREWARM_TIMEOUT_USEC ||
					(after_draw && (now_usec - shader_prewarm_after_draw_start_usec >= SHADER_PREWARM_AFTER_DRAW_CAP_USEC));
			float ratio = 1.0f;
			if (pending > 0) {
				const uint32_t total_now = godot::webgpu::webgpu_total_shader_prepares();
				const uint32_t completed_now = godot::webgpu::webgpu_completed_shader_prepares();
				const uint32_t total = total_now >= shader_prewarm_total_base ? total_now - shader_prewarm_total_base : 0;
				const uint32_t completed = completed_now >= shader_prewarm_completed_base ? completed_now - shader_prewarm_completed_base : 0;
				ratio = total ? MIN(0.75f, 0.75f * float(completed) / float(total)) : 0.0f;
			} else if (remaining_pso > 0) {
				ratio = MIN(0.98f, 1.0f - 0.25f * float(remaining_pso) / float(shader_prewarm_pso_peak));
			}
			godot_js_os_report_progress(ratio, after_draw ? "first_frame" : "shader_prewarm");
			if (!drained && !timed_out) {
				return; // Yield for worker completions and WebGPU promise callbacks.
			}
			if (godot::webgpu::webgpu_perf_is_enabled()) {
				std::printf("[WebGPU-Prewarm] {\"after_draw\":%s,\"elapsed_ms\":%.2f,\"queued\":%u,\"prepares\":%u,\"in_flight\":%u,\"peak\":%u,\"timed_out\":%s}\n",
						after_draw ? "true" : "false", elapsed_usec / 1000.0, queued, pending, in_flight, shader_prewarm_pso_peak, drained ? "false" : "true");
				if (!after_draw) {
					godot::webgpu::webgpu_perf_first_frame_started.store(true, std::memory_order_relaxed);
				}
			}
			if (after_draw) {
				finish_first_frame(false);
				return;
			}
#endif
			startup_phase = StartupPhase::FIRST_FRAME;
			godot_js_os_report_progress(0.0f, "first_frame");
			return;
		}
		case StartupPhase::FIRST_FRAME: {
#ifdef WEBGPU_ENABLED
			godot::webgpu::webgpu_flush_shader_cache_writes();
#endif
			DisplayServerWeb::get_singleton()->check_size_force_redraw();
			Main::force_redraw();
			const uint64_t before = Engine::get_singleton()->get_process_frames();
			const bool quit = os->main_loop_iterate();
#ifdef WEBGPU_ENABLED
			godot::webgpu::webgpu_flush_shader_cache_writes();
#endif
			if (quit && os->get_exit_code() != EXIT_SUCCESS) {
				abort_startup(os->get_exit_code(), "Godot failed during its first frame.");
				return;
			}
			if (Engine::get_singleton()->get_process_frames() == before) {
				if (quit) {
					abort_startup(EXIT_FAILURE, "Godot failed before the first frame iteration.");
				} else {
					godot_js_os_report_progress(0.0f, "first_frame");
				}
				return; // ERR_BUSY does not run Main::iteration().
			}
#ifdef WEBGPU_ENABLED
			// Forward+ discovers more surface and specialization recipes while
			// building the first render list. Drain those without replaying the
			// simulation or extending the original startup watchdog.
			if (!quit && os->get_ticks_usec() - shader_prewarm_start_usec < SHADER_PREWARM_TIMEOUT_USEC &&
					(godot::webgpu::webgpu_prewarm_queue_size() || godot::webgpu::webgpu_pending_shader_prepares() || godot::webgpu::webgpu_pending_async_pipelines())) {
				shader_prewarm_after_draw_start_usec = os->get_ticks_usec();
				shader_prewarm_pso_peak = 0;
				startup_phase = StartupPhase::FIRST_FRAME_PREWARM;
				return;
			}
#endif
			finish_first_frame(quit);
			return;
		}
		case StartupPhase::RUNNING: {
			main_loop_callback();
			return;
		}
	}
}

/// When calling main, it is assumed FS is setup and synced.
extern EMSCRIPTEN_KEEPALIVE int godot_web_main(int argc, char *argv[]) {
	godot_init_profiler();

	os = new OS_Web();

#ifdef TOOLS_ENABLED
	EditorNode::add_init_callback(&EditorDebuggerServerMessagePort::initialize);
#endif

	// We must override main when testing is enabled
	TEST_MAIN_OVERRIDE

	const Error err = Main::setup(argv[0], argc - 1, &argv[1], false);
	if (err != OK) {
		const int result = err == ERR_HELP ? EXIT_SUCCESS : EXIT_FAILURE;
		abort_startup(result, err == ERR_HELP ? "Godot exited after printing help or version information." : "Godot failed to set up the project.");
		return result;
	}

#ifdef WEBGPU_ENABLED
	godot::webgpu_shader_plan_cache::hydrate_from_js();
#endif
	WebPackStream::mount_partial_files();
	godot_js_os_report_progress(0.0f, setup2_steps[0].stage);
	emscripten_set_main_loop(startup_loop_callback, -1, false);
	return EXIT_SUCCESS;
}
