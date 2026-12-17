#!/usr/bin/env python3
"""Unit tests for .github/scripts/parse_issue_logs.py."""

import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import parse_issue_logs as pil  # noqa: E402


SAMPLE_WINDOWS_SESSION = """\
================================================================================
EDPE Session Start - 2026-11-29 14:25:10
  Build:   v0.8.4 (a3f9c12, Release) [NGX, FSR, FFX_FG] via dxgi.dll
  Process: EliteDangerous64.exe (PID: 14820)
  OS:      Windows 11 10.0 (Build 26100)
  Runtime: Native Windows
  CPU:     AMD Ryzen 7 7800X3D 8-Core Processor (16 threads)
  RAM:     32768 MB total (19420 MB avail)
================================================================================
[EliteDangerous64.exe:14820] EDPE: D3D11 device created device=0x1234
--- GPU & Driver ---
  GPU:     NVIDIA GeForce RTX 4080 (Vendor: NVIDIA, PCI: 10DE:2704, VRAM: 16376 MB)
  Driver:  32.0.15.6636 (NVIDIA 566.36)
  D3D11:   FeatureLevel 11_0 | RenderDoc: No
--------------------
"""

SAMPLE_PROTON_SESSION = """\
================================================================================
EDPE Session Start - 2026-11-29 14:25:10
  Build:   v0.8.4+issue42.a3f9c12 (Release) [NGX, FSR, FFX_FG] via dxgi.dll
  Process: EliteDangerous64.exe (PID: 244)
  OS:      Windows 10 10.0 (Build 19045)
  Runtime: Proton (GE-Proton9-20) | Wine 9.0 | Host: Linux 6.12.4
  Env:     SteamAppId=359320 | PROTON_ENABLE_NVAPI=1 | WINEDLLOVERRIDES=dxgi=n,b
  CPU:     AMD Ryzen 7 7800X3D 8-Core Processor (16 threads)
  RAM:     32768 MB total (19420 MB avail)
================================================================================
--- GPU & Driver ---
  GPU:     AMD Radeon RX 7900 XTX (Vendor: AMD [spoofed PCI: 10DE:1586], VRAM: 24560 MB)
  Driver:  31.0.15.3598
  D3D11:   FeatureLevel 11_1 | RenderDoc: Yes (Vulkan/DXVK)
--------------------
"""

SAMPLE_CRASH_LOG = """\
================================================================================
                              EDPE CRASH REPORT
================================================================================

Date/Time:    2026-11-29 14:31:05
EDPE Version: v0.8.4 (a3f9c12, Release) [NGX, FSR, FFX_FG] via dxgi.dll
Process:      EliteDangerous64.exe
PID:          14820 (0x39E4)
TID:          15104 (0x3B00)

--- System & Hardware ---
OS Version:     Windows 11 10.0 (Build 26100)
Runtime:        Native Windows
CPU:            AMD Ryzen 7 7800X3D 8-Core Processor (16 threads)
RAM:            32768 MB total (18110 MB avail)
GPU:            Pending (pre-D3D11)
Driver Version: Pending (pre-D3D11)
D3D11:          FeatureLevel Pending | RenderDoc: No

--- Exception Details ---
Exception Code:    0xC0000005 (EXCEPTION_ACCESS_VIOLATION)
Exception Address: 0x00007FF812345678 (dxgi.dll+0x1234)
Access Violation:  Read at 0x0000000000000000

--- Graphics State ---
Last D3D11 HRESULT: 0x887A0005 (DXGI_ERROR_DEVICE_REMOVED)
Upscaler Backend:   NVIDIA DLSS (Active)
Upscaler Mode:      Quality
Resolution:         1920x1080 -> 2560x1440
Frame Number:       42
"""


