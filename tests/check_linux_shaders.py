#!/usr/bin/env python3
"""
Regression test for Linux/Proton (Wine builtin d3dcompiler_47 / vkd3d-shader)
shader compilation hangs and incompatibilities (Issue #33).

Checks:
  1. No raw D3DCOMPILE_OPTIMIZATION_LEVEL3 in src/ outside Wine-guarded helpers.
  2. Every HLSL shader calling isfinite(...) defines #define isfinite(x) locally.
  3. No [unroll] on loops initialized from a runtime SV_GroupIndex variable.
  4. ResidualFlow shaders do not wrap evalSadE/evalSadQ calls in [unroll] loops
     and keep inline call-site counts bounded to avoid vkd3d-shader IR hangs.
  5. Optional (--vkd3d): compiles extracted HLSL shaders with vkd3d-compiler
     under a per-shader timeout when HLSL input is supported.
"""

from __future__ import annotations

import argparse
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC_DIR = ROOT / "src"

ALLOWED_O3_FILES = {
    "src/d3d_compile_flags.h",
    "src/motion_pass.cpp",
    "src/residual_flow_pass.cpp",
    "src/taa_pass.cpp",
}

# Embedded HLSL shader literals to validate with vkd3d-compiler when --vkd3d is used:
# (relative_path, symbol_name, entry_point, profile, extra_defines)
VKD3D_TARGETS: list[tuple[str, str, str, str, list[str]]] = [
    ("src/motion_shader.h", "kMotionShader", "cs", "cs_5_0",
     ["EDPE_MOTION_HAS_WEAPON=0", "EDPE_MOTION_HAS_CELESTIAL=0", "EDPE_MOTION_GPU_CAMERAS=0", "EDPE_NO_GATHER=1"]),
    ("src/motion_shader.h", "kMotionShader", "cs", "cs_5_0",
     ["EDPE_MOTION_HAS_WEAPON=1", "EDPE_MOTION_HAS_CELESTIAL=1", "EDPE_MOTION_GPU_CAMERAS=0", "EDPE_NO_GATHER=1"]),
    ("src/motion_shader.h", "kMotionShader", "cs_cockpit_tiles", "cs_5_0",
     ["EDPE_COCKPIT_TILE_PASS=1", "EDPE_NO_LDS=1"]),
    ("src/motion_shader.h", "kMotionShader", "cs_fg_dilate_mvec", "cs_5_0",
     ["EDPE_FG_DILATE_PASS=1", "EDPE_NO_LDS=1"]),
    ("src/motion_shader.h", "kMotionShader", "cs_diag", "cs_5_0",
     ["EDPE_MOTION_DIAG_PASS=1"]),
    ("src/residual_flow_shader.h", "kRFlowPyr0Shader", "cs_rflow_pyr0", "cs_5_0", []),
    ("src/residual_flow_shader.h", "kRFlowPyr1Shader", "cs_rflow_pyr1", "cs_5_0", []),
    ("src/residual_flow_shader.h", "kRFlowCoarseShader", "cs_rflow_coarse", "cs_5_0", []),
    ("src/residual_flow_shader.h", "kRFlowRefineShader", "cs_rflow_refine", "cs_5_0", []),
    ("src/residual_flow_shader.h", "kRFlowApplyShader", "cs_rflow_apply", "cs_5_0", ["EDPE_NO_LDS=1"]),
    ("src/residual_flow_shader.h", "kRFlowApplyShader", "cs_rflow_apply", "cs_5_0", ["EDPE_NO_LDS=1", "EDPE_RFLOW_INPLACE=1"]),
    ("src/taa_shader.h", "kTaaPrepassShader", "cs_taa_prepass", "cs_5_0", ["EDPE_NO_LDS=1"]),
    ("src/taa_shader.h", "kTaaPatchDivShader", "cs_taa_patch_div", "cs_5_0", ["EDPE_NO_LDS=1"]),
    ("src/taa_shader.h", "kTaaResolveShader", "cs_taa_resolve", "cs_5_0", ["EDPE_NO_LDS=1"]),
    ("src/taa_shader.h", "kTaaPostRcasShader", "cs_taa_post_rcas", "cs_5_0", ["EDPE_NO_LDS=1"]),
    ("src/taa_shader.h", "kTaaBlitShader", "ps_taa_blit", "ps_5_0", []),
    ("src/taa_shader.h", "kBasicTaaResolveShader", "cs_basic_taa_resolve", "cs_5_0", ["EDPE_NO_LDS=1"]),
    ("src/taa_shader.h", "kBasicTaaResolveShader", "cs_basic_taa_resolve", "cs_5_0", ["EDPE_NO_LDS=1", "EDPE_BASIC_TAA_INLINE_MV=1"]),
    ("src/taa_shader.h", "kBasicTaaResolveShader", "cs_basic_taa_resolve", "cs_5_0", ["EDPE_NO_LDS=1", "EDPE_BASIC_TAA_INLINE_MV=1", "EDPE_TAA_SDR=1"]),
    ("src/ui_layer.cpp", "kUiLayerCompositeCsHlsl", "cs_main", "cs_5_0", ["EDPE_NO_LDS=1"]),
    ("src/ui_layer.cpp", "kUiLayerCompositePsHlsl", "ps_main", "ps_5_0", []),
    ("src/ui_blur_pass.cpp", "kUiBlurVsHlsl", "vs_main", "vs_4_0", []),
    ("src/ui_blur_pass.cpp", "kUiBlurPsHlsl", "ps_main", "ps_4_0", []),
    ("src/weapon_motion_shader.h", "kWeaponMotionRasterShader", "vs_main", "vs_5_0", []),
    ("src/weapon_motion_shader.h", "kWeaponMotionRasterShader", "ps_main", "ps_5_0", []),
    ("src/dittosr_shader.h", "kDittoSrConvertHlsl", "main", "cs_5_0", ["EDPE_NO_LDS=1"]),
    ("src/dittosr_shader.h", "kDittoSrMotionHlsl", "main", "cs_5_0", ["EDPE_NO_LDS=1"]),
    ("src/dittosr_shader.h", "kDittoSrUpscaleHlsl", "main", "cs_5_0", ["EDPE_NO_LDS=1"]),
    ("src/dittosr_shader.h", "kDittoSrUpscaleHlsl", "main", "cs_5_0", ["EDPE_NO_LDS=1", "ANTI_SHIMMER=1"]),
    ("src/dittosr_shader.h", "kDittoSrUpscaleHlsl", "main", "cs_5_0", ["EDPE_NO_LDS=1", "FUSED_MOTION=1"]),
    ("src/dittosr_shader.h", "kDittoSrUpscaleHlsl", "main", "cs_5_0", ["EDPE_NO_LDS=1", "FUSED_MOTION=1", "ANTI_SHIMMER=1"]),
    ("src/dittosr_shader.h", "kDittoSrSharpenHlsl", "main", "cs_5_0", []),
    ("src/flare_stab.h", "kFlareStabilizeDepthCsHlsl", "cs_main", "cs_5_0", []),
    ("src/flare_stab.h", "kFlareColorStabCsHlsl", "cs_main", "cs_5_0", []),
    ("src/flare_stab.h", "kFlareAddCompositePsHlsl", "ps_main", "ps_5_0", []),
    ("src/bloom_stab.h", "kBloomStabilizeCsHlsl", "cs_main", "cs_5_0", []),
    ("src/tonemap_dither.h", "kTonemapDitherResolvePsHlsl", "ps_main", "ps_5_0", []),
    ("src/linear_blit_pass.cpp", "kLinearBlitShader", "ps_main", "ps_5_0", []),
    ("src/gbuffer_debug_shader.h", "kGBufferDebugShader", "vs_main", "vs_5_0", []),
    ("src/gbuffer_debug_shader.h", "kGBufferDebugShader", "ps_main", "ps_5_0", []),
    ("src/gbuffer_reactive_shader.h", "kGBufferReactiveMaskShader", "cs_main", "cs_5_0", []),
    ("src/specular_aa_shader.h", "kSpecularAaShader", "cs_main", "cs_5_0", []),
]


