layout(set = 0, binding = 4, std430) restrict readonly buffer Indices {
	uint data[];
} indices;
layout(set = 0, binding = 5, std430) restrict readonly buffer Vertices {
	uint data[];
} vertices;

vec4 load_position(uvec4 surface, uint vertex) {
	if (bool(surface.w & 1u)) {
		uint offset = surface.x + 2u * vertex;
		return vec4(unpackUnorm2x16(vertices.data[offset]), unpackUnorm2x16(vertices.data[offset + 1u]));
	}
	uint offset = surface.x + 3u * vertex;
	return vec4(uintBitsToFloat(uvec3(vertices.data[offset], vertices.data[offset + 1u], vertices.data[offset + 2u])), 1.0);
}
