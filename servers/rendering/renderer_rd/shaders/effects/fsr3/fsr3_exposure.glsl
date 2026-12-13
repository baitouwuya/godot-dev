#[compute]

#version 450

#VERSION_DEFINES

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;
layout(set = 0, binding = 0) uniform sampler2D average_luminance;
layout(r32f, set = 0, binding = 1) uniform writeonly image2D exposure;

layout(push_constant, std430) uniform Params {
	vec4 scale;
} params;

void main() {
	float luminance = texelFetch(average_luminance, ivec2(0), 0).r;
	// Match Godot's tonemap exposure convention. An absent/invalid measurement is neutral.
	float multiplier = (luminance > 0.0 && !isinf(luminance)) ? params.scale.x / luminance : 1.0;
	imageStore(exposure, ivec2(0), vec4(isinf(multiplier) ? 1.0 : multiplier));
}
