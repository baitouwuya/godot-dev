#define MAX_VIEWS 2
#define M_PI 3.14159265359
#define NORMAL_USED
#include "../scene_data_inc.glsl"
#include "../oct_inc.glsl"
#include "../forward_clustered/instance_data_inc.glsl"
#include "../forward_clustered/vertex_decode_inc.glsl"

layout(set = 0, binding = 0, std140) uniform SceneBlock {
	SceneData current;
	SceneData previous;
} scene;
layout(set = 0, binding = 2, std430) restrict readonly buffer InstanceBuffer {
	InstanceData data[];
} instances;

mat4 affine_matrix(mat3x4 rows) {
	return transpose(mat4(rows[0], rows[1], rows[2], vec4(0.0, 0.0, 0.0, 1.0)));
}

// Same operation order and split origins as the rigid clustered depth vertex.
mat4 rigid_model_view(mat4 model, InstanceData inst, bool previous) {
	mat4 view = affine_matrix(previous ? scene.previous.view_matrix : scene.current.view_matrix);
	mat4 modelview = view * model;
#ifdef USE_DOUBLE_PRECISION
	vec3 precision_lo = previous ? inst.prev_model_precision.xyz : inst.model_precision.xyz;
	vec3 view_lo = previous ? scene.previous.inv_view_precision.xyz : scene.current.inv_view_precision.xyz;
	mat4 inverse_view = affine_matrix(previous ? scene.previous.inv_view_matrix : scene.current.inv_view_matrix);
	vec3 unused;
	modelview[3].xyz = double_add_vec3(model[3].xyz, precision_lo, inverse_view[3].xyz, view_lo, unused);
	modelview[3].xyz = mat3(view) * modelview[3].xyz;
#endif
	return modelview;
}

vec4 rigid_clip(mat4 projection, mat4 modelview, vec3 vertex) {
	vec3 view_position = (modelview * vec4(vertex, 1.0)).xyz;
	return projection * vec4(view_position, 1.0);
}
