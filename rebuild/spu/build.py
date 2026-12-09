#!/usr/bin/env python3
"""Translate SPU images and compile them to object files.

usage: build.py --out DIR [--cc clang] [--target TRIPLE] [--native] IMAGE...

IMAGE is  name=path[:kind]  with kind one of
  jobmod  a WWS job module blob, loaded at 0x4000 (default for .bin)
  elf     an SPU ELF (default for .elf)
  raw@ADDR[@ENTRY]  a raw image loaded at ADDR

Writes DIR/<name>.ll and DIR/<name>.o, plus DIR/spu2_sem.bc (the instruction semantics as
bitcode, inlined into every translation). Link the objects with rt/spu2_rt.c, rt/spu2_interp.c
and rt/spu2_dp.c, and register each <name>_image with spu2_image_register().

The semantics rely on the compiler following the rounding mode and not contracting float
expressions, so the compiler is pinned: this refuses to run with anything but the clang major
version in PINNED_CLANG unless --any-compiler is given.
"""
import argparse, os, re, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
PINNED_CLANG = 18
BASE_FLAGS = ["-msse4.1", "-mavx2", "-mfma"]      # what the old port builds SPU code with


def run(cmd, **kw):
    r = subprocess.run(cmd, **kw)
    if r.returncode:
        sys.exit(f"failed: {' '.join(cmd)}")


def clang_major(cc):
    out = subprocess.run([cc, "--version"], capture_output=True, text=True).stdout
    m = re.search(r"clang version (\d+)", out)
    return int(m.group(1)) if m else None


def check_compiler(cc, any_ok=False):
    v = clang_major(cc)
    if v is None:
        sys.exit(f"{cc} is not clang; the translator emits LLVM IR and needs clang {PINNED_CLANG}")
    if v != PINNED_CLANG and not any_ok:
        sys.exit(f"{cc} is clang {v}; this was tested with clang {PINNED_CLANG} only. "
                 f"Re-run the tests (tests/run_tests.py) and pass --any-compiler to go ahead.")
    return v


def flags(native=False, target=None):
    f = ["-march=native"] if native else list(BASE_FLAGS)
    if target:
        f += ["--target=" + target]
    return f


def build_sem(cc, out, fl):
    bc = os.path.join(out, "spu2_sem.bc")
    run([cc, "-O2", "-emit-llvm", "-c", "-frounding-math", "-ffp-contract=off", *fl,
         os.path.join(HERE, "rt", "spu2_sem_bc.c"), "-o", bc])
    return bc


def translate(name, path, kind, out, budget=False, extra_map=None):
    ll = os.path.join(out, name + ".ll")
    cmd = [sys.executable, os.path.join(HERE, "spu_xlate.py"), "--name", name, "-o", ll,
           "--stats", os.path.join(out, name + ".json")]
    if kind == "elf":
        cmd += ["--elf", path]
    elif kind == "jobmod":
        cmd += ["--raw", path, "--base", "0x4000", "--jobmod"]
        if extra_map:
            cmd += ["--extra-map", extra_map]
    else:
        parts = kind.split("@")
        cmd += ["--raw", path, "--base", parts[1]]
        if len(parts) > 2:
            cmd += ["--entry", parts[2]]
    if budget:
        cmd.append("--budget")
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stdout + r.stderr)
    return ll, r.stdout.strip()


def compile_ll(cc, ll, bc, fl):
    obj = ll[:-3] + ".o"
    run([cc, "-O2", "-c", "-x", "ir", ll, "-Xclang", "-mlink-builtin-bitcode", "-Xclang", bc,
         "-Wno-override-module", *fl, "-o", obj])
    return obj


def kind_of(path, kind):
    if kind:
        return kind
    return "elf" if path.lower().endswith(".elf") else "jobmod"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", required=True)
    ap.add_argument("--cc", default="clang")
    ap.add_argument("--target", help="e.g. x86_64-pc-windows-msvc")
    ap.add_argument("--native", action="store_true", help="-march=native instead of the AVX2 baseline")
    ap.add_argument("--any-compiler", action="store_true")
    ap.add_argument("--extra-map", help="more job module entries (infamous-recomp/spu/jobmods_extra_map.json)")
    ap.add_argument("images", nargs="+")
    a = ap.parse_args()
    check_compiler(a.cc, a.any_compiler)
    os.makedirs(a.out, exist_ok=True)
    fl = flags(a.native, a.target)
    bc = build_sem(a.cc, a.out, fl)
    for spec in a.images:
        name, rest = spec.split("=", 1)
        path, _, kind = rest.partition(":")
        ll, msg = translate(name, path, kind_of(path, kind), a.out, extra_map=a.extra_map)
        compile_ll(a.cc, ll, bc, fl)
        print(msg)


if __name__ == "__main__":
    main()
