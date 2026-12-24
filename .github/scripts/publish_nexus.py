#!/usr/bin/env python3
"""Publish EDPE release archives to Nexus Mods via the official v3 REST API.

Implements deterministic SemVer (major.minor) routing:
- Exact (major, minor, patch) already active on Nexus -> idempotent skip (exit 0)
- Matching (major, minor) active main file exists     -> update_version (archive_existing_file=true)
- New (major, minor) line                             -> create_file (new main file)

Uses only the Python 3 standard library.
"""

from __future__ import annotations

import argparse
import base64
import dataclasses
import hashlib
import json
import os
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from xml.sax.saxutils import escape as xml_escape
from pathlib import Path
from typing import Any, Callable, Dict, Iterable, List, Optional, Sequence, Tuple


DEFAULT_API_BASE = "https://api.nexusmods.com/v3"
DEFAULT_USER_AGENT = "EDPE-Release/1.0"
MAX_DESCRIPTION_LENGTH = 255
MAX_NAME_LENGTH = 50
MAX_CHANGELOG_LENGTH = 65535
MAX_SINGLE_PART_UPLOAD_BYTES = 100 * 1024 * 1024  # 100 MiB OpenAPI single-part limit

_SEMVER_RE = re.compile(r"^v?(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)$")
_NEXUS_NAME_RE = re.compile(r"^[a-zA-Z0-9 _'().-]+$")
_ACTIVE_CATEGORIES = frozenset({"main", "update", "optional", "miscellaneous"})


@dataclasses.dataclass(frozen=True, order=True)
class SemVer:
    major: int
    minor: int
    patch: int

    @property
    def line(self) -> Tuple[int, int]:
        return (self.major, self.minor)

    def __str__(self) -> str:
        return f"{self.major}.{self.minor}.{self.patch}"


@dataclasses.dataclass(frozen=True)
class RemoteFileVersion:
    file_id: str
    version: str
    category: str
    version_id: str = ""
    name: str = ""


@dataclasses.dataclass(frozen=True)
class PublishDecision:
    kind: str  # "skip" | "update_version" | "create_file"
    file_id: str = ""
    version_id: str = ""
    previous_version: str = ""
    reason: str = ""


@dataclasses.dataclass(frozen=True)
class HttpResponse:
    status: int
    headers: Dict[str, str]
    body: bytes

    def json(self) -> Any:
        if not self.body:
            return {}
        return json.loads(self.body.decode("utf-8"))

    def text(self) -> str:
        return self.body.decode("utf-8", errors="replace")


TransportFn = Callable[
    [str, str, Dict[str, str], Optional[bytes], float],
    HttpResponse,
]


class NexusApiError(RuntimeError):
    """Raised on non-2xx Nexus Mods API responses (with secrets redacted)."""

    def __init__(self, message: str, status: Optional[int] = None) -> None:
        super().__init__(message)
        self.status = status


def _sanitize_url_for_log(url: str) -> str:
    """Strip query parameters and fragments so presigned signatures are never logged."""
    parsed = urllib.parse.urlsplit(url)
    return urllib.parse.urlunsplit((parsed.scheme, parsed.netloc, parsed.path, "", ""))


def redact_secrets(text: str, secret_values: Sequence[str] = ()) -> str:
    """Mask raw secret values and sensitive auth headers in log/error strings."""
    result = text
    for secret in secret_values:
        if secret:
            result = result.replace(secret, "[REDACTED]")
    result = re.sub(
        r"(?i)(apikey|authorization)\s*[:=]\s*(?:(?:bearer|basic|token|bot)\s+)?[^\s,;\"'\}]+",
        r"\1: [REDACTED]",
        result,
    )
    return result


