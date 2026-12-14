// HybridGPU::LightingFlags. Independent of material specialization bits.
const uint LIGHTING_RADIANCE = 1u << 0u;
const uint LIGHTING_NO_OMNI = 1u << 1u;
const uint LIGHTING_NO_SPOT = 1u << 2u;
const uint LIGHTING_NO_PROBES = 1u << 3u;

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
