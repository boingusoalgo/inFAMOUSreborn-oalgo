#!/usr/bin/env python3
"""Turn a game log (play.err.log or a bench run's game.err.log) into JSON.

    parse_log.py <log> [--out run.json] [--measure-seconds S]

Reads the telemetry lines the old port already prints (see harness/bench/profiles/*.env for the
switches): [FRAMEPCT], [FRAME78], [RFBOUND], [GPUPROF], [LANEPROF], [PERF], [ABFPS], [TELEM],
[SPURS-TELEM], [SPIKE]. Lines it does not know are counted by tag and otherwise ignored, so the
parser keeps working when new telemetry is added.

--measure-seconds keeps only the [FRAMEPCT]/[RFBOUND] windows inside the last S seconds of the
run (the bench runner stops the game at the end of the measurement, so the tail is the
measurement and the head is loading and warm-up).
"""
from __future__ import annotations

import argparse
import collections
import json
import re
import sys

NUM = r"(-?[0-9]+(?:\.[0-9]+)?)"
HEX = r"(0x[0-9A-Fa-f]+)"

RE_FRAMEPCT = re.compile(
    rf"\[FRAMEPCT\] t={NUM} 300 frames: avg {NUM} fps, p50 {NUM} ms, p99 {NUM} ms, 1% low {NUM} fps, 0\.1% low {NUM} fps,"
    rf" >20ms {NUM}, >25ms {NUM}, >33ms {NUM}, worst {NUM} ms \| >25ms by:(.*?) \| abx {HEX}"
    rf"(?: \| means ms: gpu {NUM} rcpu {NUM} \(pso {NUM} tex {NUM}\) idle {NUM} fifo-wait-render {NUM} vs {NUM} io-main {NUM} tw\(all\) {NUM}"
    rf" guest-max-gap {NUM} fios\(all\) {NUM} fs\(all\) {NUM}, guest fps {NUM})?")
FRAMEPCT_KEYS = ["t", "fps", "p50_ms", "p99_ms", "low1_fps", "low01_fps", "n_gt20", "n_gt25", "n_gt33", "worst_ms",
                 "slow_by", "abx", "gpu_ms", "rcpu_ms", "pso_ms", "tex_ms", "render_idle_ms", "fifo_wait_render_ms", "vs_ms",
                 "io_main_ms", "taskwait_all_ms", "guest_max_gap_ms", "fios_all_ms", "fs_all_ms", "guest_fps"]
RE_FRAMEPCT_RUN = re.compile(
    rf"\[FRAMEPCT\] run t={NUM}: {NUM} frames, avg {NUM} fps, p50 {NUM} ms, p99 {NUM} ms, 1% low {NUM} fps, 0\.1% low {NUM} fps, worst {NUM} ms,")
FRAMEPCT_RUN_KEYS = ["t", "frames", "fps", "p50_ms", "p99_ms", "low1_fps", "low01_fps", "worst_ms"]
RE_FRAME78 = re.compile(
    rf"\[FRAME78\] 300 world frames: {NUM} fps, mean {NUM} ms, p95 [<>=]+{NUM} ms, render CPU {NUM} ms, GPU wait {NUM} ms,"
    rf" SRV writes {NUM}/frame, depth conversions {NUM}/frame")
FRAME78_KEYS = ["fps", "mean_ms", "p95_ms", "render_cpu_ms", "gpu_wait_ms", "srv_writes", "depth_conversions"]
RE_RFBOUND = re.compile(
    rf"\[RFBOUND\] v243C 300 world frames: main-bound {NUM} \| rsx-direct {NUM} \| fifo-walk {NUM} \| rf-saturated {NUM} \| means ms: frame {NUM}"
    rf" fence {NUM} \(walk {NUM} rf {NUM} gpu {NUM} other {NUM}\) fifo-wait rf {NUM} gpu {NUM} \| rf exec {NUM} gpuwait {NUM} idle {NUM}"
    rf" \| tw\(all\) {NUM} \| abx {HEX} phase {NUM}")
RFBOUND_KEYS = ["main_bound", "rsx_direct", "fifo_walk", "rf_saturated", "frame_ms", "fence_ms", "fence_walk_ms", "fence_rf_ms",
                "fence_gpu_ms", "fence_other_ms", "fifo_wait_rf_ms", "fifo_wait_gpu_ms", "rf_exec_ms", "rf_gpuwait_ms", "rf_idle_ms",
                "taskwait_all_ms", "abx", "phase"]
RE_GPUPROF_HEAD = re.compile(rf"\[GPUPROF\] last {NUM} frames: GPU {NUM} ms/frame")
RE_GPUPROF_PASS = re.compile(rf"\[GPUPROF\]\s+{NUM} ms/frame\s+{NUM} passes/frame\s+(.*)$")
RE_LANEPROF = re.compile(
    rf"\[LANEPROF\] w{NUM}: {NUM} runs \({NUM} busy\), lane time {NUM} ms \(busy runs {NUM} ms, {NUM} us/busy run\) \|(.*?)"
    rf"\| lifted\+dispatch {NUM}% \| during PPU taskwait {NUM} ms \| getllar {NUM}k \({NUM}% re-polls")
