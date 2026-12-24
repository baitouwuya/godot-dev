/**************************************************************************/
/*  test_hybrid_deferred.cpp                                             */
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

#include "tests/test_macros.h"

TEST_FORCE_LINK(test_hybrid_deferred)

#if defined(RD_ENABLED) && defined(FORWARD_RD_ENABLED)

#include "core/math/math_funcs_binary.h"
#include "core/os/os.h"
#include "scene/main/viewport.h"
#include "servers/rendering/renderer_rd/environment/sky.h"
#include "servers/rendering/renderer_rd/forward_clustered/scene_shader_forward_clustered.h"
#include "servers/rendering/renderer_rd/hybrid_deferred/hybrid_device_preflight.h"
#include "servers/rendering/renderer_rd/hybrid_deferred/meshlet_culling.h"
#include "servers/rendering/renderer_rd/hybrid_deferred/radiance_gi.h"
#include "servers/rendering/renderer_rd/renderer_compositor_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/meshlet_builder.h"

#include <iterator>

namespace RendererRD {

struct RadianceCacheTestAccess {
	static void schedule(RadianceCache &r_cache) {
		r_cache.frame++;
		r_cache._schedule_brick_jobs();
		r_cache._schedule_rolling_relight();
	}
	static bool lighting_frame(RadianceCache &r_cache, float p_sky_energy, float p_exposure, const AABB &p_region, RID p_light = RID(), const Vector3 &p_light_energy = Vector3(), const AABB &p_light_bounds = AABB(), bool p_directional = false) {
		r_cache.frame++;
		const bool changed = p_light.is_valid() && r_cache._track_light(p_light, p_light_energy, p_light_bounds, p_directional);
		const bool reset = r_cache._update_lighting_history(RID(), p_sky_energy, Vector3(), p_exposure, p_region, changed);
		r_cache.cache_exposure = p_exposure;
		r_cache.ready = true;
		return reset;
	}
	static void fill_bricks(RadianceCache &r_cache) {
		for (auto &brick : r_cache.bricks) {
			brick.occupants = 1;
			brick.invalidate = false;
		}
	}
	static uint32_t recovery_remaining(const RadianceCache &p_cache) { return p_cache.relight_recovery_remaining; }
	static const auto &brick(const RadianceCache &p_cache, uint32_t p_slot) { return p_cache.bricks[p_slot]; }
	static uint32_t job(const RadianceCache &p_cache, uint32_t p_slot) { return p_cache.jobs[p_slot]; }
	static void capture_readback(ObjectID p_cache_id, const PackedInt32Array &p_tickets) {
		PackedByteArray diagnostics;
		diagnostics.resize(16);
		const uint32_t mask = 1; // Capture slot 0 overflowed.
		memcpy(diagnostics.ptrw(), &mask, sizeof(mask));
		RadianceCache::_capture_readback(diagnostics, p_cache_id, p_tickets);
	}
};

} // namespace RendererRD

struct RendererCompositorRDTestAccess {
	using SceneRenderer = RendererCompositorRD::SceneRenderer;
	using HybridSupport = RendererCompositorRD::HybridSupport;

	static SceneRenderer resolve(const String &p_method, bool p_mobile_available, bool p_forward_available, HybridSupport p_hybrid_support) {
		return RendererCompositorRD::_resolve_scene_renderer(p_method, p_mobile_available, p_forward_available, p_hybrid_support);
	}
};

