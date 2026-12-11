#!/usr/bin/env python3
"""Frame budget table from one or two sets of bench runs.

    budget.py --a <run dirs or logs...> [--b <run dirs or logs...>] [--label-a old] [--label-b new]
              [--measure-seconds S] [--md out.md] [--csv out.csv] [--json out.json]

A run is a bench run folder (with game.err.log and run.json from run_bench.ps1) or a bare log.
Several runs per side are repeats of the same configuration: the table shows their mean and, with
two or more, the spread (standard deviation) so a difference can be told from noise.

Rows (milliseconds per frame unless marked):
  frame time / fps / p99 / 1% low   from [FRAMEPCT] (PS3_TELEM=1)
  SPU job wait (all PPU threads)    tw(all): time PPU threads spent waiting for SPU tasks
  RSX fence wait (main thread)      [RFBOUND] fence: main thread waiting on the FIFO / render thread (RFBOUND=1)
  main-thread guest code (derived)  frame - job wait - fence wait. An estimate: job wait counts all PPU
                                    threads, so this under-reads when other threads also wait
  w16 poll inside job wait          [TWTHR] wait of the main guest thread (host tid from "[PCORE] main guest
                                    thread (hosttid N)") on the --guest-wids workloads (default 16: the
                                    BatchJobList poll, func_00287058, which is main-thread game code), per
                                    frame. Moved from job wait to game code in the two rows below. Only
                                    spuwait/breakdown runs print [TWTHR] (LANEPROF=1); timing runs show none
  main-thread game code incl. w16   guest code (derived) + w16 poll
  SPU job wait, real                job wait - w16 poll
  render thread CPU / GPU           [FRAMEPCT] rcpu / gpu
  FIFO thread waiting on render     [FRAMEPCT] fifo-wait-render
  frames main-bound / RSX-bound     [RFBOUND] classes, % of frames
  SPU lane busy (top lanes)         [LANEPROF] lane time per 10 s window (LANEPROF=1)
"""
from __future__ import annotations

import argparse
import csv
import glob
import json
import math
import os
import statistics
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import parse_log  # noqa: E402


def load_run(path: str, measure_seconds: float | None) -> dict:
    meta: dict = {}
    if os.path.isdir(path):
        rj = os.path.join(path, "run.json")
        if os.path.exists(rj):
            with open(rj, encoding="utf-8-sig") as f:
                meta = json.load(f)
        logs = [os.path.join(path, n) for n in ("game.err.log", "play.err.log") if os.path.exists(os.path.join(path, n))]
        if not logs:
            raise ValueError(f"{path}: no game.err.log")
        log = logs[0]
    else:
        log = path
    with open(log, "r", encoding="utf-8", errors="replace") as f:
        res = parse_log.parse_lines(f)
    secs = measure_seconds if measure_seconds is not None else float(meta.get("measure_seconds", 0) or 0)
    res = parse_log.trim_to_measurement(res, secs)
    res["source"] = path
    res["run_meta"] = meta
    return res


def mean(xs):
    xs = [x for x in xs if x is not None]
    return sum(xs) / len(xs) if xs else None


GUEST_WIDS = {16}   # job-wait lanes whose time is really main-thread game code (set by --guest-wids)


def guest_wid_ms_per_frame(r: dict) -> float | None:
    """[TWTHR] wait of the main guest thread on the GUEST_WIDS workloads, per frame. Each line covers a
    10 s window; frames per window come from the mean fps of the [FRAMEPCT] windows in the (trimmed) run."""
    tid = r.get("main_hosttid")
    lines = [x for x in r.get("twthr", []) if x["tid"] == tid] if tid is not None else []
    if not lines or not r["framepct"]:
        return None
    fps = mean([x["fps"] for x in r["framepct"] if x["fps"]])
    if not fps:
        return None
    return mean([sum(x["w"].get(k, 0.0) for k in GUEST_WIDS) for x in lines]) / (10.0 * fps)


