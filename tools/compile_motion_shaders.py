#!/usr/bin/env python3
"""
Build-time FXC DXBC precompiler for EDPE MotionPass compute shaders (Phase 2 / A1-Compiler).

Extracts the `kMotionShader` HLSL source from `src/motion_shader.h`, compiles all 6
MotionPass SM 5.0 compute shader variants with Microsoft `fxc.exe`, validates each
resulting DXBC container, and emits a deterministic C++20 header of embedded byte arrays.

Note on Wine/Proton defines:
  FXC compiles standard SM 5.0 DXBC; `GatherRed` and groupshared LDS are valid SM 5.0
  DXBC instructions natively supported by DXVK and RADV/ACO. `EDPE_NO_GATHER` and
  `EDPE_NO_LDS` were workarounds specifically for Wine's builtin `vkd3d-shader` HLSL
  compiler frontend, so FXC precompiled builds intentionally do not define them.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Sequence


@dataclass(frozen=True)
class ShaderVariant:
    symbol: str
    entry: str
    defines: tuple[str, ...]


MOTION_VARIANTS: tuple[ShaderVariant, ...] = (
    ShaderVariant(
        symbol="kMotionCsBaseDxbc",
        entry="cs",
        defines=(
            "EDPE_MOTION_HAS_WEAPON=0",
            "EDPE_MOTION_HAS_CELESTIAL=0",
            "EDPE_MOTION_GPU_CAMERAS=0",
        ),
    ),
    ShaderVariant(
        symbol="kMotionCsFullDxbc",
        entry="cs",
        defines=(
            "EDPE_MOTION_HAS_WEAPON=1",
            "EDPE_MOTION_HAS_CELESTIAL=1",
            "EDPE_MOTION_GPU_CAMERAS=0",
        ),
    ),
    ShaderVariant(
        symbol="kMotionCsGpuDxbc",
        entry="cs_gpu",
        defines=(
            "EDPE_MOTION_HAS_WEAPON=0",
            "EDPE_MOTION_HAS_CELESTIAL=0",
            "EDPE_MOTION_GPU_CAMERAS=1",
        ),
    ),
    ShaderVariant(
        symbol="kMotionCsCockpitTilesDxbc",
        entry="cs_cockpit_tiles",
        defines=("EDPE_COCKPIT_TILE_PASS=1",),
    ),
    ShaderVariant(
        symbol="kMotionCsFgDilateDxbc",
        entry="cs_fg_dilate_mvec",
        defines=("EDPE_FG_DILATE_PASS=1",),
    ),
    ShaderVariant(
        symbol="kMotionCsDiagDxbc",
        entry="cs_diag",
        defines=("EDPE_MOTION_DIAG_PASS=1",),
    ),
)


def extract_motion_shader_source(header_text: str, symbol: str = "kMotionShader") -> str:
    """Extract concatenated HLSL from adjacent C++ R\"(...)\" literals for `symbol`."""
    decl_re = re.compile(
        rf"(?:static\s+|inline\s+)?(?:constexpr\s+)?(?:const\s+)?char\s+{re.escape(symbol)}\s*\[\s*\]\s*=\s*"
    )
    match = decl_re.search(header_text)
    if not match:
        raise ValueError(f"Shader symbol '{symbol}' not found in header")

    cur = match.end()
    chunks: list[str] = []
    length = len(header_text)
    while cur < length:
        while cur < length and header_text[cur] in " \t\r\n":
            cur += 1
        rm = re.match(r'R"([^(\s]*)\(', header_text[cur:])
        if rm:
            delim = rm.group(1)
            body_start = cur + rm.end()
            end_tok = f'){delim}"'
            end_idx = header_text.find(end_tok, body_start)
            if end_idx == -1:
                raise ValueError(f"Unterminated raw string literal in '{symbol}'")
            chunks.append(header_text[body_start:end_idx])
            cur = end_idx + len(end_tok)
        elif header_text[cur : cur + 1] == ";":
            break
        else:
            raise ValueError(
                f"Unexpected token while parsing '{symbol}' at offset {cur}: "
                f"{header_text[cur:cur + 24]!r}"
            )

    hlsl = "".join(chunks)
    if not hlsl.strip():
        raise ValueError(f"Extracted HLSL source for '{symbol}' is empty")
    return hlsl


def validate_dxbc(bytecode: bytes, label: str) -> None:
    """Validate that a compiled blob is a well-formed, 4-byte aligned DXBC container."""
    if len(bytecode) < 32:
        raise ValueError(f"{label}: DXBC blob too small ({len(bytecode)} bytes, expected >= 32)")
    if (len(bytecode) % 4) != 0:
        raise ValueError(f"{label}: DXBC blob size ({len(bytecode)}) is not 4-byte aligned")
    if bytecode[:4] != b"DXBC":
        raise ValueError(f"{label}: DXBC magic mismatch (got {bytecode[:4]!r}, expected b'DXBC')")


def build_fxc_command(
    fxc_path: str,
    variant: ShaderVariant,
    hlsl_path: Path,
    dxbc_path: Path,
) -> list[str]:
    cmd = [
        fxc_path,
        "/nologo",
        "/T",
        "cs_5_0",
        "/O3",
        "/Ges",
        "/E",
        variant.entry,
    ]
    for define in variant.defines:
        cmd.extend(["/D", define])
    cmd.extend(["/Fo", str(dxbc_path), str(hlsl_path)])
    return cmd


