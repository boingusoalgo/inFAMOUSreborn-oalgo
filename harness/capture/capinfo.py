#!/usr/bin/env python3
"""Summarise ps3cap files: metadata, chunks and event counts.

    capinfo.py <file-or-folder>... [--events N]   (N = also list the first N events)
"""
from __future__ import annotations

import argparse
import collections
import glob
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ps3cap  # noqa: E402


def summarise(path: str, nev: int) -> str:
    cap = ps3cap.read(path)
    out = [path, "  meta: " + json.dumps(cap.meta, sort_keys=True)]
    for c in cap.chunks:
        out.append(f"  chunk {c.tag!r} {'out' if c.phase else 'in '} {len(c.data)} bytes")
    for c in cap.chunks:
        if c.tag != "EVTS":
            continue
        evs = list(ps3cap.parse_events(c.data))
        cnt = collections.Counter(e.name for e in evs)
        rb = sum(len(e.data) for e in evs if e.kind in (ps3cap.EV_READ, ps3cap.EV_ATOM_READ))
        wb = sum(len(e.data) for e in evs if e.kind in (ps3cap.EV_WRITE, ps3cap.EV_ATOM_WRITE))
        out.append(f"  events ({'out' if c.phase else 'in'}): {dict(cnt)}; {rb} bytes read, {wb} bytes written")
        for e in evs[:nev]:
            out.append(f"    {e.name:<10} ch/cmd 0x{e.ch:02X} ea 0x{e.ea:08X} size {len(e.data):5} value 0x{e.value:08X} flags {e.flags}")
    mem = cap.find("MEMS")
    if mem is not None:
        regs = list(ps3cap.parse_mems(mem.data))
        out.append(f"  memory: {len(regs)} regions, {sum(len(d) for _, d in regs)} bytes")
    return "\n".join(out)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("paths", nargs="+")
    ap.add_argument("--events", type=int, default=0)
    args = ap.parse_args(argv)
    files: list[str] = []
    for p in args.paths:
        files += sorted(glob.glob(os.path.join(p, "*.ps3cap"))) if os.path.isdir(p) else [p]
    rc = 0
    for f in files:
        try:
            print(summarise(f, args.events))
        except (OSError, ValueError) as e:
            print(f"capinfo: {f}: {e}", file=sys.stderr)
            rc = 2
    return rc


if __name__ == "__main__":
    sys.exit(main())
