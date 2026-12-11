#!/usr/bin/env python3
"""Name exe RVAs with the build's PDB (llvm-symbolizer), for prof_resolve.py / prof_split.py --pdb.

The linker map lists public symbols only, so a sample in a static function, or in code the linker
folded (ICF), is credited to the nearest public symbol below it: in a PGO build "spu_wrch" then
covers about 4 MB and a 43-line job function 43 KB. A build with debug info (clang-cl
-gline-tables-only, lld-link /DEBUG /OPT:REF /OPT:ICF) has a PDB that names every function.

    resolve(exe, rvas) -> {rva: (function, "file:line")}

llvm-symbolizer is taken from --symbolizer, the LLVM_SYMBOLIZER variable, PATH, or
C:\\Program Files\\LLVM\\bin. The PDB is found next to the exe (or through the exe's debug directory).
"""
from __future__ import annotations

import json
import os
import shutil
import subprocess

IMAGE_BASE = 0x140000000


def find_symbolizer(explicit: str | None = None) -> str:
    for c in (explicit, os.environ.get("LLVM_SYMBOLIZER"), shutil.which("llvm-symbolizer"),
              r"C:\Program Files\LLVM\bin\llvm-symbolizer.exe"):
        if c and os.path.exists(c):
            return c
    raise SystemExit("llvm-symbolizer not found (pass --symbolizer or set LLVM_SYMBOLIZER)")


def image_base(exe: str) -> int:
    """ImageBase from the PE optional header (PE32+)."""
    with open(exe, "rb") as f:
        hdr = f.read(4096)
    pe = int.from_bytes(hdr[0x3C:0x40], "little")
    opt = pe + 24
    if int.from_bytes(hdr[opt:opt + 2], "little") == 0x20B:   # PE32+
        return int.from_bytes(hdr[opt + 24:opt + 32], "little")
    return int.from_bytes(hdr[opt + 28:opt + 32], "little")


def resolve(exe: str, rvas, symbolizer: str | None = None) -> dict:
    rvas = sorted(set(int(r) for r in rvas))
    if not rvas:
        return {}
    base = image_base(exe)
    tool = find_symbolizer(symbolizer)
    inp = "\n".join("0x%x" % (base + r) for r in rvas) + "\n"
    out = subprocess.run([tool, "--obj=" + exe, "--output-style=JSON", "--functions=linkage", "--no-inlines"],
                         input=inp, capture_output=True, text=True, errors="replace").stdout
    res = {}
    for line in out.splitlines():
        line = line.strip()
        if not line:
            continue
        try:
            j = json.loads(line)
        except ValueError:
            continue
        addr = int(j.get("Address", "0"), 16) - base
        sym = (j.get("Symbol") or [{}])[0]
        fn = sym.get("FunctionName") or "??"
        fl = "%s:%s" % (os.path.basename(sym.get("FileName") or "?"), sym.get("Line", 0))
        res[addr] = (fn, fl)
    return res


def resolve_inlined(exe: str, rvas, symbolizer: str | None = None) -> dict:
    """Like resolve(), but each RVA maps to its innermost inlined frame (function, file:line) -- for
    the [PROF] rip rows, where a sample in inlined code should name the inlined function."""
    rvas = sorted(set(int(r) for r in rvas))
    if not rvas:
        return {}
    base = image_base(exe)
    tool = find_symbolizer(symbolizer)
    inp = "\n".join("0x%x" % (base + r) for r in rvas) + "\n"
    out = subprocess.run([tool, "--obj=" + exe, "--output-style=JSON", "--functions=linkage", "--inlines"],
                         input=inp, capture_output=True, text=True, errors="replace").stdout
    res = {}
    for line in out.splitlines():
        line = line.strip()
        if not line:
            continue
        try:
            j = json.loads(line)
        except ValueError:
            continue
        addr = int(j.get("Address", "0"), 16) - base
        frames = j.get("Symbol") or [{}]
        inner, outer = frames[0], frames[-1]
        res[addr] = (inner.get("FunctionName") or "??",
                     "%s:%s" % (os.path.basename(inner.get("FileName") or "?"), inner.get("Line", 0)),
                     outer.get("FunctionName") or "??")
    return res
