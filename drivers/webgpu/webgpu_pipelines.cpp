#include "webgpu_perf_stats.h"
#include "webgpu_shader_plan_cache.h"
#include "webgpu_shader_resources.h"

#include <algorithm>
#include <atomic>
#include <cmath>

using namespace godot::webgpu;

namespace godot::webgpu {
namespace {

std::atomic<uint32_t> pending_async_pipelines{ 0 };
std::mutex active_driver_mutex;
RenderingDeviceDriverWebGPU *active_driver = nullptr;

template <typename Create>
auto measure_pipeline_create(Create p_create, uint64_t &r_calls, double &r_ms) {
	if (webgpu_perf_stats.in_raf && webgpu_perf_init_owner()) {
		const double start_ms = emscripten_get_now();
		auto handle = p_create();
		r_ms += emscripten_get_now() - start_ms;
		r_calls++;
		return handle;
	}
	return p_create();
}

void apply_binding_specialization(CompileOptions &r_options, const std::vector<BindingSpecialization> &p_spec) {
	for (const auto &[key, kind, format] : p_spec) {
		switch (kind) {
			case BindingSpecialization::RAW_DEPTH: r_options.raw_depth.push_back(key); break;
			case BindingSpecialization::UNFILTERABLE_FLOAT: r_options.unfilterable_float.push_back(key); break;
			case BindingSpecialization::STORAGE_FORMAT: r_options.storage_formats[key] = format; break;
			case BindingSpecialization::ATOMIC_IMAGE: r_options.atomic_images[key] = format; break;
		}
	}
}

// Forward+ packs its runtime features into u32 IDs 0 and 1. ID 2 stays
// baked because its dead branches can reference Vulkan point builtins.
std::optional<CompileOptions> scene_override_options(const PipelineResource &p_pipeline,
		const CompileOptions &p_options) {
	if (p_options.subgroup_lowering != SubgroupLowering::CLUSTERED_SCENE ||
			p_pipeline.source->reflection.pipeline_type != Rdc::PIPELINE_TYPE_RASTERIZATION ||
			!p_options.specialization.empty() || !p_pipeline.source->immutable.empty()) {
		return std::nullopt;
	}
	CompileOptions options = p_options;
	bool has_override = false;
	for (const auto &value : p_pipeline.constants) {
		if (value.constant_id == 2 && value.type == Rdc::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_BOOL) {
			options.specialization[2] = uint32_t(value.bool_value);
		} else if (value.constant_id < 2 && value.type == Rdc::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_INT) {
			for (const auto &reflected : p_pipeline.source->reflection.specialization_constants) {
				if (reflected.constant_id == value.constant_id) {
					options.specialization[value.constant_id] = std::nullopt;
					has_override = true;
					break;
				}
			}
		} else {
			return std::nullopt;
		}
	}
	return has_override ? std::optional(std::move(options)) : std::nullopt;
}

template <typename StageState>
void set_scene_overrides(StageState &r_state, const StageOutput &p_stage,
		const std::vector<Rdc::PipelineSpecializationConstant> &p_values, std::array<WGPUConstantEntry, 2> &r_entries) {
	constexpr WGPUStringView keys[] = { { "0", 1 }, { "1", 1 } };
	for (uint32_t id : p_stage.override_ids) {
		DEV_ASSERT(id < std::size(keys) && r_state.constantCount < r_entries.size());
		const auto value = std::find_if(p_values.rbegin(), p_values.rend(),
				[id](const auto &p_value) { return p_value.constant_id == id; });
		if (value != p_values.rend()) {
			WGPUConstantEntry &entry = r_entries[r_state.constantCount++];
			entry.key = keys[id];
			entry.value = static_cast<double>(value->int_value);
		}
	}
	if (r_state.constantCount) {
		r_state.constants = r_entries.data();
	}
}

WGPUPrimitiveTopology topology(Rdc::RenderPrimitive p_primitive) {
	switch (p_primitive) {
		case Rdc::RENDER_PRIMITIVE_POINTS:
			return WGPUPrimitiveTopology_PointList;
		case Rdc::RENDER_PRIMITIVE_LINES:
			return WGPUPrimitiveTopology_LineList;
		case Rdc::RENDER_PRIMITIVE_LINESTRIPS:
			return WGPUPrimitiveTopology_LineStrip;
		case Rdc::RENDER_PRIMITIVE_TRIANGLES:
			return WGPUPrimitiveTopology_TriangleList;
		case Rdc::RENDER_PRIMITIVE_TRIANGLE_STRIPS:
		case Rdc::RENDER_PRIMITIVE_TRIANGLE_STRIPS_WITH_RESTART_INDEX:
			return WGPUPrimitiveTopology_TriangleStrip;
		default:
			return WGPUPrimitiveTopology_Undefined;
	}
}

WGPUStencilFaceState stencil_face(const Rdc::PipelineDepthStencilState::StencilOperationState &p_stencil) {
	constexpr WGPUStencilOperation op[] = { WGPUStencilOperation_Keep, WGPUStencilOperation_Zero, WGPUStencilOperation_Replace,
		WGPUStencilOperation_IncrementClamp, WGPUStencilOperation_DecrementClamp, WGPUStencilOperation_Invert,
		WGPUStencilOperation_IncrementWrap, WGPUStencilOperation_DecrementWrap };
	WGPUStencilFaceState face = WGPU_STENCIL_FACE_STATE_INIT;
	face.compare = compare_function(p_stencil.compare);
	face.failOp = op[p_stencil.fail];
	face.depthFailOp = op[p_stencil.depth_fail];
	face.passOp = op[p_stencil.pass];
	return face;
}

WGPUBlendComponent blend_component(Rdc::BlendFactor p_src, Rdc::BlendFactor p_dst, Rdc::BlendOperation p_op) {
	constexpr WGPUBlendFactor factors[] = { WGPUBlendFactor_Zero, WGPUBlendFactor_One, WGPUBlendFactor_Src, WGPUBlendFactor_OneMinusSrc,
		WGPUBlendFactor_Dst, WGPUBlendFactor_OneMinusDst, WGPUBlendFactor_SrcAlpha, WGPUBlendFactor_OneMinusSrcAlpha,
		WGPUBlendFactor_DstAlpha, WGPUBlendFactor_OneMinusDstAlpha, WGPUBlendFactor_Constant, WGPUBlendFactor_OneMinusConstant,
		WGPUBlendFactor_Constant, WGPUBlendFactor_OneMinusConstant, WGPUBlendFactor_SrcAlphaSaturated,
		WGPUBlendFactor_Src1, WGPUBlendFactor_OneMinusSrc1, WGPUBlendFactor_Src1Alpha, WGPUBlendFactor_OneMinusSrc1Alpha };
	constexpr WGPUBlendOperation ops[] = { WGPUBlendOperation_Add, WGPUBlendOperation_Subtract, WGPUBlendOperation_ReverseSubtract,
		WGPUBlendOperation_Min, WGPUBlendOperation_Max };
	WGPUBlendComponent out = WGPU_BLEND_COMPONENT_INIT;
	out.operation = ops[p_op];
	out.srcFactor = factors[p_src];
	out.dstFactor = factors[p_dst];
	if (p_op == Rdc::BLEND_OP_MINIMUM || p_op == Rdc::BLEND_OP_MAXIMUM) {
		out.srcFactor = out.dstFactor = WGPUBlendFactor_One; // Vulkan ignores factors for min/max; WebGPU requires One.
	}
	return out;
}

} // namespace

WGPURenderPipeline PipelineResource::render_variant(WGPUIndexFormat p_index) const {
	if (!is_strip || p_index == WGPUIndexFormat_Undefined) {
		return raster[0].get();
	}
	DEV_ASSERT(p_index == WGPUIndexFormat_Uint16 || p_index == WGPUIndexFormat_Uint32);
	return raster[p_index == WGPUIndexFormat_Uint16 ? 1 : 2].get();
}

} // namespace godot::webgpu

