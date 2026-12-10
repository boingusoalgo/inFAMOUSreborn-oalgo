#!/usr/bin/env python3
"""PPU (PowerPC) to LLVM IR translator for the rebuild.

    ppu_xlate.py EBOOT.elf --layout layout.json -o OUTDIR [--name ppu] [--chunks N] [--jobs N]

Every function of the old port (same address ranges, from ppu_layout.py) becomes one LLVM
function  void p2f_XXXXXXXX(ppu_context* ctx)  with the old signature, so old and new functions
can call each other and the old runtime works unchanged.

Inside a function the guest registers live in local slots that LLVM turns into SSA values:
GPRs, FPRs, vector registers (byte-reversed, see rt/ppu2_sem.h), the eight CR fields one by one,
XER, LR and CTR. The guest context in memory is only touched where it has to be right:

  - on entry, the registers the function reads before writing are loaded;
  - before a call, the registers written since the last call are stored, and after it the
    registers still needed are loaded again (the callee works on the context);
  - before returning or leaving to another function, the written registers are stored.

Which registers those are comes from dataflow passes per function (may-be-dirty forward,
liveness backward) and, at a call to a translated function, from that function's summary: the
registers it may read or write and the ones it may change (solve_summaries; README, "Register
summaries at calls").

Each instruction is a call to its p2_<mnemonic> function in rt/ppu2_sem.h, which is linked in as
bitcode and inlined. A function that contains an instruction this translator does not know, and
the functions the installer patches by hand, are not translated: calls to them go to the old
code (func_XXXXXXXX).

Calls between translated functions are direct calls; leaving to another translated function is a
guaranteed tail call (the old port returns to a trampoline loop for that). Old functions can
leave a pending trampoline, so after calling one the pending chain is run, as the old code does.
"""
import argparse
import json
import os
import sys
from multiprocessing import Pool

from ppu_cfg import Image, Layout, explore, CONTINUES
from ppu_ops import decode

OFF_GPR, OFF_FPR, OFF_VR, OFF_CR, OFF_LR, OFF_CTR, OFF_XER = 0, 256, 512, 1024, 1032, 1040, 1048

R, W, M = 'r', 'w', 'm'


class Unsupported(Exception):
    pass


def g(n): return f'g{n}'
def f(n): return f'f{n}'
def v(n): return f'v{n}'
def c(n): return f'c{n}'


def ga0(n):
    """RA as an address base: register 0 means the value 0."""
    return ('zero', R) if n == 0 else (g(n), R)


VMB = ('@vmb',)
CTX = ('@ctx',)

INT3 = {'add', 'subf', 'and', 'andc', 'or', 'orc', 'xor', 'nand', 'nor', 'mullw', 'mulld', 'mulhw',
        'mulhwu', 'mulhd', 'mulhdu', 'divw', 'divwu', 'divd', 'divdu', 'sld', 'srd', 'slw', 'srw'}
INT2 = {'extsb', 'extsh', 'extsw', 'cntlzw', 'cntlzd', 'neg'}
NOPS = {'dcbt', 'dcbtst', 'twi', 'tw', 'mtfsf'}
FENCES = {'sync': 'seq_cst', 'lwsync': 'acq_rel', 'eieio': 'release', 'isync': 'acquire'}
LOADS = {'lbz', 'lhz', 'lwz', 'ld'}
STORES = {'stb', 'sth', 'stw', 'std'}
FBIN = {'fadd', 'fsub', 'fdiv', 'fadds', 'fsubs', 'fdivs'}
FMA = {'fmadd', 'fmsub', 'fnmadd', 'fnmsub', 'fmadds', 'fmsubs', 'fnmadds', 'fnmsubs'}
FUN = {'fmr', 'fneg', 'fabs', 'fnabs', 'frsp', 'fsqrts', 'frsqrte', 'fcfid', 'fctidz'}
V3 = {'vaddfp', 'vsubfp', 'vand', 'vandc', 'vor', 'vxor', 'vadduwm', 'vmaxsw', 'vminsw', 'vslw',
      'vsrw', 'vsraw', 'vrlw', 'vslb', 'vsl', 'vslo', 'vmaxfp', 'vminfp', 'vmrghw', 'vmrglw',
      'vmrghh'}
V4 = {'vmaddfp', 'vnmsubfp', 'vsel', 'vperm'}
VCMP_RC = {'vcmpeqfp', 'vcmpgefp', 'vcmpgtfp', 'vcmpequw'}
VLOAD = {'lvx', 'lvewx', 'lvebx', 'lvlx'}