def extract_raw_shader_blocks(text: str) -> list[tuple[str, str]]:
    """Extract (symbol_name, concatenated_hlsl_source) for C++ R"(...)" shader constants."""
    results: list[tuple[str, str]] = []
    decl_re = re.compile(
        r"(?:static\s+|inline\s+)?(?:constexpr\s+)?const\s+char\s+(\w+)\s*\[\s*\]\s*=\s*"
        r"|(?:static\s+|inline\s+)?constexpr\s+char\s+(\w+)\s*\[\s*\]\s*=\s*"
    )
    pos = 0
    while True:
        m = decl_re.search(text, pos)
        if not m:
            break
        name = m.group(1) or m.group(2)
        cur = m.end()
        chunks: list[str] = []
        while cur < len(text):
            while cur < len(text) and text[cur] in " \t\r\n":
                cur += 1
            rm = re.match(r'R"([^(\s]*)\(', text[cur:])
            if rm:
                delim = rm.group(1)
                body_start = cur + rm.end()
                end_tok = f'){delim}"'
                end_idx = text.find(end_tok, body_start)
                if end_idx == -1:
                    break
                chunks.append(text[body_start:end_idx])
                cur = end_idx + len(end_tok)
            elif text[cur:cur + 1] == ";":
                break
            else:
                break
        if chunks:
            results.append((name, "".join(chunks)))
        pos = max(cur, m.end())
    return results


