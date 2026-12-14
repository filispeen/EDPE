#!/usr/bin/env python3
"""EDPE DXBC shader hash remapper and cb1 layout inspector.

Zero third-party dependencies for standalone DXBC inspection and cross-build
FNV-1a-64 / DXBC digest remapping. Also includes a RenderDoc subcommand
(`rdc-dump`) for extracting unique DXBC shaders and cb1 byte widths directly
from an `.rdc` capture inside RenderDoc's Python environment.

Examples:
  # Inspect a single DXBC blob or directory of shaders
  python tools/remap_dxbc_hashes.py inspect ./shaders_45/

  # Remap all hashes currently referenced by EDPE src/ from old dump to new dump
  python tools/remap_dxbc_hashes.py remap --old ./shaders_44 --new ./shaders_45 \
      --edpe-repo . --out remap_45.json

  # Extract unique shaders + cb1 layout stats from a RenderDoc capture
  # (run via RenderDoc Python Scripting or python with renderdoc module)
  python tools/remap_dxbc_hashes.py rdc-dump capture.rdc --out ./shaders_46
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import struct
import sys
from collections import defaultdict
from dataclasses import dataclass, asdict
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Set, Tuple

# Exact constants from src/shader_probe.h
FNV1A_64_OFFSET_BASIS = 1469598103934665603
FNV1A_64_PRIME = 1099511628211
MASK_64 = 0xFFFFFFFFFFFFFFFF

STAGE_NAMES = {
    0: "PS",
    1: "VS",
    2: "GS",
    3: "HS",
    4: "DS",
    5: "CS",
}

HEX64_RE = re.compile(r"0x([0-9A-Fa-f]{16})ull\b")
DXBC_4W_RE = re.compile(
    r"EdpeMatchesDxbcHash\([^,]+,\s*[^,]+,\s*"
    r"0x([0-9A-Fa-f]{8})u,\s*0x([0-9A-Fa-f]{8})u,\s*"
    r"0x([0-9A-Fa-f]{8})u,\s*0x([0-9A-Fa-f]{8})u\)"
)


def edpe_shader_hash(data: bytes) -> int:
    """Exact replica of EdpeShaderHash() from src/shader_probe.h."""
    h = FNV1A_64_OFFSET_BASIS
    for b in data:
        h = ((h ^ b) * FNV1A_64_PRIME) & MASK_64
    return h


def bswap32(v: int) -> int:
    return (
        ((v & 0x000000FF) << 24)
        | ((v & 0x0000FF00) << 8)
        | ((v & 0x00FF0000) >> 8)
        | ((v & 0xFF000000) >> 24)
    )


def parse_dxbc_chunks(data: bytes) -> Optional[Tuple[Tuple[int, int, int, int], Dict[str, bytes]]]:
    """Parse a DXBC container into (4-word header digest, {fourcc: payload})."""
    if len(data) < 32 or data[:4] != b"DXBC":
        return None
    d0, d1, d2, d3 = struct.unpack_from("<4I", data, 4)
    _ver, _total_size, chunk_count = struct.unpack_from("<3I", data, 20)
    if 32 + chunk_count * 4 > len(data):
        return None
    offsets = struct.unpack_from(f"<{chunk_count}I", data, 32)
    chunks: Dict[str, bytes] = {}
    for off in offsets:
        if off + 8 > len(data):
            continue
        fourcc = data[off : off + 4].decode("ascii", errors="replace")
        size = struct.unpack_from("<I", data, off + 4)[0]
        payload = data[off + 8 : off + 8 + size]
        chunks[fourcc] = payload
    return (d0, d1, d2, d3), chunks


def _read_cstring(buf: bytes, offset: int) -> str:
    if offset <= 0 or offset >= len(buf):
        return ""
    end = buf.find(b"\x00", offset)
    if end < 0:
        end = len(buf)
    return buf[offset:end].decode("ascii", errors="replace")


def parse_rdef(payload: bytes) -> Dict[str, object]:
    """Extract constant buffer byte widths and resource bindings from RDEF chunk."""
    if len(payload) < 28:
        return {"cbuffers": {}, "resources": []}
    cb_count, cb_off, rb_count, rb_off = struct.unpack_from("<4I", payload, 0)
    cbuffers: Dict[str, int] = {}
    for i in range(cb_count):
        base = cb_off + i * 24
        if base + 24 > len(payload):
            break
        name_off, _var_count, _var_off, byte_size, _flags, _cb_type = struct.unpack_from(
            "<6I", payload, base
        )
        name = _read_cstring(payload, name_off) or f"cb_idx_{i}"
        cbuffers[name] = byte_size

    resources: List[str] = []
    for i in range(rb_count):
        base = rb_off + i * 32
        if base + 32 > len(payload):
            break
        name_off, res_type, _ret_type, _dim, _num_samples, bind_point, bind_count, _flags = (
            struct.unpack_from("<8I", payload, base)
        )
        name = _read_cstring(payload, name_off) or f"res_{i}"
        resources.append(f"{res_type}:slot{bind_point}x{bind_count}:{name}")

    return {"cbuffers": cbuffers, "resources": sorted(resources)}


def parse_signature_chunk(payload: bytes) -> List[str]:
    """Extract semantic names + indices from ISGN/OSGN chunk."""
    if len(payload) < 8:
        return []
    elem_count, _unk = struct.unpack_from("<2I", payload, 0)
    entries: List[str] = []
    for i in range(elem_count):
        base = 8 + i * 24
        if base + 24 > len(payload):
            break
        name_off, sem_idx, _sys_val, _comp_type, reg, mask = struct.unpack_from(
            "<5IB", payload, base
        )
        name = _read_cstring(payload, name_off)
        entries.append(f"{name}{sem_idx}:v{reg}:m{mask:02x}")
    return entries


def extract_shex_fingerprint(
    payload: bytes,
    cb_row_min: int = 200,
    cb_row_max: int = 400,
) -> Tuple[str, int, str, List[int]]:
    """Build a cb1-shift-tolerant structural fingerprint from SHEX/SHDR bytecode.

    Normalizes SM4/SM5 immediate 32-bit constant buffer row indices in
    [cb_row_min, cb_row_max] so shaders recompiled after a cb1 row shift
    (such as Elite 4.4 336-row -> 4.5 335-row) produce the same fingerprint.
    """
    if len(payload) < 8:
        return "UNK", 0, "", []
    ver_tok, dword_count = struct.unpack_from("<2I", payload, 0)
    prog_type = (ver_tok >> 16) & 0xFFFF
    stage = STAGE_NAMES.get(prog_type, f"T{prog_type}")

    avail_dwords = min(dword_count, len(payload) // 4)
    tokens = list(struct.unpack_from(f"<{avail_dwords}I", payload, 0))

    # Walk SM4/SM5 instructions starting at dword 2
    idx = 2
    opcodes: List[int] = []
    norm_stream: List[int] = [ver_tok]
    while idx < len(tokens):
        op_tok = tokens[idx]
        opcode = op_tok & 0x7FF
        # Custom data blocks use dword 1 as length
        if opcode == 0x00B:  # D3D10_SB_OPCODE_CUSTOMDATA
            if idx + 1 >= len(tokens):
                break
            length = max(2, tokens[idx + 1])
            opcodes.append(opcode)
            norm_stream.append(op_tok)
            idx += length
            continue
        length = (op_tok >> 24) & 0x7F
        if length == 0:
            length = 1
        opcodes.append(opcode)
        norm_stream.append(op_tok)
        end = min(len(tokens), idx + length)
        for j in range(idx + 1, end):
            t = tokens[j]
            # Normalize small-integer CB row indices in the shifted range
            if cb_row_min <= t <= cb_row_max:
                norm_stream.append(0xC0B10000)
            else:
                norm_stream.append(t)
        idx = end

    fp_hash = hashlib.sha256(
        struct.pack(f"<{len(norm_stream)}I", *norm_stream)
    ).hexdigest()
    return stage, len(opcodes), fp_hash, opcodes


@dataclass
class ShaderRecord:
    path: str
    fnv64: str
    dxbc_le: List[str]
    dxbc_be: List[str]
    stage: str
    insn_count: int
    size: int
    norm_fp: str
    isgn: List[str]
    osgn: List[str]
    cbuffers: Dict[str, int]
    resources: List[str]
    opcodes_hash: str


def inspect_dxbc_bytes(data: bytes, path_label: str) -> Optional[ShaderRecord]:
    parsed = parse_dxbc_chunks(data)
    if parsed is None:
        return None
    digest, chunks = parsed
    shex = chunks.get("SHEX") or chunks.get("SHDR") or b""
    stage, insn_count, norm_fp, opcodes = extract_shex_fingerprint(shex)
    isgn = parse_signature_chunk(chunks.get("ISGN") or chunks.get("ISG1") or b"")
    osgn = parse_signature_chunk(chunks.get("OSGN") or chunks.get("OSG1") or b"")
    rdef = parse_rdef(chunks.get("RDEF") or b"")
    op_hash = hashlib.sha256(
        struct.pack(f"<{len(opcodes)}I", *opcodes)
    ).hexdigest() if opcodes else ""

    return ShaderRecord(
        path=path_label,
        fnv64=f"0x{edpe_shader_hash(data):016X}",
        dxbc_le=[f"0x{w:08X}" for w in digest],
        dxbc_be=[f"0x{bswap32(w):08X}" for w in digest],
        stage=stage,
        insn_count=insn_count,
        size=len(data),
        norm_fp=norm_fp,
        isgn=isgn,
        osgn=osgn,
        cbuffers=rdef["cbuffers"],
        resources=rdef["resources"],
        opcodes_hash=op_hash,
    )


def load_dxbc_dir(root: Path) -> List[ShaderRecord]:
    records: List[ShaderRecord] = []
    files = [root] if root.is_file() else sorted(root.rglob("*"))
    for p in files:
        if not p.is_file():
            continue
        try:
            data = p.read_bytes()
        except OSError:
            continue
        if len(data) < 32 or data[:4] != b"DXBC":
            continue
        rec = inspect_dxbc_bytes(data, str(p))
        if rec is not None:
            records.append(rec)
    return records


def extract_edpe_tracked_hashes(repo_root: Path) -> Tuple[Dict[str, List[str]], Dict[str, List[str]]]:
    """Scan EDPE src/ for tracked 64-bit FNV-1a hashes and 16-byte DXBC digests."""
    fnv_refs: Dict[str, List[str]] = defaultdict(list)
    dxbc_refs: Dict[str, List[str]] = defaultdict(list)
    src_dir = repo_root / "src"
    if not src_dir.is_dir():
        return fnv_refs, dxbc_refs

    for p in sorted(src_dir.rglob("*")):
        if p.suffix not in (".h", ".hpp", ".cpp"):
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        rel = str(p.relative_to(repo_root))
        for m in HEX64_RE.finditer(text):
            key = f"0x{m.group(1).upper()}"
            if rel not in fnv_refs[key]:
                fnv_refs[key].append(rel)
        for m in DXBC_4W_RE.finditer(text):
            key = "-".join(g.lower() for g in m.groups())
            if rel not in dxbc_refs[key]:
                dxbc_refs[key].append(rel)
    return fnv_refs, dxbc_refs


def _dxbc_key_variants(rec: ShaderRecord) -> Set[str]:
    le = "-".join(w[2:].lower() for w in rec.dxbc_le)
    be = "-".join(w[2:].lower() for w in rec.dxbc_be)
    return {le, be}


def remap_shaders(
    old_records: Sequence[ShaderRecord],
    new_records: Sequence[ShaderRecord],
    tracked_fnv: Optional[Dict[str, List[str]]] = None,
    tracked_dxbc: Optional[Dict[str, List[str]]] = None,
) -> Dict[str, object]:
    """Match old build shaders to new build shaders across cb1 shifts."""
    new_by_fnv: Dict[str, ShaderRecord] = {r.fnv64: r for r in new_records}
    new_by_norm: Dict[Tuple[str, str, Tuple[str, ...], Tuple[str, ...]], List[ShaderRecord]] = defaultdict(list)
    new_by_op: Dict[Tuple[str, str, Tuple[str, ...], Tuple[str, ...]], List[ShaderRecord]] = defaultdict(list)

    for r in new_records:
        sig_key = (r.stage, r.norm_fp, tuple(r.isgn), tuple(r.osgn))
        new_by_norm[sig_key].append(r)
        op_key = (r.stage, r.opcodes_hash, tuple(r.isgn), tuple(r.osgn))
        new_by_op[op_key].append(r)

    mapped = []
    unchanged = []
    unmatched = []

    for old in old_records:
        if tracked_fnv is not None or tracked_dxbc is not None:
            in_fnv = tracked_fnv and (old.fnv64 in tracked_fnv)
            in_dxbc = tracked_dxbc and any(k in tracked_dxbc for k in _dxbc_key_variants(old))
            if not (in_fnv or in_dxbc):
                continue

        refs = list(tracked_fnv.get(old.fnv64, [])) if tracked_fnv else []
        if tracked_dxbc:
            for k in _dxbc_key_variants(old):
                for rf in tracked_dxbc.get(k, []):
                    if rf not in refs:
                        refs.append(rf)

        if old.fnv64 in new_by_fnv:
            unchanged.append({
                "fnv64": old.fnv64,
                "stage": old.stage,
                "edpe_files": refs,
            })
            continue

        sig_key = (old.stage, old.norm_fp, tuple(old.isgn), tuple(old.osgn))
        cands = new_by_norm.get(sig_key, [])
        tier = "exact_normalized_cb1"
        if not cands:
            op_key = (old.stage, old.opcodes_hash, tuple(old.isgn), tuple(old.osgn))
            cands = new_by_op.get(op_key, [])
            tier = "opcode_and_signature_match"

        if cands:
            # Prefer closest bytecode size if multiple candidates exist
            cands = sorted(cands, key=lambda c: abs(c.size - old.size))
            best = cands[0]
            mapped.append({
                "old_fnv64": old.fnv64,
                "new_fnv64": best.fnv64,
                "old_dxbc_be": old.dxbc_be,
                "new_dxbc_be": best.dxbc_be,
                "stage": old.stage,
                "match_tier": tier,
                "ambiguous_count": len(cands),
                "edpe_files": refs,
                "old_path": old.path,
                "new_path": best.path,
            })
        else:
            unmatched.append({
                "old_fnv64": old.fnv64,
                "stage": old.stage,
                "insn_count": old.insn_count,
                "edpe_files": refs,
                "old_path": old.path,
            })

    return {
        "summary": {
            "mapped": len(mapped),
            "unchanged": len(unchanged),
            "unmatched": len(unmatched),
        },
        "mapped": mapped,
        "unchanged": unchanged,
        "unmatched": unmatched,
    }


def cmd_inspect(args: argparse.Namespace) -> int:
    records = load_dxbc_dir(Path(args.path))
    cb1_sizes: Set[int] = set()
    for r in records:
        for name, sz in r.cbuffers.items():
            if sz in (5360, 5376) or "scene" in name.lower() or name == "cb1":
                cb1_sizes.add(sz)
    out = {
        "count": len(records),
        "observed_scene_cb_sizes": sorted(cb1_sizes),
        "shaders": [asdict(r) for r in records],
    }
    text = json.dumps(out, indent=2)
    if args.out:
        Path(args.out).write_text(text, encoding="utf-8")
        print(f"Wrote {len(records)} shader record(s) to {args.out}")
    else:
        print(text)
    return 0


def cmd_remap(args: argparse.Namespace) -> int:
    old_recs = load_dxbc_dir(Path(args.old))
    new_recs = load_dxbc_dir(Path(args.new))
    tracked_fnv = tracked_dxbc = None
    if args.edpe_repo:
        tracked_fnv, tracked_dxbc = extract_edpe_tracked_hashes(Path(args.edpe_repo))
    result = remap_shaders(old_recs, new_recs, tracked_fnv, tracked_dxbc)
    text = json.dumps(result, indent=2)
    if args.out:
        Path(args.out).write_text(text, encoding="utf-8")
        s = result["summary"]
        print(
            f"Remap complete -> {args.out} "
            f"(mapped={s['mapped']}, unchanged={s['unchanged']}, unmatched={s['unmatched']})"
        )
    else:
        print(text)
    return 0


def cmd_rdc_dump(args: argparse.Namespace) -> int:
    """Dump unique VS/PS/CS DXBC blobs and cb1 byte widths from a RenderDoc .rdc capture."""
    try:
        import renderdoc as rd  # type: ignore
    except ImportError:
        print(
            "Error: 'renderdoc' Python module not found. Run this subcommand inside "
            "RenderDoc's Python Scripting environment or with renderdoc on PYTHONPATH.",
            file=sys.stderr,
        )
        return 2

    out_dir = Path(args.out)
    out_dir.mkdir(parents=True, exist_ok=True)

    cap = rd.OpenCaptureFile()
    status = cap.OpenFile(str(args.capture), "", None)
    if status != rd.ResultCode.Succeeded:
        print(f"Error opening capture {args.capture}: {status}", file=sys.stderr)
        return 1

    status, controller = cap.OpenCapture(rd.ReplayOptions(), None)
    if status != rd.ResultCode.Succeeded:
        print(f"Error replaying capture {args.capture}: {status}", file=sys.stderr)
        return 1

    dumped: Dict[str, Dict[str, object]] = {}
    cb1_byte_widths: Set[int] = set()

    def walk(actions):
        for act in actions:
            if act.flags & (rd.ActionFlags.Drawcall | rd.ActionFlags.Dispatch):
                controller.SetFrameEvent(act.eventId, False)
                state = controller.GetPipelineState()
                for stage in (rd.ShaderStage.Vertex, rd.ShaderStage.Pixel, rd.ShaderStage.Compute):
                    refl = state.GetShaderReflection(stage)
                    if refl is None or not refl.rawBytes:
                        continue
                    blob = bytes(refl.rawBytes)
                    fnv = f"0x{edpe_shader_hash(blob):016X}"
                    if fnv not in dumped:
                        st_name = str(stage).split(".")[-1].lower()
                        fname = f"{st_name}_{fnv}.dxbc"
                        (out_dir / fname).write_bytes(blob)
                        dumped[fnv] = {"file": fname, "stage": st_name, "first_eid": act.eventId}
                    # Record cb1 ByteWidth from D3D11 constant buffer bindings
                    try:
                        cb = state.GetConstantBlock(stage, 1, 0)
                        if cb.byteSize >= 4096:
                            cb1_byte_widths.add(int(cb.byteSize))
                    except Exception:
                        pass
            if act.children:
                walk(act.children)

    try:
        walk(controller.GetRootActions())
    finally:
        controller.Shutdown()
        cap.Shutdown()

    manifest = {
        "capture": str(args.capture),
        "unique_shaders": len(dumped),
        "cb1_byte_widths_ge_4096": sorted(cb1_byte_widths),
        "shaders": dumped,
    }
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    print(
        f"Dumped {len(dumped)} unique DXBC shader(s) to {out_dir}; "
        f"cb1 sizes >= 4096B: {sorted(cb1_byte_widths)}"
    )
    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="EDPE DXBC shader hash remapper & cb1 inspector")
    sub = p.add_subparsers(dest="cmd", required=True)

    p_ins = sub.add_parser("inspect", help="Inspect DXBC shader file(s)")
    p_ins.add_argument("path", help="DXBC file or directory")
    p_ins.add_argument("--out", help="Optional JSON output path")
    p_ins.set_defaults(func=cmd_inspect)

    p_rem = sub.add_parser("remap", help="Remap shader hashes between two DXBC directories")
    p_rem.add_argument("--old", required=True, help="Directory of previous-build DXBC shaders")
    p_rem.add_argument("--new", required=True, help="Directory of new-build DXBC shaders")
    p_rem.add_argument("--edpe-repo", help="Optional EDPE repo root to filter only tracked hashes")
    p_rem.add_argument("--out", help="Optional JSON output path")
    p_rem.set_defaults(func=cmd_remap)

    p_rdc = sub.add_parser("rdc-dump", help="Dump unique DXBC blobs and cb1 sizes from an .rdc capture")
    p_rdc.add_argument("capture", help="Path to RenderDoc .rdc file")
    p_rdc.add_argument("--out", required=True, help="Output directory for extracted DXBC files")
    p_rdc.set_defaults(func=cmd_rdc_dump)

    return p


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = build_parser().parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())