class TestParseIssueLogs(unittest.TestCase):
    def test_parse_windows_session(self):
        parsed = pil.parse_log_text(SAMPLE_WINDOWS_SESSION, "edpe.log")
        self.assertIsNotNone(parsed)
        self.assertEqual(parsed.log_kind, "session")
        self.assertIn("a3f9c12", parsed.edpe_build)
        self.assertEqual(parsed.os_version, "Windows 11 10.0 (Build 26100)")
        self.assertEqual(parsed.runtime, "Native Windows")
        self.assertIn("RTX 4080", parsed.gpu)
        self.assertEqual(parsed.driver, "32.0.15.6636 (NVIDIA 566.36)")
        self.assertEqual(parsed.d3d11, "FeatureLevel 11_0 | RenderDoc: No")

    def test_parse_proton_session(self):
        parsed = pil.parse_log_text(SAMPLE_PROTON_SESSION, "edpe.log")
        self.assertIsNotNone(parsed)
        self.assertIn("GE-Proton9-20", parsed.runtime)
        self.assertIn("SteamAppId=359320", parsed.proton_env)
        self.assertIn("spoofed PCI: 10DE:1586", parsed.gpu)

    def test_parse_and_merge_with_crash(self):
        crash = pil.parse_log_text(SAMPLE_CRASH_LOG, "crash_2026-11-29_14-31-05.log")
        session = pil.parse_log_text(SAMPLE_WINDOWS_SESSION, "edpe.log")
        merged, sources = pil.merge_parsed_logs([crash, session])
        self.assertIsNotNone(merged)
        self.assertEqual(sources, ["crash_2026-11-29_14-31-05.log", "edpe.log"])
        # Concrete GPU from edpe.log should override Pending (pre-D3D11) from crash log
        self.assertIn("RTX 4080", merged.gpu)
        self.assertEqual(merged.exception_code, "0xC0000005 (EXCEPTION_ACCESS_VIOLATION)")
        self.assertEqual(merged.frame_number, "42")

        md = pil.render_summary_comment(merged, sources)
        self.assertIn(pil.COMMENT_MARKER, md)
        self.assertIn("### 🖥️ Extracted Environment", md)
        self.assertIn("### 💥 Crash Summary", md)
        self.assertIn("NVIDIA DLSS (Active) / Quality", md)
        # Pipes inside table cells must be escaped
        self.assertIn("FeatureLevel 11_0 \\| RenderDoc: No", md)

    def test_extract_log_urls(self):
        body = (
            "Here are my files:\n"
            "[edpe.log](https://github.com/user-attachments/files/12345/edpe.log)\n"
            "[crash_2026.log](https://github.com/filispeen/EDPE/files/999/crash_2026.log)\n"
            "![shot](https://github.com/user-attachments/assets/abc-123)\n"
            "[video.mp4](https://github.com/user-attachments/files/555/video.mp4)\n"
            "https://github.com/user-attachments/files/777/edpe_extra.txt\n"
        )
        urls = pil.extract_log_urls(body)
        self.assertEqual(
            urls,
            [
                ("edpe.log", "https://github.com/user-attachments/files/12345/edpe.log"),
                ("crash_2026.log", "https://github.com/filispeen/EDPE/files/999/crash_2026.log"),
                ("edpe_extra.txt", "https://github.com/user-attachments/files/777/edpe_extra.txt"),
            ],
        )

    def test_non_edpe_text_ignored(self):
        self.assertIsNone(pil.parse_log_text("Hello, my game flickers in stations!", "issue"))


    def test_parse_mod_ecosystem_beyond_300_lines(self) -> None:
        filler = "\n".join(f"EDPE: startup line {i}" for i in range(360))
        log = (
            "EDPE Session Start (2026-12-18 01:00:00)\n"
            "Build: 0.9.0\n"
            "OS: Windows 11\n"
            "========================================\n"
            f"{filler}\n"
            "--- Mod Ecosystem ---\n"
            "Proxy Chain DXGI: ReShade64.dll (RESHADE_DISABLE_LOADING_CHECK=1)\n"
            "Proxy Chain D3D11: d3d11.dll (EDHM / 3Dmigoto detected; d3dx.ini=yes; overrides=42)\n"
            "HUD Compat Mode: Auto (Tier-1 Context-Gated VS Fallback active) [VIS-04 structural=1]\n"
            "Local NVAPI: detected (System32\\nvapi64.dll isolation active)\n"
            "Overlays & Injectors: ReShade, Steam\n"
            "Linux Layers: MangoHud=1, vkBasalt=0, Gamescope=0\n"
            "------------------------------------------------------------\n"
        )
        parsed = pil.parse_log_text(log, "edpe.log")
        self.assertIsNotNone(parsed)
        assert parsed is not None
        self.assertIn("ReShade64.dll", parsed.proxy_chain_dxgi)
        self.assertIn("EDHM / 3Dmigoto", parsed.proxy_chain_d3d11)
        self.assertIn("Tier-1", parsed.hud_compat_mode)
        self.assertIn("System32", parsed.local_nvapi)
        self.assertEqual(parsed.overlays_injectors, "ReShade, Steam")
        self.assertIn("MangoHud=1", parsed.linux_layers)
        md = pil.render_summary_comment(parsed, ["edpe.log"])
        self.assertIn("### 🧩 Mod Ecosystem", md)
        self.assertIn("Proxy Chain D3D11", md)


if __name__ == "__main__":
    unittest.main()
