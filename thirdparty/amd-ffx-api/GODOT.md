# AMD FSR API v2.4.0

Source: FidelityFX SDK tag `v2.4.0`, `Kits/FidelityFX/`. This snapshot contains
only the MIT-licensed C API, runtime symbol loader, resource types, Vulkan and
Direct3D 12 backend descriptors, and upscaler descriptors. The `api/include`
and `upscalers/include` paths retain the SDK's relative includes. Each header
retains its original MIT notice. Only line endings and trailing whitespace
were normalized. No AMD binaries or import libraries are bundled.
Only `fsr3_ffx_api.cpp` includes these headers; it is excluded from SCU builds.

On Windows x86-64, install the official signed `amd_fidelityfx_upscaler_dx12.dll`
or `amd_fidelityfx_upscaler_vk.dll` next to the Godot executable (as applicable).
The corresponding `amd_fidelityfx_loader_dx12.dll` or
`amd_fidelityfx_loader_vk.dll` is optional if the effect DLL is installed.
Godot also searches Windows System32, not the project directory or PATH. The
settings toggle works without any DLLs. The device's reported providers, not
the DLL filename, determine whether an ML provider can be used.

Godot excludes the signed FSR 3.1.6 Vulkan provider because its FP32 shaders
bind internal storage images with mismatched formats. The same version remains
eligible on D3D12. Vulkan providers also require features enabled on the
logical device, not just reported by the physical device.
