#!/usr/bin/env python3
"""Parse EDPE session and crash logs from GitHub issue bodies/comments and maintain a summary comment."""

from __future__ import annotations

import gzip
import io
import json
import os
import re
import sys
import tarfile
import urllib.error
import urllib.parse
import urllib.request
import zipfile
import zlib
from dataclasses import dataclass
from typing import Any, TypeVar

COMMENT_MARKER = "<!-- edpe-log-summary -->"
MAX_DOWNLOAD_BYTES = 128 * 1024
MAX_ARCHIVE_DOWNLOAD_BYTES = 10 * 1024 * 1024
MAX_ATTACHMENTS = 6
MAX_ARCHIVE_ENTRIES = 16
CRASH_SCAN_WINDOW = 250
SESSION_SCAN_WINDOW = 300
GPU_SCAN_WINDOW = 30

ATTACHMENT_LINK_RE = re.compile(
    r"\[([^\]]+)\]\((https://github\.com/(?:user-attachments/files/[^\s)]+|[^/\s]+/[^/\s]+/files/[^\s)]+))\)",
    re.IGNORECASE,
)
BARE_ATTACHMENT_RE = re.compile(
    r"(?<!\()(https://github\.com/(?:user-attachments/files/[^\s)>]+|[^/\s]+/[^/\s]+/files/[^\s)>]+))",
    re.IGNORECASE,
)
LOG_EXT_RE = re.compile(r"\.(?:log|txt)$", re.IGNORECASE)
ARCHIVE_EXT_RE = re.compile(
    r"\.(?:zip|tar\.gz|tgz|tar\.bz2|tbz2|tar\.xz|txz|tar|(?:log|txt)\.gz)$",
    re.IGNORECASE,
)
LINE_NUMBER_PREFIX_RE = re.compile(r"^\s*\d{1,7}\s*:(?!\d)\s?")

PRIMARY_CATEGORY_LABELS = frozenset({"bug", "enhancement", "question", "documentation"})

INLINE_LOG_FOOTNOTE = (
    "> ℹ️ *Parsed from an inline log excerpt — if possible, please attach the full "
    "`edpe.log` (and `edpe.ini`) in a comment via the GitHub web UI.*"
)

_T = TypeVar("_T")


@dataclass
class ParsedLogInfo:
    source_name: str = ""
    log_kind: str = ""  # "session" | "crash"
    edpe_build: str = ""
    process: str = ""
    os_version: str = ""
    runtime: str = ""
    proton_env: str = ""
    cpu: str = ""
    ram: str = ""
    gpu: str = ""
    driver: str = ""
    d3d11: str = ""
    # Mod Ecosystem fields (Phase 19)
    proxy_chain_dxgi: str = ""
    proxy_chain_d3d11: str = ""
    hud_compat_mode: str = ""
    local_nvapi: str = ""
    overlays_injectors: str = ""
    linux_layers: str = ""
    # Crash-only fields
    exception_code: str = ""
    exception_address: str = ""
    access_violation: str = ""
    last_hresult: str = ""
    upscaler_backend: str = ""
    upscaler_mode: str = ""
    resolution: str = ""
    frame_number: str = ""

    def has_env_data(self) -> bool:
        return any(
            (
                self.edpe_build,
                self.os_version,
                self.runtime,
                self.cpu,
                self.gpu,
                self.driver,
            )
        )

    def has_crash_data(self) -> bool:
        return bool(self.exception_code or self.exception_address)

    def has_mod_ecosystem_data(self) -> bool:
        return any(
            (
                self.proxy_chain_dxgi,
                self.proxy_chain_d3d11,
                self.hud_compat_mode,
                self.local_nvapi,
                self.overlays_injectors,
                self.linux_layers,
            )
        )


def _clean_value(val: str) -> str:
    return val.strip().replace("\r", "")


def _normalize_log_line(raw_line: str) -> str:
    """Strip optional line-number prefixes (e.g. '   2: ') without corrupting timestamps."""
    return LINE_NUMBER_PREFIX_RE.sub("", raw_line, count=1).strip()


def _pick_field(current: str, candidate: str) -> str:
    if not candidate:
        return current
    if not current or ("Pending" in current and "Pending" not in candidate):
        return candidate
    return current


