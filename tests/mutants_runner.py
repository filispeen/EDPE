#!/usr/bin/env python3
"""
Lightweight mutation testing runner for critical EDPE modules.

Verifies that unit tests actively kill targeted mutations (sign flips, skipped
guards, boundary corruptions) across camera_delta, cb_map_bounce, and
rva_resolver. Uses only the Python 3 standard library.

Safety guarantees:
  - Fail-fast if any mutant's search snippet does not appear exactly once.
  - Every mutated file is restored from its exact original byte snapshot inside
    try/finally and SIGINT/SIGTERM handlers, with SHA-256 verification before
    and after each mutant so the working tree is never left dirty.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import signal
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CONFIG_PATH = ROOT / "tests" / "mutants_config.json"


@dataclass(frozen=True)
class Mutant:
    id: str
    suite: str
    file: str
    target: str
    test: str
    description: str
    search: str
    replace: str


@dataclass
class MutantOutcome:
    mutant: Mutant
    status: str  # "KILLED", "SURVIVED", "BUILD_KILLED", "DRY_RUN"
    elapsed_s: float
    detail: str = ""


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def load_mutants(config_path: Path, suite: str) -> list[Mutant]:
    raw = json.loads(config_path.read_text(encoding="utf-8"))
    if raw.get("version") != 1:
        raise ValueError(f"Unsupported mutants config version: {raw.get('version')!r}")
    entries = raw.get("mutants", [])
    if not isinstance(entries, list) or not entries:
        raise ValueError("mutants_config.json contains no mutants")

    all_mutants: list[Mutant] = []
    seen_ids: set[str] = set()
    for item in entries:
        mid = item["id"]
        if mid in seen_ids:
            raise ValueError(f"Duplicate mutant id: {mid}")
        seen_ids.add(mid)
        all_mutants.append(
            Mutant(
                id=mid,
                suite=item["suite"],
                file=item["file"],
                target=item["target"],
                test=item["test"],
                description=item["description"],
                search=item["search"],
                replace=item["replace"],
            )
        )

    available_suites = sorted({m.suite for m in all_mutants})
    if suite == "all":
        return all_mutants
    selected = [m for m in all_mutants if m.suite == suite]
    if not selected:
        raise ValueError(
            f"Unknown suite {suite!r}. Available suites: {', '.join(available_suites)}"
        )
    return selected


def validate_mutants(mutants: list[Mutant]) -> list[str]:
    """Ensure every mutant target file exists and its search snippet matches exactly once."""
    errors: list[str] = []
    file_cache: dict[Path, str] = {}
    for m in mutants:
        path = ROOT / m.file
        if not path.is_file():
            errors.append(f"{m.id}: target file does not exist: {m.file}")
            continue
        if path not in file_cache:
            file_cache[path] = path.read_text(encoding="utf-8")
        text = file_cache[path]
        count = text.count(m.search)
        if count != 1:
            errors.append(
                f"{m.id}: search snippet must match exactly 1 time in {m.file}, found {count}"
            )
        if m.search == m.replace:
            errors.append(f"{m.id}: search and replace strings are identical")
    return errors


def run_cmd(cmd: list[str], timeout: int) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        cmd,
        cwd=str(ROOT),
        capture_output=True,
        text=True,
        timeout=timeout,
    )


def build_target(build_dir: Path, config: str, target: str, timeout: int) -> subprocess.CompletedProcess[str]:
    cmd = [
        "cmake",
        "--build",
        str(build_dir),
        "--config",
        config,
        "--target",
        target,
    ]
    return run_cmd(cmd, timeout=timeout)


def run_ctest(build_dir: Path, config: str, test_name: str, timeout: int) -> subprocess.CompletedProcess[str]:
    cmd = [
        "ctest",
        "--test-dir",
        str(build_dir),
        "-C",
        config,
        "-R",
        f"^{test_name}$",
        "--output-on-failure",
    ]
    return run_cmd(cmd, timeout=timeout)


def restore_file_verified(path: Path, original_bytes: bytes, expected_sha: str) -> None:
    path.write_bytes(original_bytes)
    actual_sha = sha256_bytes(path.read_bytes())
    if actual_sha != expected_sha:
        raise RuntimeError(
            f"CRITICAL: failed to restore {path} to original SHA-256 "
            f"(expected {expected_sha}, got {actual_sha})"
        )


def execute_mutant(
    m: Mutant,
    build_dir: Path,
    config: str,
    timeout: int,
    active_restore: dict[str, tuple[Path, bytes, str]],
) -> MutantOutcome:
    t0 = time.monotonic()
    path = ROOT / m.file
    original_bytes = path.read_bytes()
    original_sha = sha256_bytes(original_bytes)
    original_text = original_bytes.decode("utf-8")

    # Normalize CRLF search/replace if the file uses CRLF line endings on Windows.
    if "\r\n" in original_text and "\r\n" not in m.search:
        search_str = m.search.replace("\n", "\r\n")
        replace_str = m.replace.replace("\n", "\r\n")
    else:
        search_str = m.search
        replace_str = m.replace

    if original_text.count(search_str) != 1:
        raise RuntimeError(f"{m.id}: search snippet count changed unexpectedly in {m.file}")

    mutated_text = original_text.replace(search_str, replace_str, 1)
    mutated_bytes = mutated_text.encode("utf-8")

    active_restore["current"] = (path, original_bytes, original_sha)
    try:
        path.write_bytes(mutated_bytes)
        try:
            bres = build_target(build_dir, config, m.target, timeout=timeout)
        except subprocess.TimeoutExpired:
            return MutantOutcome(m, "BUILD_KILLED", time.monotonic() - t0, "build timed out")

        if bres.returncode != 0:
            return MutantOutcome(m, "BUILD_KILLED", time.monotonic() - t0, "compile/static_assert failed")

        try:
            tres = run_ctest(build_dir, config, m.test, timeout=timeout)
        except subprocess.TimeoutExpired:
            return MutantOutcome(m, "KILLED", time.monotonic() - t0, "test timed out")

        dt = time.monotonic() - t0
        if tres.returncode != 0:
            return MutantOutcome(m, "KILLED", dt, f"ctest exit {tres.returncode}")
        return MutantOutcome(m, "SURVIVED", dt, "test passed under mutation")
    finally:
        restore_file_verified(path, original_bytes, original_sha)
        active_restore.pop("current", None)


def print_summary(outcomes: list[MutantOutcome]) -> None:
    print()
    print(f"{'MUTANT ID':<28} {'SUITE':<15} {'STATUS':<13} {'TIME':>6}  DETAIL")
    print("-" * 88)
    for o in outcomes:
        print(
            f"{o.mutant.id:<28} {o.mutant.suite:<15} {o.status:<13} "
            f"{o.elapsed_s:>5.2f}s  {o.detail}"
        )
    print("-" * 88)
    killed = sum(1 for o in outcomes if o.status in ("KILLED", "BUILD_KILLED"))
    survived = sum(1 for o in outcomes if o.status == "SURVIVED")
    dry = sum(1 for o in outcomes if o.status == "DRY_RUN")
    if dry:
        print(f"DRY-RUN: {dry}/{len(outcomes)} mutants validated cleanly.")
    else:
        rate = (100.0 * killed / len(outcomes)) if outcomes else 0.0
        print(f"RESULT: {killed}/{len(outcomes)} killed ({rate:.1f}%), {survived} survived.")


def main() -> int:
    parser = argparse.ArgumentParser(description="Run mutation tests for critical EDPE modules.")
    parser.add_argument("--build-dir", default="build", help="CMake build directory (default: build)")
    parser.add_argument("--config", default="Release", help="CMake build configuration (default: Release)")
    parser.add_argument("--suite", default="all", help="Suite name or 'all' (default: all)")
    parser.add_argument("--config-file", default=str(DEFAULT_CONFIG_PATH), help="Path to mutants_config.json")
    parser.add_argument("--timeout", type=int, default=60, help="Per-step timeout in seconds (default: 60)")
    parser.add_argument("--dry-run", action="store_true", help="Validate mutant definitions without modifying files or building")
    parser.add_argument("--skip-baseline", action="store_true", help="Skip baseline unmutated test verification")
    args = parser.parse_args()

    config_path = Path(args.config_file)
    if not config_path.is_absolute():
        config_path = ROOT / config_path

    try:
        mutants = load_mutants(config_path, args.suite)
    except Exception as exc:
        print(f"ERROR: failed to load mutants config: {exc}", file=sys.stderr)
        return 2

    errors = validate_mutants(mutants)
    if errors:
        print(f"FAIL: {len(errors)} mutant definition error(s):", file=sys.stderr)
        for e in errors:
            print(f"  - {e}", file=sys.stderr)
        return 2

    if args.dry_run:
        outcomes = [MutantOutcome(m, "DRY_RUN", 0.0, f"{m.file} -> {m.target}/{m.test}") for m in mutants]
        print_summary(outcomes)
        return 0

    build_dir = Path(args.build_dir)
    if not build_dir.is_absolute():
        build_dir = ROOT / build_dir
    if not build_dir.is_dir():
        print(f"ERROR: build directory does not exist: {build_dir}", file=sys.stderr)
        return 2

    # Record pre-run SHA-256 for every file touched by the selected mutants.
    pre_hashes: dict[Path, str] = {}
    for m in mutants:
        p = ROOT / m.file
        if p not in pre_hashes:
            pre_hashes[p] = sha256_bytes(p.read_bytes())

    active_restore: dict[str, tuple[Path, bytes, str]] = {}

    def _signal_handler(signum: int, _frame: object) -> None:
        cur = active_restore.get("current")
        if cur is not None:
            path, orig_bytes, orig_sha = cur
            try:
                restore_file_verified(path, orig_bytes, orig_sha)
            except Exception as exc:
                print(f"ERROR during signal cleanup: {exc}", file=sys.stderr)
        raise SystemExit(128 + signum)

    signal.signal(signal.SIGINT, _signal_handler)
    if hasattr(signal, "SIGTERM"):
        signal.signal(signal.SIGTERM, _signal_handler)

    # Verify baseline passes before running mutants.
    if not args.skip_baseline:
        unique_targets = sorted({(m.target, m.test) for m in mutants})
        for target, test_name in unique_targets:
            bres = build_target(build_dir, args.config, target, timeout=args.timeout)
            if bres.returncode != 0:
                print(f"ERROR: baseline build failed for {target}:\n{bres.stderr or bres.stdout}", file=sys.stderr)
                return 2
            tres = run_ctest(build_dir, args.config, test_name, timeout=args.timeout)
            if tres.returncode != 0:
                print(f"ERROR: baseline test failed for {test_name}:\n{tres.stderr or tres.stdout}", file=sys.stderr)
                return 2

    outcomes: list[MutantOutcome] = []
    for m in mutants:
        outcome = execute_mutant(m, build_dir, args.config, args.timeout, active_restore)
        outcomes.append(outcome)

    # Rebuild restored targets so build directory artifacts are left clean and unmutated.
    for target in sorted({m.target for m in mutants}):
        build_target(build_dir, args.config, target, timeout=args.timeout)

    # Final integrity check: every touched file must match its exact pre-run SHA-256.
    for p, expected_sha in pre_hashes.items():
        actual_sha = sha256_bytes(p.read_bytes())
        if actual_sha != expected_sha:
            print(f"CRITICAL: file {p} differs from pre-run SHA-256!", file=sys.stderr)
            return 2

    print_summary(outcomes)
    survived = [o for o in outcomes if o.status == "SURVIVED"]
    return 1 if survived else 0


if __name__ == "__main__":
    sys.exit(main())
