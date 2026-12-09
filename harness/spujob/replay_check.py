#!/usr/bin/env python3
"""The replay gate for SPU job captures.

    replay_check.py --install <inFamous install> --exe <capture build exe> --captures <folder> [--runs 2]

Runs every capture in the folder through the given build (PS3CAP_REPLAY: the game exe replays
the jobs and exits before the game starts), then checks each job:
  1. the replay returned to the policy module and had no divergences,
  2. replay 1 equals the live recording (registers, local store, written guest memory, mailboxes),
  3. replay 1 equals replay 2 (deterministic).
With the old port's capture build as --exe this is track A's gate ("each capture replays identically
on the old code twice"). With a new translator's build it is the correctness check for that build.

Writes <captures>/replay_report.json and prints one line per job. Exit status 0 = all passed.
--results-only skips running the exe and checks results already in the folder.
"""
from __future__ import annotations

import argparse
import glob
import json
import os
import subprocess
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "capture"))
import capdiff  # noqa: E402
import ps3cap  # noqa: E402


def launch_info(install: str) -> tuple[str, list[str], dict]:
    """cwd, args and env from installer/launch.txt (same rules as the launcher)"""
    def res(p: str) -> str:
        return p if os.path.isabs(p) else os.path.join(install, p)
    cwd, args, env = install, [], {}
    with open(os.path.join(install, "installer", "launch.txt"), encoding="utf-8") as f:
        for line in f:
            line = line.rstrip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            k, v = line.split("=", 1)
            if k == "cwd":
                cwd = res(v)
            elif k == "arg":
                args.append(res(v))
            elif k == "env" and "=" in v:
                a, b = v.split("=", 1)
                env[a] = b
    return cwd, args, env


def check(cap_path: str, runs: int, ignore: set[int]) -> dict:
    base = cap_path[:-len(".ps3cap")]
    results = [f"{base}.result{r}.ps3cap" for r in range(1, runs + 1)]
    out: dict = {"capture": os.path.basename(cap_path), "ok": False}
    missing = [r for r in results if not os.path.exists(r)]
    if missing:
        out["problem"] = f"no result file {os.path.basename(missing[0])} (replay crashed or was not run)"
        return out
    live = capdiff.end_state(ps3cap.read(cap_path), cap_path)
    states = [capdiff.end_state(ps3cap.read(r), r) for r in results]
    m1 = states[0]["meta"]
    out["external_changes"] = live["meta"].get("external_changes", 0)
    out["ended_at_return_pc"] = m1.get("ended_at_return_pc")
    out["divergences"] = m1.get("divergences")
    vs_live = capdiff.compare(live, states[0], ignore, 10)
    out["matches_live"] = vs_live["identical"]
    out["deterministic"] = all(capdiff.compare(states[0], s, ignore, 10)["identical"] for s in states[1:])
    out["ok"] = bool(m1.get("ended_at_return_pc", True)) and not m1.get("divergences") and out["matches_live"] and out["deterministic"]
    if not out["matches_live"]:
        out["vs_live"] = {k: vs_live[k] for k in ("regs", "ls", "mem_diff", "mem_only_a", "mem_only_b", "channel_writes", "divergences")}
    return out


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--captures", required=True)
    ap.add_argument("--install")
    ap.add_argument("--exe", help="the capture build's game exe (default: the one launch.txt names)")
    ap.add_argument("--runs", type=int, default=2)
    ap.add_argument("--ignore-regs", default="", help="registers not compared, e.g. 75-79")
    ap.add_argument("--results-only", action="store_true")
    ap.add_argument("--timeout", type=int, default=600)
    args = ap.parse_args(argv)
    caps = sorted(p for p in glob.glob(os.path.join(args.captures, "*.ps3cap")) if ".result" not in p)
    if not caps:
        print(f"replay_check: no captures in {args.captures}", file=sys.stderr)
        return 2
    if not args.results_only:
        if not args.install:
            print("replay_check: --install is needed to run the replay (or use --results-only)", file=sys.stderr)
            return 2
        cwd, gargs, env = launch_info(args.install)
        exe = args.exe
        if not exe:
            with open(os.path.join(args.install, "installer", "launch.txt"), encoding="utf-8") as f:
                exe = next(l.split("=", 1)[1].strip() for l in f if l.startswith("exe="))
            exe = exe if os.path.isabs(exe) else os.path.join(args.install, exe)
        e = dict(os.environ)
        e.update(env)
        e.update({"PS3CAP_REPLAY": os.path.abspath(args.captures), "PS3CAP_REPLAY_RUNS": str(args.runs)})
        log = os.path.join(args.captures, "replay.err.log")
        print(f"replaying {len(caps)} capture(s) x {args.runs} with {exe} (log: {log})")
        with open(log, "w") as lf:
            rc = subprocess.run([exe, *gargs], cwd=cwd, env=e, stdout=lf, stderr=subprocess.STDOUT, timeout=args.timeout).returncode
        print(f"replay exited with {rc}")
    ignore = capdiff.parse_regs(args.ignore_regs)
    report = [check(c, args.runs, ignore) for c in caps]
    for r in report:
        if r["ok"]:
            note = f" (live run had {r['external_changes']} externally changed bytes)" if r.get("external_changes") else ""
            print(f"PASS {r['capture']}{note}")
        else:
            why = r.get("problem") or ", ".join(k for k, bad in (
                ("did not return to the policy module", r.get("ended_at_return_pc") is False),
                (f"{r.get('divergences')} divergences", bool(r.get("divergences"))),
                ("differs from the live run", r.get("matches_live") is False),
                ("not deterministic", r.get("deterministic") is False)) if bad)
            print(f"FAIL {r['capture']}: {why}")
    npass = sum(r["ok"] for r in report)
    print(f"{npass} of {len(report)} jobs pass")
    with open(os.path.join(args.captures, "replay_report.json"), "w", encoding="utf-8") as f:
        json.dump(report, f, indent=1)
    return 0 if npass == len(report) else 1


if __name__ == "__main__":
    sys.exit(main())