def lift(ins, lay, restores):
    """One instruction as a list of micro-operations.

    ('call', helper, [args])  args: (reg, mode) | ('@vmb',) | ('@ctx',) | int
    ('fence', ordering)
    ('sc',)
    Raises Unsupported.
    """
    mn = ins.mn
    out = []

    def call(name, *args):
        out.append(('call', 'p2_' + name, list(args)))

    def rc0():
        if ins.rc:
            call('rc0', (c(0), W), (g(ins.d), R), ('xer', R))

    if ins.oe:
        raise Unsupported(mn + 'o')
    if mn in NOPS:
        return out
    if mn in FENCES:
        return [('fence', FENCES[mn])]
    if mn == 'sc':
        return [('sc',)]

    # ---- integer ----
    if mn in INT3:
        call(mn, (g(ins.d), W), (g(ins.a), R), (g(ins.b), R)); rc0(); return out
    if mn in INT2:
        call(mn, (g(ins.d), W), (g(ins.a), R)); rc0(); return out
    if mn == 'addi' or mn == 'addis':
        imm = ins.imm if mn == 'addi' else ((ins.imm << 16) & 0xFFFFFFFF)
        if mn == 'addis' and imm & 0x80000000:
            imm -= 1 << 32
        if ins.a == 0:
            call('li', (g(ins.d), W), imm)
        else:
            call('addi', (g(ins.d), W), (g(ins.a), R), imm)
        return out
    if mn in ('addic', 'addic.', 'subfic'):
        call(mn.rstrip('.'), (g(ins.d), W), (g(ins.a), R), ins.imm, ('xer', M)); rc0(); return out
    if mn == 'mulli':
        call(mn, (g(ins.d), W), (g(ins.a), R), ins.imm); return out
    if mn == 'addze':
        call(mn, (g(ins.d), W), (g(ins.a), R), ('xer', M)); rc0(); return out
    if mn == 'subfe':
        call(mn, (g(ins.d), W), (g(ins.a), R), (g(ins.b), R), ('xer', M)); rc0(); return out
    if mn in ('ori', 'oris', 'xori', 'xoris'):
        if mn == 'ori' and ins.d == 0 and ins.a == 0 and ins.imm == 0:
            return out                                           # nop
        imm = ins.imm << 16 if mn.endswith('s') else ins.imm
        call(mn[:-1] if mn.endswith('s') else mn, (g(ins.d), W), (g(ins.a), R), imm); return out
    if mn in ('cmpi', 'cmpli'):
        name = {('cmpi', 0): 'cmpwi', ('cmpi', 1): 'cmpdi', ('cmpli', 0): 'cmplwi', ('cmpli', 1): 'cmpldi'}[(mn, ins.l)]
        call(name, (c(ins.bf), W), (g(ins.a), R), ins.imm); return out
    if mn in ('cmp', 'cmpl'):
        name = {('cmp', 0): 'cmpw', ('cmp', 1): 'cmpd', ('cmpl', 0): 'cmplw', ('cmpl', 1): 'cmpld'}[(mn, ins.l)]
        call(name, (c(ins.bf), W), (g(ins.a), R), (g(ins.b), R)); return out
    if mn == 'rlwinm':
        call(mn, (g(ins.d), W), (g(ins.a), R), ins.sh, ins.mb, ins.me); rc0(); return out
    if mn == 'rlwnm':
        call(mn, (g(ins.d), W), (g(ins.a), R), (g(ins.b), R), ins.mb, ins.me); rc0(); return out
    if mn == 'rlwimi':
        call(mn, (g(ins.d), M), (g(ins.a), R), ins.sh, ins.mb, ins.me); rc0(); return out
    if mn in ('rldicl', 'rldicr', 'rldic'):
        call(mn, (g(ins.d), W), (g(ins.a), R), ins.sh, ins.mb); rc0(); return out
    if mn == 'rldimi':
        call(mn, (g(ins.d), M), (g(ins.a), R), ins.sh, ins.mb); rc0(); return out
    if mn in ('sraw', 'srad'):
        call(mn, (g(ins.d), W), (g(ins.a), R), (g(ins.b), R), ('xer', M)); rc0(); return out
    if mn in ('srawi', 'sradi'):
        call(mn, (g(ins.d), W), (g(ins.a), R), ins.sh, ('xer', M)); rc0(); return out
    if mn == 'cror':
        call(mn, (c(ins.d >> 2), M), (c(ins.a >> 2), R), (c(ins.b >> 2), R),
             8 >> (ins.d & 3), 8 >> (ins.a & 3), 8 >> (ins.b & 3)); return out
    if mn == 'mcrf':
        call(mn, (c(ins.bf), W), (c(ins.a), R)); return out
    if mn == 'mfcr':
        call(mn, (g(ins.d), W), *[(c(i), R) for i in range(8)]); return out
    if mn == 'mtcrf':
        for i in range(8):
            if ins.crm & (0x80 >> i):
                call('mtcrf1', (c(i), W), (g(ins.a), R), 28 - 4 * i)
        return out
    if mn == 'mfspr' and ins.spr in (8, 9):
        call('mflr' if ins.spr == 8 else 'mfctr', (g(ins.d), W), ('lr' if ins.spr == 8 else 'ctr', R)); return out
    if mn == 'mtspr' and ins.spr in (8, 9):
        call('mtlr' if ins.spr == 8 else 'mtctr', ('lr' if ins.spr == 8 else 'ctr', W), (g(ins.d), R)); return out
    if mn == 'mftb':
        call(mn, (g(ins.d), W)); return out

    # ---- loads and stores ----
    if mn in LOADS:
        if mn == 'ld' and ins.addr in restores:                  # the old port's callee-save snapshot
            call('mflr', (g(ins.d), W), (f's{restores[ins.addr]}', R)); return out
        if mn == 'ld' and ins.d == 2 and ins.a == 1 and lay.toc:  # TOC restore: the constant
            call('li', (g(2), W), lay.toc); return out
        call(mn, VMB, (g(ins.d), W), ga0(ins.a), ins.imm); return out
    if mn[:-1] in LOADS and mn[-1] == 'u':
        call(mn, VMB, (g(ins.d), W), (g(ins.a), M), ins.imm); return out
    if mn[:-1] in LOADS and mn[-1] == 'x':
        call(mn, VMB, (g(ins.d), W), ga0(ins.a), (g(ins.b), R)); return out
    if mn in STORES:
        call(mn, VMB, (g(ins.d), R), ga0(ins.a), ins.imm); return out
    if mn[:-1] in STORES and mn[-1] == 'u':
        call(mn, VMB, (g(ins.d), R), (g(ins.a), M), ins.imm); return out
    if mn[:-1] in STORES and mn[-1] == 'x':
        call(mn, VMB, (g(ins.d), R), ga0(ins.a), (g(ins.b), R)); return out
    if mn == 'stdux':
        call(mn, VMB, (g(ins.d), R), (g(ins.a), M), (g(ins.b), R)); return out
    if mn == 'lwbrx':
        call(mn, VMB, (g(ins.d), W), ga0(ins.a), (g(ins.b), R)); return out
    if mn in ('lwarx', 'ldarx'):
        call(mn, VMB, CTX, (g(ins.d), W), ga0(ins.a), (g(ins.b), R)); return out
    if mn in ('stwcx.', 'stdcx.'):
        call(mn[:-1], CTX, (c(0), W), (g(ins.d), R), ga0(ins.a), (g(ins.b), R)); return out
    if mn == 'dcbz':
        call(mn, ga0(ins.a), (g(ins.b), R)); return out

    # ---- scalar float ----
    if mn[0] == 'f' and ins.rc:
        raise Unsupported(mn + '.')
    if mn in FBIN:
        call(mn, (f(ins.d), W), (f(ins.a), R), (f(ins.b), R)); return out
    if mn in ('fmul', 'fmuls'):
        call(mn, (f(ins.d), W), (f(ins.a), R), (f(ins.c), R)); return out
    if mn in FMA or mn == 'fsel':
        call(mn, (f(ins.d), W), (f(ins.a), R), (f(ins.b), R), (f(ins.c), R)); return out
    if mn in FUN:
        call(mn, (f(ins.d), W), (f(ins.b), R)); return out
    if mn == 'fctiwz':
        call(mn, (f(ins.d), M), (f(ins.b), R)); return out
    if mn == 'fcmpu':
        call(mn, (c(ins.bf), W), (f(ins.a), R), (f(ins.b), R)); return out
    if mn == 'mffs':
        call(mn, CTX, (f(ins.d), W)); return out
    if mn in ('lfs', 'lfd'):
        call(mn, VMB, (f(ins.d), W), ga0(ins.a), ins.imm); return out
    if mn == 'lfsu':
        call(mn, VMB, (f(ins.d), W), (g(ins.a), M), ins.imm); return out
    if mn == 'lfsx':
        call(mn, VMB, (f(ins.d), W), ga0(ins.a), (g(ins.b), R)); return out
    if mn in ('stfs', 'stfd'):
        call(mn, VMB, (f(ins.d), R), ga0(ins.a), ins.imm); return out
    if mn == 'stfsu':
        call(mn, VMB, (f(ins.d), R), (g(ins.a), M), ins.imm); return out
    if mn in ('stfsx', 'stfiwx'):
        call(mn, VMB, (f(ins.d), R), ga0(ins.a), (g(ins.b), R)); return out

    # ---- vectors ----
    if mn in VLOAD:
        call(mn, VMB, (v(ins.d), W), ga0(ins.a), (g(ins.b), R)); return out
    if mn == 'stvx':
        call(mn, VMB, (v(ins.d), R), ga0(ins.a), (g(ins.b), R)); return out
    if mn in ('lvsl', 'lvsr'):
        call(mn, (v(ins.d), W), ga0(ins.a), (g(ins.b), R)); return out
    if mn in V3:
        call(mn, (v(ins.d), W), (v(ins.a), R), (v(ins.b), R)); return out
    if mn in V4:
        call(mn, (v(ins.d), W), (v(ins.a), R), (v(ins.b), R), (v(ins.c), R)); return out
    if mn == 'vsldoi':
        call(mn, (v(ins.d), W), (v(ins.a), R), (v(ins.b), R), ins.sh); return out
    if mn in ('vrefp', 'vrsqrtefp', 'vupkhsh'):
        call(mn, (v(ins.d), W), (v(ins.b), R)); return out
    if mn in ('vcfsx', 'vctsxs') and ins.imm == 0:
        call(mn, (v(ins.d), W), (v(ins.b), R)); return out
    if mn in ('vspltb', 'vsplth', 'vspltw'):
        lanes = {'vspltb': 16, 'vsplth': 8, 'vspltw': 4}[mn]
        call(mn, (v(ins.d), W), (v(ins.b), R), ins.imm & (lanes - 1)); return out
    if mn in ('vspltisb', 'vspltish', 'vspltisw'):
        call(mn, (v(ins.d), W), ins.imm); return out
    if mn in VCMP_RC:
        if ins.rc:
            call(mn + '_rc', (v(ins.d), W), (v(ins.a), R), (v(ins.b), R), (c(6), W))
        else:
            call(mn, (v(ins.d), W), (v(ins.a), R), (v(ins.b), R))
        return out
    if mn == 'vcmpgtsw' and not ins.rc:
        call(mn, (v(ins.d), W), (v(ins.a), R), (v(ins.b), R)); return out
    raise Unsupported(mn + ('.' if ins.rc else ''))


