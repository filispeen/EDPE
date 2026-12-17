#!/usr/bin/env python3
"""Parse EDPE session and crash logs from GitHub issue bodies/comments and maintain a summary comment."""

from __future__ import annotations

import json
import os
import re
import sys
import urllib.error
import urllib.parse
import urllib.request
from dataclasses import dataclass, field
from typing import Any

COMMENT_MARKER = "<!-- edpe-log-summary -->"
MAX_DOWNLOAD_BYTES = 128 * 1024
MAX_ATTACHMENTS = 6

ATTACHMENT_LINK_RE = re.compile(
    r"\[([^\]]+)\]\((https://github\.com/(?:user-attachments/files/[^\s)]+|[^/\s]+/[^/\s]+/files/[^\s)]+))\)",
    re.IGNORECASE,
)
BARE_ATTACHMENT_RE = re.compile(
    r"(?<!\()(https://github\.com/(?:user-attachments/files/[^\s)>]+|[^/\s]+/[^/\s]+/files/[^\s)>]+))",
    re.IGNORECASE,
)
LOG_EXT_RE = re.compile(r"\.(?:log|txt)$", re.IGNORECASE)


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


def _escape_md_code(val: str) -> str:
    cleaned = " ".join(val.replace("\r", " ").replace("\n", " ").split())
    cleaned = cleaned.replace("|", "\\|").replace("`", "'")
    if len(cleaned) > 220:
        cleaned = cleaned[:217].rstrip() + "..."
    return f"`{cleaned}`"


def extract_log_urls(markdown_text: str) -> list[tuple[str, str]]:
    """Return list of (display_name, url) for GitHub .log/.txt attachments."""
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
        if LOG_EXT_RE.search(name) or LOG_EXT_RE.search(filename):
            seen_urls.add(clean_url)
            found.append((name, clean_url))

    for m in ATTACHMENT_LINK_RE.finditer(markdown_text):
        maybe_add(m.group(1), m.group(2))

    for m in BARE_ATTACHMENT_RE.finditer(markdown_text):
        maybe_add("", m.group(1))

    return found