RDD::SamplerID RenderingDeviceDriverWebGPU::sampler_create(const SamplerState &p_sampler) {
	state->assert_owner();
	ERR_FAIL_COND_V_MSG(p_sampler.unnormalized_uvw, {}, "WebGPU samplers require normalized texture coordinates.");
	ERR_FAIL_COND_V_MSG(p_sampler.repeat_u >= SAMPLER_REPEAT_MODE_CLAMP_TO_BORDER ||
					p_sampler.repeat_v >= SAMPLER_REPEAT_MODE_CLAMP_TO_BORDER || p_sampler.repeat_w >= SAMPLER_REPEAT_MODE_CLAMP_TO_BORDER,
			{},
			"WebGPU does not support clamp-to-border or mirror-clamp-to-edge sampler addressing.");
	ERR_FAIL_COND_V_MSG(!std::isfinite(p_sampler.lod_bias) || !std::isfinite(p_sampler.min_lod) || !std::isfinite(p_sampler.max_lod),
			{}, "Sampler LOD bias and clamps must be finite.");
	if (p_sampler.lod_bias != 0.0f) {
		WARN_PRINT_ONCE("WebGPU does not support sampler LOD bias. Using an unbiased sampler.");
	}
	constexpr WGPUAddressMode addresses[] = { WGPUAddressMode_Repeat, WGPUAddressMode_MirrorRepeat, WGPUAddressMode_ClampToEdge };
	WGPUSamplerDescriptor desc = WGPU_SAMPLER_DESCRIPTOR_INIT;
	desc.addressModeU = addresses[p_sampler.repeat_u];
	desc.addressModeV = addresses[p_sampler.repeat_v];
	desc.addressModeW = addresses[p_sampler.repeat_w];
	desc.magFilter = p_sampler.mag_filter == SAMPLER_FILTER_LINEAR ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest;
	desc.minFilter = p_sampler.min_filter == SAMPLER_FILTER_LINEAR ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest;
	desc.mipmapFilter = p_sampler.mip_filter == SAMPLER_FILTER_LINEAR ? WGPUMipmapFilterMode_Linear : WGPUMipmapFilterMode_Nearest;
	desc.lodMinClamp = MAX(0.0f, p_sampler.min_lod);
	desc.lodMaxClamp = MAX(desc.lodMinClamp, p_sampler.max_lod);
	desc.compare = p_sampler.enable_compare ? compare_function(p_sampler.compare_op) : WGPUCompareFunction_Undefined;
	if (p_sampler.use_anisotropy) {
		ERR_FAIL_COND_V_MSG(!std::isfinite(p_sampler.anisotropy_max), {}, "Sampler maximum anisotropy must be finite.");
		// Clamp first, then round down to the integer anisotropy limit.
		desc.maxAnisotropy = static_cast<uint16_t>(std::clamp(p_sampler.anisotropy_max, 1.0f, float(MAX_SAMPLER_ANISOTROPY)));
		const bool all_linear = desc.magFilter == WGPUFilterMode_Linear && desc.minFilter == WGPUFilterMode_Linear &&
				desc.mipmapFilter == WGPUMipmapFilterMode_Linear;
		if (desc.maxAnisotropy > 1 && !all_linear) {
			WARN_PRINT_ONCE("WebGPU anisotropy requires all filters to be linear. Keeping the requested filters at 1x.");
			desc.maxAnisotropy = 1;
		}
	}
	auto sampler = std::make_shared<SamplerResource>();
	sampler->sampler.reset(wgpuDeviceCreateSampler(state->device.get(), &desc));
	ERR_FAIL_COND_V(!sampler->sampler, {});
	const bool linear = desc.magFilter == WGPUFilterMode_Linear || desc.minFilter == WGPUFilterMode_Linear || desc.mipmapFilter == WGPUMipmapFilterMode_Linear;
	sampler->type = p_sampler.enable_compare ? SamplerType::COMPARISON : linear ? SamplerType::FILTERING
																				: SamplerType::NON_FILTERING;
	if (sampler->type == SamplerType::FILTERING) {
		desc.magFilter = desc.minFilter = WGPUFilterMode_Nearest;
		desc.mipmapFilter = WGPUMipmapFilterMode_Nearest;
		desc.maxAnisotropy = 1;
		sampler->non_filtering.reset(wgpuDeviceCreateSampler(state->device.get(), &desc));
		ERR_FAIL_COND_V(!sampler->non_filtering, {});
	}
	return resource_id<SamplerID>(std::move(sampler));
}

void RenderingDeviceDriverWebGPU::sampler_free(SamplerID p_sampler) {
	state->assert_owner();
	free_id<SamplerResource>(p_sampler);
}

bool RenderingDeviceDriverWebGPU::sampler_is_format_supported_for_filter(DataFormat p_format, SamplerFilter p_filter) {
	const auto info = texture_format(*state, p_format, false);
	return info.valid() && (p_filter == SAMPLER_FILTER_NEAREST || info.sample_type == SampleType::FLOAT || info.sample_type == SampleType::DEPTH);
}

RDD::VertexFormatID RenderingDeviceDriverWebGPU::vertex_format_create(Span<VertexAttribute> p_attributes, const VertexAttributeBindingsMap &p_bindings) {
	std::map<uint32_t, VertexBinding> sorted;
	for (uint32_t i = 0; i < p_attributes.size(); ++i) {
		const VertexAttribute &src = p_attributes[i];
		const auto format = vertex_data_format(src.format);
		ERR_FAIL_COND_V_MSG(!format, {}, "WebGPU has no corresponding vertex attribute format.");
		const uint32_t index = src.binding == UINT32_MAX ? i : src.binding;
		VertexBinding &binding = sorted[index];
		binding.index = index;
		binding.layout = p_bindings[index];
		WGPUVertexAttribute attr = WGPU_VERTEX_ATTRIBUTE_INIT;
		attr.format = format;
		attr.offset = src.offset;
		attr.shaderLocation = src.location;
		binding.attributes.push_back(attr);
	}
	if (sorted.size() > state->limits.maxVertexBuffers || p_attributes.size() > state->limits.maxVertexAttributes) {
		ERR_FAIL_V_MSG({}, "Vertex format exceeds enabled WebGPU device limits.");
	}
	auto fmt = std::make_shared<VertexFormatResource>();
	for (auto &entry : sorted) {
		fmt->bindings.push_back(std::move(entry.second));
	}
	return resource_id<VertexFormatID>(std::move(fmt));
}

void RenderingDeviceDriverWebGPU::vertex_format_free(VertexFormatID p_format) {
	free_id<VertexFormatResource>(p_format);
}

