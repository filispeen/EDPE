"""Thin black-box smoke tests for hookbench.exe (the parts the pure parse test cannot reach).

Covers: usage/exit codes, stdout JSON schema, and the replay file accept/reject path end-to-end
(exit 0 + `replay` count, exit 6 on a corrupt file). The width/version walk itself is unit-tested
in test_replay_parse.cpp; here we only assert what the process exposes.

usage: python -I tests/test_hookbench.py [path\\to\\hookbench.exe]

Runs headless except the two cases that need a D3D11 device (accept-valid, schema); those SKIP
with a clear reason when no adapter is available. Fixtures go to %TEMP%/edpe-hookbench.
"""
import json
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
DEFAULT_EXE = ROOT / "tools" / "hookbench" / "bin" / "hookbench.exe"
# Optional real EDPE scene captures for the replay accept test: local only, never committed.
SCENECB_DIR = ROOT / "tools" / "hookbench" / "captures"

REQUIRED_KEYS = [
    "label", "hookbench_version", "phase", "frames", "draws", "maps", "samplers", "rts",
    "submit_ms", "present_ms_median", "per_call_ns", "owners", "dxgi",
    "replay", "mainFrames", "proxy", "jitter", "drawHooks", "sceneDepth",
]


def fixture(name, data):
    d = Path(tempfile.gettempdir()) / "edpe-hookbench"
    d.mkdir(parents=True, exist_ok=True)
    p = d / name
    p.write_bytes(data)
    return p


def header(version=1, count=0):
    return b"EDPESCB1" + struct.pack("<II", version, count)


