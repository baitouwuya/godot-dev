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

#ifdef RD_ENABLED

#include "core/os/os.h"
#include "scene/main/viewport.h"
#include "servers/rendering/renderer_rd/forward_clustered/scene_shader_forward_clustered.h"
#include "servers/rendering/renderer_rd/hybrid_deferred/hybrid_device_preflight.h"
#include "servers/rendering/renderer_rd/hybrid_deferred/radiance_gi.h"

namespace RendererRD {

struct RadianceCacheTestAccess {
	static void schedule(RadianceCache &r_cache) {
		r_cache.frame++;
		r_cache._schedule_brick_jobs();
	}
	static const auto &brick(const RadianceCache &p_cache, uint32_t p_slot) { return p_cache.bricks[p_slot]; }
	static uint32_t job(const RadianceCache &p_cache, uint32_t p_slot) { return p_cache.jobs[p_slot]; }
};

} // namespace RendererRD

namespace TestHybridDeferred {

using namespace RendererRD;

TEST_CASE("[HybridDeferred] GPU buffer ABI and debug enum values") {
	using namespace HybridGPU;
	CHECK_EQ(sizeof(Metadata), 16);
	CHECK_EQ(offsetof(Metadata, flags), 12);
	CHECK_EQ(sizeof(LightingPushConstant), 32);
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
	CHECK_EQ(sizeof(CacheVoxel), 352);
	CHECK_EQ(offsetof(CacheVoxel, records), 32);
	CHECK_EQ(offsetof(CacheVoxel, record_layers), 288);
	CHECK_EQ(sizeof(CacheCapture), 5767184);
	CHECK_EQ(offsetof(CacheCapture, voxels), 16);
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

	String get_device_api_name() const { return api; }
	uint64_t limit_get(RD::Limit p_limit) const { return limits.has(p_limit) ? limits[p_limit] : 4096; }
	bool has_feature(RD::Features) const { return true; }
	bool get_driver_trait(RDD::ApiTrait p_trait) const { return p_trait != RDD::API_TRAIT_SUPPORTS_STORAGE_TEXTURE_BARRIERS || storage_barriers; }
	bool texture_is_format_supported_for_usage(RD::DataFormat p_format, BitField<RD::TextureUsageBits>) const { return p_format != unsupported_format; }
};

TEST_CASE("[HybridDeferred] Clustered renderer capability and native device preflight") {
	CHECK(OS::is_clustered_rendering_method("forward_plus"));
	CHECK(OS::is_clustered_rendering_method(OS::RENDERING_METHOD_HYBRID_DEFERRED));
	CHECK_FALSE(OS::is_clustered_rendering_method("mobile"));
	CHECK_FALSE(OS::is_clustered_rendering_method("gl_compatibility"));
	CHECK_FALSE(OS::is_clustered_rendering_method("webgpu"));
	CHECK_FALSE(OS::is_clustered_rendering_method("dummy"));

	TestDevice device;
	device.limits[RD::LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS] = 6;
	device.limits[RD::LIMIT_MAX_BOUND_UNIFORM_SETS] = 4;
	device.limits[RD::LIMIT_MAX_UNIFORM_BUFFER_SIZE] = 400;
	device.limits[RD::LIMIT_MAX_TEXTURES_PER_SHADER_STAGE] = 59;
	device.limits[RD::LIMIT_MAX_TEXTURES_PER_UNIFORM_SET] = 60;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("descriptor"));
	device.limits[RD::LIMIT_MAX_TEXTURES_PER_SHADER_STAGE] = 60;
	CHECK(get_hybrid_device_unsupported_reason(device).is_empty());
	device.limits[RD::LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS] = 5;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("color attachments"));
	device.limits[RD::LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS] = 6;
	device.limits[RD::LIMIT_MAX_PUSH_CONSTANT_SIZE] = 31;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("push constant"));
	device.limits[RD::LIMIT_MAX_PUSH_CONSTANT_SIZE] = 32;
	device.storage_barriers = false;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("storage texture barriers"));
	device.storage_barriers = true;
	device.unsupported_format = RD::DATA_FORMAT_R32_SFLOAT;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("resolved depth"));
	device.unsupported_format = RD::DATA_FORMAT_MAX;

	device.api = "D3D12";
	device.limits[RD::LIMIT_MAX_TEXTURES_PER_SHADER_STAGE] = 70;
	CHECK(get_hybrid_device_unsupported_reason(device).contains("SRVs"));
	device.limits[RD::LIMIT_MAX_TEXTURES_PER_SHADER_STAGE] = 71;
	device.limits[RD::LIMIT_MAX_PUSH_CONSTANT_SIZE] = 0;
	CHECK(get_hybrid_device_unsupported_reason(device).is_empty());
	device.api = "Metal";
	device.limits[RD::LIMIT_MAX_PUSH_CONSTANT_SIZE] = 32;
	device.limits[RD::LIMIT_MAX_TEXTURES_PER_UNIFORM_SET] = 42;
	CHECK(get_hybrid_device_unsupported_reason(device).is_empty());
	device.api = "Vulkan";
	CHECK(get_hybrid_device_unsupported_reason(device).contains("descriptor"));
	device.api = "WebGPU";
	CHECK(get_hybrid_device_unsupported_reason(device).contains("unsupported RenderingDevice API 'WebGPU'"));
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
	CHECK(RadianceCacheTestAccess::brick(*cache.ptr(), slot).occupied);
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
	CHECK_FALSE(RadianceCacheTestAccess::brick(*cache.ptr(), slot).occupied);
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
	RadianceCacheTestAccess::schedule(*cache.ptr());

	prepare();
	RendererSceneRender::WorldRegionResult moved;
	moved.geometry.push_back({ geometry, nullptr, AABB(bounds.position + Vector3(2, 0, 0), bounds.size), 1, 1, false });
	moved.geometry.push_back({ neighbor, nullptr, bounds, 1, 1, false });
	cache->submit(std::move(moved), 6);
	CHECK(RadianceCacheTestAccess::brick(*cache.ptr(), slot).occupied);
	CHECK_FALSE(RadianceCacheTestAccess::brick(*cache.ptr(), slot).invalidate);
	CHECK_GT(RadianceCacheTestAccess::brick(*cache.ptr(), slot).dirty_since, 0);
	RadianceCacheTestAccess::schedule(*cache.ptr());
	CHECK_NE(RadianceCacheTestAccess::job(*cache.ptr(), slot) & 255u, 0u);
	CHECK_EQ(RadianceCacheTestAccess::job(*cache.ptr(), slot) & 0x100u, 0u);
}