# ------------------------------------------------------------------------------------------
# one function
# ------------------------------------------------------------------------------------------
def synced(reg):
    """Registers that live in the guest context (snapshots and the zero do not)."""
    return reg[0] in 'gfvc' or reg in ('xer', 'lr', 'ctr')


def is_crf(reg):
    return reg[0] == 'c' and reg != 'ctr'


def reg_order(reg):
    kind = {'g': 0, 'f': 1, 'v': 2, 'c': 3}.get(reg[0] if reg != 'ctr' else '?', 4)
    return (kind, int(reg[1:]) if kind < 4 else 0, reg)


# ---- register sets as bit masks (the summaries of what a function touches) ----
REG_LIST = ([f'g{i}' for i in range(32)] + [f'f{i}' for i in range(32)] + [f'v{i}' for i in range(32)]
            + [f'c{i}' for i in range(8)] + ['xer', 'lr', 'ctr'])
REG_BIT = {r: 1 << i for i, r in enumerate(REG_LIST)}
ALL_REGS = (1 << len(REG_LIST)) - 1
TOP = -1                          # a callee nothing is known about


def mask_of(regs):
    m = 0
    for r in regs:
        m |= REG_BIT.get(r, 0)
    return m


def regs_of(mask):
    return {r for r in REG_LIST if mask & REG_BIT[r]}


class Node:
    """A step of a block: micro-operations ('op'), or a call ('sync': the context must be right)."""
    __slots__ = ('kind', 'ops', 'use', 'defs', 'info', 'dirty', 'live', 'acc', 'chg')

    def __init__(self, kind, info=None):
        self.kind = kind
        self.ops = []
        self.info = info          # sync: (kind, target, address)
        self.use = set()
        self.defs = set()
        self.dirty = set()        # sync: registers to store before the call
        self.live = set()         # sync: registers to load after it
        self.acc = None           # sync: registers the callee may read or write (None: any)
        self.chg = None           # sync: registers the callee may change (None: any)


def node_from_ops(ops):
    """Use/def of a list of micro-operations run in order."""
    n = Node('op')
    n.ops = ops
    use, defs = set(), set()
    for op in ops:
        if op[0] != 'call':
            continue
        for a in op[2]:
            if isinstance(a, tuple) and len(a) == 2 and a[1] in (R, M) and a[0] not in defs:
                use.add(a[0])
        for a in op[2]:
            if isinstance(a, tuple) and len(a) == 2 and a[1] in (W, M):
                defs.add(a[0])
    n.use, n.defs = use, defs
    return n