def check_o3_guards() -> list[str]:
    errors: list[str] = []
    for path in sorted(SRC_DIR.rglob("*")):
        if path.suffix not in (".cpp", ".h", ".c"):
            continue
        rel = path.relative_to(ROOT).as_posix()
        if rel in ALLOWED_O3_FILES:
            continue
        for lineno, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            if "D3DCOMPILE_OPTIMIZATION_LEVEL3" in line and not line.lstrip().startswith("//"):
                errors.append(
                    f"{rel}:{lineno}: raw D3DCOMPILE_OPTIMIZATION_LEVEL3 without Wine guard; "
                    f"use edpe::d3dCompileOptFlags()"
                )
    return errors


def check_hlsl_patterns() -> list[str]:
    errors: list[str] = []
    shader_files = sorted(
        list(SRC_DIR.glob("*shader*.h"))
        + list(SRC_DIR.glob("shaders/*.hlsl"))
        + [SRC_DIR / "ui_layer.cpp", SRC_DIR / "ui_blur_pass.cpp", SRC_DIR / "fg_ui_pack_pass.cpp", SRC_DIR / "sharpen_pass.cpp"]
    )
    unroll_gi_re = re.compile(
        r"\[unroll\]\s*for\s*\(\s*(?:uint|int)\s+\w+\s*=\s*(?:gi|groupIndex|gtid\b)",
        re.MULTILINE,
    )

    for path in shader_files:
        if not path.exists():
            continue
        rel = path.relative_to(ROOT).as_posix()
        text = path.read_text(encoding="utf-8", errors="replace")
        blocks = [(path.name, text)] if path.suffix == ".hlsl" else extract_raw_shader_blocks(text)

        for sym, hlsl in blocks:
            # 1. isfinite/isnan/isinf are missing in Wine's vkd3d-shader SM4/SM5 frontend
            for fn in ("isfinite", "isnan", "isinf"):
                if re.search(rf"\b{fn}\s*\(", hlsl):
                    if not re.search(rf"^\s*#\s*define\s+{fn}\s*\(", hlsl, re.MULTILINE):
                        errors.append(
                            f"{rel} ({sym}): calls {fn}(...) without a local #define or "
                            f"'(abs(x) <= 3.402823e38)' replacement (unsupported in vkd3d-shader)"
                        )

            # 2. [unroll] on runtime SV_GroupIndex-initialized loop
            if unroll_gi_re.search(hlsl):
                errors.append(
                    f"{rel} ({sym}): [unroll] used on runtime SV_GroupIndex loop; "
                    f"use explicit 2-step loads instead"
                )

            # 3. ResidualFlow evalSadE/evalSadQ IR explosion guard
            if rel == "src/residual_flow_shader.h" and sym in ("kRFlowCoarseShader", "kRFlowRefineShader"):
                helper = "evalSadE" if sym == "kRFlowCoarseShader" else "evalSadQ"
                call_count = len(re.findall(rf"\b{helper}\s*\(", hlsl)) - 1  # subtract definition
                if call_count > 10:
                    errors.append(
                        f"{rel} ({sym}): {call_count} call sites to {helper}() (> 10); "
                        f"keep candidate searches in [loop] to avoid vkd3d-shader compile hangs"
                    )
                # Ensure no [unroll] loop wraps a call to evalSadE/evalSadQ
                for m in re.finditer(r"\[unroll\]\s*for\s*\([^)]*\)\s*\{", hlsl):
                    depth = 1
                    i = m.end()
                    while i < len(hlsl) and depth > 0:
                        if hlsl[i] == "{":
                            depth += 1
                        elif hlsl[i] == "}":
                            depth -= 1
                        i += 1
                    body = hlsl[m.end():i]
                    if re.search(rf"\b{helper}\s*\(", body):
                        errors.append(
                            f"{rel} ({sym}): [unroll] loop wraps {helper}() call; use [loop] instead"
                        )
    return errors


