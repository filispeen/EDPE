#!/usr/bin/env python3
"""Post and update live Discord build-progress embeds for EDPE Isolated Test Builds."""

from __future__ import annotations

import json
import os
import re
import subprocess
import sys
import urllib.error
import urllib.request
from typing import Any

DISCORD_API_BASE = "https://discord.com/api/v10"
USER_AGENT = "EDPE-TestBuild-Notifier/2.0"

COLOR_IN_PROGRESS = 0xF1C40F
COLOR_SUCCESS = 0x3498DB
COLOR_FAILURE = 0xE74C3C
COLOR_CANCELLED = 0x95A5A6


def write_github_outputs(values: dict[str, str]) -> None:
    output_path = os.environ.get("GITHUB_OUTPUT", "").strip()
    if not output_path:
        for k, v in values.items():
            print(f"[output] {k}={v}")
        return
    with open(output_path, "a", encoding="utf-8") as f:
        for k, v in values.items():
            f.write(f"{k}={v}\n")


def run_git(args: list[str]) -> tuple[int, str]:
    try:
        proc = subprocess.run(
            ["git", *args],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=False,
        )
        return proc.returncode, proc.stdout
    except OSError:
        return 1, ""


def discord_request(
    url: str,
    token: str,
    method: str,
    payload: dict[str, Any] | None = None,
) -> tuple[int, Any]:
    headers = {
        "Authorization": f"Bot {token}",
        "User-Agent": USER_AGENT,
    }
    data = None
    if payload is not None:
        data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        headers["Content-Type"] = "application/json; charset=utf-8"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=20) as resp:
            raw = resp.read().decode("utf-8", errors="replace")
            return resp.status, json.loads(raw) if raw else None
    except urllib.error.HTTPError as exc:
        body = exc.read().decode("utf-8", errors="replace")
        raise RuntimeError(f"Discord API {method} {url} failed with HTTP {exc.code}: {body}") from exc


def parse_bool(value: str | None) -> bool:
    return (value or "").strip().lower() == "true"


def progress_bar(percent: int, width: int = 10) -> str:
    clamped = max(0, min(100, percent))
    filled = round(width * clamped / 100)
    return f"`[{'█' * filled}{'░' * (width - filled)}]` **{clamped}%**"


def outcome_icon(outcome: str) -> str:
    norm = (outcome or "").strip().lower()
    if norm == "success":
        return "✅"
    if norm == "failure":
        return "❌"
    if norm == "cancelled":
        return "🚫"
    if norm == "skipped":
        return "⏭️"
    return "⚪"


def common_context_fields(env: dict[str, str], run_url: str) -> list[dict[str, Any]]:
    server_url = env.get("SERVER_URL", "https://github.com").rstrip("/")
    repo = env.get("REPO", "")
    branch_name = env.get("BRANCH_NAME", "").strip()
    primary_issue = env.get("PRIMARY_ISSUE", "").strip()
    short_sha = env.get("SHORT_SHA", "").strip()
    run_number = env.get("RUN_NUMBER", "").strip()

    fields: list[dict[str, Any]] = []
    if primary_issue:
        issue_url = f"{server_url}/{repo}/issues/{primary_issue}"
        fields.append({"name": "Issue", "value": f"[#{primary_issue}]({issue_url})", "inline": True})
    elif branch_name:
        branch_url = f"{server_url}/{repo}/tree/{branch_name}"
        fields.append({"name": "Branch", "value": f"[`{branch_name}`]({branch_url})", "inline": True})

    if short_sha:
        commit_url = f"{server_url}/{repo}/commit/{short_sha}"
        fields.append({"name": "Commit", "value": f"[`{short_sha}`]({commit_url})", "inline": True})

    run_label = f"Run #{run_number}" if run_number else "Workflow Run"
    fields.append({"name": "Workflow", "value": f"[{run_label}]({run_url})", "inline": True})
    return fields


