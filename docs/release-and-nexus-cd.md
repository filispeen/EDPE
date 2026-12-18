# EDPE Release & Nexus Mods CD Pipeline

This document describes the automated release pipeline in `.github/workflows/release.yml`, its packaging and publishing scripts in `.github/scripts/`, and the GitHub repository settings required to operate it.

## Pipeline Architecture

`.github/workflows/release.yml` is split into four isolated jobs:

1. **`package` (`windows-latest`)** — validates the `v*` tag, builds EDPE (or downloads `edpe-stage-binaries` from `CI.yml`), and runs `.github/scripts/prepare_release.py` to produce:
   - `EDPE(<tag>).zip` (`edpe.ini` patched with `Nexus=0` inside `[Update]`) + `.sha256`
   - `nexus-package/EDPE(<tag>).zip` (`edpe.ini` patched with `Nexus=1` inside `[Update]`) + `.sha256`
   - `EDPE(<tag>)-DEBUG.zip` (`dxgi.pdb`, `dxgi.map`, `README.txt`)
   - `release-body.md`, `discord-changelog.md`, `nexus-changelog.txt`, and `release-manifest.json`
   - Uploads `github-release-package` and `nexus-release-package` workflow artifacts (7-day retention for manual fallback).
2. **`github-release` (`ubuntu-latest`)** — publishes the GitHub Release via `softprops/action-gh-release@v2` when `mode != 'nexus-only'`.
3. **`publish-nexus` (`ubuntu-latest`)** — runs `.github/scripts/publish_nexus.py` for stable tags (`prerelease != 'true'`) using the official Nexus Mods v3 REST API (`https://api.nexusmods.com/v3`). Runs without `continue-on-error: true` so failures surface visibly and can be retried independently.
4. **`notify-discord` (`ubuntu-latest`)** — posts the release announcement to Discord when `mode != 'nexus-only'` and `github-release` succeeds. Includes the Nexus Mods download link only when `publish-nexus` succeeds and `dry_run != 'true'`.

## Repository Settings (Secrets & Variables)

Configure the following in **GitHub Repository Settings → Secrets and variables → Actions**:

### Secrets

| Name | Required | Purpose |
| --- | --- | --- |
| `NEXUSMODS_API_KEY` | Yes (for Nexus CD) | Personal Nexus Mods API key sent via the `apikey` header to v3 endpoints. |
| `DISCORD_BOT_TOKEN` | Optional | Discord bot token for posting release embeds. Skipped if unset. |
| `DISCORD_RELEASE_CHANNEL_ID` | Optional | Target Discord channel ID for release announcements. Skipped if unset. |
| `NOTIFY_RELEASE_ROLE` | Optional | Role ID to mention in release announcements (may also be set as a Variable). |

### Variables

| Name | Required | Example | Purpose |
| --- | --- | --- | --- |
| `NEXUSMODS_MOD_ID` | Yes (for Nexus CD) | *(v3 numeric mod ID)* | Nexus Mods v3 unique mod ID used in `/mods/{id}/files`, `/mod-files`, and `/mods/{id}/changelogs`. |
| `NEXUSMODS_WEB_MOD_ID` | Yes (for links) | `15` | Public game-scoped mod ID used to build `https://www.nexusmods.com/elitedangerous/mods/<id>?tab=files` links in GitHub Releases and Discord. |

> **Deprecated variable:** `NEXUSMODS_FILE_ID` is **no longer used** and can be deleted from Repository Variables. Target file IDs are now discovered dynamically via SemVer `major.minor` routing.

## SemVer (`major.minor`) Routing & Idempotency

`.github/scripts/publish_nexus.py` parses release tags strictly as `v?MAJOR.MINOR.PATCH` and blocks pre-releases (`-rc`, `-beta`, `-alpha`) before issuing any network request.

On each stable release, it queries `GET /mods/{id}/files` and `GET /mod-files/{id}/versions` for active files, then applies deterministic routing:

1. **Exact `(major, minor, patch)` match among active files → `skip` (exit `0`)**
   - Safe and idempotent on retries; no duplicate file or version is created.
2. **Matching `(major, minor)` among active `main` files → `update_version`**
   - Calls `POST /mod-files/{file_id}/versions` with `archive_existing_file=true`, `allow_mod_manager_download=false`, `update_mod_version=true`, and `file_category="main"`.
   - If multiple active `main` files share the same `major.minor`, selects the one with the highest SemVer version.
   - Example: `0.9.1` exists as an active `main` file → releasing `0.9.2` updates that file and archives `0.9.1` inside its Version History.
3. **No matching `(major, minor)` among active `main` files → `create_file`**
   - Calls `POST /mod-files` with `file_category="main"`, `allow_mod_manager_download=false`, and `update_mod_version=true`.
   - Example: `0.9.x` exists → releasing `0.10.0` or `1.0.0` creates a new separate `main` file on the mod page, preserving the `0.9.x` file as its own line.

Files in `old_version`, `archived`, `optional`, or `removed` categories are ignored when selecting a `main` update target.

## Retrying Nexus Mods Publish Safely

Because `publish-nexus` is isolated from `github-release` and `notify-discord`:

- **Option A — Re-run failed jobs:** If `publish-nexus` fails during a tag release (e.g., transient Nexus outage), use **Re-run failed jobs** in GitHub Actions. `github-release` will not re-run; `notify-discord` already ran without the Nexus link.
- **Option B — Manual `workflow_dispatch` (`nexus-only` mode):**
  1. Open **Actions → Release → Run workflow**.
  2. In **Use workflow from**, select the target **Tag** (e.g., `v0.9.2`).
  3. Set **`mode`** to **`nexus-only`** (skips `github-release` and `notify-discord`, preventing duplicate Discord pings).
  4. Set **`dry_run`** to **`true`** first to inspect the routing decision (`skip` / `update_version` / `create_file`) in the Job Summary without uploading anything.
  5. Re-run with **`mode: nexus-only`** and **`dry_run: false`** to perform the actual upload.
- **Option C — Manual fallback:** Download the `nexus-release-package` artifact (retained for 7 days on the workflow run), which contains the pre-patched `Nexus=1` archive `EDPE(<tag>).zip`, its `.sha256`, and `nexus-changelog.txt`.
