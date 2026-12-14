/**************************************************************************/
/*  fsr3_ffx_api.cpp                                                      */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "fsr3_ffx_api.h"

#ifdef FSR3_FFX_API_ENABLED

#include "fsr3_frame.h"

#include "core/os/os.h"
#include "core/string/print_string.h"
#include "servers/rendering/rendering_device.h"

#ifdef VULKAN_ENABLED
#include "drivers/vulkan/godot_vulkan.h"
#endif

#include <amd-ffx-api/api/include/ffx_api_loader.h>
#include <amd-ffx-api/upscalers/include/ffx_upscale.h>
#ifdef D3D12_ENABLED
#include <amd-ffx-api/api/include/dx12/ffx_api_dx12.h>
#endif
#ifdef VULKAN_ENABLED
// The SDK backend headers declare different allocation callbacks with the same
// C++ names. Both use the global API ABI; scope the Vulkan-specific declarations.
namespace FFXVulkan {
#include <amd-ffx-api/api/include/vk/ffx_api_vk.h>
}
#endif

namespace RendererRD {

namespace {

// RenderingDevice passes callback usages to the graph by ordinal.
static_assert(ENUM_MEMBERS_EQUAL(RD::CALLBACK_RESOURCE_USAGE_EXTERNAL_COMMON_READ, RDG::RESOURCE_USAGE_EXTERNAL_COMMON_READ));

constexpr uint64_t MAX_PROVIDER_COUNT = 64;
constexpr uint32_t MAX_QUEUED_FRAMES = 4; // v2.4.0 ffx_internal_types.h, backing descriptor ring.

struct ApiModule : RefCounted {
	HMODULE handle = nullptr;
	ffxFunctions functions = {};

	bool open(const wchar_t *p_name) {
		// Use absolute paths (even if a module of the same name is already loaded).
		// Dependencies can only be loaded from the chosen DLL's folder or System32.
		const String exe_dir = OS::get_singleton()->get_executable_path().get_base_dir();
		wchar_t system_dir[MAX_PATH];
		const UINT length = GetSystemDirectoryW(system_dir, MAX_PATH);
		const String directories[] = { exe_dir, length > 0 && length < MAX_PATH ? String::wstring(Span<wchar_t>(system_dir, length)) : String() };
		for (const String &dir : directories) {
			if (dir.is_empty()) {
				continue;
			}
			const Char16String path = dir.path_join(String(p_name)).utf16();
			handle = LoadLibraryExW(reinterpret_cast<LPCWSTR>(path.get_data()), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
			if (!handle) {
				continue;
			}
			ffxLoadFunctions(&functions, handle);
			if (functions.CreateContext && functions.DestroyContext && functions.Query && functions.Dispatch && functions.Configure) {
				return true;
			}
			FreeLibrary(handle);
			handle = nullptr;
		}
		return false;
	}

	~ApiModule() override {
		if (handle) {
			FreeLibrary(handle);
		}
	}
};

struct Candidate {
	Ref<ApiModule> module;
	uint64_t id = 0;
};

struct PreferCandidate {
	bool operator()(const Candidate &p_a, const Candidate &p_b) const { return FSR3ProviderPolicy::prefer(p_a.id, p_b.id); }
};

void collect_versions(const Ref<ApiModule> &p_module, void *p_device, Vector<Candidate> &r_candidates) {
	if (p_module.is_null() || !p_module->handle) {
		return;
	}
	uint64_t count = 0;
	ffxQueryDescGetVersions query = {};
	query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
	query.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
	query.device = p_device;
	query.outputCount = &count;
	const auto fn = p_module->functions.Query;
	if (fn(nullptr, &query.header) != FFX_API_RETURN_OK || count == 0 || count > MAX_PROVIDER_COUNT) {
		return;
	}
	const uint64_t capacity = count;
	uint64_t ids[MAX_PROVIDER_COUNT] = {};
	query.versionIds = ids;
	if (fn(nullptr, &query.header) != FFX_API_RETURN_OK || count > capacity) {
		return;
	}
	for (uint64_t i = 0; i < count; i++) {
		if (FSR3ProviderPolicy::is_compatible(ids[i])) {
			r_candidates.push_back({ p_module, ids[i] });
		}
	}
}

void verbose_message(uint32_t, const wchar_t *p_message) {
	if (p_message) {
		print_verbose("FSR ffx_api: " + String(p_message));
	}
}

} // namespace

struct FFXApiProvider::State {
	Ref<ApiModule> module;
	// The loader prefers an already loaded effect DLL; keep our trusted copy
	// resident through context destruction when we use that route.
	Ref<ApiModule> effect_module;
	ffxContext context = nullptr;
	String name;
	Size2i render_size;
	Size2i target_size;
	bool dx12 = false;
	bool first_dispatch = true;
	uint64_t last_rd_frame = 0;