def run_metrics(r: dict) -> dict:
    """one number per row for one run"""
    w = r["framepct"]
    m: dict = {}
    if w:
        frame_ms = mean([1000.0 / x["fps"] for x in w if x["fps"]])
        m["frame_ms"] = frame_ms
        m["fps"] = 1000.0 / frame_ms if frame_ms else None
        m["p99_ms"] = mean([x["p99_ms"] for x in w])
        m["low1_fps"] = mean([x["low1_fps"] for x in w])
        m["low01_fps"] = mean([x["low01_fps"] for x in w])
        m["taskwait_ms"] = mean([x.get("taskwait_all_ms") for x in w])
        m["rcpu_ms"] = mean([x.get("rcpu_ms") for x in w])
        m["gpu_ms"] = mean([x.get("gpu_ms") for x in w])
        m["fifo_wait_render_ms"] = mean([x.get("fifo_wait_render_ms") for x in w])
        m["windows"] = len(w)
    rb = r["rfbound"]
    if rb:
        m["fence_ms"] = mean([x["fence_ms"] for x in rb])
        tot = sum(x["main_bound"] + x["rsx_direct"] + x["fifo_walk"] for x in rb) or 1
        m["main_bound_pct"] = 100.0 * sum(x["main_bound"] for x in rb) / tot
        m["rsx_bound_pct"] = 100.0 * sum(x["rsx_direct"] + x["fifo_walk"] for x in rb) / tot
        if rb[0].get("taskwait_all_ms") is not None and m.get("taskwait_ms") is None:
            m["taskwait_ms"] = mean([x["taskwait_all_ms"] for x in rb])
    if m.get("frame_ms") is not None and m.get("taskwait_ms") is not None and m.get("fence_ms") is not None:
        m["guest_main_ms"] = max(0.0, m["frame_ms"] - m["taskwait_ms"] - m["fence_ms"])
    gw = guest_wid_ms_per_frame(r)
    if gw is not None:
        m["guest_wid_ms"] = gw
        if m.get("guest_main_ms") is not None:
            m["game_main_ms"] = m["guest_main_ms"] + gw
        if m.get("taskwait_ms") is not None:
            m["taskwait_real_ms"] = max(0.0, m["taskwait_ms"] - gw)
    lanes: dict[int, list] = {}
    for x in r["laneprof"]:
        lanes.setdefault(x["w"], []).append(x["lane_ms"] / 10000.0 * 100.0)   # % of a 10 s window
    for wid, v in lanes.items():
        m[f"lane_w{wid}_pct"] = mean(v)
    if r["gpuprof"]:
        m["gpuprof_ms"] = mean([g["gpu_ms"] for g in r["gpuprof"]])
    return m


ROWS = [
    ("fps", "Average fps", "{:.1f}"),
    ("frame_ms", "Frame time (ms)", "{:.2f}"),
    ("p99_ms", "p99 frame time (ms)", "{:.1f}"),
    ("low1_fps", "1% low (fps)", "{:.1f}"),
    ("low01_fps", "0.1% low (fps)", "{:.1f}"),
    ("guest_main_ms", "Main-thread guest code, derived (ms)", "{:.2f}"),
    ("game_main_ms", "Main-thread game code incl. w16 poll (ms)", "{:.2f}"),
    ("taskwait_ms", "SPU job wait, all PPU threads (ms)", "{:.2f}"),
    ("guest_wid_ms", "  of which w16 poll = game code (ms)", "{:.2f}"),
    ("taskwait_real_ms", "SPU job wait, real (excl. w16) (ms)", "{:.2f}"),
    ("fence_ms", "RSX fence wait, main thread (ms)", "{:.2f}"),
    ("rcpu_ms", "Render thread CPU (ms)", "{:.2f}"),
    ("gpu_ms", "GPU (ms)", "{:.2f}"),
    ("fifo_wait_render_ms", "FIFO thread waiting on render (ms)", "{:.2f}"),
    ("main_bound_pct", "Frames bound by the main thread (%)", "{:.0f}"),
    ("rsx_bound_pct", "Frames bound by RSX side (%)", "{:.0f}"),
    ("gpuprof_ms", "GPU, GPUPROF timestamps (ms)", "{:.2f}"),
]
LOWER_IS_BETTER = {"frame_ms", "p99_ms", "guest_main_ms", "game_main_ms", "guest_wid_ms", "taskwait_real_ms", "taskwait_ms", "fence_ms", "rcpu_ms", "gpu_ms", "fifo_wait_render_ms", "gpuprof_ms"}


def aggregate(runs: list[dict]) -> dict:
    per = [run_metrics(r) for r in runs]
    keys = sorted({k for p in per for k in p})
    out = {}
    for k in keys:
        v = [p[k] for p in per if p.get(k) is not None]
        if not v:
            continue
        out[k] = {"mean": statistics.fmean(v), "sd": statistics.stdev(v) if len(v) > 1 else None, "n": len(v)}
    return out


