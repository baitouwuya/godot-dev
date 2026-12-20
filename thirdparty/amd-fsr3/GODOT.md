# FSR 3.1.4 integration changes

The source comes from the FidelityFX SDK `v1.1.4` tag. The SDK include tree
lives under `include/`. The host component and its shared support files are at
the vendor root. The Vulkan compute entry points live under `shaders/`.

- GLSL includes resolve through the Godot shader builder. Godot supplies the
  version and permutation defines. The upscale output uses typed `rgba16f`.
  Edge workgroups guard per-pixel passes and SPD stores. RCAS clamps neighbor
  loads. The luma-history UAV uses `rgba16f`, matching SDK host allocation.
- The GLSL RCAS port uses the SDK's scalar FP32 path. Godot expands canonical
  include paths once per stage, including those inside preprocessor branches.
- Reactive generation retains the SDK's standalone color-delta algorithm. It
  stages only the reactive CB and declares only the reactive output it writes.
- Constant structs share one vendor header for host and ABI tests. The host
  also uses a bounded wide-string copy on non-MSVC compilers.
- Host binding tables use `FFX_ARRAY_ELEMENTS` instead of `_countof`, and
  `ffx_message.cpp` includes `ffx_util.h` for `FFX_UNUSED`.
- The private context embeds wide pipeline and binding names. Scale its opaque
  storage by `sizeof(wchar_t)` relative to the SDK’s 2-byte Windows baseline,
  preserving the Windows ABI and the SDK’s context-size assertion.
- RD uploads initial data during texture creation, so the host omits the four
  AMD backend-specific staging-resource releases. Those helpers assume a
  staging resource is allocated at the next SDK resource index.
- SCons prefixes the two C assertion symbols to isolate the SDK from FSR 2.
- The shared point/linear samplers in `ffx_fsr3upscaler_callbacks_glsl.h` use
  set 0 bindings `30` and `31` instead of upstream `1000` and `1001`, because
  Godot's D3D12 shader container maps `binding >= 1000` into descriptor set 1
  (`GODOT_NIR_DESCRIPTOR_SET_MULTIPLIER`).

The shared auto-reactive pass also has an R8 UNORM output permutation for the
optional FSR API provider. Native RD retains its original R32F permutation.