TEST_CASE("[HybridDeferred] Dirty bricks keep their priority across capture budgets") {
	Ref<RadianceCache> cache;
	cache.instantiate();
	const RID scenario = RID::from_uint64(1);
	const RID geometry = RID::from_uint64(2);
	const AABB bounds(Vector3(-7.75, -7.75, -7.75), Vector3(15.5, 15.5, 15.5));
	// The eight central bricks of the two outer cascades fill the first
	// budget. Slot zero is the same world brick in the finest cascade.
	const uint32_t coarse = RadianceCache::BRICKS - 512;
	const uint32_t fine = 0;
	for (uint64_t frame = 1; frame <= 2; frame++) {
		LocalVector<AABB> regions;
		cache->prepare_world_region_query(scenario, Vector3(), regions);
		RendererSceneRender::WorldRegionResult result;
		result.geometry.push_back({ geometry, nullptr, bounds, frame, 1, false });
		cache->submit(std::move(result), frame);
		CHECK_EQ(RadianceCacheTestAccess::brick(*cache.ptr(), fine).dirty_since, 1);
		CHECK_EQ(RadianceCacheTestAccess::brick(*cache.ptr(), coarse).dirty_since, frame);
		RadianceCacheTestAccess::schedule(*cache.ptr());
		REQUIRE_EQ(cache->get_captures().size(), RadianceCache::CAPTURE_BUDGET);
		if (frame == 1) {
			CHECK_EQ(cache->get_captures()[0].brick, coarse);
			CHECK_EQ(RadianceCacheTestAccess::job(*cache.ptr(), fine), 0x300u);
			CHECK_EQ(RadianceCacheTestAccess::job(*cache.ptr(), coarse) & 0x200u, 0u);
		} else {
			// Pending fine captures outrank newly dirtied coarse bricks.
			CHECK_NE(RadianceCacheTestAccess::job(*cache.ptr(), fine) & 255u, 0u);
			CHECK_EQ(RadianceCacheTestAccess::job(*cache.ptr(), fine) & 0x200u, 0u);
			CHECK_EQ(RadianceCacheTestAccess::job(*cache.ptr(), coarse) & 255u, 0u);
		}
	}
}

} // namespace TestHybridDeferred

#endif // RD_ENABLED
