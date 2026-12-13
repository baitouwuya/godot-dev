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

ScreenHit screen_trace(ivec2 source_pixel, vec3 position, vec3 direction, vec3 normal, bool diffuse, out float clear_until) {
	// History supplies radiance, not visibility. Even on a cut the current
	// depth pyramid can establish that an opaque crossing blocks the sky.
	// Keep the same ray origin and distance parameter as the cache DDA.
	// The prefix proven empty by reverse-Z can then reject a voxel plane
	// extending past the silhouette of a cap, stair or moving limb.
	clear_until = 0.0;
	bool clear_prefix = true;
	float offset = cache_bias(0);
	vec3 world_ray = mat3(gi.inverse_view) * direction;
	uvec4 source = texelFetch(geometry, source_pixel, 0);
	vec3 start = position + normal * offset;
	vec4 origin = gi.projection * vec4(start, 1.0);
	vec4 slope = gi.projection * vec4(direction, 0.0);
	vec2 movement = slope.xy * origin.w - origin.xy * slope.w;
	ivec2 positive = ivec2(greaterThan(movement, vec2(0.0)));
	int max_level = textureQueryLevels(hiz) - 1;
	int level = min(max_level, 3);
	ivec2 base_size = textureSize(hiz, 0);
	float t = 0.0;
	int max_steps = diffuse ? 36 : 48;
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
		ivec2 mip_size = max(base_size >> level, ivec2(1));
		ivec2 cell = min(pixel >> level, mip_size - 1);
		float scene_depth = texelFetch(hiz, cell, level).r;
		float ray_depth = clip.z / clip.w;
		// If the entry is already behind the conservative maximum, descend
		// without solving the two exit crossings for this cell.
		if (level > 0 && scene_depth > 0.0 && ray_depth <= scene_depth) {
			--level;
			continue;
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
					// Forward-only depth is still an opaque crossing, even though
					// it has no deferred normal or reprojectable lighting.
					float hit_t = (gi_position(pixel, scene_depth).z - start.z) / direction.z;
					return ScreenHit(vec3(0.0), clamp(hit_t, t, end), 0.0);
				}
				vec3 hit_normal = gi_normal(surface);
				if (gi_valid(surface) && gi_depth(surface) == scene_depth && dot(hit_normal, world_ray) < -0.02) {
					vec3 target = gi_position(pixel, scene_depth);
					vec3 target_normal = transpose(mat3(gi.inverse_view)) * hit_normal;
					// Intersect the texel's tangent plane inside this ray segment.
					// A ray already behind the surface is not a new intersection.
					float hit_t = dot(target_normal, target - start) / dot(target_normal, direction);
					// On a convex mesh the unbiased receiver is behind the other
					// tangent. A crossing created solely by the normal bias is not
					// an occluder. A real facing riser has positive separation.
					float separation = dot(target_normal, position - target);
					bool self = all(equal(source.xy, surface.xy)) && (separation <= 0.0 ||
							(dot(gi_normal(source), hit_normal) > 0.95 && separation < offset));
					if (!self && hit_t >= t - 1e-5 && hit_t <= end) {
						hit_t = max(hit_t, t);
						vec2 prev_uv = gi_previous_uv(pixel, texelFetch(velocity, pixel, 0).xy);
						ivec2 prev_pixel = gi_previous_pixel(prev_uv, 1);
						bool depth_motion;
						if (gi.state.y != 0u && gi_inside(prev_pixel) &&
								gi_reprojection_valid(pixel, surface, prev_uv, prev_pixel,
										texelFetch(previous_geometry, prev_pixel, 0), previous_geometry, depth_motion)) {
							vec2 edge = min(gi_uv(sample_pixel), 1.0 - gi_uv(sample_pixel));
							float confidence = smoothstep(0.0, 0.075, min(edge.x, edge.y));
							vec3 color = clamp(texelFetch(previous_radiance, prev_pixel, 0).rgb * gi.settings.z, vec3(0.0), vec3(65504.0));
							return ScreenHit(color, hit_t, confidence);
						}
						return ScreenHit(vec3(0.0), hit_t, 0.0);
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
		level = min(max_level, level + 1);
	}
	return ScreenHit(vec3(0.0), gi.settings.x, 0.0);
}

// A screen crossing is a point measurement, even when it has no velocity
// or usable history. A nearly tangent ray may miss the snapped cache plane.
// Recover only outgoing radiance on the visible side at the contact itself.
vec3 screen_contact_radiance(vec3 contact, vec3 ray) {
	ivec3 cell;
	vec3 local;
	int c = cache_resident_cell(contact, cell, local);
	if (c < 0) {
		return vec3(0.0);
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
			return value.a > 0.0 ? value.rgb : vec3(0.0);
		}
	}
	return vec3(0.0);
}

// Alpha is coverage for reflection-probe/sky fallback. The diffuse estimator
// includes sky immediately; reflection falls through to clustered IBL on a miss.
vec4 hybrid_trace(ivec2 pixel, vec3 position, vec3 world_normal, vec3 world_direction, bool diffuse, out float hit_distance) {
	mat3 view_rotation = transpose(mat3(gi.inverse_view));
	float clear_until;
	ScreenHit screen = screen_trace(pixel, position, view_rotation * world_direction,
			view_rotation * world_normal, diffuse, clear_until);
	hit_distance = screen.distance;
	if (screen.confidence >= 1.0) {
		return vec4(screen.radiance, 1.0);
	}
	vec3 world = (gi.inverse_view * vec4(position, 1.0)).xyz;
	bool blocked = screen.distance < gi.settings.x;
	// Do not source lighting a whole voxel *behind* an opaque crossing.
	// A fitted plane can miss the exact segment by its rounding interval.
	float trace_end = min(gi.settings.x, screen.distance + cache_pitch(0) * (0.5 / 32.0));
	CacheHit hit = cache_trace(world, world_normal, world_direction, trace_end, 0, clear_until);
	if (blocked && screen.confidence > 0.0 && hit.opacity > 0.0 && hit.distance + hit.pitch < screen.distance) {
		// Keep the visible part of a reprojected surface behind a closer
		// translucent layer. The cache has already premultiplied its layers.
		hit_distance = hit.distance;
		return vec4(hit.radiance + screen.radiance * (1.0 - hit.opacity), 1.0);
	}
	if (screen.confidence < 0.5 && hit.opacity > 0.0) {
		hit_distance = hit.distance;
	}
	// Losing history changes our radiance estimate, not the visibility of
	// the sky. A confirmed screen crossing owns all remaining transmittance.
	if (blocked && hit.opacity == 0.0 && screen.confidence > 0.0) {
		return vec4(screen.radiance, 1.0);
	}
	float coverage = blocked ? 1.0 : hit.opacity;
	vec3 outgoing = hit.radiance;
	if (blocked && screen.confidence == 0.0 && hit.opacity < 1.0) {
		vec3 contact = world + world_normal * cache_bias(0) + world_direction * screen.distance;
		outgoing += screen_contact_radiance(contact, world_direction) * (1.0 - hit.opacity);
	} else if (diffuse && coverage < 1.0) {
		outgoing += cache_sky_miss(world_direction) * (1.0 - coverage);
	}
	return vec4(mix(outgoing, screen.radiance, screen.confidence), diffuse ? 1.0 : coverage);
}