def parse_semver(version_str: str) -> SemVer:
    """Parse a strict stable SemVer string (`v?MAJOR.MINOR.PATCH`).

    Rejects pre-release suffixes (`-rc`, `-beta`, `-alpha`), build metadata,
    and malformed version strings.
    """
    if not isinstance(version_str, str):
        raise ValueError(f"Version must be a string, got {type(version_str).__name__}")
    cleaned = version_str.strip()
    match = _SEMVER_RE.match(cleaned)
    if not match:
        raise ValueError(
            f"Unsupported or pre-release version {version_str!r}; "
            "expected strict stable SemVer (v?MAJOR.MINOR.PATCH)"
        )
    return SemVer(
        major=int(match.group(1)),
        minor=int(match.group(2)),
        patch=int(match.group(3)),
    )


def try_parse_semver(version_str: str) -> Optional[SemVer]:
    try:
        return parse_semver(version_str)
    except ValueError:
        return None


def _coerce_remote_version(item: Any) -> RemoteFileVersion:
    if isinstance(item, RemoteFileVersion):
        return item
    if isinstance(item, dict):
        return RemoteFileVersion(
            file_id=str(item.get("file_id") or item.get("id") or ""),
            version=str(item.get("version") or ""),
            category=str(item.get("category") or item.get("file_category") or ""),
            version_id=str(item.get("version_id") or ""),
            name=str(item.get("name") or ""),
        )
    raise TypeError(f"Unsupported remote file entry type: {type(item).__name__}")


def decide_publish_action(
    target_version: SemVer,
    remote_files: Iterable[Any],
) -> PublishDecision:
    """Choose skip / update_version / create_file deterministically."""
    entries = [_coerce_remote_version(item) for item in remote_files]

    # 1. Idempotency: exact (major, minor, patch) match among active files -> skip
    for entry in entries:
        cat = entry.category.strip().lower()
        if cat not in _ACTIVE_CATEGORIES:
            continue
        parsed = try_parse_semver(entry.version)
        if parsed is not None and parsed == target_version:
            return PublishDecision(
                kind="skip",
                file_id=entry.file_id,
                version_id=entry.version_id,
                previous_version=str(parsed),
                reason=f"Version {target_version} is already active on Nexus Mods (file_id={entry.file_id})",
            )

    # 2. Same (major, minor) line among active 'main' files -> update highest version
    main_candidates: List[Tuple[SemVer, str, RemoteFileVersion]] = []
    for entry in entries:
        if entry.category.strip().lower() != "main":
            continue
        if not entry.file_id:
            continue
        parsed = try_parse_semver(entry.version)
        if parsed is not None and parsed.line == target_version.line:
            main_candidates.append((parsed, entry.file_id, entry))

    if main_candidates:
        main_candidates.sort(key=lambda t: (t[0], t[1]))
        best_ver, best_file_id, _ = main_candidates[-1]
        return PublishDecision(
            kind="update_version",
            file_id=best_file_id,
            previous_version=str(best_ver),
            reason=(
                f"Found active main file {best_file_id} on {target_version.major}.{target_version.minor}.x "
                f"line (latest {best_ver}); updating to {target_version}"
            ),
        )

    # 3. New (major, minor) line -> create separate main file
    return PublishDecision(
        kind="create_file",
        reason=(
            f"No active main file found for {target_version.major}.{target_version.minor}.x line; "
            f"creating new main file for {target_version}"
        ),
    )


def default_description(version: SemVer) -> str:
    return (
        f"EDPE v{version} - DirectX 11 temporal upscaling and frame generation proxy "
        "for Elite Dangerous: Odyssey. Extract into the folder containing EliteDangerous64.exe."
    )


def default_display_name(version: SemVer) -> str:
    return f"EDPE(v{version})"


