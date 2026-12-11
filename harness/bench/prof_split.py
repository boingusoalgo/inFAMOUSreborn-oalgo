#!/usr/bin/env python3
"""Main-thread profile split: where the main guest thread's time goes, in buckets, as % and ms/frame.

  python prof_split.py <game.err.log or run dir>... --map <inFamousRecomp.map> [--table main] [--top 30]
                       [--measure-seconds S] [--md out.md]

The time window defaults to run.json's measure_seconds (else 120 s), as budget.py does, so boot and
loading windows are left out.

Needs a run with PS3_PROF_MAIN=1 (profile mainprof; PS3_PROF_FN_ROWS=all so every function is listed,
otherwise the unlisted tail is shown as its own bucket). Several logs are added up, weighted by samples.
Rows are resolved with the linker map; the map's object column tells new PPU translator code
(ppu2_*.obj) from the old lifted C (ppu_recomp_*.obj).

Buckets:
  guest PPU2         translated guest functions compiled from the new PPU translator (ppu2_* objects)
  guest old C        func_XXXXXXXX from the old generated C (ppu_recomp_* objects)
  dispatch           indirect calls, HLE call gates, thunks
  memory/atomics     vm_*, lockline, reservations (lwarx/stwcx), SPU coherence helpers
  sync/waits         job waits (taskwait), sleeps, events, mutexes, semaphores
  HLE libraries      cell*, sys_*, gcm, sce* (game-facing library code)
  telemetry/profiler the bench's own counters and samplers (telem*, prof_*, dep_note*)
  other runtime      everything else in the exe
  unresolved         rows whose address lands on data in the map (not a function)
  system DLLs        "dll" rows: time inside Windows DLLs called from a function (not a wait)
  unlisted           rows the runtime did not print (only without PS3_PROF_FN_ROWS=all)

ms/frame = share of samples x mean frame time from [FRAMEPCT] (the sampler runs the whole time).
With --table mainw (PS3_PROF_INWAIT=1: samples taken inside job waits, i.e. the w16 poll chain) the
ms/frame use the mainw/main sample ratio per window.
"""
from __future__ import annotations

import argparse
import bisect
import collections
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import parse_log  # noqa: E402

BUCKETS = ["guest PPU2", "guest old C", "dispatch", "memory/atomics", "sync/waits", "HLE libraries",
           "telemetry/profiler", "other runtime", "system DLLs", "unresolved", "unlisted"]
RE_TELEM = re.compile(r"telem|_prof_|^prof_|dep_note|laneprof|framepct|rfbound|gpuprof", re.I)
RE_WAIT = re.compile(r"taskwait|task_wait|usleep|sleep|yield|event|mutex|cond|sema|lwmutex|rwlock|wait|park|spin",
                     re.I)
RE_DISPATCH = re.compile(r"indirect_call|hle_call|dispatch|thunk|trampoline|icall|lookup_func|call_import", re.I)
RE_MEM = re.compile(r"^vm_|lockline|reserv|lwarx|ldarx|stwcx|stdcx|spu_coh|getllar|putllc|atomic|memcpy|memset|memmove",
                    re.I)
RE_HLE = re.compile(r"^(cell|_?sys_|gcm|sce|_cell|rsx_)|_gcm_", re.I)


def load_map(path):
    syms = []
    base = 0x140000000
    row = re.compile(r"^\s*([0-9a-f]{4}):[0-9a-f]{8}\s+(\S+)\s+([0-9a-f]{16})\s+(.*)$")
    with open(path, "r", errors="replace") as f:
        for line in f:
            m = re.match(r"\s*Preferred load address is ([0-9a-fA-F]+)", line)
            if m:
                base = int(m.group(1), 16)
                continue
            m = row.match(line)
            if m:
                rva = int(m.group(3), 16) - base
                if 0 < rva < 0x40000000:
                    rest = m.group(4).split()
                    # section 0001 = code; a row landing on data (strings, globals) is not a real function
                    syms.append((rva, m.group(2), rest[-1] if rest else "", m.group(1) == "0001"))
    syms.sort()
    return syms


def pretty(name):
    m = re.match(r"\?(\w+)@@", name)
    return m.group(1) if m else name


def bucket(name: str, obj: str, dll: bool, code: bool = True) -> str:
    o = obj.lower()
    if not code:
        # the sampler keys some dll rows by the wait's own data (s_tw_event_gen in the task wait):
        # those are waits, not unknown code
        return "sync/waits" if re.match(r"[sg]_tw", name) else "unresolved"
    if dll:
        return "sync/waits" if RE_WAIT.search(name) else "system DLLs"
    if "ppu2" in o:
        return "guest PPU2"
    if name.startswith("func_") or "ppu_recomp" in o:
        return "guest old C"
    if RE_TELEM.search(name):
        return "telemetry/profiler"
    if RE_WAIT.search(name):
        return "sync/waits"
    if RE_DISPATCH.search(name):
        return "dispatch"
    if RE_MEM.search(name):
        return "memory/atomics"
    if RE_HLE.search(name):
        return "HLE libraries"
    return "other runtime"


RE_ROW = re.compile(r"^\[PROF-FN\] (\S+)\s+([\d.]+)% fn ([0-9A-F]{8})( dll)?")
RE_END = re.compile(r"^\[PROF-FN\] (\S+): top rows cover ([\d.]+)% of (\d+) samples")


def log_path(p):
    if os.path.isdir(p):
        for n in ("game.err.log", "play.err.log"):
            if os.path.exists(os.path.join(p, n)):
                return os.path.join(p, n)
        raise SystemExit(f"{p}: no game.err.log")
    return p


