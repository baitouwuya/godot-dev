#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

layout(set = 0, binding = 0, std430) restrict buffer Bins {
	uvec4 data[]; // count, base, indirect row pitch, padding
} bins;

#ifdef PREFIX
layout(local_size_x = 1) in;
layout(set = 0, binding = 1, std430) restrict writeonly buffer Dispatches {
	uvec4 data[];
} dispatches;
layout(push_constant, std430) uniform Prefix {
	uint bin_count;
	uint group_limit;
} params;

void main() {
	uint base = 0u;
	for (uint i = 0u; i < params.bin_count; ++i) {
		uint count = bins.data[i].x;
		uint groups = (count + 63u) / 64u;
		// Span rows on devices with a 65535-group X limit (e.g. 4K).
		uint rows = groups == 0u ? 1u : 1u + (groups - 1u) / params.group_limit;
		uint columns = (groups + rows - 1u) / rows;
		dispatches.data[i] = uvec4(columns, rows, 1u, 0u);
		// Scatter rebuilds count as its cursor. DXIL indirect dispatches
		// cannot use NumWorkgroups to recover the row pitch.
		bins.data[i] = uvec4(0u, base, columns * 64u, 0u);
		base += count;
	}
}
#else
#include "vis_geometry_inc.glsl"
layout(local_size_x = 64) in;
layout(set = 0, binding = 1) uniform utexture2D visibility;
#ifdef SCATTER
layout(set = 0, binding = 4, std430) restrict writeonly buffer Pixels {
	uvec2 data[];
} pixels;

// Reserve one contiguous range per (tile, bin). Per-pixel global atomics
// would interleave different tiles and lose Morton order within a tile.
shared uint keys[64];
shared uint masks[128];
shared uint starts[64];
#else
layout(rgba8, set = 0, binding = 4) uniform restrict writeonly image2D normal_roughness;
#endif
layout(push_constant, std430) uniform Region {
	ivec2 origin;
	ivec2 size;
#ifndef SCATTER
	uint clear_background;
#endif
} region;

uint compact_bits(uint v) {
	return (v & 1u) | ((v >> 1u) & 2u) | ((v >> 2u) & 4u);
}

void main() {
	uint lane = gl_LocalInvocationIndex;
	ivec2 p = ivec2(gl_WorkGroupID.xy * 8u + uvec2(compact_bits(lane), compact_bits(lane >> 1u)));
	bool inside = all(lessThan(p, region.size));
	p += region.origin;
	uint vis = inside ? texelFetch(visibility, p, 0).r : 0u;
#ifndef SCATTER
	if (vis != 0u) {
		atomicAdd(bins.data[pages.data[page_index(vis)].bin].x, 1u);
	} else if (inside && region.clear_background != 0u) {
		// All-visibility views have no hardware prepass to clear sky normals.
		imageStore(normal_roughness, p, vec4(0.0));
	}
#else
	keys[lane] = 0u;
	masks[2u * lane] = 0u;
	masks[2u * lane + 1u] = 0u;
	barrier();
	uint bin = 0u;
	uint bucket = 0u;
	if (vis != 0u) {
		bin = pages.data[page_index(vis)].bin;
		bucket = bin & 63u;
		// At most 64 distinct bins for 64 lanes, so a slot always exists.
		for (;;) {
			uint key = atomicCompSwap(keys[bucket], 0u, bin + 1u);
			if (key == 0u || key == bin + 1u) {
				break;
			}
			bucket = (bucket + 1u) & 63u;
		}
		atomicOr(masks[2u * bucket + lane / 32u], 1u << (lane & 31u));
	}
	barrier();
	if (keys[lane] != 0u) {
		uint count = uint(bitCount(masks[2u * lane]) + bitCount(masks[2u * lane + 1u]));
		starts[lane] = atomicAdd(bins.data[keys[lane] - 1u].x, count);
	}
	barrier();
	if (vis != 0u) {
		uint lower = (1u << (lane & 31u)) - 1u;
		uint rank = uint(bitCount(masks[2u * bucket + lane / 32u] & lower));
		if (lane >= 32u) {
			rank += uint(bitCount(masks[2u * bucket]));
		}
		uint offset = bins.data[bin].y + starts[bucket] + rank;
		pixels.data[offset] = uvec2(uint(p.x) | (uint(p.y) << 16u), vis);
	}
#endif
}
#endif