namespace TestHybridDeferred {

using namespace RendererRD;

TEST_CASE("[HybridDeferred] Octmap decoding applies energy, intensity and exposure exactly once") {
	constexpr float exposure = 450.0f / 3072007.0f;
	constexpr float intensity = 22500.0f;
	constexpr float brightness = exposure * intensity;
	for (float encoding : { 1.0f, 0.5f }) { // Clustered and Mobile octmaps.
		const auto sample = [encoding](float p_energy, float p_intensity, float p_exposure, float p_bake) {
			return encoding * p_bake * SkyRD::radiance_scale(p_energy, p_intensity, p_exposure, encoding, p_bake);
		};
		CHECK(Math::is_equal_approx(sample(1, intensity, exposure, brightness), brightness));
		CHECK(Math::is_equal_approx(sample(2, intensity, exposure, brightness), 2 * brightness));
		CHECK(Math::is_equal_approx(sample(1, intensity, 2 * exposure, brightness), 2 * brightness));
		CHECK(Math::is_equal_approx(sample(1, 2 * intensity, exposure, brightness), 2 * brightness));
		CHECK(Math::is_equal_approx(sample(1, intensity, 2 * exposure, 2 * brightness), 2 * brightness));
		CHECK(Math::is_equal_approx(sample(1, 2 * intensity, exposure, 2 * brightness), 2 * brightness));
		CHECK(Math::is_equal_approx(sample(1, 1, 1, 0.00001f), 1.0f));
		CHECK(sample(0, intensity, exposure, brightness) == 0.0f);
		CHECK(SkyRD::radiance_scale(1, intensity, exposure, encoding, 0) == 0.0f);
	}
}

TEST_CASE("[HybridDeferred] Lighting cuts discard exposed history and accelerate one relight sweep") {
	Ref<RadianceCache> cache;
	cache.instantiate();
	const AABB region(Vector3(), Vector3(128, 128, 128));
	const RID sun = RID::from_uint64(1);
	constexpr float day_exposure = 450.0f / 3072007.0f;
	constexpr float night_exposure = 250000.0f / 3072007.0f;
	auto update = [&](float p_sun, float p_sky, float p_exposure) {
		return RadianceCacheTestAccess::lighting_frame(*cache.ptr(), p_sky, p_exposure, region, sun, Vector3(p_sun, p_sun, p_sun), AABB(), true);
	};
	CHECK_FALSE(update(75000, 22500, day_exposure));
	CHECK_FALSE(update(75000, 22500, 1.25f * day_exposure));
	CHECK_EQ(cache->get_frame().exposure_ratio, doctest::Approx(1.25f));
	CHECK(update(3, 0.9f, night_exposure));
	CHECK_EQ(cache->get_frame().exposure_ratio, 1.0f);
	CHECK_FALSE(update(3, 0.9f, night_exposure));

	RadianceCacheTestAccess::fill_bricks(*cache.ptr());
	for (int i = 0; i < RadianceCache::BRICKS / RadianceCache::RELIGHT_BUDGET; i++) {
		RadianceCacheTestAccess::schedule(*cache.ptr());
		CHECK_EQ(cache->get_frame().counts[2], RadianceCache::RELIGHT_BUDGET);
	}
	CHECK_EQ(RadianceCacheTestAccess::recovery_remaining(*cache.ptr()), 0u);
	RadianceCacheTestAccess::schedule(*cache.ptr());
	CHECK_EQ(cache->get_frame().counts[2], 24u);
	CHECK(update(75000, 22500, day_exposure));
	CHECK_EQ(cache->get_frame().exposure_ratio, 1.0f);
}

TEST_CASE("[HybridDeferred] Lighting history detects accumulated source drift and distinguishes light toggles from scroll") {
	Ref<RadianceCache> cache;
	cache.instantiate();
	const AABB region(Vector3(), Vector3(128, 128, 128));
	const RID lamp = RID::from_uint64(1);
	const AABB lamp_bounds(Vector3(2, 2, 2), Vector3(1, 1, 1));
	auto update = [&](float p_sky, float p_exposure, const AABB &p_region, float p_lamp) {
		return RadianceCacheTestAccess::lighting_frame(*cache.ptr(), p_sky, p_exposure, p_region,
				p_lamp == 0.0f ? RID() : lamp, Vector3(p_lamp, p_lamp, p_lamp), lamp_bounds);
	};
	CHECK_FALSE(update(100, 1, region, 0));
	CHECK_FALSE(update(80, 1, region, 0));
	CHECK_FALSE(update(60, 1, region, 0));
	CHECK(update(49, 1, region, 0));
	CHECK(update(49, 4, region, 0)); // Large exposure-only cut.
	CHECK(update(49, 4, region, 1));
	CHECK_FALSE(update(49, 4, region, 0.75f));
	CHECK(update(49, 4, region, 0.49f)); // Local-light-only drift.
	CHECK(update(49, 4, region, 0));
	CHECK(update(49, 4, region, 1));
	const AABB scrolled(Vector3(16, 0, 0), region.size);
	CHECK_FALSE(update(49, 4, scrolled, 0));
	CHECK_FALSE(update(49, 4, region, 1));
	CHECK(update(49, 0, region, 1));
	CHECK_FALSE(update(49, 0, region, 1));
	CHECK_EQ(cache->get_frame().exposure_ratio, 1.0f);
	CHECK(update(49, 4, region, 1));
	CHECK_EQ(cache->get_frame().exposure_ratio, 1.0f);
}

TEST_CASE("[HybridDeferred] Empty world gathers expose no ray query resources") {
	Ref<RadianceCache> cache;
	cache.instantiate();
	LocalVector<AABB> regions;
	// A camera can move within a stationary cache brick. TLAS distance
	// culling must use the current position, not the snapped clipmap origin.
	for (const Vector3 &camera : { Vector3(), Vector3(0.75, 0, -0.5) }) {
		regions.clear();
		cache->prepare_world_region_query(RID::from_uint64(1), camera, regions);
		cache->submit(RendererSceneRender::WorldRegionResult(), 1);
		RadianceCacheTestAccess::schedule(*cache.ptr());
		CHECK_EQ(cache->get_camera_position(), camera);
		HybridRTScene &scene = cache->get_rt_scene();
		scene.update(cache->get_geometry(), cache->get_camera_position(), 48.0f);
		CHECK_FALSE(scene.is_valid());
		CHECK_EQ(scene.get_instance_count(), 0u);
		CHECK(scene.get_tlas().is_null());
		CHECK(scene.get_instance_data_buffer().is_null());
	}
}

TEST_CASE("[HybridDeferred] A shader swap cannot cancel the cache material revision") {
	Ref<RadianceCache> cache;
	cache.instantiate();
	LocalVector<AABB> regions;
	cache->prepare_world_region_query(RID::from_uint64(1), Vector3(), regions);
	const AABB bounds(Vector3(2.25, 2.25, 2.25), Vector3(0.5, 0.5, 0.5));
	auto submit = [&](uint64_t p_content, uint64_t p_material) {
		RendererSceneRender::WorldRegionResult result;
		const uint64_t version = RadianceCache::combine_material_revision(p_content, p_material);
		result.geometry.push_back({ RID::from_uint64(2), nullptr, bounds, version, 1, false });
		cache->submit(std::move(result), 1);
		RadianceCacheTestAccess::schedule(*cache.ptr());
	};
	submit(1, 2);
	CHECK_EQ(cache->get_captures().size(), RadianceCache::CASCADES);
	submit(1, 2);
	CHECK(cache->get_captures().is_empty());
	// The old additive key was 3 for both pairs.
	submit(2, 1);
	CHECK_EQ(cache->get_captures().size(), RadianceCache::CASCADES);
	submit(2, 2);
	CHECK_EQ(cache->get_captures().size(), RadianceCache::CASCADES);
}

TEST_CASE("[HybridDeferred] Effective temporal scaling suppresses 3D MSAA") {
	for (RSE::ViewportMSAA msaa : { RSE::VIEWPORT_MSAA_DISABLED, RSE::VIEWPORT_MSAA_2X, RSE::VIEWPORT_MSAA_4X, RSE::VIEWPORT_MSAA_8X }) {
		for (RSE::ViewportScaling3DMode mode : { RSE::VIEWPORT_SCALING_3D_MODE_FSR2, RSE::VIEWPORT_SCALING_3D_MODE_FSR3, RSE::VIEWPORT_SCALING_3D_MODE_METALFX_TEMPORAL }) {
			CHECK_EQ(RSE::viewport_msaa_3d_for_scaling_mode(mode, msaa), RSE::VIEWPORT_MSAA_DISABLED);
		}
		// Includes the bilinear fallback for unsupported temporal upscalers.
		for (RSE::ViewportScaling3DMode mode : { RSE::VIEWPORT_SCALING_3D_MODE_OFF, RSE::VIEWPORT_SCALING_3D_MODE_BILINEAR, RSE::VIEWPORT_SCALING_3D_MODE_NEAREST,
				 RSE::VIEWPORT_SCALING_3D_MODE_FSR, RSE::VIEWPORT_SCALING_3D_MODE_METALFX_SPATIAL }) {
			CHECK_EQ(RSE::viewport_msaa_3d_for_scaling_mode(mode, msaa), msaa);
		}
	}
}

TEST_CASE("[HybridDeferred] GPU buffer ABI and debug enum values") {
	using namespace HybridGPU;
	using Shader = RendererSceneRenderImplementation::SceneShaderForwardClustered;
	Shader::ShaderSpecialization specialization = {};
	specialization.use_lightmap_specular = true;
	CHECK_EQ(specialization.packed_1, 1u << 6);
	specialization.material_feedback = true;
	CHECK_EQ(specialization.packed_1, (1u << 6) | (1u << 7));
	specialization.hybrid_route_mask = true;
	CHECK_EQ(specialization.packed_1, (1u << 6) | (1u << 7) | (1u << 8));
	CHECK_EQ(specialization.packed_0, 0u);
	CHECK_EQ(specialization.packed_2, 0u);

	CHECK_EQ(sizeof(Metadata), 16);
	CHECK_EQ(offsetof(Metadata, flags), 12);
	CHECK_EQ(LIGHTING_NO_OMNI, 2u);
	CHECK_EQ(LIGHTING_NO_SPOT, 4u);
	CHECK_EQ(LIGHTING_NO_PROBES, 8u);
	CHECK_EQ(sizeof(LightingPushConstant), 32);
	CHECK_EQ(offsetof(LightingPushConstant, flags), 4);
	CHECK_EQ(offsetof(LightingPushConstant, max_trace_distance), 16);
	CHECK_EQ(offsetof(LightingPushConstant, sc_packed_1), 28);
	CHECK_EQ(sizeof(LightingUniforms), 208);
	CHECK_EQ(offsetof(LightingUniforms, prev_view_projection), 128);
	CHECK_EQ(sizeof(RadianceGIUniforms), 400);
	CHECK_EQ(offsetof(RadianceGIUniforms, previous_view_projection), 192);
	CHECK_EQ(offsetof(RadianceGIUniforms, region), 320);
	CHECK_EQ(offsetof(RadianceGIUniforms, jitter), 336);
	CHECK_EQ(offsetof(RadianceGIUniforms, settings), 352);
	CHECK_EQ(offsetof(RadianceGIUniforms, state), 368);
	CHECK_EQ(offsetof(RadianceGIUniforms, eye_offset), 384);
	CHECK_EQ(sizeof(HybridRTScene::RTInstanceData), 32);
	CHECK_EQ(offsetof(HybridRTScene::RTInstanceData, emission_metallic), 16);
	CHECK_EQ(sizeof(CacheVoxelHeader), 8);
	CHECK_EQ(offsetof(CacheVoxelHeader, count), 0);
	CHECK_EQ(offsetof(CacheVoxelHeader, spill_head), 4);
	CHECK_EQ(sizeof(CacheVoxel), 320);
	CHECK_EQ(offsetof(CacheVoxel, records), 0);
	CHECK_EQ(offsetof(CacheVoxel, record_layers), 256);
	CHECK_EQ(sizeof(CacheCapture), 7471184);
	CHECK_EQ(offsetof(CacheCapture, headers), 80);
	CHECK_EQ(offsetof(CacheCapture, voxels), 131152); // Prefix cleared; payload survives until overwritten.
	CHECK_EQ(offsetof(CacheCapture, spill), 5374032);
	CHECK_EQ(sizeof(CacheSpill), 32);
	CHECK_EQ(offsetof(CacheSpill, layers), 16);
	CHECK_EQ(offsetof(CacheSpill, next), 20);
	CHECK_EQ(sizeof(CacheLight), 96);
	CHECK_EQ(offsetof(CacheLight, type_mask), 80);
	CHECK_EQ(sizeof(CacheIrradiance), 16);
	CHECK_EQ(sizeof(CacheFrame), 160);
	CHECK_EQ(offsetof(CacheFrame, counts), 128);
	CHECK_EQ(sizeof(CachePush), 16);
	CHECK_EQ(offsetof(CachePush, brick_count), 4);

	CHECK_EQ(int(RSE::VIEWPORT_DEBUG_DRAW_AREA_LIGHT_ATLAS), 28);
	CHECK_EQ(int(Viewport::DEBUG_DRAW_AREA_LIGHT_ATLAS), 28);
	CHECK_EQ(int(RSE::VIEWPORT_DEBUG_DRAW_HYBRID_GBUFFER_ALBEDO), 29);
	CHECK_EQ(int(Viewport::DEBUG_DRAW_HYBRID_GBUFFER_ALBEDO), 29);
	CHECK_EQ(int(RSE::VIEWPORT_DEBUG_DRAW_HYBRID_HISTORY_CONFIDENCE), 36);
	CHECK_EQ(int(Viewport::DEBUG_DRAW_HYBRID_HISTORY_CONFIDENCE), 36);
}

TEST_CASE("[HybridDeferred] Meshlet eligibility distinguishes spatial position writes from reads") {
	ShaderCompiler compiler;
	compiler.initialize({});
	const auto check = [&](const char *p_code, bool p_writes_vertex, bool p_writes_position) {
		bool writes_vertex = false;
		bool writes_position = false;
		ShaderCompiler::IdentifierActions actions;
		actions.entry_point_stages["vertex"] = ShaderCompiler::STAGE_VERTEX;
		actions.write_flag_pointers["VERTEX"] = &writes_vertex;
		actions.write_flag_pointers["POSITION"] = &writes_position;
		ShaderCompiler::GeneratedCode generated;
		const String shader = String("shader_type spatial; ") + p_code;
		REQUIRE_EQ(compiler.compile(RSE::SHADER_SPATIAL, shader, &actions, String(), generated), OK);
		CHECK_EQ(writes_vertex, p_writes_vertex);
		CHECK_EQ(writes_position, p_writes_position);
	};
	check("void vertex() { UV = UV * vec2(2.0) + VERTEX.xz; }", false, false);
	check("void vertex() { float a[2]; a = { VERTEX.x, VERTEX.z }; UV.x = a[0]; }", false, false);
	check("void vertex() { float a[2]; a[int(abs(VERTEX.x))] = 1.0; }", false, false);
	check("void vertex() { VERTEX[1] += 1.0; }", true, false);
	check("void vertex() { VERTEX.y++; }", true, false);
	check("void vertex() { ++VERTEX.y; }", true, false);
	check("void move(inout vec3 p) { p.y += 1.0; } void vertex() { move(VERTEX); }", true, false);
	check("void vertex() { POSITION = vec4(VERTEX, 1.0); }", false, true);
}

TEST_CASE("[HybridDeferred] Meshlet descriptors match the std430 sphere and four uints") {
	CHECK_EQ(sizeof(MeshletGPU), 32);
	CHECK_EQ(alignof(MeshletGPU), 16);
	CHECK_EQ(offsetof(MeshletGPU, center), 0);
	CHECK_EQ(offsetof(MeshletGPU, radius), 12);
	CHECK_EQ(offsetof(MeshletGPU, packed_cone), 16);
	CHECK_EQ(offsetof(MeshletGPU, tri_vertex_offset), 20);
	CHECK_EQ(offsetof(MeshletGPU, triangle_count), 24);
	CHECK_EQ(offsetof(MeshletGPU, vertex_count), 28);
}

#ifdef MODULE_MESHOPTIMIZER_ENABLED
TEST_CASE("[HybridDeferred] Meshlets preserve indexed and implicit triangle corners across descriptor boundaries") {
	// Disjoint triangles force a second meshlet even when the triangle limit is not reached.
	constexpr uint32_t triangles = 22;
	constexpr uint32_t corners = 3 * triangles;
	float positions[corners * 3] = {};
	uint16_t indices[corners];
	for (uint32_t t = 0; t < triangles; ++t) {
		positions[9 * t] = positions[9 * t + 6] = 2 * t;
		positions[9 * t + 3] = 2 * t + 1;
		positions[9 * t + 7] = 1;
		for (uint32_t k = 0; k < 3; ++k) {
			indices[3 * t + k] = 3 * t + 2 - k; // Reverse winding relative to the implicit stream.
		}
	}
	for (bool indexed : { false, true }) {
		MeshletData data;
		const Span<uint8_t> input = indexed ? Span<uint16_t>(indices).reinterpret<uint8_t>() : Span<uint8_t>();
		REQUIRE(data.build(Span<float>(positions).reinterpret<uint8_t>(), corners, nullptr, input, indexed ? corners : 0));
		REQUIRE_GT(data.descriptors.size(), 1u);
		REQUIRE_EQ(data.vertex_indices.size(), corners);
		bool seen[triangles] = {};
		uint32_t offset = 0;
		for (const MeshletGPU &m : data.descriptors) {
			REQUIRE_EQ(m.tri_vertex_offset, offset);
			CHECK_LE(m.vertex_count, 64u);
			CHECK_LE(m.triangle_count, 124u);
			CHECK_EQ(int8_t(m.packed_cone >> 16), indexed ? -127 : 127);
			CHECK_EQ(m.packed_cone >> 24, 1u); // Planar cone includes the SNORM error allowance.
			offset += 3 * m.triangle_count;
			REQUIRE_LE(offset, corners);
			for (uint32_t t = 0; t < m.triangle_count; ++t) {
				const uint32_t first = m.tri_vertex_offset + 3 * t;
				const uint32_t original = data.vertex_indices[first] / 3;
				REQUIRE_LT(original, triangles);
				CHECK_FALSE(seen[original]);
				seen[original] = true;
				for (uint32_t k = 0; k < 3; ++k) {
					CHECK_EQ(data.vertex_indices[first + k], indexed ? indices[original * 3 + k] : original * 3 + k);
				}
			}
		}
		CHECK_EQ(offset, corners);
	}
}

TEST_CASE("[HybridDeferred] UNORM16 AABB positions match float3 meshlet bounds and resolved indices") {
	const AABB aabb(Vector3(-7, 3, -5), Vector3(12, 6, 9));
	// The fourth component is unrelated to position. Include interior values on all axes.
	const uint16_t packed[] = { 0, 0, 21845, 65535, 65535, 0, 21845, 0, 0, 65535, 43690, 17, 43690, 21845, 43690, 99 };
	const float uncompressed[] = { -7, 3, -2, 5, 3, -2, -7, 9, 1, 1, 5, 1 };
	const uint16_t indices[] = { 0, 1, 2, 2, 1, 3 };
	const Span<uint8_t> input = Span<uint16_t>(indices).reinterpret<uint8_t>();
	MeshletData reference;
	MeshletData compressed;
	REQUIRE(reference.build(Span<float>(uncompressed).reinterpret<uint8_t>(), 4, nullptr, input, 6));
	REQUIRE(compressed.build(Span<uint16_t>(packed).reinterpret<uint8_t>(), 4, &aabb, input, 6));
	REQUIRE_EQ(reference.descriptors.size(), 1u);
	REQUIRE_EQ(compressed.descriptors.size(), 1u);
	const MeshletGPU &a = reference.descriptors[0];
	const MeshletGPU &b = compressed.descriptors[0];
	for (uint32_t i = 0; i < 3; ++i) {
		CHECK(Math::is_equal_approx(a.center[i], b.center[i]));
	}
	CHECK(Math::is_equal_approx(a.radius, b.radius));
	CHECK_EQ(a.packed_cone, b.packed_cone);
	CHECK_EQ(b.vertex_count, 4u);
	CHECK_EQ(b.triangle_count, 2u);
	const Vector3 center(b.center[0], b.center[1], b.center[2]);
	for (uint32_t i = 0; i < 4; ++i) {
		const Vector3 vertex(uncompressed[3 * i], uncompressed[3 * i + 1], uncompressed[3 * i + 2]);
		CHECK_LE(vertex.distance_to(center), b.radius + 0.00001f);
	}
	REQUIRE_EQ(b.tri_vertex_offset, 0u);
	REQUIRE_EQ(compressed.vertex_indices.size(), 6u);
	for (uint32_t i = 0; i < 6; ++i) {
		CHECK_EQ(compressed.vertex_indices[b.tri_vertex_offset + i], reference.vertex_indices[a.tri_vertex_offset + i]);
	}
}

TEST_CASE("[HybridDeferred] Meshlets use the raster index width at the 65536 vertex boundary") {
	LocalVector<float> positions;
	positions.resize_initialized(65537 * 3);
	positions[3] = 1;
	positions[65535 * 3 + 1] = 1;
	positions[65536 * 3 + 1] = 1;
	const uint16_t narrow[] = { 65535, 0, 1 };
	const uint32_t wide[] = { 65536, 0, 1 };
	const auto check = [&](uint32_t p_count, Span<uint8_t> p_indices) {
		MeshletData data;
		REQUIRE(data.build(positions.span().reinterpret<uint8_t>(), p_count, nullptr, p_indices, 3));
		REQUIRE_EQ(data.vertex_indices.size(), 3u);
		CHECK_EQ(data.vertex_indices[0], p_count - 1);
		CHECK_EQ(data.vertex_indices[1], 0u);
		CHECK_EQ(data.vertex_indices[2], 1u);
	};
	check(65536, Span<uint16_t>(narrow).reinterpret<uint8_t>());
	check(65537, Span<uint32_t>(wide).reinterpret<uint8_t>());
}
#endif

TEST_CASE("[HybridDeferred] Meshlet spheres conservatively intersect all six jittered reverse-Z planes") {
	Projection camera;
	camera.set_perspective(90, 1, 1, 100);
	Projection correction;
	correction.set_depth_correction(true);
	correction.add_jitter_offset(Vector2(0.01, -0.01));
	float planes[6][4];
	MeshletCulling::get_frustum_planes(correction * camera, planes);
	const auto outside = [&](const Vector3 &p_center, real_t p_radius) {
		for (const auto &p : planes) {
			if (Vector3(p[0], p[1], p[2]).dot(p_center) + p[3] < -p_radius) {
				return true;
			}
		}
		return false;
	};
	CHECK_FALSE(outside(Vector3(0, 0, -10), 1));
	for (const Vector3 &center : { Vector3(-12, 0, -10), Vector3(12, 0, -10), Vector3(0, -12, -10), Vector3(0, 12, -10), Vector3(0, 0, 1), Vector3(0, 0, -102) }) {
		CHECK(outside(center, 1));
		CHECK_FALSE(outside(center, 3));
	}
	const Basis scaled = Basis(Vector3(0, 1, 0), 0.73) * Basis::from_scale(Vector3(-0.5, 4, 2));
	CHECK(Math::is_equal_approx(MeshletCulling::sphere_scale(scaled), real_t(4)));
	CHECK_FALSE(outside(Vector3(0, 14, -10), MeshletCulling::sphere_scale(scaled)));

	// A longest-column bound alone misses this direction under shear.
	Basis shear;
	shear[0][1] = 1;
	const Vector3 stretched = shear.xform(Vector3(1, 1, 0).normalized());
	CHECK_GT(stretched.length(), shear.get_column(1).length());
	CHECK_LE(stretched.length(), MeshletCulling::sphere_scale(shear));
}

TEST_CASE("[HybridDeferred] Clockwise meshlet cones account for raster reversal and mirrored transforms") {
	const real_t mirrored = Basis::from_scale(Vector3(-2, 1, 3)).determinant();
	const float back = MeshletCulling::cone_sign(RD::POLYGON_CULL_BACK, 1);
	CHECK_EQ(back, -1.0f); // Clockwise front has a meshoptimizer cross product pointing away.
	CHECK_EQ(MeshletCulling::cone_sign(RD::POLYGON_CULL_FRONT, 1), -back);
	CHECK_EQ(MeshletCulling::cone_sign(RD::POLYGON_CULL_BACK, mirrored), -back);
	// Clustered flips the raster cull mode for a mirrored model, restoring the object-space test.
	CHECK_EQ(MeshletCulling::cone_sign(RD::POLYGON_CULL_FRONT, mirrored), back);
	CHECK_EQ(MeshletCulling::cone_sign(RD::POLYGON_CULL_DISABLED, mirrored), 0.0f);
	CHECK_EQ(MeshletCulling::cone_sign(RD::POLYGON_CULL_BACK, 0), 0.0f);
}

TEST_CASE("[HybridDeferred] Four half-resolution Hi-Z taps cover padded screen footprints and odd tails") {
	// Sweep every interval on each axis independently. The Cartesian product of
	// its two endpoint cells must include any interior uncovered sample.
	for (int size : { 1, 2, 3, 7, 16, 31, 64, 127, 256, 721, 1281 }) {
		const int base = MAX(1, size >> 1);
		for (int first = 0; first < size; ++first) {
			for (int last = first; last < size; ++last) {
				// The shader pads in scene pixels, then folds the orphan into
				// the final floor-sized cell before selecting a mip.
				const int lo = CLAMP((first - 1) >> 1, 0, base - 1);
				const int hi = MIN((last + 1) >> 1, base - 1);
				const int mip = MIN(Math::get_num_bits(hi - lo), Math::get_num_bits(base) - 1);
				const int limit = (base >> mip) - 1;
				const int a = MIN(lo >> mip, limit);
				const int b = MIN(hi >> mip, limit);
				const int covered_end = b == limit ? size : ((b + 1) << (mip + 1));
				if (b > a + 1 || (a << (mip + 1)) > MAX(first - 1, 0) || covered_end <= MIN(last + 1, size - 1)) {
					FAIL("Uncovered Hi-Z interval", size, first, last, mip);
				}
			}
		}
	}
	// A four-pixel footprint straddling a cell corner needs all four taps.
	const float taps[] = { 0.9f, 0.0f, 0.8f, 0.9f };
	CHECK_EQ(MIN(MIN(taps[0], taps[1]), MIN(taps[2], taps[3])), 0.0f);
}

TEST_CASE("[HybridDeferred] Meshlet groups aggregate per slot and replay only pending lanes") {
	// Include a split first instance, adjacent slots, a partial group and
	// both halves of the queue mask. Vary the simulated atomic arrival order.
	for (uint32_t meshlets : { 2u, 7u, 137u }) {
		constexpr uint32_t pairs = 139;
		const uint32_t first = meshlets - 1;
		uint32_t commands[71] = {};
		uint32_t expected[71] = {};
		uint32_t pending_groups = 0;
		uint32_t reservations = 0;
		for (uint32_t base = 0; base < pairs; base += 64) {
			const uint32_t first_slot = (first + base) / meshlets;
			uint32_t masks[2] = {};
			for (uint32_t pass = 0; pass < 2; ++pass) {
				uint32_t counts[64] = {};
				uint32_t offsets[64] = {};
				uint32_t lengths[64] = {};
				for (uint32_t i = 0; i < 64; ++i) {
					const uint32_t lane = (i * 17 + pass) & 63;
					const uint32_t pair = base + lane;
					const uint32_t slot = (first + pair) / meshlets;
					const uint32_t bit = 1u << (lane & 31);
					const uint32_t n = 3 * (1 + pair % 124);
					if (pass == 0) {
						if (pair >= pairs || pair % 11 == 0) {
							continue;
						}
						if (pair % 3 != 0 || pair % 5 != 0) {
							expected[slot] += n;
						}
						if (pair % 3 == 0) {
							masks[lane >> 5] |= bit;
							continue;
						}
					} else if (!(masks[lane >> 5] & bit) || pair % 5 == 0) {
						continue;
					}
					lengths[lane] = n;
					offsets[lane] = counts[slot - first_slot];
					counts[slot - first_slot] += n;
				}
				for (uint32_t i = 0; i < 64; ++i) {
					if (counts[i]) {
						commands[first_slot + i] += counts[i];
						++reservations;
					}
					if (!lengths[i]) {
						continue;
					}
					const uint32_t slot = (first + base + i) / meshlets;
					CHECK_LE(offsets[i] + lengths[i], counts[slot - first_slot]);
					for (uint32_t j = 0; j < i; ++j) {
						if (lengths[j] && (first + base + j) / meshlets == slot) {
							CHECK((offsets[i] + lengths[i] <= offsets[j] || offsets[j] + lengths[j] <= offsets[i]));
						}
					}
				}
				if (pass == 0 && (masks[0] | masks[1])) {
					++pending_groups;
				}
			}
		}
		CHECK_EQ(pending_groups, 3u);
		for (uint32_t i = 0; i < 71; ++i) {
			CHECK_EQ(commands[i], expected[i]);
		}
		if (meshlets == 137) {
			CHECK_EQ(reservations, 7u);
		}
	}
}

TEST_CASE("[HybridDeferred] Indexed indirect commands have a 20-byte stride and absolute firstIndex") {
	using Draw = MeshletCulling::Draw;
	CHECK_EQ(sizeof(Draw), 20);
	CHECK_EQ(alignof(Draw), 4);
	CHECK_EQ(offsetof(Draw, index_count), 0);
	CHECK_EQ(offsetof(Draw, instance_count), 4);
	CHECK_EQ(offsetof(Draw, first_index), 8);
	CHECK_EQ(offsetof(Draw, vertex_offset), 12);
	CHECK_EQ(offsetof(Draw, first_instance), 16);
	// Two early meshlets, one disocclusion. The next instance begins at 900.
	Draw visible = { 0, 1, 300, 0, 0 };
	Draw late = visible;
	for (uint32_t corners : { 120u, 180u }) {
		visible.index_count += corners;
		late.first_index += corners;
	}
	CHECK_EQ(late.first_index, visible.first_index + visible.index_count);
	late.index_count += 240;
	visible.index_count += 240;
	CHECK_EQ(late.first_index + late.index_count, visible.first_index + visible.index_count);
	CHECK_LE(visible.first_index + visible.index_count, 900u);
}

TEST_CASE("[HybridDeferred] Perspective cone rejection includes the object-space sphere radius") {
	// Multiply the normalized test by length(d) to avoid division at the sphere center.
	const auto reject = [](const Vector3 &p_eye, const Vector3 &p_axis, real_t p_cutoff) {
		const Vector3 d = Vector3(3, 2, 1) - p_eye;
		return p_cutoff < 1 && d.dot(p_axis) >= p_cutoff * d.length() + 2;
	};
	const Vector3 axis(0, 0, 1);
	CHECK(reject(Vector3(3, 2, -4), axis, 0.5));
	CHECK_FALSE(reject(Vector3(3, 2, 6), axis, 0.5));
	CHECK_FALSE(reject(Vector3(3, 2, 1), axis, 0.5));
	CHECK_FALSE(reject(Vector3(3, 2, -2), axis, 0.5)); // Center alone would reject.
	// Rounding a diagonal to SNORM8 can yield an axis longer than one. A
	// saturated cutoff no longer bounds quantization error and must disable rejection.
	CHECK_FALSE(reject(Vector3(-997, 2, -999), Vector3(90, 0, 90) / 127, 1));
	const Transform3D model(Basis::from_scale(Vector3(0.25, 2, 4)), Vector3(9, -3, 7));
	CHECK_FALSE(reject(model.affine_inverse().xform(Vector3(9.75, 1, -1)), axis, 0.5));
	CHECK(reject(model.affine_inverse().xform(Vector3(9.75, 1, -9)), axis, 0.5));
}

TEST_CASE("[HybridDeferred] Reverse-Z minimum preserves uncovered samples and odd Hi-Z edges to 1x1") {
	const float samples[] = { 0.95f, 0.95f, 0.95f, 0.0f };
	float farthest = 1.0f;
	for (float z : samples) {
		farthest = MIN(farthest, z);
	}
	CHECK_EQ(farthest, 0.0f);

	Size2i size(1281, 721);
	LocalVector<float> depth;
	depth.resize(size.x * size.y);
	for (float &z : depth) {
		z = 0.95f;
	}
	depth[size.x - 1] = 0.25f;
	depth[(size.y - 1) * size.x] = 0.5f;
	depth[depth.size() - 1] = farthest;
	uint32_t levels = 0;
	while (size.x > 1 || size.y > 1) {
		const Size2i dst = (size / 2).maxi(1);
		uint32_t visited = 0;
		// Mirror occlusion_hiz.glsl. Row-major writes only overwrite already reduced children.
		for (int y = 0; y < dst.y; ++y) {
			const int end_y = y + 1 == dst.y ? size.y : 2 * y + 2;
			for (int x = 0; x < dst.x; ++x) {
				const int end_x = x + 1 == dst.x ? size.x : 2 * x + 2;
				float z = 1.0f;
				for (int sy = 2 * y; sy < end_y; ++sy) {
					for (int sx = 2 * x; sx < end_x; ++sx) {
						z = MIN(z, depth[sy * size.x + sx]);
						++visited;
					}
				}
				depth[y * dst.x + x] = z;
			}
		}
		if (levels == 0) {
			CHECK_EQ(dst, Size2i(640, 360));
		}
		CHECK_EQ(visited, uint32_t(size.x * size.y));
		CHECK_EQ(depth[dst.x * dst.y - 1], 0.0f);
		if (dst.y > 1) {
			CHECK_EQ(depth[dst.x - 1], 0.25f);
		}
		if (dst.x > 1) {
			CHECK_EQ(depth[(dst.y - 1) * dst.x], 0.5f);
		}
		size = dst;
		++levels;
	}
	CHECK_EQ(levels, 10u);
	CHECK_EQ(depth[0], 0.0f);
}

TEST_CASE("[HybridDeferred] Octahedral normals survive G-Buffer UNORM16 storage") {
	for (int z = -4; z <= 4; z++) {
		for (int y = -4; y <= 4; y++) {
			for (int x = -4; x <= 4; x++) {
				if (x == 0 && y == 0 && z == 0) {
					continue;
				}
				const Vector3 normal = Vector3(x, y, z).normalized();
				const Vector2 encoded = (normal.octahedron_encode() * 65535.0).round() / 65535.0;
				const Vector2 oct = encoded * 2.0 - Vector2(1, 1);
				// Mirror oct_to_vec3() as called by gbuffer_unpack_normals().
				Vector3 shader_normal(oct.x, oct.y, 1.0 - Math::abs(oct.x) - Math::abs(oct.y));
				const real_t fold = MAX(-shader_normal.z, real_t(0));
				shader_normal.x -= fold * SIGN(oct.x);
				shader_normal.y -= fold * SIGN(oct.y);
				CHECK_LT(normal.distance_to(shader_normal.normalized()), 0.0001);
				CHECK_LT(normal.distance_to(Vector3::octahedron_decode(encoded)), 0.0001);
			}
		}
	}
}

TEST_CASE("[HybridDeferred] Clustered pipeline identities distinguish colliding hashes") {
	using Shader = RendererSceneRenderImplementation::SceneShaderForwardClustered;
	using Key = Shader::ShaderData::PipelineKey;
	Key first;
	first.cull_mode = RD::POLYGON_CULL_DISABLED;
	first.primitive_type = RSE::PRIMITIVE_POINTS;
	first.version = Shader::PIPELINE_VERSION_DEPTH_PASS;
	Key wide = first;
	wide.vertex_format_id = int64_t(1) << 32;
	CHECK_FALSE(first == wide);
	wide = first;
	wide.framebuffer_format_id = int64_t(1) << 32;
	CHECK_FALSE(first == wide);

	Key second = first;
	// Changing these two specialization words produces an exact 32-bit Murmur collision.
	second.shader_specialization.packed_0 = 1;
	second.shader_specialization.packed_1 = 0x92b5088e;
	REQUIRE_EQ(first.hash(), second.hash());
	CHECK_FALSE(first == second);
	HashMap<Key, int> pipelines;
	pipelines.insert(first, 1);
	pipelines.insert(second, 2);
	CHECK_EQ(pipelines.size(), 2);
	CHECK_EQ(pipelines[first], 1);
	CHECK_EQ(pipelines[second], 2);
}

struct TestDevice {
	String api = "Vulkan";
	HashMap<RD::Limit, uint64_t> limits;
	bool storage_barriers = true;
	RD::DataFormat unsupported_format = RD::DATA_FORMAT_MAX;
	RD::TextureUsageBits unsupported_usage = RD::TEXTURE_USAGE_SAMPLING_BIT;

