#!/usr/bin/env python3
"""Names the functions in a game log's [PROF-FN] rows using the build's linker map.

  python prof_resolve.py <game.err.log> <inFamousRecomp.map> [table] [--top N] [--skip-windows N]

table is the sampled thread's name in the log: main, mainw (main thread inside job waits,
PS3_PROF_INWAIT=1), w3, task, ... (default main). All 10 s windows after the skipped ones are added
up, weighted by their sample counts. "dll" rows are time in system DLLs called from that function.
"""
import argparse
import bisect
import collections
import re


def load_map(path):
    syms = []
    base = 0x140000000
    row = re.compile(r"^\s*[0-9a-f]{4}:[0-9a-f]{8}\s+(\S+)\s+([0-9a-f]{16})\s")
    with open(path, "r", errors="replace") as f:
        for line in f:
            m = re.match(r"\s*Preferred load address is ([0-9a-fA-F]+)", line)
            if m:
                base = int(m.group(1), 16)
                continue
            m = row.match(line)
            if m:
                rva = int(m.group(2), 16) - base
                if 0 < rva < 0x40000000:
                    syms.append((rva, m.group(1)))
    syms.sort()
    return syms


def pretty(name):
    m = re.match(r"\?(\w+)@@", name)
    return m.group(1) if m else name


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("map")
    ap.add_argument("table", nargs="?", default="main")
    ap.add_argument("--top", type=int, default=40)
    ap.add_argument("--skip-windows", type=int, default=0)
    ap.add_argument("--pdb", metavar="EXE", help="name rows with the PDB of this exe (llvm-symbolizer) instead of "
                    "the map's nearest public symbol (statics and folded code get their real names)")
    ap.add_argument("--rip", action="store_true", help="with --pdb: also list the [PROF] rip rows by innermost "
                    "(inlined) function and source line")
    a = ap.parse_args()

    syms = load_map(a.map)
    addrs = [s[0] for s in syms]

    pdbnames = {}
    if a.pdb:
        import pdbsym
        want = set()
        with open(a.log, "r", errors="replace") as f:
            for line in f:
                m = re.match(r"^\[PROF-FN\] (\S+)\s+[\d.]+% fn ([0-9A-F]{8})", line)
                if m and m.group(1) == a.table:
                    want.add(int(m.group(2), 16))
        pdbnames = pdbsym.resolve(a.pdb, want)

    def name_of(rva):
        pn = pdbnames.get(rva)
        if pn and pn[0] not in ("??", ""):
            return pretty(pn[0])
        i = bisect.bisect_right(addrs, rva) - 1
        if i < 0:
            return "%08X" % rva
        return pretty(syms[i][1])

    row = re.compile(r"^\[PROF-FN\] (\S+)\s+([\d.]+)% fn ([0-9A-F]{8})( dll)?")
    end = re.compile(r"^\[PROF-FN\] (\S+): top rows cover ([\d.]+)% of (\d+) samples")
    head = re.compile(r"^\[PROF\] (\S+): (\d+) samples, ([\d.]+)% outside")
    tot = collections.Counter()
    pending = []
    samples = 0.0
    outside = 0.0
    windows = 0
    with open(a.log, "r", errors="replace") as f:
        for line in f:
            m = row.match(line)
            if m and m.group(1) == a.table:
                pending.append((int(m.group(3), 16), bool(m.group(4)), float(m.group(2))))
                continue
            m = head.match(line)
            if m and m.group(1) == a.table:
                cur_out = float(m.group(3))
                continue
            m = end.match(line)
            if m and m.group(1) == a.table:
                n = int(m.group(3))
                windows += 1
                if windows > a.skip_windows:
                    samples += n
                    for rva, dll, pct in pending:
                        tot[(name_of(rva), dll)] += pct * n / 100.0
                    try:
                        outside += cur_out * n / 100.0
                    except NameError:
                        pass
                pending = []
    if not samples:
        print("no [PROF-FN] rows for table '%s'" % a.table)
        return
    print("table %s: %d windows, %d samples, %.1f%% outside the exe" % (
        a.table, windows - a.skip_windows, samples, 100.0 * outside / samples))
    cov = 0.0
    for (name, dll), n in tot.most_common(a.top):
        cov += n
        print("%6.2f%%  %s%s" % (100.0 * n / samples, name, "  [in system DLLs]" if dll else ""))
    print("listed rows: %.1f%% of the samples" % (100.0 * cov / samples))
    if a.pdb and a.rip:
        rip_rows(a)


def rip_rows(a):
    """[PROF] <table> <pct>% rip <rva> rows (top RIPs per window), summed and named by innermost inlined function
    and line. The rows cover only each window's top RIPs, so this is a pointer to hot lines, not a full split."""
    import pdbsym
    rr = re.compile(r"^\[PROF\] (\S+)\s+([\d.]+)% rip ([0-9A-F]{8})")
    acc = collections.Counter()
    with open(a.log, "r", errors="replace") as f:
        for line in f:
            m = rr.match(line)
            if m and m.group(1) == a.table:
                acc[int(m.group(3), 16)] += float(m.group(2))
    names = pdbsym.resolve_inlined(a.pdb, acc.keys())
    by_line = collections.Counter(); by_fn = collections.Counter()
    for rva, p in acc.items():
        fn, fl, outer = names.get(rva, ("??", "?", "??"))
        by_line[(pretty(fn), fl, pretty(outer))] += p
        by_fn[(pretty(fn), pretty(outer))] += p
    tot = sum(acc.values()) or 1.0
    print("\nrip rows by innermost function (share of the listed rip rows):")
    for (fn, outer), p in by_fn.most_common(a.top):
        print("%6.2f%%  %s%s" % (100.0 * p / tot, fn, "" if fn == outer else "  (inlined in %s)" % outer))
    print("\nrip rows by source line:")
    for (fn, fl, outer), p in by_line.most_common(a.top):
        print("%6.2f%%  %s  %s" % (100.0 * p / tot, fl, fn))


if __name__ == "__main__":
    main()
