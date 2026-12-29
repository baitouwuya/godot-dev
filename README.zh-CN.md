# godot-dev

[English](README.md) | **简体中文**

基于 **Godot `4.8-stable`**（`6b1d9928da`）的定制开发分支，内置 **嵌入式 MCP Host / CLI**、**WebGPU `RenderingDevice` 渲染后端与 HTTP Range 资产流式加载**，以及 **Hybrid Deferred（`RadianceGI`）混合延迟渲染管线与模块化 AMD FSR 3.1.4 / `ffx_api` 超分辨率**。

请使用本分支自行构建匹配的编辑器与导出模板。上游引擎通用介绍、教程与标准编译指南请直接参阅 [Godot 官方文档](https://docs.godotengine.org) 及 [CONTRIBUTING.md](CONTRIBUTING.md)，本文档不再复述。

## 版本与构建基线

| 组件 | 版本 / 基线 | 说明 |
| --- | --- | --- |
| **上游 Godot 基线** | `4.8-stable` | 合并自 `4.8-stable`（`6b1d9928da`） |
| **嵌入式 MCP 模块** | 协议 `2025-11-25`（兼容 `2025-06-18`、`2025-03-26`）· 渐进发现扩展 `io.godot/tool-discovery v1` | 内置 113 个结构化工具；服务端上报 `VERSION_FULL_CONFIG`；SCons 选项 `mcp=auto\|yes\|no`（`template_release` 禁用） |
| **WebGPU 渲染后端** | Emscripten `6.0.1+`（建议使用 `6.0.12+`，`dlink_enabled` + `threads` 必需，`--use-port=emdawnwebgpu`） | 使用 `WGP2` 着色器容器；SCons 选项 `webgpu=yes`、`webgpu_precompile_shaders=yes`、`dlink_enabled=yes\|no` |
| **WGSL / SPIR-V 工具链** | SPIRV-Tools `v2026.2`（`3605cce5`）· Dawn Tint（`main` + 6 个自研补丁） | 内嵌于 `drivers/webgpu/` 与 `thirdparty/{tint,spirv-tools,spirv-headers}` |
| **Hybrid Deferred、FSR 3 与 MetalFX** | `hybrid_deferred`（`RadianceGI`、`GL_EXT_ray_query` 硬件光追、双阶段 GPU Meshlet 剔除与可选 `R32U` VisBuffer 桥接）· FidelityFX SDK `v1.1.4`（FSR `3.1.4`，MIT）· `amd-ffx-api` `v2.4.0`（MIT 头文件）· macOS MetalFX Temporal Reactive（14.4+）与超帧插值（26.0+） | 内置于桌面端 RD 构建（Vulkan + D3D12 + macOS Metal 3 BLAS/TLAS）；Windows 可选动态加载签名 `ffx_api` DLL |

## 自定义模块概览

### 1. 嵌入式 MCP Host 与 CLI（`core/mcp/`、`editor/mcp/`、`main/mcp_cli*`）
- 按需启用的持久化编辑器 MCP Host（`--editor --mcp`），支持项目级租约独占与安全生命周期恢复。
- 提供无头终端桥接命令（`--mcp-discover`、`--mcp-stdio`），通过本机回环与私有 Bearer 凭证转发。
- 内置 113 个结构化工具（覆盖编辑器 UI、场景结构、项目设置、资源、GDScript LSP 语义分析、GDExtension 构建与运行时调试控制），均带 `outputSchema` 与行为安全注解。
- 支持按会话协商的精简渐进式工具发现（`godot.catalog.search` / `godot.catalog.describe`）。

**延伸文档（渐进式披露）：**
- 模块手册：[MCP 使用与 CLI 指南](editor/mcp/README.zh-CN.md)（[English](editor/mcp/README.md)）
- 进阶设计：[架构设计](editor/mcp/ARCHITECTURE.md) · [渐进式披露设计](editor/mcp/PROGRESSIVE_DISCLOSURE.md) · [贡献规范](editor/mcp/CONTRIBUTING.md) · [GDExtension 构建方案](editor/mcp/GDEXTENSION_BUILD_PLAN.md)

### 2. WebGPU 渲染后端与 Web 流式加载（`drivers/webgpu/`、`platform/web/`）
- 完整的 `RenderingDevice` WebGPU 驱动，在浏览器端支持 **Forward+** 与 **Mobile** 渲染器，并具备自动三级回退协商（`WebGPU Forward+ → WebGPU Mobile → WebGL2`）。
- 内嵌 SPIR-V → Dawn Tint WGSL 编译器，支持构建期主机预编译引擎内置着色器计划（`webgpu_precompile_shaders=yes`）。
- 4.8 使用 **`WGP2`** 着色器容器，请重新采集 Vulkan 调试缓存并生成项目 `.wgslcache`，不要复用 4.7 的缓存。
- [精简构建配置](platform/web/slim_webgpu.py) 仅保留 WebGPU（不含 WebGL2 回退）；Web 导出支持可选 **UASTC + RDO** 自定义图像压缩及 GDExtension 动态链接（`dlink_enabled=yes`）。
- 内置 HTTP `206` Range `.pck` 流式加载（零 `MEMFS` 整包拷贝）、`.ctex`/`.dds` 渐进式 mip-tail 流式升级、多阶段 HTML5 启动进度壳及多线程 RFC 7233 本地服务（`platform/web/serve.py`）。

**延伸文档（渐进式披露）：**
- 模块手册：[WebGPU 后端与流式加载指南](drivers/webgpu/README.zh-CN.md)（[English](drivers/webgpu/README.md)）
- 进阶细节：[精简构建配置](platform/web/slim_webgpu.py) · [内嵌 Tint 补丁说明](thirdparty/tint/patches/README.md)

### 3. Hybrid Deferred（`RadianceGI`）、模块化 AMD FSR 3.1.4 / `ffx_api` 与 macOS MetalFX（`servers/rendering/renderer_rd/hybrid_deferred/`、`servers/rendering/renderer_rd/effects/{fsr3*,metal_fx*}`）
- 受 Lumen 启发的 **`hybrid_deferred`** 渲染方式：5-MRT 紧凑 G-buffer 通道（`RG32UI` 打包自发光与元数据、共享 Viewport Velocity、Vulkan 原生 GI-off Subpass 及复杂材质自动回退 Forward+）、Hi-Z 深度金字塔、4 级联世界空间辐射缓存（Radiance Cache）、基于辐射度引导防御性 MIS 的屏幕空间探针 GI（`rendering/hybrid_deferred/radiance_gi/*`）、光泽反射及自适应时间/À-trous 降噪。
- 跨后端 **双阶段 GPU Meshlet 遮挡剔除**（`rendering/hybrid_deferred/meshlet_culling/{enabled,min_triangles}`，默认开启且 `<65,536` 面低模场景自动零开销旁路）：基于 `MeshStorage` 按 `(surface, raster_lod)` 懒加载 `meshoptimizer` 簇缓存、半分辨率保守反向 Z `min` 遮挡 Hi-Z 金字塔与工作组原子聚合紧凑索引 `DrawIndexedIndirect`，同时加速 Depth Pre-Pass 与 5-MRT G-Buffer；并提供按需开启的 **Pre-Pass 融合单次光栅 `R32_UINT` Visibility Buffer + 8×8 Tile Morton 材质分桶 Compute 桥接**（`rendering/hybrid_deferred/visbuffer_bridge/enabled`，默认关闭，面向高密度微三角形 PBR 场景，原生兼容 SSAO 法线/粗糙度写出），不支持材质自动逐绘制回退硬件 G-Buffer 或 Forward+。
- 跨后端 **`GL_EXT_ray_query` 硬件光追**（Vulkan 与 macOS Metal）GI 与反射（`rendering/hybrid_deferred/radiance_gi/use_hardware_ray_tracing`，支持设备默认开启）：由 `MeshStorage` 按面懒加载 BLAS 缓存、`HybridRTScene` TLAS 构建器及 Metal 3 加速结构驱动（`drivers/metal/metal_acceleration_structure.*`）驱动，D3D12 及不支持的 GPU 自动回退软件体素 DDA 路径。
- 跨后端 **`RenderingDeviceGraph`** 增量依赖分级调度与只读布局切换共享，配合 Metal 并发 Compute 编码器合并（`drivers/metal/metal3_objects.*`），显著降低多 Pass 帧的编码器拆建与冗余栅栏开销。
- 模块化 `RendererRD::TemporalUpscaler` 抽象接口，提供 `VIEWPORT_SCALING_3D_MODE_FSR3`。
- 内置基于原生 RD 的 **AMD FSR 3.1.4** 超分辨率（支持 Vulkan、D3D12 与 macOS Metal，`thirdparty/amd-fsr3/`），并支持 Windows x86-64 可选动态加载 **`ffx_api` v2.4.0** 后端（`rendering/scaling_3d/fsr3_use_ffx_api`，`thirdparty/amd-ffx-api/`）；未部署外部 AMD DLL 时自动安全回退至原生 RD 实现。
- 增强 macOS **MetalFX Temporal** 超分（内置自动曝光 + macOS 14.4+ 共享 `TemporalInputPreparation` R8 Reactive Mask 防拖影），并新增 **MetalFX Frame Interpolation**（macOS 26.0+ `MTLFXFrameInterpolator` 2× 超帧、前景 2D/UI 重放防变形与 Metal 双 drawable 节奏呈现，开关位于 `rendering/scaling_3d/metal_fx_frame_interpolation_enabled` / `Viewport.metal_fx_frame_interpolation_enabled`）。
- 配套单元测试位于 `tests/servers/rendering/test_hybrid_deferred.cpp`、`tests/servers/rendering/test_rendering_device_graph.cpp`、`tests/servers/rendering/test_fsr3.cpp` 与 `tests/servers/rendering/test_metal_fx.cpp`。

**集成说明：**
- [AMD FSR 3.1.4 集成说明](thirdparty/amd-fsr3/GODOT.md) · [AMD `ffx_api` v2.4.0 与 DLL 查找规则](thirdparty/amd-ffx-api/GODOT.md)

## 快速构建参考

```bash
# 桌面编辑器（包含 Hybrid Deferred、FSR 3.1.4，并默认通过 mcp=auto 启用嵌入式 MCP）
scons platform=windows target=editor
scons platform=macos arch=arm64 target=editor metal=yes vulkan=no

# WebGPU Release 导出模板（建议使用 Emscripten 6.0.12+，启用引擎内置着色器预编译）
scons platform=web target=template_release threads=no webgpu=yes webgpu_precompile_shaders=yes optimize=speed

# 精简纯 WebGPU Release 模板（不含 WebGL2 回退）
scons platform=web target=template_release profile=platform/web/slim_webgpu.py optimize=speed
```

完整构建矩阵、CLI 参数、运行时选项与自动化测试请查看上述各模块专门文档。