	String get_device_api_name() const { return api; }
	uint64_t limit_get(RD::Limit p_limit) const { return limits.has(p_limit) ? limits[p_limit] : 4096; }
	bool has_feature(RD::Features) const { return true; }
	bool get_driver_trait(RDD::ApiTrait p_trait) const { return p_trait != RDD::API_TRAIT_SUPPORTS_STORAGE_TEXTURE_BARRIERS || storage_barriers; }
	bool texture_is_format_supported_for_usage(RD::DataFormat p_format, BitField<RD::TextureUsageBits> p_usage) const { return p_format != unsupported_format || !p_usage.has_flag(unsupported_usage); }
};

TEST_CASE("[HybridDeferred] Mixed early and late visibility preserves final normals and material ownership") {
	// Exhaust reverse-Z wins, ties, and empty draws. Late hardware writes a
	// zero visibility ID on equality so shading cannot replace its normal.
	for (int early_hw = 0; early_hw <= 2; ++early_hw) {
		for (int early_vis = 0; early_vis <= 2; ++early_vis) {
			for (int late_hw = 0; late_hw <= 2; ++late_hw) {
				for (int late_vis = 0; late_vis <= 2; ++late_vis) {
					int depth = early_hw;
					int vis = 0;
					if (early_vis > depth) {
						vis = 1;
						depth = early_vis;
					}
					if (late_hw && late_hw >= depth) {
						vis = 0;
						depth = late_hw;
					}
					if (late_vis > depth) {
						vis = 2;
						depth = late_vis;
					}
					const int hardware = MAX(early_hw, late_hw);
					const int visible = MAX(early_vis, late_vis);
					CHECK_EQ(depth, MAX(hardware, visible));
					CHECK_EQ(vis != 0, visible > hardware);
					if (vis) {
						CHECK_EQ(vis, late_vis > early_vis ? 2 : 1);
					}
				}
			}
		}
	}
	// Indirect firstVertex for the late pull includes all early corners.
	const uint32_t first_index = 300;
	const uint32_t late_first = first_index + 3u * 65535u;
	for (uint32_t i = 0; i < 6; ++i) {
		const uint32_t triangle = (late_first + i - first_index) / 3u;
		CHECK_EQ(triangle, 65535u + i / 3u);
	}
}

TEST_CASE("[HybridDeferred] VisBuffer homogeneous weights and UV gradients follow one projective plane") {
	// Screen vertices (2, 3), (10, 3), (2, 11) with different clip W.
	const Vector3 w(1, 4, 2);
	const Vector3 x(2, 40, 4);
	const Vector3 y(3, 12, 22);
	const Vector3 u(-1, 3, 0.25);
	const Vector3 v(0.5, -2, 4);
	const Vector2 scale(2, -3);
	const Vector2 offset(-0.25, 1);
	Vector2 values[3];
	Vector2 reference[3];
	int i = 0;
	for (Vector2 pixel : { Vector2(6.5, 6.5), Vector2(7.5, 6.5), Vector2(6.5, 7.5) }) {
		const Vector3 edges = (x - w * pixel.x).cross(y - w * pixel.y);
		const Vector3 weights = edges / (edges.x + edges.y + edges.z);
		const real_t b = (pixel.x - 2) / 8;
		const real_t c = (pixel.y - 3) / 8;
		const Vector3 projective = Vector3(1 - b - c, b, c) / w;
		const real_t sum = projective.x + projective.y + projective.z;
		CHECK(weights.is_equal_approx(projective / sum));
		values[i] = Vector2(u.dot(weights), v.dot(weights)) * scale + offset;
		reference[i] = Vector2(u.dot(projective), v.dot(projective)) / sum * scale + offset;
		++i;
	}
	CHECK(values[0].is_equal_approx(reference[0]));
	CHECK((values[1] - values[0]).is_equal_approx(reference[1] - reference[0]));
	CHECK((values[2] - values[0]).is_equal_approx(reference[2] - reference[0]));
}

TEST_CASE("[HybridDeferred] VisBuffer dual-frame rigid motion removes independent jitter") {
	const Vector3 vertices[] = { Vector3(-1, -1, -2), Vector3(2, -1, -4), Vector3(0, 1, -8) };
	const Vector3 weights(0.25, 0.5, 0.25);
	const Vector2 now(1.0 / 1024, -1.0 / 2048);
	const Vector2 then(-1.0 / 512, 1.0 / 1024);
	auto project = [](Vector3 p, Vector2 jitter) {
		return Vector4(p.x - jitter.x * p.z, p.y - jitter.y * p.z, 1, -p.z);
	};
	auto divide = [](Vector4 p) { return Vector2(p.x, p.y) / p.w; };
	for (const Vector3 &delta : { Vector3(), Vector3(0.5, -0.25, 1) }) {
		Vector4 current, history;
		Vector3 point;
		for (int i = 0; i < 3; ++i) {
			current += project(vertices[i], now) * weights[i];
			history += project(vertices[i] + delta, then) * weights[i];
			point += vertices[i] * weights[i];
		}
		const Vector2 velocity = ((divide(history) - then) - (divide(current) - now)) * 0.5;
		const Vector2 reference = (divide(project(point + delta, Vector2())) - divide(project(point, Vector2()))) * 0.5;
		CHECK(velocity.is_equal_approx(reference));
		if (delta.is_zero_approx()) {
			CHECK_EQ(velocity, Vector2());
		} else {
			CHECK_FALSE(velocity.is_zero_approx());
		}
	}
}

TEST_CASE("[HybridDeferred] VisBuffer packed AABB, UV and signed axis-angle match raster attributes") {
	const AABB bounds(Vector3(-7, 3, -5), Vector3(12, 6, 9));
	const uint32_t xy = 43690u | (21845u << 16);
	const Vector2 unorm = Vector2(xy & 65535u, xy >> 16) / 65535;
	const Vector2 uv = (unorm - Vector2(0.5, 0.5)) * Vector2(12, 6);
	CHECK(uv.is_equal_approx(Vector2(2, -1)));
	const Vector3 axis = Vector3::octahedron_decode(unorm);
	for (uint32_t packed : { 0u, 12345u, 32767u, 32768u, 54321u, 65535u }) {
		const uint32_t zw = 43690u | (packed << 16);
		const Vector3 pos = Vector3(unorm.x, unorm.y, real_t(zw & 65535u) / 65535) * bounds.size + bounds.position;
		CHECK(pos.is_equal_approx(Vector3(1, 5, 1)));
		const real_t angle = real_t(zw >> 16) / 65535;
		const real_t sign = angle > 0.5 ? 1 : -1;
		const real_t radians = Math::abs(angle * 2 - 1) * Math::PI;
		const Basis reference(axis, radians);
		const real_t c = Math::cos(radians);
		const Vector3 s = axis * Math::sin(radians);
		const Vector3 omc = axis * (1 - c);
		const Vector3 t = axis * omc.x + Vector3(c, -s.z, s.y);
		const Vector3 b = (axis * omc.y + Vector3(s.z, c, -s.x)) * sign;
		const Vector3 n = axis * omc.z + Vector3(-s.y, s.x, c);
		CHECK(t.is_equal_approx(reference.rows[0]));
		CHECK(n.is_equal_approx(reference.rows[2]));
		CHECK(b.is_equal_approx(n.cross(t) * sign));
	}
}

TEST_CASE("[HybridDeferred] VisBuffer uncompressed tangent sign and octahedral normal agree with MeshStorage") {
	const Vector3 n = Vector3(2, -3, 4).normalized();
	const Vector3 t = n.cross(Vector3(1, 0, 0)).normalized();
	for (float sign : { -1.0f, 1.0f }) {
		const Vector2 packed = (t.octahedron_tangent_encode(sign) * 65535).floor() / 65535;
		const Vector2 signed_oct = packed * 2 - Vector2(1, 1);
		const Vector3 tangent = Vector3::octahedron_decode(Vector2(packed.x, Math::abs(signed_oct.y)));
		float reference_sign = 0;
		const Vector3 reference = Vector3::octahedron_tangent_decode(packed, &reference_sign);
		CHECK(tangent.is_equal_approx(reference));
		CHECK_EQ(reference_sign, sign);
		CHECK((n.cross(tangent) * SIGN(signed_oct.y)).normalized().is_equal_approx(n.cross(reference).normalized() * sign));
	}
}

TEST_CASE("[HybridDeferred] VisBuffer Morton tiles scatter once into disjoint indirect bins") {
	uint32_t counts[4] = {};
	uint32_t bases[4] = {};
	uint32_t cursor[4] = {};
	uint32_t pixels[13 * 11] = {};
	bool seen[13 * 11] = {};
	auto compact = [](uint32_t v) { return (v & 1u) | ((v >> 1) & 2u) | ((v >> 2) & 4u); };
	for (int pass = 0; pass < 2; ++pass) {
		for (uint32_t tile = 0; tile < 4; ++tile) {
			for (uint32_t lane = 0; lane < 64; ++lane) {
				const uint32_t x = (tile % 2) * 8 + compact(lane);
				const uint32_t y = (tile / 2) * 8 + compact(lane >> 1);
				if (x >= 13 || y >= 11 || x == 0 || y == 0) {
					continue; // Partial tiles and zero visibility IDs.
				}
				const uint32_t bin = x < 9 ? 0 : (y & 1u) + 2;
				if (pass == 0) {
					counts[bin]++;
				} else {
					pixels[bases[bin] + cursor[bin]++] = x | (y << 16);
				}
			}
		}
		if (pass == 0) {
			for (int i = 1; i < 4; ++i) {
				bases[i] = bases[i - 1] + counts[i - 1];
			}
		}
	}
	CHECK_EQ(bases[3] + counts[3], 120u);
	for (uint32_t bin = 0; bin < 4; ++bin) {
		CHECK_EQ(cursor[bin], counts[bin]);
		CHECK_EQ((counts[bin] + 63) / 64, bin == 0 ? 2u : (bin == 1 ? 0u : 1u));
		for (uint32_t i = 0; i < counts[bin]; ++i) {
			const uint32_t p = pixels[bases[bin] + i];
			const uint32_t x = p & 65535u;
			const uint32_t y = p >> 16;
			CHECK_EQ(x < 9 ? 0u : (y & 1u) + 2, bin);
			CHECK_FALSE(seen[13 * y + x]);
			seen[13 * y + x] = true;
		}
	}
	// A full 4K bin needs two rows when the X dimension stops at 65535.
	const uint32_t groups = (3840u * 2160u + 63u) / 64u;
	const uint32_t rows = 1 + (groups - 1) / 65535;
	const uint32_t columns = (groups + rows - 1) / rows;
	CHECK_EQ(rows, 2u);
	CHECK_LE(columns, 65535u);
	CHECK_EQ(columns * rows, groups);
	// Page carry retains the owner, even if the draw exceeds 16-bit triangle IDs.
	for (uint32_t tri : { 0u, 65535u, 65536u, 960000u }) {
		const uint32_t vis = 0x80000000u | ((4u << 16) + tri);
		const uint32_t page = ((vis >> 16) & 32767u) - 1;
		CHECK_EQ(300u + (page - 3) * 196608u + 3u * (vis & 65535u), 300u + 3u * tri);
	}
}

TEST_CASE("[HybridDeferred] VisBuffer preflight is optional and checks each writable attachment") {
	TestDevice device;
	device.limits[RD::LIMIT_MAX_UNIFORM_BUFFER_SIZE] = RenderSceneDataRD::get_uniform_buffer_size_bytes();
	CHECK(supports_visbuffer_bridge(device));
	for (auto limit : { RD::LIMIT_MAX_STORAGE_IMAGES_PER_SHADER_STAGE, RD::LIMIT_MAX_STORAGE_IMAGES_PER_UNIFORM_SET }) {
		device.limits[limit] = HybridBuffers::MRT_COUNT;
		CHECK_FALSE(supports_visbuffer_bridge(device));
		CHECK(get_hybrid_device_unsupported_reason(device).is_empty());
		device.limits[limit] = HybridBuffers::MRT_COUNT + 1; // Plus prepass normal/roughness.
		CHECK(supports_visbuffer_bridge(device));
	}
	device.unsupported_usage = RD::TEXTURE_USAGE_STORAGE_BIT;
	for (RD::DataFormat format : HybridBuffers::FORMATS) {
		device.unsupported_format = format;
		CHECK_FALSE(supports_visbuffer_bridge(device));
	}
	device.unsupported_format = RD::DATA_FORMAT_R32_UINT;
	device.unsupported_usage = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT;
	CHECK_FALSE(supports_visbuffer_bridge(device));
	CHECK(get_hybrid_device_unsupported_reason(device).is_empty());
}

TEST_CASE("[HybridDeferred] Clustered renderer capability and native device preflight") {
	CHECK(OS::is_clustered_rendering_method("forward_plus"));
	CHECK(OS::is_clustered_rendering_method(OS::RENDERING_METHOD_HYBRID_DEFERRED));
	CHECK_FALSE(OS::is_clustered_rendering_method("mobile"));
	CHECK_FALSE(OS::is_clustered_rendering_method("gl_compatibility"));
	CHECK_FALSE(OS::is_clustered_rendering_method("webgpu"));
	CHECK_FALSE(OS::is_clustered_rendering_method("dummy"));

	TestDevice device;
	device.limits[RD::LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS] = 5;
	device.limits[RD::LIMIT_MAX_BOUND_UNIFORM_SETS] = 4;
	device.limits[RD::LIMIT_MAX_UNIFORM_BUFFER_SIZE] = RenderSceneDataRD::get_uniform_buffer_size_bytes() - 1;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("scene uniform buffer"));
	device.limits[RD::LIMIT_MAX_UNIFORM_BUFFER_SIZE] = RenderSceneDataRD::get_uniform_buffer_size_bytes();
	device.limits[RD::LIMIT_MAX_TEXTURES_PER_SHADER_STAGE] = 64;
	device.limits[RD::LIMIT_MAX_TEXTURES_PER_UNIFORM_SET] = 65;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("descriptor"));
	device.limits[RD::LIMIT_MAX_TEXTURES_PER_SHADER_STAGE] = 65;
	device.limits[RD::LIMIT_MAX_STORAGE_BUFFERS_PER_UNIFORM_SET] = 11;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("descriptor"));
	device.limits[RD::LIMIT_MAX_STORAGE_BUFFERS_PER_UNIFORM_SET] = 12;
	device.limits[RD::LIMIT_MAX_STORAGE_BUFFERS_PER_SHADER_STAGE] = 12;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("descriptor"));
	device.limits[RD::LIMIT_MAX_STORAGE_BUFFERS_PER_SHADER_STAGE] = 13;
	CHECK(get_hybrid_device_unsupported_reason(device).is_empty());
	device.limits[RD::LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS] = 4;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("color attachments"));
	device.limits[RD::LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS] = 5;
	device.limits[RD::LIMIT_MAX_PUSH_CONSTANT_SIZE] = 31;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("push constant"));
	device.limits[RD::LIMIT_MAX_PUSH_CONSTANT_SIZE] = 32;
	device.storage_barriers = false;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("storage texture barriers"));
	device.storage_barriers = true;
	device.limits[RD::LIMIT_MAX_STORAGE_IMAGES_PER_SHADER_STAGE] = 3;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("four storage images"));
	device.limits[RD::LIMIT_MAX_STORAGE_IMAGES_PER_SHADER_STAGE] = 4;
	device.limits[RD::LIMIT_MAX_STORAGE_IMAGES_PER_UNIFORM_SET] = 4;
	device.limits[RD::LIMIT_MAX_TEXTURE_ARRAY_LAYERS] = 8;
	CHECK(get_hybrid_device_unsupported_reason(device).is_empty());
	device.unsupported_format = RD::DATA_FORMAT_R32_SFLOAT;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("resolved depth"));
	device.unsupported_format = RD::DATA_FORMAT_MAX;

	device.api = "D3D12";
	device.limits[RD::LIMIT_MAX_TEXTURES_PER_SHADER_STAGE] = 75;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("SRVs"));
	device.limits[RD::LIMIT_MAX_TEXTURES_PER_SHADER_STAGE] = 76;
	device.limits[RD::LIMIT_MAX_PUSH_CONSTANT_SIZE] = 0;
	CHECK(get_hybrid_device_unsupported_reason(device).is_empty());
	device.api = "Metal";
	device.limits[RD::LIMIT_MAX_PUSH_CONSTANT_SIZE] = 32;
	device.limits[RD::LIMIT_MAX_TEXTURES_PER_UNIFORM_SET] = 48;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("descriptor"));
	device.limits[RD::LIMIT_MAX_TEXTURES_PER_UNIFORM_SET] = 49;
	CHECK(get_hybrid_device_unsupported_reason(device).is_empty());
	device.api = "Vulkan";
	CHECK(get_hybrid_device_unsupported_reason(device).contains("descriptor"));
	device.api = "WebGPU";
	CHECK(get_hybrid_device_unsupported_reason(device).contains("unsupported RenderingDevice API 'WebGPU'"));
}