def _is_inline_source(source: str) -> bool:
    return source == "issue description" or source == "inline log" or source.startswith("comment #")


def is_archive_name(name: str) -> bool:
    return bool(ARCHIVE_EXT_RE.search((name or "").strip()))


def _escape_md_code(val: str) -> str:
    cleaned = " ".join(val.replace("\r", " ").replace("\n", " ").split())
    cleaned = cleaned.replace("|", "\\|").replace("`", "'")
    if len(cleaned) > 220:
        cleaned = cleaned[:217].rstrip() + "..."
    return f"`{cleaned}`"


def extract_log_urls(markdown_text: str) -> list[tuple[str, str]]:
    """Return list of (display_name, url) for GitHub .log/.txt or log archive attachments."""
    if not markdown_text:
        return []

    found: list[tuple[str, str]] = []
    seen_urls: set[str] = set()

    def maybe_add(label: str, url: str) -> None:
        clean_url = url.rstrip(".,;:")
        if clean_url in seen_urls:
            return
        parsed_path = urllib.parse.urlparse(clean_url).path
        filename = os.path.basename(parsed_path)
        name = label.strip() or filename
        if (
            LOG_EXT_RE.search(name)
            or LOG_EXT_RE.search(filename)
            or ARCHIVE_EXT_RE.search(name)
            or ARCHIVE_EXT_RE.search(filename)
        ):
            seen_urls.add(clean_url)
            found.append((name, clean_url))

    for m in ATTACHMENT_LINK_RE.finditer(markdown_text):
        maybe_add(m.group(1), m.group(2))

    for m in BARE_ATTACHMENT_RE.finditer(markdown_text):
        maybe_add("", m.group(1))

    return found


def _clean_archive_member_path(raw_name: str) -> str:
    normalized = raw_name.replace("\\", "/").strip()
    while normalized.startswith("./"):
        normalized = normalized[2:]
    return normalized.lstrip("/")


def _should_skip_archive_member(raw_name: str) -> bool:
    clean = _clean_archive_member_path(raw_name)
    if not clean or clean.endswith("/"):
        return True
    parts = [p for p in clean.split("/") if p]
    if any(p == "__MACOSX" for p in parts):
        return True
    basename = parts[-1]
    if basename.startswith("._"):
        return True
    return not bool(LOG_EXT_RE.search(basename))


def _sort_archive_members(entries: list[tuple[str, _T]]) -> list[tuple[str, _T]]:
    """Prioritize primary edpe.log, then newest crash_*.log, then other .log, then .txt."""
    edpe_logs: list[tuple[str, _T]] = []
    crash_logs: list[tuple[str, _T]] = []
    other_logs: list[tuple[str, _T]] = []
    txt_files: list[tuple[str, _T]] = []

    for clean_path, item in entries:
        basename_lower = clean_path.rsplit("/", 1)[-1].lower()
        if basename_lower == "edpe.log":
            edpe_logs.append((clean_path, item))
        elif basename_lower.startswith("crash_") and basename_lower.endswith(".log"):
            crash_logs.append((clean_path, item))
        elif basename_lower.endswith(".log"):
            other_logs.append((clean_path, item))
        else:
            txt_files.append((clean_path, item))

    edpe_logs.sort(key=lambda pair: (pair[0].count("/"), pair[0].lower()))
    crash_logs.sort(key=lambda pair: pair[0].rsplit("/", 1)[-1].lower(), reverse=True)
    other_logs.sort(key=lambda pair: pair[0].lower())
    txt_files.sort(key=lambda pair: pair[0].lower())
    return edpe_logs + crash_logs + other_logs + txt_files