def check_vkd3d_compile(timeout_sec: int, require_vkd3d: bool, vkd3d_bin: str | None) -> list[str]:
    compiler = vkd3d_bin if vkd3d_bin else shutil.which("vkd3d-compiler")
    if not compiler or not Path(compiler).exists():
        msg = f"vkd3d-compiler not found ({compiler or 'PATH'})"
        if require_vkd3d:
            return [f"{msg}; --require-vkd3d was set"]
        print(f"INFO: {msg}; skipping live vkd3d-shader compilation.")
        return []

    probe = subprocess.run([compiler, "--print-source-types"], capture_output=True, text=True)
    if probe.returncode != 0 or "hlsl" not in probe.stdout.lower():
        msg = "installed vkd3d-compiler does not support HLSL source input (requires vkd3d >= 1.5)"
        if require_vkd3d:
            return [f"{msg}; --require-vkd3d was set"]
        print(f"INFO: {msg}; skipping live compilation.")
        return []

    errors: list[str] = []
    cache: dict[str, dict[str, str]] = {}
    with tempfile.TemporaryDirectory(prefix="edpe_vkd3d_") as tmp:
        for rel, sym, entry, profile, defines in VKD3D_TARGETS:
            if rel not in cache:
                text = (ROOT / rel).read_text(encoding="utf-8", errors="replace")
                cache[rel] = dict(extract_raw_shader_blocks(text))
            hlsl = cache[rel].get(sym)
            if not hlsl:
                errors.append(f"{rel}: shader symbol '{sym}' not found for vkd3d-compiler test")
                continue
            if rel == "src/dittosr_shader.h" and sym != "kDittoSrCommonHlsl":
                common_hlsl = cache[rel].get("kDittoSrCommonHlsl", "")
                hlsl = common_hlsl + "\n" + hlsl

            prefix = "".join(f"#define {d.replace('=', ' ')}\n" for d in defines)
            in_path = Path(tmp) / f"{sym}_{entry}.hlsl"
            out_path = Path(tmp) / f"{sym}_{entry}.dxbc"
            in_path.write_text(prefix + hlsl, encoding="utf-8")

            cmd = [
                compiler,
                "-x", "hlsl",
                "-b", "dxbc-tpf",
                "-p", profile,
                "-e", entry,
                "-o", str(out_path),
                str(in_path),
            ]
            t0 = time.monotonic()
            try:
                res = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout_sec)
                dt = time.monotonic() - t0
                if res.returncode != 0:
                    err_line = (res.stderr or res.stdout).strip().splitlines()[:3]
                    errors.append(
                        f"vkd3d-compiler failed on {rel}:{sym}({entry}/{profile}) in {dt:.2f}s: "
                        + " | ".join(err_line)
                    )
                else:
                    print(f"  OK: {sym}({entry}/{profile}) [{dt:.2f}s]")
            except subprocess.TimeoutExpired:
                errors.append(
                    f"vkd3d-compiler TIMED OUT (> {timeout_sec}s) on {rel}:{sym}({entry}/{profile}) "
                    f"— Issue #33 hang regression!"
                )
    return errors


def main() -> int:
    parser = argparse.ArgumentParser(description="Validate EDPE shaders for Linux/Proton (vkd3d-shader) compatibility.")
    parser.add_argument("--vkd3d", action="store_true", help="Also compile shaders with vkd3d-compiler if available.")
    parser.add_argument("--require-vkd3d", action="store_true", help="Fail if vkd3d-compiler with HLSL support is unavailable.")
    parser.add_argument("--vkd3d-bin", default=None, help="Explicit path to vkd3d-compiler binary.")
    parser.add_argument("--timeout", type=int, default=20, help="Per-shader timeout in seconds for vkd3d-compiler.")
    args = parser.parse_args()

    errors: list[str] = []
    errors.extend(check_o3_guards())
    errors.extend(check_hlsl_patterns())
    if args.vkd3d or args.require_vkd3d:
        errors.extend(check_vkd3d_compile(args.timeout, args.require_vkd3d, args.vkd3d_bin))

    if errors:
        print(f"FAIL: {len(errors)} Linux/vkd3d-shader compatibility issue(s) found:", file=sys.stderr)
        for e in errors:
            print(f"  - {e}", file=sys.stderr)
        return 1

    print("PASS: all Linux/vkd3d-shader compatibility checks succeeded.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
