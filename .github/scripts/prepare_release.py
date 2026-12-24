#!/usr/bin/env python3
"""Prepare EDPE release packages, checksums, and formatted changelogs.

Uses only the Python 3 standard library.
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
import re
import secrets
import shutil
import sys
import time
import zipfile
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple


_SECTION_RE = re.compile(r"^\s*\[([^\]]+)\]\s*(?:[;#].*)?$")
_NEXUS_KEY_RE = re.compile(r"^(\s*)Nexus(\s*)=.*$", re.IGNORECASE)
_EXCLUDED_STAGE_SUFFIXES = (".pdb", ".map")
_REQUIRED_SYMBOL_FILES = ("dxgi.pdb", "dxgi.map")
_PR_ISSUE_URL_RE = re.compile(
    r"^https?://github\.com/[^/\s]+/[^/\s]+/(?:pull|issues|commit|compare)/\S+$",
    re.IGNORECASE,
)


def parse_bool(value: str) -> bool:
    normalized = value.strip().lower()
    if normalized in ("1", "true", "yes", "on"):
        return True
    if normalized in ("0", "false", "no", "off", ""):
        return False
    raise argparse.ArgumentTypeError(f"Invalid boolean value: {value!r}")


def _detect_line_ending(text: str) -> str:
    if "\r\n" in text:
        return "\r\n"
    if "\n" in text:
        return "\n"
    return "\r\n"


def _split_line_ending(line: str) -> Tuple[str, str]:
    if line.endswith("\r\n"):
        return line[:-2], "\r\n"
    if line.endswith("\n"):
        return line[:-1], "\n"
    if line.endswith("\r"):
        return line[:-1], "\r"
    return line, ""


def _read_text_preserve_newlines(path: Path) -> str:
    with path.open("r", encoding="utf-8-sig", newline="") as f:
        return f.read()


def patch_update_nexus_flag(text: str, value: int) -> str:
    """Set `Nexus=<value>` strictly inside the `[Update]` INI section.

    - Strips any leading UTF-8 BOM (`\ufeff`) before parsing sections.
    - Updates existing `Nexus=...` key(s) inside `[Update]` without touching
      keys in other sections or duplicating `[Update]`.
    - Inserts `Nexus=<value>` inside `[Update]` if the section exists without it.
    - Appends a new `[Update]` section at EOF if none exists.
    """
    if value not in (0, 1):
        raise ValueError(f"Nexus flag value must be 0 or 1, got {value!r}")

    text = text.lstrip("\ufeff")
    eol = _detect_line_ending(text)
    lines = text.splitlines(keepends=True)

    update_section_start: Optional[int] = None
    update_section_end: int = len(lines)
    current_section: Optional[str] = None

    for idx, raw_line in enumerate(lines):
        body, _ = _split_line_ending(raw_line)
        sec_match = _SECTION_RE.match(body)
        if sec_match:
            sec_name = sec_match.group(1).strip().lower()
            if current_section == "update" and update_section_start is not None:
                update_section_end = idx
                break
            current_section = sec_name
            if sec_name == "update":
                update_section_start = idx

    if update_section_start is None:
        trimmed = text.rstrip("\r\n")
        prefix = f"{trimmed}{eol}{eol}" if trimmed else ""
        return f"{prefix}[Update]{eol}CheckForUpdates=1{eol}Nexus={value}{eol}"

    # Update or insert inside [update_section_start + 1 : update_section_end]
    new_section_lines: List[str] = [lines[update_section_start]]
    replaced = False

    for raw_line in lines[update_section_start + 1 : update_section_end]:
        body, line_eol = _split_line_ending(raw_line)
        key_match = _NEXUS_KEY_RE.match(body)
        if key_match:
            if not replaced:
                effective_eol = line_eol or eol
                new_section_lines.append(f"Nexus={value}{effective_eol}")
                replaced = True
            # Drop any duplicate Nexus= keys within [Update]
            continue
        new_section_lines.append(raw_line)

    if not replaced:
        # Insert after the last non-blank line inside [Update]
        insert_at = len(new_section_lines)
        while insert_at > 1 and new_section_lines[insert_at - 1].strip() == "":
            insert_at -= 1
        prev_body, prev_eol = _split_line_ending(new_section_lines[insert_at - 1])
        if not prev_eol:
            new_section_lines[insert_at - 1] = f"{prev_body}{eol}"
        new_section_lines.insert(insert_at, f"Nexus={value}{eol}")

    result_lines = (
        lines[:update_section_start]
        + new_section_lines
        + lines[update_section_end:]
    )
    return "".join(result_lines)


def verify_update_nexus_flag(text: str, expected: int) -> None:
    """Assert that `[Update]` exists once and contains `Nexus=<expected>`."""
    cleaned = text.lstrip("\ufeff")
    update_sections = 0
    found_values: List[str] = []
    current_section: Optional[str] = None

    for raw_line in cleaned.splitlines():
        sec_match = _SECTION_RE.match(raw_line)
        if sec_match:
            current_section = sec_match.group(1).strip().lower()
            if current_section == "update":
                update_sections += 1
            continue
        if current_section == "update":
            if _NEXUS_KEY_RE.match(raw_line):
                _, _, rhs = raw_line.partition("=")
                found_values.append(rhs.strip())

    if update_sections != 1:
        raise RuntimeError(
            f"edpe.ini validation failed: expected exactly 1 [Update] section, found {update_sections}"
        )
    if found_values != [str(expected)]:
        raise RuntimeError(
            f"edpe.ini validation failed: expected Nexus={expected} in [Update], found {found_values!r}"
        )


def format_nexus_changelog(markdown_text: str) -> str:
    """Convert GitHub Markdown release notes into clean plain text for Nexus Mods."""
    if not markdown_text or not markdown_text.strip():
        return ""

    text = markdown_text.replace("\r\n", "\n").replace("\r", "\n")

    # Remove fenced code block delimiters while keeping inner lines
    text = re.sub(r"^\s*```[^\n]*\n?", "", text, flags=re.MULTILINE)

    # Convert images ![alt](url) -> alt
    text = re.sub(r"!\[([^\]]*)\]\([^)]+\)", lambda m: m.group(1).strip(), text)

    # Convert Markdown links [label](url)
    def _replace_link(match: re.Match[str]) -> str:
        label = match.group(1).strip()
        url = match.group(2).strip()
        if not label:
            return url
        if _PR_ISSUE_URL_RE.match(url) or label == url:
            return label
        return f"{label} ({url})"

    text = re.sub(r"\[([^\]]+)\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)", _replace_link, text)

    # Process line by line for headings, blockquotes, and list markers
    cleaned_lines: List[str] = []
    for line in text.split("\n"):
        # Strip blockquote prefix
        line = re.sub(r"^\s*>\s?", "", line)

        # Strip horizontal rules
        if re.match(r"^\s*(?:[-*_]\s*){3,}$", line):
            continue

        # Headings: ### Title -> Title
        heading_match = re.match(r"^\s*#{1,6}\s+(.+?)\s*#*\s*$", line)
        if heading_match:
            line = heading_match.group(1).strip()
        else:
            # Normalize unordered list markers (* or + -> -)
            line = re.sub(r"^(\s*)[*+]\s+", r"\1- ", line)

        # Inline code `code` -> code
        line = re.sub(r"`([^`]+)`", r"\1", line)
        # Bold **text** or __text__ -> text
        line = re.sub(r"\*\*(.+?)\*\*", r"\1", line)
        line = re.sub(r"(?<!\w)__(.+?)__(?!\w)", r"\1", line)
        # Italic *text* or _text_ -> text (preserve snake_case identifiers)
        line = re.sub(r"(?<!\*)\*(?!\s)(.+?)(?<!\s)\*(?!\*)", r"\1", line)
        line = re.sub(r"(?<!\w)_(?!\s)(.+?)(?<!\s)_(?!\w)", r"\1", line)
        # Strikethrough ~~text~~ -> text
        line = re.sub(r"~~(.+?)~~", r"\1", line)

        cleaned_lines.append(line.rstrip())

    result = "\n".join(cleaned_lines)
    # Collapse 3+ consecutive newlines into 2
    result = re.sub(r"\n{3,}", "\n\n", result)
    return result.strip()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest().upper()


def _collect_stage_files(stage_dir: Path) -> List[Tuple[str, Path]]:
    """Return sorted (arcname, path) pairs from stage_dir, excluding *.pdb and *.map."""
    if not stage_dir.is_dir():
        raise FileNotFoundError(f"Stage directory not found: {stage_dir}")

    entries: List[Tuple[str, Path]] = []
    for root, _dirs, files in os.walk(stage_dir):
        root_path = Path(root)
        rel_root = root_path.relative_to(stage_dir)
        for filename in sorted(files):
            if filename.lower().endswith(_EXCLUDED_STAGE_SUFFIXES):
                continue
            src_file = root_path / filename
            arcname = (rel_root / filename).as_posix()
            entries.append((arcname, src_file))

    if not entries:
        raise RuntimeError(f"No runtime files found in stage directory: {stage_dir}")
    entries.sort(key=lambda item: item[0])
    return entries


def copy_stage_tree(stage_dir: Path, dest_dir: Path) -> int:
    """Recursively copy build/stage into dest_dir, excluding *.pdb and *.map."""
    entries = _collect_stage_files(stage_dir)
    for arcname, src_file in entries:
        dst_file = dest_dir / arcname
        dst_file.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src_file, dst_file)
    return len(entries)


def create_zip_from_dir(source_dir: Path, zip_path: Path) -> None:
    """Create a deterministic ZIP_DEFLATED archive from source_dir contents."""
    zip_path.parent.mkdir(parents=True, exist_ok=True)
    files_to_pack: List[Path] = []
    for root, _dirs, files in os.walk(source_dir):
        root_path = Path(root)
        for filename in sorted(files):
            files_to_pack.append(root_path / filename)
    files_to_pack.sort(key=lambda p: p.relative_to(source_dir).as_posix())

    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for file_path in files_to_pack:
            arcname = file_path.relative_to(source_dir).as_posix()
            zf.write(file_path, arcname=arcname)


def _zip_info_for_bytes(arcname: str, mtime: Optional[float] = None) -> zipfile.ZipInfo:
    dt = time.localtime(mtime if mtime is not None else time.time())[:6]
    if dt[0] < 1980:
        dt = (1980, 1, 1, 0, 0, 0)
    zi = zipfile.ZipInfo(filename=arcname, date_time=dt)
    zi.compress_type = zipfile.ZIP_DEFLATED
    zi.external_attr = 0o644 << 16
    return zi


def create_release_zip(
    stage_files: Sequence[Tuple[str, Path]],
    readme_path: Path,
    ini_bytes: bytes,
    ini_mtime: float,
    zip_path: Path,
) -> str:
    """Pack a release archive directly from stage_files + README + in-memory edpe.ini."""
    zip_path.parent.mkdir(parents=True, exist_ok=True)
    entries: Dict[str, Optional[Path]] = {arcname: src for arcname, src in stage_files}
    entries["README.md"] = readme_path
    entries["edpe.ini"] = None

    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for arcname in sorted(entries):
            src = entries[arcname]
            if src is None:
                zf.writestr(_zip_info_for_bytes(arcname, ini_mtime), ini_bytes)
            else:
                zf.write(src, arcname=arcname)

    return sha256_file(zip_path)


def create_symbols_zip(
    stage_dir: Path,
    readme_bytes: bytes,
    zip_path: Path,
) -> None:
    """Pack debug symbol files and README.txt directly without staging copies."""
    zip_path.parent.mkdir(parents=True, exist_ok=True)
    entries: Dict[str, Optional[Path]] = {
        sym_file: stage_dir / sym_file for sym_file in _REQUIRED_SYMBOL_FILES
    }
    entries["README.txt"] = None

    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for arcname in sorted(entries):
            src = entries[arcname]
            if src is None:
                zf.writestr(_zip_info_for_bytes(arcname), readme_bytes)
            else:
                zf.write(src, arcname=arcname)


def build_symbols_readme_lines(tag: str, symbols_archive_name: str) -> List[str]:
    return [
        f"{symbols_archive_name} contains debug symbol files (dxgi.pdb and dxgi.map) for EDPE {tag}.",
        "",
        "In most cases, you do NOT need to download or install this archive.",
        "It is only needed by the developer to analyze crashes or issues reported by users.",
        "",
        "If a developer asks you to use it while troubleshooting a crash:",
        "1. Extract dxgi.pdb into the same folder as EDPE's dxgi.dll (next to EliteDangerous64.exe).",
        "2. Reproduce the issue and attach the generated crash_*.log / edpe.log from the logs folder.",
    ]


def write_github_outputs(output_path: Path, values: Dict[str, str]) -> None:
    """Append key-value pairs to $GITHUB_OUTPUT safely (random EOF delimiter for multiline)."""
    output_path.parent.mkdir(parents=True, exist_ok=True)
    with output_path.open("a", encoding="utf-8", newline="\n") as f:
        for key, val in values.items():
            if "\n" in val or "\r" in val:
                delim = f"EOF_{secrets.token_hex(12)}"
                while delim in val:
                    delim = f"EOF_{secrets.token_hex(12)}"
                f.write(f"{key}<<{delim}\n{val}\n{delim}\n")
            else:
                f.write(f"{key}={val}\n")


def prepare_release(
    *,
    tag: str,
    stage_dir: Path,
    readme_path: Path,
    ini_path: Path,
    out_dir: Path,
    prerelease: bool = False,
    nexus_web_mod_id: str = "",
    tag_message_file: Optional[Path] = None,
    github_output: Optional[Path] = None,
    skip_github: bool = False,
    skip_nexus: Optional[bool] = None,
) -> Dict[str, object]:
    """Build GitHub, Nexus, and Debug archives plus release metadata."""
    if not tag or not tag.strip():
        raise ValueError("Release tag must be non-empty")
    tag = tag.strip()
    clean_version = tag[1:] if tag.startswith("v") else tag

    if not readme_path.is_file():
        raise FileNotFoundError(f"Required README file not found: {readme_path}")
    if not ini_path.is_file():
        raise FileNotFoundError(f"Required configuration file not found: {ini_path}")

    build_github = not skip_github
    build_nexus = (not prerelease) if skip_nexus is None else (not skip_nexus)

    if build_github:
        for sym_file in _REQUIRED_SYMBOL_FILES:
            sym_path = stage_dir / sym_file
            if not sym_path.is_file():
                raise FileNotFoundError(f"Required symbol file not found: {sym_path}")

    stage_files = _collect_stage_files(stage_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    raw_ini = _read_text_preserve_newlines(ini_path)
    ini_mtime = ini_path.stat().st_mtime

    archive_name = f"EDPE({tag}).zip"
    gh_sha_name = f"{archive_name}.sha256"
    symbols_archive_name = f"EDPE({tag})-DEBUG.zip"
    symbols_readme_lines = build_symbols_readme_lines(tag, symbols_archive_name)

    gh_archive_path = out_dir / archive_name
    gh_sha_path = out_dir / gh_sha_name
    symbols_archive_path = out_dir / symbols_archive_name

    nexus_out_dir = out_dir / "nexus-package"
    if nexus_out_dir.exists():
        shutil.rmtree(nexus_out_dir)
    nexus_out_dir.mkdir(parents=True, exist_ok=True)
    nexus_archive_path = nexus_out_dir / archive_name
    nexus_sha_path = nexus_out_dir / gh_sha_name

    gh_ini_bytes: Optional[bytes] = None
    if build_github:
        gh_ini_text = patch_update_nexus_flag(raw_ini, 0)
        verify_update_nexus_flag(gh_ini_text, 0)
        gh_ini_bytes = gh_ini_text.encode("utf-8")

    nexus_ini_bytes: Optional[bytes] = None
    if build_nexus:
        nexus_ini_text = patch_update_nexus_flag(raw_ini, 1)
        verify_update_nexus_flag(nexus_ini_text, 1)
        nexus_ini_bytes = nexus_ini_text.encode("utf-8")

    symbols_readme_bytes = ("\r\n".join(symbols_readme_lines) + "\r\n").encode("utf-8")

    # Pack independent archives concurrently (zlib releases the GIL)
    gh_sha256 = ""
    nexus_sha256 = ""
    with ThreadPoolExecutor(max_workers=3) as pool:
        gh_future = (
            pool.submit(
                create_release_zip,
                stage_files,
                readme_path,
                gh_ini_bytes,
                ini_mtime,
                gh_archive_path,
            )
            if build_github and gh_ini_bytes is not None
            else None
        )
        nexus_future = (
            pool.submit(
                create_release_zip,
                stage_files,
                readme_path,
                nexus_ini_bytes,
                ini_mtime,
                nexus_archive_path,
            )
            if build_nexus and nexus_ini_bytes is not None
            else None
        )
        symbols_future = (
            pool.submit(
                create_symbols_zip,
                stage_dir,
                symbols_readme_bytes,
                symbols_archive_path,
            )
            if build_github
            else None
        )

        if gh_future is not None:
            gh_sha256 = gh_future.result()
            gh_sha_path.write_text(f"{gh_sha256}  {archive_name}\n", encoding="ascii")
        if nexus_future is not None:
            nexus_sha256 = nexus_future.result()
            nexus_sha_path.write_text(f"{nexus_sha256}  {archive_name}\n", encoding="ascii")
        if symbols_future is not None:
            symbols_future.result()

    # Build release body, Discord changelog, and Nexus plain-text changelog
    raw_tag_msg = ""
    if tag_message_file is not None and tag_message_file.is_file():
        raw_tag_msg = tag_message_file.read_text(encoding="utf-8-sig").strip()
    if not raw_tag_msg:
        raw_tag_msg = f"EDPE Release {tag}"

    web_mod_id = nexus_web_mod_id.strip()
    if not prerelease and web_mod_id:
        nexus_notice = (
            "If you'd like to support me, please download the mod from "
            f"[Nexus Mods](https://www.nexusmods.com/elitedangerous/mods/{web_mod_id}?tab=files)."
        )
        discord_changelog = f"{nexus_notice}\n\n{raw_tag_msg}"
    else:
        discord_changelog = raw_tag_msg

    symbols_tip_lines = ["> [!TIP]"] + [
        ">" if line == "" else f"> {line}" for line in symbols_readme_lines
    ]
    release_body = f"{discord_changelog}\n\n" + "\n".join(symbols_tip_lines) + "\n"

    release_body_path = out_dir / "release-body.md"
    release_body_path.write_text(release_body, encoding="utf-8")

    discord_changelog_path = out_dir / "discord-changelog.md"
    discord_changelog_path.write_text(discord_changelog + "\n", encoding="utf-8")

    nexus_changelog = format_nexus_changelog(raw_tag_msg)
    if not nexus_changelog:
        nexus_changelog = f"EDPE Release {tag}"
    nexus_changelog_path = out_dir / "nexus-changelog.txt"
    nexus_changelog_path.write_text(nexus_changelog + "\n", encoding="utf-8")
    (nexus_out_dir / "nexus-changelog.txt").write_text(nexus_changelog + "\n", encoding="utf-8")

    # Write release-manifest.json
    manifest: Dict[str, object] = {
        "tag": tag,
        "clean_version": clean_version,
        "prerelease": prerelease,
        "archive_name": archive_name,
        "sha_file": gh_sha_name,
        "sha256": gh_sha256,
        "nexus_archive_rel": f"nexus-package/{archive_name}" if build_nexus else "",
        "nexus_sha_file_rel": f"nexus-package/{gh_sha_name}" if build_nexus else "",
        "nexus_sha256": nexus_sha256,
        "symbols_archive_name": symbols_archive_name,
        "release_body_file": "release-body.md",
        "discord_changelog_file": "discord-changelog.md",
        "nexus_changelog_file": "nexus-changelog.txt",
        "nexus_web_mod_id": web_mod_id,
    }
    manifest_path = out_dir / "release-manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    (nexus_out_dir / "release-manifest.json").write_text(
        json.dumps(manifest, indent=2) + "\n", encoding="utf-8"
    )

    if github_output is not None:
        write_github_outputs(
            github_output,
            {
                "tag": tag,
                "clean_version": clean_version,
                "prerelease": "true" if prerelease else "false",
                "archive_name": archive_name,
                "sha_file": gh_sha_name,
                "sha256": gh_sha256,
                "nexus_archive_name": f"nexus-package/{archive_name}" if build_nexus else "",
                "nexus_sha_file": f"nexus-package/{gh_sha_name}" if build_nexus else "",
                "nexus_sha256": nexus_sha256,
                "symbols_archive_name": symbols_archive_name,
                "release_body_file": str(release_body_path),
                "discord_changelog_file": str(discord_changelog_path),
                "nexus_changelog_file": str(nexus_changelog_path),
                "manifest_file": str(manifest_path),
                "changelog": nexus_changelog,
            },
        )

    return manifest


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Package EDPE release archives, checksums, and changelogs."
    )
    parser.add_argument("--tag", required=True, help="Release git tag (e.g. v0.9.2)")
    parser.add_argument("--stage-dir", required=True, type=Path, help="Path to build/stage directory")
    parser.add_argument("--readme", required=True, type=Path, help="Path to README.md")
    parser.add_argument("--ini", required=True, type=Path, help="Path to edpe.ini")
    parser.add_argument(
        "--tag-message-file",
        type=Path,
        default=None,
        help="Optional path to raw tag message Markdown file",
    )
    parser.add_argument("--out-dir", required=True, type=Path, help="Output directory")
    parser.add_argument(
        "--prerelease",
        nargs="?",
        const="true",
        default="false",
        type=parse_bool,
        help="Whether this release is a pre-release (true/false)",
    )
    parser.add_argument(
        "--nexus-web-mod-id",
        default="",
        help="Numeric Nexus Mods web mod ID (e.g. 15) for download links",
    )
    parser.add_argument(
        "--github-output",
        type=Path,
        default=None,
        help="Optional path to $GITHUB_OUTPUT file",
    )
    parser.add_argument(
        "--skip-github",
        action="store_true",
        help="Skip building GitHub release and debug symbol archives (e.g. nexus-only mode)",
    )
    parser.add_argument(
        "--skip-nexus",
        action="store_true",
        help="Skip building the Nexus Mods archive",
    )
    return parser


def main(argv: Optional[List[str]] = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    manifest = prepare_release(
        tag=args.tag,
        stage_dir=args.stage_dir,
        readme_path=args.readme,
        ini_path=args.ini,
        out_dir=args.out_dir,
        prerelease=args.prerelease,
        nexus_web_mod_id=args.nexus_web_mod_id,
        tag_message_file=args.tag_message_file,
        github_output=args.github_output,
        skip_github=args.skip_github,
        skip_nexus=True if args.skip_nexus else None,
    )
    print(
        f"Prepared {manifest['archive_name']} "
        f"(GitHub SHA-256: {manifest['sha256'] or 'skipped'}, "
        f"Nexus SHA-256: {manifest['nexus_sha256'] or 'skipped'})"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