class Func:
    def __init__(self, tr, start):
        self.tr = tr
        self.start = start
        lay = tr.lay
        self.blocks = explore(tr.img, lay, start)
        cs = lay.cs.get(start)
        self.snap = cs['snap'] if cs else {}
        restores = cs['restores'] if cs else {}
        self.nodes = {}           # block start -> [Node]
        self.term = {}            # block start -> (kind, cond, target, extra)
        for bs, b in self.blocks.items():
            nodes = []
            pending = []

            def flush_ops():
                if pending:
                    nodes.append(node_from_ops(list(pending)))
                    pending.clear()

            for addr, ins, act in b.insns:
                if tr.trace:
                    flush_ops()
                    nodes.append(Node('sync', info=('step', None, addr)))
                if act is not None:
                    kind, cond, tgt, bins = act
                    if kind == 'nop':
                        continue
                    if cond is not None:
                        raise Unsupported(f'conditional {kind}')
                    if kind == 'call':
                        if tgt not in lay.funcs:
                            raise Unsupported('call to an address that is not a function')
                        pending.append(('call', 'p2_li', [('lr', W), addr + 4]))
                    elif kind == 'lrcall':
                        pending.append(('call', 'p2_mtctr', [('ctr', W), ('lr', R)]))
                    flush_ops()
                    nodes.append(Node('sync', info=(kind, tgt, addr)))
                    continue
                if ins is None:
                    continue
                for op in lift(ins, lay, restores):
                    if op[0] == 'sc':
                        flush_ops()
                        nodes.append(Node('sync', info=('sc', None, addr)))
                    else:
                        pending.append(op)
            flush_ops()
            t = b.term
            if tr.trace and len(t) > 3 and t[3] is not None:
                nodes.append(Node('sync', info=('step', None, t[3].addr)))
            self.nodes[bs] = nodes
            if t[0] in ('tail',) and t[2] not in lay.funcs:
                raise Unsupported('leaves to an address that is not a function')
            if t[0] == 'switch':
                for case in t[2]:
                    if not (start <= case < lay.funcs[start]) and case not in lay.funcs:
                        raise Unsupported('switch case that is not a function')
            self.term[bs] = t

    # ---- dataflow ----
    def succs(self, bs):
        t = self.term[bs]
        kind, cond, tgt = t[0], t[1], t[2]
        nxt = self.next_addr(bs)
        out = []
        if kind == 'fall':
            return [tgt]
        if kind == 'goto':
            out.append(tgt)
        elif kind == 'switch':
            lo, hi = self.start, self.tr.lay.funcs[self.start]
            out += [x for x in tgt if lo <= x < hi]
        if cond is not None:
            out.append(nxt)
        return [x for x in out if x in self.blocks]

    def next_addr(self, bs):
        t = self.term[bs]
        return t[3].addr + 4 if len(t) > 3 and t[3] is not None else None

    def analyse(self):
        order = sorted(self.blocks)
        summ = self.tr.summaries
        if summ:
            for bs in order:
                for n in self.nodes[bs]:
                    if n.kind == 'sync' and n.info[0] == 'call' and n.info[1] in summ:
                        acc, chg = summ[n.info[1]]
                        if acc != ALL_REGS:
                            n.acc = regs_of(acc)
                        if chg != ALL_REGS:
                            n.chg = regs_of(chg)
        succs = {b: self.succs(b) for b in order}
        allsync = {r for r in REG_LIST}

        # 1. backward: registers whose value an instruction still reads (not counting write-backs)
        tin = {b: set() for b in order}
        tafter = {}                                  # sync node -> registers read after it
        changed = True
        while changed:
            changed = False
            for bs in reversed(order):
                t = self.term[bs]
                live = set()
                for s in succs[bs]:
                    live |= tin[s]
                if t[1] is not None:
                    live |= cond_regs(t[1])[0]
                if t[0] == 'switch':
                    live.add('ctr')
                for n in reversed(self.nodes[bs]):
                    if n.kind == 'sync':
                        tafter[id(n)] = live & allsync
                        if n.info[0] != 'step':
                            live = live - (allsync if n.chg is None else n.chg)
                    else:
                        live = (live - {r for r in n.defs if r not in n.use}) | n.use
                if live != tin[bs]:
                    tin[bs] = live
                    changed = True

        # 2. forward: "stale" registers. After a call that may change a register nobody reads
        # again, the register is not reloaded: its local is then not valid, the context is.
        # (Before, such a register was reloaded whenever a later write-back on some other path
        # could include it.) Where a stale path meets a path on which the register is waiting
        # to be written back, that path writes it back on the edge (self.flush), so that a
        # write-back never stores a stale local. Such an edge inside a loop would write back on
        # every turn for a call made once outside the loop; the calls outside that loop then
        # keep the old rule for that register: reload after the call.
        lazy = self.tr.lazy
        eager = set()                                # (sync node, register): reload as before
        comp = self.loops(order, succs)
        while True:
            sin = {b: set() for b in order}
            changed = True
            while changed:
                changed = False
                for bs in order:
                    st = set(sin[bs])
                    for n in self.nodes[bs]:
                        if n.kind == 'sync':
                            if n.info[0] != 'step':
                                chg = allsync if n.chg is None else n.chg
                                if lazy:
                                    st |= {r for r in chg if (id(n), r) not in eager}
                                st -= tafter[id(n)]
                        else:
                            st -= n.defs
                    t = self.term[bs]
                    if t[1] is not None:
                        st -= cond_regs(t[1])[1]
                    for s in succs[bs]:
                        if not st <= sin[s]:
                            sin[s] |= st
                            changed = True
            # forward: registers that may differ from the context
            din = {b: set() for b in order}
            dterm = {}
            changed = True
            while changed:
                changed = False
                for bs in order:
                    d = din[bs] - sin[bs]
                    for n in self.nodes[bs]:
                        if n.kind == 'sync':
                            if n.acc is None:
                                n.dirty = set(d)
                                d = set()
                            else:                      # the callee never looks at the rest: it stays local
                                n.dirty = d & n.acc
                                d = d - n.acc
                        else:
                            d |= {r for r in n.defs if synced(r)}
                    t = self.term[bs]
                    if t[1] is not None:
                        d |= cond_regs(t[1])[1]
                    dterm[bs] = d
                    for s in succs[bs]:
                        if not d <= din[s]:
                            din[s] |= d
                            changed = True
            flush = {}
            for bs in order:
                for s in succs[bs]:
                    f = dterm[bs] & sin[s]
                    if f:
                        flush[(bs, s)] = f
            more = set()
            for (p, s), f in flush.items():
                if comp[p] != comp[s]:
                    continue                           # not in a loop
                for bs in order:
                    if comp[bs] == comp[p]:
                        continue
                    for n in self.nodes[bs]:
                        if n.kind == 'sync' and n.info[0] != 'step':
                            more |= {(id(n), r) for r in f if n.chg is None or r in n.chg}
            if more <= eager:
                break
            eager |= more
        self.dterm = dterm
        self.flush = flush
        # 3. backward: registers whose local value is still needed, write-backs included
        lin = {b: set() for b in order}
        self.lout = {}
        changed = True
        while changed:
            changed = False
            for bs in reversed(order):
                t = self.term[bs]
                live = set()
                for s in succs[bs]:
                    live |= lin[s]
                    live |= flush.get((bs, s), set())
                self.lout[bs] = set(live)
                if self.exits(bs):
                    live |= dterm[bs]
                if t[1] is not None:
                    u, d = cond_regs(t[1])
                    live |= u
                if t[0] == 'switch':
                    live.add('ctr')
                for n in reversed(self.nodes[bs]):
                    if n.kind == 'sync':
                        if n.chg is None:
                            n.live = {r for r in live if synced(r)}
                        else:                      # what the callee leaves alone is still good locally
                            n.live = live & n.chg
                        live = (live - n.live) | n.dirty
                    else:
                        live = (live - {r for r in n.defs if r not in n.use}) | n.use
                if live != lin[bs]:
                    lin[bs] = live
                    changed = True
        self.lin = lin

    @staticmethod
    def loops(order, succs):
        """block -> number of its strongly connected component (blocks of one loop nest share one;
        a block in no loop has a number of its own, also when it jumps to itself: that case is
        told apart by the caller comparing the two ends of an edge)."""
        index, low, comp, stack, on = {}, {}, {}, [], set()
        count = [0]
        for root in order:
            if root in index:
                continue
            work = [(root, iter(succs[root]))]
            index[root] = low[root] = len(index)
            stack.append(root); on.add(root)
            while work:
                v, it = work[-1]
                for w in it:
                    if w not in index:
                        index[w] = low[w] = len(index)
                        stack.append(w); on.add(w)
                        work.append((w, iter(succs[w])))
                        break
                    if w in on:
                        low[v] = min(low[v], index[w])
                else:
                    work.pop()
                    if work:
                        low[work[-1][0]] = min(low[work[-1][0]], low[v])
                    if low[v] == index[v]:
                        while True:
                            w = stack.pop(); on.discard(w)
                            comp[w] = count[0]
                            if w == v:
                                break
                        count[0] += 1
        return comp

    def facts(self):
        """What the summary of this function is built from (see solve_summaries):
        (mentioned, changed, kept, callees, deps) with register sets as masks.

        mentioned  every context register an instruction of the function reads or writes
        changed    registers it writes and does not put back
        kept       registers it puts back before every way out: the old port's callee-save
                   snapshot is taken at entry, and a restore from it reaches every exit
        callees    functions called or left to (TOP: an indirect call, a syscall)
        deps       {register bit: callees} for kept registers: the calls that are not followed by
                   a restore on some path out. Only those can make the register change.
        """
        start, lay = self.start, self.tr.lay
        cands = {g(int(k)) for k, off in self.snap.items() if off is None}
        mention, defs, callees = set(), set(), set()
        for k, off in self.snap.items():
            mention.add(g(int(k)) if off is None else g(1))

        def restored(op):
            """The register a micro-operation restores from its entry snapshot, or None."""
            if op[0] == 'call' and op[1] == 'p2_mflr' and op[2][1][0][0] == 's':
                r = op[2][0][0]
                if r in cands and op[2][1][0] == 's' + r[1:]:
                    return r
            return None

        def sync_targets(n):
            kind, tgt, _ = n.info
            if kind == 'step':
                return ()
            return (tgt,) if kind == 'call' else (TOP,)

        exit_to = {}
        for bs in self.blocks:
            t = self.term[bs]
            kind = t[0]
            u, d = cond_regs(t[1])
            mention |= u | d
            defs |= d
            if kind == 'switch':
                mention.add('ctr')
            if kind in ('fall', 'goto'):
                pass
            elif kind in ('ret', 'end'):
                exit_to[bs] = ()
            elif kind == 'tail':
                exit_to[bs] = (t[2],)
            elif kind == 'offend':
                ft = lay.fallthrough.get(start, 0)
                exit_to[bs] = (ft,) if ft else ()
            elif kind == 'switch':
                fend = lay.funcs[start]
                exit_to[bs] = tuple(x for x in t[2] if not start <= x < fend) + (TOP,)
            else:
                exit_to[bs] = (TOP,)
            callees.update(exit_to.get(bs, ()))
            for n in self.nodes[bs]:
                if n.kind == 'sync':
                    callees.update(sync_targets(n))
                    continue
                for op in n.ops:
                    if op[0] != 'call':
                        continue
                    for a in op[2]:
                        if isinstance(a, tuple) and len(a) == 2 and synced(a[0]):
                            mention.add(a[0])
                            if a[1] in (W, M) and restored(op) is None:
                                defs.add(a[0])
        # backward: registers for which a way out is reachable without passing their restore
        never = set()
        deps = {r: set() for r in cands}
        order = sorted(self.blocks, reverse=True)
        nin = {b: set() for b in order}
        changed = True
        while changed:
            changed = False
            for bs in order:
                nr = set()
                for s in self.succs(bs):
                    nr |= nin[s]
                if bs in exit_to:
                    nr = set(cands)
                    for r in cands:
                        deps[r].update(exit_to[bs])
                for n in reversed(self.nodes[bs]):
                    if n.kind == 'sync':
                        tg = sync_targets(n)
                        for r in nr:
                            deps[r].update(tg)
                        continue
                    for op in reversed(n.ops):
                        if op[0] != 'call':
                            continue
                        r = restored(op)
                        if r is not None:
                            nr.discard(r)
                            continue
                        for a in op[2]:
                            if isinstance(a, tuple) and len(a) == 2 and a[1] in (W, M) and a[0] in nr:
                                never.add(a[0])
                if nr != nin[bs]:
                    nin[bs] = nr
                    changed = True
        kept = cands - never
        return (mask_of(mention), mask_of(defs - kept), mask_of(kept), tuple(sorted(callees)),
                {REG_BIT[r]: tuple(sorted(deps[r])) for r in kept if deps[r]})

    def exits(self, bs):
        """Does this block's terminator leave the function (on some path)?"""
        return self.term[bs][0] not in ('fall', 'goto')


