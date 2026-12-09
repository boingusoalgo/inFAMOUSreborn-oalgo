#!/usr/bin/env python3
"""Translate a PPU executable and compile it to object files.

usage: build.py EBOOT.elf --layout layout.json --out DIR [--name ppu] [--lean] [--chunks 16]
                [--cc clang] [--target TRIPLE] [--jobs N]

layout.json comes from ppu_layout.py (which runs the old port's lifter to get the old function
boundaries). Writes DIR/<name>_NNN.ll and .o (the translated functions), DIR/<name>_table.o
(<name>_functions: every function address with its new function, or the old func_XXXXXXXX where
the translator left the function to the old code) and DIR/<name>.json (what was translated and
why not). --lean selects the old port's lean memory accessors (PORT_PPU_MEMLEAN) instead of the
inline checked ones.

The float code relies on the compiler not contracting a*b+c and on the old port's instruction
selection for vectors, so the compiler is pinned: anything but clang PINNED_CLANG is refused
unless --any-compiler is given (re-run tests/run_tests.py first).
"""
import argparse, glob, os, re, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
PINNED_CLANG = 18
# what the old port builds the PPU code with (infamous-recomp/CMakeLists.txt)
BASE_FLAGS = ['-mavx2', '-mfma', '-mbmi', '-mbmi2', '-mlzcnt', '-mmovbe', '-mpopcnt']
FP_FLAGS = ['-ffp-contract=off']
# how the old port compiles its generated C (tests and benchmark build the old side with these)
OLD_FLAGS = ['-O2', '-fno-strict-aliasing', '-w', '-DPPU_INLINE_LOADS', '-DPPU_USE_PRESERVE_MOST']


def run(cmd, **kw):
    r = subprocess.run(cmd, **kw)
    if r.returncode:
        sys.exit(f"failed: {' '.join(cmd)}")


def clang_major(cc):
    out = subprocess.run([cc, '--version'], capture_output=True, text=True).stdout
    m = re.search(r'clang version (\d+)', out)
    return int(m.group(1)) if m else None


def check_compiler(cc, any_ok=False):
    ver = clang_major(cc)
    if ver is None:
        sys.exit(f'{cc} is not clang; the translator emits LLVM IR and needs clang {PINNED_CLANG}')
    if ver != PINNED_CLANG and not any_ok:
        sys.exit(f'{cc} is clang {ver}; this was tested with clang {PINNED_CLANG} only. '
                 f'Re-run tests/run_tests.py and pass --any-compiler to go ahead.')
    return ver


def flags(target=None):
    return list(BASE_FLAGS) + (['--target=' + target] if target else [])


def build_sem(cc, out, fl, lean=False, defines=()):
    bc = os.path.join(out, 'ppu2_sem_lean.bc' if lean else 'ppu2_sem.bc')
    run([cc, '-O2', '-emit-llvm', '-c', *FP_FLAGS, *fl, *(['-DP2_LEAN'] if lean else []), *defines,
         os.path.join(HERE, 'rt', 'ppu2_sem_bc.c'), '-o', bc])
    return bc


def compile_ll(cc, ll, bc, fl):
    obj = ll[:-3] + '.o'
    cmd = [cc, '-O2', '-c', '-x', 'ir', ll, '-Wno-override-module', *fl, '-o', obj]
    if bc:
        cmd += ['-Xclang', '-mlink-builtin-bitcode', '-Xclang', bc]
    run(cmd)
    return obj


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('elf')
    ap.add_argument('--layout', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--name', default='ppu')
    ap.add_argument('--lean', action='store_true')
    ap.add_argument('--chunks', type=int, default=16)
    ap.add_argument('--only', help='file with the function addresses (hex) to translate')
    ap.add_argument('--cc', default='clang')
    ap.add_argument('--target', help='e.g. x86_64-pc-windows-msvc')
    ap.add_argument('--any-compiler', action='store_true')
    ap.add_argument('--jobs', type=int, default=os.cpu_count() or 1)
    a = ap.parse_args()
    check_compiler(a.cc, a.any_compiler)
    os.makedirs(a.out, exist_ok=True)
    for old in glob.glob(os.path.join(a.out, f'{a.name}_*.ll')):
        os.remove(old)
    fl = flags(a.target)
    bc = build_sem(a.cc, a.out, fl, a.lean)
    cmd = [sys.executable, os.path.join(HERE, 'ppu_xlate.py'), a.elf, '--layout', a.layout, '-o', a.out,
           '--name', a.name, '--chunks', str(a.chunks), '--jobs', str(a.jobs)]
    if a.only:
        cmd += ['--only', a.only]
    run(cmd)
    lls = sorted(glob.glob(os.path.join(a.out, f'{a.name}_*.ll')))
    with ThreadPoolExecutor(a.jobs) as ex:
        list(ex.map(lambda ll: compile_ll(a.cc, ll, None if ll.endswith('_table.ll') else bc, fl), lls))
    print(f'compiled {len(lls)} files into {a.out}')


if __name__ == '__main__':
    main()