def compile_variants(
    hlsl_source: str,
    fxc_path: str,
    variants: Sequence[ShaderVariant] = MOTION_VARIANTS,
    runner: Callable[..., subprocess.CompletedProcess[str]] = subprocess.run,
) -> dict[str, bytes]:
    """Compile all shader variants via fxc.exe and return validated DXBC byte blobs."""
    tmp_dir = Path(tempfile.mkdtemp(prefix="edpe_fxc_motion_"))
    compiled: dict[str, bytes] = {}
    try:
        hlsl_path = tmp_dir / "motion_shader.hlsl"
        hlsl_path.write_text(hlsl_source, encoding="utf-8", newline="\n")

        for variant in variants:
            dxbc_path = tmp_dir / f"{variant.symbol}.dxbc"
            cmd = build_fxc_command(fxc_path, variant, hlsl_path, dxbc_path)
            res = runner(cmd, capture_output=True, text=True)
            if res.returncode != 0:
                details = []
                if res.stdout and res.stdout.strip():
                    details.append(f"stdout:\n{res.stdout.rstrip()}")
                if res.stderr and res.stderr.strip():
                    details.append(f"stderr:\n{res.stderr.rstrip()}")
                detail_str = "\n".join(details) if details else "(no output)"
                raise RuntimeError(
                    f"fxc.exe failed for {variant.symbol} (entry={variant.entry}, exit={res.returncode}):\n"
                    f"{detail_str}"
                )
            if not dxbc_path.exists():
                raise RuntimeError(
                    f"fxc.exe succeeded for {variant.symbol} but did not create {dxbc_path}"
                )
            bytecode = dxbc_path.read_bytes()
            validate_dxbc(bytecode, variant.symbol)
            compiled[variant.symbol] = bytecode
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)
    return compiled


def format_byte_array(data: bytes, bytes_per_line: int = 16) -> str:
    lines: list[str] = []
    for offset in range(0, len(data), bytes_per_line):
        chunk = data[offset : offset + bytes_per_line]
        hex_vals = ", ".join(f"0x{b:02X}" for b in chunk)
        lines.append(f"    {hex_vals},")
    return "\n".join(lines)


def render_header(
    hlsl_source: str,
    compiled: dict[str, bytes],
    variants: Sequence[ShaderVariant] = MOTION_VARIANTS,
) -> str:
    """Render a deterministic C++20 header with embedded alignas(4) DXBC arrays."""
    sha256_hex = hashlib.sha256(hlsl_source.encode("utf-8")).hexdigest()
    parts: list[str] = [
        "// Auto-generated by tools/compile_motion_shaders.py -- DO NOT EDIT.",
        f"// Source HLSL SHA-256: {sha256_hex}",
        "#pragma once",
        "",
        "#include <cstddef>",
        "",
        "namespace edpe::precompiled {",
        "",
    ]
    for variant in variants:
        bytecode = compiled[variant.symbol]
        validate_dxbc(bytecode, variant.symbol)
        defs_str = ", ".join(variant.defines)
        parts.append(f"// Entry: {variant.entry} | Defines: {defs_str} | Size: {len(bytecode)} bytes")
        parts.append(f"alignas(4) inline constexpr unsigned char {variant.symbol}[] = {{")
        parts.append(format_byte_array(bytecode))
        parts.append("};")
        parts.append(f"inline constexpr std::size_t {variant.symbol}Size = sizeof({variant.symbol});")
        parts.append("")
    parts.append("} // namespace edpe::precompiled")
    parts.append("")
    return "\n".join(parts)


def write_header_if_changed(output_path: Path, content: str) -> bool:
    """Atomically write `content` to `output_path` if missing or byte-different. Returns True if written."""
    new_bytes = content.encode("utf-8")
    if output_path.exists():
        try:
            if output_path.read_bytes() == new_bytes:
                return False
        except OSError:
            pass

    output_path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(
        prefix=f".{output_path.name}.",
        suffix=".tmp",
        dir=str(output_path.parent),
    )
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(new_bytes)
        os.replace(tmp_path, output_path)
    finally:
        if tmp_path.exists():
            try:
                tmp_path.unlink()
            except OSError:
                pass
    return True


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Precompile EDPE MotionPass HLSL compute shaders with fxc.exe into a C++20 DXBC header."
    )
    parser.add_argument("--input", required=True, type=Path, help="Path to src/motion_shader.h")
    parser.add_argument("--output", required=True, type=Path, help="Path to output generated header")
    parser.add_argument("--fxc", required=True, help="Path to Microsoft fxc.exe")
    args = parser.parse_args(argv)

    try:
        header_text = args.input.read_text(encoding="utf-8")
        hlsl_source = extract_motion_shader_source(header_text)
        compiled = compile_variants(hlsl_source, args.fxc)
        header_content = render_header(hlsl_source, compiled)
        written = write_header_if_changed(args.output, header_content)
        summary = ", ".join(f"{v.symbol}={len(compiled[v.symbol])}B" for v in MOTION_VARIANTS)
        status = "wrote" if written else "unchanged"
        print(f"MotionPass FXC precompile ({status}): {summary}")
        return 0
    except Exception as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