RE_LANE_CAT = re.compile(rf"(\w+) {NUM}%/{NUM}k")
RE_PERF = re.compile(
    rf"\[PERF\] {NUM} fps \| tex {NUM}s \({NUM}%, {NUM} calls\) \| vtx {NUM}s \({NUM}%, {NUM}k verts, {NUM}k converted, {NUM}k mt\)"
    rf" \| render_frame {NUM}s \({NUM}%\) \| prepass {NUM}s \({NUM}%\) \[srv {NUM}s {NUM}% \| pso {NUM}s {NUM}% {NUM} calls {NUM} MISS {NUM}KB hashed\]"
    rf" \| guest {NUM}s \({NUM}%\)")
PERF_KEYS = ["fps", "tex_s", "tex_pct", "tex_calls", "vtx_s", "vtx_pct", "verts_k", "converted_k", "mt_k", "render_frame_s",
             "render_frame_pct", "prepass_s", "prepass_pct", "srv_s", "srv_pct", "pso_s", "pso_pct", "pso_calls", "pso_miss",
             "pso_hashed_kb", "guest_s", "guest_pct"]
RE_ABFPS = re.compile(rf"\[ABFPS\] phase {NUM} x {HEX}: {NUM} world frames, {NUM} fps, mean {NUM} ms, {NUM} frames > 50 ms")
RE_TELEM = re.compile(rf"\[TELEM\]\s+tid\s+{NUM}:\s+{NUM}% in syscalls")
RE_SPURS_TELEM = re.compile(rf"\[SPURS-TELEM\] \"(.*?)\" part {NUM} hosttid {NUM}: work passes {NUM}%, empty passes {NUM}%, asleep {NUM}%")
RE_SPIKE = re.compile(rf"\[SPIKE\] t={NUM} {NUM} ms -> (\S+)")
RE_TWTHR = re.compile(rf"\[TWTHR\] host tid {NUM} \(guest tid {NUM}\): {NUM} ms waiting:(.*?)(?:\(abx|$)")
RE_TWTHR_W = re.compile(rf"w{NUM} {NUM} ms/{NUM}")
RE_PCORE_MAIN = re.compile(r"\[PCORE\] main guest thread \(hosttid ([0-9]+)\)")
RE_TAG = re.compile(r"^\s*\[([A-Z0-9_+-]+)\]")
RE_CPU = re.compile(r"\[CPU\] (.*)$")


def num(s: str | None):
    if s is None:
        return None
    if s.startswith(("0x", "0X")):
        return int(s, 16)
    f = float(s)
    return int(f) if f.is_integer() and "." not in s else f


def to_dict(keys: list[str], groups: tuple) -> dict:
    out = {}
    for k, g in zip(keys, groups):
        if k in ("slow_by",):
            out[k] = (g or "").strip()
        else:
            out[k] = num(g)
    return out


