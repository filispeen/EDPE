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
"""
import argparse
import csv
import os
import sys

FLIP = "flip"
COPY = "copy"


def classify(mode):
    m = (mode or "").lower()
    # Any hardware/direct flip path counts as the healthy low-latency path: "Hardware: Independent
    # Flip" (PresentMon 2.x) and "Hardware Composed: Independent Flip" are both direct scanout.
    if "independent flip" in m or ("flip" in m and "composed: flip" not in m):
        return FLIP
    return COPY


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
    """Return ([(start_seconds, label), ...], end_qpc) from a capture events.csv.

    phases: phase_start rows, as before. end_qpc: the qpc_ms of the capture_end row (the
    module writes it at capture teardown, capture_section.inc:492), or None when the file is
    absent or never finished. The end closes the last phase's window: PresentMon keeps tracing
    through capFinish's teardown (~10 s), and those frames must not land in the final phase.
    """
    if not events_path or not os.path.exists(events_path):
        return [], None
    phases = []
    end_qpc = None
    with open(events_path, newline="", encoding="utf-8-sig") as fh:
        for r in csv.DictReader(fh):
            event = (r.get("event", "") or "")
            if event == "capture_end":
                end_qpc = f(r.get("qpc_ms"))  # same f() guard as phase_start stamps
                continue
            if event != "phase_start":
                continue
            qpc = f(r.get("qpc_ms"))
            detail = r.get("detail", "") or ""
            # The phase index lives in the detail field ("phase=N ..."), not a column of its own:
            # events.csv has columns event,qpc_ms,detail. Parse it from detail, fall back to the
            # column if a future writer adds one.
            pnum = ""
            for tok in detail.split():
                if tok.startswith("phase="):
                    pnum = tok[len("phase="):]
                    break
            if not pnum:
                pnum = (r.get("phase", "") or "").strip()
            name = detail.split("name=")[-1].split()[0] if "name=" in detail else ""
            label = f"{pnum} {name}".strip() if pnum else name
            phases.append((qpc, label))
    return phases, end_qpc


def analyse(csv_path, events_path, process):
    rows = read_rows(csv_path, process)
    if not rows:
        print(f"{csv_path}: no rows")
        return

    # t0 anchor: CPUStartQPCTime (presentmon) if present, else index-based seconds from FrameTime.
    has_qpc = f(rows[0].get("CPUStartQPCTime")) is not None
    if has_qpc:
        t0 = f(rows[0]["CPUStartQPCTime"])

        def ts(r):
            v = f(r.get("CPUStartQPCTime"))
            return None if v is None else (v - t0) / 1000.0  # a row without the stamp has no time
    else:
        acc = 0.0
        ts_map = {}
        for i, r in enumerate(rows):
            ts_map[i] = acc / 1000.0
            ft = f(r.get("FrameTime"))
            acc += 0.0 if ft is None else ft  # explicit None guard: truthiness would drop 0.0

    # Phase windows. read_phases also returns the capture_end stamp (None when unfinished).
    phases, end_qpc = read_phases(events_path) if has_qpc else ([], None)
    bounds = []  # (start_seconds, label)
    if phases:
        for qpc, label in phases:
            if qpc is None:
                continue  # defensive
            bounds.append(((qpc - t0) / 1000.0, label))
    if not bounds:
        bounds = [(0.0, "whole")]
    else:
        bounds.sort(key=lambda b: b[0])  # bucket scan assumes ascending starts; events.csv rows can arrive out of order

    # One filtered row set feeds every section (P3): drop unparseable stamps and teardown
    # frames at/after capture_end (F2). The drop here is distinct from the bucket loop's
    # pre-first-phase drop below: this one closes the window at the end, that one opens it.
    # in_window carries (row, t) pairs: t was computed once here with the original row index
    # for ts_map; downstream loops never recompute or re-index it.
    end_s = None if end_qpc is None else (end_qpc - t0) / 1000.0
    in_window = []
    for i, r in enumerate(rows):
        t = ts(r) if has_qpc else ts_map[i]
        if t is None:
            continue  # unparseable stamp: no time, belongs to no window
        if end_s is not None and t >= end_s:
            continue  # teardown frames past capture_end (F2)
        in_window.append((r, t))

    # Per-phase present-mode + unshown.
    print(f"== {os.path.basename(os.path.dirname(csv_path)) if os.path.basename(csv_path)=='presentmon.csv' else os.path.basename(csv_path)}")
    buckets = [[] for _ in bounds]
    for r, t in in_window:
        bi = None  # rows before the first phase_start belong to NO phase
        if t is not None:
            for k, (start, _) in enumerate(bounds):
                if t >= start:
                    bi = k  # bounds ascend, no break: keep the last match (the active phase)
        if bi is None:
            continue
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
        fts = sorted(f(r["FrameTime"]) for r in brows if f(r.get("FrameTime")) is not None)  # is not None: a real 0.0 ms frame stays
        med = fts[len(fts) // 2] if fts else 0.0
        p99 = fts[min(len(fts) - 1, int(len(fts) * 0.99))] if fts else 0.0
        top = sorted(modes.items(), key=lambda kv: -kv[1])
        mode_txt = " ".join(f"{m}:{100*c//n}%" for m, c in top)
        dom = classify(top[0][0]) if top else "?"
        print(f"  phase {label:<16} n={n:<5} unshown={100*na/n:4.1f}%  med={med:5.2f} p99={p99:5.2f}  [{dom}] {mode_txt}")

    # Transition timeline over the same in-window rows as the buckets (F3): pre-first-phase and
    # post-capture_end rows are excluded here exactly as they are from the phase table, so an
    # onset printed here is an onset inside a measured phase. in_window rows all have a stamp,
    # so the old -1.0 unparseable-stamp marker path is gone with them.
    print("  transitions (flip<->copy):")
    prev = None
    trans = 0
    last_arrow = None  # F4: kind of the most recent arrow; "(stuck)" only on a trailing FLIP->COPY
    first_start = bounds[0][0] if bounds else None  # buckets' open-side filter (:148-154): rows before it belong to no phase
    for r, t in in_window:
        if first_start is not None and t < first_start:
            continue  # pre-first-phase rows are out of every bucket; an onset must be inside a measured phase
        cls = classify(r.get("PresentMode"))
        if prev is not None and cls != prev:
            arrow = "FLIP->COPY (judder onset)" if prev == FLIP else "COPY->FLIP (recovered)"
            print(f"    t={t:7.2f}s  {arrow}   [{r.get('PresentMode','?')}]")
            trans += 1
            last_arrow = prev  # the class the arrow departed from: FLIP means this was a judder onset
        prev = cls
    if prev == COPY:
        # "(stuck)" only when the trailing arrow was a judder onset (F4): FLIP->COPY->FLIP
        # ending COPY again was a recovery followed by a new onset, but a lone trailing
        # COPY->FLIP... ending COPY cannot happen; a capture copy the whole time never had an
        # onset at all and is a plain copy end state, not stuck.
        if trans > 0 and last_arrow == FLIP:
            print("    end state: COPY (stuck) — never flipped back")
        else:
            print("    end state: COPY")
    elif prev == FLIP:
        print(f"    end state: FLIP (healthy)")
    if trans == 0:
        print(f"    (no transitions; whole capture stayed {prev})")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("paths", nargs="+", help="presentmon.csv files or capture dirs containing one")
    ap.add_argument("--events", default=None, help="events.csv for phase boundaries (default: alongside presentmon.csv)")
    ap.add_argument("--process", default="EliteDangerous64.exe")
    a = ap.parse_args()
    for p in a.paths:
        if os.path.isdir(p):
            csv_path = os.path.join(p, "presentmon.csv")
            events = a.events or os.path.join(p, "events.csv")
        else:
            csv_path = p
            events = a.events or os.path.join(os.path.dirname(p), "events.csv")
        if not os.path.exists(csv_path):
            print(f"{p}: no presentmon.csv")
            continue
        analyse(csv_path, events, a.process)
        print()


if __name__ == "__main__":
    main()
