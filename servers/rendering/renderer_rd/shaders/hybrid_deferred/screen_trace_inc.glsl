// Screen radiance covers only deferred surfaces with a valid history match.
// Geometry without a valid match still bounds the world-space fallback.
layout(set = 0, binding = 1) uniform texture2D hiz;
layout(set = 0, binding = 2) uniform utexture2D geometry;
layout(set = 0, binding = 3) uniform texture2D velocity;
layout(set = 0, binding = 4) uniform utexture2D previous_geometry;
layout(set = 0, binding = 5) uniform texture2D previous_radiance;

#define CACHE_SET 1
#include "cache_trace_inc.glsl"

struct ScreenHit {
	vec3 radiance;
	float distance;
	float confidence;
};

vec2 screen_pixel(vec4 clip) {
	return vec2(gi.region.xy) + (clip.xy / clip.w * 0.5 + 0.5) * vec2(gi.region.zw);
}

// A diffuse hit can straddle two previous surfaces. Normalize only the
// compatible radiance; missing bilinear weight reduces confidence in screen
// lighting, never the opacity of the current crossing. Keep sharp rays point
// sampled so this cannot blur a mirror across a material boundary.
ScreenHit screen_history(ivec2 pixel, uvec4 surface, vec2 sample_pixel, float hit_t, bool diffuse) {
	vec2 uv = gi_previous_uv(pixel, texelFetch(velocity, pixel, 0).xy);
	ivec2 nearest = gi_previous_pixel(uv, 1);
	float depth;
	vec3 expected;
	if (!gi_inside(nearest) || !gi_has_owner(surface) || !gi_history_position(pixel, surface, uv, depth, expected)) {
		return ScreenHit(vec3(0.0), hit_t, 0.0);
	}
	vec3 normal = gi_normal(surface);
	vec2 coord = vec2(gi.region.xy) + uv * vec2(gi.region.zw) - 0.5;
	ivec2 base = ivec2(floor(coord));
	vec3 sum = vec3(0.0);
	float support = 0.0;
	bool complete = true;
	for (int i = 0; i < (diffuse ? 4 : 1); ++i) {
		ivec2 tap = diffuse ? base + ivec2(i & 1, i >> 1) : nearest;
		vec2 w = 1.0 - abs(vec2(tap) - coord);
		float weight = diffuse ? w.x * w.y : 1.0;
		bool depth_motion;
		if (weight <= 0.0) {
			continue;
		}
		if (!gi_inside(tap) || !gi_reprojection_match(surface, normal, uv, tap, texelFetch(previous_geometry, tap, 0), previous_geometry, depth, expected, depth_motion)) {
			complete = false;
			continue;
		}
		sum += texelFetch(previous_radiance, tap, 0).rgb * weight;
		support += weight;
	}
	if (support <= 0.0) {
		return ScreenHit(vec3(0.0), hit_t, 0.0);
	}
	vec2 edge = min(gi_uv(sample_pixel), 1.0 - gi_uv(sample_pixel));
	float confidence = smoothstep(0.0, 0.075, min(edge.x, edge.y)) * (complete ? 1.0 : support);
	return ScreenHit(clamp(sum * (gi.settings.z / support), vec3(0.0), vec3(65504.0)), hit_t, confidence);
}