RDD::PipelineID RenderingDeviceDriverWebGPU::compute_pipeline_create(ShaderID p_shader, VectorView<PipelineSpecializationConstant> p_constants) {
	// Store only a CPU recipe; the device object is realized asynchronously in prewarm or at first dispatch.
	auto pipeline = std::make_shared<PipelineResource>();
	pipeline->source = resource<ShaderResource>(p_shader);
	for (uint32_t i = 0; i < p_constants.size(); ++i) {
		pipeline->constants.push_back(p_constants[i]);
	}
	const auto known_spec = snapshot_specialization(*pipeline->source);
	if (!known_spec.empty()) {
		CompileOptions opts = pipeline->source->options;
		apply_binding_specialization(opts, known_spec);
		schedule_shader_prepare_with_options(p_shader, p_constants, opts);
	} else {
		schedule_shader_prepare(p_shader, p_constants);
	}
	pipeline->create = [this](PipelineResource &r_variant, const ShaderVariant &p_shader) {
		WGPUComputePipelineDescriptor desc = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
		desc.label = wg_string(r_variant.label);
		desc.layout = p_shader.layout.get();
		desc.compute.module = p_shader.modules[static_cast<size_t>(Stage::COMPUTE)].get();
		desc.compute.entryPoint = wg_string(p_shader.stage(Stage::COMPUTE).entry_point);
		auto &work = webgpu_perf_stats.frame.work;
		r_variant.compute.reset(measure_pipeline_create([&]() { return wgpuDeviceCreateComputePipeline(state->device.get(), &desc); }, work.compute_pso_calls, work.compute_pso_ms));
		return bool(r_variant.compute);
	};
	struct AsyncComputeTicket {
		DeviceLease state;
		std::weak_ptr<PipelineResource> recipe;
		std::shared_ptr<PipelineResource> gpu;
		CompileKey key;
		std::vector<BindingSpecialization> spec;
	};
	pipeline->create_async = [this](const std::shared_ptr<PipelineResource> &p_recipe,
									 const std::shared_ptr<PipelineResource> &p_gpu,
									 const std::shared_ptr<ShaderVariant> &p_shader,
									 const std::vector<BindingSpecialization> &p_spec) {
		WGPUComputePipelineDescriptor desc = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
		desc.label = wg_string(p_gpu->label);
		desc.layout = p_shader->layout.get();
		desc.compute.module = p_shader->modules[static_cast<size_t>(Stage::COMPUTE)].get();
		desc.compute.entryPoint = wg_string(p_shader->stage(Stage::COMPUTE).entry_point);
		auto on_done = [](WGPUCreatePipelineAsyncStatus p_status, WGPUComputePipeline p_pipeline, WGPUStringView, void *p_userdata1, void *) {
			std::unique_ptr<AsyncComputeTicket> t(static_cast<AsyncComputeTicket *>(p_userdata1));
			t->state->assert_owner();
			pending_async_pipelines.fetch_sub(1, std::memory_order_acq_rel);
			if (webgpu_perf_is_enabled()) {
				webgpu_perf_stats.window.sum.async_pso_done++;
			}
			if (p_status == WGPUCreatePipelineAsyncStatus_Success && p_pipeline) {
				t->gpu->compute.reset(p_pipeline);
				if (auto recipe = t->recipe.lock()) {
					auto it = recipe->variants.try_emplace(t->key, t->gpu).first;
					if (t->spec.empty()) {
						if (!recipe->default_variant) {
							recipe->default_variant = it->second;
						}
					} else {
						recipe->specialized_variants.try_emplace(t->spec, it->second);
					}
					if (recipe->async_spec == t->spec) {
						recipe->async_state = PipelineAsyncState::READY;
					}
				}
			} else {
				if (p_pipeline) {
					wgpuComputePipelineRelease(p_pipeline);
				}
				if (auto recipe = t->recipe.lock()) {
					if (recipe->async_spec == t->spec) {
						recipe->async_state = PipelineAsyncState::FAILED;
					}
				}
			}
		};
		WGPUCreateComputePipelineAsyncCallbackInfo cb = WGPU_CREATE_COMPUTE_PIPELINE_ASYNC_CALLBACK_INFO_INIT;
		cb.mode = WGPUCallbackMode_AllowSpontaneous;
		cb.callback = on_done;
		cb.userdata1 = new AsyncComputeTicket{ state, p_recipe, p_gpu, p_shader->prepared->key, p_spec };
		pending_async_pipelines.fetch_add(1, std::memory_order_acq_rel);
		wgpuDeviceCreateComputePipelineAsync(state->device.get(), &desc, cb);
		if (webgpu_perf_stats.in_raf && webgpu_perf_is_enabled()) {
			webgpu_perf_stats.frame.work.async_pso_kicks++;
		}
		return true;
	};
	enqueue_pipeline_prewarm(pipeline);
	return resource_id<PipelineID>(std::move(pipeline));
}

