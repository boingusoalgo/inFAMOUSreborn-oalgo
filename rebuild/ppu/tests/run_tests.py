#!/usr/bin/env python3
"""Differential test of the PPU translator against the old port's generated C.

    run_tests.py --elf EBOOT.elf --layout layout.json --installed DIR [--sample N | --all]
                 [--iters 16] [--seed 1] [--lean] [--nan] [--work DIR] [--jobs N]

DIR holds an installed port's generated C (ppu_recomp.h, ppu_recomp_*.cpp); it is game code and
is not in the repository. For each tested function the old C function and the new translation
are compiled into one program with tests/ppu_diff.c, which runs both from the same random state
and compares every store, every call (with the whole register context at the call) and the final
context. Functions are tested in batches, one program per batch.

--lean builds the new side with the lean memory accessors (the old side keeps the inline ones;
with every store forced to the slow path both must still agree). --nan lets NaNs into the
inputs.

Vector float and NaNs: when two operands of one vector float operation are NaNs with different
payloads, the payload of the result depends on the operand order the compiler chose for the host
instruction, in the old code as much as in the new. Such mismatches are looked at again and
reported as "NaN payload"; they do not fail the run. --canon-nan removes the question instead:
both sides turn every NaN result of a vector float operation into the same NaN (the old side by
a one-line change to its helper ppu_vstf4, in the test's copy), and then everything must match.
"""
import argparse, glob, os, random, re, subprocess, sys
from concurrent.futures import ProcessPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, ROOT)
import build
from ppu_cfg import Image
from ppu_ops import decode
import ppu_xlate
from ppu_xlate import Translator, load_layout

DEF = re.compile(rb'^void func_([0-9A-F]{8})\(ppu_context\* ctx\) \{[^\n]*$', re.M)


def index_installed(directory):
    """address -> (path, start offset, end offset) of each old function, and the helper preamble."""
    idx, preamble = {}, None
    for path in sorted(glob.glob(os.path.join(directory, 'ppu_recomp_*.cpp'))):
        data = open(path, 'rb').read()
        ms = list(DEF.finditer(data))
        if preamble is None and ms:
            preamble = data[:ms[0].start()].decode('latin-1')
        for i, m in enumerate(ms):
            start, end = m.start(), data.find(b'\n}', m.end()) + 2
            # preprocessor lines right before and after belong to the function (the old port's
            # register-cache and lean-accessor passes wrap functions in them)
            while start > 0:
                prev = data.rfind(b'\n', 0, start - 1) + 1
                if data[prev:prev + 1] != b'#':
                    break
                start = prev
            while True:
                line = data.find(b'\n', end) + 1
                if line <= 0 or data[line:line + 1] != b'#':
                    break
                end = data.find(b'\n', line)
                if end < 0:
                    end = len(data)
                    break
            idx[int(m.group(1), 16)] = (path, start, end)
    return idx, preamble


def add_steps(body, addr, end):
    """p2t_step(ctx, address) in front of every instruction's line (one line per instruction)."""
    lines = body.split('\n')
    out = [lines[0]]
    for line in lines[1:]:
        t = line.strip()
        if t.endswith(':') or t.startswith('uint64_t _cs_') or t == '}' or not t or addr >= end:
            out.append(line)
            continue
        out.append(f'p2t_step(ctx, 0x{addr:08X}u); ' + line)
        addr += 4
    return '\n'.join(out), addr


def summary_table(summaries, addrs):
    """C table of the summaries of these functions (ppu_diff.c: p2t_summaries)."""
    m64 = (1 << 64) - 1
    rows = [f'  {{ 0x{a:08X}u, {{ 0x{acc & m64:X}ull, 0x{acc >> 64:X}ull }}, {{ 0x{chg & m64:X}ull, 0x{chg >> 64:X}ull }} }},'
            for a in sorted(addrs) if a in summaries for acc, chg in [summaries[a]]]
    return (['typedef struct { uint32_t addr; uint64_t acc[2], chg[2]; } p2t_summary;',
             'extern const p2t_summary p2t_summaries[] = {'] + rows + ['  { 0xFFFFFFFFu, { 0, 0 }, { 0, 0 } }', '};',
            f'extern const unsigned p2t_summary_count = {len(rows)};'])


