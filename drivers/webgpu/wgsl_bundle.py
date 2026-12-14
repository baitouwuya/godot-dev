"""Serialize and merge precompiled WebGPU ShaderPlan records into GDWGCACH bundles."""

import gzip
import re
from pathlib import Path
import struct

BUNDLE_MAGIC = b"GDWGCACH"
GZIP_MAGIC = b"\x1f\x8b"
BUNDLE_VERSION = 1
RECORD_MAGIC = b"GDSHPLAN"
RECORD_VERSION = 1
SHADER_PLAN_VERSION = 1
CONTAINER = "WGP2"
MAX_ENTRIES = 4096
MAX_KEY_BYTES = 8192
MAX_RECORD_BYTES = 512 * 1024
MAX_CACHE_BYTES = 64 * 1024 * 1024

# CompileOptions defaults and the bit order in webgpu_shader_plan_cache.cpp.
OPTION_FLAGS = (
    ("uniform_memory_fences", False),
    ("texture_barrier", False),
    ("promote_narrow_storage", True),
    ("non_uniform_derivatives", False),
    ("flip_vertex_y", True),
)

STAGES = ("vertex", "fragment", "compute")
ROLES = {
    "texture": 0,
    "sampler": 1,
    "storage_buffer": 2,
    "storage_texture": 3,
    "uniform_buffer": 4,
    "push_constant": 5,
}
SUBGROUP_LOWERING = {
    "none": 0,
    "clustered_scene": 1,
    "cluster_raster": 2,
}


def plan_fingerprint(compiler_hash: str) -> str:
    if not re.fullmatch(r"[0-9a-f]{64}", compiler_hash):
        raise ValueError("Expected a SHA-256 compiler fingerprint")
    return f"{CONTAINER}:{compiler_hash}:plan-{SHADER_PLAN_VERSION}"


def _pack_string(buf: bytearray, text: str) -> None:
    encoded = text.encode("utf-8")
    buf += struct.pack("<I", len(encoded))
    buf += encoded


def _binding_tuple(entry: dict, default_role: str = "texture") -> tuple[int, int, int, int]:
    role_name = str(entry.get("role", default_role)).lower()
    return (
        int(entry.get("set", 0)),
        int(entry["binding"]),
        int(entry.get("element", 0)),
        ROLES[role_name],
    )


def _format_binding_key(k: tuple[int, int, int, int]) -> str:
    return f"{k[0]}.{k[1]}.{k[2]}.{k[3]}"


def make_plan_key(compiler_hash: str, stages: dict, options: dict) -> str:
    """Build the exact cache key expected by webgpu_shader_plan_cache.cpp."""
    fingerprint = plan_fingerprint(compiler_hash)
    stage_tokens = []
    for stage_name in STAGES:
        meta = stages.get(stage_name)
        stage_tokens.append(f"{stage_name}:{meta['sha256'] if meta else '-'}")

    spec_items = sorted(
        (int(item["id"]), None if item.get("bits") is None else int(item["bits"]))
        for item in options.get("specialization", [])
    )
    spec_str = ",".join(f"{sid}:{'-' if bits is None else bits}" for sid, bits in spec_items)

    raw_depth = sorted({_binding_tuple(e, "texture") for e in options.get("raw_depth", [])})
    unfilterable = sorted({_binding_tuple(e, "texture") for e in options.get("unfilterable_float", [])})
    storage_formats = sorted(
        (_binding_tuple({**e, "role": "storage_texture"}, "storage_texture"), int(e["format"]))
        for e in options.get("storage_formats", [])
    )
    atomic_images = sorted(
        (_binding_tuple({**e, "role": "storage_texture"}, "storage_texture"), int(e["format"]))
        for e in options.get("atomic_images", [])
    )
    immutable_samplers = sorted(
        (_binding_tuple(e, "sampler"), int(e["equivalence"]))
        for e in options.get("immutable_samplers", [])
    )

    flags = "".join("1" if options.get(name, default) else "0" for name, default in OPTION_FLAGS)
    subgroup = SUBGROUP_LOWERING[str(options.get("subgroup_lowering", "none")).lower()]

    return (
        f"v={SHADER_PLAN_VERSION};compiler={fingerprint};stages={','.join(stage_tokens)};"
        f"options=spec=[{spec_str}];"
        f"raw=[{','.join(_format_binding_key(k) for k in raw_depth)}];"
        f"unfilterable=[{','.join(_format_binding_key(k) for k in unfilterable)}];"
        f"storage=[{','.join(f'{_format_binding_key(k)}:{v}' for k, v in storage_formats)}];"
        f"atomic=[{','.join(f'{_format_binding_key(k)}:{v}' for k, v in atomic_images)}];"
        f"immutable=[{','.join(f'{_format_binding_key(k)}:{v}' for k, v in immutable_samplers)}];"
        f"flags={flags};subgroup={subgroup}"
    )