def parse_lines(lines) -> dict:
    res: dict = {"framepct": [], "framepct_run": [], "frame78": [], "rfbound": [], "gpuprof": [], "laneprof": [],
                 "perf": [], "abfps": [], "telem": [], "spurs_telem": [], "spikes": [], "cpu": [], "twthr": [],
                 "main_hosttid": None, "tags": {}}
    tags: collections.Counter = collections.Counter()
    lane_window = 0
    last_lane_w = 99
    gp = None
    for raw in lines:
        line = raw.rstrip("\r\n")
        mt = RE_TAG.match(line)
        if not mt:
            continue
        tag = mt.group(1)
        tags[tag] += 1
        if tag == "FRAMEPCT":
            m = RE_FRAMEPCT_RUN.search(line)
            if m:
                res["framepct_run"].append(to_dict(FRAMEPCT_RUN_KEYS, m.groups()))
                continue
            m = RE_FRAMEPCT.search(line)
            if m:
                res["framepct"].append(to_dict(FRAMEPCT_KEYS, m.groups()))
        elif tag == "FRAME78":
            m = RE_FRAME78.search(line)
            if m:
                res["frame78"].append(to_dict(FRAME78_KEYS, m.groups()))
        elif tag == "RFBOUND":
            m = RE_RFBOUND.search(line)
            if m:
                d = to_dict(RFBOUND_KEYS, m.groups())
                d["index"] = len(res["rfbound"])
                res["rfbound"].append(d)
        elif tag == "GPUPROF":
            m = RE_GPUPROF_HEAD.search(line)
            if m:
                gp = {"frames": num(m.group(1)), "gpu_ms": num(m.group(2)), "passes": []}
                res["gpuprof"].append(gp)
                continue
            m = RE_GPUPROF_PASS.search(line)
            if m and gp is not None:
                gp["passes"].append({"ms": num(m.group(1)), "per_frame": num(m.group(2)), "name": m.group(3).strip()})
        elif tag == "LANEPROF":
            m = RE_LANEPROF.search(line)
            if m:
                g = m.groups()
                w = int(num(g[0]))
                if w <= last_lane_w:   # lanes print in ascending order once per 10 s window
                    lane_window += 1
                last_lane_w = w
                res["laneprof"].append({
                    "window": lane_window, "w": w, "runs": num(g[1]), "busy": num(g[2]), "lane_ms": num(g[3]),
                    "busy_ms": num(g[4]), "us_per_busy": num(g[5]),
                    "cats": {c: num(p) for c, p, _ in RE_LANE_CAT.findall(g[6])},
                    "lifted_pct": num(g[7]), "taskwait_ms": num(g[8]), "getllar_k": num(g[9]), "repoll_pct": num(g[10])})
        elif tag == "TWTHR":   # main-thread wait split by wid, one line per waiting thread per 10 s window
            m = RE_TWTHR.search(line)
            if m:
                g = m.groups()
                res["twthr"].append({"tid": int(num(g[0])), "total_ms": num(g[2]),
                                     "w": {int(num(k)): num(ms) for k, ms, _ in RE_TWTHR_W.findall(g[3])}})
        elif tag == "PCORE" and res["main_hosttid"] is None:
            m = RE_PCORE_MAIN.search(line)
            if m:
                res["main_hosttid"] = int(m.group(1))
        elif tag == "PERF":
            m = RE_PERF.search(line)
            if m:
                res["perf"].append(to_dict(PERF_KEYS, m.groups()))
        elif tag == "ABFPS":
            m = RE_ABFPS.search(line)
            if m:
                g = m.groups()
                res["abfps"].append({"phase": num(g[0]), "abx": num(g[1]), "frames": num(g[2]), "fps": num(g[3]),
                                     "mean_ms": num(g[4]), "n_gt50": num(g[5])})
        elif tag == "TELEM":
            m = RE_TELEM.search(line)
            if m:
                res["telem"].append({"tid": num(m.group(1)), "syscall_pct": num(m.group(2))})
        elif tag == "SPURS-TELEM":
            m = RE_SPURS_TELEM.search(line)
            if m:
                g = m.groups()
                res["spurs_telem"].append({"name": g[0], "part": num(g[1]), "work_pct": num(g[3]), "empty_pct": num(g[4]),
                                           "asleep_pct": num(g[5])})
        elif tag == "SPIKE":
            m = RE_SPIKE.search(line)
            if m:
                res["spikes"].append({"t": num(m.group(1)), "ms": num(m.group(2)), "by": m.group(3)})
        elif tag == "CPU":
            m = RE_CPU.search(line)
            if m:
                res["cpu"].append(m.group(1))
    res["tags"] = dict(tags)
    return res


def trim_to_measurement(res: dict, seconds: float) -> dict:
    """keep the windows of the last `seconds` of the run ([FRAMEPCT] carry t; [RFBOUND] is matched by count)"""
    w = res["framepct"]
    if not w or seconds <= 0:
        return res
    t_end = w[-1]["t"]
    keep = [x for x in w if x["t"] >= t_end - seconds]
    dropped = len(w) - len(keep)
    res["framepct"] = keep
    if res["rfbound"]:   # one [RFBOUND] per [FRAMEPCT] window when both are on; keep the same tail
        res["rfbound"] = res["rfbound"][-len(keep):] if keep else []
    if res["laneprof"]:  # 10 s windows
        nwin = max(1, int(seconds // 10))
        last = res["laneprof"][-1]["window"]
        res["laneprof"] = [x for x in res["laneprof"] if x["window"] > last - nwin]
    if res["gpuprof"]:
        res["gpuprof"] = res["gpuprof"][-max(1, len(keep)):]
    if res.get("twthr"):   # 10 s windows, one line per waiting thread: keep each thread's last windows
        nwin = max(1, int(seconds // 10))
        out = []
        for tid in {x["tid"] for x in res["twthr"]}:
            out += [x for x in res["twthr"] if x["tid"] == tid][-nwin:]
        res["twthr"] = out
    res["trim"] = {"measure_seconds": seconds, "framepct_windows_dropped": dropped}
    return res


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("log")
    ap.add_argument("--out")
    ap.add_argument("--measure-seconds", type=float, default=0.0)
    args = ap.parse_args(argv)
    with open(args.log, "r", encoding="utf-8", errors="replace") as f:
        res = parse_lines(f)
    res["source"] = args.log
    res = trim_to_measurement(res, args.measure_seconds)
    txt = json.dumps(res, indent=1)
    if args.out:
        with open(args.out, "w", encoding="utf-8") as f:
            f.write(txt)
    else:
        print(txt)
    if not res["framepct"]:
        print("parse_log: no [FRAMEPCT] windows (was PS3_TELEM=1 set, and did the run reach gameplay?)", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
