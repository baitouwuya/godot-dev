#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

// Consecutive pairs can straddle instance boundaries. Retest keeps the
// original lanes so the same dense slot range works in both passes.
layout(local_size_x = 64) in;

struct Meshlet {
	vec4 sphere;
	uvec4 data;
};

struct Instance {
	mat3x4 model_view;
	mat3x4 previous_model_view;
	vec4 eye_cone;
	vec4 scale;
};

struct Draw {
	uint index_count;
	uint instance_count;
	uint first_index;
	int vertex_offset;
	uint first_instance;
};

layout(set = 0, binding = 0, std140) uniform Frame {
	mat4 projection;
	mat4 previous_projection;
	vec4 planes[6];
	vec4 viewport;
} frame;

layout(set = 0, binding = 1, std430) readonly restrict buffer Instances {
	Instance data[];
} instances;
layout(set = 0, binding = 2, std430) restrict buffer Commands {
	Draw data[];
} commands;
layout(set = 0, binding = 3, std430) writeonly restrict buffer Indices {
	uint data[];
} indices;
layout(set = 0, binding = 4) uniform texture2D hiz;

layout(set = 0, binding = 5, std430) restrict buffer Pending {
	uint data[];
} pending;
#ifndef RETEST
// Retest uses this buffer exclusively as an indirect dispatch input.
layout(set = 0, binding = 6, std430) restrict buffer Dispatches {
	uint data[];
} dispatches;
#endif

layout(set = 1, binding = 0, std430) readonly restrict buffer Descriptors {
	Meshlet data[];
} descriptors;
layout(set = 1, binding = 1, std430) readonly restrict buffer Source {
	uint data[];
} source_indices;

layout(push_constant, std430) uniform Params {
	uint first_slot;
	uint meshlets;
	uint first_pair;
	uint count;
	uint pending_offset;
	uint batch;
	uint history;
	uint test_depth;
} params;

bool outside_frustum(vec3 center, float radius) {
	for (int i = 0; i < 6; ++i) {
		if (dot(frame.planes[i], vec4(center, 1.0)) < -radius) {
			return true;
		}
	}
	return false;
}

bool back_facing(Meshlet meshlet, vec4 eye_cone) {
	vec4 cone = unpackSnorm4x8(meshlet.data.x);
	vec3 d = meshlet.sphere.xyz - eye_cone.xyz;
	return eye_cone.w != 0.0 && cone.w < 1.0 &&
			dot(d, cone.xyz * eye_cone.w) >= cone.w * length(d) + meshlet.sphere.w;
}

bool occluded(vec3 center, float radius, mat4 projection) {
	// Plane 5 is w-z (reverse-Z near). Never divide through the eye plane.
	if (dot(frame.planes[5], vec4(center, 1.0)) <= radius) {
		return false;
	}
	vec4 clip = projection * vec4(center, 1.0);
	mat4 rows = transpose(projection);
	vec2 extent = radius * vec2(length(rows[0].xyz), length(rows[1].xyz));
	float dw = radius * length(rows[3].xyz);
	if (clip.w <= dw) {
		return false;
	}
	// Bound both signs of x/y and both extremes of w, including off-axis projections.
	vec2 lo = min((clip.xy - extent) / (clip.w - dw), (clip.xy - extent) / (clip.w + dw));
	vec2 hi = max((clip.xy + extent) / (clip.w - dw), (clip.xy + extent) / (clip.w + dw));
	ivec2 size = textureSize(hiz, 0);
	vec2 origin = frame.viewport.xy;
	vec2 span = frame.viewport.zw;
	ivec2 first = ivec2(floor(origin + clamp(lo * 0.5 + 0.5, 0.0, 1.0) * span)) - 1;
	ivec2 last = ivec2(floor(origin + clamp(hi * 0.5 + 0.5, 0.0, 1.0) * span)) + 1;
	// Pad in full-resolution viewport pixels before mapping to mip zero.
	first = clamp(first >> 1, ivec2(0), size - 1);
	last = clamp(last >> 1, first, size - 1);

	// Inclusive integer bounds. 2^m >= length, so the endpoints differ by at most
	// one cell. Floor-sized odd mips fold their tail into the final cell.
	ivec2 delta = last - first;
	int mip = min(findMSB(max(delta.x, delta.y)) + 1, findMSB(max(size.x, size.y)));
	ivec2 limit = textureSize(hiz, mip) - 1;
	ivec2 a = min(first >> mip, limit);
	ivec2 b = min(last >> mip, limit);
	float z = min(min(texelFetch(hiz, a, mip).r, texelFetch(hiz, b, mip).r),
			min(texelFetch(hiz, ivec2(a.x, b.y), mip).r, texelFetch(hiz, ivec2(b.x, a.y), mip).r));
	vec4 nearest = projection * vec4(center + vec3(0.0, 0.0, radius), 1.0);
	return nearest.z / nearest.w < z - 0.00001;
}