def validate_metadata(
    *,
    mod_id: str,
    display_name: str,
    description: str,
    archive_path: Path,
) -> None:
    if not mod_id or not mod_id.strip().isdigit():
        raise ValueError("Nexus v3 mod_id must be a non-empty numeric string")
    if not display_name or len(display_name) > MAX_NAME_LENGTH:
        raise ValueError(
            f"display_name must be 1..{MAX_NAME_LENGTH} characters, got {len(display_name)}"
        )
    if not _NEXUS_NAME_RE.match(display_name):
        raise ValueError(
            f"display_name {display_name!r} contains characters disallowed by Nexus Mods v3 API"
        )
    if len(description) > MAX_DESCRIPTION_LENGTH:
        raise ValueError(
            f"description is {len(description)} characters; maximum allowed is {MAX_DESCRIPTION_LENGTH}"
        )
    if not archive_path.is_file():
        raise FileNotFoundError(f"Archive file not found: {archive_path}")
    size_bytes = archive_path.stat().st_size
    if size_bytes == 0:
        raise ValueError(f"Archive file is empty: {archive_path}")


def compute_md5(path: Path) -> Tuple[str, str]:
    """Return (hex_md5, base64_md5) for a file."""
    h = hashlib.md5()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest(), base64.b64encode(h.digest()).decode("ascii")