RDD::PipelineID RenderingDeviceDriverWebGPU::render_pipeline_create(ShaderID p_shader, VertexFormatID p_format, RenderPrimitive p_primitive,
		PipelineRasterizationState p_raster, PipelineMultisampleState p_msaa, PipelineDepthStencilState p_depth,
		PipelineColorBlendState p_blend, VectorView<int32_t> p_colors, BitField<PipelineDynamicStateFlags> p_dynamic,
		RenderPassID p_pass, uint32_t p_subpass, VectorView<PipelineSpecializationConstant> p_constants) {
	// Pipeline precaching may run on a worker. No WebGPU objects are created here.
	const auto &pass = *resource<RenderPassLayout>(p_pass);
	const auto &subpass = pass.subpasses[p_subpass];
	auto pipeline = std::make_shared<PipelineResource>();
	WGPURenderPipelineDescriptor desc = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
	desc.primitive.topology = topology(p_primitive);
	ERR_FAIL_COND_V_MSG(desc.primitive.topology == WGPUPrimitiveTopology_Undefined || p_raster.wireframe || p_raster.discard_primitives ||
					p_raster.line_width != 1.0f || p_msaa.enable_alpha_to_one || p_msaa.enable_sample_shading || p_depth.enable_depth_range || p_blend.enable_logic_op ||
					p_dynamic.has_flag(DYNAMIC_STATE_LINE_WIDTH) || p_dynamic.has_flag(DYNAMIC_STATE_DEPTH_BIAS) || p_dynamic.has_flag(DYNAMIC_STATE_DEPTH_BOUNDS) ||
					p_dynamic.has_flag(DYNAMIC_STATE_STENCIL_COMPARE_MASK) || p_dynamic.has_flag(DYNAMIC_STATE_STENCIL_WRITE_MASK),
			{}, "This fixed-function state has no equivalent WebGPU pipeline state.");
	ERR_FAIL_COND_V(p_raster.enable_depth_clamp && !state->has(WGPUFeatureName_DepthClipControl), {});
	desc.primitive.unclippedDepth = p_raster.enable_depth_clamp;
	desc.primitive.frontFace = (p_raster.front_face == POLYGON_FRONT_FACE_CLOCKWISE) ? WGPUFrontFace_CW : WGPUFrontFace_CCW;
	constexpr WGPUCullMode culling[] = { WGPUCullMode_None, WGPUCullMode_Front, WGPUCullMode_Back };
	desc.primitive.cullMode = culling[p_raster.cull_mode];
	desc.multisample.count = 1u << p_msaa.sample_count;
	pipeline->sample_count = desc.multisample.count;
	ERR_FAIL_COND_V(desc.multisample.count != 1 && desc.multisample.count != 4, {});
	desc.multisample.alphaToCoverageEnabled = p_msaa.enable_alpha_to_coverage;
	if (!p_msaa.sample_mask.is_empty()) {
		desc.multisample.mask = p_msaa.sample_mask[0];
	}
	pipeline->synthetic_attachment = pass.requires_synthetic_target(p_subpass);
	WGPUDepthStencilState depth = WGPU_DEPTH_STENCIL_STATE_INIT;
	const uint32_t depth_index = subpass.depth_stencil_reference.attachment;
	if (depth_index != AttachmentReference::UNUSED) {
		const auto format = texture_format(*state, pass.attachments[depth_index].format, false);
		ERR_FAIL_COND_V(!format.valid() || (!format.depth && !format.stencil), {});
		depth.format = format.format;
		if (format.depth) {
			depth.depthCompare = p_depth.enable_depth_test ? compare_function(p_depth.depth_compare_operator) : WGPUCompareFunction_Always;
			depth.depthWriteEnabled = p_depth.enable_depth_write ? WGPUOptionalBool_True : WGPUOptionalBool_False;
		}
		if (p_raster.depth_bias_enabled) {
			ERR_FAIL_COND_V(std::round(p_raster.depth_bias_constant_factor) != p_raster.depth_bias_constant_factor, {});
			depth.depthBias = p_raster.depth_bias_constant_factor;
			depth.depthBiasSlopeScale = p_raster.depth_bias_slope_factor;
			depth.depthBiasClamp = p_raster.depth_bias_clamp;
		}
		if (p_depth.enable_stencil) {
			ERR_FAIL_COND_V_MSG(!format.stencil || p_depth.front_op.compare_mask != p_depth.back_op.compare_mask ||
							p_depth.front_op.write_mask != p_depth.back_op.write_mask || p_depth.front_op.reference != p_depth.back_op.reference,
					{},
					"WebGPU stencil masks and reference are shared across both faces.");
			depth.stencilFront = stencil_face(p_depth.front_op);
			depth.stencilBack = stencil_face(p_depth.back_op);
			depth.stencilReadMask = p_depth.front_op.compare_mask;
			depth.stencilWriteMask = p_depth.front_op.write_mask;
			pipeline->stencil_reference = p_depth.front_op.reference;
			pipeline->dynamic_stencil_reference = p_dynamic.has_flag(DYNAMIC_STATE_STENCIL_REFERENCE);
		}
		desc.depthStencil = &depth;
	}
	std::vector<WGPUColorTargetState> targets(pipeline->synthetic_attachment ? 1 : subpass.color_references.size());
	std::vector<WGPUBlendState> blends(targets.size());
	bool use_constant_alpha = false, use_constant_color = false;
	for (size_t i = 0; i < targets.size(); ++i) {
		WGPUColorTargetState &target = targets[i];
		target = WGPU_COLOR_TARGET_STATE_INIT;
		if (pipeline->synthetic_attachment) {
			target.format = WGPUTextureFormat_R8Unorm;
			target.writeMask = WGPUColorWriteMask_None;
			continue;
		}
		const uint32_t color_index = subpass.color_references[i].attachment;
		if (color_index == AttachmentReference::UNUSED) {
			target.writeMask = WGPUColorWriteMask_None;
			continue;
		}
		const auto info = texture_format(*state, pass.attachments[color_index].format, false);
		ERR_FAIL_COND_V(!info.valid() || !info.renderable || info.depth || info.stencil, {});
		target.format = info.format;
		const auto &blend = p_blend.attachments[i];
		target.writeMask = (blend.write_r ? WGPUColorWriteMask_Red : 0) | (blend.write_g ? WGPUColorWriteMask_Green : 0) |
				(blend.write_b ? WGPUColorWriteMask_Blue : 0) | (blend.write_a ? WGPUColorWriteMask_Alpha : 0);
		if (blend.enable_blend) {
			for (const auto factor : { blend.src_color_blend_factor, blend.dst_color_blend_factor }) {
				use_constant_alpha |= factor == BLEND_FACTOR_CONSTANT_ALPHA || factor == BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
				use_constant_color |= factor == BLEND_FACTOR_CONSTANT_COLOR || factor == BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
			}
			blends[i].color = blend_component(blend.src_color_blend_factor, blend.dst_color_blend_factor, blend.color_blend_op);
			blends[i].alpha = blend_component(blend.src_alpha_blend_factor, blend.dst_alpha_blend_factor, blend.alpha_blend_op);
			target.blend = &blends[i];
		}
	}
	ERR_FAIL_COND_V_MSG(use_constant_alpha && use_constant_color, {}, "WebGPU cannot apply both constant RGB and constant-alpha factors to RGB.");
	pipeline->blend_constant = use_constant_alpha ? Color(p_blend.blend_constant.a, p_blend.blend_constant.a, p_blend.blend_constant.a, p_blend.blend_constant.a) : p_blend.blend_constant;
	pipeline->source = resource<ShaderResource>(p_shader);
	for (uint32_t i = 0; i < p_constants.size(); ++i) {
		pipeline->constants.push_back(p_constants[i]);
	}
	const auto known_spec = snapshot_specialization(*pipeline->source);
	CompileOptions schedule_opts = pipeline->source->options;
	if (!known_spec.empty()) {
		apply_binding_specialization(schedule_opts, known_spec);
	}
	if (auto candidate = scene_override_options(*pipeline, schedule_opts)) {
		schedule_shader_prepare_options(p_shader, *candidate);
	} else if (!known_spec.empty()) {
		schedule_shader_prepare_with_options(p_shader, p_constants, schedule_opts);
	} else {
		schedule_shader_prepare(p_shader, p_constants);
	}
	const auto vertex_format = p_format ? resource<VertexFormatResource>(p_format) : nullptr;
	std::vector<WGPUVertexBufferLayout> vertex_layouts;
	if (vertex_format) {
		for (const auto &binding : vertex_format->bindings) {
			WGPUVertexBufferLayout layout = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
			layout.arrayStride = binding.layout.stride;
			layout.stepMode = binding.layout.frequency == VERTEX_FREQUENCY_INSTANCE ? WGPUVertexStepMode_Instance : WGPUVertexStepMode_Vertex;
			layout.attributeCount = binding.attributes.size();
			layout.attributes = binding.attributes.data();
			vertex_layouts.push_back(layout);
			pipeline->vertex_bindings.push_back(binding.index);
		}
	}
	pipeline->is_strip = desc.primitive.topology == WGPUPrimitiveTopology_LineStrip || desc.primitive.topology == WGPUPrimitiveTopology_TriangleStrip;
	std::vector<bool> has_blend;
	for (auto &target : targets) {
		has_blend.push_back(target.blend != nullptr);
		target.blend = nullptr;
	}
	const bool has_depth = desc.depthStencil != nullptr;
	desc.depthStencil = nullptr;
	struct AsyncRenderTicket {
		DeviceLease state;
		std::weak_ptr<PipelineResource> recipe;
		std::shared_ptr<PipelineResource> gpu;
		CompileKey key;
		std::vector<BindingSpecialization> spec;
		uint32_t remaining = 0;
		bool failed = false;
	};
	struct AsyncRenderSlot {
		std::shared_ptr<AsyncRenderTicket> ticket;
		uint32_t slot = 0;
	};
	struct RenderRecipeData {
		WGPURenderPipelineDescriptor desc;
		WGPUDepthStencilState depth;
		bool has_depth = false;
		std::shared_ptr<VertexFormatResource> vertex_format;
		std::vector<WGPUVertexBufferLayout> vertex_layouts;
		std::vector<WGPUColorTargetState> targets;
		std::vector<bool> has_blend;
		std::vector<WGPUBlendState> blends;
	};
	auto recipe_data = std::make_shared<RenderRecipeData>(RenderRecipeData{
			desc, depth, has_depth, vertex_format, std::move(vertex_layouts), std::move(targets), std::move(has_blend), std::move(blends) });

	auto build_render_desc = [](const RenderRecipeData &p_data, PipelineResource &r_variant, const ShaderVariant &p_shader,
									 WGPURenderPipelineDescriptor &r_info, WGPUFragmentState &r_fragment,
									 std::vector<WGPUColorTargetState> &r_color_targets,
									 std::array<WGPUConstantEntry, 2> &r_vertex_constants,
									 std::array<WGPUConstantEntry, 2> &r_fragment_constants) -> bool {
		r_info = p_data.desc;
		r_info.label = wg_string(r_variant.label);
		r_info.depthStencil = p_data.has_depth ? &p_data.depth : nullptr;
		r_info.layout = p_shader.layout.get();
		r_info.vertex.module = p_shader.modules[static_cast<size_t>(Stage::VERTEX)].get();
		const StageOutput &vertex = p_shader.stage(Stage::VERTEX);
		r_info.vertex.entryPoint = wg_string(vertex.entry_point);
		set_scene_overrides(r_info.vertex, vertex, r_variant.constants, r_vertex_constants);
		r_info.vertex.bufferCount = p_data.vertex_layouts.size();
		r_info.vertex.buffers = p_data.vertex_layouts.data(); // Attribute arrays are owned by vertex_format.
		r_color_targets = p_data.targets;
		for (size_t i = 0; i < r_color_targets.size(); ++i) {
			r_color_targets[i].blend = p_data.has_blend[i] ? &p_data.blends[i] : nullptr;
		}
		r_fragment = WGPU_FRAGMENT_STATE_INIT;
		if (p_shader.modules[static_cast<size_t>(Stage::FRAGMENT)]) {
			r_fragment.module = p_shader.modules[static_cast<size_t>(Stage::FRAGMENT)].get();
			const StageOutput &fragment_stage = p_shader.stage(Stage::FRAGMENT);
			r_fragment.entryPoint = wg_string(fragment_stage.entry_point);
			set_scene_overrides(r_fragment, fragment_stage, r_variant.constants, r_fragment_constants);
			r_fragment.targetCount = r_color_targets.size();
			r_fragment.targets = r_color_targets.data();
			r_info.fragment = &r_fragment;
		} else {
			ERR_FAIL_COND_V(!r_color_targets.empty(), false);
		}
		return true;
	};

	pipeline->create = [this, recipe_data, build_render_desc](PipelineResource &r_variant, const ShaderVariant &p_shader) {
		ERR_FAIL_COND_V(recipe_data->vertex_layouts.size() + p_shader.groups.size() > state->limits.maxBindGroupsPlusVertexBuffers, false);
		WGPURenderPipelineDescriptor info{};
		WGPUFragmentState fragment{};
		std::vector<WGPUColorTargetState> color_targets;
		std::array<WGPUConstantEntry, 2> vertex_constants{};
		std::array<WGPUConstantEntry, 2> fragment_constants{};
		if (!build_render_desc(*recipe_data, r_variant, p_shader, info, fragment, color_targets, vertex_constants, fragment_constants)) {
			return false;
		}
		constexpr WGPUIndexFormat index_formats[] = { WGPUIndexFormat_Undefined, WGPUIndexFormat_Uint16, WGPUIndexFormat_Uint32 };
		const uint32_t variant_count = r_variant.is_strip ? std::size(index_formats) : 1;
		auto &work = webgpu_perf_stats.frame.work;
		for (uint32_t i = 0; i < variant_count; ++i) {
			info.primitive.stripIndexFormat = index_formats[i];
			r_variant.raster[i].reset(measure_pipeline_create([&]() { return wgpuDeviceCreateRenderPipeline(state->device.get(), &info); }, work.render_pso_calls, work.render_pso_ms));
			ERR_FAIL_COND_V(!r_variant.raster[i], false);
		}
		return true;
	};

	pipeline->create_async = [this, recipe_data, build_render_desc](const std::shared_ptr<PipelineResource> &p_recipe,
									 const std::shared_ptr<PipelineResource> &p_gpu, const std::shared_ptr<ShaderVariant> &p_shader,
									 const std::vector<BindingSpecialization> &p_spec) {
		ERR_FAIL_COND_V(recipe_data->vertex_layouts.size() + p_shader->groups.size() > state->limits.maxBindGroupsPlusVertexBuffers, false);
		WGPURenderPipelineDescriptor info{};
		WGPUFragmentState fragment{};
		std::vector<WGPUColorTargetState> color_targets;
		std::array<WGPUConstantEntry, 2> vertex_constants{};
		std::array<WGPUConstantEntry, 2> fragment_constants{};
		if (!build_render_desc(*recipe_data, *p_gpu, *p_shader, info, fragment, color_targets, vertex_constants, fragment_constants)) {
			return false;
		}
		constexpr WGPUIndexFormat index_formats[] = { WGPUIndexFormat_Undefined, WGPUIndexFormat_Uint16, WGPUIndexFormat_Uint32 };
		const uint32_t variant_count = p_gpu->is_strip ? std::size(index_formats) : 1;
		auto ticket = std::make_shared<AsyncRenderTicket>(AsyncRenderTicket{
				state,
				p_recipe,
				p_gpu,
				p_shader->prepared->key,
				p_spec,
				variant_count,
				false,
		});
		auto on_done = [](WGPUCreatePipelineAsyncStatus p_status, WGPURenderPipeline p_pipeline, WGPUStringView, void *p_userdata1, void *) {
			std::unique_ptr<AsyncRenderSlot> slot(static_cast<AsyncRenderSlot *>(p_userdata1));
			auto &t = *slot->ticket;
			t.state->assert_owner();
			if (p_status == WGPUCreatePipelineAsyncStatus_Success && p_pipeline) {
				t.gpu->raster[slot->slot].reset(p_pipeline);
			} else {
				if (p_pipeline) {
					wgpuRenderPipelineRelease(p_pipeline);
				}
				t.failed = true;
			}
			if (--t.remaining == 0) {
				pending_async_pipelines.fetch_sub(1, std::memory_order_acq_rel);
				if (webgpu_perf_is_enabled()) {
					webgpu_perf_stats.window.sum.async_pso_done++;
				}
				if (auto recipe = t.recipe.lock()) {
					if (!t.failed) {
						auto it = recipe->variants.try_emplace(t.key, t.gpu).first;
						if (t.spec.empty()) {
							if (!recipe->default_variant) {
								recipe->default_variant = it->second;
							}
						} else {
							recipe->specialized_variants.try_emplace(t.spec, it->second);
						}
						if (recipe->async_spec == t.spec) {
							recipe->async_state = PipelineAsyncState::READY;
						}
					} else if (recipe->async_spec == t.spec) {
						recipe->async_state = PipelineAsyncState::FAILED;
					}
				}
			}
		};
		pending_async_pipelines.fetch_add(1, std::memory_order_acq_rel);
		for (uint32_t i = 0; i < variant_count; ++i) {
			info.primitive.stripIndexFormat = index_formats[i];
			WGPUCreateRenderPipelineAsyncCallbackInfo cb = WGPU_CREATE_RENDER_PIPELINE_ASYNC_CALLBACK_INFO_INIT;
			cb.mode = WGPUCallbackMode_AllowSpontaneous;
			cb.callback = on_done;
			cb.userdata1 = new AsyncRenderSlot{ ticket, i };
			wgpuDeviceCreateRenderPipelineAsync(state->device.get(), &info, cb);
		}
		if (webgpu_perf_stats.in_raf && webgpu_perf_is_enabled()) {
			webgpu_perf_stats.frame.work.async_pso_kicks++;
		}
		return true;
	};
	if (webgpu_perf_is_enabled()) {
		pipeline->perf_late_recipe = webgpu_perf_first_frame_started.load(std::memory_order_relaxed);
	}
	enqueue_pipeline_prewarm(pipeline);
	return resource_id<PipelineID>(std::move(pipeline));
}