def cond_regs(cond):
    if cond is None:
        return set(), set()
    if cond[0] == 'cr':
        return {c(cond[1])}, set()
    if cond[0] in ('dnz', 'dz'):
        return {'ctr'}, {'ctr'}
    return set(), set()


# ------------------------------------------------------------------------------------------
# IR
# ------------------------------------------------------------------------------------------
REG_TYPE = {'g': 'i64', 'f': 'double', 'v': '<2 x i64>', 'c': 'i8', 's': 'i64'}


def reg_type(reg):
    if reg in ('lr', 'ctr', 'zero'):
        return 'i64'
    if reg == 'xer':
        return 'i32'
    return REG_TYPE[reg[0]]


class Emitter:
    def __init__(self, tr, fn):
        self.tr = tr
        self.fn = fn
        self.o = []
        self.n = 0
        self.regs = set()
        self.decls = tr.decls

    def tmp(self):
        self.n += 1
        return f'%t{self.n}'

    def gep(self, off):
        t = self.tmp()
        self.o.append(f'  {t} = getelementptr inbounds i8, ptr %ctx, i64 {off}')
        return t

    def load_regs(self, regs):
        """context -> local slots"""
        regs = sorted((r for r in regs if synced(r)), key=reg_order)
        crs = [r for r in regs if is_crf(r)]
        o = self.o
        for r in regs:
            self.regs.add(r)
            if is_crf(r):
                continue
            if r[0] == 'v':
                p = self.gep(OFF_VR + 16 * int(r[1:]))
                self.use_decl('p2_vr_get', 'ptr, ptr')
                o.append(f'  call void @p2_vr_get(ptr %{r}, ptr {p})')
                continue
            off = {'g': OFF_GPR, 'f': OFF_FPR}.get(r[0])
            if r == 'lr': off = OFF_LR
            elif r == 'ctr': off = OFF_CTR
            elif r == 'xer': off = OFF_XER
            else: off += 8 * int(r[1:])
            p = self.gep(off)
            t = self.tmp()
            ty = reg_type(r)
            o.append(f'  {t} = load {ty}, ptr {p}')
            o.append(f'  store {ty} {t}, ptr %{r}')
        if crs:
            p = self.gep(OFF_CR)
            cr = self.tmp()
            o.append(f'  {cr} = load i32, ptr {p}')
            for r in crs:
                sh = 28 - 4 * int(r[1:])
                a, b, t = self.tmp(), self.tmp(), self.tmp()
                o.append(f'  {a} = lshr i32 {cr}, {sh}')
                o.append(f'  {b} = and i32 {a}, 15')
                o.append(f'  {t} = trunc i32 {b} to i8')
                o.append(f'  store i8 {t}, ptr %{r}')

    def store_regs(self, regs):
        """local slots -> context"""
        regs = sorted((r for r in regs if synced(r)), key=reg_order)
        crs = [r for r in regs if is_crf(r)]
        o = self.o
        for r in regs:
            self.regs.add(r)
            if is_crf(r):
                continue
            if r[0] == 'v':
                p = self.gep(OFF_VR + 16 * int(r[1:]))
                self.use_decl('p2_vr_put', 'ptr, ptr')
                o.append(f'  call void @p2_vr_put(ptr {p}, ptr %{r})')
                continue
            off = {'g': OFF_GPR, 'f': OFF_FPR}.get(r[0])
            if r == 'lr': off = OFF_LR
            elif r == 'ctr': off = OFF_CTR
            elif r == 'xer': off = OFF_XER
            else: off += 8 * int(r[1:])
            p = self.gep(off)
            t = self.tmp()
            ty = reg_type(r)
            o.append(f'  {t} = load {ty}, ptr %{r}')
            o.append(f'  store {ty} {t}, ptr {p}')
        if crs:
            p = self.gep(OFF_CR)
            cr = self.tmp()
            o.append(f'  {cr} = load i32, ptr {p}')
            mask = 0
            for r in crs:
                mask |= 0xF << (28 - 4 * int(r[1:]))
            t = self.tmp()
            o.append(f'  {t} = and i32 {cr}, {(~mask) & 0xFFFFFFFF}')
            cr = t
            for r in crs:
                sh = 28 - 4 * int(r[1:])
                a, b, s, t = self.tmp(), self.tmp(), self.tmp(), self.tmp()
                o.append(f'  {a} = load i8, ptr %{r}')
                o.append(f'  {b} = zext i8 {a} to i32')
                o.append(f'  {s} = shl i32 {b}, {sh}')
                o.append(f'  {t} = or i32 {cr}, {s}')
                cr = t
            o.append(f'  store i32 {cr}, ptr {p}')

    def use_decl(self, name, sig):
        self.decls[name] = sig

    def op(self, op):
        if op[0] == 'fence':
            self.o.append(f'  fence {op[1]}')
            return
        _, name, args = op
        parts, sig = [], []
        for a in args:
            if isinstance(a, int):
                parts.append(f'i64 {a}')
                sig.append('i64')
            elif a == VMB:
                parts.append('ptr %vmb'); sig.append('ptr')
            elif a == CTX:
                parts.append('ptr %ctx'); sig.append('ptr')
            else:
                self.regs.add(a[0])
                parts.append(f'ptr %{a[0]}'); sig.append('ptr')
        self.use_decl(name, ', '.join(sig))
        self.o.append(f'  call void @{name}({", ".join(parts)})')

    def cond(self, cond):
        """i1 value of a branch condition (decrementing CTR where the branch does)."""
        o = self.o
        if cond[0] == 'cr':
            r = c(cond[1])
            self.regs.add(r)
            a, b, t = self.tmp(), self.tmp(), self.tmp()
            o.append(f'  {a} = load i8, ptr %{r}')
            o.append(f'  {b} = and i8 {a}, {cond[2]}')
            o.append(f'  {t} = icmp {"ne" if cond[3] else "eq"} i8 {b}, 0')
            return t
        self.regs.add('ctr')
        a, b, m, t = self.tmp(), self.tmp(), self.tmp(), self.tmp()
        o.append(f'  {a} = load i64, ptr %ctr')
        o.append(f'  {b} = add i64 {a}, -1')
        o.append(f'  {m} = and i64 {b}, 4294967295')
        o.append(f'  store i64 {m}, ptr %ctr')
        o.append(f'  {t} = icmp {"ne" if cond[0] == "dnz" else "eq"} i64 {m}, 0')
        return t

    def drain(self):
        """Run the old port's pending cross-function jumps (DRAIN_TRAMPOLINE)."""
        if self.tr.hooks:
            return
        k = self.tmp()[2:]
        o = self.o
        o.append(f'  br label %dr{k}')
        o.append(f'dr{k}:')
        o.append(f'  %df{k} = load ptr, ptr @g_trampoline_fn')
        o.append(f'  %dz{k} = icmp eq ptr %df{k}, null')
        o.append(f'  br i1 %dz{k}, label %dd{k}, label %db{k}, !prof !1')
        o.append(f'db{k}:')
        o.append(f'  store ptr null, ptr @g_trampoline_fn')
        o.append(f'  call void %df{k}(ptr %ctx)')
        o.append(f'  br label %dr{k}')
        o.append(f'dd{k}:')

    def call_function(self, target):
        tr = self.tr
        if tr.hooks:
            self.o.append(f'  call void @p2t_call(ptr %ctx, i32 {target})')
        elif target in tr.translated:
            tr.new_refs.add(target)
            self.o.append(f'  call void @{tr.new_sym(target)}(ptr %ctx)')
        else:
            tr.old_refs.add(target)
            self.o.append(f'  call void @{tr.old_sym(target)}(ptr %ctx)')
            self.drain()

    def leave_to(self, target):
        """Continue in another function and return (flush already emitted)."""
        tr = self.tr
        o = self.o
        if tr.hooks:
            o.append(f'  call void @p2t_tail(ptr %ctx, i32 {target})')
            o.append('  ret void')
        elif target in tr.translated:
            tr.new_refs.add(target)
            o.append(f'  musttail call void @{tr.new_sym(target)}(ptr %ctx)')
            o.append('  ret void')
        else:
            tr.old_refs.add(target)
            o.append(f'  call void @{tr.old_sym(target)}(ptr %ctx)')
            self.drain()
            o.append('  ret void')

    def edge(self, bs, tgt):
        """Label for the jump from block bs to block tgt (through a write-back where one is due)."""
        if (bs, tgt) not in self.fn.flush:
            return f'%L{tgt:08X}'
        if (bs, tgt) not in self.edges:
            self.edges.append((bs, tgt))
        return f'%F{bs:08X}_{tgt:08X}'

    def edge_blocks(self):
        for bs, tgt in self.edges:
            self.o.append(f'F{bs:08X}_{tgt:08X}:')
            self.store_regs(self.fn.flush[(bs, tgt)])
            self.o.append(f'  br label %L{tgt:08X}')
        self.edges = []

    def sync(self, node):
        kind, tgt, addr = node.info
        o = self.o
        self.store_regs(node.dirty)
        if kind == 'call':
            self.call_function(tgt)
        elif kind == 'sc':
            o.append('  call void @lv2_syscall(ptr %ctx)')
        elif kind == 'step':
            o.append(f'  call void @p2t_step(ptr %ctx, i32 {addr})')
        elif kind in ('icall', 'lrcall'):
            o.append('  call void @ps3_indirect_call(ptr %ctx)')
            self.drain()
        else:
            raise Unsupported(kind)
        self.load_regs(node.live)

    def emit(self):
        fn, tr, o = self.fn, self.tr, self.o
        lay = tr.lay
        start = fn.start
        fend = lay.funcs[start]
        body_mark = len(o)
        # body
        self.edges = []
        for bs in sorted(fn.blocks):
            self.edge_blocks()
            o.append(f'L{bs:08X}:')
            for node in fn.nodes[bs]:
                if node.kind == 'sync':
                    self.sync(node)
                    continue
                for op in node.ops:
                    self.op(op)
            t = fn.term[bs]
            kind, cond, tgt = t[0], t[1], t[2]
            nxt = fn.next_addr(bs)
            dirty = fn.dterm[bs]
            if kind == 'fall':
                o.append(f'  br label {self.edge(bs, tgt)}')
                continue
            if kind == 'goto':
                if cond is None:
                    o.append(f'  br label {self.edge(bs, tgt)}')
                else:
                    cv = self.cond(cond)
                    o.append(f'  br i1 {cv}, label {self.edge(bs, tgt)}, label {self.edge(bs, nxt)}')
                continue
            if kind == 'switch':
                self.regs.add('ctr')
                a, b = self.tmp(), self.tmp()
                o.append(f'  {a} = load i64, ptr %ctr')
                o.append(f'  {b} = trunc i64 {a} to i32')
                arms, outside = [], []
                for case in tgt:
                    if start <= case < fend:
                        arms.append(f'i32 {case}, label {self.edge(bs, case)}')
                    else:
                        arms.append(f'i32 {case}, label %X{bs:08X}_{case:08X}')
                        outside.append(case)
                o.append(f'  switch i32 {b}, label %X{bs:08X} [ {" ".join(arms)} ]')
                for case in outside:
                    o.append(f'X{bs:08X}_{case:08X}:')
                    self.store_regs(dirty)
                    self.leave_to(case)
                o.append(f'X{bs:08X}:')
                self.store_regs(dirty)
                o.append('  call void @ps3_indirect_call(ptr %ctx)')
                self.drain()
                o.append('  ret void')
                continue
            # everything else leaves the function, perhaps conditionally
            if cond is not None:
                cv = self.cond(cond)
                o.append(f'  br i1 {cv}, label %X{bs:08X}, label {self.edge(bs, nxt)}')
                o.append(f'X{bs:08X}:')
            self.store_regs(dirty)
            if kind in ('ret', 'end'):
                o.append('  ret void')
            elif kind == 'tail':
                self.leave_to(tgt)
            elif kind == 'offend':
                ft = lay.fallthrough.get(start, 0)
                if ft:
                    self.leave_to(ft)
                else:
                    o.append('  ret void')
            elif kind in ('itail', 'itail_drain'):
                o.append('  call void @ps3_indirect_call(ptr %ctx)')
                self.drain()
                o.append('  ret void')
            else:
                raise Unsupported(kind)
        self.edge_blocks()
        body = o[body_mark:]
        del o[body_mark:]
        # entry: slots, registers read before written, callee-save snapshots
        head = [f'define void @{tr.new_sym(start)}(ptr %ctx) #0 {{', 'entry:']
        o_save = self.o
        self.o = pre = []
        entry_live = set(fn.lin[start])
        snaps = []
        for reg, off in sorted(fn.snap.items(), key=lambda kv: int(kv[0])):
            s = f's{reg}'
            if off is None:
                entry_live.add(g(int(reg)))
                snaps.append(('call', 'p2_mflr', [(s, W), (g(int(reg)), R)]))
            else:
                entry_live.add(g(1))
                snaps.append(('call', 'p2_ld', [VMB, (s, W), (g(1), R), off]))
        self.load_regs(entry_live)
        for op in snaps:
            self.op(op)
        pre.append(f'  br label %L{start:08X}')
        self.o = o_save
        for r in sorted(self.regs, key=reg_order):
            ty = reg_type(r)
            head.append(f'  %{r} = alloca {ty}' + (', align 16' if r[0] == 'v' else ''))
        if 'zero' in self.regs:
            head.append('  store i64 0, ptr %zero')
        head.append('  %vmb = load ptr, ptr @vm_base')
        return '\n'.join(head + pre + body + ['}', ''])


