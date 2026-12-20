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

SAMPLE_ISSUE_60_BODY = (
    "### Problem type\n\nFlickering or strobing\n\n"
    "### Game mode & Upscaler / FG\n\n"
    "Odyssey (Desktop) - NVIDIA DLAA (DLSS Native AA, Preset K), Frame Generation Off\n\n"
    "### What happens & Steps to reproduce\n\n"
    + "\n".join(f"Detail line {i}: cockpit flickered at 17:06:28." for i in range(1, 65))
    + "\n\n### Attachments (logs, config, media)\n\n"
    "Posted from the GitHub CLI, which can't upload files.\n\n"
    "<details>\n"
    "<summary>edpe.log excerpt: session header, GPU block, all StationOpt lines</summary>\n\n"
    "```\n"
    "    1: ================================================================================\n"
    "    2: EDPE Session Start - 2026-12-18 17:06:28\n"
    "    3:   Build:   v0.10.0 (5530f52, Release) [NGX, FSR, FSR4, FFX_FG, Streamline] via dxgi.dll\n"
    "    4:   Process: EliteDangerous64.exe (PID: 35308)\n"
    "    5:   OS:      Windows 11 10.0 (Build 26300)\n"
    "    6:   Runtime: Native Windows\n"
    "    7:   CPU:     AMD Ryzen 9 9950X3D 16-Core Processor (32 threads)\n"
    "    8:   RAM:     31556 MB total (12264 MB avail)\n"
    "    9: ================================================================================\n"
    "...\n"
    "   12: EDPE [StationOpt]: engine hooks installed (build 337764 verified, gate-first)\n"
    "...\n"
    "   19: --- GPU & Driver ---\n"
    "   20:   GPU:     NVIDIA GeForce RTX 5090 (Vendor: NVIDIA, PCI: 10DE:2B85, VRAM: 32187 MB)\n"
    "   21:   Driver:  32.0.16.2147 (NVIDIA 621.47)\n"
    "   22:   D3D11:   FeatureLevel 12_0 | RenderDoc: No\n"
    "   23: --------------------\n"
    "...\n"
    " 6598: EDPE [StationOpt]: waiting\n"
    "```\n"
    "</details>\n"
)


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
        self.assertNotIn(pil.INLINE_LOG_FOOTNOTE, md)

    def test_parse_issue_60_inline_details_with_line_numbers(self):
        parsed = pil.parse_log_text(SAMPLE_ISSUE_60_BODY, "issue description")
        self.assertIsNotNone(parsed)
        self.assertEqual(parsed.log_kind, "session")
        self.assertEqual(
            parsed.edpe_build,
            "v0.10.0 (5530f52, Release) [NGX, FSR, FSR4, FFX_FG, Streamline] via dxgi.dll",
        )
        self.assertEqual(parsed.process, "EliteDangerous64.exe (PID: 35308)")
        self.assertEqual(parsed.os_version, "Windows 11 10.0 (Build 26300)")
        self.assertEqual(parsed.runtime, "Native Windows")
        self.assertEqual(parsed.cpu, "AMD Ryzen 9 9950X3D 16-Core Processor (32 threads)")
        self.assertEqual(parsed.ram, "31556 MB total (12264 MB avail)")
        self.assertEqual(
            parsed.gpu,
            "NVIDIA GeForce RTX 5090 (Vendor: NVIDIA, PCI: 10DE:2B85, VRAM: 32187 MB)",
        )
        self.assertEqual(parsed.driver, "32.0.16.2147 (NVIDIA 621.47)")
        self.assertEqual(parsed.d3d11, "FeatureLevel 12_0 | RenderDoc: No")

    def test_normalize_log_line_preserves_timestamps_and_keys(self):
        self.assertEqual(
            pil._normalize_log_line("    2: EDPE Session Start - 2026-12-18 17:06:28"),
            "EDPE Session Start - 2026-12-18 17:06:28",
        )
        self.assertEqual(
            pil._normalize_log_line("   19: --- GPU & Driver ---"),
            "--- GPU & Driver ---",
        )
        self.assertEqual(
            pil._normalize_log_line("17:06:28 EDPE: started"),
            "17:06:28 EDPE: started",
        )
        self.assertEqual(
            pil._normalize_log_line("17:06 note"),
            "17:06 note",
        )
        self.assertEqual(
            pil._normalize_log_line("  Build:   v0.10.0"),
            "Build:   v0.10.0",
        )

    def test_render_summary_inline_only_footnote(self):
        parsed = pil.parse_log_text(SAMPLE_ISSUE_60_BODY, "issue description")
        self.assertIsNotNone(parsed)
        inline_md = pil.render_summary_comment(parsed, ["issue description"])
        self.assertIn(pil.INLINE_LOG_FOOTNOTE, inline_md)
        self.assertIn("edpe.log", inline_md)

        attached_md = pil.render_summary_comment(parsed, ["issue description", "edpe.log"])
        self.assertNotIn(pil.INLINE_LOG_FOOTNOTE, attached_md)

        explicit_attached_md = pil.render_summary_comment(
            parsed, ["issue description"], has_attached_log=True
        )
        self.assertNotIn(pil.INLINE_LOG_FOOTNOTE, explicit_attached_md)

    def test_infer_missing_labels_bug_template(self):
        self.assertEqual(
            pil.infer_missing_labels(SAMPLE_ISSUE_60_BODY, set(), None),
            ["bug"],
        )

    def test_infer_missing_labels_proton_body_and_log(self):
        proton_body = (
            "### Problem type\n\nLinux / Proton issue\n\n"
            "### What happens & Steps to reproduce\n\nBlack screen on launch."
        )
        self.assertEqual(
            pil.infer_missing_labels(proton_body, set(), None),
            ["bug", "platform support"],
        )
        proton_parsed = pil.parse_log_text(SAMPLE_PROTON_SESSION, "edpe.log")
        self.assertEqual(
            pil.infer_missing_labels("Attached log below", set(), proton_parsed),
            ["bug", "platform support"],
        )
        self.assertEqual(
            pil.infer_missing_labels(proton_body, {"platform support"}, None),
            ["bug"],
        )

    def test_infer_missing_labels_respects_existing_category_labels(self):
        for existing in ({"bug"}, {"enhancement"}, {"question"}, {"documentation"}, {"BUG"}):
            self.assertEqual(
                pil.infer_missing_labels(SAMPLE_ISSUE_60_BODY, existing, None),
                [],
            )

    def test_infer_missing_labels_ignores_non_bug_plain_issue(self):
        self.assertEqual(
            pil.infer_missing_labels("Could we support XeSS in the future?", set(), None),
            [],
        )
        self.assertEqual(
            pil.infer_missing_labels("General question about Linux / Proton issue docs", set(), None),
            [],
        )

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


if __name__ == "__main__":
    unittest.main()
