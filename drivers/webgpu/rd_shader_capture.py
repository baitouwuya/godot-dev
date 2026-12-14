"""Read GLSL from a Vulkan ShaderRD cache made with --generate-spirv-debug-info.

Captures preserve the actual ShaderCompiler output, including injected material GLSL.
They are not precompiled renderer cache inputs: driver capability defines can differ.
"""

import os
from pathlib import Path
import re
import struct


CACHE_VERSION = 4  # ShaderRD::save_shader_cache_bytes
VULKAN_CONTAINER = (0x43535247, 2, 0x43565053, 1)
# RenderingShaderContainer::to_bytes writes these structs directly, little-endian on the capture host.
CONTAINER = struct.Struct("<5I")
REFLECTION = struct.Struct("<Q14I")
BINDING = struct.Struct("<7I")  # type, binding, stages, length, writable, texture_type, texture_format
SPECIALIZATION = struct.Struct("<4I")
SHADER_HEADER = struct.Struct("<4I")
U32 = struct.Struct("<I")
# RenderingDeviceCommons 4.8 enum bounds (MAX is a valid non-image sentinel).
UNIFORM_TYPE_MAX = 13
TEXTURE_TYPE_MAX = 7
DATA_FORMAT_MAX = 232
STAGES = {0: "vertex", 1: "fragment", 4: "compute"}  # RenderingDeviceCommons::ShaderStage
SPIRV_MAGIC = 0x07230203
OP_STRING = 7
OP_EXT_INST_IMPORT = 11
OP_EXT_INST = 12
DEBUG_SOURCE = 35
DEBUG_SOURCE_CONTINUED = 102


def c_string(data):
    return data.split(b"\0", maxsplit=1)[0]


def source_text(data):
    if len(data) % 4:
        raise ValueError("Unaligned captured SPIR-V")
    words = tuple(word for word, in struct.iter_unpack("<I", data))
    if len(words) < 5 or words[0] != SPIRV_MAGIC:
        raise ValueError("Expected uncompressed Vulkan SPIR-V")
    strings, debug_imports, sources = {}, set(), []
    i = 5
    while i < len(words):
        count, opcode = words[i] >> 16, words[i] & 0xFFFF
        if count == 0 or i + count > len(words):
            raise ValueError("Invalid instruction in captured SPIR-V")
        if opcode in (OP_STRING, OP_EXT_INST_IMPORT):
            if count < 3:
                raise ValueError("Truncated SPIR-V literal string")
            text = c_string(data[(i + 2) * 4:(i + count) * 4])
            if opcode == OP_STRING:
                strings[words[i + 1]] = text
            elif text == b"NonSemantic.Shader.DebugInfo.100":
                debug_imports.add(words[i + 1])
        elif opcode == OP_EXT_INST and count < 5:
            raise ValueError("Truncated SPIR-V extended instruction")
        elif opcode == OP_EXT_INST and words[i + 3] in debug_imports:
            ext = words[i + 4]
            if ext == DEBUG_SOURCE and count == 7:
                if words[i + 6] not in strings:
                    raise ValueError("Missing SPIR-V DebugSource string")
                sources.append([strings[words[i + 6]]])
            elif ext == DEBUG_SOURCE_CONTINUED:
                if count != 6 or not sources or words[i + 5] not in strings:
                    raise ValueError("Invalid SPIR-V DebugSourceContinued")
                sources[-1].append(strings[words[i + 5]])
        i += count
    glsl_sources = [b"".join(chunks) for chunks in sources if b"#version" in chunks[0]]
    if len(glsl_sources) != 1:
        raise ValueError("Expected one GLSL DebugSource (use --generate-spirv-debug-info and a fresh cache)")
    return glsl_sources[0].decode("utf-8")