class Translator:
    def __init__(self, img, lay, prefix='p2f_', hooks=False, trace=False, abi='plain', as_old=False):
        self.img = img
        self.lay = lay
        self.prefix = prefix
        self.abi = abi              # how the old port's func_XXXXXXXX symbols are spelt (they are C++ functions)
        self.as_old = as_old        # define the new functions under the old symbols: they replace the old ones
        self.hooks = hooks          # tests: calls and jumps to other functions go to p2t_call / p2t_tail
        self.trace = trace          # tests: p2t_step(ctx, address) with the context right before every instruction
        self.translated = set()
        self.lazy = True            # no reload after a call for a register that is only written back later
        self.summaries = {}         # function -> (registers it may read or write, registers it may change)
        self.old_refs = set()
        self.new_refs = set()
        self.decls = {}
        self.why = {}

    def old_sym(self, addr):
        """IR name of the old port's void func_XXXXXXXX(ppu_context*)."""
        n = f'func_{addr:08X}'
        if self.abi == 'msvc':
            return f'"?{n}@@YAXPEAUppu_context@@@Z"'
        if self.abi == 'itanium':
            return f'_Z{len(n)}{n}P11ppu_context'
        return n

    def new_sym(self, addr):
        return self.old_sym(addr) if self.as_old else f'{self.prefix}{addr:08X}'

    def lift(self, start):
        """Func ready to emit, or None with the reason in self.why."""
        if start in self.lay.keep_old:
            self.why[start] = 'patched by hand in the old port'
            return None
        if start in self.lay.hle_stubs:
            self.why[start] = 'import stub'
            return None
        try:
            return Func(self, start)
        except Unsupported as e:
            self.why[start] = f'unsupported: {e}'
            return None

    def function_ir(self, start):
        fn = self.lift(start)
        if fn is None:
            return None
        fn.analyse()
        return Emitter(self, fn).emit()

    def module(self, starts, name):
        self.decls = {}
        self.old_refs = set()
        self.new_refs = set()
        bodies = []
        for s in starts:
            ir = self.function_ir(s)
            if ir is None:
                raise SystemExit(f'{s:08X} listed as translated but cannot be: {self.why.get(s)}')
            bodies.append(ir)
        defined = set(starts)
        o = [f'; {name}: {len(starts)} PPU functions, generated by ppu_xlate.py', '',
             '@vm_base = external global ptr',
             '@g_trampoline_fn = external thread_local global ptr', '']
        for nm, sig in sorted(self.decls.items()):
            o.append(f'declare void @{nm}({sig})')
        o.append('declare void @ps3_indirect_call(ptr)')
        o.append('declare void @lv2_syscall(ptr)')
        if self.hooks:
            o.append('declare void @p2t_call(ptr, i32)')
            o.append('declare void @p2t_tail(ptr, i32)')
            o.append('declare void @p2t_step(ptr, i32)')
        for t in sorted(self.old_refs):
            o.append(f'declare void @{self.old_sym(t)}(ptr)')
        for t in sorted(self.new_refs - defined):
            o.append(f'declare void @{self.new_sym(t)}(ptr)')
        o.append('')
        o += bodies
        o.append('attributes #0 = { nounwind uwtable }')   # unwind tables: Windows longjmp (thread exit) walks these frames
        o.append('!1 = !{!"branch_weights", i32 2000, i32 1}')
        o.append('')
        return '\n'.join(o)