TEST_CASE("[HybridDeferred] Metal requires RG32UI material color and R32UI storage independently of texture atomics") {
	TestDevice device;
	device.api = "Metal";
	device.limits[RD::LIMIT_MAX_UNIFORM_BUFFER_SIZE] = RenderSceneDataRD::get_uniform_buffer_size_bytes();
	device.unsupported_format = RD::DATA_FORMAT_R32_UINT;
	device.unsupported_usage = RD::TEXTURE_USAGE_STORAGE_ATOMIC_BIT;
	CHECK(get_hybrid_device_unsupported_reason(device).is_empty());

	device.unsupported_usage = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT;
	CHECK(get_hybrid_device_unsupported_reason(device).is_empty());
	device.unsupported_format = RD::DATA_FORMAT_R32G32_UINT;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("color attachments"));
	device.unsupported_format = RD::DATA_FORMAT_B10G11R11_UFLOAT_PACK32;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("radiance attachments"));
	device.unsupported_format = RD::DATA_FORMAT_R32_UINT;
	device.unsupported_usage = RD::TEXTURE_USAGE_STORAGE_BIT;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("storage volumes"));
}

TEST_CASE("[HybridDeferred] RD renderer selection preserves fallback order and detects no usable renderer") {
	using Access = RendererCompositorRDTestAccess;
	using Renderer = Access::SceneRenderer;
	using Support = Access::HybridSupport;
	const String hybrid = OS::RENDERING_METHOD_HYBRID_DEFERRED;

	CHECK(Access::resolve("mobile", true, false, Support::NOT_BUILT) == Renderer::MOBILE);
	CHECK(Access::resolve("mobile", false, true, Support::NOT_BUILT) == Renderer::FORWARD_PLUS);
	CHECK(Access::resolve("forward_plus", true, false, Support::NOT_BUILT) == Renderer::MOBILE);
	CHECK(Access::resolve("forward_plus", false, false, Support::NOT_BUILT) == Renderer::NONE);
	CHECK(Access::resolve(hybrid, false, false, Support::NOT_BUILT) == Renderer::NONE);
	CHECK(Access::resolve(hybrid, true, true, Support::SUPPORTED) == Renderer::HYBRID_DEFERRED);
	CHECK(Access::resolve(hybrid, true, true, Support::NOT_BUILT) == Renderer::FORWARD_PLUS);
	CHECK(Access::resolve(hybrid, true, true, Support::UNSUPPORTED) == Renderer::MOBILE);
	CHECK(Access::resolve(hybrid, false, true, Support::UNSUPPORTED) == Renderer::FORWARD_PLUS);
}