def parse_log_text(text: str, source_name: str = "inline log") -> ParsedLogInfo | None:
    """Parse EDPE session header (edpe.log) and/or crash report (crash_*.log)."""
    if not text:
        return None

    lines = text.splitlines()
    info = ParsedLogInfo(source_name=source_name)

    is_crash = any("EDPE CRASH REPORT" in line for line in lines[:25])
    is_session = any("EDPE Session Start" in line for line in lines[:40]) or any(
        "--- GPU & Driver ---" in line for line in lines[:120]
    )

    if not is_crash and not is_session:
        return None

    info.log_kind = "crash" if is_crash else "session"

    if is_crash:
        in_section = ""
        for raw_line in lines[:250]:
            line = raw_line.strip()
            if not line:
                continue
            if line.startswith("---") and line.endswith("---"):
                in_section = line
                continue

            if line.startswith("EDPE Version:") and not info.edpe_build:
                info.edpe_build = _clean_value(line.split(":", 1)[1])
            elif line.startswith("Process:") and not info.process:
                info.process = _clean_value(line.split(":", 1)[1])
            elif line.startswith("OS Version:") and not info.os_version:
                info.os_version = _clean_value(line.split(":", 1)[1])
            elif line.startswith("Runtime:") and not info.runtime:
                info.runtime = _clean_value(line.split(":", 1)[1])
            elif line.startswith("Proton Env:") and not info.proton_env:
                info.proton_env = _clean_value(line.split(":", 1)[1])
            elif line.startswith("CPU:") and not info.cpu:
                info.cpu = _clean_value(line.split(":", 1)[1])
            elif line.startswith("RAM:") and not info.ram:
                info.ram = _clean_value(line.split(":", 1)[1])
            elif line.startswith("GPU:") and not info.gpu:
                info.gpu = _clean_value(line.split(":", 1)[1])
            elif line.startswith("Driver Version:") and not info.driver:
                info.driver = _clean_value(line.split(":", 1)[1])
            elif line.startswith("D3D11:") and not info.d3d11:
                info.d3d11 = _clean_value(line.split(":", 1)[1])
            elif in_section == "--- Exception Details ---":
                if line.startswith("Exception Code:") and not info.exception_code:
                    info.exception_code = _clean_value(line.split(":", 1)[1])
                elif line.startswith("Exception Address:") and not info.exception_address:
                    info.exception_address = _clean_value(line.split(":", 1)[1])
                elif line.startswith("Access Violation:") and not info.access_violation:
                    info.access_violation = _clean_value(line.split(":", 1)[1])
            elif in_section == "--- Graphics State ---":
                if line.startswith("Last D3D11 HRESULT:") and not info.last_hresult:
                    info.last_hresult = _clean_value(line.split(":", 1)[1])
                elif line.startswith("Upscaler Backend:") and not info.upscaler_backend:
                    info.upscaler_backend = _clean_value(line.split(":", 1)[1])
                elif line.startswith("Upscaler Mode:") and not info.upscaler_mode:
                    info.upscaler_mode = _clean_value(line.split(":", 1)[1])
                elif line.startswith("Resolution:") and not info.resolution:
                    info.resolution = _clean_value(line.split(":", 1)[1])
                elif line.startswith("Frame Number:") and not info.frame_number:
                    info.frame_number = _clean_value(line.split(":", 1)[1])
    else:
        in_session_banner = False
        in_gpu_block = False
        in_mod_block = False
        for raw_line in lines[:800]:
            line = raw_line.strip()
            if not line:
                continue
            if line.startswith("EDPE Session Start"):
                in_session_banner = True
                continue
            if in_session_banner and line.startswith("========"):
                in_session_banner = False
                continue
            if line == "--- GPU & Driver ---":
                in_gpu_block = True
                continue
            if in_gpu_block and line.startswith("--------"):
                in_gpu_block = False
                continue
            if line == "--- Mod Ecosystem ---" or line.endswith("--- Mod Ecosystem ---"):
                in_mod_block = True
                continue
            if in_mod_block and line.startswith("--------"):
                in_mod_block = False
                continue

            if in_session_banner:
                if line.startswith("Build:") and not info.edpe_build:
                    info.edpe_build = _clean_value(line.split(":", 1)[1])
                elif line.startswith("Process:") and not info.process:
                    info.process = _clean_value(line.split(":", 1)[1])
                elif line.startswith("OS:") and not info.os_version:
                    info.os_version = _clean_value(line.split(":", 1)[1])
                elif line.startswith("Runtime:") and not info.runtime:
                    info.runtime = _clean_value(line.split(":", 1)[1])
                elif line.startswith("Env:") and not info.proton_env:
                    info.proton_env = _clean_value(line.split(":", 1)[1])
                elif line.startswith("CPU:") and not info.cpu:
                    info.cpu = _clean_value(line.split(":", 1)[1])
                elif line.startswith("RAM:") and not info.ram:
                    info.ram = _clean_value(line.split(":", 1)[1])
            elif in_gpu_block:
                if line.startswith("GPU:") and not info.gpu:
                    info.gpu = _clean_value(line.split(":", 1)[1])
                elif line.startswith("Driver:") and not info.driver:
                    info.driver = _clean_value(line.split(":", 1)[1])
                elif line.startswith("D3D11:") and not info.d3d11:
                    info.d3d11 = _clean_value(line.split(":", 1)[1])
            elif in_mod_block:
                if line.startswith("Proxy Chain DXGI:") and not info.proxy_chain_dxgi:
                    info.proxy_chain_dxgi = _clean_value(line.split(":", 1)[1])
                elif line.startswith("Proxy Chain D3D11:") and not info.proxy_chain_d3d11:
                    info.proxy_chain_d3d11 = _clean_value(line.split(":", 1)[1])
                elif line.startswith("HUD Compat Mode:") and not info.hud_compat_mode:
                    info.hud_compat_mode = _clean_value(line.split(":", 1)[1])
                elif line.startswith("Local NVAPI:") and not info.local_nvapi:
                    info.local_nvapi = _clean_value(line.split(":", 1)[1])
                elif line.startswith("Overlays & Injectors:") and not info.overlays_injectors:
                    info.overlays_injectors = _clean_value(line.split(":", 1)[1])
                elif line.startswith("Linux Layers:") and not info.linux_layers:
                    info.linux_layers = _clean_value(line.split(":", 1)[1])

    if not info.has_env_data() and not info.has_crash_data() and not info.has_mod_ecosystem_data():
        return None
    return info