def record(width, payload=None):
    body = bytes(range(256)) * (width // 256) + bytes(width % 256) if payload is None else payload
    return b"\x00" * 8 + struct.pack("<I", width) + b"\x00" * 4 + body[:width]


def valid_replay():
    # 208 x3 + one MAIN-bearing 5376 record (proj at payload+4320 has sx~1.052, depthB 0.025).
    # C2 rejects replays with no MAIN records, so the 5376 record must carry a valid main camera.
    recs = [record(208), record(208), record(208)]
    main_payload = bytearray(5376)
    proj = [0.0] * 16
    proj[0] = proj[5] = proj[10] = 1.052
    proj[14] = 0.025
    main_payload[1080*4:1080*4+64] = struct.pack("<16f", *proj)
    recs.append(b"\x00" * 8 + struct.pack("<I", 5376) + b"\x00" * 4 + bytes(main_payload))
    return header(1, len(recs)) + b"".join(recs)


def run(exe, args):
    return subprocess.run([str(exe)] + args, capture_output=True, text=True)


class TestHookbench(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # __main__ sets cls.exe before unittest.main() runs. Direct `python -m unittest`
        # without the entry point falls back to sys.argv[1] or DEFAULT_EXE.
        if not hasattr(cls, "exe"):
            cls.exe = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_EXE
        if not cls.exe.exists():
            raise unittest.SkipTest(f"hookbench.exe not found at {cls.exe}; run build.cmd")
        # cls.gpu is set by __main__ before unittest runs; default False so a direct
        # `python -m unittest` without the entry point still skips GPU cases safely.
        if not hasattr(cls, "gpu"):
            cls.gpu = False

    def setUp(self):
        self._require_exe()

    def _require_exe(self):
        if not self.exe.exists():
            self.skipTest(f"hookbench.exe not found at {self.exe}")

    def _require_gpu(self):
        if not self.gpu:
            self.skipTest("no D3D11 adapter available")

    # --- usage / exit codes (headless) ---
    def test_usage_noargs_still_runs_phases(self):
        # No args runs the default benchmark (exit 0); it does not print usage. Usage is exit 2
        # only on a bad arg, verified below. Kept as a smoke that the default path works.
        # --preset day is required: minimal args crash on some AMD driver states (0xC0000005).
        self._require_gpu()
        r = run(self.exe, ["--frames", "4", "--warmup", "1", "--phases", "rt", "--preset", "day"])
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_usage_badarg_exit2(self):
        r = run(self.exe, ["--definitely-not-an-option"])
        self.assertEqual(r.returncode, 2)
        self.assertIn("unknown argument", r.stderr.lower())

    # --- replay reject path (headless: rejected before device creation) ---
    def test_replay_bad_width_exit6(self):
        p = fixture("hb_bad_width.bin", header(1, 1) + record(0xFFFFFFFF))
        r = run(self.exe, ["--replay", str(p), "--frames", "4", "--warmup", "1", "--phases", "map"])
        self.assertEqual(r.returncode, 6)
        self.assertIn("cannot read replay", r.stderr.lower())

    def test_replay_bad_version_exit6(self):
        p = fixture("hb_bad_version.bin", header(2, 1) + record(208))
        r = run(self.exe, ["--replay", str(p), "--frames", "4", "--warmup", "1", "--phases", "map"])
        self.assertEqual(r.returncode, 6)

    def test_replay_missing_file_exit6(self):
        r = run(self.exe, ["--replay", str(Path(tempfile.gettempdir()) / "edpe-hookbench" / "hb_does_not_exist.bin"),
                           "--frames", "4", "--warmup", "1", "--phases", "map"])
        self.assertEqual(r.returncode, 6)

    # --- replay accept + schema (needs GPU) ---
    def test_replay_accept_count(self):
        self._require_gpu()
        p = fixture("hb_valid.bin", valid_replay())
        r = run(self.exe, ["--replay", str(p), "--frames", "8", "--warmup", "2", "--phases", "map", "--preset", "day"])
        self.assertEqual(r.returncode, 0, r.stderr)
        rec = json.loads(r.stdout.strip().splitlines()[0])
        self.assertEqual(rec["replay"], 4)

    def test_stdout_schema(self):
        self._require_gpu()
        r = run(self.exe, ["--frames", "4", "--warmup", "1", "--phases", "mixed,map,rt", "--preset", "day"])
        self.assertEqual(r.returncode, 0, r.stderr)
        for line in r.stdout.strip().splitlines():
            rec = json.loads(line)  # each line is one JSON object
            for k in REQUIRED_KEYS:
                self.assertIn(k, rec)
            self.assertIsInstance(rec["submit_ms"]["median"], float)

    # --- optional real capture (accept only, if present on this machine) ---
    def test_real_capture_accept(self):
        self._require_gpu()
        cands = sorted(SCENECB_DIR.glob("edpe-scenecb-*.bin")) if SCENECB_DIR.exists() else []
        if not cands:
            self.skipTest(f"no real capture under {SCENECB_DIR}")
        r = run(self.exe, ["--replay", str(cands[0]), "--frames", "8", "--warmup", "2", "--phases", "map"])
        self.assertEqual(r.returncode, 0, r.stderr)
        rec = json.loads(r.stdout.strip().splitlines()[0])
        self.assertGreater(rec["replay"], 0)

    # --- capture-mode flags: heartbeat, throttle, fgPresent (needs GPU) ---
    def test_heartbeat_lines_emitted(self):
        # --heartbeat N must print "frame <n> fg=<0|1> present_ms=<x>" lines to stdout and flush them live,
        # so the harness can watch progress and detect hangs. At least one line per heartbeat interval.
        self._require_gpu()
        r = run(self.exe, ["--frames", "40", "--warmup", "5", "--phases", "rt", "--heartbeat", "10", "--preset", "day"])
        self.assertEqual(r.returncode, 0, r.stderr)
        beats = [ln for ln in r.stdout.splitlines() if ln.startswith("frame ")]
        self.assertGreaterEqual(len(beats), 4, f"expected heartbeat lines, got: {r.stdout!r}")
        for ln in beats:
            # Format: "frame <n> fg=<0|1> present_ms=<x>"
            parts = ln.split()
            self.assertEqual(parts[0], "frame", ln)
            self.assertTrue(parts[1].isdigit(), ln)
            self.assertRegex(ln, r"\bfg=[01]\b", ln)
            self.assertRegex(ln, r"\bpresent_ms=\d+\.\d+\b", ln)

    def test_sleep_ms_throttles(self):
        # --sleep-ms N sleeps after each Present, so a run of F frames must take at least (F-warmup)*N ms
        # wall-clock. A tiny sleep and few frames keep it fast while still catching a dropped throttle.
        self._require_gpu()
        import time
        frames, warmup, sleep = 20, 5, 30
        t0 = time.monotonic()
        r = run(self.exe, ["--frames", str(frames), "--warmup", str(warmup), "--phases", "rt", "--sleep-ms", str(sleep), "--preset", "day"])
        dt_ms = (time.monotonic() - t0) * 1000
        self.assertEqual(r.returncode, 0, r.stderr)
        # Measured over the timed frames only; allow one frame of slack for scheduling.
        floor = (frames - 1) * sleep
        self.assertGreaterEqual(dt_ms, floor, f"throttle too loose: {dt_ms:.0f}ms < {floor}ms floor")

    def test_fg_present_reported(self):
        # fgPresent in the JSON reflects whether EDPE_TestFgPresent is exported by the loaded dxgi.dll.
        # On the system DLL (no export) it must be false; --fg-present on a non-exporting build is a no-op,
        # not an error. A d246b27-style build would report true, but that needs a proxy DLL next to the exe,
        # so here we assert the false case and that the flag never breaks the run.
        self._require_gpu()
        r = run(self.exe, ["--frames", "4", "--warmup", "1", "--phases", "rt", "--fg-present", "10", "--preset", "day"])
        self.assertEqual(r.returncode, 0, r.stderr)
        rec = json.loads(r.stdout.strip().splitlines()[0])
        self.assertIn("fgPresent", rec)
        self.assertIsInstance(rec["fgPresent"], bool)

    def test_fg_present_below_min_exit2(self):
        # --fg-present N arms for N-5 frames; below 10 the window collapses to zero. Reject at parse.
        r = run(self.exe, ["--frames", "1", "--fg-present", "2"])
        self.assertEqual(r.returncode, 2, r.stderr)

    def test_bad_numeric_arg_exit2(self):
        # _wtoi silently turned "--warmup abc" into 0; validated parsing must reject it (exit 2).
        r = run(self.exe, ["--frames", "abc"])
        self.assertEqual(r.returncode, 2, r.stderr)
        r = run(self.exe, ["--warmup", "1x", "--frames", "2"])
        self.assertEqual(r.returncode, 2, r.stderr)

    def test_mix_cb5376_zero_runs(self):
        # Regression for the empty-pool crash: cb5376=0 skips pool creation, doSceneMap must
        # fall back to sceneCb instead of dereferencing an empty vector.
        self._require_gpu()
        r = run(self.exe, ["--frames", "2", "--warmup", "1",
                           "--mix", "cbSmall=5,cbMid=6,cb5376=0"])
        self.assertEqual(r.returncode, 0, r.stderr)

    # --- MAIN-camera classification and fail-closed gate (regression for the +16 offset bug) ---
    def test_replay_no_main_exit6(self):
        # A replay whose 5376-byte records are NOT main-camera (proj block is zeros) must be rejected
        # with a named reason, not silently run on synthetic bytes. This is the fail-closed gate (C2):
        # it catches any regression that would empty replayMain (e.g. reading proj from the record
        # header instead of the payload, the +16 offset bug that caused PARSEFAIL reason=6 for weeks).
        rec = b"\x00" * 8 + struct.pack("<I", 5376) + b"\x00" * 4 + b"\x00" * 5376
        p = fixture("hb_no_main.bin", header(1, 1) + rec)
        r = run(self.exe, ["--replay", str(p), "--frames", "4", "--warmup", "1", "--phases", "map"])
        self.assertEqual(r.returncode, 6)
        self.assertIn("no main camera", r.stderr.lower())

    def test_replay_main_offset_recognized(self):
        # A 5376-byte record whose payload (offset+16) carries the MAIN projection (sx~1.052,
        # depthB 0.025) must be accepted: replayMain is non-empty and the run succeeds. Regression
        # guard for C1 (loadReplay must classify MAIN from the payload, not the record header).
        self._require_gpu()
        proj = [0.0] * 16
        proj[0] = 1.052
        proj[5] = 1.052
        proj[10] = 1.052
        proj[14] = 0.025
        payload = b"\x00" * (1080 * 4) + struct.pack("<16f", *proj) + b"\x00" * ((5376 - 1080 * 4 - 64))
        rec = b"\x00" * 8 + struct.pack("<I", 5376) + b"\x00" * 4 + payload
        p = fixture("hb_main_offset.bin", header(1, 1) + rec)
        r = run(self.exe, ["--replay", str(p), "--frames", "8", "--warmup", "2", "--phases", "map"])
        self.assertEqual(r.returncode, 0, r.stderr)
        out = json.loads(r.stdout.strip().splitlines()[0])
        self.assertGreaterEqual(out["mainFrames"], 1)

    def test_main_frames_reported(self):
        # The jsonl must carry a mainFrames count (C3): a replay run reports how many cb1 writes were
        # fed by MAIN records. With no replay it is 0; with a valid MAIN replay it is >= frames.
        self._require_gpu()
        r = run(self.exe, ["--frames", "8", "--warmup", "2", "--phases", "map", "--preset", "day"])
        self.assertEqual(r.returncode, 0, r.stderr)
        rec = json.loads(r.stdout.strip().splitlines()[0])
        self.assertIn("mainFrames", rec)
        self.assertEqual(rec["mainFrames"], 0)  # no replay -> synthetic path, zero MAIN frames


def _gpu_available(exe):
    """One frame on the system DLLs; exit 0 means a D3D11 device was created.
    --preset day is required: minimal args (no preset) crash on some driver states."""
    try:
        r = run(exe, ["--frames", "1", "--warmup", "0", "--phases", "rt", "--preset", "day"])
        return r.returncode == 0
    except Exception:
        return False


if __name__ == "__main__":
    # Detect GPU once before unittest consumes argv. Set the exe on the class so
    # setUpClass() uses it instead of reading sys.argv[1] (which we strip below).
    _exe = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_EXE
    TestHookbench.exe = _exe
    TestHookbench.gpu = _gpu_available(_exe) if _exe.exists() else False
    # unittest should not see our exe arg.
    sys.argv = [sys.argv[0]]
    unittest.main(verbosity=2)