# ------------------------------------------------------------------------------------------
# summaries: what a call can read and change
# ------------------------------------------------------------------------------------------
def solve_summaries(facts):
    """{function: (accessed, changed)} from the per-function facts (Func.facts).

    accessed: the context registers the function or anything it calls may read or write. A caller
    writes back only these before the call; the rest stay in its locals, and the callee neither
    sees nor disturbs their (stale) context slots.
    changed (a subset): the registers that may hold another value afterwards. A caller reloads only
    these. A register the function restores from its entry snapshot before every way out is not
    changed, whatever the function and its callees do with it in between.

    A callee that is not in `facts` (old code, an import, an indirect call) counts as touching
    everything. Recursion is solved as the least fixed point; both sets only grow.
    """
    acc = {f: v[0] for f, v in facts.items()}
    chg = {f: v[1] for f, v in facts.items()}
    callers = {}
    for f, v in facts.items():
        for u in v[3]:
            callers.setdefault(u, []).append(f)
    work = list(facts)
    queued = set(work)
    while work:
        f = work.pop()
        queued.discard(f)
        _, local, kept, callees, deps = facts[f]
        a, c = acc[f], local
        for u in callees:
            a |= acc.get(u, ALL_REGS)
            c |= chg.get(u, ALL_REGS) & ~kept
        for bit, us in deps.items():
            for u in us:
                if chg.get(u, ALL_REGS) & bit:
                    c |= bit
                    break
        c &= a
        if a != acc[f] or c != chg[f]:
            acc[f], chg[f] = a, c
            for p in callers.get(f, ()):
                if p not in queued:
                    queued.add(p)
                    work.append(p)
    return {f: (acc[f], chg[f]) for f in facts}