def urllib_transport(
    method: str,
    url: str,
    headers: Dict[str, str],
    body: Optional[bytes],
    timeout: float,
) -> HttpResponse:
    req = urllib.request.Request(url=url, data=body, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            resp_headers = {k.lower(): v for k, v in resp.headers.items()}
            return HttpResponse(status=resp.status, headers=resp_headers, body=resp.read())
    except urllib.error.HTTPError as exc:
        resp_headers = {k.lower(): v for k, v in exc.headers.items()} if exc.headers else {}
        err_body = exc.read() if exc.fp is not None else b""
        return HttpResponse(status=exc.code, headers=resp_headers, body=err_body)


class NexusV3Client:
    """Stdlib-only client for the official Nexus Mods v3 REST API."""

    def __init__(
        self,
        api_key: str,
        *,
        api_base: str = DEFAULT_API_BASE,
        user_agent: str = DEFAULT_USER_AGENT,
        timeout: float = 30.0,
        upload_timeout: float = 300.0,
        max_attempts: int = 3,
        backoff_base: float = 1.0,
        poll_interval: float = 2.0,
        max_poll_attempts: int = 60,
        single_part_limit: int = MAX_SINGLE_PART_UPLOAD_BYTES,
        transport: TransportFn = urllib_transport,
        sleep_fn: Callable[[float], None] = time.sleep,
    ) -> None:
        if not api_key or not api_key.strip():
            raise ValueError("NEXUSMODS_API_KEY must be non-empty")
        self._api_key = api_key.strip()
        self._api_base = api_base.rstrip("/")
        self._user_agent = user_agent
        self._timeout = timeout
        self._upload_timeout = upload_timeout
        self._max_attempts = max(1, max_attempts)
        self._backoff_base = backoff_base
        self._poll_interval = poll_interval
        self._max_poll_attempts = max(1, max_poll_attempts)
        self._single_part_limit = single_part_limit
        self._transport = transport
        self._sleep = sleep_fn

    def _redact(self, message: str) -> str:
        return redact_secrets(message, (self._api_key,))

    def _retry_delay(self, attempt: int, response: Optional[HttpResponse]) -> float:
        if response is not None and response.status == 429:
            retry_after = response.headers.get("retry-after", "").strip()
            if retry_after:
                try:
                    return max(0.0, min(float(retry_after), 60.0))
                except ValueError:
                    pass
        return self._backoff_base * (2 ** (attempt - 1))

    def _request(
        self,
        method: str,
        url: str,
        *,
        headers: Dict[str, str],
        body: Optional[bytes] = None,
        timeout: Optional[float] = None,
    ) -> HttpResponse:
        effective_timeout = self._timeout if timeout is None else timeout
        safe_url = _sanitize_url_for_log(url)
        last_error: Optional[Exception] = None

        for attempt in range(1, self._max_attempts + 1):
            try:
                resp = self._transport(method, url, headers, body, effective_timeout)
            except (urllib.error.URLError, TimeoutError, OSError) as exc:
                last_error = exc
                if attempt < self._max_attempts:
                    self._sleep(self._retry_delay(attempt, None))
                    continue
                raise NexusApiError(
                    self._redact(f"Network error during {method} {safe_url}: {exc}")
                ) from None

            if 200 <= resp.status < 300:
                return resp

            retryable = resp.status == 429 or 500 <= resp.status < 600
            if retryable and attempt < self._max_attempts:
                self._sleep(self._retry_delay(attempt, resp))
                continue

            snippet = self._redact(resp.text().strip()[:500])
            raise NexusApiError(
                self._redact(f"HTTP {resp.status} for {method} {safe_url}: {snippet}"),
                status=resp.status,
            )

        raise NexusApiError(
            self._redact(f"Request failed after {self._max_attempts} attempts: {last_error}")
        )

    def _api_json(
        self,
        method: str,
        path: str,
        payload: Optional[Dict[str, Any]] = None,
    ) -> Dict[str, Any]:
        url = f"{self._api_base}{path}"
        headers = {
            "apikey": self._api_key,
            "User-Agent": self._user_agent,
            "Accept": "application/json",
        }
        body: Optional[bytes] = None
        if payload is not None:
            headers["Content-Type"] = "application/json"
            body = json.dumps(payload).encode("utf-8")

        resp = self._request(method, url, headers=headers, body=body, timeout=self._timeout)
        return resp.json()

    def list_mod_file_versions(self, mod_id: str) -> List[RemoteFileVersion]:
        """Fetch all versions of active mod files via GET /mods/{id}/files + GET /mod-files/{id}/versions."""
        files_resp = self._api_json("GET", f"/mods/{mod_id}/files")
        mod_files = files_resp.get("data", {}).get("mod_files", [])
        versions: List[RemoteFileVersion] = []

        for mf in mod_files:
            file_id = str(mf.get("id") or "")
            if not file_id:
                continue
            if not mf.get("is_active", True):
                continue
            ver_resp = self._api_json("GET", f"/mod-files/{file_id}/versions")
            for v in ver_resp.get("data", {}).get("versions", []):
                versions.append(
                    RemoteFileVersion(
                        file_id=file_id,
                        version_id=str(v.get("id") or ""),
                        version=str(v.get("version") or ""),
                        category=str(v.get("category") or ""),
                        name=str(v.get("name") or mf.get("name") or ""),
                    )
                )
        return versions

    def upload_archive(self, archive_path: Path) -> str:
        """Upload archive via single-part (<=100 MiB) or multipart (>100 MiB) v3 flow."""
        size_bytes = archive_path.stat().st_size
        if size_bytes <= self._single_part_limit:
            upload_id = self._upload_single_part(archive_path, size_bytes)
        else:
            upload_id = self._upload_multipart(archive_path, size_bytes)

        self._api_json("POST", f"/uploads/{upload_id}/finalise")
        self._poll_upload_available(upload_id)
        return upload_id

    def _upload_single_part(self, archive_path: Path, size_bytes: int) -> str:
        md5_hex, md5_b64 = compute_md5(archive_path)

        create_resp = self._api_json(
            "POST",
            "/uploads",
            payload={
                "size_bytes": size_bytes,
                "filename": archive_path.name,
                "md5": md5_hex,
            },
        )
        data = create_resp.get("data", {})
        upload_id = str(data.get("id") or "")
        presigned_url = str(data.get("presigned_url") or "")
        if not upload_id or not presigned_url:
            raise NexusApiError("POST /uploads response missing data.id or data.presigned_url")

        file_bytes = archive_path.read_bytes()
        put_headers = {
            "Content-Type": "application/octet-stream",
            "Content-Length": str(size_bytes),
            "Content-Disposition": f'attachment; filename="{archive_path.name}"',
            "Content-MD5": md5_b64,
            "User-Agent": self._user_agent,
        }
        self._request(
            "PUT",
            presigned_url,
            headers=put_headers,
            body=file_bytes,
            timeout=self._upload_timeout,
        )
        return upload_id

    @staticmethod
    def _build_complete_multipart_xml(parts: Sequence[Tuple[int, str]]) -> bytes:
        lines = ["<CompleteMultipartUpload>"]
        for part_num, etag in parts:
            lines.append("  <Part>")
            lines.append(f"    <PartNumber>{part_num}</PartNumber>")
            lines.append(f"    <ETag>{xml_escape(etag)}</ETag>")
            lines.append("  </Part>")
        lines.append("</CompleteMultipartUpload>")
        return "\n".join(lines).encode("utf-8")

    def _upload_multipart(self, archive_path: Path, size_bytes: int) -> str:
        create_resp = self._api_json(
            "POST",
            "/uploads/multipart",
            payload={
                "size_bytes": size_bytes,
                "filename": archive_path.name,
            },
        )
        data = create_resp.get("data", {})
        upload_id = str(data.get("id") or "")
        part_size = int(data.get("part_size_bytes") or 0)
        part_urls = data.get("part_presigned_urls") or []
        complete_url = str(data.get("complete_presigned_url") or "")
        if not upload_id or part_size <= 0 or not isinstance(part_urls, list) or not part_urls or not complete_url:
            raise NexusApiError(
                "POST /uploads/multipart response missing id, part_size_bytes, part_presigned_urls, or complete_presigned_url"
            )

        uploaded_parts: List[Tuple[int, str]] = []
        total_parts = len(part_urls)
        with archive_path.open("rb") as f:
            for part_number, part_url in enumerate(part_urls, start=1):
                chunk = f.read(part_size)
                if not chunk:
                    raise NexusApiError(
                        f"Unexpected EOF reading part {part_number}/{total_parts} of {archive_path.name}"
                    )
                print(f"[nexus] Uploading multipart chunk {part_number}/{total_parts} ({len(chunk)} bytes)")
                resp = self._request(
                    "PUT",
                    str(part_url),
                    headers={
                        "Content-Type": "application/octet-stream",
                        "Content-Length": str(len(chunk)),
                        "User-Agent": self._user_agent,
                    },
                    body=chunk,
                    timeout=self._upload_timeout,
                )
                etag = resp.headers.get("etag", "").strip().strip('"')
                if not etag:
                    raise NexusApiError(
                        f"No ETag header returned for multipart upload part {part_number}/{total_parts}"
                    )
                uploaded_parts.append((part_number, etag))

            if f.read(1):
                raise NexusApiError(
                    f"Archive {archive_path.name} has unread trailing bytes after {total_parts} parts"
                )

        complete_xml = self._build_complete_multipart_xml(uploaded_parts)
        self._request(
            "POST",
            complete_url,
            headers={
                "Content-Type": "application/xml",
                "Content-Length": str(len(complete_xml)),
                "User-Agent": self._user_agent,
            },
            body=complete_xml,
            timeout=self._upload_timeout,
        )
        return upload_id

    def _poll_upload_available(self, upload_id: str) -> None:
        for attempt in range(self._max_poll_attempts):
            state_resp = self._api_json("GET", f"/uploads/{upload_id}")
            state = str(state_resp.get("data", {}).get("state") or "")
            if state == "available":
                return
            if attempt + 1 < self._max_poll_attempts:
                delay = min(self._poll_interval * (1.5 ** attempt), 30.0)
                self._sleep(delay)
        raise NexusApiError(
            f"Upload {upload_id} did not become available after {self._max_poll_attempts} poll attempts"
        )

    def create_mod_file_version(
        self,
        *,
        file_id: str,
        upload_id: str,
        name: str,
        version: str,
        description: str,
    ) -> Tuple[str, str]:
        resp = self._api_json(
            "POST",
            f"/mod-files/{file_id}/versions",
            payload={
                "upload_id": upload_id,
                "name": name,
                "version": version,
                "description": description,
                "file_category": "main",
                "archive_existing_file": True,
                "primary_mod_manager_download": True,
                "allow_mod_manager_download": False,
                "update_mod_version": True,
            },
        )
        data = resp.get("data", {})
        out_file_id = str(data.get("file", {}).get("id") or file_id)
        out_version_id = str(data.get("version", {}).get("id") or "")
        return out_file_id, out_version_id

    def create_mod_file(
        self,
        *,
        mod_id: str,
        upload_id: str,
        name: str,
        version: str,
        description: str,
    ) -> Tuple[str, str]:
        resp = self._api_json(
            "POST",
            "/mod-files",
            payload={
                "upload_id": upload_id,
                "mod_id": mod_id,
                "name": name,
                "version": version,
                "description": description,
                "file_category": "main",
                "primary_mod_manager_download": True,
                "allow_mod_manager_download": False,
                "update_mod_version": True,
            },
        )
        data = resp.get("data", {})
        out_file_id = str(data.get("id") or "")
        return out_file_id, ""

    def add_changelog(self, *, mod_id: str, version: str, changelog: str) -> None:
        trimmed = changelog.strip()
        if not trimmed:
            return
        if len(trimmed) > MAX_CHANGELOG_LENGTH:
            trimmed = trimmed[: MAX_CHANGELOG_LENGTH - 3] + "..."
        self._api_json(
            "POST",
            f"/mods/{mod_id}/changelogs",
            payload={
                "version": version,
                "changelog": trimmed,
            },
        )


def write_github_outputs(output_path: Path, values: Dict[str, str]) -> None:
    output_path.parent.mkdir(parents=True, exist_ok=True)
    with output_path.open("a", encoding="utf-8", newline="\n") as f:
        for key, val in values.items():
            f.write(f"{key}={val}\n")


def write_step_summary(
    summary_path: Path,
    *,
    version: SemVer,
    decision: PublishDecision,
    file_id: str,
    version_id: str,
    published: bool,
    dry_run: bool,
) -> None:
    summary_path.parent.mkdir(parents=True, exist_ok=True)
    mode_label = "DRY RUN" if dry_run else ("PUBLISHED" if published else "SKIPPED")
    lines = [
        "### Nexus Mods Publish Summary",
        "",
        f"- **Version:** `{version}`",
        f"- **Mode:** `{mode_label}`",
        f"- **Action:** `{decision.kind}`",
        f"- **Reason:** {decision.reason}",
    ]
    if file_id:
        lines.append(f"- **File ID:** `{file_id}`")
    if version_id:
        lines.append(f"- **Version ID:** `{version_id}`")
    lines.append("")
    with summary_path.open("a", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))


