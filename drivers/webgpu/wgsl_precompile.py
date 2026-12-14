"""Precompile Godot RD shader variants with the same compiler used by the WebGPU driver."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import hashlib
from itertools import product
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from tint_cli.build import DRIVER, ROOT, build_host
from wgsl_bundle import CONTAINER, SHADER_PLAN_VERSION, read_bundle, serialize_plan_record, write_bundle
from rd_shader_capture import EFFECT_OPTIONS, captured_jobs, key, probe_job, scene_profiles


@contextmanager
def engine_directory():
    previous = Path.cwd()
    try:
        os.chdir(ROOT)
        yield
    finally:
        os.chdir(previous)


def shader_stages(path):
    if str(ROOT) not in sys.path:
        sys.path.insert(0, str(ROOT))
    from glsl_builders import RDHeaderStruct, include_file_in_rd_header

    # The generator resolves thirdparty/ includes relative to the engine root.
    with engine_directory():
        parsed = include_file_in_rd_header(str(path), RDHeaderStruct(), 0)
    if parsed is None or not (parsed.vertex_lines or parsed.compute_lines):
        raise ValueError(f"Expected a raster or compute shader: {path}")
    return {name: getattr(parsed, name + "_lines") for name in ("vertex", "fragment", "compute")
            if getattr(parsed, name + "_lines")}


def defines(names):
    return "".join(f"\n#define {name}\n" for name in names)


def assemble(lines, general="", variant="", globals_code="", uniforms="", sections=None, custom=""):
    """ShaderRD::_add_stage / _build_variant_code, for the generated RD stages."""
    sections = sections or {}
    out = []
    # glsl_builders joins the expanded lines with a trailing newline and NUL
    # before compressing the header. _add_stage splits the decompressed string.
    for line in [*lines, ""]:
        if line.startswith("#VERSION_DEFINES"):
            out.extend(("\n", general, variant, custom, "\n"))
            if uniforms:
                out.append("#define MATERIAL_UNIFORMS_USED\n")
            out.extend(f"#define {key}_CODE_USED\n" for key in sections)
            out.append("#define RENDER_DRIVER_WEBGPU\n#define samplerExternalOES sampler2D\n#define textureExternalOES texture2D\n")
        elif line.startswith("#MATERIAL_UNIFORMS"):
            out.append(uniforms)
        elif line.startswith("#GLOBALS"):
            out.append(globals_code)
        elif line.startswith("#CODE"):
            key = line.removeprefix("#CODE").replace(":", "").strip().upper()
            out.append(sections.get(key, ""))
        else:
            out.append(line + "\n")
    return "".join(out)


def builtin_jobs():
    """Named non-XR FP32 profile: includes dynamic lightmaps and clustered GI."""
    base = Path("servers/rendering/renderer_rd/shaders")
    jobs = []

    def add(path, variants, general=(), *, options=None, sections=None, globals_code=None):
        stages = shader_stages(base / (path + ".glsl"))
        for name, flags in variants.items():
            jobs.append({"id": f"{path}/{name}",
                         "options": {"non_uniform_derivatives": True, **(options or {})},
                         "stages": [{"stage": stage, "source": assemble(lines, defines(general), defines(flags),
                                                                     (globals_code or {}).get(stage, ""), sections=sections)}
                                    for stage, lines in stages.items()]})

    def default():
        return {"default": ()}

    def add_profiles(path, variants, profiles):
        for suffix, options in profiles:
            add(path, {name + suffix: flags for name, flags in variants.items()}, options=options)

    # Scene depth is a depth attachment or (with a compute resolve) R32F.
    # R32F is filterable only on adapters with Float32Filterable enabled.
    depth_view = {"raw_depth": [key(0)]}
    depth_profiles = (("", depth_view), ("_float", {}), ("_unfilterable", {"unfilterable_float": [key(0)]}))

    mobile = {"color": (), "lightmaps": ("USE_LIGHTMAP",), "shadow": ("MODE_RENDER_DEPTH", "SHADOW_PASS"),
              "shadow_dp": ("MODE_RENDER_DEPTH", "MODE_DUAL_PARABOLOID", "SHADOW_PASS"),
              "depth_material": ("MODE_RENDER_DEPTH", "MODE_RENDER_MATERIAL")}
    clustered = {"depth": ("MODE_RENDER_DEPTH",),
                 "depth_dp": ("MODE_RENDER_DEPTH", "MODE_DUAL_PARABOLOID"),
                 "depth_normal": ("MODE_RENDER_DEPTH", "MODE_RENDER_NORMAL_ROUGHNESS"),
                 "depth_voxel_gi": ("MODE_RENDER_DEPTH", "MODE_RENDER_NORMAL_ROUGHNESS", "MODE_RENDER_VOXEL_GI"),
                 "depth_material": ("MODE_RENDER_DEPTH", "MODE_RENDER_MATERIAL"),
                 "depth_sdf": ("MODE_RENDER_DEPTH", "MODE_RENDER_SDF")}
    # Preserve the renderer's bit order, omitting only multiview from its color flags.
    color_flags = (("separate_specular", "MODE_SEPARATE_SPECULAR"), ("lightmaps", "USE_LIGHTMAP"),
                   ("velocity", "MOTION_VECTORS"))
    for enabled in product((False, True), repeat=len(color_flags)):
        active = [pair for pair, on in zip(color_flags, enabled) if on]
        clustered["_".join(name for name, _ in active) or "color"] = tuple(flag for _, flag in active)

    def add_scene(is_mobile, variants):
        renderer = "forward_mobile" if is_mobile else "forward_clustered"
        path = f"{renderer}/scene_{renderer}"
        stages = shader_stages(base / (path + ".glsl"))
        for bounce, no_specular in product((False,) if is_mobile else (False, True), (False, True)):
            general = ["MAX_ROUGHNESS_LOD 7.0", "USE_RADIANCE_OCTMAP_ARRAY "]
            if not is_mobile:
                general.append("SDFGI_OCT_SIZE 6")
            general.append("MAX_DIRECTIONAL_LIGHT_DATA_STRUCTS 8")
            if bounce:
                general.append("MULTI_BOUNCE_OCCLUSION_ENABLED")
            if no_specular:
                general.append("SPECULAR_OCCLUSION_DISABLED")
            general.extend(("MAX_LIGHTMAP_TEXTURES 8", "MAX_LIGHTMAPS 8", "MATERIAL_UNIFORM_SET 3"))
            suffix = ("_multi_bounce" if bounce else "") + ("_no_specular_occlusion" if no_specular else "")
            for name, flags in variants.items():
                for uber in (False, True):
                    variant = ("UBERSHADER", *flags) if uber else flags
                    tag = ("uber_" if uber else "") + name + suffix
                    sources = [{"stage": stage, "source": assemble(lines, defines(general), defines(variant))}
                               for stage, lines in stages.items()]
                    for profile, options in scene_profiles(is_mobile, variant):
                        jobs.append({"id": f"{path}/{tag}{profile}", "stages": sources,
                                     "options": {"non_uniform_derivatives": True, **options}})

    add_scene(True, mobile)
    add_scene(False, clustered)
    add("effects/screen_space_contact_shadows", {f"read_{i}": (f"READ_COUNT {i}",) for i in (2, 3, 4)},
        ("EMULATE_TRANSPARENT_BORDER",), options=EFFECT_OPTIONS["ScreenSpaceContactShadowsShaderRD"])
    add("effects/taa_resolve", {"resolve": ("MODE_TAA_RESOLVE",)}, options=EFFECT_OPTIONS["TaaResolveShaderRD"])
    add("effects/motion_vectors_store", default(), options=EFFECT_OPTIONS["MotionVectorsStoreShaderRD"])
    add("canvas", {"quad": (), "ninepatch": ("USE_NINEPATCH",), "primitive": ("USE_PRIMITIVE",),
                   "primitive_points": ("USE_PRIMITIVE", "USE_POINT_SIZE"), "attributes": ("USE_ATTRIBUTES",),
                   "attributes_points": ("USE_ATTRIBUTES", "USE_POINT_SIZE")},
        ("MAX_LIGHTS 256", "SAMPLERS_BINDING_FIRST_INDEX 10"))
    add("cluster_render", default(), options={"subgroup_lowering": "cluster_raster", "specialization": [{"id": 0, "bits": 0}]})
    add("cluster_store", default())
    add("skeleton", {"3d": (), "2d": ("MODE_2D",)})
    add("particles", default(), ("SAMPLERS_BINDING_FIRST_INDEX 3",))
    add("particles_copy", {"fill": ("MODE_FILL_INSTANCES",), "sort": ("MODE_FILL_SORT_BUFFER", "USE_SORT_BUFFER")})
    add("environment/sky", {"full": (), "cube": ("USE_CUBEMAP_PASS",), "half": ("USE_HALF_RES_PASS",),
                            "quarter": ("USE_QUARTER_RES_PASS",)},
        ("MAX_DIRECTIONAL_LIGHT_DATA_STRUCTS 4", "SAMPLERS_BINDING_FIRST_INDEX 4"))
    add("effects/tonemap", {"normal": (), "lut": ("USE_1D_LUT",), "bicubic": ("USE_GLOW_FILTER_BICUBIC",),
                            "bicubic_lut": ("USE_GLOW_FILTER_BICUBIC", "USE_1D_LUT")})
    add("effects/tonemap_mobile", {"normal": (), "lut": ("USE_1D_LUT",)})
    add("effects/copy", {"color": ("MODE_SIMPLE_COPY",), "color_8bit": ("MODE_SIMPLE_COPY", "DST_IMAGE_8BIT"),
                         "mipmap": ("MODE_MIPMAP",), "set_color": ("MODE_SET_COLOR",)})
    add("effects/copy", {"depth": ("MODE_SIMPLE_COPY_DEPTH",), "linear_depth": ("MODE_LINEARIZE_DEPTH_COPY",)},
        options={"raw_depth": [key(0)]})
    add("effects/copy_to_fb", default())
    add("effects/octmap_downsampler_raster", default())
    add("effects/octmap_filter_raster", {"high": ("USE_HIGH_QUALITY",), "low": ("USE_LOW_QUALITY",)})
    add("effects/octmap_roughness_raster", default())
    add_profiles("effects/ss_effects_downsample", {
        "depth": (), "half_size": ("USE_HALF_SIZE",), "mips": ("GENERATE_MIPS",),
        "mips_half_size": ("GENERATE_MIPS", "USE_HALF_SIZE"), "half_buffers": ("USE_HALF_BUFFERS",),
        "half_buffers_half_size": ("USE_HALF_BUFFERS", "USE_HALF_SIZE"),
        "full_mips": ("GENERATE_MIPS", "GENERATE_FULL_MIPS"),
    }, depth_profiles)
    add("effects/resolve", {"gi": ("MODE_RESOLVE_GI",), "voxel_gi": ("MODE_RESOLVE_GI", "VOXEL_GI_RESOLVE"),
                            "depth": ("MODE_RESOLVE_DEPTH",)}, options={"raw_depth": [key(0)]})
    add("effects/resolve_raster", default(), options={"raw_depth": [key(0)]})
    add("effects/sort", {"block": ("MODE_SORT_BLOCK",), "step": ("MODE_SORT_STEP",), "inner": ("MODE_SORT_INNER",)})
    add("effects/luminance_reduce", {"first": ("READ_TEXTURE",), "reduce": (), "last": ("WRITE_LUMINANCE",)})
    add("effects/luminance_reduce_raster", {"first": ("FIRST_PASS",), "reduce": (), "last": ("FINAL_PASS",)})
    add("effects/ssil", {"normal": (), "base": ("SSIL_BASE",), "adaptive": ("ADAPTIVE",)})
    add("effects/ssil_importance_map", {
        "generate": ("GENERATE_MAP",), "process_a": ("PROCESS_MAPA",), "process_b": ("PROCESS_MAPB",),
    })
    add("effects/ssil_blur", {"non_smart": ("MODE_NON_SMART",), "smart": ("MODE_SMART",), "wide": ("MODE_WIDE",)})
    add("effects/ssil_interleave", {"non_smart": ("MODE_NON_SMART",), "smart": ("MODE_SMART",), "half": ("MODE_HALF",)})
    add("effects/ssao", {"normal": (), "base": ("SSAO_BASE",), "adaptive": ("ADAPTIVE",)})
    add("effects/ssao_importance_map", {
        "generate": ("GENERATE_MAP",), "process_a": ("PROCESS_MAPA",), "process_b": ("PROCESS_MAPB",),
    })
    add("effects/ssao_blur", {"non_smart": ("MODE_NON_SMART",), "smart": ("MODE_SMART",), "wide": ("MODE_WIDE",)})
    add("effects/ssao_interleave", {"non_smart": ("MODE_NON_SMART",), "smart": ("MODE_SMART",), "half": ("MODE_HALF",)})

    # The downsample and Hi-Z passes select a GLSL variant for each combination of odd input dimensions.
    odd_sizes = {"default": (), "odd_width": ("MODE_ODD_WIDTH",), "odd_height": ("MODE_ODD_HEIGHT",),
                 "odd_both": ("MODE_ODD_WIDTH", "MODE_ODD_HEIGHT")}
    add_profiles("effects/screen_space_reflection_downsample", odd_sizes, depth_profiles)
    # Hi-Z can read scene depth for mip 1, or any mip of its R32F pyramid.
    add_profiles("effects/screen_space_reflection_hiz", odd_sizes, depth_profiles)
    add("effects/screen_space_reflection", default())
    add("effects/screen_space_reflection", {"unfilterable_hiz": ()}, options={"unfilterable_float": [key(1)]})
    add_profiles("effects/screen_space_reflection_resolve", default(), (
        ("", depth_view),
        ("_unfilterable_hiz", {**depth_view, "unfilterable_float": [key(2)]}),
        ("_float", {}),
        ("_unfilterable", {"unfilterable_float": [key(0), key(2)]}),
    ))
    # SPIR-V Rgba16f. SSR filter's formatless dest aliases the SSR rgba16f color pyramid.
    add("effects/screen_space_reflection_filter", default(), options={"storage_formats": [key(1, format=2)]})
    return jobs


def dumps(value):
    return json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":"))


def run_shards(executable, jobs, directory, workers, shard_size=8):
    if not jobs:
        raise ValueError("No shader variants selected")
    if len({job["id"] for job in jobs}) != len(jobs):
        raise ValueError("Duplicate variant ID")
    directory.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="shards-", dir=directory) as temp:
        scratch = Path(temp)

        def invoke(batch, tag):
            inp, out = scratch / f"{tag}.json", scratch / f"{tag}.out.json"
            inp.write_text(dumps({"jobs": batch}), encoding="utf-8")
            proc = subprocess.run([str(executable), "--manifest", str(inp), "--out", str(out)],
                                  cwd=scratch, shell=False, capture_output=True, encoding="utf-8", errors="replace")
            if proc.returncode in (0, 2) and out.is_file():
                payload = json.loads(out.read_text(encoding="utf-8"))
                if payload.get("container") != CONTAINER or payload.get("schema") != SHADER_PLAN_VERSION:
                    raise RuntimeError("Stale tint_cli; rebuild the host compiler for Godot 4.8 / WGP2")
                if [entry["id"] for entry in payload["jobs"]] != [entry["id"] for entry in batch]:
                    raise RuntimeError(f"CLI result IDs differ for shard {tag}")
                return payload["jobs"], 0
            if len(batch) == 1:
                return [{"id": batch[0]["id"], "ok": False,
                         "diagnostic": f"Compiler terminated ({proc.returncode}): {proc.stdout}{proc.stderr}"}], 1
            pivot = len(batch) // 2
            left, lc = invoke(batch[:pivot], tag + "L")
            right, rc = invoke(batch[pivot:], tag + "R")
            return left + right, lc + rc + 1

        batches = [(jobs[start:start + shard_size], str(start)) for start in range(0, len(jobs), shard_size)]
        with ThreadPoolExecutor(max_workers=workers) as pool:
            shards = list(pool.map(lambda work: invoke(*work), batches))
    return [r for results, _ in shards for r in results], sum(count for _, count in shards)


def compiler_fingerprint():
    h = hashlib.sha256()
    for folder in (DRIVER, ROOT / "thirdparty/tint", ROOT / "thirdparty/spirv-tools",
                   ROOT / "thirdparty/spirv-headers", ROOT / "thirdparty/glslang"):
        # Compiler build fingerprint; include source contents (not binary timestamps or host paths).
        for parent, directories, names in os.walk(folder):
            directories[:] = sorted(name for name in directories if name != ".build")
            for name in sorted(names):
                path = Path(parent) / name
                if path.suffix not in {".cpp", ".cc", ".h", ".hpp", ".inc", ".json"} or name.endswith(".gen.h"):
                    continue
                h.update(path.relative_to(ROOT).as_posix().encode() + b"\0" + path.read_bytes() + b"\0")
    return h.hexdigest()


def cache_payload(jobs, records, fingerprint):
    """Persist complete plans: SPIR-V alone does not key specialization or remapping."""
    entries = {}
    for job, result in zip(jobs, records, strict=True):
        inputs = {"compiler": fingerprint, "options": job.get("options", {}),
                  "stages": {name: stage["sha256"] for name, stage in result["stages"].items()}}
        digest = hashlib.sha256(dumps(inputs).encode()).hexdigest()
        value = {k: result[k] for k in ("plan", "stages")}
        if digest in entries and entries[digest] != value:
            raise RuntimeError(f"Non-deterministic compilation: {result['id']}")
        entries[digest] = value
    return {"schema": SHADER_PLAN_VERSION, "container": CONTAINER, "compiler": fingerprint, "entries": entries}


def atomic_write(path, contents):
    if path.is_file() and path.read_bytes() == contents.encode("utf-8"):
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", newline="\n", dir=path.parent, delete=False) as file:
        temp = Path(file.name)
        file.write(contents)
    try:
        temp.replace(path)
    finally:
        temp.unlink(missing_ok=True)


def print_peaks(records):
    for renderer in ("forward_mobile", "forward_clustered"):
        variants = [record for record in records if record["ok"] and record["id"].startswith(renderer + "/")]
        for stage in ("vertex", "fragment"):
            if variants:
                peaks = {name: max(v["plan"]["limits"][stage][name] for v in variants) for name in ("T", "S", "B", "I", "U")}
                print(renderer, stage, peaks)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=DRIVER / ".build/wgsl_cache.json")
    parser.add_argument("--fingerprint-header", type=Path, help="generate only the runtime compiler identity, without Tint")
    parser.add_argument("--embed", type=Path, help="also generate a typed C++ plan table")
    parser.add_argument("--report", type=Path, default=DRIVER / ".build/shader_report.json")
    parser.add_argument("--cli", type=Path)
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    parser.add_argument("--cxx")
    parser.add_argument("--match", default="")
    parser.add_argument("--capture", nargs=2, metavar=("LABEL", "CACHE"), action="append",
                        help="compile assembled GLSL from a fresh Vulkan ShaderRD cache (repeatable)")
    parser.add_argument("--probe-script", type=Path, help="also test the raw RD compute source in main.gd")
    parser.add_argument("--bundle", type=Path, help="emit a project GDWGCACH .wgslcache bundle for Web preload")
    parser.add_argument("--uncompressed", action="store_true",
                        help="write raw uncompressed GDWGCACH bytes instead of gzip-compressed .wgslcache")
    parser.add_argument("--merge", type=Path, action="append", default=[],
                        help="merge existing .wgslcache bundle(s) into --bundle (repeatable; skips CLI if no --capture/--embed)")
    args = parser.parse_args()
    if args.fingerprint_header:
        if args.embed or args.bundle or args.merge or args.capture or args.probe_script:
            parser.error("--fingerprint-header is a standalone operation")
        from wgsl_embed import fingerprint_header

        atomic_write(args.fingerprint_header, fingerprint_header(compiler_fingerprint()))
        return 0
    if args.embed and (args.capture or args.probe_script):
        parser.error("--embed requires the built-in inputs, not captures")
    if args.merge and not args.bundle:
        parser.error("--merge requires --bundle")
    if args.merge and not args.capture and not args.probe_script and not args.embed:
        fingerprint = compiler_fingerprint()
        merged = {}
        for bundle_path in args.merge:
            merged.update(read_bundle(bundle_path, fingerprint))
        wire_bytes, raw_bytes = write_bundle(args.bundle, merged, compress=not args.uncompressed)
        mode = "raw" if args.uncompressed else f"gzip ({raw_bytes / 1024:.1f} KiB raw)"
        print(f"Merged {len(merged)} shader plan(s) into {args.bundle} ({wire_bytes / 1024:.1f} KiB {mode})")
        return 0
    cli = args.cli.resolve() if args.cli else build_host(cxx=args.cxx, jobs=args.jobs)
    jobs = ([job for label, cache in args.capture for job in captured_jobs(label, Path(cache))]
            if args.capture else builtin_jobs())
    if args.probe_script:
        jobs.append(probe_job(args.probe_script))
    jobs = [job for job in jobs if args.match in job["id"]]
    records, crashes = run_shards(cli, jobs, args.report.resolve().parent, args.jobs)
    for job, record in zip(jobs, records, strict=True):
        if "disabled_capabilities" in job:
            record["disabled_capabilities"] = job["disabled_capabilities"]
    atomic_write(args.report, dumps({"crashes": crashes, "jobs": records}) + "\n")
    failures = [record for record in records if not record["ok"]]
    for record in failures:
        print(f"{record['id']}: {record['diagnostic']}", file=sys.stderr)
    print(f"{len(records) - len(failures)}/{len(records)} variants translated, {crashes} abnormal CLI exits")
    print_peaks(records)
    if failures or crashes:
        return 1
    fingerprint = compiler_fingerprint()
    if args.bundle:
        entries = {}
        for bundle_path in args.merge:
            entries.update(read_bundle(bundle_path, fingerprint))
        for job, record in zip(jobs, records, strict=True):
            if record.get("ok"):
                rec_key, rec_bytes = serialize_plan_record(fingerprint, job, record)
                entries[rec_key] = rec_bytes
        wire_bytes, raw_bytes = write_bundle(args.bundle, entries, compress=not args.uncompressed)
        mode = "raw" if args.uncompressed else f"gzip ({raw_bytes / 1024:.1f} KiB raw)"
        print(f"Wrote {len(entries)} precompiled shader plan(s) to {args.bundle} ({wire_bytes / 1024:.1f} KiB {mode})")
    if args.capture or args.probe_script:
        return 0  # Captures feed --report / --bundle, not the engine built-in cache table.
    payload = cache_payload(jobs, records, fingerprint)
    atomic_write(args.output, dumps(payload) + "\n")
    if args.embed:
        from wgsl_embed import embedded_header

        atomic_write(args.embed, embedded_header(jobs, records, payload["compiler"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
