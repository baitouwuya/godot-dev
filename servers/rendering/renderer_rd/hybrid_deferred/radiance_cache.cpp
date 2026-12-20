/**************************************************************************/
/*  radiance_cache.cpp                                                    */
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

#include "radiance_cache.h"

#include "radiance_gi.h"

#include "core/config/engine.h"
#include "core/object/callable_mp.h"
#include "core/templates/sort_array.h"
#include "servers/rendering/renderer_rd/renderer_scene_render_rd.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/cache_bounce.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/cache_commit.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/cache_occupancy.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/cache_reduce.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/hybrid_deferred/cache_relight.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/light_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

namespace RendererRD {

struct RadianceCache::Kernels {
	CacheReduceShaderRD reduce;
	CacheOccupancyShaderRD occupancy;
	CacheRelightShaderRD relight;
	CacheBounceShaderRD bounce;
	CacheCommitShaderRD commit;
	enum Pass { REDUCE,
		OCCUPANCY,
		RELIGHT,
		BOUNCE,
		COMMIT,
		RESCALE,
		RESET_RADIANCE,
		PASS_COUNT };
	ShaderRD *programs[5] = { &reduce, &occupancy, &relight, &bounce, &commit };
	RID versions[5];
	RID shaders[PASS_COUNT];
	RID pipelines[PASS_COUNT];
	bool sky_array = false;

