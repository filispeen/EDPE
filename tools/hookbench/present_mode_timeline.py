"""Present-mode timeline and flip->copy transition detector for PresentMon CSVs.

Usage: python -I tools/present_mode_timeline.py CAPTURE_DIR_OR_CSV [more...] [--events EVENTS.csv]

The FG-off judder on this machine is the game leaving Hardware: Independent Flip and
staying on Composed: Copy with GPU GDI. This tool makes that behaviour a first-class,
reusable metric instead of something inferred from frame-time floors.

For each capture it reports:
  - per-phase dominant present mode and unshown (DisplayedTime == NA) share, using the
    phase boundaries from events.csv when given; otherwise one window for the whole file.
  - every present-mode transition (flip <-> copy) with its timestamp, so the moment the
    judder starts and whether it ever recovers are visible directly.

Flip modes (direct-to-display, low latency): any mode containing "Independent Flip".
Copy/composed modes: everything else (Composed: Copy with GPU GDI, Composed: Flip, ...).
A flip->copy transition that never flips back is the stuck-judder signature.

Note on capture sources: game captures (Elite) produce an events.csv with phase_start rows, so this
tool splits the analysis into phases. hookbench captures produce no events.csv (they write heartbeat
and capture-status.json instead), so a hookbench CSV is analysed as one whole window. That is expected,
not an error. hookbench's small non-foreground window stays on Composed: Flip and never reaches
Hardware: Independent Flip, so it validates harness health and the FG lifecycle only - an in-game
capture stays definitive for the judder.
"""
import argparse
import csv
import os
import sys

FLIP = "flip"


def classify(mode):
    m = (mode or "").lower()
    # Any hardware/direct flip path counts as the healthy low-latency path: "Hardware: Independent
    # Flip" (PresentMon 2.x) and "Hardware Composed: Independent Flip" are both direct scanout.
    if "independent flip" in m or ("flip" in m and "composed: flip" not in m):
        return FLIP
    return "copy"


def f(x):
    try:
        return float(x)
    except (TypeError, ValueError):
        return None


def read_rows(path, process):
    rows = []
    with open(path, newline="", encoding="utf-8-sig") as fh:
        for r in csv.DictReader(fh):
            if process and (r.get("Application", "") or "").lower() != process.lower():
                continue
            if f(r.get("FrameTime")) is None:
                continue
            rows.append(r)
    return rows


def read_phases(events_path):
    """Return [(start_seconds, label), ...] from a capture events.csv (phase_start rows)."""
    if not events_path or not os.path.exists(events_path):
        return []
    phases = []
    with open(events_path, newline="", encoding="utf-8-sig") as fh:
        for r in csv.DictReader(fh):
            if (r.get("event", "") or "") != "phase_start":
                continue
            qpc = f(r.get("qpc_ms"))
            detail = r.get("detail", "") or ""
            name = detail.split("name=")[-1].split()[0] if "name=" in detail else ""
            pnum = (r.get("phase", "") or "").strip()
            label = f"{pnum} {name}".strip() if pnum else name
            phases.append((qpc, label))
    return phases