def old_source(addrs, idx, preamble, prefix, lay=None, trace=False, canon_nan=False, summaries=None):
    cache = {}
    if canon_nan:
        key = 'memcpy(&b, &in[i], 4); b = ppu_vbswap32(b);'
        if key not in preamble:
            raise SystemExit('--canon-nan: ppu_vstf4 not found in the generated C')
        preamble = preamble.replace(key, 'memcpy(&b, &in[i], 4); if ((b & 0x7F800000u) == 0x7F800000u && '
                                         '(b & 0x7FFFFFu)) b = 0x7FC00000u; b = ppu_vbswap32(b);')
    out = [preamble, 'extern "C" void p2t_call(ppu_context*, uint32_t);',
           'extern "C" void p2t_tail(ppu_context*, uint32_t);',
           'extern "C" void p2t_step(ppu_context*, uint32_t);']
    ok = []
    targets = set()
    for a in addrs:
        path, s, e = idx[a]
        if path not in cache:
            cache[path] = open(path, 'rb').read()
        body = cache[path][s:e].decode('latin-1').replace('\r', '')
        if f'\nvoid func_{a:08X}(' not in '\n' + body:
            raise SystemExit(f'{a:08X}: function text not found')
        body = body.replace(f'void func_{a:08X}(', f'static void old_{a:08X}(', 1)
        body = re.sub(r'g_trampoline_fn = \(void\(\*\)\(void\*\)\)func_([0-9A-F]{8});', r'p2t_tail(ctx, 0x\1u);', body)
        body = re.sub(r'\bfunc_([0-9A-F]{8})\(ctx\);', r'p2t_call(ctx, 0x\1u);', body)
        if 'func_' in body:
            continue                      # takes a function's address some other way: not testable here
        if trace:
            body, end = add_steps(body, a, lay.funcs[a])
            if end != lay.funcs[a]:
                raise SystemExit(f'{a:08X}: cannot place the trace steps')
        out.append(body)
        ok.append(a)
        targets.update(int(x, 16) for x in re.findall(r'p2t_call\(ctx, 0x([0-9A-F]{8})u\)', body))
    out.append('extern "C" {')
    out += summary_table(summaries or {}, targets | set(ok))
    for a in ok:
        out.append(f'void {prefix}{a:08X}(ppu_context*);')
    out.append('typedef struct { uint32_t addr; void (*oldf)(ppu_context*); void (*newf)(ppu_context*); } p2t_test;')
    out.append('extern const p2t_test p2t_tests[] = {')
    for a in ok:
        out.append(f'  {{ 0x{a:08X}u, old_{a:08X}, {prefix}{a:08X} }},')
    out.append('};')
    out.append(f'extern const unsigned p2t_test_count = {len(ok)};')
    out.append('}')
    return '\n'.join(out) + '\n', ok


def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode:
        raise SystemExit(f"failed: {' '.join(cmd)}\n{r.stdout[-3000:]}{r.stderr[-3000:]}")
    return r


_W = {}


def worker_init(a):
    _W['a'] = a
    _W['img'] = Image(a.elf)
    _W['lay'] = load_layout(a.layout)
    _W['idx'], _W['preamble'] = index_installed(a.installed)
    _W['summaries'] = a.summaries


def build_batch(name, addrs, trace):
    """Compile one test program for these functions; returns (program, tested addresses)."""
    a = _W['a']
    work = os.path.join(a.work, name)
    os.makedirs(work, exist_ok=True)
    tr = Translator(_W['img'], _W['lay'], hooks=True, trace=trace)
    tr.summaries = _W['summaries']
    tr.lazy = not a.no_summaries
    src, ok = old_source(addrs, _W['idx'], _W['preamble'], tr.prefix, tr.lay, trace, a.canon_nan, tr.summaries)
    with open(os.path.join(work, 'old.cpp'), 'w', encoding='latin-1') as fh:
        fh.write(src)
    with open(os.path.join(work, 'new.ll'), 'w') as fh:
        fh.write(tr.module(ok, 'test'))
    fl = build.flags()
    run([a.cc, '-c', '-x', 'c++', os.path.join(work, 'old.cpp'), '-I', a.installed, *fl, *build.FP_FLAGS,
         *build.OLD_FLAGS, '-o', os.path.join(work, 'old.o')])
    build.compile_ll(a.cc, os.path.join(work, 'new.ll'), a.sem, fl)
    exe = os.path.join(work, 'ppu_diff')
    run([a.cc, '-O1', '-I', os.path.join(ROOT, 'rt'), os.path.join(HERE, 'ppu_diff.c'), os.path.join(work, 'old.o'),
         os.path.join(work, 'new.o'), '-lm', '-o', exe])
    if not a.keep:
        for fn in ('old.o', 'new.o', 'old.cpp', 'new.ll'):
            os.remove(os.path.join(work, fn))
    return exe, ok