TEST_CASE("[HybridDeferred] Reverse-Z reconstruction and previous view projection") {
	const real_t z_near = 0.25;
	const real_t z_far = 256.0;
	const Projection corrected = Projection::create_depth_correction(true) * Projection::create_perspective(70, 1.6, z_near, z_far);
	CHECK(corrected.xform(Vector3(0, 0, -z_near)).is_equal_approx(Vector3(0, 0, 1)));
	CHECK(corrected.xform(Vector3(0, 0, -z_far)).is_equal_approx(Vector3(0, 0, 0)));
	const Vector3 previous_view(1, -0.5, -8);
	const Vector3 ndc = corrected.xform(previous_view);
	CHECK_GT(ndc.y, 0);
	CHECK(corrected.inverse().xform(ndc).is_equal_approx(previous_view));

	const Transform3D previous_camera(Basis(Vector3(0, 1, 0), 0.35), Vector3(8, 2, -3));
	const Transform3D current_camera(Basis(), Vector3(9, 3, -4));
	const Vector3 world = previous_camera.xform(previous_view);
	const Projection previous_view_projection = RadianceGI::get_view_projection(corrected, previous_camera);
	CHECK(previous_view_projection.xform(world).is_equal_approx(ndc));
	CHECK_FALSE(RadianceGI::get_view_projection(corrected, current_camera).xform(world).is_equal_approx(ndc));

	// The shader rotates view positions into world axes without adding the
	// camera translation. A large common origin must cancel on the CPU.
	const Vector3 shift(65536, -32768, 131072);
	const Transform3D shifted(previous_camera.basis, previous_camera.origin + shift);
	const Projection relative = RadianceGI::get_view_projection(corrected, shifted, current_camera.origin + shift);
	CHECK(relative.xform(world - current_camera.origin).is_equal_approx(ndc));
}

