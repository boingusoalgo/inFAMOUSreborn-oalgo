#!/usr/bin/env python3
"""Benchmark: the old port's generated C against the new translation, function by function.

    run_bench.py --elf EBOOT.elf --layout layout.json --installed DIR [--list FILE] [--old plain]
                 [--work DIR] [--seed 1] [--states 4]

DIR holds an installed port's generated C (not in the repository). The old side is built the way
the installed game builds it: the generated C goes through the old port's register-cache pass
(ps3recomp/tools/ppu_regcache.py) and lean-accessor pass (ppu_memacc_v243.py, mode all), then
clang -O2 with the port's flags. (The installed game also uses a PGO profile; that cannot be
reproduced here and neither side has it.) --old plain skips the two passes.

FILE lists the functions to time (func_XXXXXXXX per line); the default is the old port's own list
of hot main-thread functions, infamous-recomp/tools/v243A_mem_hot.txt.

What is timed is bench/ppu_bench.c: each function alone, from made-up register states, with
calls to other functions going to empty hooks. So it measures the code of the function itself,
including what it does around calls (saving and reloading registers), but not real call chains
and not real data. Treat the numbers as a first look, not as a frame-time prediction.
"""
import argparse, math, os, re, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
REPO = os.path.normpath(os.path.join(ROOT, '..', '..'))
sys.path.insert(0, ROOT)
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import build
import run_tests
from ppu_cfg import Image
from ppu_ops import decode
import ppu_xlate
from ppu_xlate import Translator, load_layout