def serialize_plan_record(compiler_hash: str, job: dict, result: dict) -> tuple[str, bytes]:
    """Serialize one tint_cli compilation result into a GDSHPLAN v1 binary record."""
    fingerprint = plan_fingerprint(compiler_hash)
    stages = result["stages"]
    plan = result["plan"]
    key = make_plan_key(compiler_hash, stages, job.get("options", {}))

    buf = bytearray()
    buf += RECORD_MAGIC
    buf += struct.pack("<II", RECORD_VERSION, SHADER_PLAN_VERSION)
    _pack_string(buf, fingerprint)
    _pack_string(buf, key)

    for stage_name in STAGES:
        meta = stages.get(stage_name)
        if meta:
            buf.append(1)
            buf += bytes.fromhex(meta["sha256"])
        else:
            buf.append(0)
            buf += bytes(32)

    bindings = plan["bindings"]
    buf += struct.pack("<I", len(bindings))
    for binding in bindings:
        k = _binding_tuple(binding, "texture")
        buf += struct.pack("<IIIB", k[0], k[1], k[2], k[3])
        buf += struct.pack(
            "<IIBBB",
            int(binding["group"]),
            int(binding["slot"]),
            int(binding["stages"]),
            1 if binding["read_only"] else 0,
            int(binding["sampler_type"]),
        )
        fmt = binding["format"]
        buf += struct.pack(
            "<IIIBBBBBBBBB",
            int(fmt["logical"]),
            int(fmt["physical"]),
            int(fmt["dimension"]),
            1 if fmt["arrayed"] else 0,
            1 if fmt["multisampled"] else 0,
            1 if fmt["depth_only_view"] else 0,
            int(fmt["access"]),
            int(fmt["sample_type"]),
            int(fmt["conversion"]),
            int(fmt["bits"]),
            int(fmt["channels"]),
            1 if fmt["atomic_buffer"] else 0,
        )
        aliases = binding.get("aliases", [])
        buf += struct.pack("<I", len(aliases))
        for alias in aliases:
            ak = _binding_tuple(alias, "sampler")
            buf += struct.pack("<IIIB", ak[0], ak[1], ak[2], ak[3])

    for stage_name in STAGES:
        limits = plan["limits"][stage_name]
        buf += struct.pack("<5I", *(int(limits[c]) for c in "TSBIU"))

    pc = plan["push_constant"]
    buf += struct.pack("<IBII", int(pc["size"]), int(pc["stages"]), int(pc["group"]), int(pc["slot"]))
    buf.append(1 if plan["uses_texture_barrier"] else 0)

    present_stages = [(idx, name, stages[name]) for idx, name in enumerate(STAGES) if name in stages]
    buf += struct.pack("<I", len(present_stages))
    for idx, _, meta in present_stages:
        buf.append(idx)
        _pack_string(buf, meta["entry_point"])
        _pack_string(buf, meta["wgsl"])
        override_ids = meta.get("override_ids", [])
        buf += struct.pack("<I", len(override_ids))
        for oid in override_ids:
            buf += struct.pack("<I", int(oid))

    _pack_string(buf, result.get("diagnostic", ""))
    if len(buf) > MAX_RECORD_BYTES or len(key.encode("utf-8")) > MAX_KEY_BYTES:
        raise ValueError(f"{job['id']}: plan exceeds the WebGPU runtime cache limits")
    return key, bytes(buf)


