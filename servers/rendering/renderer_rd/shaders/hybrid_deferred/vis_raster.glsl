#[vertex]

#version 450

#VERSION_DEFINES

#include "vis_scene_inc.glsl"

#ifdef PULL_CORNERS
#include "vis_geometry_inc.glsl"
#include "vis_vertices_inc.glsl"
#ifdef ZERO_BASE_VERTEX
layout(set = 0, binding = 6, std430) restrict readonly buffer Commands {
	uint data[];
} commands;
#endif
layout(location = 0) flat out uint triangle;
#else
layout(location = 0) in vec4 vertex_angle_attrib;
#endif

layout(push_constant, std430) uniform Draw {
	uint owner;
	uint first_page;
	uint flip_back;
	uint command_word;
} params;

invariant gl_Position;

void main() {
	InstanceData inst = instances.data[params.owner];
#ifdef PULL_CORNERS
	// firstVertex aliases firstIndex in the compacted indirect command.
	Page page = pages.data[page_index(params.first_page)];
#ifdef ZERO_BASE_VERTEX
	// D3D12 SV_VertexID ignores StartVertexLocation (first_vertex_and_base_instance_mode = ZERO).
	uint first_index = params.command_word != 0xffffffffu ? commands.data[params.command_word] : page.first_index;
	uint corner = first_index + uint(gl_VertexIndex);
#else
	uint corner = uint(gl_VertexIndex);
#endif
	triangle = (corner - page.first_index) / 3u;
	vec4 vertex_angle_attrib = load_position(page.surface, indices.data[corner]);
#endif
	vec3 vertex = vertex_angle_attrib.xyz * inst.compressed_aabb_size_pad.xyz + inst.compressed_aabb_position_pad.xyz;
	mat4 modelview = rigid_model_view(affine_matrix(inst.transform), inst, false);
	gl_Position = rigid_clip(scene.current.projection_matrix, modelview, vertex);
}

#[fragment]

#version 450

#VERSION_DEFINES

#ifdef PULL_CORNERS
layout(location = 0) flat in uint triangle;
#endif
layout(location = 0) out uint visibility;

layout(push_constant, std430) uniform Draw {
	uint owner;
	uint first_page;
	uint flip_back;
	uint command_word;
} params;

void main() {
#ifndef PULL_CORNERS
	uint triangle = uint(gl_PrimitiveID);
#endif
	visibility = (params.first_page + triangle) | ((!gl_FrontFacing && params.flip_back != 0u) ? 0x80000000u : 0u);
}