ScreenHit screen_trace(ivec2 source_pixel, uvec4 source, vec3 position, vec3 world_normal, vec3 world_ray,
		bool diffuse, out float clear_until) {
	// History supplies radiance, not visibility. Even on a cut the current
	// depth pyramid can establish that an opaque crossing blocks the sky.
	// Keep the same ray origin and distance parameter as the cache DDA.
	// The prefix proven empty by reverse-Z can then reject a voxel plane
	// extending past the silhouette of a cap, stair or moving limb.
	clear_until = 0.0;
	bool clear_prefix = true;
	float offset = cache_bias(0);
	mat3 view_rotation = transpose(mat3(gi.inverse_view));
	vec3 direction = view_rotation * world_ray;
	vec3 start = position + (view_rotation * world_normal) * offset;
	vec4 origin = gi.projection * vec4(start, 1.0);
	vec4 slope = gi.projection * vec4(direction, 0.0);
	vec2 movement = slope.xy * origin.w - origin.xy * slope.w;
	ivec2 positive = ivec2(greaterThan(movement, vec2(0.0)));
	int max_level = textureQueryLevels(hiz) - 1;
	int level = min(max_level, 3);
	ivec2 base_size = textureSize(hiz, 0);
	float t = 0.0;
	int max_steps = diffuse ? 24 : 44;
	for (int step_index = 0; step_index < max_steps && t < gi.settings.x; ++step_index) {
		vec4 clip = origin + t * slope;
		if (clip.w <= 0.0 || clip.z < 0.0 || clip.z > clip.w) {
			break;
		}
		vec2 sample_pixel = screen_pixel(clip);
		ivec2 pixel = ivec2(floor(sample_pixel));
		if (!gi_inside(pixel)) {
			break;
		}
		float ray_depth = clip.z / clip.w;
		ivec2 mip_size;
		ivec2 cell;
		float scene_depth;
		// Descending does not change t, the projected pixel or the clip
		// tests. Charge every fetch against the original traversal budget.
		for (;;) {
			mip_size = max(base_size >> level, ivec2(1));
			cell = min(pixel >> level, mip_size - 1);
			scene_depth = texelFetch(hiz, cell, level).r;
			if (level == 0 || scene_depth <= 0.0 || ray_depth > scene_depth) {
				break;
			}
			if (++step_index >= max_steps) {
				return ScreenHit(vec3(0.0), gi.settings.x, 0.0);
			}
			--level;
		}
		ivec2 lower = cell << level;
		ivec2 upper = mix((cell + 1) << level, base_size, equal(cell + 1, mip_size));
		vec2 boundary = gi_uv(vec2(mix(lower, upper, bvec2(positive)))) * 2.0 - 1.0;
		vec2 divisor = slope.xy - boundary * slope.w;
		vec2 crossing = (boundary * origin.w - origin.xy) / mix(divisor, vec2(1.0), lessThan(abs(divisor), vec2(1e-8)));
		crossing = mix(vec2(gi.settings.x), crossing, bvec2(crossing.x > t && abs(divisor.x) >= 1e-8, crossing.y > t && abs(divisor.y) >= 1e-8));
		float end = min(gi.settings.x, min(crossing.x, crossing.y));
		vec4 end_clip = origin + end * slope;
		float end_depth = end_clip.w > 0.0 ? end_clip.z / end_clip.w : 1.0;
		if (scene_depth > 0.0 && (level == 0 || end_depth <= scene_depth)) {
			if (level > 0) {
				--level;
				continue;
			}
			if (pixel != source_pixel) {
				uvec4 surface = texelFetch(geometry, pixel, 0);
				if (!gi_valid(surface) && ray_depth >= scene_depth && end_depth <= scene_depth && direction.z < 0.0) {
					// Depth without a usable prepass normal still occludes.
					float hit_t = (gi_position(pixel, scene_depth).z - start.z) / direction.z;
					return ScreenHit(vec3(0.0), clamp(hit_t, t, end), 0.0);
				}
				vec3 hit_normal = gi_normal(surface);
				if (gi_valid(surface) && gi_depth(surface) == scene_depth && dot(hit_normal, world_ray) < -0.02) {
					vec3 target = gi_position(pixel, scene_depth);
					vec3 target_normal = view_rotation * hit_normal;
					// Intersect the texel's tangent plane inside this ray segment.
					// A ray already behind the surface is not a new intersection.
					float hit_t = dot(target_normal, target - start) / dot(target_normal, direction);
					// On a convex mesh the unbiased receiver is behind the other
					// tangent. A crossing created solely by the normal bias is not
					// an occluder. A real facing riser has positive separation.
					float separation = dot(target_normal, position - target);
					bool same_owner = gi_has_owner(source) && all(equal(source.xy, surface.xy));
					bool same_plane = dot(world_normal, hit_normal) > 0.95 && abs(separation) < offset;
					bool self = (same_owner && separation <= 0.0) ||
							(same_plane && gi_spatial_match(source.xy, gi_dynamic(source), surface));
					if (!self && hit_t >= t - 1e-5 && hit_t <= end) {
						hit_t = max(hit_t, t);
						if (!gi_has_owner(surface) || gi.state.y == 0u) {
							return ScreenHit(vec3(0.0), hit_t, 0.0);
						}
						return screen_history(pixel, surface, sample_pixel, hit_t, diffuse);
					}
				}
				if (ray_depth < scene_depth) {
					// Once hidden, a later screen hit cannot rule out a nearer
					// blocker. Let the cache trace this segment instead.
					break;
				}
			}
		}
		// Never resume carving after a hidden segment, or beyond the near
		// plane. A mip maximum bounds every opaque sample along this span.
		clear_prefix = clear_prefix && end_clip.w > 0.0 && end_depth <= 1.0 && min(ray_depth, end_depth) > scene_depth;
		if (clear_prefix) {
			clear_until = min(end, cache_pitch(0));
		}
		t = end + max(1e-5, end * 1e-5);
		// An empty parent can be tested directly after a sky cell. A
		// nonempty ancestor still has to descend before skipping any span.
		level = min(max_level, level + (scene_depth == 0.0 ? 2 : 1));
	}
	return ScreenHit(vec3(0.0), gi.settings.x, 0.0);
}