	~State() {
		if (context) {
			module->functions.DestroyContext(&context, nullptr);
		}
	}
};

FFXApiProvider::~FFXApiProvider() {
	if (state) {
		memdelete(state);
	}
}

Ref<FFXApiProvider> FFXApiProvider::create(Size2i p_render_size, Size2i p_target_size) {
	RD *rd = RD::get_singleton();
	if (!rd || !rd->supports_external_command_buffers() || rd->get_frame_delay() > MAX_QUEUED_FRAMES) {
		return {};
	}
	const String api = rd->get_device_api_name();
	const wchar_t *effect_name = nullptr;
	const wchar_t *loader_name = nullptr;
	void *query_device = nullptr;
	ffxApiHeader *backend = nullptr;
#ifdef D3D12_ENABLED
	ffxCreateBackendDX12Desc dx = {};
	if (api == "D3D12") {
		dx.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
		dx.device = reinterpret_cast<ID3D12Device *>(rd->get_driver_resource(RD::DRIVER_RESOURCE_LOGICAL_DEVICE));
		query_device = dx.device;
		backend = &dx.header;
		effect_name = L"amd_fidelityfx_upscaler_dx12.dll";
		loader_name = L"amd_fidelityfx_loader_dx12.dll";
	}
#endif
#ifdef VULKAN_ENABLED
	FFXVulkan::ffxCreateBackendVKDesc vk = {};
	const RDD::NativeComputeFeatures vk_features = rd->get_native_compute_features();
	if (api == "Vulkan" && vk_features.linear_derivative_groups) {
		vk.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
		vk.deviceContext.vkDevice = reinterpret_cast<VkDevice>(rd->get_driver_resource(RD::DRIVER_RESOURCE_LOGICAL_DEVICE));
		vk.deviceContext.vkPhysicalDevice = reinterpret_cast<VkPhysicalDevice>(rd->get_driver_resource(RD::DRIVER_RESOURCE_PHYSICAL_DEVICE));
		vk.deviceContext.vkDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(rd->get_device_proc_address_function());
		if (vk.deviceContext.vkDevice && vk.deviceContext.vkPhysicalDevice && vk.deviceContext.vkDeviceProcAddr) {
			query_device = &vk.deviceContext;
			backend = &vk.header;
			effect_name = L"amd_fidelityfx_upscaler_vk.dll";
			loader_name = L"amd_fidelityfx_loader_vk.dll";
		}
	}
#endif
	if (!query_device) {
		return {};
	}

	Ref<ApiModule> effect;
	Ref<ApiModule> loader;
	effect.instantiate();
	loader.instantiate();
	effect->open(effect_name);
	// The SDK loader reuses an already loaded module of this name regardless of
	// path. Never pass control to it when that module isn't our trusted copy.
	const HMODULE resident_effect = GetModuleHandleW(effect_name);
	if (!resident_effect || resident_effect == effect->handle) {
		loader->open(loader_name);
	}
	Vector<Candidate> candidates;
	collect_versions(loader, query_device, candidates);
	collect_versions(effect, query_device, candidates);
	candidates.sort_custom<PreferCandidate>();
	for (const Candidate &candidate : candidates) {
#ifdef VULKAN_ENABLED
		if (api == "Vulkan" && !FSR3ProviderPolicy::can_use_on_vulkan(candidate.id, vk_features.linear_derivative_groups, vk_features.cooperative_matrix)) {
			continue;
		}
#endif
		ffxCreateContextDescUpscale create_desc = {};
		create_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
		create_desc.header.pNext = backend;
		create_desc.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
		// The shared Godot prepass supplies the scene exposure when available.
		// Don't set AUTO_EXPOSURE, which would override that texture.
		create_desc.maxRenderSize = { uint32_t(p_render_size.x), uint32_t(p_render_size.y) };
		create_desc.maxUpscaleSize = { uint32_t(p_target_size.x), uint32_t(p_target_size.y) };
		create_desc.fpMessage = verbose_message;
		ffxOverrideVersion override_version = { { FFX_API_DESC_TYPE_OVERRIDE_VERSION, nullptr }, candidate.id };
		ffxCreateContextDescUpscaleVersion abi = { { FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION, &override_version.header }, FFX_UPSCALER_VERSION };
		backend->pNext = &abi.header;

		ffxContext context = nullptr;
		const auto &functions = candidate.module->functions;
		const ffxReturnCode_t result = functions.CreateContext(&context, &create_desc.header, nullptr);
		if (result != FFX_API_RETURN_OK || !context) {
			if (context) {
				functions.DestroyContext(&context, nullptr);
			}
			continue;
		}
		ffxQueryGetProviderVersion active = {};
		active.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
		const bool queried = functions.Query(&context, &active.header) == FFX_API_RETURN_OK;
		const uint32_t v = FSR3ProviderPolicy::version(queried && active.versionId ? active.versionId : candidate.id);
		const String version = queried && active.versionName ? String::utf8(active.versionName) : vformat("%d.%d.%d", v >> 22, (v >> 12) & 0x3ffu, v & 0xfffu);
		Ref<FFXApiProvider> provider;
		provider.instantiate();
		provider->state = memnew(State);
		provider->state->module = candidate.module;
		provider->state->effect_module = effect;
		provider->state->context = context;
		provider->state->name = "ffx_api " + version;
		provider->state->render_size = p_render_size;
		provider->state->target_size = p_target_size;
		provider->state->dx12 = api == "D3D12";
		return provider;
	}
	print_verbose("FSR 3: no compatible ffx_api provider on " + api + "; using Native RD 3.1.4.");
	return {};
}

String FFXApiProvider::get_name() const {
	return state->name;
}

#ifdef TESTS_ENABLED
bool fsr3_ffx_api_can_load_for_tests(const wchar_t *p_name) {
	ApiModule module;
	return module.open(p_name);
}
#endif

Error FFXApiProvider::upscale(const TemporalUpscalerParameters &p) {
	RD *rd = RD::get_singleton();
	const uint64_t frame = rd->get_frames_drawn();
	if (!state->first_dispatch && state->last_rd_frame == frame) {
		// Updating this context's SDK descriptors again could overwrite the first dispatch.
		return ERR_UNAVAILABLE;
	}
	struct Dispatch {
		State *state;
		ffxDispatchDescUpscale desc = {};
	};
	Dispatch data = { state };
	ffxDispatchDescUpscale &d = data.desc;
	d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
	const RID textures[] = { p.color, p.depth, p.velocity, p.exposure, p.reactive, p.transparency_and_composition, p.output };
	FfxApiResource *api_resources[] = { &d.color, &d.depth, &d.motionVectors, &d.exposure, &d.reactive, &d.transparencyAndComposition, &d.output };
	RD::CallbackResource resources[std::size(textures)];
	uint32_t count = 0;
	uint64_t handles[std::size(textures)] = {};
	for (uint32_t i = 0; i < std::size(textures); i++) {
		const RID texture = textures[i];
		if (i >= 3 && i <= 5 && texture.is_null()) {
			continue;
		}
		if (!rd->texture_is_whole_native_resource(texture)) {
			return ERR_UNAVAILABLE; // The API accepts the image, not an RD slice/view.
		}
		const RD::TextureFormat format = rd->texture_get_format(texture);
		if (format.texture_type != RD::TEXTURE_TYPE_2D || format.array_layers != 1 || format.mipmaps != 1 || format.samples != RD::TEXTURE_SAMPLES_1 ||
				(i == 1 && format.format != RD::DATA_FORMAT_R32_SFLOAT) ||
				((i == 4 || i == 5) && format.format != RD::DATA_FORMAT_R8_UNORM)) {
			return ERR_UNAVAILABLE;
		}
		const uint64_t handle = rd->get_driver_resource(RD::DRIVER_RESOURCE_TEXTURE, texture);
		const uint64_t native_format = rd->get_driver_resource(RD::DRIVER_RESOURCE_TEXTURE_DATA_FORMAT, texture);
		const bool output = i == 6;
		const bool depth = i == 1 && (format.usage_bits & RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
		if (!handle) {
			return ERR_UNAVAILABLE;
		}
#ifdef D3D12_ENABLED
		if (state->dx12) {
			// The graph hands over COMMON; the isolated legacy list restores it below.
			*api_resources[i] = ffxApiGetResourceDX12(reinterpret_cast<ID3D12Resource *>(handle), output ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ,
					depth ? FFX_API_RESOURCE_USAGE_DEPTHTARGET : 0);
			const uint32_t dx_format = ffxApiGetSurfaceFormatDX12(DXGI_FORMAT(native_format));
			if (dx_format == FFX_API_SURFACE_FORMAT_UNKNOWN) {
				return ERR_UNAVAILABLE;
			}
			api_resources[i]->description.format = dx_format;
		}
#endif
#ifdef VULKAN_ENABLED
		if (!state->dx12) {
			FfxApiResourceDescription description = {};
			description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
			description.format = FFXVulkan::ffxApiGetSurfaceFormatVK(VkFormat(native_format));
			description.width = format.width;
			description.height = format.height;
			description.depth = 1;
			description.mipCount = 1;
			description.usage = output ? FFX_API_RESOURCE_USAGE_UAV : (depth ? FFX_API_RESOURCE_USAGE_DEPTHTARGET : FFX_API_RESOURCE_USAGE_READ_ONLY);
			*api_resources[i] = FFXVulkan::ffxApiGetResourceVK(reinterpret_cast<void *>(handle), description, output ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ);
		}
#endif
		if (api_resources[i]->description.format == FFX_API_SURFACE_FORMAT_UNKNOWN) {
			return ERR_UNAVAILABLE;
		}
		// Read-only inputs may intentionally alias (e.g. the same mask twice).
		bool already_tracked = false;
		for (uint32_t j = 0; j < count; j++) {
			if (handles[j] == handle) {
				if (output) {
					return ERR_UNAVAILABLE;
				}
				already_tracked = true;
				break;
			}
		}
		if (already_tracked) {
			continue;
		}
		handles[count] = handle;
		resources[count++] = { texture, RD::CALLBACK_RESOURCE_TYPE_TEXTURE,
			state->dx12 ? (output ? RD::CALLBACK_RESOURCE_USAGE_GENERAL : RD::CALLBACK_RESOURCE_USAGE_EXTERNAL_COMMON_READ) : (output ? RD::CALLBACK_RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE : RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE) };
	}

	d.renderSize = { uint32_t(state->render_size.x), uint32_t(state->render_size.y) };
	d.upscaleSize = { uint32_t(state->target_size.x), uint32_t(state->target_size.y) };
	d.jitterOffset = { float(p.jitter_pixels.x), float(p.jitter_pixels.y) };
	const Vector2 mv_scale = FSR3Frame::motion_vector_scale(state->render_size);
	d.motionVectorScale = { float(mv_scale.x), float(mv_scale.y) };
	d.cameraNear = p.z_near;
	d.cameraFar = p.z_far;
	d.cameraFovAngleVertical = p.vertical_fov_radians;
	d.viewSpaceToMetersFactor = 1.0f;
	d.frameTimeDelta = p.delta_time_seconds * 1000.0f;
	d.preExposure = p.pre_exposure;
	d.sharpness = CLAMP(p.sharpness, 0.0f, 1.0f);
	d.enableSharpening = d.sharpness > 0;
	d.reset = state->first_dispatch || p.reset_accumulation;

	const auto callback = +[](RDD *p_driver, RDD::CommandBufferID p_buffer, void *p_ud) -> Error {
		Dispatch &dispatch = *static_cast<Dispatch *>(p_ud);
		ffxDispatchDescUpscale &desc = dispatch.desc;
		desc.commandList = reinterpret_cast<void *>(p_driver->command_buffer_get_native_handle(p_buffer));
		if (!desc.commandList) {
			return ERR_UNAVAILABLE;
		}
#ifdef D3D12_ENABLED
		D3D12_RESOURCE_BARRIER legacy[7] = {};
		uint32_t barrier_count = 0;
		if (dispatch.state->dx12) {
			for (const FfxApiResource &image : { desc.color, desc.depth, desc.motionVectors, desc.exposure, desc.reactive, desc.transparencyAndComposition, desc.output }) {
				bool already_transitioned = false;
				for (uint32_t i = 0; i < barrier_count; i++) {
					already_transitioned |= legacy[i].Transition.pResource == image.resource;
				}
				if (image.resource && !already_transitioned) {
					auto &barrier = legacy[barrier_count++];
					barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
					barrier.Transition.pResource = static_cast<ID3D12Resource *>(image.resource);
					barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
					barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
					barrier.Transition.StateAfter = image.state == FFX_API_RESOURCE_STATE_UNORDERED_ACCESS ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
				}
			}
			static_cast<ID3D12GraphicsCommandList *>(desc.commandList)->ResourceBarrier(barrier_count, legacy);
		}
#endif
		const ffxReturnCode_t result = dispatch.state->module->functions.Dispatch(&dispatch.state->context, &desc.header);
		if (result != FFX_API_RETURN_OK) {
			print_verbose(vformat("FSR ffx_api dispatch returned %d; using Native RD 3.1.4.", result));
			return FAILED; // Discard the entire list, including any partial transitions.
		}
#ifdef D3D12_ENABLED
		if (dispatch.state->dx12) {
			for (uint32_t i = 0; i < barrier_count; i++) {
				SWAP(legacy[i].Transition.StateBefore, legacy[i].Transition.StateAfter);
			}
			static_cast<ID3D12GraphicsCommandList *>(desc.commandList)->ResourceBarrier(barrier_count, legacy);
		}
#endif
		return OK;
	};
	// The runtime may include compute, clears and copies. COMMON also needs a
	// full access flush when crossing the D3D12 enhanced/legacy boundary.
	const Error result = rd->driver_callback_add(callback, &data, VectorView<RD::CallbackResource>(resources, count), RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT, Ref<RefCounted>(this));
	if (result == OK) {
		if (state->first_dispatch) {
			print_verbose("FSR 3 active provider: " + state->name);
		}
		state->first_dispatch = false;
		state->last_rd_frame = frame;
	}
	return result;
}

} // namespace RendererRD
#endif // FSR3_FFX_API_ENABLED