def build_progress_payload(phase: str, env: dict[str, str]) -> dict[str, Any]:
    edpe_version = env.get("EDPE_VERSION", "dev").strip()
    server_url = env.get("SERVER_URL", "https://github.com").rstrip("/")
    repo = env.get("REPO", "")
    run_id = env.get("RUN_ID", "")
    run_url = f"{server_url}/{repo}/actions/runs/{run_id}"
    has_artifact = parse_bool(env.get("HAS_ARTIFACT"))
    archive_name = env.get("ARCHIVE_NAME", "").strip()

    stage1_label = "Download staged binaries from CI" if has_artifact else "Build EDPE (Release)"
    stage2_label = f"Prepare test build package (`{archive_name}`)" if archive_name and phase == "after_package" else "Prepare test build package"
    stage3_label = "Upload artifact & publish release"

    if phase == "start":
        pct = 10
        lines = [
            progress_bar(pct),
            "",
            f"🔄 **{stage1_label}**",
            f"⏳ {stage2_label}",
            f"⏳ {stage3_label}",
        ]
    elif phase == "after_build":
        pct = 50
        lines = [
            progress_bar(pct),
            "",
            f"✅ {stage1_label}",
            f"🔄 **{stage2_label}**",
            f"⏳ {stage3_label}",
        ]
    else:
        pct = 80
        lines = [
            progress_bar(pct),
            "",
            f"✅ {stage1_label}",
            f"✅ {stage2_label}",
            f"🔄 **{stage3_label}**",
        ]

    return {
        "embeds": [
            {
                "title": f"EDPE {edpe_version}: Building...",
                "url": run_url,
                "description": "\n".join(lines),
                "color": COLOR_IN_PROGRESS,
                "fields": common_context_fields(env, run_url),
                "footer": {"text": "EDPE Isolated Test Build • In Progress"},
            }
        ]
    }


def collect_commits_and_diff_stats(env: dict[str, str]) -> tuple[str, int, int, int]:
    server_url = env.get("SERVER_URL", "https://github.com").rstrip("/")
    repo = env.get("REPO", "")
    prev_sha = env.get("PREV_SHA", "").strip()
    base_tag = env.get("BASE_TAG", "").strip()

    commit_base = ""
    if prev_sha:
        rc1, _ = run_git(["rev-parse", "--verify", f"{prev_sha}^{{commit}}"])
        if rc1 == 0:
            rc2, _ = run_git(["merge-base", "--is-ancestor", prev_sha, "HEAD"])
            if rc2 == 0:
                commit_base = prev_sha

    if not commit_base and base_tag and base_tag != "v0.0.0":
        rc, _ = run_git(["rev-parse", "--verify", f"{base_tag}^{{commit}}"])
        if rc == 0:
            commit_base = base_tag

    raw_commits: list[str] = []
    if commit_base:
        _, out = run_git(["log", f"{commit_base}..HEAD", "--no-merges", "--pretty=format:%h%x09%s"])
        raw_commits = [line for line in out.splitlines() if line.strip()]
        if not raw_commits:
            _, out = run_git(["log", f"{commit_base}..HEAD", "--pretty=format:%h%x09%s"])
            raw_commits = [line for line in out.splitlines() if line.strip()]
    if not raw_commits:
        _, out = run_git(["log", "-1", "--pretty=format:%h%x09%s"])
        raw_commits = [line for line in out.splitlines() if line.strip()]

    def fmt_commit(line: str) -> str:
        parts = line.split("\t", 1)
        sha = parts[0].strip()
        msg = parts[1].strip() if len(parts) > 1 else ""
        url = f"{server_url}/{repo}/commit/{sha}"
        return f"**[[{sha}](<{url}>)]:** {msg}"

    commit_lines: list[str] = []
    if len(raw_commits) <= 5:
        commit_lines = [fmt_commit(c) for c in raw_commits]
    else:
        commit_lines = [fmt_commit(c) for c in raw_commits[:4]]
        omitted = len(raw_commits) - 5
        word = "commit" if omitted == 1 else "commits"
        commit_lines.append(f"*... {omitted} more {word} in between ...*")
        commit_lines.append(fmt_commit(raw_commits[-1]))

    description = "\n".join(commit_lines)
    if len(description) > 3500:
        description = description[:3500] + "\n..."

    diff_base = commit_base
    if not diff_base:
        rc, out = run_git(["rev-parse", "HEAD^"])
        if rc == 0 and out.strip():
            diff_base = out.strip()

    files_changed = 0
    lines_added = 0
    lines_removed = 0
    if diff_base:
        _, out = run_git(["diff", "--numstat", diff_base, "HEAD"])
        numstat_lines = [line for line in out.splitlines() if line.strip()]
        files_changed = len(numstat_lines)
        for line in numstat_lines:
            cols = line.split("\t")
            if len(cols) >= 2:
                if cols[0].isdigit():
                    lines_added += int(cols[0])
                if cols[1].isdigit():
                    lines_removed += int(cols[1])

    return description, files_changed, lines_added, lines_removed