def fmt(cell: dict | None, f: str) -> str:
    if not cell:
        return "-"
    s = f.format(cell["mean"])
    if cell["sd"] is not None:
        s += " ± " + f.format(cell["sd"])
    return s


def delta(a: dict | None, b: dict | None, key: str) -> str:
    if not a or not b or not a["mean"]:
        return ""
    d = 100.0 * (b["mean"] - a["mean"]) / abs(a["mean"])
    noise = ""
    if a["sd"] is not None and b["sd"] is not None:
        pooled = math.sqrt((a["sd"] ** 2 + b["sd"] ** 2) / 2)
        if abs(b["mean"] - a["mean"]) < 2 * pooled:
            noise = " (within noise)"
    better = (d < 0) if key in LOWER_IS_BETTER else (d > 0)
    return f"{d:+.1f}%{'' if noise or abs(d) < 0.05 else (' better' if better else ' worse')}{noise}"


def table(aggs: list[tuple[str, dict]]) -> list[list[str]]:
    head = ["Metric"] + [lab for lab, _ in aggs] + (["B vs A"] if len(aggs) == 2 else [])
    rows = [head]
    lane_keys = sorted({k for _, a in aggs for k in a if k.startswith("lane_w")},
                       key=lambda k: -max((a.get(k, {}) or {}).get("mean", 0) for _, a in aggs))[:6]
    spec = ROWS + [(k, f"SPU lane {k[5:-4]} busy (% of time)", "{:.0f}") for k in lane_keys]
    for key, label, f in spec:
        cells = [a.get(key) for _, a in aggs]
        if not any(cells):
            continue
        row = [label] + [fmt(c, f) for c in cells]
        if len(aggs) == 2:
            row.append(delta(cells[0], cells[1], key))
        rows.append(row)
    return rows


def to_md(rows: list[list[str]], notes: list[str]) -> str:
    out = ["| " + " | ".join(rows[0]) + " |", "|" + "---|" * len(rows[0])]
    out += ["| " + " | ".join(r) + " |" for r in rows[1:]]
    return "\n".join(out + [""] + notes) + "\n"


def expand(paths: list[str]) -> list[str]:
    out = []
    for p in paths:
        g = sorted(glob.glob(p))
        out += g if g else [p]
    return out


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--a", nargs="+", required=True)
    ap.add_argument("--b", nargs="+")
    ap.add_argument("--label-a", default="A")
    ap.add_argument("--label-b", default="B")
    ap.add_argument("--measure-seconds", type=float, default=None,
                    help="override the measurement length recorded in run.json")
    ap.add_argument("--guest-wids", default="16",
                    help="comma list of SPURS lanes whose job-wait time is main-thread game code (default 16; '' = none)")
    ap.add_argument("--md")
    ap.add_argument("--csv")
    ap.add_argument("--json")
    args = ap.parse_args(argv)
    global GUEST_WIDS
    GUEST_WIDS = {int(w) for w in args.guest_wids.split(",") if w.strip()}
    sides = [(args.label_a, expand(args.a))] + ([(args.label_b, expand(args.b))] if args.b else [])
    aggs = []
    notes = []
    for label, paths in sides:
        runs = [load_run(p, args.measure_seconds) for p in paths]
        empty = [r["source"] for r in runs if not r["framepct"]]
        if empty:
            notes.append(f"{label}: no [FRAMEPCT] windows in {', '.join(empty)} (PS3_TELEM=1 missing, or no gameplay reached)")
        runs = [r for r in runs if r["framepct"]]
        if not runs:
            print(f"budget: {label}: no usable runs", file=sys.stderr)
            return 1
        aggs.append((label, aggregate(runs)))
        scenes = sorted({r["run_meta"].get("scene", "?") for r in runs})
        notes.append(f"{label}: {len(runs)} run(s), scene {', '.join(scenes)}, "
                     f"{sum(len(r['framepct']) for r in runs)} windows of 300 frames")
    rows = table(aggs)
    md = to_md(rows, notes)
    if args.md:   # file first: a console that can't print "±" must not lose the table
        with open(args.md, "w", encoding="utf-8") as f:
            f.write(md)
    try:
        sys.stdout.reconfigure(errors="replace")
    except (AttributeError, ValueError):
        pass
    print(md)
    if args.csv:
        with open(args.csv, "w", newline="", encoding="utf-8") as f:
            csv.writer(f).writerows(rows)
    if args.json:
        with open(args.json, "w", encoding="utf-8") as f:
            json.dump({lab: a for lab, a in aggs}, f, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