std::shared_ptr<PipelineResource> RenderingDeviceDriverWebGPU::materialize_pipeline(PipelineResource &r_pipeline, const LogicalUniformSets &p_sets) {
	auto &specialization = r_pipeline.specialization_key;
	specialization.clear();
	const auto &used_sets = r_pipeline.source->reflection.uniform_sets;
	for (uint32_t index = 0; index < p_sets.size() && index < used_sets.size(); ++index) {
		const auto &set = p_sets[index];
		// RenderingDevice can leave higher logical slots stale across shorter layouts.
		// A folded physical group number is not a logical set number.
		if (set && !set->specialization.empty() && !used_sets[index].is_empty()) {
			specialization.insert(specialization.end(), set->specialization.begin(), set->specialization.end());
		}
	}
	if (specialization.empty() && r_pipeline.default_variant) {
		return r_pipeline.default_variant;
	}
	if (!specialization.empty()) {
		const auto found = r_pipeline.specialized_variants.find(specialization);
		if (found != r_pipeline.specialized_variants.end()) {
			return found->second;
		}
	}
	std::optional<CompileOptions> overrides;
	if (!specialization.empty()) {
		record_specialization(*r_pipeline.source, specialization);
		// The current draw needs its own variant now. Siblings can use the newly
		// observed binding formats on the next nonblocking owner-thread pump.
		auto &waiters = r_pipeline.source->binding_waiters;
		for (auto &weak : waiters) {
			if (auto sibling = weak.lock(); sibling && sibling.get() != &r_pipeline) {
				enqueue_pipeline_prewarm(sibling);
			}
		}
		waiters.clear();
		overrides.emplace(r_pipeline.source->options);
		apply_binding_specialization(*overrides, specialization);
	}
	const CompileOptions &options = overrides ? *overrides : r_pipeline.source->options;
	std::shared_ptr<ShaderVariant> variant;
	if (auto candidate = scene_override_options(r_pipeline, options)) {
		// realize_shader() owns CompileKey normalization, including immutable
		// sampler identities. Avoid probing the raw candidate with a mismatched key.
		variant = realize_shader(r_pipeline.source, {}, *candidate);
	}
	if (!variant) {
		const VectorView<PipelineSpecializationConstant> constants(r_pipeline.constants.data(), r_pipeline.constants.size());
		variant = realize_shader(r_pipeline.source, constants, options);
	}
	godot::webgpu_shader_plan_cache::flush_pending_writes();
	if (!variant) {
		return {};
	}
	const auto &key = variant->prepared->key;
	auto it = r_pipeline.variants.find(key);
	if (it == r_pipeline.variants.end()) {
		auto gpu = std::make_shared<PipelineResource>();
		gpu->shader = variant;
		gpu->vertex_bindings = r_pipeline.vertex_bindings;
		gpu->is_strip = r_pipeline.is_strip;
		gpu->label = r_pipeline.label;
		// Each recipe owns its own constants and GPU pipelines even when the
		// realized shader module is shared by several recipes.
		if (std::any_of(variant->prepared->plan.stages.begin(), variant->prepared->plan.stages.end(),
					[](const auto &p_stage) { return !p_stage.override_ids.empty(); })) {
			gpu->constants = r_pipeline.constants;
		}
		auto &work = webgpu_perf_stats.frame.work;
		const bool measure = webgpu_perf_stats.in_raf && webgpu_perf_is_enabled();
		const uint64_t before = measure ? work.render_pso_calls : 0;
		ERR_FAIL_COND_V(!r_pipeline.create(*gpu, *variant), {});
		if (measure) {
			// Independent dimensions, not a partition. Count actual WebGPU calls
			// (a strip recipe creates three index-format variants).
			const uint64_t calls = work.render_pso_calls - before;
			work.rpso_late += r_pipeline.perf_late_recipe ? calls : 0;
			work.rpso_queued += r_pipeline.prewarm_state == PipelinePrewarmState::QUEUED ? calls : 0;
			work.rpso_image += r_pipeline.prewarm_state == PipelinePrewarmState::WAITING_FOR_BINDINGS ? calls : 0;
			if (r_pipeline.async_state != PipelineAsyncState::NONE && r_pipeline.async_spec != specialization) {
				work.rpso_spec += calls;
			} else if (r_pipeline.async_state == PipelineAsyncState::PENDING) {
				work.rpso_inflight += calls;
			}
		}
		it = r_pipeline.variants.emplace(key, std::move(gpu)).first;
	}
	if (specialization.empty()) {
		r_pipeline.default_variant = it->second;
	} else {
		r_pipeline.specialized_variants.emplace(specialization, it->second);
		if (r_pipeline.prewarm_state == PipelinePrewarmState::WAITING_FOR_BINDINGS) {
			r_pipeline.prewarm_state = PipelinePrewarmState::DEQUEUED;
		}
	}
	return it->second;
}

