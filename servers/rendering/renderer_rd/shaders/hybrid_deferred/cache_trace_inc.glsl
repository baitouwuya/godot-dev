// Shared by cache lighting and screen-space consumers. Coordinates, distances
// are world-space metres; stored radiance is camera-exposed scene-linear RGB.
#ifdef DEFERRED_DIRECT
// The lighting pass already has the same cache and sky in clustered set 1.
#define cache_frame hybrid_cache
#define cache_surface hybrid_cache_surface
#define cache_radiance hybrid_cache_radiance
layout(set = 2, binding = 11) uniform utexture3D cache_occupancy;
#ifdef USE_RADIANCE_OCTMAP_ARRAY
#define cache_sky sampler2DArray(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP)
#else
#define cache_sky sampler2D(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP)
#endif
#else
#ifndef CACHE_SET
#define CACHE_SET 0
#include "../oct_inc.glsl"
#endif
#include "cache_plane_inc.glsl"
layout(set = CACHE_SET, binding = 0, std140) uniform CacheFrame {
	ivec4 origin[4];
	vec4 ambient;
	vec4 sky_rotation[3];
	uvec4 counts;
	float ambient_scale;
	float bounce_intensity;
	float exposure_normalization;
	float exposure_ratio;
} cache_frame;
layout(set = CACHE_SET, binding = 1) uniform utexture3D cache_surface;
layout(set = CACHE_SET, binding = 2) uniform utexture3D cache_occupancy;
#ifndef CACHE_VISIBILITY_ONLY
layout(set = CACHE_SET, binding = 3) uniform texture3D cache_radiance;
#ifdef USE_RADIANCE_OCTMAP_ARRAY
layout(set = CACHE_SET, binding = 4) uniform sampler2DArray cache_sky;
#else
layout(set = CACHE_SET, binding = 4) uniform sampler2D cache_sky;
#endif

#endif // CACHE_VISIBILITY_ONLY
#endif // DEFERRED_DIRECT

float cache_pitch(int cascade) {
	return 0.25 * float(1 << cascade);
}

ivec3 cache_address(ivec3 cell, int cascade) {
	return (cell & 63) + ivec3(0, 0, cascade * 64);
}

// A point lookup must not search through an empty or incompatible fine
// brick to find a superficially similar surface in a 2 m parent voxel.
// Only pending bricks (outside the 8-bit occupancy mask) defer to a parent.
int cache_resident_cell(vec3 world, out ivec3 cell, out vec3 local) {
	for (int c = 0; c < 4; ++c) {
		vec3 grid = world / cache_pitch(c);
		cell = ivec3(floor(grid));
		if (any(greaterThanEqual(uvec3(cell - cache_frame.origin[c].xyz), uvec3(64)))) {
			continue;
		}
		if (texelFetch(cache_occupancy, cache_address(cell, c) >> 3, 3).x <= 255u) {
			local = fract(grid) - 0.5;
			return c;
		}
	}
	return -1;
}

vec3 cache_position(ivec3 address) {
	int c = address.z >> 6;
	ivec3 base = cache_frame.origin[c].xyz;
	return (vec3(base + ((address - base) & 63)) + 0.5) * cache_pitch(c);
}

vec3 cache_normal(uint packed_normal) {
	return normalize(unpackUnorm4x8(packed_normal).xyz * 2.0 - 1.0);
}

// The material normal may be perturbed across the geometric horizon.
// Use the very same plane for intersection, face selection and emission.
vec3 cache_face_normal(uvec4 record) {
	uint plane = record.w >> 16u;
	return plane != 0u ? cache_plane_normal(plane) : cache_normal(record.y);
}

float cache_bias(int cascade) {
	return 0.05 * cache_pitch(cascade);
}

#ifndef CACHE_VISIBILITY_ONLY
vec4 cache_outgoing(ivec3 address, uvec4 surface) {
	vec4 value = texelFetch(cache_radiance, address, 0);
#ifdef CACHE_BOUNCE
	if (value.a == 0.0) {
		return cache_direct_seed(address, surface);
	}
#endif
	return value;
}

// A screen or triangle crossing is a point measurement. Accept only the
// facing side at that contact, within half a plane-offset quantum.
vec4 cache_contact_radiance(vec3 lookup, vec3 contact, vec3 direction, out vec3 emission) {
	emission = vec3(0.0);
	ivec3 cell;
	vec3 local;
	int c = cache_resident_cell(lookup, cell, local);
	if (c < 0) {
		return vec4(0.0);
	}
	// Bias cell selection only. Testing the biased point against the plane
	// would reject true hits near the edge of the quantization interval.
	local += (contact - lookup) / cache_pitch(c);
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
		if (dot(n, direction) < 0.0 && abs(gap) <= 0.5 / 32.0) {
			vec4 value = texelFetch(cache_radiance, addr, 0);
			if (value.a > 0.0) {
				emission = vec3(unpackHalf2x16(record.z), unpackHalf2x16(record.w & 65535u).x);
				return value;
			}
		}
	}
	return vec4(0.0);
}