def sh(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(f"failed: {' '.join(cmd)}\n{r.stdout[-2000:]}{r.stderr[-2000:]}")
    return r.stdout


def old_passes(installed, work, hot):
    """The old port's build-time passes over its generated C (as infamous-recomp/CMakeLists.txt runs them)."""
    out = os.path.join(work, 'rc')
    os.makedirs(out, exist_ok=True)
    tools = os.path.join(REPO, 'ps3recomp', 'tools')
    hdr = os.path.join(REPO, 'ps3recomp', 'runtime', 'ppu', 'ppu_memory_v243.h')
    names = sorted(n for n in os.listdir(installed) if re.fullmatch(r'ppu_recomp_\d+\.cpp', n))

    def one(n):
        dst = os.path.join(out, n)
        if not os.path.exists(dst + '.done'):
            sh([sys.executable, os.path.join(tools, 'ppu_regcache.py'), os.path.join(installed, n), dst])
            sh([sys.executable, os.path.join(tools, 'ppu_memacc_v243.py'), dst, dst, f'--list={hot}', f'--hdr={hdr}', '--mode=all'])
            open(dst + '.done', 'w').close()
    with ThreadPoolExecutor(os.cpu_count() or 1) as ex:
        list(ex.map(one, names))
    return out


def uses_vectors(img, lay, start):
    for a in range(start, lay.funcs[start], 4):
        w = img.exec_u32(a)
        ins = decode(w, a) if w is not None else None
        if ins is not None and (ins.mn[0] == 'v' or ins.mn.startswith(('lv', 'stv'))):
            return True
    return False


def gmean(xs):
    return math.exp(sum(math.log(x) for x in xs) / len(xs)) if xs else float('nan')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--elf', required=True)
    ap.add_argument('--layout', required=True)
    ap.add_argument('--installed', required=True)
    ap.add_argument('--list', default=os.path.join(REPO, 'infamous-recomp', 'tools', 'v243A_mem_hot.txt'))
    ap.add_argument('--old', choices=['installed', 'plain'], default='installed')
    ap.add_argument('--work', default='/tmp/ppu_bench')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--states', type=int, default=4)
    ap.add_argument('--cc', default='clang')
    ap.add_argument('--any-compiler', action='store_true', help='allow a clang other than the pinned one')
    ap.add_argument('--no-summaries', action='store_true',
                    help='new side without the per-callee register summaries (every register is written '
                         'back and reloaded around every call)')
    ap.add_argument('--vs-no-summaries', action='store_true',
                    help='time the new translation against itself without the register summaries, in place '
                         'of the old code (the "old" columns are then the translation without summaries)')
    ap.add_argument('--out', help='write the per-function table here')
    a = ap.parse_args()
    build.check_compiler(a.cc, a.any_compiler)
    os.makedirs(a.work, exist_ok=True)
    img, lay = Image(a.elf), load_layout(a.layout)
    want = sorted({int(m, 16) for m in re.findall(r'^func_([0-9A-Fa-f]{8})', open(a.list).read(), re.M)})
    src_dir = old_passes(a.installed, a.work, a.list) if a.old == 'installed' else a.installed
    idx, preamble = run_tests.index_installed(src_dir)
    tr = Translator(img, lay, hooks=True)
    tr.lazy = not a.no_summaries
    if not a.no_summaries:
        tr.summaries = ppu_xlate.program_summaries(a.elf, a.layout)
        print(ppu_xlate.summary_stats(tr.summaries), flush=True)
    addrs = [s for s in want if s in idx and s in lay.funcs and tr.lift(s) is not None]
    src, ok = run_tests.old_source(addrs, idx, preamble, tr.prefix)
    with open(os.path.join(a.work, 'old.cpp'), 'w', encoding='latin-1') as fh:
        fh.write(src)
    with open(os.path.join(a.work, 'new.ll'), 'w') as fh:
        fh.write(tr.module(ok, 'bench'))
    fl = build.flags()
    sem = build.build_sem(a.cc, a.work, fl, lean=(a.old == 'installed'))
    if a.vs_no_summaries:
        base = Translator(img, lay, prefix='p2n_', hooks=True)
        base.lazy = False
        with open(os.path.join(a.work, 'old.ll'), 'w') as fh:
            fh.write(base.module(ok, 'bench_nosum'))
        build.compile_ll(a.cc, os.path.join(a.work, 'old.ll'), sem, fl)
        rows = ''.join(f'void p2n_{x:08X}(ppu2_context*); void {tr.prefix}{x:08X}(ppu2_context*);\n' for x in ok)
        tab = ''.join(f'  {{ 0x{x:08X}u, p2n_{x:08X}, {tr.prefix}{x:08X} }},\n' for x in ok)
        with open(os.path.join(a.work, 'table.c'), 'w') as fh:
            fh.write('#include "ppu2.h"\n' + rows + 'typedef struct { uint32_t addr; ppu2_fn oldf; ppu2_fn newf; } p2t_test;\n'
                     f'const p2t_test p2t_tests[] = {{\n{tab}}};\nconst unsigned p2t_test_count = {len(ok)};\n')
        sh([a.cc, '-c', '-I', os.path.join(ROOT, 'rt'), os.path.join(a.work, 'table.c'), '-o', os.path.join(a.work, 'table.o')])
        sh(['ld', '-r', os.path.join(a.work, 'old.o'), os.path.join(a.work, 'table.o'), '-o', os.path.join(a.work, 'old2.o')])
        os.replace(os.path.join(a.work, 'old2.o'), os.path.join(a.work, 'old.o'))
    else:
        sh([a.cc, '-c', '-x', 'c++', os.path.join(a.work, 'old.cpp'), '-I', a.installed, *fl, *build.FP_FLAGS,
            *build.OLD_FLAGS, '-o', os.path.join(a.work, 'old.o')])
    build.compile_ll(a.cc, os.path.join(a.work, 'new.ll'), sem, fl)
    exe = os.path.join(a.work, 'ppu_bench')
    sh([a.cc, '-O2', '-I', os.path.join(ROOT, 'rt'), os.path.join(HERE, 'ppu_bench.c'), os.path.join(a.work, 'old.o'),
        os.path.join(a.work, 'new.o'), '-lm', '-o', exe])
    rows = []
    for line in sh([exe, '-s', str(a.seed), '-k', str(a.states)]).splitlines():
        addr, n, o, w = line.split()
        if int(n):
            rows.append((int(addr, 16), int(n), float(o), float(w)))
    vec = {r[0] for r in rows if uses_vectors(img, lay, r[0])}
    table = ['function  states  old_ns  new_ns  old/new  vectors']
    for addr, n, o, w in rows:
        table.append(f'{addr:08X}  {n}  {o:9.1f}  {w:9.1f}  {o / w:5.2f}  {"yes" if addr in vec else "no"}')
    if a.out:
        with open(a.out, 'w') as fh:
            fh.write('\n'.join(table) + '\n')
    ratios = [o / w for _, _, o, w in rows]
    rv = [o / w for ad, _, o, w in rows if ad in vec]
    rs = [o / w for ad, _, o, w in rows if ad not in vec]
    srt = sorted(ratios)
    print(f'{len(want)} listed, {len(ok)} built, {len(rows)} timed (the rest did not finish from any made-up state)')
    print(f'speedup old/new: geometric mean {gmean(ratios):.2f}, median {srt[len(srt) // 2]:.2f}, '
          f'10th percentile {srt[len(srt) // 10]:.2f}, 90th {srt[len(srt) * 9 // 10]:.2f}')
    print(f'  functions with vector instructions ({len(rv)}): {gmean(rv):.2f}')
    print(f'  functions without ({len(rs)}): {gmean(rs):.2f}')
    print(f'  total time over all timed functions: old {sum(r[2] for r in rows):.0f} ns, new {sum(r[3] for r in rows):.0f} ns '
          f'({sum(r[2] for r in rows) / sum(r[3] for r in rows):.2f})')
    slower = sum(1 for x in ratios if x < 0.95)
    print(f'  new slower than old by more than 5% in {slower} functions, faster by more than 5% in {sum(1 for x in ratios if x > 1.05)}')


if __name__ == '__main__':
    main()