void RenderingDeviceDriverWebGPU::pipeline_free(PipelineID p_pipeline) {
	state->assert_owner();
	const auto &pipeline = resource<PipelineResource>(p_pipeline);
	if (pipeline->prewarm_state == PipelinePrewarmState::WAITING_FOR_BINDINGS) {
		// A never-used shader can outlive many generations of pipeline recipes.
		auto &waiters = pipeline->source->binding_waiters;
		waiters.erase(std::remove_if(waiters.begin(), waiters.end(), [&](const auto &p_weak) {
			return p_weak.expired() || p_weak.lock() == pipeline;
		}), waiters.end());
	}
	free_id<PipelineResource>(p_pipeline);
}

std::vector<BindingSpecialization> RenderingDeviceDriverWebGPU::snapshot_specialization(const ShaderResource &p_shader) const {
	std::lock_guard<std::mutex> lock(specialization_mutex);
	return effective_specialization(p_shader);
}

const std::vector<BindingSpecialization> &RenderingDeviceDriverWebGPU::effective_specialization(const ShaderResource &p_shader) const {
	if (!p_shader.last_specialization.empty()) {
		return p_shader.last_specialization;
	}
	// Seed the common Forward+ opaque depth bindings. This is only a prewarm
	// hint: materialization still derives the exact key from the bound sets.
	if (p_shader.options.subgroup_lowering == SubgroupLowering::CLUSTERED_SCENE &&
			p_shader.reflection.uniform_sets.size() > 1 && !p_shader.reflection.uniform_sets[1].is_empty()) {
		if (!clustered_scene_specialization.empty()) {
			return clustered_scene_specialization;
		}
		static const std::vector<BindingSpecialization> depth_bindings = {
			{ { 1, 5, 0, Role::TEXTURE }, BindingSpecialization::RAW_DEPTH, 0 },
			{ { 1, 6, 0, Role::TEXTURE }, BindingSpecialization::RAW_DEPTH, 0 },
			{ { 1, 24, 0, Role::TEXTURE }, BindingSpecialization::RAW_DEPTH, 0 },
		};
		return depth_bindings;
	}
	return p_shader.last_specialization;
}