def _facts(start):
    tr = _G['tr']
    fn = tr.lift(start)
    return start, (fn.facts() if fn is not None else None)


def compute_summaries(pool, translated):
    """Summaries of the translated functions (everything else is unknown to callers)."""
    facts = {s: v for s, v in pool.map(_facts, sorted(translated), chunksize=64) if v is not None}
    return solve_summaries(facts)


def program_summaries(elf, layout, jobs=None):
    """Summaries of every function the translator takes (what build.py uses for a full build)."""
    with Pool(jobs or os.cpu_count() or 1, _init, (elf, layout, 'p2f_')) as pool:
        lay = load_layout(layout)
        res = pool.map(_check, lay.order, chunksize=64)
        return compute_summaries(pool, {s for s, ok, _ in res if ok})


def summary_stats(summ):
    n = len(summ) or 1
    full = sum(1 for a, c in summ.values() if c == ALL_REGS)
    acc = sum(bin(a).count('1') for a, c in summ.values()) / n
    chg = sum(bin(c).count('1') for a, c in summ.values()) / n
    return (f'{len(summ)} summaries: on average a call reads or writes {acc:.0f} and changes {chg:.0f} of '
            f'{len(REG_LIST)} registers; {full} functions may change all of them')


# ------------------------------------------------------------------------------------------
# driver
# ------------------------------------------------------------------------------------------
_G = {}


def _init(elf, layout, prefix, abi='plain', as_old=False):
    _G['tr'] = Translator(Image(elf), load_layout(layout), prefix, abi=abi, as_old=as_old)


def load_layout(path):
    lay = Layout(path)
    j = json.load(open(path))
    lay.cs = {int(k): {'snap': val['snap'], 'restores': {int(a): r for a, r in val['restores'].items()}}
              for k, val in j.get('cs', {}).items()}
    lay.keep_old = set(j.get('keep_old', []))
    return lay


def read_list(path):
    """Function addresses from a file: hex numbers or func_XXXXXXXX names, # comments."""
    out = set()
    for line in open(path):
        for w in line.split('#')[0].split():
            out.add(int(w[5:] if w.startswith('func_') else w, 16))
    return out


def _check(start):
    tr = _G['tr']
    ok = tr.lift(start) is not None
    return start, ok, tr.why.get(start)


def _chunk(job):
    idx, starts, translated, out, name, summaries = job
    tr = _G['tr']
    tr.translated = translated
    tr.summaries = summaries or {}
    tr.lazy = summaries is not None
    path = os.path.join(out, f'{name}_{idx:03d}.ll')
    with open(path, 'w', newline='\n') as fh:
        fh.write(tr.module(starts, f'{name}_{idx:03d}'))
    return path, len(starts)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('elf')
    ap.add_argument('--layout', required=True)
    ap.add_argument('-o', '--out', required=True)
    ap.add_argument('--name', default='ppu')
    ap.add_argument('--prefix', default='p2f_')
    ap.add_argument('--chunks', type=int, default=16)
    ap.add_argument('--jobs', type=int, default=os.cpu_count() or 1)
    ap.add_argument('--only', help='file with the functions to translate (hex addresses or func_XXXXXXXX names)')
    ap.add_argument('--abi', choices=['plain', 'msvc', 'itanium'], default='plain',
                    help="how the old port's func_XXXXXXXX symbols are spelt: plain C names, or C++ names "
                         'as clang-cl (msvc) or clang/gcc (itanium) write them')
    ap.add_argument('--as-old', action='store_true',
                    help='define the new functions under the old symbols, so that they replace the old ones '
                         '(wire-in; the old definitions must be removed with ppu_strip.py)')
    ap.add_argument('--lean-list', help='functions that go into their own files <name>_lean_NNN.ll '
                                        '(to be compiled with the lean memory accessors)')
    ap.add_argument('--no-summaries', action='store_true',
                    help='write back and reload every register around every call (as before the '
                         'per-callee summaries; for comparing)')
    ap.add_argument('--exact-chunks', action='store_true',
                    help='always write exactly --chunks files and one lean file, empty if need be '
                         '(a build system can then know the file names in advance)')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    lay = load_layout(a.layout)
    starts = lay.order
    if a.only:
        want = read_list(a.only)
        starts = [s for s in starts if s in want]
    lean = read_list(a.lean_list) if a.lean_list else set()
    with Pool(a.jobs, _init, (a.elf, a.layout, a.prefix, a.abi, a.as_old)) as pool:
        res = pool.map(_check, starts, chunksize=64)
        translated = {s for s, ok, _ in res if ok}
        why = {s: w for s, ok, w in res if not ok}
        tl = sorted(translated)
        summaries = None if a.no_summaries else compute_summaries(pool, translated)
        if summaries:
            print(f'{a.name}: {summary_stats(summaries)}')
        plain = [s for s in tl if s not in lean]
        per = max(1, (len(plain) + a.chunks - 1) // a.chunks)
        parts = [plain[k:k + per] for k in range(0, len(plain), per)]
        if a.exact_chunks:
            parts += [[] for _ in range(a.chunks - len(parts))]
        jobs = [(i, part, translated, a.out, a.name, summaries) for i, part in enumerate(parts)]
        hot = [s for s in tl if s in lean]
        if hot or (a.exact_chunks and a.lean_list):
            jobs.append((0, hot, translated, a.out, a.name + '_lean', summaries))
        files = pool.map(_chunk, jobs)
    # the function table: every function of the layout, new where translated
    tab = [f'; {a.name}: function table', '',
           f'%ppu2_func_entry = type {{ i32, ptr }}', '']
    names = Translator(None, lay, a.prefix, abi=a.abi, as_old=a.as_old)
    syms = {s: names.new_sym(s) if s in translated else names.old_sym(s) for s in lay.order}
    for s in lay.order:
        tab.append(f'declare void @{syms[s]}(ptr)')
    rows = ', '.join(f'%ppu2_func_entry {{ i32 {s}, ptr @{syms[s]} }}' for s in lay.order)
    tab.append(f'@{a.name}_functions = constant [{len(lay.order) + 1} x %ppu2_func_entry] '
               f'[ {rows}, %ppu2_func_entry zeroinitializer ]')
    with open(os.path.join(a.out, f'{a.name}_table.ll'), 'w', newline='\n') as fh:
        fh.write('\n'.join(tab) + '\n')
    reasons = {}
    for s, w in why.items():
        reasons.setdefault(w, []).append(s)
    with open(os.path.join(a.out, f'{a.name}.json'), 'w') as fh:
        json.dump({'translated': tl, 'old': {w: sorted(v) for w, v in reasons.items()},
                   'files': [p for p, _ in files]}, fh)
    print(f'{a.name}: {len(tl)} of {len(starts)} functions translated into {len(files)} files; '
          + '; '.join(f'{len(v)} {w}' for w, v in sorted(reasons.items())))


if __name__ == '__main__':
    main()