def parse_archive_bytes(raw_bytes: bytes, archive_name: str) -> list[ParsedLogInfo]:
    """Parse EDPE logs from an in-memory .zip, .tar.*, or .log.gz/.txt.gz archive."""
    if not raw_bytes:
        return []

    lower_name = (archive_name or "").strip().lower()
    parsed_logs: list[ParsedLogInfo] = []

    if lower_name.endswith(".zip"):
        try:
            with zipfile.ZipFile(io.BytesIO(raw_bytes)) as zf:
                candidates: list[tuple[str, zipfile.ZipInfo]] = []
                for member in zf.infolist():
                    if member.is_dir() or _should_skip_archive_member(member.filename):
                        continue
                    candidates.append((_clean_archive_member_path(member.filename), member))

                for clean_path, member in _sort_archive_members(candidates)[:MAX_ARCHIVE_ENTRIES]:
                    try:
                        with zf.open(member, "r") as fh:
                            content = fh.read(MAX_DOWNLOAD_BYTES).decode("utf-8", errors="replace")
                    except (RuntimeError, zipfile.BadZipFile, OSError, EOFError, zlib.error) as exc:
                        print(f"Warning: failed to read {clean_path} in {archive_name}: {exc}")
                        continue
                    parsed = parse_log_text(content, source_name=f"{archive_name}/{clean_path}")
                    if parsed:
                        parsed_logs.append(parsed)
        except (zipfile.BadZipFile, OSError, EOFError, zlib.error) as exc:
            print(f"Warning: failed to open zip archive {archive_name}: {exc}")
        return parsed_logs

    if re.search(r"\.(?:tar\.gz|tgz|tar\.bz2|tbz2|tar\.xz|txz|tar)$", lower_name):
        try:
            with tarfile.open(fileobj=io.BytesIO(raw_bytes), mode="r:*") as tf:
                candidates_tar: list[tuple[str, tarfile.TarInfo]] = []
                for member in tf.getmembers():
                    if not member.isfile() or _should_skip_archive_member(member.name):
                        continue
                    candidates_tar.append((_clean_archive_member_path(member.name), member))

                for clean_path, member in _sort_archive_members(candidates_tar)[:MAX_ARCHIVE_ENTRIES]:
                    try:
                        fh = tf.extractfile(member)
                        if fh is None:
                            continue
                        with fh:
                            content = fh.read(MAX_DOWNLOAD_BYTES).decode("utf-8", errors="replace")
                    except (tarfile.TarError, OSError, EOFError, zlib.error) as exc:
                        print(f"Warning: failed to read {clean_path} in {archive_name}: {exc}")
                        continue
                    parsed = parse_log_text(content, source_name=f"{archive_name}/{clean_path}")
                    if parsed:
                        parsed_logs.append(parsed)
        except (tarfile.TarError, OSError, EOFError, zlib.error) as exc:
            print(f"Warning: failed to open tar archive {archive_name}: {exc}")
        return parsed_logs

    if lower_name.endswith((".log.gz", ".txt.gz")):
        try:
            with gzip.GzipFile(fileobj=io.BytesIO(raw_bytes), mode="rb") as gf:
                content = gf.read(MAX_DOWNLOAD_BYTES).decode("utf-8", errors="replace")
        except (gzip.BadGzipFile, OSError, EOFError, zlib.error) as exc:
            print(f"Warning: failed to decompress gzip file {archive_name}: {exc}")
            return []
        inner_name = archive_name[:-3] if archive_name.lower().endswith(".gz") else archive_name
        parsed = parse_log_text(content, source_name=inner_name)
        if parsed:
            parsed_logs.append(parsed)
        return parsed_logs

    return parsed_logs


