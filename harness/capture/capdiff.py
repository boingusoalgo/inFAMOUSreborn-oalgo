#!/usr/bin/env python3
"""Compare the end state of two SPU job captures or replay results.

    capdiff.py <a.ps3cap> <b.ps3cap> [--ignore-regs 0,1,75-79] [--max 20] [--json report.json]

Each side can be a capture (spu_job: its output phase is what the live game produced) or a replay
result (spu_job_result). Compared: the 128 registers, local store, every guest byte the job wrote
(final values), and the values written to external channels (mailboxes), in order.
A replay result that reports divergences (reads outside the capture, unused or missing channel
values) fails as well, because its end state is not trustworthy.

Exit status: 0 identical, 1 different, 2 error.
"""
from __future__ import annotations

import argparse
import json
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ps3cap  # noqa: E402


def parse_regs(spec: str) -> set[int]:
    out: set[int] = set()
    for part in filter(None, (p.strip() for p in spec.split(","))):
        if "-" in part:
            a, b = part.split("-", 1)
            out.update(range(int(a), int(b) + 1))
        else:
            out.add(int(part))
    return out


def ranges(addrs: list[int]) -> list[tuple[int, int]]:
    """sorted addresses -> [(start, length)] of contiguous runs"""
    out: list[tuple[int, int]] = []
    for a in addrs:
        if out and a == out[-1][0] + out[-1][1]:
            out[-1] = (out[-1][0], out[-1][1] + 1)
        else:
            out.append((a, 1))
    return out


def reg_words(raw: bytes, r: int) -> str:
    w = struct.unpack_from("<4I", raw, r * 16)
    return " ".join(f"{x:08X}" for x in w)


def end_state(cap: ps3cap.Capture, name: str) -> dict:
    gpr = cap.find("SPUR", ps3cap.PHASE_OUT)
    ls = cap.find("LS  ", ps3cap.PHASE_OUT)
    if gpr is None or ls is None:
        raise ValueError(f"{name}: no output-phase SPUR/LS chunk (is this an SPU job capture or result?)")
    chw = [(e.ch, e.value) for c in cap.chunks if c.tag == "EVTS"
           for e in ps3cap.parse_events(c.data) if e.kind == ps3cap.EV_CH_WRITE]
    return {"meta": cap.meta, "gpr": gpr.data, "ls": ls.data,
            "mem": ps3cap.mems_to_bytemap(cap.mems(ps3cap.PHASE_OUT)), "chw": chw}


def compare(a: dict, b: dict, ignore: set[int], limit: int) -> dict:
    rep: dict = {"identical": True, "regs": [], "ls": [], "mem_diff": [], "mem_only_a": [], "mem_only_b": [],
                 "channel_writes": None, "divergences": {}}
    for side, st in (("a", a), ("b", b)):
        d = int(st["meta"].get("divergences", 0) or 0)
        if d:
            rep["divergences"][side] = {k: st["meta"].get(k) for k in
                                        ("divergences", "divergent_read_bytes", "divergent_channel_reads", "divergent_atomics")}
            rep["identical"] = False
    for r in range(128):
        if r in ignore:
            continue
        if a["gpr"][r * 16:(r + 1) * 16] != b["gpr"][r * 16:(r + 1) * 16]:
            rep["regs"].append({"reg": r, "a": reg_words(a["gpr"], r), "b": reg_words(b["gpr"], r)})
    la, lb = a["ls"], b["ls"]
    if la != lb:
        diff = [i for i in range(len(la)) if la[i] != lb[i]]
        rep["ls_bytes"] = len(diff)
        rep["ls"] = [{"lsa": s, "len": n, "a": la[s:s + min(n, 16)].hex(), "b": lb[s:s + min(n, 16)].hex()}
                     for s, n in ranges(diff)[:limit]]
    ma, mb = a["mem"], b["mem"]
    both = sorted(set(ma) & set(mb))
    rep["mem_diff"] = [{"ea": s, "len": n} for s, n in ranges([x for x in both if ma[x] != mb[x]])][:limit]
    rep["mem_only_a"] = [{"ea": s, "len": n} for s, n in ranges(sorted(set(ma) - set(mb)))][:limit]
    rep["mem_only_b"] = [{"ea": s, "len": n} for s, n in ranges(sorted(set(mb) - set(ma)))][:limit]
    if a["chw"] != b["chw"]:
        rep["channel_writes"] = {"a": a["chw"][:limit], "b": b["chw"][:limit]}
    if rep["regs"] or rep["ls"] or rep["mem_diff"] or rep["mem_only_a"] or rep["mem_only_b"] or rep["channel_writes"]:
        rep["identical"] = False
    rep["mem_bytes_written"] = {"a": len(ma), "b": len(mb)}
    return rep


def render(rep: dict, na: str, nb: str) -> str:
    out = [f"A = {na}", f"B = {nb}"]
    if rep["identical"]:
        out.append(f"IDENTICAL: registers, local store, {rep['mem_bytes_written']['a']} written guest bytes, channel writes")
        return "\n".join(out)
    out.append("DIFFERENT")
    for side, d in rep["divergences"].items():
        out.append(f"  {side.upper()} diverged during replay: {d}")
    for r in rep["regs"]:
        out.append(f"  r{r['reg']:<3} A {r['a']}   B {r['b']}")
    if rep["ls"]:
        out.append(f"  local store: {rep.get('ls_bytes', 0)} bytes differ")
        for x in rep["ls"]:
            out.append(f"    LS 0x{x['lsa']:05X} +{x['len']}: A {x['a']} B {x['b']}")
    for key, label in (("mem_diff", "guest memory written by both, different values"),
                       ("mem_only_a", "guest memory written only by A"), ("mem_only_b", "guest memory written only by B")):
        if rep[key]:
            out.append(f"  {label}:")
            out += [f"    0x{x['ea']:08X} +{x['len']}" for x in rep[key]]
    if rep["channel_writes"]:
        out.append(f"  channel writes differ: A {rep['channel_writes']['a']} B {rep['channel_writes']['b']}")
    return "\n".join(out)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("a")
    ap.add_argument("b")
    ap.add_argument("--ignore-regs", default="", help="registers to skip, e.g. 75-79 (scratch registers)")
    ap.add_argument("--max", type=int, default=20, help="ranges to list per category")
    ap.add_argument("--json", help="also write the report as JSON")
    args = ap.parse_args(argv)
    try:
        a = end_state(ps3cap.read(args.a), args.a)
        b = end_state(ps3cap.read(args.b), args.b)
    except (OSError, ValueError) as e:
        print(f"capdiff: {e}", file=sys.stderr)
        return 2
    rep = compare(a, b, parse_regs(args.ignore_regs), args.max)
    print(render(rep, args.a, args.b))
    if args.json:
        with open(args.json, "w", encoding="utf-8") as f:
            json.dump(rep, f, indent=1)
    return 0 if rep["identical"] else 1


if __name__ == "__main__":
    sys.exit(main())