def _check_record(key: str, record: bytes, expected_compiler: str | None) -> str:
    # The outer GDWGCACH v1 format is independent of the engine/container ABI.
    match = re.match(rf"v={SHADER_PLAN_VERSION};compiler={CONTAINER}:([0-9a-f]{{64}}):plan-{SHADER_PLAN_VERSION};stages=", key)
    if not match or (expected_compiler is not None and match[1] != expected_compiler):
        raise ValueError("Stale or mismatched WebGPU shader plan; regenerate with the current WGP2 compiler")
    header = bytearray(RECORD_MAGIC + struct.pack("<II", RECORD_VERSION, SHADER_PLAN_VERSION))
    _pack_string(header, plan_fingerprint(match[1]))
    _pack_string(header, key)
    if not record.startswith(header) or len(record) < len(header) + 33 * len(STAGES):
        raise ValueError("Invalid GDSHPLAN record version, fingerprint or key")
    return match[1]


def read_bundle(path: Path, expected_compiler: str | None = None) -> dict[str, bytes]:
    data = path.read_bytes()
    if data[:2] == GZIP_MAGIC:
        data = gzip.decompress(data)
    if len(data) < 16 or data[:8] != BUNDLE_MAGIC:
        raise ValueError(f"{path}: invalid GDWGCACH bundle magic")
    version, count = struct.unpack_from("<II", data, 8)
    if version != BUNDLE_VERSION:
        raise ValueError(f"{path}: unsupported GDWGCACH version {version}")
    if not 0 < count <= MAX_ENTRIES:
        raise ValueError(f"{path}: invalid GDWGCACH record count {count}")
    total = 0
    offset = 16
    entries: dict[str, bytes] = {}
    for _ in range(count):
        if offset + 8 > len(data):
            raise ValueError(f"{path}: truncated record header")
        key_len, data_len = struct.unpack_from("<II", data, offset)
        offset += 8
        total += data_len
        if not 0 < key_len <= MAX_KEY_BYTES or not 0 < data_len <= MAX_RECORD_BYTES or total > MAX_CACHE_BYTES:
            raise ValueError(f"{path}: record exceeds WebGPU cache limits")
        if offset + key_len + data_len > len(data):
            raise ValueError(f"{path}: truncated record body")
        key = data[offset:offset + key_len].decode("utf-8")
        offset += key_len
        rec = data[offset:offset + data_len]
        offset += data_len
        expected_compiler = _check_record(key, rec, expected_compiler)
        if key in entries:
            raise ValueError(f"{path}: duplicate shader plan key")
        entries[key] = rec
    if offset != len(data):
        raise ValueError(f"{path}: trailing GDWGCACH data")
    return entries


def write_bundle(path: Path, entries: dict[str, bytes], compress: bool = True) -> tuple[int, int]:
    if not 0 < len(entries) <= MAX_ENTRIES or sum(map(len, entries.values())) > MAX_CACHE_BYTES:
        raise ValueError("Empty or oversized GDWGCACH bundle")
    compiler = None
    buf = bytearray()
    buf += BUNDLE_MAGIC
    buf += struct.pack("<II", BUNDLE_VERSION, len(entries))
    for key in sorted(entries.keys()):
        key_bytes = key.encode("utf-8")
        rec = entries[key]
        if len(key_bytes) > MAX_KEY_BYTES or len(rec) > MAX_RECORD_BYTES:
            raise ValueError("Shader plan exceeds WebGPU cache limits")
        compiler = _check_record(key, rec, compiler)
        buf += struct.pack("<II", len(key_bytes), len(rec))
        buf += key_bytes
        buf += rec
    raw = bytes(buf)
    payload = gzip.compress(raw, compresslevel=6, mtime=0) if compress else raw
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(payload)
    return len(payload), len(raw)
