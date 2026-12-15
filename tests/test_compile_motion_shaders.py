#!/usr/bin/env python3
"""Unit tests for tools/compile_motion_shaders.py."""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import compile_motion_shaders as cms  # noqa: E402


def make_valid_dxbc(seed: int, extra_words: int = 0) -> bytes:
    payload = bytes([(seed + i) & 0xFF for i in range(28 + extra_words * 4)])
    return b"DXBC" + payload


class CompileMotionShadersTest(unittest.TestCase):
    def test_extract_from_real_motion_shader_header(self) -> None:
        header_text = (ROOT / "src" / "motion_shader.h").read_text(encoding="utf-8")
        hlsl = cms.extract_motion_shader_source(header_text)
        self.assertGreater(len(hlsl), 1000)
        for token in (
            "reprojectRel(",
            "void cs(",
            "void cs_gpu(",
            "void cs_cockpit_tiles(",
            "void cs_fg_dilate_mvec(",
            "void cs_diag(",
        ):
            self.assertIn(token, hlsl)

    def test_extract_rejects_missing_empty_or_malformed_symbol(self) -> None:
        with self.assertRaises(ValueError):
            cms.extract_motion_shader_source("inline constexpr char kOther[] = R\"(abc)\";")
        with self.assertRaises(ValueError):
            cms.extract_motion_shader_source("inline constexpr char kMotionShader[] = R\"(   )\";")
        with self.assertRaises(ValueError):
            cms.extract_motion_shader_source("inline constexpr char kMotionShader[] = R\"(unterminated;")
        with self.assertRaises(ValueError):
            cms.extract_motion_shader_source("inline constexpr char kMotionShader[] = \"not_raw\";")

    def test_extract_concatenates_multiple_raw_literals(self) -> None:
        sample = 'inline constexpr char kMotionShader[] = R"(part1\n)" R"delim(part2)delim";'
        self.assertEqual(cms.extract_motion_shader_source(sample), "part1\npart2")

    def test_validate_dxbc_contract(self) -> None:
        cms.validate_dxbc(make_valid_dxbc(1, 0), "ok32")
        cms.validate_dxbc(make_valid_dxbc(2, 3), "ok44")

        for bad_blob in (
            b"",
            b"DXBC" + b"\x00" * 24,  # 28 bytes (< 32)
            b"DXBC" + b"\x00" * 29,  # 33 bytes (unaligned)
            b"NOPE" + b"\x00" * 28,  # bad magic
        ):
            with self.assertRaises(ValueError):
                cms.validate_dxbc(bad_blob, "bad")

    def test_compile_variants_invokes_fxc_flags_and_validates(self) -> None:
        seen_cmds: list[list[str]] = []

        def fake_fxc(cmd: list[str], capture_output: bool = True, text: bool = True) -> subprocess.CompletedProcess[str]:
            seen_cmds.append(list(cmd))
            fo_idx = cmd.index("/Fo")
            out_path = Path(cmd[fo_idx + 1])
            out_path.write_bytes(make_valid_dxbc(len(seen_cmds), extra_words=len(seen_cmds)))
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

        compiled = cms.compile_variants("void cs() {}", "fxc.exe", runner=fake_fxc)
        self.assertEqual(len(compiled), 6)
        self.assertEqual(len(seen_cmds), 6)
        for cmd in seen_cmds:
            self.assertEqual(cmd[0], "fxc.exe")
            self.assertIn("/nologo", cmd)
            self.assertIn("/T", cmd)
            self.assertIn("cs_5_0", cmd)
            self.assertIn("/O3", cmd)
            self.assertIn("/Ges", cmd)
            self.assertNotIn("EDPE_NO_GATHER=1", cmd)
            self.assertNotIn("EDPE_NO_LDS=1", cmd)

    def test_compile_variants_fails_on_fxc_error_or_bad_dxbc(self) -> None:
        def failing_fxc(cmd: list[str], capture_output: bool = True, text: bool = True) -> subprocess.CompletedProcess[str]:
            return subprocess.CompletedProcess(cmd, 1, stdout="", stderr="error X3000: syntax error")

        with self.assertRaises(RuntimeError) as ctx:
            cms.compile_variants("bad hlsl", "fxc.exe", runner=failing_fxc)
        self.assertIn("error X3000", str(ctx.exception))

        def bad_magic_fxc(cmd: list[str], capture_output: bool = True, text: bool = True) -> subprocess.CompletedProcess[str]:
            fo_idx = cmd.index("/Fo")
            Path(cmd[fo_idx + 1]).write_bytes(b"BAD!" + b"\x00" * 28)
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

        with self.assertRaises(ValueError):
            cms.compile_variants("void cs() {}", "fxc.exe", runner=bad_magic_fxc)

    def test_render_header_deterministic_and_skip_unchanged(self) -> None:
        hlsl = "void cs() {}\n"
        compiled = {v.symbol: make_valid_dxbc(i + 1, i) for i, v in enumerate(cms.MOTION_VARIANTS)}
        h1 = cms.render_header(hlsl, compiled)
        h2 = cms.render_header(hlsl, compiled)
        self.assertEqual(h1, h2)
        self.assertIn("namespace edpe::precompiled {", h1)
        self.assertIn("Source HLSL SHA-256:", h1)
        for v in cms.MOTION_VARIANTS:
            self.assertIn(f"alignas(4) inline constexpr unsigned char {v.symbol}[] = {{", h1)
            self.assertIn(f"inline constexpr std::size_t {v.symbol}Size = sizeof({v.symbol});", h1)

        with tempfile.TemporaryDirectory(prefix="edpe_hdr_test_") as tmp:
            out_path = Path(tmp) / "generated" / "motion_shaders_dxbc.h"
            self.assertTrue(cms.write_header_if_changed(out_path, h1))
            self.assertTrue(out_path.exists())
            # Set mtime to a known past timestamp and verify identical content skips rewrite.
            old_ts = 1_700_000_000.0
            os.utime(out_path, (old_ts, old_ts))
            self.assertFalse(cms.write_header_if_changed(out_path, h2))
            self.assertEqual(int(out_path.stat().st_mtime), int(old_ts))
            # Mutated content triggers atomic rewrite.
            self.assertTrue(cms.write_header_if_changed(out_path, h1 + "// changed\n"))
            self.assertGreater(out_path.stat().st_mtime, old_ts)


if __name__ == "__main__":
    unittest.main()
