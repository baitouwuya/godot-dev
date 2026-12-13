#[compute]

#version 450

#VERSION_DEFINES

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(r32ui, set = 0, binding = 0) uniform writeonly uimage2D target;

void main() {
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	if (all(lessThan(pixel, imageSize(target)))) {
		imageStore(target, pixel, uvec4(0));
	}
}