TEST_CASE("[HybridDeferred] Cascade scroll keeps overlapping bricks at stable physical slots") {
	for (const int direction : { -1, 1 }) {
		Ref<RadianceCache> cache;
		cache.instantiate();
		LocalVector<AABB> regions;
		const RID scenario = RID::from_uint64(1);
		cache->prepare_world_region_query(scenario, Vector3(), regions);
		REQUIRE_EQ(regions.size(), RadianceCache::CASCADES);
		RadianceCacheTestAccess::schedule(*cache.ptr());

		regions.clear();
		cache->prepare_world_region_query(scenario, Vector3(direction * 1.5, 0, 0), regions);
		CHECK_EQ(cache->get_frame().origin[0][0], -32 + direction * RadianceCache::BRICK);
		uint32_t invalidated = 0;
		for (uint32_t slot = 0; slot < RadianceCache::BRICKS; slot++) {
			const auto &brick = RadianceCacheTestAccess::brick(*cache.ptr(), slot);
			CHECK_EQ(brick.world.x & 7, slot & 7);
			CHECK_EQ(brick.world.y & 7, (slot >> 3) & 7);
			CHECK_EQ(brick.world.z & 7, (slot >> 6) & 7);
			CHECK_EQ(brick.generation, brick.invalidate ? 2 : 1);
			invalidated += brick.invalidate;
		}
		CHECK_EQ(invalidated, 64);
		CHECK_EQ(cache->get_frame().origin[1][0], -32);

		regions.clear();
		cache->prepare_world_region_query(RID::from_uint64(2), Vector3(), regions);
		for (uint32_t slot = 0; slot < RadianceCache::BRICKS; slot++) {
			CHECK(RadianceCacheTestAccess::brick(*cache.ptr(), slot).invalidate);
		}
	}
}

