#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

// One workgroup owns one (instance, meshlet). Cooperate on contiguous index writes.
layout(local_size_x = 32, local_size_y = 1, local_size_z = 1) in;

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

#ifdef RETEST
// The dispatch buffer is exclusively INDIRECT_BUFFER_READ in this list.
layout(set = 0, binding = 5, std430) readonly restrict buffer Pending {
	uint data[];
} pending;
#else
layout(set = 0, binding = 5, std430) writeonly restrict buffer Pending {
	uint data[];
} pending;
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
	first = clamp(first, ivec2(0), size - 1);
	last = clamp(last, first, size - 1);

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

shared uint src;
shared uint dst;
shared uint count;

void classify() {
	uint pair = params.first_pair + gl_WorkGroupID.x;
#ifdef RETEST
	if (params.history != 0u) {
		pair = pending.data[params.pending_offset + gl_WorkGroupID.x];
	}
#endif
	uint slot = params.first_slot + pair / params.meshlets;
	Instance inst = instances.data[slot];
	Meshlet meshlet = descriptors.data[pair % params.meshlets];
	vec4 point = vec4(meshlet.sphere.xyz, 1.0);
	vec3 center = point * inst.model_view;
	float radius = meshlet.sphere.w * inst.scale.x + 0.00001;
#ifdef RETEST
	// The warm queue already passed these tests. Cold frames replay the same
	// predicate directly, without populating or dispatching a pending list.
	if (params.history == 0u)
#endif
	{
		if (outside_frustum(center, radius) || back_facing(meshlet, inst.eye_cone)) {
			return;
		}
	}

	uint primary = 2u * slot;
	uint secondary = primary + 1u;
	uint n = 3u * meshlet.data.z;
#ifdef RETEST
	if (params.test_depth != 0u && occluded(center, radius, frame.projection)) {
		return;
	}
	if (params.history == 0u) {
		// Early depth has consumed the slice. Repack it for the cold G-buffer.
		primary = secondary;
	} else {
		atomicAdd(commands.data[secondary].index_count, n);
	}
#else
	if (params.history != 0u) {
		vec3 prev = point * inst.previous_model_view;
		if (occluded(prev, meshlet.sphere.w * inst.scale.y + 0.00001, frame.previous_projection)) {
			uint index = atomicAdd(dispatches.data[3u * params.batch], 1u);
			pending.data[params.pending_offset + index] = pair;
			return;
		}
		// Every early corner moves the late slice's start forward by one.
		atomicAdd(commands.data[secondary].first_index, n);
	}
#endif
	// Early and pending partition the meshlets. Appending disocclusions grows
	// the same command into the complete G-buffer draw, within the source size.
	dst = commands.data[primary].first_index + atomicAdd(commands.data[primary].index_count, n);
	src = meshlet.data.y;
	count = n;
}

void main() {
	if (gl_LocalInvocationIndex == 0u) {
		count = 0u;
		classify();
	}
	barrier();
	for (uint i = gl_LocalInvocationIndex; i < count; i += gl_WorkGroupSize.x) {
		indices.data[dst + i] = source_indices.data[src + i];
	}
}
