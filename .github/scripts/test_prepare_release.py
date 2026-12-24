#!/usr/bin/env python3
"""Unit tests for .github/scripts/prepare_release.py."""

import argparse
import json
import os
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import prepare_release as pr  # noqa: E402


class TestPatchUpdateNexusFlag(unittest.TestCase):
    def test_replaces_existing_nexus_zero_and_one(self):
        ini = "[Upscaler]\r\nBackend=0\r\n\r\n[Update]\r\nCheckForUpdates=1\r\nNexus=0\r\n"
        patched_one = pr.patch_update_nexus_flag(ini, 1)
        self.assertIn("[Update]\r\nCheckForUpdates=1\r\nNexus=1\r\n", patched_one)
        pr.verify_update_nexus_flag(patched_one, 1)

        patched_zero = pr.patch_update_nexus_flag(patched_one, 0)
        self.assertIn("[Update]\r\nCheckForUpdates=1\r\nNexus=0\r\n", patched_zero)
        pr.verify_update_nexus_flag(patched_zero, 0)

    def test_inserts_nexus_inside_existing_update_section(self):
        ini = "[Update]\nCheckForUpdates=1\n\n[Discord]\nEnabled=1\n"
        patched = pr.patch_update_nexus_flag(ini, 1)
        self.assertEqual(patched.count("[Update]"), 1)
        self.assertIn("[Update]\nCheckForUpdates=1\nNexus=1\n\n[Discord]\nEnabled=1\n", patched)
        pr.verify_update_nexus_flag(patched, 1)

    def test_appends_update_section_when_missing_preserving_eol(self):
        ini_crlf = "[Upscaler]\r\nBackend=1\r\n"
        patched_crlf = pr.patch_update_nexus_flag(ini_crlf, 1)
        self.assertTrue(patched_crlf.endswith("\r\n\r\n[Update]\r\nCheckForUpdates=1\r\nNexus=1\r\n"))
        pr.verify_update_nexus_flag(patched_crlf, 1)

        ini_lf = "[Upscaler]\nBackend=1\n"
        patched_lf = pr.patch_update_nexus_flag(ini_lf, 1)
        self.assertNotIn("\r\n", patched_lf)
        self.assertTrue(patched_lf.endswith("\n\n[Update]\nCheckForUpdates=1\nNexus=1\n"))
        pr.verify_update_nexus_flag(patched_lf, 1)

    def test_does_not_touch_nexus_key_in_other_section(self):
        ini = (
            "[Other]\n"
            "Nexus=99\n\n"
            "[Update]\n"
            "CheckForUpdates=1\n"
            "Nexus=0\n"
        )
        patched = pr.patch_update_nexus_flag(ini, 1)
        self.assertIn("[Other]\nNexus=99\n", patched)
        self.assertIn("[Update]\nCheckForUpdates=1\nNexus=1\n", patched)
        pr.verify_update_nexus_flag(patched, 1)

    def test_other_section_nexus_key_when_update_section_missing(self):
        ini = "[Other]\nNexus=99\n"
        patched = pr.patch_update_nexus_flag(ini, 1)
        self.assertIn("[Other]\nNexus=99", patched)
        self.assertIn("[Update]\nCheckForUpdates=1\nNexus=1\n", patched)
        pr.verify_update_nexus_flag(patched, 1)

    def test_handles_utf8_bom_on_line_one_update_section(self):
        ini = "\ufeff[Update]\r\nCheckForUpdates=1\r\nNexus=0\r\n"
        patched = pr.patch_update_nexus_flag(ini, 1)
        self.assertEqual(patched.count("[Update]"), 1)
        self.assertEqual(patched, "[Update]\r\nCheckForUpdates=1\r\nNexus=1\r\n")
        pr.verify_update_nexus_flag(patched, 1)

    def test_deduplicates_nexus_keys_inside_update(self):
        ini = "[Update]\nCheckForUpdates=1\nNexus=0\nNexus=0\n"
        patched = pr.patch_update_nexus_flag(ini, 1)
        self.assertEqual(patched.count("Nexus="), 1)
        pr.verify_update_nexus_flag(patched, 1)

    def test_verify_rejects_duplicate_update_sections(self):
        ini = "[Update]\nNexus=1\n[Update]\nNexus=1\n"
        with self.assertRaises(RuntimeError):
            pr.verify_update_nexus_flag(ini, 1)