def analyse(csv_path, events_path, process):
    rows = read_rows(csv_path, process)
    if not rows:
        print(f"{csv_path}: no rows")
        return

    # t0 anchor: CPUStartQPCTime (presentmon) if present, else index-based seconds from FrameTime.
    t0 = f(rows[0].get("CPUStartQPCTime"))
    has_qpc = t0 is not None  # keep t0 for the bounds path; don't shadow it with a boolean
    if has_qpc:
        # is not None so a legitimate 0.0 QPC anchor is kept (the old `if f(...)` dropped it).
        # A malformed row (None) returns None, not 0.0: the bucket loop below skips None rows so
        # they are not silently placed at the anchor frame. 0.0 and None stay distinguishable.
        ts = lambda r: ((v - t0) / 1000.0 if (v := f(r["CPUStartQPCTime"])) is not None else None)
    else:
        acc = 0.0
        ts_map = {}
        for i, r in enumerate(rows):
            ts_map[i] = acc / 1000.0
            acc += f(r.get("FrameTime")) or 0.0
        ts = lambda r: None  # unused path below

    # Phase windows.
    phases = read_phases(events_path) if has_qpc else []
    bounds = []  # (start_seconds, label)
    if phases:
        for qpc, label in phases:
            if qpc is None:  # a malformed phase_start row must not poison the bounds list
                continue
            bounds.append(((qpc - t0) / 1000.0, label))
    if not bounds:
        bounds = [(0.0, "whole")]

    # Per-phase present-mode + unshown.
    print(f"== {os.path.basename(os.path.dirname(csv_path)) if os.path.basename(csv_path)=='presentmon.csv' else os.path.basename(csv_path)}")
    buckets = [[] for _ in bounds]
    for i, r in enumerate(rows):
        t = ts(r) if has_qpc else ts_map[i]
        if t is None:  # malformed row (no QPC): skip, do not place at the anchor frame
            continue
        bi = 0
        for k, (start, _) in enumerate(bounds):
            if t >= start:
                bi = k
        buckets[bi].append(r)

    for (start, label), brows in zip(bounds, buckets):
        if not brows:
            continue
        n = len(brows)
        na = sum(1 for r in brows if (r.get("DisplayedTime", "") or "").strip() == "NA")
        modes = {}
        for r in brows:
            m = r.get("PresentMode", "?") or "?"
            modes[m] = modes.get(m, 0) + 1
        # is not None so a legitimate 0.0 frame time is kept in the distribution (the old truthy
        # filter dropped it and shifted every median/p99).
        fts = sorted(v for r in brows if (v := f(r.get("FrameTime"))) is not None)
        med = fts[len(fts) // 2] if fts else 0.0
        p99 = fts[min(len(fts) - 1, int(len(fts) * 0.99))] if fts else 0.0
        top = sorted(modes.items(), key=lambda kv: -kv[1])
        mode_txt = " ".join(f"{m}:{100*c//n}%" for m, c in top)
        dom = classify(top[0][0]) if top else "?"
        print(f"  phase {label:<16} n={n:<5} unshown={100*na/n:4.1f}%  med={med:5.2f} p99={p99:5.2f}  [{dom}] {mode_txt}")

    # Transition timeline across the whole capture (in row order = present order).
    print("  transitions (flip<->copy):")
    prev = None
    prev_t = None
    trans = 0
    for i, r in enumerate(rows):
        cls = classify(r.get("PresentMode"))
        t = ts(r) if has_qpc else ts_map[i]
        if t is None:  # malformed row (no QPC): skip, do not print a transition at t=None
            continue
        if prev is not None and cls != prev:
            arrow = "FLIP->COPY (judder onset)" if prev == FLIP else "COPY->FLIP (recovered)"
            print(f"    t={t:7.2f}s  {arrow}   [{r.get('PresentMode','?')}]")
            trans += 1
        prev = cls
        prev_t = t
    if prev == "copy":
        print(f"    end state: COPY (stuck) — never flipped back")
    elif prev == FLIP:
        print(f"    end state: FLIP (healthy)")
    if trans == 0:
        print(f"    (no transitions; whole capture stayed {prev})")


def find_csv(dir_path):
    """The capture CSV in a dir: prefer presentmon.csv, else the single presentmon*.csv."""
    exact = os.path.join(dir_path, "presentmon.csv")
    if os.path.exists(exact):
        return exact
    matches = sorted(
        (os.path.join(dir_path, n) for n in os.listdir(dir_path)
         if n.startswith("presentmon") and n.endswith(".csv")),
        key=lambda p: os.path.getsize(p), reverse=True)
    return matches[0] if matches else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("paths", nargs="+", help="presentmon CSV files or capture dirs containing one")
    ap.add_argument("--events", default=None, help="events.csv for phase boundaries (default: alongside presentmon.csv)")
    ap.add_argument("--process", default="EliteDangerous64.exe")
    a = ap.parse_args()
    for p in a.paths:
        if os.path.isdir(p):
            csv_path = find_csv(p)
            events = a.events or os.path.join(p, "events.csv")
        else:
            csv_path = p
            events = a.events or os.path.join(os.path.dirname(p), "events.csv")
        if not csv_path or not os.path.exists(csv_path):
            print(f"{p}: no presentmon CSV")
            continue
        analyse(csv_path, events, a.process)
        print()


if __name__ == "__main__":
    main()