def publish_to_nexus(
    *,
    client: NexusV3Client,
    mod_id: str,
    version_str: str,
    archive_path: Path,
    display_name: Optional[str] = None,
    description: Optional[str] = None,
    changelog: str = "",
    dry_run: bool = False,
    github_output: Optional[Path] = None,
    step_summary: Optional[Path] = None,
) -> Dict[str, Any]:
    """Run full SemVer-routed Nexus Mods publish flow."""
    target_version = parse_semver(version_str)
    resolved_name = (display_name or default_display_name(target_version)).strip()
    resolved_desc = (description if description is not None else default_description(target_version)).strip()

    validate_metadata(
        mod_id=mod_id,
        display_name=resolved_name,
        description=resolved_desc,
        archive_path=archive_path,
    )

    remote_versions = client.list_mod_file_versions(mod_id)
    decision = decide_publish_action(target_version, remote_versions)

    file_id = decision.file_id
    version_id = decision.version_id
    published = False

    if decision.kind == "skip":
        print(f"[nexus] SKIP: {decision.reason}")
    elif dry_run:
        print(f"[nexus] DRY RUN: would execute {decision.kind} ({decision.reason})")
    else:
        upload_id = client.upload_archive(archive_path)
        if decision.kind == "update_version":
            file_id, version_id = client.create_mod_file_version(
                file_id=decision.file_id,
                upload_id=upload_id,
                name=resolved_name,
                version=str(target_version),
                description=resolved_desc,
            )
            print(
                f"[nexus] Updated file_id={file_id} to version {target_version} "
                f"(version_id={version_id})"
            )
        elif decision.kind == "create_file":
            file_id, version_id = client.create_mod_file(
                mod_id=mod_id,
                upload_id=upload_id,
                name=resolved_name,
                version=str(target_version),
                description=resolved_desc,
            )
            print(f"[nexus] Created new main file_id={file_id} for version {target_version}")
        else:
            raise RuntimeError(f"Unexpected decision kind: {decision.kind!r}")

        if changelog.strip():
            client.add_changelog(
                mod_id=mod_id,
                version=str(target_version),
                changelog=changelog,
            )
            print(f"[nexus] Added changelog for version {target_version}")
        published = True

    if github_output is not None:
        write_github_outputs(
            github_output,
            {
                "action": decision.kind,
                "file_id": file_id,
                "version_id": version_id,
                "published": "true" if published else "false",
                "version": str(target_version),
            },
        )

    if step_summary is not None:
        write_step_summary(
            step_summary,
            version=target_version,
            decision=decision,
            file_id=file_id,
            version_id=version_id,
            published=published,
            dry_run=dry_run,
        )

    return {
        "action": decision.kind,
        "file_id": file_id,
        "version_id": version_id,
        "published": published,
        "version": str(target_version),
        "reason": decision.reason,
    }


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Publish EDPE archive to Nexus Mods via v3 REST API with major.minor routing."
    )
    parser.add_argument("--mod-id", required=True, help="Nexus Mods v3 numeric mod ID")
    parser.add_argument("--version", required=True, help="Release SemVer tag or version (e.g. v0.9.2)")
    parser.add_argument("--archive", required=True, type=Path, help="Path to Nexus zip archive")
    parser.add_argument("--display-name", default=None, help="Optional display name (<=50 chars)")
    parser.add_argument("--description", default=None, help="Optional file description (<=255 chars)")
    parser.add_argument("--changelog-file", type=Path, default=None, help="Path to plain-text changelog")
    parser.add_argument(
        "--api-key",
        default=None,
        help="Nexus Mods API key (defaults to NEXUSMODS_API_KEY env var)",
    )
    parser.add_argument(
        "--api-base",
        default=os.environ.get("NEXUSMODS_API_BASE", DEFAULT_API_BASE),
        help="Override Nexus Mods API v3 base URL",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Inspect remote files and validate inputs without uploading or mutating Nexus Mods",
    )
    parser.add_argument(
        "--github-output",
        type=Path,
        default=Path(os.environ["GITHUB_OUTPUT"]) if os.environ.get("GITHUB_OUTPUT") else None,
        help="Path to $GITHUB_OUTPUT",
    )
    parser.add_argument(
        "--step-summary",
        type=Path,
        default=Path(os.environ["GITHUB_STEP_SUMMARY"]) if os.environ.get("GITHUB_STEP_SUMMARY") else None,
        help="Path to $GITHUB_STEP_SUMMARY",
    )
    return parser


def main(argv: Optional[List[str]] = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    api_key = (args.api_key or os.environ.get("NEXUSMODS_API_KEY", "")).strip()
    changelog = ""

    try:
        if args.changelog_file is not None:
            if not args.changelog_file.is_file():
                raise FileNotFoundError(f"Changelog file not found: {args.changelog_file}")
            changelog = args.changelog_file.read_text(encoding="utf-8").strip()

        client = NexusV3Client(api_key=api_key, api_base=args.api_base)
        publish_to_nexus(
            client=client,
            mod_id=args.mod_id.strip(),
            version_str=args.version,
            archive_path=args.archive,
            display_name=args.display_name,
            description=args.description,
            changelog=changelog,
            dry_run=args.dry_run,
            github_output=args.github_output,
            step_summary=args.step_summary,
        )
    except Exception as exc:
        safe_msg = redact_secrets(str(exc), (api_key,))
        print(f"ERROR: {safe_msg}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