vec3 cache_sky_miss(vec3 direction) {
	vec3 ambient = cache_frame.ambient.rgb;
	if (cache_frame.ambient.w <= 0.0) {
		return ambient;
	}
	mat3 rotation = mat3(cache_frame.sky_rotation[0].xyz, cache_frame.sky_rotation[1].xyz, cache_frame.sky_rotation[2].xyz);
	float border = cache_frame.sky_rotation[0].w;
	vec2 uv = vec3_to_oct_with_border(rotation * direction, vec2(border, 1.0 - 2.0 * border));
#ifdef USE_RADIANCE_OCTMAP_ARRAY
	vec3 sky = textureLod(cache_sky, vec3(uv, 0.0), 2.0).rgb;
#else
	vec3 sky = textureLod(cache_sky, uv, 2.0).rgb;
#endif
	return ambient + sky * cache_frame.ambient.w;
}

#endif // CACHE_VISIBILITY_ONLY

struct CacheHit {
	vec3 radiance; // Premultiplied; the caller owns the uncovered environment.
	float distance;
	float opacity; // Geometric blockage, even without outgoing radiance.
	float measured; // Subset with a valid lighting sample, including measured black.
};

#ifdef USE_HARDWARE_RAY_TRACING
#include "rt_trace_inc.glsl"
#else
// Intersect a half-open clipmap without dividing by zero on axis-aligned rays.
vec2 cache_interval(vec3 start, vec3 inv_ray, bvec3 parallel, int cascade) {
	float pitch = cache_pitch(cascade);
	vec3 lo = vec3(cache_frame.origin[cascade].xyz) * pitch;
	vec3 hi = lo + 64.0 * pitch;
	bvec3 inside = bvec3(start.x >= lo.x && start.x < hi.x, start.y >= lo.y && start.y < hi.y, start.z >= lo.z && start.z < hi.z);
	vec3 a = (lo - start) * inv_ray;
	vec3 b = (hi - start) * inv_ray;
	vec3 enter = mix(min(a, b), mix(vec3(1e30), vec3(-1e30), inside), parallel);
	vec3 leave = mix(max(a, b), mix(vec3(-1e30), vec3(1e30), inside), parallel);
	return vec2(max(enter.x, max(enter.y, enter.z)), min(leave.x, min(leave.y, leave.z)));
}

vec3 cache_surface_position(ivec3 address, uint plane) {
	vec3 center = cache_position(address);
	if (plane != 0u) {
		vec3 normal = cache_plane_normal(plane);
		float offset = cache_plane_offset(plane);
		vec3 local = normal * offset;
		if (any(greaterThan(abs(local), vec3(0.5)))) {
			// A corner slice can miss the orthogonal projection of the center.
			local = sign(normal) * (offset / dot(abs(normal), vec3(1.0)));
		}
		center += local * cache_pitch(address.z >> 6);
	}
	return center;
}

float cache_plane_hit(uvec4 surface, vec3 center, vec3 start, vec3 ray, vec3 normal, float pitch,
		float entry, float exit, bool source_cell, float clear_until) {
	if ((surface.y >> 24u) == 0u) {
		return 1e30;
	}
	// Only opaque depth is represented by Hi-Z. Never carve away a pane with screen evidence.
	if ((surface.y >> 24u) == 255u) {
		entry = max(entry, clear_until);
		if (entry >= exit) {
			return 1e30;
		}
	}
	uint plane = surface.w >> 16u;
	if (plane == 0u) {
		// A degenerate capture has no coherent plane. Its material normal
		// alone cannot establish that an adjacent cell is the receiver.
		return source_cell ? 1e30 : entry;
	}
	vec3 plane_normal = cache_plane_normal(plane);
	float approach = dot(plane_normal, ray);
	if (abs(approach) < 1e-6) {
		return 1e30;
	}
	float distance_to_plane = (cache_plane_offset(plane) * pitch - dot(plane_normal, start - center)) / approach;
	// The offset is rounded to 1/32 voxel. Test the corresponding slab,
	// not an infinitely thin reconstructed plane that can miss its own cell.
	float epsilon = (0.5 / 32.0 + 0.0002) * pitch / abs(approach);
	if (distance_to_plane < 0.0 || distance_to_plane < entry - epsilon || distance_to_plane > exit + epsilon) {
		return 1e30;
	}
	// Same-facing relief can project ahead of a recessed receiver. Bound
	// the departure by *normal separation*, not a whole voxel of ray travel.
	// A distinct perpendicular riser or a front-facing wall remains solid.
	if (approach > 0.0 && dot(plane_normal, normal) > 0.72 &&
			distance_to_plane * approach <= 0.25 * pitch && (source_cell || entry < pitch)) {
		return 1e30;
	}
	return clamp(distance_to_plane, entry, exit);
}

