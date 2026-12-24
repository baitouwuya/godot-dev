// A page identifies one sorted draw and up to 65536 consecutive triangles.
// Carry into the next page handles large surfaces. Page zero is background.
struct Page {
	uint owner;
	uint bin;
	uint first_index;
	uint pad;
	uvec4 surface;
};

layout(set = 0, binding = 3, std430) restrict readonly buffer Pages {
	Page data[];
} pages;

uint page_index(uint vis) {
	return ((vis >> 16u) & 0x7fffu) - 1u;
}
