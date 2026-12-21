/**************************************************************************/
/*  radiance_cache.h                                                      */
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

#pragma once

#include "hybrid_gpu_layout.h"
#include "hybrid_rt_scene.h"

#include "servers/rendering/renderer_scene_render.h"
#include "servers/rendering/rendering_device.h"

#include <type_traits>

namespace RendererRD {

// One pipeline library per renderer; one persistent torus per viewport (both eyes).
class RadianceCache : public RefCounted {
	GDCLASS(RadianceCache, RefCounted);

public:
	struct Kernels;
	static Kernels *init(bool p_sky_array);
	static void free(Kernels *p_kernels);
	static constexpr int CASCADES = 4;
	static constexpr int SIDE = 64;
	static constexpr int BRICK = 8;
	static constexpr int BRICKS = CASCADES * 512;
	// Each admitted brick replays geometry from three orthographic views.
	// Limit raster submissions independently of the capture SSBO capacity.
	static constexpr int CAPTURE_BUDGET = 4;
	static constexpr int RELIGHT_BUDGET = 64;
	static constexpr float BASE_PITCH = 0.25f;
	static_assert(CAPTURE_BUDGET <= std::extent_v<decltype(HybridGPU::CacheCapture::spill_counts)>);
	struct Capture {
		AABB bounds;
		uint32_t brick;
		bool dominant_only;
	};

private:
	friend struct RadianceCacheTestAccess;

	struct Brick {
		Vector3i world;
		uint64_t dirty_since = 0;
		uint32_t generation = 0;
		bool invalidate = true;
		int32_t occupants = 0;
		bool dominant_only = false;
	};
	struct Snapshot {
		AABB bounds;
		uint64_t version;
		uint32_t layers;
		bool seen;
		uint64_t last_deform_frame = 0;
	};
	struct LightHistory {
		Vector3 reference;
		Vector3 energy;
		AABB bounds;
		uint64_t last_seen;
		bool directional;
	};
	Brick bricks[BRICKS];
	HashMap<RID, Snapshot> previous;
	bool rebuild_occupancy = true;
	RendererSceneRender::WorldRegionResult pending;
	Vector3 camera_position;
	HybridRTScene rt_scene;
	RID scenario;
	uint64_t query_pass = 0;
	uint64_t frame = 0;
	uint32_t rolling = 0;
	// Physical brick -> capture slot + invalidation bit + relight slot;
	// then compact relight and surface-update lists. See cache_work_inc.glsl.
	uint32_t jobs[BRICKS + RELIGHT_BUDGET + BRICKS] = {};
	static_assert(BRICKS == 2048 && RELIGHT_BUDGET == 64 && sizeof(jobs) == 4160 * sizeof(uint32_t));
	LocalVector<Capture> captures;
	HybridGPU::CacheFrame uniforms = {};
	RID surface, layers, occupancy, radiance, mips[4];
	RID work, lights, direct, staging, frame_buffer, sky_texture, sky_sampler;
	bool ready = false;
	uint32_t light_capacity = 0;
	bool allocation_failed = false;
	float cache_exposure = 1.0f;
	RID lighting_sky;
	float reference_sky_energy = 0.0f;
	Vector3 reference_ambient;
	HashMap<RID, LightHistory> light_history;
	AABB lighting_region;
	uint32_t relight_recovery_remaining = 0;
	uint64_t lighting_reset_frame = 0;
	bool allocate();
	void _reset_history();
	void _schedule_brick_jobs();
	void _schedule_rolling_relight();
	static bool _lighting_changed(const Vector3 &p_reference, const Vector3 &p_current);
	bool _track_light(RID p_light, const Vector3 &p_energy, const AABB &p_bounds, bool p_directional);
	bool _update_lighting_history(RID p_sky, float p_sky_energy, const Vector3 &p_ambient, float p_exposure, const AABB &p_region, bool p_lights_changed);
	void mark(const AABB &p_bounds, bool p_changed, int p_delta, int p_max_cascade = CASCADES - 1);
	static void _capture_readback(const PackedByteArray &p_bytes, ObjectID p_cache_id, const PackedInt32Array &p_tickets);
	void overflow(const PackedByteArray &p_bytes, const PackedInt32Array &p_tickets);
	bool upload_lights(float p_exposure, bool &r_lights_changed);
	RID setup_sky(RID p_environment, RID p_sky, const Color &p_background, bool p_array, float p_exposure, float &r_sky_energy);

public:
	~RadianceCache() override;
	void prepare_world_region_query(RID p_scenario, const Vector3 &p_camera, LocalVector<AABB> &r_regions);
	void submit(RendererSceneRender::WorldRegionResult &&p_result, uint64_t p_pass);
	bool begin_capture(uint64_t p_pass, RID p_records);
	void update_and_relight(Kernels *p_kernels, RID p_records, RID p_environment, RID p_sky, const Color &p_background, float p_exposure = 1.0f);
	const LocalVector<Capture> &get_captures() const { return captures; }
	const auto &get_geometry() const { return pending.geometry; }
	const Vector3 &get_camera_position() const { return camera_position; }
	HybridRTScene &get_rt_scene() { return rt_scene; }
	RID get_surface() const { return surface; }
	RID get_layers() const { return layers; }
	RID get_occupancy() const { return occupancy; }
	// Use only after update_and_relight has ended its producer list.
	bool is_ready() const { return ready; }
	bool accepts_history_from(uint64_t p_frame) const { return p_frame >= lighting_reset_frame; }
	static uint64_t combine_material_revision(uint64_t p_version, uint64_t p_revision) {
		return hash64_murmur3_64(hash64_murmur3_64(p_revision, 0), p_version);
	}
	RID get_radiance() const { return ready ? radiance : RID(); }
	RID get_sky_texture() const { return sky_texture; }
	RID get_sky_sampler() const { return sky_sampler; }
	RID get_frame_buffer() const { return frame_buffer; }
	const HybridGPU::CacheFrame &get_frame() const { return uniforms; }
};

} // namespace RendererRD