def stages_from_container(data):
    # Vulkan's container v2 / format v1 and GDSC v4 did not change in 4.8.
    # The 4.7 <Q13I4x> record was also 64 bytes: validate the shifted fields,
    # the reflected stage vector and every record boundary, not just the header.
    offset = 0

    def read(layout):
        nonlocal offset
        if offset + layout.size > len(data):
            raise ValueError("Truncated Godot 4.8 shader container (stale 4.7 cache?)")
        fields = layout.unpack_from(data, offset)
        offset += layout.size
        return fields

    *header, shader_count = read(CONTAINER)
    if tuple(header) != VULKAN_CONTAINER:
        raise ValueError(f"Expected Godot 4.8 Vulkan debug container, got {header}")
    (_, _, specs, pipeline, multiview, physical, dynamic, _, _, _, sets, push_size, push_mask,
     stages, name_bytes) = read(REFLECTION)
    if (not 1 <= shader_count <= 2 or stages != shader_count or pipeline not in (0, 1)
            or max(multiview, physical, dynamic) > 1 or (not push_size and push_mask)):
        raise ValueError("Invalid Godot 4.8 reflection (stale 4.7 or unsupported pipeline); recapture shaders")
    offset = (offset + name_bytes + 3) & ~3
    if offset > len(data):
        raise ValueError("Invalid Godot 4.8 shader name length")
    for _ in range(sets):
        uniforms, = read(U32)
        for _ in range(uniforms):
            kind, _, _, _, writable, texture_type, texture_format = read(BINDING)
            # TextureType and DataFormat may hold their MAX sentinel on non-image bindings.
            if kind >= UNIFORM_TYPE_MAX or writable > 1 or texture_type > TEXTURE_TYPE_MAX or texture_format > DATA_FORMAT_MAX:
                raise ValueError("Invalid Godot 4.8 reflection binding; expected 28 bytes, not 4.7's 20")
    for _ in range(specs):
        kind, _, _, _ = read(SPECIALIZATION)
        if kind > 2:
            raise ValueError("Invalid specialization constant type")
    reflected = [read(U32)[0] for _ in range(stages)]
    if (reflected != sorted(set(reflected)) or any(stage not in STAGES for stage in reflected)
            or (pipeline == 1 and reflected != [4]) or (pipeline == 0 and 4 in reflected)):
        raise ValueError("Invalid Godot 4.8 stage vector; discard stale or unsupported captures")
    result = []
    for _ in range(shader_count):
        stage, size, flags, decompressed = read(SHADER_HEADER)
        if stage not in reflected or flags or decompressed or not size or size % 4 or offset + size > len(data):
            raise ValueError("Expected uncompressed Godot 4.8 SPIR-V matching reflection; recapture with debug info")
        reflected.remove(stage)
        result.append({"stage": STAGES[stage], "source": source_text(data[offset:offset + size])})
        offset += size
    if offset != len(data):
        raise ValueError("Shader container has trailing or missing data")
    return result


def captures(cache: Path):
    if os.name == "nt":
        # ShaderRD uses two hashes in the same path. Relative paths hit MAX_PATH.
        path = str(cache.resolve())
        if not path.startswith("\\\\?\\"):
            path = "\\\\?\\UNC\\" + path[2:] if path.startswith("\\\\") else "\\\\?\\" + path
        cache = Path(path)
    for file in sorted(cache.rglob("*.vulkan.cache")):
        data = file.read_bytes()
        if data[:4] != b"GDSC":
            continue  # Ignore the Vulkan pipeline cache.
        if len(data) < 12:
            raise ValueError(f"{file}: truncated ShaderRD cache header")
        version, count = struct.unpack_from("<II", data, 4)
        if version != CACHE_VERSION:
            raise ValueError(f"{file}: unsupported ShaderRD cache version {version}")
        offset = 12
        for variant in range(count):
            if offset + 4 > len(data):
                raise ValueError(f"{file}:{variant}: truncated variant header")
            size, = struct.unpack_from("<I", data, offset)
            offset += 4
            if offset + size > len(data):
                raise ValueError(f"{file}:{variant}: truncated shader payload")
            if size:
                try:
                    stages = stages_from_container(data[offset:offset + size])
                except (ValueError, struct.error) as error:
                    raise ValueError(f"{file}:{variant}: {error}") from error
                yield file.parent.parent.name, f"{file.parent.name}/{file.name.split('.')[0]}/{variant}", stages
            offset += size
        if offset != len(data):
            raise ValueError(f"{file}: invalid ShaderRD cache length")


def key(binding, set_=0, **parameters):
    return {"set": set_, "binding": binding, **parameters}


def scene_profiles(mobile, flags):
    """Representative pipeline keys. Never enable material feedback or the native Hybrid route."""
    uber = "UBERSHADER" in flags
    if not mobile:
        # scene_override_options defers the two packed u32s but bakes point emulation (ID 2).
        # packed_1 bits 6/7/8 are specular lightmaps, feedback and Hybrid, not extra IDs.
        yield "", {
            "subgroup_lowering": "clustered_scene",
            "raw_depth": [key(i, 1) for i in (5, 6, 24)],
            "specialization": [{"id": i, "bits": value} for i, value in enumerate((0, 0, 0) if uber else (None, None, 0))],
        }
        return
    # Mobile uses integer packed_2 at ID 2 (luminance bit 0, feedback bit 1).
    # Ubershaders read these words from push constants, not specialization IDs.
    lightmaps = "USE_LIGHTMAP" in flags and not uber
    color = "MODE_RENDER_DEPTH" not in flags and not uber
    for specular in range(2 if lightmaps else 1):
        for luminance in range(2 if color else 1):
            suffix = ("_specular_lightmap" if specular else "") + ("_luminance_2x" if luminance else "")
            words = (0, specular << 31, luminance, 0)  # ID 3 is point emulation.
            yield suffix, {
                "raw_depth": [key(4, 1), key(5, 1)],
                "immutable_samplers": [key(2, equivalence=0)],
                "specialization": [{"id": i, "bits": value} for i, value in enumerate(words)],
            }


