// HybridGPU::LightingPushConstant. Fullscreen passes are issued per eye.
layout(push_constant, std430) uniform LightingPushConstant {
	uint sample_index;
	uint flags;
	uint view_index;
	uint metadata_count;
	float max_trace_distance;
	uint sample_count;
	uint sc_packed_0;
	uint sc_packed_1;
} params;