void RenderingDeviceDriverWebGPU::record_specialization(ShaderResource &r_shader, const std::vector<BindingSpecialization> &p_spec) {
	state->assert_owner();
	std::lock_guard<std::mutex> lock(specialization_mutex);
	if (r_shader.last_specialization != p_spec) {
		r_shader.last_specialization = p_spec;
	}
	if (r_shader.options.subgroup_lowering != SubgroupLowering::CLUSTERED_SCENE ||
			r_shader.reflection.uniform_sets.size() <= 1 || r_shader.reflection.uniform_sets[1].is_empty()) {
		return;
	}
	// Capture the opaque color-pass Set 1 specialization (containing depth_buffer at 1,24) once so
	// transparent passes using RB_TEX_BACK_DEPTH (R32F) do not overwrite the opaque prewarm default.
	bool has_depth_buffer = false;
	for (const auto &entry : p_spec) {
		if (entry.kind == BindingSpecialization::RAW_DEPTH && entry.key.set == 1 && entry.key.binding == 24) {
			has_depth_buffer = true;
			break;
		}
	}
	if (clustered_scene_specialization.empty() || has_depth_buffer) {
		if (clustered_scene_specialization != p_spec) {
			clustered_scene_specialization = p_spec;
		}
	}
}

void RenderingDeviceDriverWebGPU::enqueue_pipeline_prewarm(const std::shared_ptr<PipelineResource> &p_pipeline) {
	// Forward+ also supplies constants for ubershaders, so the regular
	// queue must make progress alongside the constant-free base recipes.
	const bool high_priority = p_pipeline->constants.empty();
	std::lock_guard<std::mutex> lock(prewarm_mutex);
	p_pipeline->prewarm_state = PipelinePrewarmState::QUEUED;
	if (high_priority) {
		priority_prewarm_queue.push_back(p_pipeline);
	} else {
		prewarm_queue.push_back(p_pipeline);
	}
}

uint32_t RenderingDeviceDriverWebGPU::prewarm_queue_size() {
	std::lock_guard<std::mutex> lock(prewarm_mutex);
	return static_cast<uint32_t>(priority_prewarm_queue.size() + prewarm_queue.size());
}

void RenderingDeviceDriverWebGPU::drain_async_prewarm(uint32_t p_max_kicks, uint32_t p_max_inspect, uint32_t p_max_bg_tint, bool p_for_startup) {
	state->assert_owner();
	if (p_for_startup && pending_async_pipelines.load(std::memory_order_acquire)) {
		// No begin_segment() while the loading screen owns the RAF loop.
		wgpuInstanceProcessEvents(state->instance.get());
	}
	const SubmitSerial cur_serial = state->submitted();
	if (async_kick_serial != cur_serial) {
		async_kick_serial = cur_serial;
		async_kicks_this_frame = 0;
	}
	const uint32_t max_in_flight_pso = p_for_startup ? 32 : 12;
	uint32_t prewarm_kicks = 0;
	std::vector<std::pair<std::weak_ptr<PipelineResource>, bool>> deferred;
	for (uint32_t inspected = 0; inspected < p_max_inspect && prewarm_kicks < p_max_kicks; ++inspected) {
		if (pending_async_pipelines.load(std::memory_order_acquire) >= max_in_flight_pso) {
			break;
		}
		std::weak_ptr<PipelineResource> weak;
		bool from_priority = false;
		{
			std::lock_guard<std::mutex> lock(prewarm_mutex);
			// Waiting high-priority workers must not consume the full inspection
			// budget while ready scene pipelines sit in the regular queue.
			if (!priority_prewarm_queue.empty() && (prewarm_queue.empty() || (inspected % 2) == 0)) {
				weak = std::move(priority_prewarm_queue.front());
				priority_prewarm_queue.pop_front();
				from_priority = true;
			} else if (!prewarm_queue.empty()) {
				weak = std::move(prewarm_queue.front());
				prewarm_queue.pop_front();
			} else {
				break;
			}
		}
		auto pipeline = weak.lock();
		if (!pipeline || !pipeline->create_async) {
			continue;
		}
		pipeline->prewarm_state = PipelinePrewarmState::DEQUEUED;
		const auto &spec = effective_specialization(*pipeline->source);
		if (spec.empty()) {
			const auto &sets = pipeline->source->reflection.uniform_sets;
			const bool has_image = std::any_of(sets.begin(), sets.end(), [](const auto &p_set) {
				return std::any_of(p_set.begin(), p_set.end(), [](const auto &p_uniform) { return p_uniform.type == UNIFORM_TYPE_IMAGE; });
			});
			if (has_image) {
				// Park formatless storage-image recipes until a real uniform set supplies formats;
				// prewarming before formats exist triggers WGPUTextureFormat_Undefined layout errors.
				pipeline->prewarm_state = PipelinePrewarmState::WAITING_FOR_BINDINGS;
				pipeline->source->binding_waiters.push_back(std::move(weak));
				continue;
			}
		}
		if (spec.empty() ? bool(pipeline->default_variant) : (pipeline->specialized_variants.find(spec) != pipeline->specialized_variants.end())) {
			continue;
		}
		if (pipeline->async_state == PipelineAsyncState::PENDING && pipeline->async_spec == spec) {
			continue;
		}
		if (pipeline->async_state == PipelineAsyncState::FAILED && pipeline->async_spec == spec) {
			continue;
		}
		CompileOptions base_options = pipeline->source->options;
		if (!spec.empty()) {
			apply_binding_specialization(base_options, spec);
		}
		const auto candidate = scene_override_options(*pipeline, base_options);
		const VectorView<PipelineSpecializationConstant> constants(pipeline->constants.data(), pipeline->constants.size());
		const CompileOptions target_options = candidate
				? shader_variant_options(*pipeline->source, {}, *candidate)
				: shader_variant_options(*pipeline->source, constants, base_options);
		const PrepareRequest req = pipeline->source->source->acquire_prepare(target_options, false);
		if (req.state) {
			// The worker owns this key. Do not rehash SPIR-V and probe the
			// persistent cache on every RAF while waiting for it.
			pipeline->prewarm_state = PipelinePrewarmState::QUEUED;
			deferred.emplace_back(std::move(weak), from_priority);
			continue;
		}
		const bool cached = req.cached || pipeline->source->source->ensure_embedded_plan(target_options);
		if (!cached) {
#ifdef THREADS_ENABLED
			if (webgpu_pending_shader_prepares() < p_max_bg_tint) {
				const int64_t task = candidate
						? schedule_shader_prepare_resource(pipeline->source, {}, *candidate)
						: schedule_shader_prepare_resource(pipeline->source, constants, base_options);
				if (task < 0) {
					const auto retry = pipeline->source->source->acquire_prepare(target_options, false);
					if (!retry.state && !retry.cached) {
						continue; // No worker pool. Leave cold compilation to first use.
					}
				}
			}
			pipeline->prewarm_state = PipelinePrewarmState::QUEUED;
			deferred.emplace_back(std::move(weak), from_priority);
#endif
			continue;
		}
		std::shared_ptr<ShaderVariant> variant;
		if (candidate) {
			variant = realize_shader(pipeline->source, {}, *candidate);
		}
		if (!variant) {
			variant = realize_shader(pipeline->source, constants, base_options);
		}
		if (!variant) {
			continue;
		}
		const auto &key = variant->prepared->key;
		if (auto it = pipeline->variants.find(key); it != pipeline->variants.end()) {
			if (spec.empty()) {
				pipeline->default_variant = it->second;
			} else {
				pipeline->specialized_variants.try_emplace(spec, it->second);
			}
			pipeline->async_spec = spec;
			pipeline->async_state = PipelineAsyncState::READY;
			continue;
		}
		auto gpu = std::make_shared<PipelineResource>();
		gpu->shader = variant;
		gpu->vertex_bindings = pipeline->vertex_bindings;
		gpu->is_strip = pipeline->is_strip;
		gpu->label = pipeline->label;
		if (std::any_of(variant->prepared->plan.stages.begin(), variant->prepared->plan.stages.end(),
					[](const auto &p_stage) { return !p_stage.override_ids.empty(); })) {
			gpu->constants = pipeline->constants;
		}
		pipeline->async_spec = spec;
		pipeline->async_state = PipelineAsyncState::PENDING;
		if (!p_for_startup) {
			async_kicks_this_frame++;
		}
		prewarm_kicks++;
		if (!pipeline->create_async(pipeline, gpu, variant, spec)) {
			pipeline->async_state = PipelineAsyncState::FAILED;
		}
	}
	if (!deferred.empty()) {
		std::lock_guard<std::mutex> lock(prewarm_mutex);
		for (auto &[w, is_priority] : deferred) {
			if (is_priority) {
				priority_prewarm_queue.push_back(std::move(w));
			} else {
				prewarm_queue.push_back(std::move(w));
			}
		}
	}
}