def batch(job):
    n, addrs = job
    a = _W['a']
    exe, ok = build_batch(f'b{n:04d}', addrs, a.trace)
    cmd = [exe, '-n', str(a.iters), '-s', str(a.seed)] + (['-N'] if a.nan else [])
    r = subprocess.run(cmd, capture_output=True, text=True)
    lines = r.stdout.strip().splitlines()
    res = lines[-1] if lines and lines[-1].startswith('RESULT') else f'RESULT crashed ({r.returncode}) batch {n}'
    return n, len(ok), res, [l for l in lines if l.startswith('MISMATCH')]


VFLOAT = {'vmaddfp': 'abc', 'vnmsubfp': 'abc', 'vaddfp': 'ab', 'vsubfp': 'ab', 'vmaxfp': 'ab', 'vminfp': 'ab'}


def is_nan(w):
    return (w & 0x7F800000) == 0x7F800000 and (w & 0x007FFFFF) != 0


def nan_lanes(old, new):
    """Do the 32-bit lanes that differ hold NaNs on both sides?"""
    diff = [(o, n) for o, n in zip(old, new) if o != n]
    return bool(diff) and all(is_nan(o) and is_nan(n) for o, n in diff)


def words(text, n=8):
    """A hex value as big-endian 32-bit lanes."""
    v = int(text, 16)
    return [(v >> (32 * k)) & 0xFFFFFFFF for k in range(n // 4)]


def explain(job):
    """Look closer at functions that mismatch. They are run again with a step after every
    instruction, to find the first instruction whose result differs. The steps change how the
    compiler arranges the code, so a mismatch that hangs on operand order can vanish; then the
    first differing event of the plain run is looked at instead.
    Returns {address: explanation}; the accepted ones start with 'NaN payload'."""
    n, addrs = job
    a = _W['a']
    nan = ['-N'] if a.nan else []
    exe, ok = build_batch(f'explain{n}', addrs, True)
    exe2, _ = build_batch(f'explain{n}p', addrs, False)
    out = {}
    for f in ok:
        cmd = ['-n', str(a.iters), '-s', str(a.seed), '-v', '-v', '-v', '-f', f'{f:08X}'] + nan
        text = subprocess.run([exe] + cmd, capture_output=True, text=True).stdout
        m = re.search(r'at event \d+ \(after the instruction at ([0-9A-F]{8})\): (\S+) old (.*?) new (.*)', text)
        if m:
            at = int(m.group(1), 16)
            ins = decode(_W['img'].exec_u32(at), at)
            where = f'{ins.mn} at {at:08X}'
            out[f] = f'unexplained: {where}: {m.group(2)} old {m.group(3)} new {m.group(4)}'
            if ins.mn not in VFLOAT or m.group(2) != f'v{ins.d}':
                continue
            old = [int(x, 16) for x in m.group(3).split()]
            new = [int(x, 16) for x in m.group(4).split()]
            before = {int(r): [int(x, 16) for x in ws.split()]
                      for r, ws in re.findall(r'^    v(\d+)\s+((?:[0-9a-f]{8} ){3}[0-9a-f]{8})', text, re.M)}
            two = all(sum(is_nan(before[getattr(ins, k)][lane]) for k in VFLOAT[ins.mn]) >= 2
                      for lane in range(4) if old[lane] != new[lane])
            if nan_lanes(old, new) and two:
                out[f] = f'NaN payload: {where} with two NaN operands'
            continue
        text = subprocess.run([exe2] + cmd, capture_output=True, text=True).stdout
        out[f] = 'unexplained: ' + ' / '.join(l.strip() for l in text.splitlines() if 'event' in l or 'MISMATCH' in l)[:300]
        m = re.search(r'at event \d+ \(after the instruction at [0-9A-F]{8}\): v\d+ old (.*?) new (.*)', text)
        if m:
            if nan_lanes([int(x, 16) for x in m.group(1).split()], [int(x, 16) for x in m.group(2).split()]):
                out[f] = 'NaN payload: a vector register at a call differs only in NaN lanes (not seen with steps)'
            continue
        m = re.search(r'first differing event \d+: old (\S) (\S+) (\S+) new (\S) (\S+) (\S+)', text)
        if m and m.group(1) == m.group(4) and m.group(1) in 'vVw' and (m.group(1) == 'V' or m.group(2) == m.group(5)):
            # a stored vector half (host order, each lane byte-swapped: a NaN stays recognisable) or a stored word
            sw = lambda w: int.from_bytes(w.to_bytes(4, 'little'), 'big')
            o, w = words(m.group(3).zfill(16)), words(m.group(6).zfill(16))
            if m.group(1) != 'w':
                o, w = [sw(x) for x in o], [sw(x) for x in w]
            if m.group(1) == 'w' and is_nan(w[0]) and o[0] == w[0] | 0x00400000:
                out[f] = ('NaN payload: a float copied through a register keeps its signalling NaN bit pattern '
                          '(the old code sets the quiet bit)')
            elif nan_lanes(o, w):
                out[f] = 'NaN payload: a stored value differs only in NaN lanes (not seen with steps)'
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--elf', required=True)
    ap.add_argument('--layout', required=True)
    ap.add_argument('--installed', required=True)
    ap.add_argument('--sample', type=int, default=2000)
    ap.add_argument('--all', action='store_true')
    ap.add_argument('--only', help='comma-separated hex addresses')
    ap.add_argument('--iters', type=int, default=16)
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--batch', type=int, default=400)
    ap.add_argument('--lean', action='store_true')
    ap.add_argument('--nan', action='store_true')
    ap.add_argument('--canon-nan', action='store_true')
    ap.add_argument('--keep', action='store_true')
    ap.add_argument('--no-summaries', action='store_true',
                    help='test the translation without the per-callee register summaries')
    ap.add_argument('--trace', action='store_true', help='compare the context before every instruction (to locate a mismatch)')
    ap.add_argument('--work', default='/tmp/ppu_tests')
    ap.add_argument('--cc', default='clang')
    ap.add_argument('--any-compiler', action='store_true', help='allow a clang other than the pinned one')
    ap.add_argument('--jobs', type=int, default=os.cpu_count() or 1)
    a = ap.parse_args()
    build.check_compiler(a.cc, a.any_compiler)
    os.makedirs(a.work, exist_ok=True)
    lay = load_layout(a.layout)
    tr = Translator(Image(a.elf), lay)
    idx, _ = index_installed(a.installed)
    cand = [s for s in lay.order if s in idx and tr.lift(s) is not None]
    a.summaries = {}
    if not a.no_summaries:
        # of the whole program, as the build computes them: every function the translator takes
        a.summaries = ppu_xlate.program_summaries(a.elf, a.layout, a.jobs)
        print(ppu_xlate.summary_stats(a.summaries), flush=True)
    if a.only:
        want = {int(x, 16) for x in a.only.split(',')}
        cand = [s for s in cand if s in want]
    elif not a.all:
        random.Random(a.seed).shuffle(cand)
        cand = sorted(cand[:a.sample])
    a.sem = build.build_sem(a.cc, a.work, build.flags(), lean=a.lean,
                            defines=['-DP2_CANON_NAN'] if a.canon_nan else [])
    jobs = [(n, cand[k:k + a.batch]) for n, k in enumerate(range(0, len(cand), a.batch))]
    tot = dict(functions=0, mismatching=0, compared=0, cut_short=0)
    crashed = 0
    bad = []
    with ProcessPoolExecutor(a.jobs, initializer=worker_init, initargs=(a,)) as ex:
        for n, count, res, mism in ex.map(batch, jobs):
            for l in mism:
                bad.append(int(l.split()[1], 16))
            parts = res.split()
            if 'crashed' in res:
                crashed += 1
                print(res)
                continue
            for k in range(1, len(parts) - 1, 2):
                tot[parts[k]] += int(parts[k + 1])
            print(f'batch {n}: {res}', flush=True)
        unexplained = 0
        if bad and not a.trace:
            why = {}
            for part in ex.map(explain, [(k, bad[k:k + 50]) for k in range(0, len(bad), 50)]):
                why.update(part)
            for f in sorted(bad):
                w = why.get(f) or 'unexplained'
                unexplained += not w.startswith('NaN payload')
                print(f'MISMATCH {f:08X}: {w}')
        else:
            unexplained = len(bad)
    print(f"TOTAL functions {tot['functions']} of {len(cand)} compared {tot['compared']} "
          f"cut_short_only {tot['functions'] - tot['compared']} mismatching {tot['mismatching']} "
          f"unexplained {unexplained} crashed_batches {crashed}")
    sys.exit(1 if unexplained or crashed else 0)


if __name__ == '__main__':
    main()