# SPIR-V image formats, not RenderingDevice::DataFormat values.
RGBA16F = 2
R8 = 15
EFFECT_OPTIONS = {
    "ScreenSpaceContactShadowsShaderRD": {"raw_depth": [key(0)], "storage_formats": [key(1, format=R8)]},
    "TaaResolveShaderRD": {"raw_depth": [key(1)], "storage_formats": [key(i, format=RGBA16F) for i in (0, 2, 3, 5)]},
    "MotionVectorsStoreShaderRD": {"raw_depth": [key(0)], "storage_formats": [key(1, format=RGBA16F)]},
}

# A subpass or multiview program is a different pass, not a single-view variant with a define removed.
UNSUPPORTED_VARIANTS = {"USE_MULTIVIEW", "USE_VRS", "SUBPASS", "MODE_RENDER_GBUFFER", "MODE_CACHE_CAPTURE", "HYBRID_DEFERRED"}
NATIVE_DEFINES = {"TEXTURE_STREAMING", "TEXTURE_STREAMING_DEPTH_PREPASS", "USE_VULKAN_MEMORY_MODEL"}
DEFINE = re.compile(r"^[ \t]*#[ \t]*define[ \t]+(\w+)\b[^\n]*", re.M)


def captured_jobs(label, cache):
    """Recompile assembled Vulkan GLSL at WebGPU's Vulkan 1.1 / SPIR-V 1.3 target."""
    found = False
    for shader, variant, stages in captures(cache):
        flags = {name for stage in stages for name in DEFINE.findall(stage["source"])}
        if shader == "VrsShaderRD" or flags & UNSUPPORTED_VARIANTS:
            continue
        if "USE_OCTMAP_ARRAY" in flags or any(re.search(r"^\s*#define\s+SDFGI_OCT_SIZE\s+(?!6\b)\d+", stage["source"], re.M) for stage in stages):
            raise ValueError(f"{shader}/{variant}: stale octmap defines; recapture on Godot 4.8")
        options = dict(EFFECT_OPTIONS.get(shader, {}))
        if shader == "ClusterRenderShaderRD":
            options.update(subgroup_lowering="cluster_raster", specialization=[{"id": 0, "bits": 0}])
        elif shader == "SdfgiPreprocessShaderRD":
            options["texture_barrier"] = True
        elif shader in {"ResolveShaderRD", "ResolveRasterShaderRD", "SsEffectsDownsampleShaderRD",
                        "ScreenSpaceReflectionDownsampleShaderRD"}:
            options["raw_depth"] = [key(0)]
        elif shader == "ScreenSpaceReflectionFilterShaderRD":
            options["storage_formats"] = [key(1, format=RGBA16F)]
        elif shader == "CopyShaderRD" and flags & {"MODE_SIMPLE_COPY_DEPTH", "MODE_LINEARIZE_DEPTH_COPY"}:
            options["raw_depth"] = [key(0)]

        for stage in stages:
            source = stage["source"]
            stage_defines = set(DEFINE.findall(source))
            if "RENDER_DRIVER_VULKAN" not in stage_defines:
                raise ValueError(f"{shader}/{variant}: missing Vulkan ShaderRD driver define")
            driver = "#define RENDER_DRIVER_WEBGPU"
            if shader in {"BlurRasterShaderRD", "ScreenSpaceContactShadowsShaderRD"} and "EMULATE_TRANSPARENT_BORDER" not in stage_defines:
                driver = "#define EMULATE_TRANSPARENT_BORDER\n" + driver

            def convert(match):
                name = match[1]
                if name == "RENDER_DRIVER_VULKAN":
                    return driver
                return "" if name in NATIVE_DEFINES else match[0]

            stage["source"] = DEFINE.sub(convert, source)
        profiles = [("", options)]
        if shader in {"SceneForwardClusteredShaderRD", "SceneForwardMobileShaderRD"}:
            profiles = scene_profiles(shader == "SceneForwardMobileShaderRD", flags)
        for suffix, profile in profiles:
            found = True
            yield {"id": f"{label}/{shader}/{variant}{suffix}", "options": {"non_uniform_derivatives": True, **profile},
                   "stages": stages, "disabled_capabilities": sorted(flags & NATIVE_DEFINES)}
    if not found:
        raise ValueError(f"No supported ShaderRD variants in {cache}")


def probe_job(path):
    sources = re.findall(r'\bsrc\.source_compute\s*=\s*"""(.*?)"""', path.read_text(encoding="utf-8"), re.S)
    if len(sources) != 1:
        raise ValueError(f"Expected one source_compute string in {path}")
    return {"id": "probe/rgba8-image2D", "stages": [{"stage": "compute", "source": sources[0]}]}