TEST_CASE("[HybridDeferred] Cache dirtiness follows geometry changes and removals") {
	Ref<RadianceCache> cache;
	cache.instantiate();
	const RID scenario = RID::from_uint64(1);
	const RID geometry = RID::from_uint64(2);
	const AABB bounds(Vector3(2.25, 2.25, 2.25), Vector3(0.5, 0.5, 0.5));
	const uint32_t slot = 1 + 8 + 64; // Finest cascade, world brick (1, 1, 1).
	LocalVector<AABB> regions;
	auto prepare = [&]() {
		regions.clear();
		cache->prepare_world_region_query(scenario, Vector3(), regions);
	};
	auto submit = [&](uint64_t p_version) {
		RendererSceneRender::WorldRegionResult result;
		result.geometry.push_back({ geometry, nullptr, bounds, p_version, 1, false });
		cache->submit(std::move(result), p_version);
	};

	prepare();
	submit(1);
	CHECK_EQ(RadianceCacheTestAccess::brick(*cache.ptr(), slot).dirty_since, 1);
	RadianceCacheTestAccess::schedule(*cache.ptr());
	CHECK_EQ(cache->get_captures().size(), RadianceCache::CASCADES);
	CHECK_EQ(RadianceCacheTestAccess::brick(*cache.ptr(), slot).dirty_since, 0);

	prepare();
	submit(1);
	CHECK_EQ(RadianceCacheTestAccess::brick(*cache.ptr(), slot).occupants, 1);
	RadianceCacheTestAccess::schedule(*cache.ptr());
	CHECK(cache->get_captures().is_empty());

	prepare();
	submit(2);
	CHECK_EQ(RadianceCacheTestAccess::brick(*cache.ptr(), slot).dirty_since, 3);
	submit(3);
	CHECK_EQ(RadianceCacheTestAccess::brick(*cache.ptr(), slot).dirty_since, 3);
	RadianceCacheTestAccess::schedule(*cache.ptr());
	CHECK_EQ(cache->get_captures().size(), RadianceCache::CASCADES);

	prepare();
	cache->submit({}, 4);
	CHECK_EQ(RadianceCacheTestAccess::brick(*cache.ptr(), slot).occupants, 0);
	CHECK_GT(RadianceCacheTestAccess::brick(*cache.ptr(), slot).dirty_since, 0);
	RadianceCacheTestAccess::schedule(*cache.ptr());
	CHECK(cache->get_captures().is_empty());
	CHECK_EQ(RadianceCacheTestAccess::job(*cache.ptr(), slot), 0x100u);
	CHECK_EQ(RadianceCacheTestAccess::brick(*cache.ptr(), slot).dirty_since, 0);

	const RID neighbor = RID::from_uint64(3);
	prepare();
	RendererSceneRender::WorldRegionResult both;
	both.geometry.push_back({ geometry, nullptr, bounds, 1, 1, false });
	both.geometry.push_back({ neighbor, nullptr, bounds, 1, 1, false });
	cache->submit(std::move(both), 5);
	CHECK_EQ(RadianceCacheTestAccess::brick(*cache.ptr(), slot).occupants, 2);
	RadianceCacheTestAccess::schedule(*cache.ptr());

	prepare();
	RendererSceneRender::WorldRegionResult moved;
	moved.geometry.push_back({ geometry, nullptr, AABB(bounds.position + Vector3(2, 0, 0), bounds.size), 1, 1, false });
	moved.geometry.push_back({ neighbor, nullptr, bounds, 1, 1, false });
	cache->submit(std::move(moved), 6);
	CHECK_EQ(RadianceCacheTestAccess::brick(*cache.ptr(), slot).occupants, 1);
	CHECK_FALSE(RadianceCacheTestAccess::brick(*cache.ptr(), slot).invalidate);
	CHECK_GT(RadianceCacheTestAccess::brick(*cache.ptr(), slot).dirty_since, 0);
	RadianceCacheTestAccess::schedule(*cache.ptr());
	// Both old and new bounds were dirtied. The shared fine brick must
	// retain its previous contents while coarser captures use the first budget.
	if (RadianceCacheTestAccess::brick(*cache.ptr(), slot).dirty_since != 0) {
		CHECK_EQ(RadianceCacheTestAccess::job(*cache.ptr(), slot), 0u);
		RadianceCacheTestAccess::schedule(*cache.ptr());
	}
	CHECK_NE(RadianceCacheTestAccess::job(*cache.ptr(), slot) & 255u, 0u);
	CHECK_EQ(RadianceCacheTestAccess::job(*cache.ptr(), slot) & 0x100u, 0u);
}