def build_success_payload(env: dict[str, str]) -> dict[str, Any]:
    edpe_version = env.get("EDPE_VERSION", "dev").strip()
    server_url = env.get("SERVER_URL", "https://github.com").rstrip("/")
    repo = env.get("REPO", "")
    run_id = env.get("RUN_ID", "")
    branch_name = env.get("BRANCH_NAME", "").strip()
    primary_issue = env.get("PRIMARY_ISSUE", "").strip()
    archive_name = env.get("ARCHIVE_NAME", "").strip()
    archive_sha256 = env.get("ARCHIVE_SHA256", "").strip()
    release_url = env.get("RELEASE_URL", "").strip()
    asset_url = env.get("ASSET_URL", "").strip()
    artifact_url = env.get("ARTIFACT_URL", "").strip() or f"{server_url}/{repo}/actions/runs/{run_id}"

    description, files_changed, lines_added, lines_removed = collect_commits_and_diff_stats(env)
    download_value = f"[Direct Download]({asset_url}) | [Artifact]({artifact_url})"

    fields: list[dict[str, Any]] = [
        {"name": "Archive", "value": f"`{archive_name}`", "inline": True},
        {"name": "Download", "value": download_value, "inline": True},
    ]
    if primary_issue:
        issue_url = f"{server_url}/{repo}/issues/{primary_issue}"
        fields.append({"name": "Issue", "value": f"[#{primary_issue}]({issue_url})", "inline": True})
    else:
        branch_url = f"{server_url}/{repo}/tree/{branch_name}"
        fields.append({"name": "Branch", "value": f"[`{branch_name}`]({branch_url})", "inline": True})

    file_word = "file" if files_changed == 1 else "files"
    fields.extend(
        [
            {"name": "Files Changed", "value": f"```\n{files_changed} {file_word}\n```", "inline": True},
            {"name": "Lines Added", "value": f"```diff\n+{lines_added}\n```", "inline": True},
            {"name": "Lines Removed", "value": f"```diff\n-{lines_removed}\n```", "inline": True},
            {"name": "SHA-256", "value": f"`{archive_sha256}`", "inline": False},
        ]
    )

    return {
        "content": "",
        "embeds": [
            {
                "title": f"EDPE {edpe_version} (Test Build)",
                "url": release_url,
                "description": description,
                "color": COLOR_SUCCESS,
                "fields": fields,
                "footer": {"text": "EDPE Isolated Test Build"},
            }
        ],
    }


def build_role_ping_payload(env: dict[str, str]) -> dict[str, Any] | None:
    role_id = env.get("NOTIFY_ROLE_ID", "").strip()
    if not role_id:
        return None
    clean_role_id = re.sub(r"[^\d]", "", role_id)
    if clean_role_id:
        return {
            "content": f"<@&{clean_role_id}>",
            "allowed_mentions": {"roles": [clean_role_id]},
        }
    return {"content": role_id}


def build_failure_payload(env: dict[str, str], cancelled: bool) -> dict[str, Any]:
    edpe_version = env.get("EDPE_VERSION", "dev").strip()
    server_url = env.get("SERVER_URL", "https://github.com").rstrip("/")
    repo = env.get("REPO", "")
    run_id = env.get("RUN_ID", "")
    run_url = f"{server_url}/{repo}/actions/runs/{run_id}"
    has_artifact = parse_bool(env.get("HAS_ARTIFACT"))

    stage1_label = "Download staged binaries from CI" if has_artifact else "Build EDPE (Release)"
    stage1_outcome = env.get("DOWNLOAD_OUTCOME", "") if has_artifact else env.get("BUILD_OUTCOME", "")
    package_outcome = env.get("PACKAGE_OUTCOME", "")
    upload_outcome = env.get("UPLOAD_OUTCOME", "")
    release_outcome = env.get("RELEASE_OUTCOME", "")

    lines = [
        f"{outcome_icon(stage1_outcome)} {stage1_label}",
        f"{outcome_icon(package_outcome)} Prepare test build package",
        f"{outcome_icon(upload_outcome)} Upload build artifact",
        f"{outcome_icon(release_outcome)} Publish to rolling release (`test-builds`)",
    ]

    status_label = "Build Cancelled" if cancelled else "Build Failed"
    footer_suffix = "Cancelled" if cancelled else "Failed"
    color = COLOR_CANCELLED if cancelled else COLOR_FAILURE

    fields = common_context_fields(env, run_url)
    # Replace the generic Workflow field label with Logs for quick navigation on failure
    if fields and fields[-1]["name"] == "Workflow":
        fields[-1] = {"name": "Logs", "value": f"[View Workflow Logs]({run_url})", "inline": True}

    return {
        "content": "",
        "embeds": [
            {
                "title": f"EDPE {edpe_version} — {status_label}",
                "url": run_url,
                "description": "\n".join(lines),
                "color": color,
                "fields": fields,
                "footer": {"text": f"EDPE Isolated Test Build • {footer_suffix}"},
            }
        ],
    }