shared uint counts[64];
shared uint starts[64];
shared uvec4 spans[64];

#ifdef RETEST
// Only the first disocclusion arms the refresh. Empty late draws leave
// every mip at zero workgroups without a GPU-to-CPU readback.
void enable_refresh() {
	uvec2 size = uvec2(textureSize(hiz, 0));
	if (atomicCompSwap(pending.data[0], 0u, (size.x + 7u) / 8u) != 0u) {
		return;
	}
	uint offset = 0u;
	for (;;) {
		pending.data[offset + 1u] = (size.y + 7u) / 8u;
		pending.data[offset + 2u] = 1u;
		if (max(size.x, size.y) == 1u) {
			break;
		}
		size = max(size >> 1u, uvec2(1u));
		offset += 3u;
		pending.data[offset] = (size.x + 7u) / 8u;
	}
}
#else
shared uint masks[2];
#endif

uint classify(uint slot, Meshlet meshlet) {
	Instance inst = instances.data[slot];
	vec4 point = vec4(meshlet.sphere.xyz, 1.0);
	vec3 center = point * inst.model_view;
	float radius = meshlet.sphere.w * inst.scale.x + 0.00001;
#ifdef RETEST
	// A warm queue already passed frustum and cone tests.
	if (params.history == 0u)
#endif
	{
		if (outside_frustum(center, radius) || back_facing(meshlet, inst.eye_cone)) {
			return 0u;
		}
	}
#ifdef RETEST
	if (params.test_depth != 0u && occluded(center, radius, frame.projection)) {
		return 0u;
	}
#else
	if (params.history != 0u) {
		vec3 prev = point * inst.previous_model_view;
		if (occluded(prev, meshlet.sphere.w * inst.scale.y + 0.00001, frame.previous_projection)) {
			uint lane = gl_LocalInvocationIndex;
			atomicOr(masks[lane >> 5u], 1u << (lane & 31u));
			return 0u;
		}
	}
#endif
	return 3u * meshlet.data.z;
}

uint reserve_indices(uint slot, uint count) {
	uint primary = 2u * slot;
	uint secondary = primary + 1u;
#ifdef RETEST
	if (params.history == 0u) {
		// Cold hardware G-buffer draws can reuse the consumed depth stream.
		primary = secondary;
	} else if (atomicAdd(commands.data[secondary].index_count, count) == 0u) {
		enable_refresh();
	}
#else
	if (params.history != 0u) {
		atomicAdd(commands.data[secondary].first_index, count);
	}
#endif
	// Warm late draws append to the early slice, growing the combined command.
	return commands.data[primary].first_index + atomicAdd(commands.data[primary].index_count, count);
}

void main() {
	uint lane = gl_LocalInvocationIndex;
	uint first = params.first_pair + gl_WorkGroupID.x * 64u;
	bool valid = gl_GlobalInvocationID.x < params.count;
#ifdef RETEST
	if (params.history != 0u) {
		uint offset = params.pending_offset + 3u * gl_WorkGroupID.x;
		first = pending.data[offset];
		valid = (pending.data[offset + 1u + (lane >> 5u)] & (1u << (lane & 31u))) != 0u;
	}
#else
	if (lane < 2u) {
		masks[lane] = 0u;
	}
#endif
	counts[lane] = 0u;
	barrier();

	uint first_slot = params.first_slot + first / params.meshlets;
	uvec4 span = uvec4(0u);
	if (valid) {
		uint slot = params.first_slot + (first + lane) / params.meshlets;
		Meshlet meshlet = descriptors.data[(first + lane) % params.meshlets];
		span.z = classify(slot, meshlet);
		if (span.z != 0u) {
			span.x = meshlet.data.y;
			span.w = slot - first_slot;
			span.y = atomicAdd(counts[span.w], span.z);
		}
	}
	spans[lane] = span;
	barrier();

#ifndef RETEST
	if (lane == 0u && (masks[0] | masks[1]) != 0u) {
		uint group = atomicAdd(dispatches.data[3u * params.batch], 1u);
		uint offset = params.pending_offset + 3u * group;
		pending.data[offset] = first;
		pending.data[offset + 1u] = masks[0];
		pending.data[offset + 2u] = masks[1];
	}
#endif
	if (counts[lane] != 0u) {
		starts[lane] = reserve_indices(first_slot + lane, counts[lane]);
	}
	barrier();

	// Copy contiguous runs in teams of eight instead of striding across
	// 64 different meshlets in each memory transaction.
	for (uint i = lane >> 3u; i < 64u; i += 8u) {
		uvec4 job = spans[i];
		for (uint j = lane & 7u; j < job.z; j += 8u) {
			indices.data[starts[job.w] + job.y + j] = source_indices.data[job.x + j];
		}
	}
}