	~Kernels() {
		for (int i = 0; i < 5; i++) {
			if (versions[i].is_valid()) {
				programs[i]->version_free(versions[i]); // Also frees dependent pipelines.
			}
		}
	}
};

RadianceCache::Kernels *RadianceCache::init(bool p_sky_array) {
	Kernels *k = memnew(Kernels);
	k->sky_array = p_sky_array;
	k->reduce.initialize(Vector<String>{ "\n" });
	k->occupancy.initialize(Vector<String>{ "\n" });
	k->relight.initialize(Vector<String>{ "\n" });
	k->bounce.initialize(Vector<String>{ p_sky_array ? "\n#define USE_RADIANCE_OCTMAP_ARRAY\n" : "\n" });
	k->commit.initialize(Vector<String>{ "\n", "\n#define MODE_RESCALE\n", "\n#define MODE_RESET_RADIANCE\n" });
	const int variant_counts[5] = { 1, 1, 1, 1, 3 };
	int slot = 0;
	for (int i = 0; i < 5; i++) {
		k->versions[i] = k->programs[i]->version_create();
		for (int v = 0; v < variant_counts[i]; v++, slot++) {
			k->shaders[slot] = k->programs[i]->version_get_shader(k->versions[i], v);
			if (k->shaders[slot].is_valid()) {
				k->pipelines[slot] = RD::get_singleton()->compute_pipeline_create(k->shaders[slot]);
			}
			if (k->pipelines[slot].is_null()) {
				memdelete(k);
				ERR_FAIL_V_MSG(nullptr, "Radiance cache pipeline creation failed; keeping environment indirect lighting.");
			}
		}
	}
	return k;
}

void RadianceCache::free(Kernels *p_kernels) {
	if (p_kernels) {
		memdelete(p_kernels);
	}
}

RadianceCache::~RadianceCache() {
	// The occupancy parent owns its per-mip views. Uniform sets depend on their RIDs.
	for (RID id : { surface, layers, occupancy, radiance, work, lights, direct, staging, frame_buffer }) {
		if (id.is_valid()) {
			RD::get_singleton()->free_rid(id);
		}
	}
}

bool RadianceCache::allocate() {
	RD *rd = RD::get_singleton();
	auto volume = [rd](RD::DataFormat p_format, int p_mips = 1, int p_faces = 1) {
		RD::TextureFormat format;
		format.format = p_format;
		format.texture_type = RD::TEXTURE_TYPE_3D;
		format.width = SIDE * p_faces;
		format.height = SIDE;
		format.depth = SIDE * CASCADES;
		format.mipmaps = p_mips;
		format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;
		return rd->texture_create(format, RD::TextureView());
	};
	surface = volume(RD::DATA_FORMAT_R32G32B32A32_UINT, 1, 2);
	layers = volume(RD::DATA_FORMAT_R32_UINT, 1, 2);
	// X slabs: two outgoing faces followed by their incident diffuse (E / pi).
	// Keep both in one texture so clustered consumers need no extra descriptor.
	radiance = volume(RD::DATA_FORMAT_R16G16B16A16_SFLOAT, 1, 4);
	occupancy = volume(RD::DATA_FORMAT_R32_UINT, 4);
	ERR_FAIL_COND_V(surface.is_null() || layers.is_null() || radiance.is_null() || occupancy.is_null(), false);
	for (int i = 0; i < 4; i++) {
		mips[i] = rd->texture_create_shared_from_slice(RD::TextureView(), occupancy, 0, i, 1, RD::TEXTURE_SLICE_3D);
		ERR_FAIL_COND_V(mips[i].is_null(), false);
	}
	work = rd->storage_buffer_create(sizeof(jobs));
	const uint32_t brick_buffer_bytes = 2 * RELIGHT_BUDGET * BRICK * BRICK * BRICK * sizeof(HybridGPU::CacheIrradiance);
	direct = rd->storage_buffer_create(brick_buffer_bytes);
	staging = rd->storage_buffer_create(2 * brick_buffer_bytes);
	frame_buffer = rd->uniform_buffer_create(sizeof(uniforms));
	return work.is_valid() && direct.is_valid() && staging.is_valid() && frame_buffer.is_valid();
}

static uint32_t brick_index(const Vector3i &p_world, int p_cascade) {
	return (p_world.x & 7) + ((p_world.y & 7) << 3) + ((p_world.z & 7) << 6) + p_cascade * 512;
}

void RadianceCache::prepare_world_region_query(RID p_scenario, const Vector3 &p_camera, LocalVector<AABB> &r_regions) {
	const bool reset = frame == 0 || p_scenario != scenario;
	if (reset) {
		previous.clear();
		light_history.clear();
		relight_recovery_remaining = 0;
		ready = false;
		scenario = p_scenario;
	}
	for (int c = 0; c < CASCADES; c++) {
		const float pitch = BASE_PITCH * (1 << c);
		const Vector3i base = Vector3i((p_camera / (BRICK * pitch)).round()) - Vector3i(4, 4, 4);
		r_regions.push_back(AABB(Vector3(base) * (BRICK * pitch), Vector3(SIDE, SIDE, SIDE) * pitch));
		const Vector3i origin = base * BRICK;
		if (!reset && origin == Vector3i(uniforms.origin[c][0], uniforms.origin[c][1], uniforms.origin[c][2])) {
			continue;
		}
		rebuild_occupancy = true;
		for (int axis = 0; axis < 3; axis++) {
			uniforms.origin[c][axis] = origin[axis];
		}
		uniforms.origin[c][3] = c;
		// World-coordinate modulo addressing makes overlap stationary for either sign of motion.
		for (int i = 0; i < 512; i++) {
			Vector3i world = base + Vector3i(i & 7, (i >> 3) & 7, i >> 6);
			Brick &b = bricks[brick_index(world, c)];
			if (reset || b.world != world) {
				b.world = world;
				b.invalidate = true;
				b.dirty_since = 0;
				b.generation++;
				b.dominant_only = false;
			}
		}
	}
}

void RadianceCache::mark(const AABB &p_bounds, bool p_changed, int p_delta, int p_max_cascade) {
	const int limit = MIN(p_max_cascade, CASCADES - 1);
	for (int c = 0; c <= limit; c++) {
		const float size = BASE_PITCH * BRICK * (1 << c);
		const Vector3i base = Vector3i(uniforms.origin[c][0], uniforms.origin[c][1], uniforms.origin[c][2]) / BRICK;
		const Vector3i lo = Vector3i((p_bounds.position / size).floor()).max(base);
		const Vector3i hi = Vector3i((p_bounds.get_end() / size).floor()).min(base + Vector3i(7, 7, 7));
		for (int z = lo.z; z <= hi.z; z++) {
			for (int y = lo.y; y <= hi.y; y++) {
				for (int x = lo.x; x <= hi.x; x++) {
					Brick &b = bricks[brick_index(Vector3i(x, y, z), c)];
					b.occupants += p_delta;
					DEV_ASSERT(b.occupants >= 0);
					// Replace shared bricks atomically after recapture. Clearing them on
					// every motion update would erase static neighbors while queued.
					if ((p_changed || b.invalidate) && b.dirty_since == 0) {
						b.dirty_since = frame + 1;
					}
				}
			}
		}
	}
}

static real_t bounds_max_delta(const AABB &p_a, const AABB &p_b) {
	const Vector3 dpos = (p_b.position - p_a.position).abs();
	const Vector3 dend = (p_b.get_end() - p_a.get_end()).abs();
	return MAX(MAX(dpos.x, MAX(dpos.y, dpos.z)), MAX(dend.x, MAX(dend.y, dend.z)));
}

void RadianceCache::submit(RendererSceneRender::WorldRegionResult &&p_result, uint64_t p_pass) {
	query_pass = p_pass;
	pending = std::move(p_result);
	// Keep membership counts between gathers. A scroll changes the clipping
	// domain, so rebuild counts then, without redirtying retained overlap.
	if (rebuild_occupancy) {
		for (Brick &brick : bricks) {
			brick.occupants = 0;
		}
	}
	// Ignore sub-voxel physics solver jitter (finest voxel pitch is 0.25 m).
	// Comparing against the last captured bounds preserves slow cumulative drift.
	constexpr real_t MOTION_EPS = BASE_PITCH * real_t(0.125);
	for (const auto &entry : pending.geometry) {
		Snapshot *old = previous.getptr(entry.id);
		const real_t move_delta = old ? bounds_max_delta(old->bounds, entry.bounds) : real_t(0);
		const bool moved = old && move_delta >= MOTION_EPS;
		const bool structural = !old || moved || old->version != entry.version || old->layers != entry.layers;
		// Stationary deforming meshes (e.g. idle-breathing skinned characters) are
		// already traced live in screen-space Hi-Z; avoid re-rasterizing huge
		// coarse building bricks in cascades 2-3 every single frame.
		const bool deform_only = !structural && entry.deforming;
		const bool deform_due = deform_only && (old->last_deform_frame == 0 || frame >= old->last_deform_frame + 12);
		const bool changed = structural || deform_due;
		if (moved) {
			// Always keep brick occupant counts exact across all cascades, but only
			// dirty cascades whose voxel pitch can actually resolve this displacement
			// (or whose brick membership range changed).
			for (int c = 0; c < CASCADES; c++) {
				const float size = BASE_PITCH * BRICK * (1 << c);
				const Vector3i base = Vector3i(uniforms.origin[c][0], uniforms.origin[c][1], uniforms.origin[c][2]) / BRICK;
				const Vector3i old_lo = Vector3i((old->bounds.position / size).floor()).max(base);
				const Vector3i old_hi = Vector3i((old->bounds.get_end() / size).floor()).min(base + Vector3i(7, 7, 7));
				const Vector3i new_lo = Vector3i((entry.bounds.position / size).floor()).max(base);
				const Vector3i new_hi = Vector3i((entry.bounds.get_end() / size).floor()).min(base + Vector3i(7, 7, 7));
				const bool brick_range_changed = old_lo != new_lo || old_hi != new_hi;
				const bool dirty_cascade = brick_range_changed || move_delta >= BASE_PITCH * real_t(1 << c) * real_t(0.125);
				const int old_delta = rebuild_occupancy ? 0 : -1;
				for (int z = old_lo.z; z <= old_hi.z; z++) {
					for (int y = old_lo.y; y <= old_hi.y; y++) {
						for (int x = old_lo.x; x <= old_hi.x; x++) {
							Brick &b = bricks[brick_index(Vector3i(x, y, z), c)];
							b.occupants += old_delta;
							DEV_ASSERT(b.occupants >= 0);
							if ((dirty_cascade || b.invalidate) && b.dirty_since == 0) {
								b.dirty_since = frame + 1;
							}
						}
					}
				}
				for (int z = new_lo.z; z <= new_hi.z; z++) {
					for (int y = new_lo.y; y <= new_hi.y; y++) {
						for (int x = new_lo.x; x <= new_hi.x; x++) {
							Brick &b = bricks[brick_index(Vector3i(x, y, z), c)];
							b.occupants += 1;
							DEV_ASSERT(b.occupants >= 0);
							if ((dirty_cascade || b.invalidate) && b.dirty_since == 0) {
								b.dirty_since = frame + 1;
							}
						}
					}
				}
			}
		} else if (changed || rebuild_occupancy) {
			int max_cascade = CASCADES - 1;
			if (deform_only && !rebuild_occupancy) {
				// Only re-capture cascades where the deforming mesh spans at least a voxel.
				const float extent = entry.bounds.get_longest_axis_size();
				max_cascade = 0;
				for (int c = 1; c < CASCADES; c++) {
					if (extent >= BASE_PITCH * float(1 << c) * 2.0f) {
						max_cascade = c;
					}
				}
			}
			// On scroll rebuilds, reuse old->bounds for sub-quantum jittering items so
			// occupant accounting matches the retained snapshot bounds exactly.
			const AABB &mark_bounds = (old && !structural) ? old->bounds : entry.bounds;
			mark(mark_bounds, changed, (rebuild_occupancy || !old) ? 1 : 0, max_cascade);
		}
		if (!old) {
			previous.insert(entry.id, { entry.bounds, entry.version, entry.layers, true, entry.deforming ? (frame + 1) : 0 });
		} else if (structural) {
			*old = { entry.bounds, entry.version, entry.layers, true, entry.deforming ? (frame + 1) : old->last_deform_frame };
		} else {
			old->seen = true;
			if (deform_due) {
				old->last_deform_frame = frame + 1;
			}
		}
	}
	for (auto it = previous.begin(); it != previous.end();) {
		auto current = it;
		++it;
		if (current->value.seen) {
			current->value.seen = false;
		} else {
			// Hidden, freed, changed layers or left the outer clipmap.
			mark(current->value.bounds, true, rebuild_occupancy ? 0 : -1);
			previous.remove(current);
		}
	}
	rebuild_occupancy = false;
}

bool RadianceCache::begin_capture(uint64_t p_pass, RID p_records) {
	if (!query_pass || p_pass != query_pass) {
		return false;
	}
	query_pass = 0;
	if (p_records.is_null()) {
		pending.geometry.clear();
		_reset_history();
		return false;
	}
	if (allocation_failed || (frame == 0 && !allocate())) {
		allocation_failed = true;
		pending.geometry.clear();
		return false;
	}
	frame++;
	_schedule_brick_jobs();
	// Clear only the diagnostics, allocation counters and list heads.
	if (!captures.is_empty() && RD::get_singleton()->buffer_clear(p_records, 0, offsetof(HybridGPU::CacheCapture, voxels)) != OK) {
		pending.geometry.clear();
		_reset_history();
		return false;
	}
	return true;
}

void RadianceCache::_schedule_brick_jobs() {
	captures.clear();
	memset(jobs, 0, sizeof(jobs));
	LocalVector<uint64_t> dirty;
	for (uint32_t i = 0; i < BRICKS; i++) {
		Brick &b = bricks[i];
		if (b.invalidate || (b.dirty_since && b.occupants == 0)) {
			// An aliased brick awaiting capture is unknown, not empty. Keep the
			// distinction in the brick mip until its first capture completes.
			jobs[i] = b.occupants > 0 ? 0x300u : 0x100u;
			b.invalidate = false;
			if (b.occupants == 0) {
				b.dirty_since = 0;
			}
		}
		if (b.dirty_since) {
			// Oldest first. Within an age, cover the camera in every cascade
			// before moving outwards. Physical torus order is unrelated to distance.
			const uint32_t cascade = i / 512;
			const int32_t *origin = uniforms.origin[cascade];
			const Vector3i local = b.world - Vector3i(origin[0], origin[1], origin[2]) / BRICK;
			const Vector3i radius = (local * 2 - Vector3i(7, 7, 7)).abs();
			const uint32_t shell = MAX(radius.x, MAX(radius.y, radius.z)) / 2;
			const uint32_t priority = shell * CASCADES + (CASCADES - 1 - cascade);
			dirty.push_back((b.dirty_since << 15) | (priority << 11) | i);
		}
	}
	// Only the admitted tickets need to be sorted. Keep their exact order
	// (oldest first, then priority and physical slot) across capture budgets.
	const uint32_t capture_count = MIN(dirty.size(), uint32_t(CAPTURE_BUDGET));
	if (dirty.size() > capture_count) {
		SortArray<uint64_t>().partial_sort(0, dirty.size(), capture_count, dirty.ptr());
	} else {
		dirty.sort();
	}
	uint32_t count = 0;
	for (uint32_t slot = 0; slot < capture_count; slot++) {
		const uint32_t i = dirty[slot] & (BRICKS - 1);
		const float size = BRICK * BASE_PITCH * (1 << (i / 512));
		Brick &b = bricks[i];
		b.dirty_since = 0;
		captures.push_back({ AABB(Vector3(b.world) * size, Vector3(size, size, size)), i, b.dominant_only });
		jobs[i] = (jobs[i] & 0x100u) | captures.size() | ((count + 1) << 16);
		jobs[BRICKS + count++] = i;
	}
	uniforms.counts[1] = uint32_t(frame);
	uniforms.counts[2] = count;
	uint32_t updates = 0;
	for (uint32_t i = 0; i < BRICKS; i++) {
		if (jobs[i] & 0x1ffu) {
			jobs[BRICKS + RELIGHT_BUDGET + updates++] = i;
		}
	}
	uniforms.counts[3] = updates;
}

void RadianceCache::_schedule_rolling_relight() {
	uint32_t count = uniforms.counts[2];
	// Keep the normal quota alongside captures. After a lighting cut, use the
	// full buffer for one traversal of the resident bricks.
	const bool recovering = relight_recovery_remaining != 0;
	const uint32_t budget = recovering ? RELIGHT_BUDGET : count + 24u;
	const uint32_t scans = recovering ? relight_recovery_remaining : BRICKS;
	uint32_t n = 0;
	for (; n < scans && count < budget; n++) {
		const uint32_t i = rolling++ % BRICKS;
		if (!jobs[i] && bricks[i].occupants > 0 && !bricks[i].dirty_since) {
			jobs[i] = (count + 1) << 16;
			jobs[BRICKS + count++] = i;
		}
	}
	if (recovering) {
		relight_recovery_remaining -= n;
	}
	uniforms.counts[2] = count;
}

bool RadianceCache::_lighting_changed(const Vector3 &p_reference, const Vector3 &p_current) {
	// A one-stop change for a fixed spectrum. Compare each source in its own
	// units and use the largest channel so a color or sign change also counts.
	const Vector3 reference = p_reference.abs();
	const Vector3 current = p_current.abs();
	const Vector3 delta = (p_reference - p_current).abs();
	const real_t peak = MAX(reference[reference.max_axis_index()], current[current.max_axis_index()]);
	return delta[delta.max_axis_index()] > 0.5 * peak;
}

bool RadianceCache::_track_light(RID p_light, const Vector3 &p_energy, const AABB &p_bounds, bool p_directional) {
	LightHistory *history = light_history.getptr(p_light);
	if (!history) {
		light_history.insert(p_light, { p_energy, p_energy, p_bounds, frame, p_directional });
		// A local light entering through a scrolling boundary had no influence
		// on the old query volume.
		return p_directional || lighting_region.intersects_inclusive(p_bounds);
	}
	const bool changed = _lighting_changed(history->reference, p_energy);
	history->energy = p_energy;
	history->bounds = p_bounds;
	history->last_seen = frame;
	return changed;
}

bool RadianceCache::_update_lighting_history(RID p_sky, float p_sky_energy, const Vector3 &p_ambient, float p_exposure, const AABB &p_region, bool p_lights_changed) {
	bool reset = p_lights_changed || p_sky != lighting_sky ||
			_lighting_changed(Vector3(reference_sky_energy, 0, 0), Vector3(p_sky_energy, 0, 0)) ||
			_lighting_changed(reference_ambient, p_ambient) ||
			_lighting_changed(Vector3(cache_exposure, 0, 0), Vector3(p_exposure, 0, 0));
	for (auto it = light_history.begin(); it != light_history.end();) {
		auto entry = it;
		++it;
		if (entry->value.last_seen != frame) {
			reset |= entry->value.directional || p_region.intersects_inclusive(entry->value.bounds);
			light_history.remove(entry);
		}
	}
	lighting_region = p_region;
	if (!ready || reset) {
		lighting_sky = p_sky;
		reference_sky_energy = p_sky_energy;
		reference_ambient = p_ambient;
		for (auto &entry : light_history) {
			entry.value.reference = entry.value.energy;
		}
	}
	const bool cut = ready && reset;
	uniforms.exposure_ratio = ready && !cut && p_exposure != cache_exposure ? p_exposure / cache_exposure : 1.0f;
	if (cut) {
		relight_recovery_remaining = BRICKS;
	}
	return cut;
}

void RadianceCache::_reset_history() {
	// A failed upload or binding must not publish a frame with new origins and
	// stale torus contents. Retry a complete invalidation without reallocating.
	ready = false;
	scenario = RID();
}

void RadianceCache::_capture_readback(const PackedByteArray &p_bytes, ObjectID p_cache_id, const PackedInt32Array &p_tickets) {
	// The viewport can release its cache while this copy is in flight.
	if (RadianceCache *cache = Object::cast_to<RadianceCache>(ObjectDB::get_instance(p_cache_id))) {
		cache->overflow(p_bytes, p_tickets);
	}
}

void RadianceCache::overflow(const PackedByteArray &p_bytes, const PackedInt32Array &p_tickets) {
	if (p_bytes.size() < 4) {
		return;
	}
	uint32_t mask;
	memcpy(&mask, p_bytes.ptr(), sizeof(mask));
	for (int slot = 0; slot < p_tickets.size() / 2; slot++) {
		if (mask & (1u << slot)) {
			Brick &b = bricks[p_tickets[2 * slot]];
			if (b.generation == uint32_t(p_tickets[2 * slot + 1])) {
				if (!b.dominant_only) {
					b.dominant_only = true;
					b.dirty_since = frame + 1; // One retry; never spin on persistent overdraw.
				}
				WARN_PRINT_ONCE("Radiance capture exhausted its spill budget. Keeping complete records and retrying dominant faces once.");
			}
		}
	}
}

static void store_vector(float *r_dst, const Vector3 &p_vector) {
	r_dst[0] = p_vector.x;
	r_dst[1] = p_vector.y;
	r_dst[2] = p_vector.z;
}

bool RadianceCache::upload_lights(float p_exposure, bool &r_lights_changed) {
	static_assert(RSE::LIGHT_DIRECTIONAL == 0 && RSE::LIGHT_OMNI == 1 && RSE::LIGHT_SPOT == 2 && RSE::LIGHT_AREA == 3);
	LightStorage *storage = LightStorage::get_singleton();
	const bool physical = RendererSceneRenderRD::get_singleton()->is_using_physical_light_units();
	LocalVector<HybridGPU::CacheLight> data;
	for (RID instance : pending.lights) {
		RID base = storage->light_instance_get_base_light(instance);
		const auto type = storage->light_get_type(base);
		auto param = [storage, base](RSE::LightParam p_param) { return storage->light_get_param(base, p_param); };
		float energy = param(RSE::LIGHT_PARAM_ENERGY) * param(RSE::LIGHT_PARAM_INDIRECT_ENERGY);
		if (energy == 0.0f) {
			continue;
		}
		if (storage->light_is_negative(base)) {
			energy = -energy;
		}
		if (physical) {
			energy *= param(RSE::LIGHT_PARAM_INTENSITY);
			if (type != RSE::LIGHT_DIRECTIONAL) {
				energy /= Math::PI * (type == RSE::LIGHT_OMNI ? 4.0 : type == RSE::LIGHT_AREA ? 2.0
																							  : 1.0);
			}
		} else {
			energy *= Math::PI;
		}
		const Transform3D xform = storage->light_instance_get_base_transform(instance);
		HybridGPU::CacheLight light = {};
		light.type_mask[0] = type;
		light.type_mask[1] = storage->light_get_cull_mask(base);
		store_vector(light.position_range, xform.origin);
		light.position_range[3] = MAX(0.001f, param(RSE::LIGHT_PARAM_RANGE));
		store_vector(light.direction_cos, -xform.basis.get_column(2).normalized());
		light.direction_cos[3] = Math::cos(Math::deg_to_rad(param(RSE::LIGHT_PARAM_SPOT_ANGLE)));
		light.right_spot[3] = 1.0f / MAX(0.001f, param(RSE::LIGHT_PARAM_SPOT_ATTENUATION));
		light.up_shadow[3] = storage->light_has_shadow(base) ? param(RSE::LIGHT_PARAM_SHADOW_OPACITY) : 0.0f;
		if (type == RSE::LIGHT_AREA) {
			Vector2 size = storage->light_area_get_size(base);
			store_vector(light.right_spot, xform.basis.get_column(0).normalized() * (0.5f * size.x));
			store_vector(light.up_shadow, xform.basis.get_column(1).normalized() * (0.5f * size.y));
			if (!storage->light_area_get_normalize_energy(base)) {
				energy *= size.x * size.y;
			}
		}
		const Color color = storage->light_get_color(base).srgb_to_linear() * energy;
		const Vector3 source_energy(color.r, color.g, color.b);
		if (source_energy == Vector3()) {
			continue;
		}
		const bool directional = type == RSE::LIGHT_DIRECTIONAL;
		const AABB bounds = directional ? AABB() : xform.xform(storage->light_get_aabb(base));
		r_lights_changed |= _track_light(instance, source_energy, bounds, directional);
		// Store camera-exposed radiance so physical light units stay well within FP16 range.
		store_vector(light.energy_attenuation, source_energy * p_exposure);
		light.energy_attenuation[3] = param(RSE::LIGHT_PARAM_ATTENUATION);
		data.push_back(light);
	}
	uniforms.counts[0] = data.size();
	RD *rd = RD::get_singleton();
	if (lights.is_null() || data.size() > light_capacity) {
		if (lights.is_valid()) {
			rd->free_rid(lights);
		}
		light_capacity = Math::nearest_power_of_2_templated(MAX(1u, data.size()));
		lights = rd->storage_buffer_create(light_capacity * sizeof(HybridGPU::CacheLight));
	}
	return lights.is_valid() && (data.is_empty() || rd->buffer_update(lights, 0, data.size() * sizeof(HybridGPU::CacheLight), data.ptr()) == OK);
}

RID RadianceCache::setup_sky(RID p_environment, RID p_sky, const Color &p_background, bool p_array, float p_exposure, float &r_sky_energy) {
	RendererSceneRenderRD *renderer = RendererSceneRenderRD::get_singleton();
	RID sky_radiance;
	Color ambient = p_background.srgb_to_linear();
	uniforms.ambient[3] = 0.0f;
	if (renderer->is_environment(p_environment)) {
		const auto source = renderer->environment_get_ambient_source(p_environment);
		const auto bg = renderer->environment_get_background(p_environment);
		const float background_energy = renderer->environment_get_bg_energy_multiplier(p_environment);
		const bool use_sky = source == RSE::ENV_AMBIENT_SOURCE_SKY || (source == RSE::ENV_AMBIENT_SOURCE_BG && bg == RSE::ENV_BG_SKY);
		if (source == RSE::ENV_AMBIENT_SOURCE_BG && (bg == RSE::ENV_BG_CLEAR_COLOR || bg == RSE::ENV_BG_COLOR)) {
			if (bg == RSE::ENV_BG_COLOR) {
				ambient = renderer->environment_get_bg_color(p_environment).srgb_to_linear();
			}
			ambient *= background_energy;
		} else if (use_sky || source == RSE::ENV_AMBIENT_SOURCE_COLOR) {
			ambient = renderer->environment_get_ambient_light(p_environment).srgb_to_linear() * renderer->environment_get_ambient_light_energy(p_environment);
		} else {
			ambient = Color();
		}
		// The sky draw set may own a 2D first-layer view; cache shaders sample the full octmap.
		const SkyRD::Sky *sky = p_sky.is_valid() ? renderer->get_sky()->get_sky(renderer->environment_get_sky(p_environment)) : nullptr;
		if (sky && sky->radiance == p_sky) {
			sky_radiance = sky->radiance;
			r_sky_energy = background_energy * renderer->environment_get_bg_intensity(p_environment);
			const Basis rotation = renderer->environment_get_sky_orientation(p_environment).inverse();
			for (int i = 0; i < 3; i++) {
				store_vector(uniforms.sky_rotation[i], rotation.get_column(i));
			}
			uniforms.sky_rotation[0][3] = sky->uv_border_size;
			const float sky_scale = renderer->get_sky()->sky_get_radiance_scale(p_environment, p_exposure);
			if (use_sky) {
				const float mix = renderer->environment_get_ambient_sky_contribution(p_environment);
				ambient *= 1.0f - mix;
				uniforms.ambient[3] = mix * sky_scale;
			}
		}
	}
	store_vector(uniforms.ambient, Vector3(ambient.r, ambient.g, ambient.b));
	return sky_radiance.is_valid() ? sky_radiance : TextureStorage::get_singleton()->texture_rd_get_default(p_array ? TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK : TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
}

void RadianceCache::update_and_relight(Kernels *p_kernels, RID p_records, RID p_environment, RID p_sky, const Color &p_background, float p_exposure) {
	pending.geometry.clear();
	RD *rd = RD::get_singleton();
	UniformSetCacheRD *sets = UniformSetCacheRD::get_singleton();
	bool lights_changed = false;
	const bool uploaded = upload_lights(p_exposure, lights_changed);
	pending.lights.clear();
	float sky_energy = 0.0f;
	sky_texture = setup_sky(p_environment, p_sky, p_background, p_kernels->sky_array, p_exposure, sky_energy);
	const bool gi_enabled = RadianceGI::is_enabled();
	uniforms.ambient_scale = gi_enabled ? RadianceGI::indirect_energy() : 0.0f;
	uniforms.bounce_intensity = gi_enabled ? RadianceGI::bounce_intensity() : 1.0f;
	uniforms.exposure_normalization = p_exposure;
	const int32_t *origin = uniforms.origin[CASCADES - 1];
	const float pitch = BASE_PITCH * (1 << (CASCADES - 1));
	const AABB region(Vector3(origin[0], origin[1], origin[2]) * pitch, Vector3(SIDE, SIDE, SIDE) * pitch);
	const Vector3 ambient(uniforms.ambient[0], uniforms.ambient[1], uniforms.ambient[2]);
	const bool reset_radiance = _update_lighting_history(sky_texture, sky_energy, ambient, p_exposure, region, lights_changed);
	const float exposure_ratio = uniforms.exposure_ratio;
	_schedule_rolling_relight();
	const uint32_t updates = uniforms.counts[3];
	const uint32_t relight_count = uniforms.counts[2];
	// The unscheduled tail of both compact lists is never addressed.
	const uint32_t work_words = BRICKS + (updates ? RELIGHT_BUDGET + updates : relight_count);
	if (!uploaded || rd->buffer_update(frame_buffer, 0, sizeof(uniforms), &uniforms) != OK ||
			((updates || relight_count) && rd->buffer_update(work, 0, work_words * sizeof(uint32_t), jobs) != OK)) {
		_reset_history();
		return;
	}
	cache_exposure = p_exposure;

	// All raster lists have ended. Read just the diagnostic header asynchronously;
	// delayed reports carry torus generations, never borrowed geometry pointers.
	if (!captures.is_empty()) {
		PackedInt32Array tickets;
		for (const Capture &capture : captures) {
			tickets.push_back(capture.brick);
			tickets.push_back(bricks[capture.brick].generation);
		}
		if (rd->buffer_get_data_async(p_records, callable_mp_static(&RadianceCache::_capture_readback).bind(get_instance_id(), tickets), 0, 16) != OK) {
			WARN_PRINT_ONCE("Radiance overflow readback unavailable; bounded fallback remains enabled.");
		}
	}

	const auto texture = [](int p_binding, RID p_id) { return RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, p_binding, p_id); };
	const auto image = [](int p_binding, RID p_id) { return RD::Uniform(RD::UNIFORM_TYPE_IMAGE, p_binding, p_id); };
	const auto storage = [](int p_binding, RID p_id) { return RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, p_binding, p_id); };
	RID *shaders = p_kernels->shaders;
	RD::Uniform frame_uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, frame_buffer);
	RID reduce;
	RID mip_sets[4];
	if (updates) {
		RD::Uniform reduce_frame_uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 5, frame_buffer);
		reduce = sets->get_cache(shaders[Kernels::REDUCE], 0, storage(0, p_records), storage(1, work), image(2, surface), image(3, layers), image(4, radiance), reduce_frame_uniform);
		for (int level = 0; level < 4; level++) {
			mip_sets[level] = sets->get_cache(shaders[Kernels::OCCUPANCY], 0, texture(0, level ? mips[level - 1] : surface), image(1, mips[level]), storage(2, work));
			if (mip_sets[level].is_null()) {
				_reset_history();
				return;
			}
		}
	}
	// cache_sky_miss samples mip 2, just like the fallback in deferred lighting.
	// The non-mipmapped sampler clamps even explicit textureLod calls to level 0.
	sky_sampler = MaterialStorage::get_singleton()->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	RD::Uniform sky_uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 4, sky_sampler);
	sky_uniform.append_id(sky_texture);
	RID relight = sets->get_cache(shaders[Kernels::RELIGHT], 0, frame_uniform, texture(1, surface), texture(2, occupancy), storage(5, work), storage(6, lights), texture(7, layers), storage(8, direct));
	RID bounce = sets->get_cache(shaders[Kernels::BOUNCE], 0, frame_uniform, texture(1, surface), texture(2, occupancy), texture(3, radiance), sky_uniform, storage(5, work), storage(6, direct), storage(7, staging));
	RID commit_set = sets->get_cache(shaders[Kernels::COMMIT], 0, storage(0, work), image(2, radiance), storage(3, staging));
	const bool update_radiance_history = reset_radiance || exposure_ratio != 1.0f;
	const Kernels::Pass history_pass = reset_radiance ? Kernels::RESET_RADIANCE : Kernels::RESCALE;
	RID history_set;
	if (reset_radiance) {
		history_set = sets->get_cache(shaders[history_pass], 0, image(2, radiance));
	} else if (update_radiance_history) {
		RD::Uniform history_frame(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 1, frame_buffer);
		history_set = sets->get_cache(shaders[history_pass], 0, history_frame, image(2, radiance));
	}
	if ((updates && reduce.is_null()) || relight.is_null() || bounce.is_null() || commit_set.is_null() ||
			(update_radiance_history && history_set.is_null())) {
		_reset_history();
		return;
	}

	rd->draw_command_begin_label("World radiance cache");
	if (update_radiance_history) {
		// Update both radiance slabs before reduction and bounce consume them.
		RD::ComputeListID list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, p_kernels->pipelines[history_pass]);
		rd->compute_list_bind_uniform_set(list, history_set, 0);
		rd->compute_list_dispatch_threads(list, 4 * SIDE, SIDE, SIDE * CASCADES);
		rd->compute_list_end();
	}
	if (updates) {
		RD::ComputeListID list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, p_kernels->pipelines[Kernels::REDUCE]);
		rd->compute_list_bind_uniform_set(list, reduce, 0);
		rd->compute_list_dispatch_threads(list, 2 * BRICK, BRICK, BRICK * updates);
		for (uint32_t level = 0; level < 4; level++) {
			rd->compute_list_add_barrier(list);
			rd->compute_list_bind_compute_pipeline(list, p_kernels->pipelines[Kernels::OCCUPANCY]);
			rd->compute_list_bind_uniform_set(list, mip_sets[level], 0);
			HybridGPU::CachePush push = { level, updates, {} };
			rd->compute_list_set_push_constant(list, &push, sizeof(push));
			const uint32_t side = BRICK >> level;
			rd->compute_list_dispatch_threads(list, side, side, side * updates);
		}
		rd->compute_list_end();
	}
	if (relight_count) {
		RD::ComputeListID list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, p_kernels->pipelines[Kernels::RELIGHT]);
		rd->compute_list_bind_uniform_set(list, relight, 0);
		rd->compute_list_dispatch_threads(list, 2 * BRICK, BRICK, BRICK * relight_count);
		rd->compute_list_end();
		list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, p_kernels->pipelines[Kernels::BOUNCE]);
		rd->compute_list_bind_uniform_set(list, bounce, 0);
		rd->compute_list_dispatch_threads(list, 2 * BRICK, BRICK, BRICK * relight_count);
		rd->compute_list_end();
		list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, p_kernels->pipelines[Kernels::COMMIT]);
		rd->compute_list_bind_uniform_set(list, commit_set, 0);
		rd->compute_list_dispatch_threads(list, 2 * BRICK, BRICK, BRICK * relight_count);
		rd->compute_list_end();
	}
	rd->draw_command_end_label();
	if (reset_radiance) {
		lighting_reset_frame = Engine::get_singleton()->get_frames_drawn();
	}
	ready = true;
}

} // namespace RendererRD