TEST_CASE("[HybridDeferred] Incremental cache membership survives scroll, deformation and removal") {
	Ref<RadianceCache> cache;
	cache.instantiate();
	const RID scenario = RID::from_uint64(1);
	const AABB fixed(Vector3(0.25, 0.25, 0.25), Vector3(0.5, 0.5, 0.5));
	const AABB edge(Vector3(8.25, 0.25, 0.25), fixed.size);
	for (uint64_t frame = 1; frame <= 6; frame++) {
		LocalVector<AABB> regions;
		const bool scrolled = frame >= 2 && frame <= 4;
		cache->prepare_world_region_query(scenario, Vector3(scrolled ? 2 : 0, 0, 0), regions);
		for (uint32_t c = 1; c < regions.size(); c++) {
			CHECK(regions[c].encloses(regions[c - 1]));
		}
		RendererSceneRender::WorldRegionResult result;
		if (frame < 6) {
			result.geometry.push_back({ RID::from_uint64(2), nullptr, fixed, 1, 1, frame == 3 });
			result.geometry.push_back({ RID::from_uint64(3), nullptr, edge, 1, 1, false });
		}
		cache->submit(std::move(result), frame);
		const auto &center = RadianceCacheTestAccess::brick(*cache.ptr(), 0);
		const auto &outer = RadianceCacheTestAccess::brick(*cache.ptr(), 4);
		CHECK_EQ(center.occupants, int(frame < 6));
		CHECK_EQ(outer.occupants, int(scrolled));
		CHECK_EQ(center.dirty_since != 0, frame == 1 || frame == 3 || frame == 6);
		CHECK_EQ(outer.dirty_since != 0, frame == 2);
		RadianceCacheTestAccess::schedule(*cache.ptr());
		if (frame == 1) {
			// Finish the initial six occupied bricks before exercising scroll.
			RadianceCacheTestAccess::schedule(*cache.ptr());
			CHECK_EQ(center.dirty_since, 0u);
		}
		if (frame == 4 || frame == 5 || frame == 6) {
			CHECK(cache->get_captures().is_empty());
		}
	}
}

TEST_CASE("[HybridDeferred] Dense captures leave a rolling relight budget for resident neighbors") {
	Ref<RadianceCache> cache;
	cache.instantiate();
	const AABB bounds(Vector3(-7.75, -7.75, -7.75), Vector3(15.5, 15.5, 15.5));
	for (uint64_t frame = 1; frame <= 8; frame++) {
		LocalVector<AABB> regions;
		cache->prepare_world_region_query(RID::from_uint64(1), Vector3(), regions);
		RendererSceneRender::WorldRegionResult result;
		result.geometry.push_back({ RID::from_uint64(2), nullptr, bounds, 1, 1, false });
		cache->submit(std::move(result), frame);
		RadianceCacheTestAccess::schedule(*cache.ptr());
		REQUIRE_EQ(cache->get_captures().size(), RadianceCache::CAPTURE_BUDGET);
		const uint32_t count = cache->get_frame().counts[2];
		REQUIRE_LE(count, RadianceCache::RELIGHT_BUDGET);
		CHECK_EQ(count, MIN(uint32_t(frame) * RadianceCache::CAPTURE_BUDGET, RadianceCache::CAPTURE_BUDGET + 24u));
		for (uint32_t slot = 0; slot < count; slot++) {
			const uint32_t brick = RadianceCacheTestAccess::job(*cache.ptr(), RadianceCache::BRICKS + slot);
			REQUIRE_LT(brick, RadianceCache::BRICKS);
			const uint32_t job = RadianceCacheTestAccess::job(*cache.ptr(), brick);
			CHECK_EQ(job >> 16, slot + 1); // Each brick is relit exactly once.
			CHECK_EQ((job & 255u) != 0, slot < RadianceCache::CAPTURE_BUDGET);
		}
		// A bounce may query any hit brick, not just the relight list. An
		// unscheduled brick must never alias a previous frame's direct slot.
		uint32_t mapped = 0;
		for (uint32_t brick = 0; brick < RadianceCache::BRICKS; brick++) {
			const uint32_t slot = RadianceCacheTestAccess::job(*cache.ptr(), brick) >> 16;
			if (slot != 0) {
				REQUIRE_LE(slot, count);
				CHECK_EQ(RadianceCacheTestAccess::job(*cache.ptr(), RadianceCache::BRICKS + slot - 1), brick);
				mapped++;
			}
		}
		CHECK_EQ(mapped, count);
	}
}

TEST_CASE("[HybridDeferred] Overflow readback belongs to the originating cache and generation") {
	Ref<RadianceCache> cache;
	cache.instantiate();
	Ref<RadianceCache> other_cache;
	other_cache.instantiate();
	const ObjectID cache_id = cache->get_instance_id();
	const uint32_t slot = 0;

	PackedInt32Array tickets;
	tickets.push_back(slot);
	tickets.push_back(RadianceCacheTestAccess::brick(*cache.ptr(), slot).generation + 1);
	RadianceCacheTestAccess::capture_readback(cache_id, tickets);
	CHECK_FALSE(RadianceCacheTestAccess::brick(*cache.ptr(), slot).dominant_only);

	tickets.set(1, RadianceCacheTestAccess::brick(*cache.ptr(), slot).generation);
	RadianceCacheTestAccess::capture_readback(cache_id, tickets);
	CHECK(RadianceCacheTestAccess::brick(*cache.ptr(), slot).dominant_only);
	CHECK_FALSE(RadianceCacheTestAccess::brick(*other_cache.ptr(), slot).dominant_only);

	cache.unref();
	CHECK(ObjectDB::get_instance(cache_id) == nullptr);
	RadianceCacheTestAccess::capture_readback(cache_id, tickets);
	CHECK_FALSE(RadianceCacheTestAccess::brick(*other_cache.ptr(), slot).dominant_only);
}

TEST_CASE("[HybridDeferred] Dirty bricks keep their priority across capture budgets") {
	Ref<RadianceCache> cache;
	cache.instantiate();
	const RID scenario = RID::from_uint64(1);
	const RID geometry = RID::from_uint64(2);
	const AABB bounds(Vector3(-7.75, -7.75, -7.75), Vector3(15.5, 15.5, 15.5));
	// Every cascade has eight central bricks. Even when every submitted
	// version changes, the oldest tickets must reach the finest cascade.
	const uint32_t center_slots[] = { 0, 7, 56, 63, 448, 455, 504, 511 };
	constexpr uint32_t central_count = std::size(center_slots) * RadianceCache::CASCADES;
	const uint32_t coarse = RadianceCache::BRICKS - 512;
	const uint32_t fine = 0;
	uint32_t admitted = 0;
	for (uint64_t frame = 1; admitted < central_count; frame++) {
		LocalVector<AABB> regions;
		cache->prepare_world_region_query(scenario, Vector3(), regions);
		RendererSceneRender::WorldRegionResult result;
		result.geometry.push_back({ geometry, nullptr, bounds, frame, 1, false });
		cache->submit(std::move(result), frame);
		CHECK_EQ(RadianceCacheTestAccess::brick(*cache.ptr(), coarse).dirty_since, MIN(frame, uint64_t(2)));
		RadianceCacheTestAccess::schedule(*cache.ptr());
		REQUIRE_EQ(cache->get_captures().size(), RadianceCache::CAPTURE_BUDGET);
		for (const auto &capture : cache->get_captures()) {
			const uint32_t cascade = admitted / std::size(center_slots);
			CHECK_EQ(capture.brick, coarse - 512 * cascade + center_slots[admitted % std::size(center_slots)]);
			CHECK_EQ(RadianceCacheTestAccess::job(*cache.ptr(), capture.brick) & 0x200u, 0u);
			admitted++;
		}
		if (frame == 1) {
			CHECK_EQ(RadianceCacheTestAccess::job(*cache.ptr(), fine), 0x300u);
		} else {
			CHECK_EQ(RadianceCacheTestAccess::job(*cache.ptr(), coarse) & 255u, 0u);
		}
	}
}

TEST_CASE("[HybridDeferred] Cache ignores sub-voxel jitter but captures cumulative drift") {
	Ref<RadianceCache> cache;
	cache.instantiate();
	const RID scenario = RID::from_uint64(1);
	const RID geometry = RID::from_uint64(2);
	const AABB base(Vector3(2.25, 2.25, 2.25), Vector3(0.3, 0.3, 0.3));
	const uint32_t fine = 1 + 8 + 64; // Cascade 0, brick (1,1,1).
	const uint32_t coarse = 3 * 512; // Cascade 3, brick (0,0,0).
	LocalVector<AABB> regions;
	auto step = [&](const AABB &p_bounds, uint64_t p_pass) {
		regions.clear();
		cache->prepare_world_region_query(scenario, Vector3(), regions);
		RendererSceneRender::WorldRegionResult result;
		result.geometry.push_back({ geometry, nullptr, p_bounds, 1, 1, false });
		cache->submit(std::move(result), p_pass);
		RadianceCacheTestAccess::schedule(*cache.ptr());
	};

	step(base, 1);
	CHECK_EQ(cache->get_captures().size(), RadianceCache::CASCADES);

	// Sub-quantum physics jitter (< 1/8 finest voxel = 3.125 cm) must not recapture.
	step(AABB(base.position + Vector3(0.01, 0, 0), base.size), 2);
	CHECK(cache->get_captures().is_empty());
	step(AABB(base.position + Vector3(-0.01, 0.005, 0), base.size), 3);
	CHECK(cache->get_captures().is_empty());

	// Cumulative drift of 4 cm (> 3.125 cm, < 6.25 cm) recaptures cascade 0 only.
	step(AABB(base.position + Vector3(0.04, 0, 0), base.size), 4);
	CHECK_EQ(cache->get_captures().size(), 1);
	CHECK_EQ(cache->get_captures()[0].brick, fine);
	CHECK_EQ(RadianceCacheTestAccess::brick(*cache.ptr(), coarse).dirty_since, 0);
}

} // namespace TestHybridDeferred

#endif // RD_ENABLED && FORWARD_RD_ENABLED
