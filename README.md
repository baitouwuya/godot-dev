# godot-dev

**English** | [简体中文](README.zh-CN.md)

Custom [Godot Engine](https://godotengine.org) development fork based on **Godot `4.8-stable`** (`6b1d9928da`), adding an embedded **MCP Host/CLI**, a **WebGPU `RenderingDevice` backend with HTTP Range asset streaming**, and a **Hybrid Deferred (`RadianceGI`) renderer with modular AMD FSR 3.1.4 / `ffx_api` upscaling**.

Use a matching editor and export templates built from this fork. For upstream engine overview, tutorials, and general compilation guides, see the [official Godot documentation](https://docs.godotengine.org) and [CONTRIBUTING.md](CONTRIBUTING.md).

## Versions & Build Baseline

| Component | Version / Baseline | Notes |
| --- | --- | --- |
| **Upstream Godot** | `4.8-stable` | Merged from `4.8-stable` (`6b1d9928da`) |
| **Embedded MCP** | Protocol `2025-11-25` (compat `2025-06-18`, `2025-03-26`) · Discovery ext `io.godot/tool-discovery v1` | 113 structured tools; server reports `VERSION_FULL_CONFIG`; SCons `mcp=auto\|yes\|no` (excluded from `template_release`) |
| **WebGPU Backend** | Emscripten `6.0.1+` (`6.0.12+` recommended / required for `dlink_enabled` + `threads`, `--use-port=emdawnwebgpu`) | `WGP2` shader container; SCons `webgpu=yes`, `webgpu_precompile_shaders=yes`, `dlink_enabled=yes\|no` |
| **WGSL / SPIR-V Toolchain** | SPIRV-Tools `v2026.2` (`3605cce5`) · Dawn Tint (`main` + 6 vendored patches) | Embedded in `drivers/webgpu/` + `thirdparty/{tint,spirv-tools,spirv-headers}` |
| **Hybrid Deferred, FSR 3 & MetalFX** | `hybrid_deferred` (`RadianceGI`, `GL_EXT_ray_query` HWRT, Two-Phase GPU Meshlet Culling & opt-in `R32U` VisBuffer Bridge) · FidelityFX SDK `v1.1.4` (FSR `3.1.4`, MIT) · `amd-ffx-api` `v2.4.0` (MIT headers) · macOS MetalFX Temporal Reactive (14.4+) & Frame Interpolation (26.0+) | Built into RD desktop builds (Vulkan + D3D12 + macOS Metal 3 BLAS/TLAS); optional Windows signed `ffx_api` runtime DLL dispatch |

## Custom Modules

### 1. Embedded MCP Host & CLI (`core/mcp/`, `editor/mcp/`, `main/mcp_cli*`)
- Opt-in persistent editor MCP Host (`--editor --mcp`) with project-lease ownership and safe lifecycle recovery.
- Headless terminal adapters (`--mcp-discover`, `--mcp-stdio`) with bearer-authenticated loopback forwarding.
- 113 structured tools covering editor UI, scene structure, project settings, resources, GDScript LSP semantic analysis, GDExtension builds, and runtime debugging—all with `outputSchema` and safety annotations.
- Session-negotiated compact progressive tool discovery (`godot.catalog.search`, `godot.catalog.describe`).

**Documentation (Progressive Disclosure):**
- Start here: [MCP Usage & CLI Guide](editor/mcp/README.md) ([简体中文](editor/mcp/README.zh-CN.md))
- Deep dives: [Architecture](editor/mcp/ARCHITECTURE.md) · [Progressive Disclosure](editor/mcp/PROGRESSIVE_DISCLOSURE.md) · [Contributing](editor/mcp/CONTRIBUTING.md) · [GDExtension Build Plan](editor/mcp/GDEXTENSION_BUILD_PLAN.md)

### 2. WebGPU Rendering Backend & Web Streaming (`drivers/webgpu/`, `platform/web/`)
- Native `RenderingDevice` WebGPU driver supporting **Forward+** and **Mobile** renderers on Web with automatic 3-tier fallback (`WebGPU Forward+ → WebGPU Mobile → WebGL2`).
- Embedded SPIR-V → Tint WGSL compilation plus optional host-side build-time shader precompilation (`webgpu_precompile_shaders=yes`).
- Godot 4.8 uses the **`WGP2`** shader container—regenerate Vulkan debug captures and project `.wgslcache` bundles rather than reusing 4.7 caches.
- [Slim build profile](platform/web/slim_webgpu.py) builds WebGPU-only templates without WebGL2 fallback; Web exports also support optional **UASTC + RDO** custom image compression and GDExtension dynamic linking (`dlink_enabled=yes`).
- HTTP `206` Range `.pck` streaming (zero `MEMFS` duplication), progressive `.ctex`/`.dds` mip-tail streaming, multi-phase HTML5 startup progress shell, and threaded RFC 7233 dev server (`platform/web/serve.py`).

**Documentation (Progressive Disclosure):**
- Start here: [WebGPU Backend & Streaming Guide](drivers/webgpu/README.md) ([简体中文](drivers/webgpu/README.zh-CN.md))
- Deep dives: [Slim Profile](platform/web/slim_webgpu.py) · [Vendored Tint Patches](thirdparty/tint/patches/README.md)

### 3. Hybrid Deferred (`RadianceGI`), Modular AMD FSR 3.1.4 / `ffx_api`, and macOS MetalFX (`servers/rendering/renderer_rd/hybrid_deferred/`, `servers/rendering/renderer_rd/effects/{fsr3*,metal_fx*}`)
- Lumen-inspired **`hybrid_deferred`** rendering method combining a 5-MRT compact G-buffer (`RG32UI` packed emission/metadata, shared viewport velocity, native Vulkan GI-off subpass, and automatic Forward+ fallback for complex materials), Hi-Z depth pyramid, 4-cascade world-space radiance cache, radiance-guided MIS screen-space probe GI (`rendering/hybrid_deferred/radiance_gi/*`), glossy reflections, and confidence-adaptive temporal + À-trous denoising.
- Cross-backend **Two-Phase GPU Meshlet Culling** (`rendering/hybrid_deferred/meshlet_culling/{enabled,min_triangles}`, enabled by default with automatic `<65,536`-triangle low-poly bypass) backed by a lazy per-`(surface, raster_lod)` `MeshStorage` `meshoptimizer` cache, half-resolution conservative reverse-Z `min` occlusion Hi-Z pyramid, and workgroup-aggregated 20-byte `DrawIndexedIndirect` submission across both the Depth Pre-Pass and 5-MRT G-Buffer, plus an opt-in **Pre-Pass-Fused Single-Raster `R32_UINT` Visibility Buffer + 8×8 Tile Morton Compute Material Bin Bridge** (`rendering/hybrid_deferred/visbuffer_bridge/enabled`, disabled by default for dense microtriangle PBR scenes) with SSAO-compatible normal/roughness output and automatic per-draw fallback to hardware G-Buffer and Forward+.
- Cross-backend **`GL_EXT_ray_query` hardware ray tracing** (Vulkan & macOS Metal) for GI probes and reflections (`rendering/hybrid_deferred/radiance_gi/use_hardware_ray_tracing`, enabled by default when supported) backed by a lazy per-surface `MeshStorage` BLAS cache, `HybridRTScene` TLAS builder, and Metal 3 acceleration-structure driver support (`drivers/metal/metal_acceleration_structure.*`), with automatic fallback to software voxel DDA on D3D12 and unsupported GPUs.
- Cross-backend **`RenderingDeviceGraph`** incremental dependency scheduling and read-only layout-transition sharing, plus Metal concurrent compute encoder coalescing (`drivers/metal/metal3_objects.*`) to eliminate redundant per-list encoder splits and barriers.
- Modular `RendererRD::TemporalUpscaler` interface exposing `VIEWPORT_SCALING_3D_MODE_FSR3`.
- Built-in native RD **AMD FSR 3.1.4** upscaler on Vulkan, D3D12, and macOS Metal (`thirdparty/amd-fsr3/`), plus optional Windows x86-64 dynamic **`ffx_api` v2.4.0** provider loading (`rendering/scaling_3d/fsr3_use_ffx_api`, `thirdparty/amd-ffx-api/`) with safe fallback to native RD when no external AMD DLLs are present.
- Enhanced macOS **MetalFX Temporal** upscaling (internal auto-exposure + R8 reactive masks on macOS 14.4+ via shared `TemporalInputPreparation`) and **MetalFX Frame Interpolation** (`MTLFXFrameInterpolator` 2× frame generation on macOS 26.0+ with HUD-safe foreground canvas replay and paced dual-drawable Metal presentation, toggled via `rendering/scaling_3d/metal_fx_frame_interpolation_enabled` / `Viewport.metal_fx_frame_interpolation_enabled`).
- Covered by unit tests in `tests/servers/rendering/test_hybrid_deferred.cpp`, `tests/servers/rendering/test_rendering_device_graph.cpp`, `tests/servers/rendering/test_fsr3.cpp`, and `tests/servers/rendering/test_metal_fx.cpp`.

**Documentation & Integration Notes:**
- [AMD FSR 3.1.4 Integration Notes](thirdparty/amd-fsr3/GODOT.md) · [AMD `ffx_api` v2.4.0 & DLL Lookup Rules](thirdparty/amd-ffx-api/GODOT.md)

## Quick Build Reference

```bash
# Desktop Editor (includes Hybrid Deferred, FSR 3.1.4, and embedded MCP via mcp=auto)
scons platform=windows target=editor
scons platform=macos arch=arm64 target=editor metal=yes vulkan=no

# WebGPU Release Export Template (Emscripten 6.0.12+ recommended, with precompiled engine shaders)
scons platform=web target=template_release threads=no webgpu=yes webgpu_precompile_shaders=yes optimize=speed

# Slim WebGPU-only Release Template (no WebGL2 fallback)
scons platform=web target=template_release profile=platform/web/slim_webgpu.py optimize=speed
```

See the linked module documentation above for full build matrices, CLI options, runtime flags, and test suites.