float cache_cell_exit(vec3 p, vec3 ray, vec3 inv_ray, bvec3 parallel, float size) {
	vec3 boundary = (floor(p / size) + step(vec3(0.0), ray)) * size;
	vec3 dt = mix((boundary - p) * inv_ray, vec3(1e30), parallel);
	return max(0.0, min(dt.x, min(dt.y, dt.z)));
}

bool cache_child_occupied(uint mask, ivec3 cell) {
	int bit = (cell.x & 1) | ((cell.y & 1) << 1) | ((cell.z & 1) << 2);
	return (mask & (1u << bit)) != 0u;
}

uint cache_brick_mask(ivec3 cell, int cascade) {
	return texelFetch(cache_occupancy, cache_address(cell, cascade) >> 3, 3).x;
}

// Walk aligned empty mip cells. The first cascade is
// a lower bound for rays launched by coarse voxels; screen rays start at 0.
CacheHit cache_trace(vec3 world, vec3 normal, vec3 direction, float max_distance, int first, float clear_until) {
	vec3 ray = normalize(direction);
	vec3 start = world + normal * cache_bias(first);
	bvec3 parallel = lessThan(abs(ray), vec3(1e-20));
	vec3 inv_ray = 1.0 / mix(ray, vec3(1.0), parallel);
	// A convex cascade can be entered at most once. Retain only future
	// entries and fold the finer-boundary test into cascade selection.
	vec4 entries = vec4(-1.0);
	for (int c = first; c < 4; ++c) {
		// A ray starting inside a convex clipmap can only leave it. In
		// the usual near-camera case no slab intervals need to be solved.
		vec3 relative = start / cache_pitch(c) - vec3(cache_frame.origin[c].xyz);
		if (all(greaterThanEqual(relative, vec3(0.0))) && all(lessThan(relative, vec3(64.0)))) {
			continue;
		}
		vec2 span = cache_interval(start, inv_ray, parallel, c);
		if (span.y > span.x && span.x >= 0.0) {
			entries[c] = span.x;
		}
	}
	CacheHit result = CacheHit(vec3(0.0), max_distance, 0.0, 0.0);
	float t = 0.0;
	// Cache only the current absolute brick, never a wrapped torus address.
	// The next finer entry (including pending-brick exits) expires the mask
	// even if the ray is still inside the same coarse brick.
	int c = first;
	ivec3 resident_brick = ivec3(0);
	uint brick_occupancy = 0u;
	float next_entry = 0.0;
	for (int step_index = 0; step_index < 96 && t < max_distance; ++step_index) {
		vec3 p = start + t * ray;
		ivec3 cell = ivec3(floor(p / cache_pitch(c)));
		// On the finest eligible cascade, a resident adjacent brick needs
		// no search. Recheck all finer entries for coarse or pending bricks.
		bool search = t >= next_entry;
		if (!search && (cell >> 3) != resident_brick) {
			search = c != first || any(greaterThanEqual(uvec3(cell - cache_frame.origin[c].xyz), uvec3(64)));
			if (!search) {
				resident_brick = cell >> 3;
				brick_occupancy = cache_brick_mask(cell, c);
				search = brick_occupancy > 255u;
			}
		}
		if (search) {
			next_entry = max_distance;
			for (c = first; c < 4; ++c) {
				float pitch = cache_pitch(c);
				cell = ivec3(floor(p / pitch));
				if (any(greaterThanEqual(uvec3(cell - cache_frame.origin[c].xyz), uvec3(64)))) {
					if (entries[c] >= t) {
						next_entry = min(next_entry, entries[c] + 0.0001 * pitch);
					} else if (c == first) {
						++first; // Outside and no future entry: retire this cascade.
					}
					continue;
				}
				brick_occupancy = cache_brick_mask(cell, c);
				if (brick_occupancy <= 255u) {
					break;
				}
				float exit = cache_cell_exit(p, ray, inv_ray, parallel, 8.0 * pitch);
				next_entry = min(next_entry, t + exit + 0.0001 * pitch);
			}
			if (c == 4) {
				if (next_entry >= max_distance) {
					break;
				}
				t = next_entry;
				c = first;
				continue;
			}
			resident_brick = cell >> 3;
		}
		ivec3 addr = cache_address(cell, c);
		int level = brick_occupancy == 0u ? 3 : 2;
		// The brick already tells us about its 4^3 child; one more
		// fetch gives both the 2^3 cell and its individual voxel bit.
		if (cache_child_occupied(brick_occupancy, addr >> 2)) {
			uint children = texelFetch(cache_occupancy, addr >> 1, 1).x;
			level = children == 0u ? 1 : (cache_child_occupied(children, addr) ? -1 : 0);
		}
		float pitch = cache_pitch(c);
		float size = pitch * float(1 << max(level, 0));
		float cell_exit = t + cache_cell_exit(p, ray, inv_ray, parallel, size);
		if (level < 0) {
			// An occupied cell is a traversal candidate, not an intersection.
			// In particular, grazing rays can cross adjacent cells of the wall
			// they left without ever crossing its geometric plane.
			ivec3 other = addr + ivec3(64, 0, 0);
			uvec4 a = texelFetch(cache_surface, addr, 0);
			uvec4 b = texelFetch(cache_surface, other, 0);
			vec3 center = (vec3(cell) + 0.5) * pitch;
			bool source_cell = all(equal(cell, ivec3(floor(world / pitch))));
			float span_end = min(cell_exit, next_entry);
			float hit_a = cache_plane_hit(a, center, start, ray, normal, pitch, t, span_end, source_cell, clear_until);
			float hit_b = cache_plane_hit(b, center, start, ray, normal, pitch, t, span_end, source_cell, clear_until);
			// A translucent pane is not a sky miss. Continue front-to-back
			// through distinct planes and cells until the ray is opaque.
			for (int layer = 0; layer < 2 && min(hit_a, hit_b) < max_distance; ++layer) {
				bool second = hit_b < hit_a || (hit_a == hit_b && dot(cache_face_normal(a), ray) > dot(cache_face_normal(b), ray));
				if (result.opacity == 0.0) {
					result.distance = min(hit_a, hit_b);
				}
				uvec4 surface = second ? b : a;
				float opacity = float(surface.y >> 24u) / 255.0;
				vec3 radiance = vec3(0.0);
				float measured = 0.0;
#ifndef CACHE_VISIBILITY_ONLY
				vec3 n = cache_face_normal(surface);
				// Lighting validity is not material opacity: even a black or
				// not-yet-relit back face blocks the environment.
				if (dot(n, ray) < 0.0) {
					vec4 value = cache_outgoing(second ? other : addr, surface);
					measured = value.a;
					radiance = value.rgb * measured;
					if (c < 3) {
						vec3 edge = abs(p / pitch - vec3(cache_frame.origin[c].xyz) - 32.0);
						float edge_distance = max(edge.x, max(edge.y, edge.z));
						ivec3 coarse_cell = cell >> 1;
						if ((measured == 0.0 || edge_distance > 28.0) && all(lessThan(uvec3(coarse_cell - cache_frame.origin[c + 1].xyz), uvec3(64)))) {
							ivec3 coarse = cache_address(coarse_cell, c + 1) + ivec3(second ? 64 : 0, 0, 0);
							uvec4 parent = texelFetch(cache_surface, coarse, 0);
							uint plane = parent.w >> 16u;
							// A parallel surface elsewhere in the parent voxel is not
							// the hit. Require agreement within the two offset quanta.
							if (plane != 0u) {
								vec3 parent_n = cache_plane_normal(plane);
								vec3 local_hit = (start + min(hit_a, hit_b) * ray) / (2.0 * pitch) - vec3(coarse_cell) - 0.5;
								if (dot(parent_n, ray) < 0.0 && dot(parent_n, n) > 0.85 &&
										abs(dot(parent_n, local_hit) - cache_plane_offset(plane)) <= 0.75 / 32.0) {
									vec4 coarse_value = cache_outgoing(coarse, parent);
									// A compatible resident parent can supply an unlit fine face.
									float blend = measured > 0.0 ? smoothstep(28.0, 32.0, edge_distance) : 1.0;
									radiance = mix(radiance, coarse_value.rgb, blend * coarse_value.a);
									measured = max(measured, coarse_value.a);
								}
							}
						}
					}
				}
#endif
				float weight = (1.0 - result.opacity) * opacity;
				result.radiance += radiance * weight;
				result.opacity += weight;
				result.measured += measured * weight;
				if (result.opacity >= 1.0) {
					return result;
				}
				if (hit_a == hit_b) {
					break; // Coincident front/back records describe one interface.
				}
				if (second) {
					hit_b = 1e30;
				} else {
					hit_a = 1e30;
				}
			}
		}
		t = min(cell_exit + 0.0001 * pitch, next_entry);
	}
	return result;
}

CacheHit cache_trace(vec3 world, vec3 normal, vec3 direction, float max_distance, int first) {
	return cache_trace(world, normal, direction, max_distance, first, 0.0);
}
#endif // USE_HARDWARE_RAY_TRACING