def read_windows(path: str):
    """per 10 s window and table: (samples, [(rva, dll, pct)])"""
    wins: dict[str, list] = collections.defaultdict(list)
    pending: dict[str, list] = collections.defaultdict(list)
    with open(path, "r", errors="replace") as f:
        for line in f:
            m = RE_ROW.match(line)
            if m:
                pending[m.group(1)].append((int(m.group(3), 16), bool(m.group(4)), float(m.group(2))))
                continue
            m = RE_END.match(line)
            if m:
                t = m.group(1)
                wins[t].append((int(m.group(3)), pending[t]))
                pending[t] = []
    return wins


def frame_ms(path: str, seconds: float) -> float | None:
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        res = parse_log.trim_to_measurement(parse_log.parse_lines(f), seconds)
    fps = [x["fps"] for x in res["framepct"] if x["fps"]]
    return sum(1000.0 / x for x in fps) / len(fps) if fps else None


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("logs", nargs="+")
    ap.add_argument("--map", required=True)
    ap.add_argument("--table", default="main")
    ap.add_argument("--top", type=int, default=30)
    ap.add_argument("--measure-seconds", type=float, default=None,
                    help="keep only the last S seconds of windows (default: run.json's measure_seconds, "
                         "else 120; 0 = every window incl. boot and loading)")
    ap.add_argument("--md")
    ap.add_argument("--pdb", metavar="EXE",
                    help="name rows with the PDB of this exe (llvm-symbolizer) instead of the map's nearest public "
                         "symbol; needs a build with debug info. The map still gives the object (PPU2 vs old C)")
    a = ap.parse_args(argv)

    syms = load_map(a.map)
    addrs = [s[0] for s in syms]

    def map_resolve(rva):
        i = bisect.bisect_right(addrs, rva) - 1
        return (pretty(syms[i][1]), syms[i][2], syms[i][3]) if i >= 0 else ("%08X" % rva, "", False)

    pdbnames: dict = {}
    if a.pdb:
        import pdbsym
        want = set()
        for p in a.logs:
            for n, rows in read_windows(log_path(p)).get(a.table, []):
                want.update(rva for rva, _dll, _pct in rows)
        pdbnames = pdbsym.resolve(a.pdb, want)

    def resolve(rva):
        name, obj, code = map_resolve(rva)
        pn = pdbnames.get(rva)
        if pn and pn[0] not in ("??", ""):
            if pretty(pn[0]) != name:
                obj = os.path.splitext(os.path.basename(pn[1].split(":")[0]))[0] + ".obj"
            return (pretty(pn[0]), obj, True)
        return (name, obj, code)

    btot = collections.Counter()     # bucket -> ms/frame (weighted sum)
    bpct = collections.Counter()     # bucket -> samples
    fns: dict[str, collections.Counter] = collections.defaultdict(collections.Counter)
    total_samples = 0.0
    total_ms_w = 0.0
    nruns = 0
    for p in a.logs:
        path = log_path(p)
        wins = read_windows(path)
        tw = wins.get(a.table, [])
        secs = a.measure_seconds
        if secs is None:
            secs = 120.0
            rj = os.path.join(os.path.dirname(path), "run.json")
            if os.path.exists(rj):
                with open(rj, encoding="utf-8-sig") as f:
                    secs = float(json.load(f).get("measure_seconds", 0) or 120.0)
        if secs > 0:
            tw = tw[-max(1, int(secs // 10)):]
        if not tw:
            print(f"{path}: no [PROF-FN] {a.table} rows", file=sys.stderr)
            continue
        fm = frame_ms(path, secs)
        if fm is None:
            print(f"{path}: no [FRAMEPCT] windows (PS3_TELEM=1 missing)", file=sys.stderr)
            continue
        main_w = wins.get("main", [])[-len(tw):] if a.table != "main" else tw
        nruns += 1
        for i, (n, rows) in enumerate(tw):
            # this table's share of the main thread's time in this window
            share = 1.0
            if a.table != "main" and i < len(main_w) and main_w[i][0]:
                share = n / main_w[i][0]
            listed = 0.0
            for rva, dll, pct in rows:
                name, obj, code = resolve(rva)
                b = bucket(name, obj, dll, code)
                s = pct * n / 100.0
                listed += pct
                bpct[b] += s
                btot[b] += pct / 100.0 * share * fm
                fns[b][name + (" [dll]" if dll else "")] += s
            rest = max(0.0, 100.0 - listed)
            bpct["unlisted"] += rest * n / 100.0
            btot["unlisted"] += rest / 100.0 * share * fm
            total_samples += n
            total_ms_w += 1
    if not total_samples:
        print("no usable runs", file=sys.stderr)
        return 1
    out = [f"Main-thread profile split, table '{a.table}': {nruns} run(s), {int(total_ms_w)} windows, "
           f"{int(total_samples)} samples", "",
           "| Bucket | % of samples | ms/frame |", "|---|---|---|"]
    for b in BUCKETS:
        if bpct[b] <= 0:
            continue
        out.append(f"| {b} | {100.0 * bpct[b] / total_samples:.1f} | {btot[b] / total_ms_w:.2f} |")
    out.append(f"| total | 100.0 | {sum(btot.values()) / total_ms_w:.2f} |")
    for b in BUCKETS:
        if not fns.get(b):
            continue
        out += ["", f"Top {a.top} in {b}:"]
        for name, s in fns[b].most_common(a.top):
            out.append(f"  {100.0 * s / total_samples:6.2f}%  {name}")
    text = "\n".join(out) + "\n"
    print(text)
    if a.md:
        with open(a.md, "w", encoding="utf-8") as f:
            f.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