def is_build_successful(env: dict[str, str]) -> tuple[bool, bool]:
    has_artifact = parse_bool(env.get("HAS_ARTIFACT"))
    stage1 = (env.get("DOWNLOAD_OUTCOME", "") if has_artifact else env.get("BUILD_OUTCOME", "")).strip().lower()
    outcomes = [
        stage1,
        env.get("PACKAGE_OUTCOME", "").strip().lower(),
        env.get("UPLOAD_OUTCOME", "").strip().lower(),
        env.get("RELEASE_OUTCOME", "").strip().lower(),
    ]
    all_ok = all(o == "success" for o in outcomes)
    any_cancelled = any(o == "cancelled" for o in outcomes)
    return all_ok, any_cancelled


def main() -> int:
    env = dict(os.environ)
    token = env.get("DISCORD_BOT_TOKEN", "").strip()
    channel_id = env.get("DISCORD_CHANNEL_ID", "").strip()
    phase = env.get("PHASE", "finish").strip().lower()
    message_id = env.get("DISCORD_MESSAGE_ID", "").strip()

    if not token or not channel_id:
        print("DISCORD_BOT_TOKEN or tbuild-ch-id not set; skipping Discord notification.")
        return 0

    try:
        if phase == "start":
            payload = build_progress_payload("start", env)
            _, resp = discord_request(
                f"{DISCORD_API_BASE}/channels/{channel_id}/messages",
                token,
                "POST",
                payload,
            )
            created_id = str((resp or {}).get("id", "")).strip()
            if created_id:
                write_github_outputs({"message_id": created_id})
                print(f"Posted initial Discord progress embed (message {created_id}).")
            return 0

        if phase in {"after_build", "after_package"}:
            if not message_id:
                print(f"No DISCORD_MESSAGE_ID available for phase '{phase}'; skipping update.")
                return 0
            payload = build_progress_payload(phase, env)
            discord_request(
                f"{DISCORD_API_BASE}/channels/{channel_id}/messages/{message_id}",
                token,
                "PATCH",
                payload,
            )
            print(f"Updated Discord progress embed for phase '{phase}' (message {message_id}).")
            return 0

        if phase == "finish":
            all_ok, any_cancelled = is_build_successful(env)
            if all_ok:
                if message_id:
                    try:
                        discord_request(
                            f"{DISCORD_API_BASE}/channels/{channel_id}/messages/{message_id}",
                            token,
                            "DELETE",
                        )
                        print(f"Deleted Discord progress embed (message {message_id}).")
                    except Exception as del_exc:
                        print(f"::warning::Failed to delete progress message {message_id}: {del_exc}")

                payload = build_success_payload(env)
                ping_payload = build_role_ping_payload(env)
                if ping_payload:
                    payload.update(ping_payload)
                discord_request(
                    f"{DISCORD_API_BASE}/channels/{channel_id}/messages",
                    token,
                    "POST",
                    payload,
                )
                print(f"Posted final Discord test build announcement to channel {channel_id}.")
                return 0

            payload = build_failure_payload(env, any_cancelled)
            if message_id:
                discord_request(
                    f"{DISCORD_API_BASE}/channels/{channel_id}/messages/{message_id}",
                    token,
                    "PATCH",
                    payload,
                )
                status_text = "cancelled" if any_cancelled else "failure"
                print(f"Replaced Discord embed with final {status_text} state (message {message_id}).")
            else:
                discord_request(
                    f"{DISCORD_API_BASE}/channels/{channel_id}/messages",
                    token,
                    "POST",
                    payload,
                )
                print(f"Posted final Discord test build failure notice to channel {channel_id}.")
            return 0

        print(f"Unknown PHASE '{phase}'; skipping.", file=sys.stderr)
        return 0
    except Exception as exc:
        print(f"::warning::Failed to update Discord notification (phase={phase}): {exc}")
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