def merge_parsed_logs(logs: list[ParsedLogInfo]) -> tuple[ParsedLogInfo | None, list[str]]:
    """Merge multiple parsed logs (e.g. edpe.log + crash_*.log), preferring concrete values over Pending."""
    if not logs:
        return None, []

    merged = ParsedLogInfo()
    sources: list[str] = []

    def pick(current: str, candidate: str) -> str:
        if not candidate:
            return current
        if not current or ("Pending" in current and "Pending" not in candidate):
            return candidate
        return current

    for item in logs:
        if item.source_name and item.source_name not in sources:
            sources.append(item.source_name)
        merged.edpe_build = pick(merged.edpe_build, item.edpe_build)
        merged.process = pick(merged.process, item.process)
        merged.os_version = pick(merged.os_version, item.os_version)
        merged.runtime = pick(merged.runtime, item.runtime)
        merged.proton_env = pick(merged.proton_env, item.proton_env)
        merged.cpu = pick(merged.cpu, item.cpu)
        merged.ram = pick(merged.ram, item.ram)
        merged.gpu = pick(merged.gpu, item.gpu)
        merged.driver = pick(merged.driver, item.driver)
        merged.d3d11 = pick(merged.d3d11, item.d3d11)
        merged.proxy_chain_dxgi = pick(merged.proxy_chain_dxgi, item.proxy_chain_dxgi)
        merged.proxy_chain_d3d11 = pick(merged.proxy_chain_d3d11, item.proxy_chain_d3d11)
        merged.hud_compat_mode = pick(merged.hud_compat_mode, item.hud_compat_mode)
        merged.local_nvapi = pick(merged.local_nvapi, item.local_nvapi)
        merged.overlays_injectors = pick(merged.overlays_injectors, item.overlays_injectors)
        merged.linux_layers = pick(merged.linux_layers, item.linux_layers)
        merged.exception_code = pick(merged.exception_code, item.exception_code)
        merged.exception_address = pick(merged.exception_address, item.exception_address)
        merged.access_violation = pick(merged.access_violation, item.access_violation)
        merged.last_hresult = pick(merged.last_hresult, item.last_hresult)
        merged.upscaler_backend = pick(merged.upscaler_backend, item.upscaler_backend)
        merged.upscaler_mode = pick(merged.upscaler_mode, item.upscaler_mode)
        merged.resolution = pick(merged.resolution, item.resolution)
        merged.frame_number = pick(merged.frame_number, item.frame_number)

    if not merged.has_env_data() and not merged.has_crash_data() and not merged.has_mod_ecosystem_data():
        return None, []
    return merged, sources


def render_summary_comment(info: ParsedLogInfo, sources: list[str]) -> str:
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


def download_attachment_prefix(url: str, token: str = "") -> str:
    headers = {"User-Agent": "EDPE-Issue-Log-Parser/1.0"}
    if token and urllib.parse.urlparse(url).hostname == "github.com":
        headers["Authorization"] = f"Bearer {token}"
    req = urllib.request.Request(url, headers=headers, method="GET")
    opener = urllib.request.build_opener(_CrossHostStripAuthRedirect())
    with opener.open(req, timeout=15) as resp:
        raw = resp.read(MAX_DOWNLOAD_BYTES)
    return raw.decode("utf-8", errors="replace")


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

    existing_comment_id: int | None = None
    existing_comment_body = ""
    texts_to_scan: list[tuple[str, str]] = [("issue description", issue.get("body") or "")]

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
            try:
                content = download_attachment_prefix(url, token)
            except Exception as exc:
                print(f"Warning: failed to download attachment {name} ({url}): {exc}")
                continue
            parsed = parse_log_text(content, source_name=name)
            if parsed:
                parsed_logs.append(parsed)

    merged, sources = merge_parsed_logs(parsed_logs)
    if not merged:
        print(f"No EDPE log headers found in issue #{issue_num}.")
        return 0

    rendered = render_summary_comment(merged, sources)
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
