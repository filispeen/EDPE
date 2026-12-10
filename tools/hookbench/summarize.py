"""Summarize a hookbench results.jsonl.

For every configuration, jitter setting and phase, takes the median over rounds of each run's
median submission time, subtracts the system (no EDPE) figure for the same phase, and prints the
EDPE overhead per frame (ms) and per call (ns). Also prints the spread over rounds.

usage: python tools/hookbench/summarize.py tools/hookbench/out/<stamp>/results.jsonl [> summary.txt]
"""
import json
import statistics
import sys
from collections import defaultdict

PHASE_CALLS = {"draw": "draws", "map": "maps", "sampler": "samplers", "rt": "rts"}
PHASES = ["mixed", "draw", "map", "sampler", "rt"]


def main(path):
    runs = defaultdict(list)  # (config, jitter, phase) -> [submit median ms]
    counts = {}
    order = []
    skipped = 0
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                rec = json.loads(line)
                config = rec["label"].split("|")[0]
                key = (config, rec["jitter"], rec["phase"])
                runs[key].append(rec["submit_ms"]["median"])
                counts[rec["phase"]] = rec
            except (json.JSONDecodeError, KeyError, TypeError, ValueError):
                skipped += 1
                continue
            if config not in order:
                order.append(config)
    if skipped:
        print(f"skipped {skipped} malformed or schema-drifted record(s)", file=sys.stderr)
    med = {k: statistics.median(v) for k, v in runs.items()}
    spread = {k: (max(v) - min(v)) for k, v in runs.items()}

    def calls(phase):
        rec = counts[phase]
        return rec[PHASE_CALLS[phase]] if phase in PHASE_CALLS else None

    sys_cfg = "system"
    print("EDPE overhead over the system DLLs (median of rounds; spread = max-min over rounds)")
    m = counts.get("mixed")
    if m:
        print(f"mixed frame: {m['draws']} draws, {m['maps']} Map/Unmap, {m['samplers']} PSSetSamplers, "
              f"{m['rts']} OMSetRenderTargets")
    print()
    print("system (driver only):")
    for p in PHASES:
        k = (sys_cfg, 0, p)
        if k in med:
            n = calls(p)
            per = f"  {med[k] * 1e6 / n:7.1f} ns/call" if n else ""
            print(f"  {p:8s} {med[k]:7.3f} ms{per}   spread {spread[k]:.3f}")
    print()
    header = f"{'config':18s} {'jit':>3s} " + " ".join(f"{p:>14s}" for p in PHASES)
    print("overhead per frame in ms (mixed) and per call in ns (single-call phases):")
    print(header)
    for config in order:
        if config == sys_cfg:
            continue
        for j in (0, 1):
            # Print the config row if ANY phase has data, not just mixed/draw. A sweep run with
            # -Phases map or -Phases rt produces only single-phase rows; the old gate dropped
            # them entirely, so a map-only or rt-only run printed nothing for its configs.
            if not any((config, j, p) in med for p in PHASES):
                continue
            cells = []
            for p in PHASES:
                k = (config, j, p)
                s = (sys_cfg, 0, p)
                if k not in med or s not in med:
                    cells.append(f"{'-':>14s}")
                    continue
                d = med[k] - med[s]
                n = calls(p)
                if n:
                    cells.append(f"{d * 1e6 / n:8.1f} ns    ")
                else:
                    cells.append(f"{d:8.3f} ms    ")
            print(f"{config:18s} {j:3d} " + " ".join(cells))
    print()
    print("spread over rounds, ms per frame:")
    for config in order:
        for j in (0, 1):
            vals = [f"{p}:{spread[(config, j, p)]:.3f}" for p in PHASES if (config, j, p) in spread]
            if vals:
                print(f"  {config:18s} jit {j}  " + "  ".join(vals))


if __name__ == "__main__":
    main(sys.argv[1])