def _parse_crash_window(norm_lines: list[str], start: int, info: ParsedLogInfo) -> None:
    in_section = ""
    for offset, line in enumerate(norm_lines[start : start + CRASH_SCAN_WINDOW]):
        if not line:
            continue
        if offset > 0 and (line.startswith("```") or line.strip("= ") == "EDPE CRASH REPORT"):
            break
        if line.startswith("---") and line.endswith("---"):
            in_section = line
            continue

        if line.startswith("EDPE Version:"):
            info.edpe_build = _pick_field(info.edpe_build, _clean_value(line.split(":", 1)[1]))
        elif line.startswith("Process:"):
            info.process = _pick_field(info.process, _clean_value(line.split(":", 1)[1]))
        elif line.startswith("OS Version:"):
            info.os_version = _pick_field(info.os_version, _clean_value(line.split(":", 1)[1]))
        elif line.startswith("Runtime:"):
            info.runtime = _pick_field(info.runtime, _clean_value(line.split(":", 1)[1]))
        elif line.startswith("Proton Env:"):
            info.proton_env = _pick_field(info.proton_env, _clean_value(line.split(":", 1)[1]))
        elif line.startswith("CPU:"):
            info.cpu = _pick_field(info.cpu, _clean_value(line.split(":", 1)[1]))
        elif line.startswith("RAM:"):
            info.ram = _pick_field(info.ram, _clean_value(line.split(":", 1)[1]))
        elif line.startswith("GPU:"):
            info.gpu = _pick_field(info.gpu, _clean_value(line.split(":", 1)[1]))
        elif line.startswith("Driver Version:"):
            info.driver = _pick_field(info.driver, _clean_value(line.split(":", 1)[1]))
        elif line.startswith("D3D11:"):
            info.d3d11 = _pick_field(info.d3d11, _clean_value(line.split(":", 1)[1]))
        elif in_section == "--- Exception Details ---":
            if line.startswith("Exception Code:"):
                info.exception_code = _pick_field(info.exception_code, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("Exception Address:"):
                info.exception_address = _pick_field(info.exception_address, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("Access Violation:"):
                info.access_violation = _pick_field(info.access_violation, _clean_value(line.split(":", 1)[1]))
        elif in_section == "--- Graphics State ---":
            if line.startswith("Last D3D11 HRESULT:"):
                info.last_hresult = _pick_field(info.last_hresult, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("Upscaler Backend:"):
                info.upscaler_backend = _pick_field(info.upscaler_backend, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("Upscaler Mode:"):
                info.upscaler_mode = _pick_field(info.upscaler_mode, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("Resolution:"):
                info.resolution = _pick_field(info.resolution, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("Frame Number:"):
                info.frame_number = _pick_field(info.frame_number, _clean_value(line.split(":", 1)[1]))


def _parse_session_window(norm_lines: list[str], start: int, info: ParsedLogInfo) -> None:
    in_session_banner = False
    in_gpu_block = False
    in_mod_block = False
    for line in norm_lines[start : start + SESSION_SCAN_WINDOW]:
        if not line:
            continue
        if line.startswith("```"):
            in_session_banner = False
            in_gpu_block = False
            in_mod_block = False
            continue
        if line.startswith("EDPE Session Start"):
            in_session_banner = True
            in_gpu_block = False
            in_mod_block = False
            continue
        if in_session_banner and line.startswith("========"):
            in_session_banner = False
            continue
        if line == "--- GPU & Driver ---":
            in_session_banner = False
            in_gpu_block = True
            in_mod_block = False
            continue
        if in_gpu_block and line.startswith("--------"):
            in_gpu_block = False
            continue
        if line == "--- Mod Ecosystem ---" or line.endswith("--- Mod Ecosystem ---"):
            in_session_banner = False
            in_gpu_block = False
            in_mod_block = True
            continue
        if in_mod_block and line.startswith("--------"):
            in_mod_block = False
            continue

        if in_session_banner:
            if line.startswith("Build:"):
                info.edpe_build = _pick_field(info.edpe_build, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("Process:"):
                info.process = _pick_field(info.process, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("OS:"):
                info.os_version = _pick_field(info.os_version, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("Runtime:"):
                info.runtime = _pick_field(info.runtime, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("Env:"):
                info.proton_env = _pick_field(info.proton_env, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("CPU:"):
                info.cpu = _pick_field(info.cpu, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("RAM:"):
                info.ram = _pick_field(info.ram, _clean_value(line.split(":", 1)[1]))
        elif in_gpu_block:
            if line.startswith("GPU:"):
                info.gpu = _pick_field(info.gpu, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("Driver:"):
                info.driver = _pick_field(info.driver, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("D3D11:"):
                info.d3d11 = _pick_field(info.d3d11, _clean_value(line.split(":", 1)[1]))
        elif in_mod_block:
            if line.startswith("Proxy Chain DXGI:"):
                info.proxy_chain_dxgi = _pick_field(info.proxy_chain_dxgi, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("Proxy Chain D3D11:"):
                info.proxy_chain_d3d11 = _pick_field(info.proxy_chain_d3d11, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("HUD Compat Mode:"):
                info.hud_compat_mode = _pick_field(info.hud_compat_mode, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("Local NVAPI:"):
                info.local_nvapi = _pick_field(info.local_nvapi, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("Overlays & Injectors:"):
                info.overlays_injectors = _pick_field(info.overlays_injectors, _clean_value(line.split(":", 1)[1]))
            elif line.startswith("Linux Layers:"):
                info.linux_layers = _pick_field(info.linux_layers, _clean_value(line.split(":", 1)[1]))


def _parse_gpu_window(norm_lines: list[str], start: int, info: ParsedLogInfo) -> None:
    for line in norm_lines[start + 1 : start + GPU_SCAN_WINDOW]:
        if not line:
            continue
        if line.startswith("--------") or line.startswith("```") or line.startswith("EDPE Session Start"):
            break
        if line.startswith("GPU:"):
            info.gpu = _pick_field(info.gpu, _clean_value(line.split(":", 1)[1]))
        elif line.startswith("Driver:"):
            info.driver = _pick_field(info.driver, _clean_value(line.split(":", 1)[1]))
        elif line.startswith("D3D11:"):
            info.d3d11 = _pick_field(info.d3d11, _clean_value(line.split(":", 1)[1]))


def _parse_mod_window(norm_lines: list[str], start: int, info: ParsedLogInfo) -> None:
    for line in norm_lines[start + 1 : start + GPU_SCAN_WINDOW]:
        if not line:
            continue
        if line.startswith("--------") or line.startswith("```") or line.startswith("EDPE Session Start"):
            break
        if line.startswith("Proxy Chain DXGI:"):
            info.proxy_chain_dxgi = _pick_field(info.proxy_chain_dxgi, _clean_value(line.split(":", 1)[1]))
        elif line.startswith("Proxy Chain D3D11:"):
            info.proxy_chain_d3d11 = _pick_field(info.proxy_chain_d3d11, _clean_value(line.split(":", 1)[1]))
        elif line.startswith("HUD Compat Mode:"):
            info.hud_compat_mode = _pick_field(info.hud_compat_mode, _clean_value(line.split(":", 1)[1]))
        elif line.startswith("Local NVAPI:"):
            info.local_nvapi = _pick_field(info.local_nvapi, _clean_value(line.split(":", 1)[1]))
        elif line.startswith("Overlays & Injectors:"):
            info.overlays_injectors = _pick_field(info.overlays_injectors, _clean_value(line.split(":", 1)[1]))
        elif line.startswith("Linux Layers:"):
            info.linux_layers = _pick_field(info.linux_layers, _clean_value(line.split(":", 1)[1]))


def parse_log_text(text: str, source_name: str = "inline log") -> ParsedLogInfo | None:
    """Parse EDPE session header (edpe.log) and/or crash report (crash_*.log) anywhere in text."""
    if not text:
        return None

    norm_lines = [_normalize_log_line(raw) for raw in text.splitlines()]

    crash_starts = [i for i, line in enumerate(norm_lines) if line.strip("= ") == "EDPE CRASH REPORT"]
    session_starts = [i for i, line in enumerate(norm_lines) if line.startswith("EDPE Session Start")]
    gpu_starts = [i for i, line in enumerate(norm_lines) if line == "--- GPU & Driver ---"]
    mod_starts = [
        i for i, line in enumerate(norm_lines)
        if line == "--- Mod Ecosystem ---" or line.endswith("--- Mod Ecosystem ---")
    ]

    if not crash_starts and not session_starts and not gpu_starts and not mod_starts:
        return None

    info = ParsedLogInfo(source_name=source_name)
    info.log_kind = "crash" if crash_starts else "session"

    for start in crash_starts:
        _parse_crash_window(norm_lines, start, info)

    for start in session_starts:
        _parse_session_window(norm_lines, start, info)

    for start in gpu_starts:
        _parse_gpu_window(norm_lines, start, info)

    for start in mod_starts:
        _parse_mod_window(norm_lines, start, info)

    if not info.has_env_data() and not info.has_crash_data() and not info.has_mod_ecosystem_data():
        return None
    return info


def merge_parsed_logs(logs: list[ParsedLogInfo]) -> tuple[ParsedLogInfo | None, list[str]]:
    """Merge multiple parsed logs (e.g. edpe.log + crash_*.log), preferring concrete values over Pending."""
    if not logs:
        return None, []

    merged = ParsedLogInfo()
    sources: list[str] = []

    for item in logs:
        if item.source_name and item.source_name not in sources:
            sources.append(item.source_name)
        merged.edpe_build = _pick_field(merged.edpe_build, item.edpe_build)
        merged.process = _pick_field(merged.process, item.process)
        merged.os_version = _pick_field(merged.os_version, item.os_version)
        merged.runtime = _pick_field(merged.runtime, item.runtime)
        merged.proton_env = _pick_field(merged.proton_env, item.proton_env)
        merged.cpu = _pick_field(merged.cpu, item.cpu)
        merged.ram = _pick_field(merged.ram, item.ram)
        merged.gpu = _pick_field(merged.gpu, item.gpu)
        merged.driver = _pick_field(merged.driver, item.driver)
        merged.d3d11 = _pick_field(merged.d3d11, item.d3d11)
        merged.proxy_chain_dxgi = _pick_field(merged.proxy_chain_dxgi, item.proxy_chain_dxgi)
        merged.proxy_chain_d3d11 = _pick_field(merged.proxy_chain_d3d11, item.proxy_chain_d3d11)
        merged.hud_compat_mode = _pick_field(merged.hud_compat_mode, item.hud_compat_mode)
        merged.local_nvapi = _pick_field(merged.local_nvapi, item.local_nvapi)
        merged.overlays_injectors = _pick_field(merged.overlays_injectors, item.overlays_injectors)
        merged.linux_layers = _pick_field(merged.linux_layers, item.linux_layers)
        merged.exception_code = _pick_field(merged.exception_code, item.exception_code)
        merged.exception_address = _pick_field(merged.exception_address, item.exception_address)
        merged.access_violation = _pick_field(merged.access_violation, item.access_violation)
        merged.last_hresult = _pick_field(merged.last_hresult, item.last_hresult)
        merged.upscaler_backend = _pick_field(merged.upscaler_backend, item.upscaler_backend)
        merged.upscaler_mode = _pick_field(merged.upscaler_mode, item.upscaler_mode)
        merged.resolution = _pick_field(merged.resolution, item.resolution)
        merged.frame_number = _pick_field(merged.frame_number, item.frame_number)

    if not merged.has_env_data() and not merged.has_crash_data() and not merged.has_mod_ecosystem_data():
        return None, []
    return merged, sources


def infer_missing_labels(
    issue_body: str,
    existing_labels: set[str],
    parsed: ParsedLogInfo | None,
) -> list[str]:
    """Return missing labels to add for bug reports without overriding existing category labels."""
    existing_lower = {lbl.strip().lower() for lbl in existing_labels if lbl}
    if existing_lower & PRIMARY_CATEGORY_LABELS:
        return []

    body = issue_body or ""
    has_bug_template = (
        "### Problem type" in body and "### What happens & Steps to reproduce" in body
    )
    if not has_bug_template and parsed is None:
        return []

    labels_to_add = ["bug"]

    if "platform support" not in existing_lower:
        is_proton_body = "linux / proton issue" in body.lower()
        is_proton_log = False
        if parsed is not None:
            runtime_lower = (parsed.runtime or "").lower()
            is_proton_log = (
                bool((parsed.proton_env or "").strip())
                or "proton" in runtime_lower
                or "linux" in runtime_lower
                or "wine" in runtime_lower
            )
        if is_proton_body or is_proton_log:
            labels_to_add.append("platform support")

    return labels_to_add


def render_summary_comment(
    info: ParsedLogInfo,
    sources: list[str],
    *,
    has_attached_log: bool | None = None,
) -> str:
    source_label = ", ".join(_escape_md_code(s) for s in sources) if sources else "`attached log`"
    lines = [
        COMMENT_MARKER,
        f"### 🖥️ Extracted Environment (from {source_label})",
        "",
        "| Field | Value |",
        "| :--- | :--- |",
    ]

    env_rows = [
        ("EDPE Build", info.edpe_build),
        ("Process", info.process),
        ("OS", info.os_version),
        ("Runtime", info.runtime),
        ("Proton Env", info.proton_env),
        ("CPU", info.cpu),
        ("RAM", info.ram),
        ("GPU", info.gpu),
        ("Driver", info.driver),
        ("D3D11", info.d3d11),
    ]
    for label, val in env_rows:
        if val:
            lines.append(f"| **{label}** | {_escape_md_code(val)} |")

    if info.has_mod_ecosystem_data():
        lines.extend(
            [
                "",
                "### 🧩 Mod Ecosystem",
                "",
                "| Field | Value |",
                "| :--- | :--- |",
            ]
        )
        mod_rows = [
            ("Proxy Chain DXGI", info.proxy_chain_dxgi),
            ("Proxy Chain D3D11", info.proxy_chain_d3d11),
            ("HUD Compat Mode", info.hud_compat_mode),
            ("Local NVAPI", info.local_nvapi),
            ("Overlays & Injectors", info.overlays_injectors),
            ("Linux Layers", info.linux_layers),
        ]
        for label, val in mod_rows:
            if val:
                lines.append(f"| **{label}** | {_escape_md_code(val)} |")

    if info.has_crash_data():
        lines.extend(
            [
                "",
                "### 💥 Crash Summary",
                "",
                "| Field | Value |",
                "| :--- | :--- |",
            ]
        )
        crash_rows = [
            ("Exception", info.exception_code),
            ("Address", info.exception_address),
            ("Access Violation", info.access_violation),
            ("Last D3D11 HRESULT", info.last_hresult),
            ("Upscaler", " / ".join(x for x in (info.upscaler_backend, info.upscaler_mode) if x)),
            ("Resolution", info.resolution),
            ("Frame", info.frame_number),
        ]
        for label, val in crash_rows:
            if val:
                lines.append(f"| **{label}** | {_escape_md_code(val)} |")

    inline_only = (
        bool(sources) and all(_is_inline_source(s) for s in sources)
        if has_attached_log is None
        else not has_attached_log
    )
    if inline_only:
        lines.extend(["", INLINE_LOG_FOOTNOTE])

    return "\n".join(lines) + "\n"


class _CrossHostStripAuthRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        new_req = super().redirect_request(req, fp, code, msg, headers, newurl)
        if new_req is not None:
            orig_host = urllib.parse.urlparse(req.full_url).hostname
            new_host = urllib.parse.urlparse(newurl).hostname
            if orig_host != new_host:
                new_req.remove_header("Authorization")
        return new_req


def _download_attachment_bytes(url: str, token: str = "", max_bytes: int = MAX_DOWNLOAD_BYTES) -> bytes:
    headers = {"User-Agent": "EDPE-Issue-Log-Parser/1.0"}
    if token and urllib.parse.urlparse(url).hostname == "github.com":
        headers["Authorization"] = f"Bearer {token}"
    req = urllib.request.Request(url, headers=headers, method="GET")
    opener = urllib.request.build_opener(_CrossHostStripAuthRedirect())
    with opener.open(req, timeout=15) as resp:
        return resp.read(max_bytes)


def download_attachment_prefix(url: str, token: str = "") -> str:
    raw = _download_attachment_bytes(url, token=token, max_bytes=MAX_DOWNLOAD_BYTES)
    return raw.decode("utf-8", errors="replace")


def download_attachment_archive(url: str, token: str = "") -> bytes:
    raw = _download_attachment_bytes(url, token=token, max_bytes=MAX_ARCHIVE_DOWNLOAD_BYTES + 1)
    if len(raw) > MAX_ARCHIVE_DOWNLOAD_BYTES:
        raise ValueError(f"archive exceeds {MAX_ARCHIVE_DOWNLOAD_BYTES} bytes limit")
    return raw


def github_request(
    url: str,
    token: str,
    method: str = "GET",
    payload: dict[str, Any] | None = None,
) -> tuple[int, Any]:
    headers = {
        "Authorization": f"Bearer {token}",
        "Accept": "application/vnd.github+json",
        "X-GitHub-Api-Version": "2022-11-28",
        "User-Agent": "EDPE-Issue-Log-Parser/1.0",
    }
    data = None
    if payload is not None:
        data = json.dumps(payload).encode("utf-8")
        headers["Content-Type"] = "application/json; charset=utf-8"

    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    with urllib.request.urlopen(req, timeout=20) as resp:
        raw = resp.read().decode("utf-8", errors="replace")
        return resp.status, json.loads(raw) if raw else None


def main() -> int:
    token = os.environ.get("GITHUB_TOKEN", "").strip()
    repo = os.environ.get("GITHUB_REPOSITORY", "").strip()
    issue_num = os.environ.get("ISSUE_NUMBER", "").strip()
    api_url = os.environ.get("GITHUB_API_URL", "https://api.github.com").rstrip("/")

    if not token or not repo or not issue_num.isdigit():
        print("Missing GITHUB_TOKEN, GITHUB_REPOSITORY, or ISSUE_NUMBER; skipping.")
        return 0

    _, issue = github_request(f"{api_url}/repos/{repo}/issues/{issue_num}", token)
    if not isinstance(issue, dict) or "pull_request" in issue:
        print(f"#{issue_num} is not a standard issue; skipping.")
        return 0

    _, comments = github_request(f"{api_url}/repos/{repo}/issues/{issue_num}/comments?per_page=100", token)
    if not isinstance(comments, list):
        comments = []

    issue_body = issue.get("body") or ""
    raw_labels = issue.get("labels") or []
    existing_labels = {
        (lbl.get("name") if isinstance(lbl, dict) else str(lbl)).strip()
        for lbl in raw_labels
        if lbl
    }

    existing_comment_id: int | None = None
    existing_comment_body = ""
    texts_to_scan: list[tuple[str, str]] = [("issue description", issue_body)]

    for c in comments:
        if not isinstance(c, dict):
            continue
        body = c.get("body") or ""
        if COMMENT_MARKER in body:
            existing_comment_id = c.get("id")
            existing_comment_body = body
            continue
        user = c.get("user") or {}
        if user.get("type") == "Bot":
            continue
        texts_to_scan.append((f"comment #{c.get('id', '?')}", body))

    parsed_logs: list[ParsedLogInfo] = []
    downloaded_urls: set[str] = set()

    for label, text in texts_to_scan:
        inline = parse_log_text(text, source_name=label)
        if inline:
            parsed_logs.append(inline)

        for name, url in extract_log_urls(text):
            if url in downloaded_urls or len(downloaded_urls) >= MAX_ATTACHMENTS:
                continue
            downloaded_urls.add(url)
            url_filename = os.path.basename(urllib.parse.urlparse(url).path)
            if is_archive_name(name) or is_archive_name(url_filename):
                archive_label = name if is_archive_name(name) else url_filename
                try:
                    raw_archive = download_attachment_archive(url, token)
                except Exception as exc:
                    print(f"Warning: failed to download archive {archive_label} ({url}): {exc}")
                    continue
                parsed_logs.extend(parse_archive_bytes(raw_archive, archive_name=archive_label))
            else:
                try:
                    content = download_attachment_prefix(url, token)
                except Exception as exc:
                    print(f"Warning: failed to download attachment {name} ({url}): {exc}")
                    continue
                parsed = parse_log_text(content, source_name=name)
                if parsed:
                    parsed_logs.append(parsed)

    merged, sources = merge_parsed_logs(parsed_logs)

    missing_labels = infer_missing_labels(issue_body, existing_labels, merged)
    if missing_labels:
        try:
            github_request(
                f"{api_url}/repos/{repo}/issues/{issue_num}/labels",
                token,
                method="POST",
                payload={"labels": missing_labels},
            )
            print(f"Added labels {missing_labels} to issue #{issue_num}.")
        except Exception as exc:
            print(f"Warning: failed to add labels {missing_labels} to issue #{issue_num}: {exc}")

    if not merged:
        print(f"No EDPE log headers found in issue #{issue_num}.")
        return 0

    rendered = render_summary_comment(merged, sources, has_attached_log=bool(downloaded_urls))
    if existing_comment_id is not None:
        if rendered.strip() == existing_comment_body.strip():
            print(f"Summary comment {existing_comment_id} on issue #{issue_num} is already up to date.")
            return 0
        github_request(
            f"{api_url}/repos/{repo}/issues/comments/{existing_comment_id}",
            token,
            method="PATCH",
            payload={"body": rendered},
        )
        print(f"Updated summary comment {existing_comment_id} on issue #{issue_num}.")
    else:
        github_request(
            f"{api_url}/repos/{repo}/issues/{issue_num}/comments",
            token,
            method="POST",
            payload={"body": rendered},
        )
        print(f"Posted new summary comment on issue #{issue_num}.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