// A screen crossing is a point measurement, even when it has no velocity
// or usable history. A nearly tangent ray may miss the snapped cache plane.
// Recover only outgoing radiance on the visible side at the contact itself.
vec4 screen_contact_radiance(vec3 contact, vec3 ray) {
	ivec3 cell;
	vec3 local;
	int c = cache_resident_cell(contact, cell, local);
	if (c < 0) {
		return vec4(0.0);
	}
	ivec3 base = cache_address(cell, c);
	for (int side = 0; side < 2; ++side) {
		ivec3 addr = base + ivec3(side * 64, 0, 0);
		uvec4 record = texelFetch(cache_surface, addr, 0);
		uint plane = record.w >> 16u;
		if (plane == 0u || (record.y >> 24u) != 255u) {
			continue;
		}
		vec3 n = cache_plane_normal(plane);
		float gap = dot(n, local) - cache_plane_offset(plane);
		if (dot(n, ray) < 0.0 && abs(gap) <= 0.5 / 32.0) {
			vec4 value = texelFetch(cache_radiance, addr, 0);
			if (value.a > 0.0) {
				return value;
			}
		}
	}
	return vec4(0.0);
}

// RGB is local, premultiplied outgoing radiance. Alpha is geometric coverage.
// The unmeasured part of that coverage needs a local estimate, never sky.
vec4 hybrid_trace(ivec2 pixel, uvec4 source, vec3 position, vec3 world_normal, vec3 world_direction, bool diffuse,
		out float hit_distance, out float missing) {
	float clear_until;
	ScreenHit screen = screen_trace(pixel, source, position, world_normal, world_direction, diffuse, clear_until);
	hit_distance = screen.distance;
	missing = 0.0;
	if (screen.confidence >= 1.0) {
		return vec4(screen.radiance, 1.0);
	}
	vec3 world = (gi.inverse_view * vec4(position, 1.0)).xyz;
	bool blocked = screen.distance < gi.settings.x;
	// Do not borrow light behind an opaque crossing. Allow half an offset quantum.
	float trace_end = min(gi.settings.x, screen.distance + cache_pitch(0) * (0.5 / 32.0));
	CacheHit hit = cache_trace(world, world_normal, world_direction, trace_end, 0, clear_until);
	missing = max(hit.opacity - hit.measured, 0.0);
	if (hit.opacity > 0.0) {
		hit_distance = hit.distance;
	}
	if (!blocked) {
		return vec4(hit.radiance, hit.opacity);
	}
	float uncovered = 1.0 - hit.opacity;
	vec4 contact = vec4(0.0);
	if (uncovered > 0.0) {
		vec3 point = world + world_normal * cache_bias(0) + world_direction * screen.distance;
		contact = screen_contact_radiance(point, world_direction);
	}
	// Treat the screen and cache as alternative measurements of this path.
	// The fallback composites contact behind any nearer cache layer using
	// only its remaining transmittance. Fade the entire fallback out as the
	// screen becomes reliable, including at both confidence endpoints.
	hit_distance = mix(hit_distance, screen.distance, screen.confidence);
	missing = (missing + uncovered * (1.0 - contact.a)) * (1.0 - screen.confidence);
	return vec4(mix(hit.radiance + uncovered * contact.rgb, screen.radiance, screen.confidence), 1.0);
}