namespace godot::webgpu {

void webgpu_register_active_driver(RenderingDeviceDriverWebGPU *p_driver) {
	std::lock_guard<std::mutex> lock(active_driver_mutex);
	active_driver = p_driver;
}

void webgpu_unregister_active_driver(RenderingDeviceDriverWebGPU *p_driver) {
	std::lock_guard<std::mutex> lock(active_driver_mutex);
	if (active_driver == p_driver) {
		active_driver = nullptr;
	}
}

void webgpu_pump_prewarm(uint32_t p_max_kicks) {
	RenderingDeviceDriverWebGPU *driver = nullptr;
	{
		std::lock_guard<std::mutex> lock(active_driver_mutex);
		driver = active_driver;
	}
	if (driver) {
		driver->drain_async_prewarm(p_max_kicks, 64, 4, true);
	}
}

uint32_t webgpu_pending_async_pipelines() {
	return pending_async_pipelines.load(std::memory_order_acquire);
}

uint32_t webgpu_prewarm_queue_size() {
	RenderingDeviceDriverWebGPU *driver = nullptr;
	{
		std::lock_guard<std::mutex> lock(active_driver_mutex);
		driver = active_driver;
	}
	return driver ? driver->prewarm_queue_size() : 0;
}

} // namespace godot::webgpu

bool RenderingDeviceDriverWebGPU::pipeline_is_ready(PipelineID p_pipeline) {
	state->assert_owner();
	const auto &pipeline = resource<PipelineResource>(p_pipeline);
	if (!pipeline) {
		return false;
	}
	const auto &spec = effective_specialization(*pipeline->source);
	if (spec.empty() && pipeline->prewarm_state == PipelinePrewarmState::WAITING_FOR_BINDINGS) {
		return true; // Only materialization against the real sets can resolve this recipe.
	}
	const bool ready = spec.empty()
			? bool(pipeline->default_variant)
			: (pipeline->specialized_variants.find(spec) != pipeline->specialized_variants.end());
	if (ready || (pipeline->async_state == PipelineAsyncState::FAILED && pipeline->async_spec == spec)) {
		return true;
	}
	if (pipeline->async_state == PipelineAsyncState::PENDING && pipeline->async_spec == spec) {
		return false;
	}
	if (!pipeline->create_async) {
		return true;
	}
	CompileOptions base_options = pipeline->source->options;
	if (!spec.empty()) {
		apply_binding_specialization(base_options, spec);
	}
	const auto candidate = scene_override_options(*pipeline, base_options);
	const VectorView<PipelineSpecializationConstant> constants(pipeline->constants.data(), pipeline->constants.size());
	const CompileOptions target_options = candidate
			? shader_variant_options(*pipeline->source, {}, *candidate)
			: shader_variant_options(*pipeline->source, constants, base_options);
	const PrepareRequest req = pipeline->source->source->acquire_prepare(target_options, false);
	if (!req.cached) {
		if (req.state) {
			return false; // Background WorkerThreadPool Tint prepare is still running; keep rendering with ubershader.
		}
		if (!pipeline->source->source->ensure_embedded_plan(target_options)) {
#ifdef THREADS_ENABLED
			if (candidate) {
				schedule_shader_prepare_resource(pipeline->source, {}, *candidate);
			} else {
				schedule_shader_prepare_resource(pipeline->source, constants, base_options);
			}
			return false;
#else
			const SubmitSerial cur_serial = state->submitted();
			if (async_kick_serial != cur_serial) {
				async_kick_serial = cur_serial;
				async_kicks_this_frame = 0;
			}
			if (async_kicks_this_frame > 0) {
				return false;
			}
#endif
		}
	}
	const SubmitSerial cur_serial = state->submitted();
	if (async_kick_serial != cur_serial) {
		async_kick_serial = cur_serial;
		async_kicks_this_frame = 0;
	}
	constexpr uint32_t MAX_ASYNC_KICKS_PER_FRAME = 6;
	if (async_kicks_this_frame >= MAX_ASYNC_KICKS_PER_FRAME) {
		return false;
	}
	std::shared_ptr<ShaderVariant> variant;
	if (candidate) {
		variant = realize_shader(pipeline->source, {}, *candidate);
	}
	if (!variant) {
		variant = realize_shader(pipeline->source, constants, base_options);
	}
	godot::webgpu_shader_plan_cache::flush_pending_writes();
	if (!variant) {
		pipeline->async_spec = spec;
		pipeline->async_state = PipelineAsyncState::FAILED;
		return true;
	}
	const auto &key = variant->prepared->key;
	if (auto it = pipeline->variants.find(key); it != pipeline->variants.end()) {
		if (spec.empty()) {
			pipeline->default_variant = it->second;
		} else {
			pipeline->specialized_variants.try_emplace(spec, it->second);
		}
		pipeline->async_spec = spec;
		pipeline->async_state = PipelineAsyncState::READY;
		return true;
	}
	auto gpu = std::make_shared<PipelineResource>();
	gpu->shader = variant;
	gpu->vertex_bindings = pipeline->vertex_bindings;
	gpu->is_strip = pipeline->is_strip;
	gpu->label = pipeline->label;
	if (std::any_of(variant->prepared->plan.stages.begin(), variant->prepared->plan.stages.end(),
				[](const auto &p_stage) { return !p_stage.override_ids.empty(); })) {
		gpu->constants = pipeline->constants;
	}
	pipeline->async_spec = spec;
	pipeline->async_state = PipelineAsyncState::PENDING;
	async_kicks_this_frame++;
	if (!pipeline->create_async(pipeline, gpu, variant, spec)) {
		pipeline->async_state = PipelineAsyncState::FAILED;
		return true;
	}
	return false;
}
