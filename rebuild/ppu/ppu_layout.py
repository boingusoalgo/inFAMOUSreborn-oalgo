#!/usr/bin/env python3
"""Function layout for the PPU translator, taken from the old port's lifter.

    python ppu_layout.py EBOOT.elf --functions EBOOT.functions.json --hle-stubs EBOOT.imports.json -o layout.json

The new translator does its own decoding and code generation, but it has to cut the program into
the same functions as the old port: the old runtime dispatches by function address, the two can
then be mixed function by function, and the tests compare one old function against one new one.
The old lifter decides the cuts in several passes (prologue scan, jump tables, import stubs,
entries in the middle of functions) that only exist as local state of its main(). This script
runs that main() with the same arguments as the installer and, instead of letting it write C,
saves what it decided:

  functions     [[start, end], ...]   every emitted function (widest extent per start)
  entries       [addr, ...]           prologue addresses; a branch to one is always a tail call
  jump_tables   {bctr_addr: [case, ...]}
  hle_stubs     {stub_addr: nid}
  toc           the single TOC value, or 0
  code_lo/hi    the executable window; branches outside it are treated as data
  fallthrough   {start: next}         where a function that runs off its end continues (0 = it stops)
  cs            {start: {snap: {reg: off or null}, restores: {addr: reg}}}
                the old port's callee-save snapshots: at entry it remembers the register (null) or
                the stack slot r1+off, and the listed `ld` instructions restore that value
                instead of loading from the stack
  keep_old      [start, ...]          functions the installer patched by hand (only with --installed)

--installed DIR points at an installed port's generated C (ppu_recomp_*.cpp). Functions whose text
there differs from what the lifter produces carry hand patches that call into the port's runtime;
the new translator leaves those to the old code.

Nothing in the old tool is changed.
"""
import argparse, json, os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.normpath(os.path.join(HERE, "..", "..", "ps3recomp", "tools"))


_DECL = re.compile(r"\s*uint64_t _cs_(\d+) = (?:ctx->gpr\[\d+\]|vm_read64\(ctx->gpr\[1\] \+ (-?(?:0x)?[0-9A-Fa-f]+)\));")
_REST = re.compile(r"\s*ctx->gpr\[(\d+)\] = _cs_\d+;")


def callee_saves(f):
    """The old lifter's callee-save snapshot decisions for one function (see lift_function)."""
    snap, restores = {}, {}
    addr = f.start_addr
    for line in f.body_lines:
        if line.rstrip().endswith(":"):
            continue
        m = _DECL.match(line)
        if m:
            snap[m.group(1)] = int(m.group(2), 0) if m.group(2) else None
            continue
        m = _REST.match(line)
        if m:
            restores[str(addr)] = int(m.group(1))
        addr += 4
    if snap and addr != f.end_addr:
        raise SystemExit(f"{f.name}: body lines do not match its instructions")
    return {"snap": snap, "restores": restores} if snap else None


def _norm(line):
    line = line.strip()
    line = re.sub(r"memcpy\(vm_base \+ \(uint32_t\)ea, (&ctx->vr\[\d+\]), 16\);",
                  r"ppu_stvx16((uint32_t)ea, \1);", line)
    line = line.replace("memset(vm_base + (uint32_t)ea, 0, 128);", "ppu_dcbz128((uint32_t)ea);")
    if "a_[16], r_[16]" in line:       # vsl/vslo: the installed text reads the shift count first
        line = "vsl " + " ".join(sorted(re.findall(r"vr\[\d+\]|>> 3|& 7u", line)))
    line = re.sub(r"/\*.*?\*/", "", line)
    return line.strip()


def patched_functions(funcs, directory):
    import glob
    installed, cur = {}, None
    for path in sorted(glob.glob(os.path.join(directory, "ppu_recomp_*.cpp"))):
        with open(path, encoding="latin-1") as fh:
            for line in fh:
                line = line.rstrip("\r\n")
                m = re.match(r"void func_([0-9A-F]{8})\(ppu_context\* ctx\) \{", line)
                if m:
                    cur = installed.setdefault(int(m.group(1), 16), [])
                elif line == "}":
                    cur = None
                elif cur is not None:
                    cur.append(_norm(line))
    if not installed:
        raise SystemExit(f"no generated functions found in {directory}")
    keep = []
    for f in funcs:
        mine = [_norm(l) for l in f.body_lines]
        theirs = installed.get(f.start_addr)
        if theirs is None or theirs[:len(mine)] != mine or len(theirs) - len(mine) > 1:
            keep.append(f.start_addr)
    return sorted(keep)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("elf")
    ap.add_argument("--functions", required=True)
    ap.add_argument("--hle-stubs", required=True)
    ap.add_argument("-o", "--out", required=True)
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 1)
    ap.add_argument("--installed", help="directory with the installed port's ppu_recomp_*.cpp")
    a = ap.parse_args()

    sys.path.insert(0, TOOLS)
    import ppu_lifter

    captured = {}

    def fake_header(self):
        captured["lifter"] = self
        return ""

    def fake_write(self, out_dir, base="ppu_recomp", **kw):
        return [os.path.join(out_dir, base + "_000.cpp")]

    ppu_lifter.PPULifter.emit_header = fake_header
    ppu_lifter.PPULifter.write_source_files = fake_write
    scratch = a.out + ".tmp"
    os.makedirs(scratch, exist_ok=True)
    sys.argv = ["ppu_lifter.py", a.elf, "--functions", a.functions, "--hle-stubs", a.hle_stubs,
                "--output", scratch, "--jobs", str(a.jobs)]
    ppu_lifter.main()
    L = captured["lifter"]
    funcs = L._emit_functions()
    by_addr = {f.start_addr: f for f in funcs}
    order = sorted(by_addr)
    out = {
        "functions": [[f.start_addr, f.end_addr] for f in sorted(funcs, key=lambda f: f.start_addr)],
        # where a function that runs off its end continues (0 = it halts), as the old emitter resolves it
        "fallthrough": {},
        "entries": sorted(L.function_entries),
        "jump_tables": {str(k): sorted(v) for k, v in sorted(L.jump_tables.items())},
        "hle_stubs": {str(k): v for k, v in sorted(L.hle_stub_nids.items())},
        "toc": L.toc_base,
        "code_lo": L.code_lo,
        "code_hi": L.code_hi if L.code_hi is not None else 0,
    }
    for i, s in enumerate(order):
        f = by_addr[s]
        if f.fallthrough_to:
            if f.fallthrough_to in by_addr:
                out["fallthrough"][str(s)] = f.fallthrough_to
            elif i + 1 < len(order) and order[i + 1] == f.fallthrough_to:
                out["fallthrough"][str(s)] = order[i + 1]
            else:
                out["fallthrough"][str(s)] = 0
    out["cs"] = {}
    for f in funcs:
        cs = callee_saves(f)
        if cs:
            out["cs"][str(f.start_addr)] = cs
    out["keep_old"] = patched_functions(funcs, a.installed) if a.installed else []
    with open(a.out, "w") as fh:
        json.dump(out, fh)
    try:
        os.remove(os.path.join(scratch, "ppu_recomp.h"))
        os.rmdir(scratch)
    except OSError:
        pass
    print(f"layout: {len(out['functions'])} functions, {len(out['jump_tables'])} jump tables, "
          f"{len(out['hle_stubs'])} import stubs, toc 0x{out['toc']:X}, "
          f"{len(out['cs'])} with callee-save snapshots, {len(out['keep_old'])} hand-patched")


if __name__ == "__main__":
    main()
