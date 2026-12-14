"""Fetch the official Intel XeSS runtime (libxess.dll) into external/xess/. Nothing fetched here is committed.

    python tools/fetch_xess_runtime.py                  # download XeSS SDK 3.0.2 and extract libxess.dll
    python tools/fetch_xess_runtime.py --force          # fetch again even if libxess.dll is present
    python tools/fetch_xess_runtime.py --dry-run        # print what would be fetched and change nothing

Intel XeSS SDK (external/xess/libxess.dll): downloads the pinned official Intel XeSS SDK release zip from GitHub,
verifies its SHA-256 digest, and atomically extracts bin/libxess.dll (and LICENSE.txt when present). Both CMake
(EDPE_AUTO_FETCH_XESS=ON) and the .github build action use this script.

libxess.dll is a third-party redistributable binary from Intel. Check external/xess/LICENSE.txt before redistributing.
"""
import argparse
import hashlib
import io
import os
import sys
import tempfile
import urllib.request
import zipfile
from pathlib import Path

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
if hasattr(sys.stderr, "reconfigure"):
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")

XESS_VERSION = "3.0.2"
XESS_TAG = "v" + XESS_VERSION
XESS_URL = "https://github.com/intel/xess/releases/download/%s/XeSS_SDK_%s.zip" % (XESS_TAG, XESS_VERSION)
XESS_SHA256 = "88b8a373f30e33f3558a77a93e634f11b8132fc3047ea1a8edeead32b8471990"
USER_AGENT = "EDPE-fetch_xess_runtime/1.0"


def log(message):
    print("fetch_xess_runtime: " + message, flush=True)


def write_atomic(target: Path, data: bytes):
    target.parent.mkdir(parents=True, exist_ok=True)
    handle, temp_path = tempfile.mkstemp(dir=str(target.parent), suffix=".tmp")
    try:
        with os.fdopen(handle, "wb") as out:
            out.write(data)
        os.replace(temp_path, target)
    except Exception:
        try:
            os.unlink(temp_path)
        except OSError:
            pass
        raise


def find_zip_member(archive: zipfile.ZipFile, preferred_suffixes, fallback_name=None):
    names = archive.namelist()
    for suffix in preferred_suffixes:
        sfx = suffix.lower()
        for name in names:
            norm = name.replace("\\", "/").lower()
            if norm == sfx or norm.endswith("/" + sfx):
                return name
    if fallback_name:
        fb = fallback_name.lower()
        for name in names:
            norm = name.replace("\\", "/").lower()
            if norm.endswith("/" + fb) or norm == fb:
                return name
    return None


def fetch_xess(dest: Path, force: bool, dry_run: bool):
    xess_dir = dest / "xess"
    target_dll = xess_dir / "libxess.dll"
    if not force and target_dll.exists():
        log("Intel XeSS %s already present at %s" % (XESS_VERSION, target_dll))
        return

    log("fetching Intel XeSS SDK %s (%s) into %s" % (XESS_VERSION, XESS_URL, xess_dir))
    if dry_run:
        return

    req = urllib.request.Request(XESS_URL, headers={"User-Agent": USER_AGENT})
    with urllib.request.urlopen(req, timeout=180) as response:
        package = response.read()

    digest = hashlib.sha256(package).hexdigest()
    if digest != XESS_SHA256:
        sys.exit(
            "fetch_xess_runtime: SHA-256 of XeSS_SDK_%s.zip does not match the pinned value\n"
            "  expected %s\n  got      %s" % (XESS_VERSION, XESS_SHA256, digest)
        )

    with zipfile.ZipFile(io.BytesIO(package)) as archive:
        dll_member = find_zip_member(archive, ["bin/libxess.dll"], fallback_name="libxess.dll")
        if not dll_member:
            sys.exit("fetch_xess_runtime: bin/libxess.dll not found in XeSS_SDK_%s.zip" % XESS_VERSION)
        dll_data = archive.read(dll_member)
        write_atomic(target_dll, dll_data)

        license_member = find_zip_member(archive, ["LICENSE.txt", "LICENSE.pdf"])
        if license_member:
            license_name = Path(license_member.replace("\\", "/")).name
            write_atomic(xess_dir / license_name, archive.read(license_member))

    log("libxess.dll ready (%d bytes, from %s)" % (len(dll_data), dll_member))


def main():
    parser = argparse.ArgumentParser(description="Fetch the official Intel XeSS runtime (libxess.dll) into external/xess/.")
    parser.add_argument(
        "--dest",
        type=Path,
        default=Path(__file__).resolve().parent.parent / "external",
        help="directory that receives xess/ (default: <repo>/external)",
    )
    parser.add_argument("--force", action="store_true", help="fetch again even if libxess.dll is present")
    parser.add_argument("--dry-run", action="store_true", help="print what would be fetched and change nothing")
    args = parser.parse_args()
    fetch_xess(args.dest, args.force, args.dry_run)


if __name__ == "__main__":
    main()