class TestFormatNexusChangelog(unittest.TestCase):
    def test_converts_markdown_to_clean_text(self):
        md = (
            "### Highlights\n"
            "* Added **DLSS-G** `Preset C` support ([#58](https://github.com/filispeen/EDPE/pull/58))\n"
            "+ Fixed *subtle* jitter in `snake_case_var`\n"
            "- See [Nexus Guide](https://example.com/guide) for details\n\n\n\n"
            "> Note: restart the game\n"
        )
        formatted = pr.format_nexus_changelog(md)
        self.assertNotIn("###", formatted)
        self.assertNotIn("**", formatted)
        self.assertNotIn("`", formatted)
        self.assertNotIn("[#58](", formatted)
        self.assertIn("Highlights", formatted)
        self.assertIn("- Added DLSS-G Preset C support (#58)", formatted)
        self.assertIn("- Fixed subtle jitter in snake_case_var", formatted)
        self.assertIn("- See Nexus Guide (https://example.com/guide) for details", formatted)
        self.assertIn("Note: restart the game", formatted)
        self.assertNotIn("\n\n\n", formatted)

    def test_empty_input_returns_empty_string(self):
        self.assertEqual(pr.format_nexus_changelog("   \n\n  "), "")


class TestPrepareReleaseEndToEnd(unittest.TestCase):
    def _create_fixture(
        self,
        tmp: Path,
        *,
        include_pdb=True,
        include_map=True,
        include_ini=True,
        ini_bytes: bytes = b"[Upscaler]\r\nBackend=0\r\n\r\n[Update]\r\nCheckForUpdates=1\r\nNexus=0\r\n",
    ):
        stage = tmp / "build" / "stage"
        (stage / "D3D12").mkdir(parents=True)
        (stage / "dxgi.dll").write_bytes(b"DXGI_DLL_BYTES")
        (stage / "D3D12" / "D3D12Core.dll").write_bytes(b"D3D12_CORE_BYTES")
        if include_pdb:
            (stage / "dxgi.pdb").write_bytes(b"PDB_BYTES")
        if include_map:
            (stage / "dxgi.map").write_bytes(b"MAP_BYTES")
        (stage / "D3D12" / "extra.pdb").write_bytes(b"NESTED_PDB")

        readme = tmp / "README.md"
        readme.write_text("# EDPE\n", encoding="utf-8")

        ini = tmp / "edpe.ini"
        if include_ini:
            ini.write_bytes(ini_bytes)

        tag_msg = tmp / "tag-msg.md"
        tag_msg.write_text("### Changes\n- Fixed **bug** in `dxgi.dll`\n", encoding="utf-8")

        return stage, readme, ini, tag_msg

    def test_stable_release_packages_recursively_and_preserves_crlf_and_hashes(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            stage, readme, ini, tag_msg = self._create_fixture(tmp)
            out_dir = tmp / "out"
            gh_output = tmp / "github_output.txt"

            manifest = pr.prepare_release(
                tag="v0.9.2",
                stage_dir=stage,
                readme_path=readme,
                ini_path=ini,
                tag_message_file=tag_msg,
                out_dir=out_dir,
                prerelease=False,
                nexus_web_mod_id="15",
                github_output=gh_output,
            )

            gh_zip_path = out_dir / "EDPE(v0.9.2).zip"
            nexus_zip_path = out_dir / "nexus-package" / "EDPE(v0.9.2).zip"
            debug_zip_path = out_dir / "EDPE(v0.9.2)-DEBUG.zip"

            self.assertTrue(gh_zip_path.is_file())
            self.assertTrue(nexus_zip_path.is_file())
            self.assertTrue(debug_zip_path.is_file())

            self.assertNotEqual(manifest["sha256"], manifest["nexus_sha256"])
            self.assertTrue((out_dir / "EDPE(v0.9.2).zip.sha256").is_file())
            self.assertTrue((out_dir / "nexus-package" / "EDPE(v0.9.2).zip.sha256").is_file())

            with zipfile.ZipFile(gh_zip_path, "r") as zf:
                names = set(zf.namelist())
                self.assertIn("dxgi.dll", names)
                self.assertIn("D3D12/D3D12Core.dll", names)
                self.assertIn("README.md", names)
                self.assertIn("edpe.ini", names)
                self.assertFalse(any(n.endswith((".pdb", ".map")) for n in names))
                gh_ini_raw = zf.read("edpe.ini")
                self.assertIn(b"\r\n", gh_ini_raw)
                self.assertNotIn(b"\r\r\n", gh_ini_raw)
                pr.verify_update_nexus_flag(gh_ini_raw.decode("utf-8"), 0)

            with zipfile.ZipFile(nexus_zip_path, "r") as zf:
                names = set(zf.namelist())
                self.assertIn("D3D12/D3D12Core.dll", names)
                self.assertFalse(any(n.endswith((".pdb", ".map")) for n in names))
                nexus_ini_raw = zf.read("edpe.ini")
                self.assertIn(b"\r\n", nexus_ini_raw)
                pr.verify_update_nexus_flag(nexus_ini_raw.decode("utf-8"), 1)

            with zipfile.ZipFile(debug_zip_path, "r") as zf:
                names = set(zf.namelist())
                self.assertEqual(names, {"dxgi.pdb", "dxgi.map", "README.txt"})

            body = (out_dir / "release-body.md").read_text(encoding="utf-8")
            self.assertIn("https://www.nexusmods.com/elitedangerous/mods/15?tab=files", body)
            self.assertIn("> [!TIP]", body)

            nexus_changelog = (out_dir / "nexus-changelog.txt").read_text(encoding="utf-8")
            self.assertNotIn("###", nexus_changelog)
            self.assertIn("Fixed bug in dxgi.dll", nexus_changelog)

            loaded_manifest = json.loads((out_dir / "release-manifest.json").read_text(encoding="utf-8"))
            self.assertEqual(loaded_manifest["clean_version"], "0.9.2")
            out_text = gh_output.read_text(encoding="utf-8")
            self.assertIn("clean_version=0.9.2", out_text)
            self.assertIn("changelog<<EOF_", out_text)

    def test_bom_ini_file_end_to_end(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            bom_ini = b"\xef\xbb\xbf[Update]\r\nCheckForUpdates=1\r\nNexus=0\r\n"
            stage, readme, ini, tag_msg = self._create_fixture(tmp, ini_bytes=bom_ini)
            out_dir = tmp / "out"

            pr.prepare_release(
                tag="v0.9.2",
                stage_dir=stage,
                readme_path=readme,
                ini_path=ini,
                tag_message_file=tag_msg,
                out_dir=out_dir,
            )

            with zipfile.ZipFile(out_dir / "nexus-package" / "EDPE(v0.9.2).zip", "r") as zf:
                nexus_ini = zf.read("edpe.ini").decode("utf-8")
                self.assertEqual(nexus_ini.count("[Update]"), 1)
                pr.verify_update_nexus_flag(nexus_ini, 1)

    def test_prerelease_and_empty_web_id_omit_nexus_banner(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            stage, readme, ini, tag_msg = self._create_fixture(tmp)

            out_pre = tmp / "out-pre"
            pr.prepare_release(
                tag="v0.9.2-rc1",
                stage_dir=stage,
                readme_path=readme,
                ini_path=ini,
                tag_message_file=tag_msg,
                out_dir=out_pre,
                prerelease=True,
                nexus_web_mod_id="15",
            )
            self.assertNotIn("nexusmods.com", (out_pre / "release-body.md").read_text(encoding="utf-8"))

            out_empty_id = tmp / "out-empty-id"
            pr.prepare_release(
                tag="v0.9.2",
                stage_dir=stage,
                readme_path=readme,
                ini_path=ini,
                tag_message_file=tag_msg,
                out_dir=out_empty_id,
                prerelease=False,
                nexus_web_mod_id="",
            )
            self.assertNotIn("nexusmods.com", (out_empty_id / "release-body.md").read_text(encoding="utf-8"))

    def test_cli_main_and_parse_bool(self):
        self.assertTrue(pr.parse_bool("true"))
        self.assertFalse(pr.parse_bool("false"))
        with self.assertRaises(argparse.ArgumentTypeError):
            pr.parse_bool("maybe")

        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            stage, readme, ini, tag_msg = self._create_fixture(tmp)
            out_dir = tmp / "cli-out"
            rc = pr.main(
                [
                    "--tag", "v0.9.2",
                    "--stage-dir", str(stage),
                    "--readme", str(readme),
                    "--ini", str(ini),
                    "--tag-message-file", str(tag_msg),
                    "--out-dir", str(out_dir),
                    "--prerelease", "false",
                    "--nexus-web-mod-id", "15",
                ]
            )
            self.assertEqual(rc, 0)
            self.assertTrue((out_dir / "EDPE(v0.9.2).zip").is_file())

    def test_prerelease_skips_nexus_archive_and_skip_github_builds_only_nexus(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            stage, readme, ini, tag_msg = self._create_fixture(tmp)

            out_pre = tmp / "out-pre"
            manifest_pre = pr.prepare_release(
                tag="v0.9.2-rc1",
                stage_dir=stage,
                readme_path=readme,
                ini_path=ini,
                tag_message_file=tag_msg,
                out_dir=out_pre,
                prerelease=True,
                nexus_web_mod_id="15",
            )
            self.assertTrue((out_pre / "EDPE(v0.9.2-rc1).zip").is_file())
            self.assertTrue((out_pre / "EDPE(v0.9.2-rc1)-DEBUG.zip").is_file())
            self.assertFalse((out_pre / "nexus-package" / "EDPE(v0.9.2-rc1).zip").exists())
            self.assertEqual(manifest_pre["nexus_sha256"], "")

            out_nexus = tmp / "out-nexus"
            manifest_nexus = pr.prepare_release(
                tag="v0.9.2",
                stage_dir=stage,
                readme_path=readme,
                ini_path=ini,
                tag_message_file=tag_msg,
                out_dir=out_nexus,
                prerelease=False,
                skip_github=True,
            )
            self.assertFalse((out_nexus / "EDPE(v0.9.2).zip").exists())
            self.assertFalse((out_nexus / "EDPE(v0.9.2)-DEBUG.zip").exists())
            self.assertTrue((out_nexus / "nexus-package" / "EDPE(v0.9.2).zip").is_file())
            self.assertEqual(manifest_nexus["sha256"], "")
            self.assertNotEqual(manifest_nexus["nexus_sha256"], "")

    def test_missing_required_files_raise_errors(self):
        for kwargs in (
            {"include_pdb": False},
            {"include_map": False},
            {"include_ini": False},
        ):
            with self.subTest(**kwargs):
                with tempfile.TemporaryDirectory() as td:
                    tmp = Path(td)
                    stage, readme, ini, tag_msg = self._create_fixture(tmp, **kwargs)
                    with self.assertRaises(FileNotFoundError):
                        pr.prepare_release(
                            tag="v0.9.2",
                            stage_dir=stage,
                            readme_path=readme,
                            ini_path=ini,
                            tag_message_file=tag_msg,
                            out_dir=tmp / "out",
                        )


if __name__ == "__main__":
    unittest.main()
