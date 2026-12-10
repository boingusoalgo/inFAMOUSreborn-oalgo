#!/usr/bin/env python3
"""SPU translator for the rebuild: SPU program -> LLVM IR, one host function per guest function.

    python spu_xlate.py --raw jobmod.bin --jobmod --name jm_0308 -o jm_0308.ll
    python spu_xlate.py --elf spu_0001.elf --name spu1 -o spu1.ll
    python spu_xlate.py --raw pm.raw --base 0xA00 --entry 0x2BF0 --name pm -o pm.ll

What comes out (see README.md for the design):
  * Each guest function is one `void f(spu2_state*)`. Guest registers are local variables that
    LLVM turns into host registers; they are written back to the state only where control
    leaves the function (calls, returns, channel instructions).
  * Instruction semantics are calls to spu2_op_* from rt/spu2_sem.h, linked in as bitcode and
    inlined, so the translator itself contains no instruction semantics.
  * A function can be entered at its start, after each call it makes, at each channel
    instruction and at each known jump-table target. Anything else (code made at run time, a
    computed branch nobody found) runs in the interpreter until it reaches one of those entries.
  * The image descriptor carries the exact bytes that were translated; the runtime only uses the
    host code while local store still holds those bytes.

--budget adds an instruction counter and a budget check to every block (tests: the translated
code can then be compared with the interpreter instruction for instruction).
"""
import argparse
import json
import struct
import sys
import os

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from spu_ops import decode, DATA_KINDS, READS_T, DP_OPS, XF_OPS, XF_FINITE  # noqa: E402

LS_MASK = 0x3FFFC
# spu2_state offsets (rt/spu2.h; checked there with static asserts)
OFF_LS, OFF_PC, OFF_EXIT, OFF_ICOUNT, OFF_BUDGET = 2048, 2056, 2060, 2064, 2072
OFF_STOP, OFF_INTEN, OFF_DIRTY, OFF_SRR0, OFF_DEPTH = 2080, 2084, 2088, 2092, 2096
EXIT_STOP, EXIT_HALT, EXIT_BUDGET, EXIT_TRAP = 1, 2, 3, 4
MAX_DEPTH = 48

COND_BR = ('brz', 'brnz', 'brhz', 'brhnz')
COND_BI = ('biz', 'binz', 'bihz', 'bihnz')
CALLS = ('brsl', 'brasl', 'bisl')
# instructions that end a block (control flow, or a possible exit in the middle)
ENDS_BLOCK = {'br', 'bi', 'stop', 'halt', 'rdch', 'wrch', 'rchcnt', 'sync', 'trap'}


# ------------------------------------------------------------------------------------------
# loading
# ------------------------------------------------------------------------------------------
class Image:
    def __init__(self):
        self.mem = {}            # address -> instruction word, for every loaded word
        self.bytes = {}          # address -> the 4 raw bytes
        self.entry = 0
        self.seeds = set()       # function starts
        self.entries = set()     # extra entry addresses (jump-table targets, hand-built links)

    def load_raw(self, data, base):
        for off in range(0, len(data) - 3, 4):
            self.mem[base + off] = struct.unpack_from('>I', data, off)[0]
            self.bytes[base + off] = data[off:off + 4]

    def load_elf(self, data):
        if data[:4] != b'\x7fELF' or data[5] != 2 or struct.unpack_from('>H', data, 0x12)[0] != 23:
            raise SystemExit('not a big-endian SPU ELF')
        self.entry = struct.unpack_from('>I', data, 0x18)[0]
        phoff = struct.unpack_from('>I', data, 0x1C)[0]
        phentsize, phnum = struct.unpack_from('>HH', data, 0x2A)
        for i in range(phnum):
            p_type, p_off, p_vaddr, _, p_filesz, _, p_flags, _ = struct.unpack_from('>IIIIIIII', data, phoff + i * phentsize)
            if p_type == 1 and p_filesz:
                self.load_raw(data[p_off:p_off + p_filesz], p_vaddr)


def jobmod_seeds(raw, base):
    """Entry points of a WWS job module that no branch names (the old port's findings):
    the header's entry, the first function at +0x30, return addresses built by hand
    (ila $0,off ; a $0,$0,$base) and position-independent switch tables after a `bi`."""
    seeds, entries = set(), set()
    seeds.add(base + struct.unpack_from('>I', raw, 0x10)[0])
    seeds.add(base + 0x30)
    ilas = set()
    for off in range(0x30, len(raw) - 4, 4):
        w = struct.unpack_from('>I', raw, off)[0]
        if (w >> 25) == 0x21:
            ilas.add((w >> 7) & 0x3FFFF)
            if (w & 0x7F) == 0:                                     # ila $0, off
                imm = (w >> 7) & 0x3FFFF
                for k in range(1, 5):
                    if off + 4 * k + 4 > len(raw):
                        break
                    w2 = struct.unpack_from('>I', raw, off + 4 * k)[0]
                    if (w2 >> 21) == 0x0C0 and (w2 & 0x7F) == 0 and ((w2 >> 7) & 0x7F) == 0:
                        if imm % 4 == 0 and 0x30 <= imm < len(raw):
                            entries.add(base + imm)
                        break
    for off in range(0x30, len(raw) - 16, 4):
        w = struct.unpack_from('>I', raw, off)[0]
        if (w >> 21) != 0x1A8 or (w & 0x7F) != 0:
            continue
        tbl = off + 4
        if tbl not in ilas:
            continue
        targets = []
        while tbl + 4 * len(targets) + 4 <= len(raw):
            e = struct.unpack_from('>I', raw, tbl + 4 * len(targets))[0]
            t = (tbl + e) & 0xFFFFFFFF
            if t % 4 or not (0x30 <= t < len(raw)):
                break
            targets.append(base + t)
        if len(targets) >= 2:
            entries.update(targets)
    return seeds, entries


# ------------------------------------------------------------------------------------------
# control flow
# ------------------------------------------------------------------------------------------
class Block:
    __slots__ = ('start', 'insns', 'term', 'succs', 'fall')


def term_class(d):
    """How an instruction ends a block, or None."""
    if d.kind == 'br':
        return 'br'
    if d.kind == 'bi':
        return 'bi'
    if d.kind in ('stop', 'halt', 'rdch', 'wrch', 'rchcnt', 'sync', 'trap'):
        return d.kind
    return None


class Explorer:
    """Finds every reachable instruction, the block leaders and the function starts.

    Starts from the known entry points and follows direct control flow. Code that is only reached
    through a pointer is then found two ways, repeated until nothing new turns up:
      * address-taken code: an `ila` constant that points at an instruction inside the text;
      * gaps: unreached words between two reached stretches of code start a function after any
        padding (a function called only through a table sits between its neighbours).
    Nothing past the last instruction reached from real control flow is guessed at, so the data
    that follows the text is left alone.
    """

    def __init__(self, img):
        self.img = img
        self.code = {}
        self.leaders = set()
        self.seeds = set()
        self.entries = set()
        self.ila = set()
        for a in img.seeds:
            self.add(a, seed=True)
        for a in img.entries:
            self.add(a, seed=False)
        while self.grow():
            pass

    def add(self, addr, seed):
        if addr not in self.img.mem:
            return
        (self.seeds if seed else self.entries).add(addr)
        self.leaders.add(addr)
        self.walk([addr])

    def walk(self, work):
        img, code, leaders, seeds, entries = self.img, self.code, self.leaders, self.seeds, self.entries
        while work:
            pc = work.pop()
            while True:
                if pc in code or pc not in img.mem:
                    break
                d = decode(img.mem[pc], pc)
                code[pc] = d
                nxt = pc + 4
                if d.name == 'ila':
                    self.ila.add(d.imm)
                if d.kind == 'br':
                    if d.name in ('br', 'bra'):
                        leaders.add(d.target); work.append(d.target)
                        break
                    if d.name in ('brsl', 'brasl'):
                        if d.target != nxt:
                            if d.target in img.mem:
                                seeds.add(d.target)
                            leaders.add(d.target); work.append(d.target)
                            entries.add(nxt)
                        leaders.add(nxt)
                    else:
                        leaders.add(d.target); work.append(d.target)
                        leaders.add(nxt)
                elif d.kind == 'bi':
                    if d.name in ('bi', 'iret'):
                        break
                    leaders.add(nxt)
                    if d.name == 'bisl':
                        entries.add(nxt)
                elif d.kind == 'stop':
                    # Execution can resume after a stop with a signal code. A stop followed by
                    # another stop is a table of small integers, not code.
                    w2 = img.mem.get(nxt)
                    if d.imm == 0 or w2 is None or decode(w2, nxt).kind in ('stop', 'trap'):
                        break
                    leaders.add(nxt); entries.add(nxt)
                elif d.kind in ('rdch', 'wrch', 'rchcnt'):
                    leaders.add(pc); entries.add(pc); leaders.add(nxt)
                elif d.kind == 'sync':
                    leaders.add(nxt); entries.add(nxt)
                elif d.kind == 'halt':
                    leaders.add(nxt)
                elif d.kind == 'trap':
                    break
                pc = nxt

    def grow(self):
        if not self.code:
            return False
        lo, hi = min(self.code), max(self.code)
        grew = False
        # address-taken code
        for c in sorted(self.ila):
            if c % 4 == 0 and lo <= c <= hi and c not in self.entries and c not in self.seeds:
                if c in self.code:
                    self.entries.add(c); self.leaders.add(c)
                    grew = True
                elif decode(self.img.mem[c], c).kind != 'trap':
                    self.add(c, seed=True)
                    grew = True
        if grew:
            return True
        # the first gap between reached code that holds something other than padding
        pc = lo
        while pc <= hi:
            if pc in self.code:
                pc += 4
                continue
            start = pc
            while pc <= hi and pc not in self.code:
                pc += 4
            a = start
            while a < pc:
                w = self.img.mem.get(a)
                if w is None:
                    break
                d = decode(w, a)
                if d.name in ('nop', 'lnop', 'stop', 'stopd') or d.kind == 'trap':      # padding, or small integers in a table
                    a += 4
                    continue
                self.add(a, seed=True)
                return True
        return False


def explore(img):
    ex = Explorer(img)
    return ex.code, ex.leaders, ex.seeds, ex.entries


def build_blocks(code, leaders):
    blocks = {}
    for start in sorted(a for a in leaders if a in code):
        b = Block()
        b.start, b.insns, b.term, b.fall = start, [], None, None
        pc = start
        while True:
            d = code[pc]
            b.insns.append(d)
            t = term_class(d)
            nxt = pc + 4
            if t:
                b.term = t
                break
            if nxt in leaders or nxt not in code:
                b.term = 'fall'
                break
            pc = nxt
        last = b.insns[-1]
        nxt = last.pc + 4
        succs = []
        if b.term == 'fall':
            b.fall = nxt
            succs.append(nxt)
        elif b.term == 'br':
            if last.name in ('br', 'bra'):
                succs.append(last.target)
            elif last.name in ('brsl', 'brasl'):
                b.fall = nxt
                succs.append(nxt)
            else:
                b.fall = nxt
                succs += [last.target, nxt]
        elif b.term == 'bi':
            if last.name not in ('bi', 'iret'):
                b.fall = nxt
                succs.append(nxt)
        elif b.term == 'stop':
            if nxt in code and nxt in leaders:
                b.fall = nxt
        elif b.term in ('halt', 'rdch', 'wrch', 'rchcnt', 'sync'):
            b.fall = nxt
            succs.append(nxt)
        b.succs = succs
        blocks[start] = b
    return blocks


def function_blocks(start, blocks, seeds):
    """Blocks of the function at `start`: everything reachable without entering another function."""
    seen, work = set(), [start]
    while work:
        a = work.pop()
        if a in seen or a not in blocks:
            continue
        if a != start and a in seeds:
            continue
        seen.add(a)
        work.extend(blocks[a].succs)
    return seen


# ------------------------------------------------------------------------------------------
# register use
# ------------------------------------------------------------------------------------------
def insn_regs(d):
    """(reads, writes) of one instruction."""
    k, n = d.kind, d.name
    if k == 'TAB':
        return ({d.ra, d.rb} | ({d.rt} if n in READS_T else set()), {d.rt})
    if k == 'TA':
        return ({d.ra}, {d.rt})
    if k == 'TABC':
        return ({d.ra, d.rb, d.rc}, {d.rt})
    if k == 'TAI':
        return ({d.ra}, {d.rt})
    if k == 'TI':
        return (({d.rt} if n in READS_T else set()), {d.rt})
    if k == 'load':
        if n == 'lqd':
            return ({d.ra}, {d.rt})
        if n == 'lqx':
            return ({d.ra, d.rb}, {d.rt})
        return (set(), {d.rt})
    if k == 'store':
        if n == 'stqd':
            return ({d.ra, d.rt}, set())
        if n == 'stqx':
            return ({d.ra, d.rb, d.rt}, set())
        return ({d.rt}, set())
    if k == 'br':
        if n in ('brsl', 'brasl'):
            return (set(), {d.rt})
        if n in COND_BR:
            return ({d.rt}, set())
        return (set(), set())
    if k == 'bi':
        if n == 'bi':
            return ({d.ra}, set())
        if n in ('bisl', 'bisled'):
            return ({d.ra}, {d.rt})
        if n in COND_BI:
            return ({d.ra, d.rt}, set())
        return (set(), set())
    if k == 'halt':
        return ({d.ra, d.rb} if n in ('heq', 'hgt', 'hlgt') else {d.ra}, set())
    if k in ('rdch', 'rchcnt', 'zero'):
        return (set(), {d.rt})
    if k == 'dp':
        return ({d.ra, d.rb, d.rt}, {d.rt})
    if k == 'wrch':
        return ({d.rt}, set())
    return (set(), set())


# ------------------------------------------------------------------------------------------
# IR emission
# ------------------------------------------------------------------------------------------
class FnEmitter:
    def __init__(self, tr, start, addrs):
        self.tr = tr
        self.start = start
        self.addrs = addrs
        self.blocks = {a: tr.blocks[a] for a in addrs}
        self.out = []
        self.stubs = []
        self.n = 0
        regs = set()
        for b in self.blocks.values():
            for d in b.insns:
                r, w = insn_regs(d)
                regs |= r | w
        self.regs = sorted(regs)
        if tr.budget:
            self.entries = sorted(addrs)
        else:
            self.entries = sorted({start} | (tr.entries & addrs))
        self.jt = sorted(a for a in (tr.img.entries & addrs))
        self._dirty()
        self._finite()
        self._live()

    # ---- may-dirty analysis: registers changed since the state was last written
    def _block_w(self, b):
        w = set()
        for d in b.insns:
            w |= insn_regs(d)[1]
        return w

    def _dirty_out(self, b, din):
        last = b.insns[-1]
        if b.term in ('rdch', 'rchcnt'):
            return {last.rt}
        if b.term == 'wrch':
            return set()
        if b.term == 'br' and last.name in ('brsl', 'brasl') and last.target != last.pc + 4:
            return set()
        if b.term == 'bi' and last.name in ('bisl', 'bisled'):
            return set()
        if b.term == 'bi' and last.name == 'bi':
            return set()
        return din | self._block_w(b)

    def _dirty(self):
        din = {a: set() for a in self.blocks}
        changed = True
        while changed:
            changed = False
            for a in sorted(self.blocks):
                b = self.blocks[a]
                dout = self._dirty_out(b, din[a])
                for s in b.succs:
                    if s in self.blocks and not (s != self.start and s in self.tr.seeds):
                        if not dout <= din[s]:
                            din[s] |= dout
                            changed = True
        self.din = din

    # ---- liveness: which registers an entry has to load from the state.
    # A register is needed if it is read before it is written, or if it can reach a point where
    # it is written back (it is in the may-dirty set there) along a path that never wrote it:
    # the write-back would otherwise store a value that was never loaded. Registers live only
    # after a host call are loaded by the entry block the call returns through, not before it.
    def _is_host_call(self, b):
        last = b.insns[-1]
        return ((b.term == 'br' and last.name in ('brsl', 'brasl') and last.target != last.pc + 4)
                or (b.term == 'bi' and last.name == 'bisl'))

    def _live_succs(self, b):
        if self._is_host_call(b):
            return []
        succs = [x for x in b.succs if self.in_fn(x)]
        last = b.insns[-1]
        if b.term == 'bi' and last.name == 'bi' and self.jt and last.ra != 0 and not self.tr.budget:
            succs += [a for a in self.jt if self.in_fn(a)]
        return succs

    def _live(self):
        use, deff = {}, {}
        for a, b in self.blocks.items():
            u, d = set(), set()
            if self.tr.budget:
                u |= self.din[a]                  # the budget check at the top writes them back
            for i in b.insns:
                r, w = insn_regs(i)
                u |= r - d
                d |= w
            u |= self.din[a] - d                  # written back at the end without being written here
            use[a], deff[a] = u, d
        live = {a: set(use[a]) for a in self.blocks}
        changed = True
        while changed:
            changed = False
            for a in sorted(self.blocks, reverse=True):
                out = set()
                for x in self._live_succs(self.blocks[a]):
                    out |= live[x]
                new = use[a] | (out - deff[a])
                if new != live[a]:
                    live[a] = new
                    changed = True
        self.live = live

    # ---- must-be-finite analysis: registers holding the result of float arithmetic on every path.
    # Their operand clamp is dropped (see spu2_sem.h). Nothing is assumed at an entry or after
    # anything that leaves the function's own code (calls, channels, stops).
    KEEPS_FINITE = ('br', 'bra', 'brz', 'brnz', 'brhz', 'brhnz')

    @staticmethod
    def _fin_step(fin, d):
        w = insn_regs(d)[1]
        fin -= w
        if d.name in XF_FINITE:
            fin.add(d.rt)

    def _fin_out(self, b, fin):
        fin = set(fin)
        for d in b.insns:
            self._fin_step(fin, d)
        if b.term != 'fall' and b.insns[-1].name not in self.KEEPS_FINITE:
            return set()
        return fin

    def _finite(self):
        TOP = None
        fin = {a: TOP for a in self.blocks}
        for a in list(self.entries) + list(self.jt):
            fin[a] = set()
        for a in self.blocks:                     # blocks other functions can jump into
            if a != self.start and a in self.tr.seeds:
                fin[a] = set()
        changed = True
        while changed:
            changed = False
            for a in sorted(self.blocks):
                if fin[a] is TOP:
                    continue
                out = self._fin_out(self.blocks[a], fin[a])
                for s2 in self.blocks[a].succs:
                    if s2 not in self.blocks:
                        continue
                    new = set(out) if fin[s2] is TOP else fin[s2] & out
                    if new != fin[s2]:
                        fin[s2] = new
                        changed = True
        self.fin = {a: (set() if v is TOP else v) for a, v in fin.items()}

    # ---- small helpers
    def t(self):
        self.n += 1
        return f"%t{self.n}"

    def lab(self, base):
        self.n += 1
        return f"{base}.{self.n}"

    def e(self, s):
        self.out.append("  " + s)

    def label(self, name):
        self.out.append(f"{name}:")

    def sync(self, regs, out=None):
        emit = self.e if out is None else (lambda s: out.append("  " + s))
        for r in sorted(regs):
            v = self.t()
            emit(f"{v} = load <4 x i32>, ptr %r.{r}, align 16")
            emit(f"store <4 x i32> {v}, ptr %sp.{r}, align 16")

    def store_pc(self, val, out=None):
        (self.e if out is None else (lambda s: out.append("  " + s)))(f"store i32 {val}, ptr %p.pc, align 4")

    def pref(self, r):
        v, w = self.t(), self.t()
        self.e(f"{v} = load <4 x i32>, ptr %r.{r}, align 16")
        self.e(f"{w} = extractelement <4 x i32> {v}, i64 3")
        return w

    def in_fn(self, a):
        return a in self.blocks and not (a != self.start and a in self.tr.seeds)

    def edge(self, target, dirty):
        """Label to branch to for a guest branch to `target`."""
        if self.in_fn(target):
            return f"%B_{target:05X}"
        name = self.lab(f"X_{target:05X}")
        s = []
        s.append(f"{name}:")
        self.sync(dirty, s)
        self.store_pc(target, s)
        if target in self.tr.fn_set:
            s.append(f"  musttail call void @{self.tr.fname(target)}(ptr %s)")
        s.append("  ret void")
        self.stubs.append(s)
        return f"%{name}"

    def exit_stub(self, dirty, pc_val, extra=()):
        """A cold block: write the state and return to the dispatcher."""
        name = self.lab("XS")
        s = [f"{name}:"]
        self.sync(dirty, s)
        if pc_val is not None:
            self.store_pc(pc_val, s)
        for line in extra:
            s.append("  " + line)
        s.append("  ret void")
        self.stubs.append(s)
        return f"%{name}"

    def set_de(self, d, emit):
        if d.de & 1:
            emit("store i32 1, ptr %p.inten, align 4")
        if d.de & 2:
            emit("store i32 0, ptr %p.inten, align 4")

    # ---- the function
    def emit(self):
        tr = self.tr
        o = self.out
        o.append(f"define void @{tr.fname(self.start)}(ptr %s) #0 {{")
        o.append("entry:")
        for r in self.regs:
            self.e(f"%r.{r} = alloca <4 x i32>, align 16")
        self.e("%tmp = alloca <4 x i32>, align 16")
        self.e("%tmpa = alloca <4 x i32>, align 16")
        self.e("%tmpb = alloca <4 x i32>, align 16")
        for r in self.regs:
            self.e(f"%sp.{r} = getelementptr inbounds i8, ptr %s, i64 {r * 16}")
        for nm, off in (('ls', OFF_LS), ('pc', OFF_PC), ('exit', OFF_EXIT), ('icount', OFF_ICOUNT), ('budget', OFF_BUDGET),
                        ('stop', OFF_STOP), ('inten', OFF_INTEN), ('dirty', OFF_DIRTY), ('srr0', OFF_SRR0), ('depth', OFF_DEPTH)):
            self.e(f"%p.{nm} = getelementptr inbounds i8, ptr %s, i64 {off}")
        self.e("%ls = load ptr, ptr %p.ls, align 8")
        self.e("%pc.in = load i32, ptr %p.pc, align 4")
        cases = " ".join(f"i32 {a}, label %E_{a:05X}" for a in self.entries)
        self.e(f"switch i32 %pc.in, label %bad [ {cases} ]")
        self.label("bad")
        self.e(f"store i32 {EXIT_TRAP}, ptr %p.exit, align 4")
        self.e("ret void")
        self.label("retblk")
        self.e("ret void")
        for a in self.entries:
            self.label(f"E_{a:05X}")
            for r in sorted(self.live[a]):
                v = self.t()
                self.e(f"{v} = load <4 x i32>, ptr %sp.{r}, align 16")
                self.e(f"store <4 x i32> {v}, ptr %r.{r}, align 16")
            self.e(f"br label %B_{a:05X}")
        for a in sorted(self.blocks):
            self.emit_block(self.blocks[a])
        for s in self.stubs:
            o.extend(s)
        o.append("}")
        o.append("")
        return o

    def emit_block(self, b):
        tr = self.tr
        self.label(f"B_{b.start:05X}")
        dirty = set(self.din[b.start])
        if tr.budget:
            ic, n, bud, over = self.t(), self.t(), self.t(), self.t()
            go = self.lab("go")
            self.e(f"{ic} = load i64, ptr %p.icount, align 8")
            self.e(f"{n} = add i64 {ic}, {len(b.insns)}")
            self.e(f"{bud} = load i64, ptr %p.budget, align 8")
            self.e(f"{over} = icmp ugt i64 {n}, {bud}")
            stub = self.exit_stub(dirty, b.start, [f"store i32 {EXIT_BUDGET}, ptr %p.exit, align 4"])
            self.e(f"br i1 {over}, label {stub}, label %{go}, !prof !1")
            self.label(go)
            self.e(f"store i64 {n}, ptr %p.icount, align 8")
        body = b.insns if b.term == 'fall' else b.insns[:-1]
        self.finite = set(self.fin[b.start])
        for d in body:
            self.emit_plain(d)
            self._fin_step(self.finite, d)
            dirty |= insn_regs(d)[1]
        if b.term == 'fall':
            self.e(f"br label {self.edge(b.fall, dirty)}")
            return
        self.emit_term(b, b.insns[-1], dirty)

    def emit_plain(self, d):
        k, n = d.kind, d.name
        T, A, B, C = f"ptr %r.{d.rt}", f"ptr %r.{d.ra}", f"ptr %r.{d.rb}", f"ptr %r.{d.rc}"
        if n in XF_OPS:
            ops = (d.ra, d.rb, d.rc) if k == 'TABC' else (d.ra, d.rb)
            mask = sum(1 << i for i, r in enumerate(ops) if r not in self.finite)
            self.tr.n_clamp += len(ops)
            self.tr.n_clamp_kept += bin(mask).count('1')
            args = f"{T}, {A}, {B}, {C}" if k == 'TABC' else f"{T}, {A}, {B}"
            self.e(f"call void @spu2_op_{n}({args}, i32 {mask})")
        elif k == 'TAB':
            self.e(f"call void @spu2_op_{n}({T}, {A}, {B})")
        elif k == 'TA':
            self.e(f"call void @spu2_op_{n}({T}, {A})")
        elif k == 'TABC':
            self.e(f"call void @spu2_op_{n}({T}, {A}, {B}, {C})")
        elif k == 'TAI':
            self.e(f"call void @spu2_op_{n}({T}, {A}, i32 {d.imm})")
        elif k == 'TI':
            self.e(f"call void @spu2_op_{n}({T}, i32 {d.imm})")
        elif k == 'load':
            if n == 'lqd':
                self.e(f"call void @spu2_op_lqd({T}, ptr %ls, {A}, i32 {d.imm})")
            elif n == 'lqx':
                self.e(f"call void @spu2_op_lqx({T}, ptr %ls, {A}, {B})")
            else:
                self.e(f"call void @spu2_op_lqa({T}, ptr %ls, i32 {d.target})")
        elif k == 'store':
            lo, hi = self.tr.code_lo, self.tr.code_hi
            if n in ('stqa', 'stqr'):
                if d.target + 16 > lo and d.target < hi:
                    self.e("store i32 1, ptr %p.dirty, align 4")
                self.e(f"call void @spu2_op_stq(ptr %ls, i32 {d.target}, {T})")
            else:
                ea = self.t()
                if n == 'stqd':
                    self.e(f"{ea} = call i32 @spu2_ea_d({A}, i32 {d.imm})")
                else:
                    self.e(f"{ea} = call i32 @spu2_ea_x({A}, {B})")
                e16, c1, c2, c = self.t(), self.t(), self.t(), self.t()
                hit, cont = self.lab("smc"), self.lab("st")
                self.e(f"{e16} = add i32 {ea}, 16")
                self.e(f"{c1} = icmp ugt i32 {e16}, {lo}")
                self.e(f"{c2} = icmp ult i32 {ea}, {hi}")
                self.e(f"{c} = and i1 {c1}, {c2}")
                self.e(f"br i1 {c}, label %{hit}, label %{cont}, !prof !1")
                self.label(hit)
                self.e("store i32 1, ptr %p.dirty, align 4")
                self.e(f"br label %{cont}")
                self.label(cont)
                self.e(f"call void @spu2_op_stq(ptr %ls, i32 {ea}, {T})")
        elif k == 'zero':
            self.e(f"store <4 x i32> zeroinitializer, {T}, align 16")
        elif k == 'dp':
            # through temporaries, so the register variables never have their address taken
            for slot, r in (('%tmp', d.rt), ('%tmpa', d.ra), ('%tmpb', d.rb)):
                v = self.t()
                self.e(f"{v} = load <4 x i32>, ptr %r.{r}, align 16")
                self.e(f"store <4 x i32> {v}, ptr {slot}, align 16")
            self.e(f"call void @spu2_rt_dp(i32 {DP_OPS[n]}, ptr %tmp, ptr %tmpa, ptr %tmpb)")
            v = self.t()
            self.e(f"{v} = load <4 x i32>, ptr %tmp, align 16")
            self.e(f"store <4 x i32> {v}, {T}, align 16")
        elif k == 'nop':
            pass
        else:
            raise AssertionError(f"not a plain instruction: {d}")

    def link(self, d):
        self.e(f"store <4 x i32> <i32 0, i32 0, i32 0, i32 {d.pc + 4}>, ptr %r.{d.rt}, align 16")

    def after_call(self, ret):
        """Continue after a host call if the guest came back to `ret`, else unwind."""
        ex, pc, c1, c2, ok = self.t(), self.t(), self.t(), self.t(), self.t()
        self.e(f"{ex} = load i32, ptr %p.exit, align 4")
        self.e(f"{pc} = load i32, ptr %p.pc, align 4")
        self.e(f"{c1} = icmp eq i32 {ex}, 0")
        self.e(f"{c2} = icmp eq i32 {pc}, {ret}")
        self.e(f"{ok} = and i1 {c1}, {c2}")
        cont = f"%E_{ret:05X}" if (ret in self.entries and self.in_fn(ret)) else "%retblk"
        self.e(f"br i1 {ok}, label {cont}, label %retblk")

    def host_call(self, callee, ret):
        d0, deep, d1 = self.t(), self.t(), self.t()
        go = self.lab("call")
        self.e(f"{d0} = load i32, ptr %p.depth, align 4")
        self.e(f"{deep} = icmp uge i32 {d0}, {MAX_DEPTH}")
        self.e(f"br i1 {deep}, label %retblk, label %{go}, !prof !1")
        self.label(go)
        self.e(f"{d1} = add i32 {d0}, 1")
        self.e(f"store i32 {d1}, ptr %p.depth, align 4")
        self.e(f"call void @{callee}(ptr %s)")
        self.e(f"store i32 {d0}, ptr %p.depth, align 4")
        self.after_call(ret)

    def cond(self, d):
        """i1 that is true when the conditional branch `d` is taken."""
        w = self.pref(d.rt)
        c = self.t()
        if d.name in ('brz', 'biz'):
            self.e(f"{c} = icmp eq i32 {w}, 0")
        elif d.name in ('brnz', 'binz'):
            self.e(f"{c} = icmp ne i32 {w}, 0")
        else:
            h = self.t()
            self.e(f"{h} = and i32 {w}, 65535")
            self.e(f"{c} = icmp {'eq' if d.name in ('brhz', 'bihz') else 'ne'} i32 {h}, 0")
        return c

    def emit_term(self, b, d, dirty):
        tr = self.tr
        n = d.name
        nxt = d.pc + 4
        if b.term == 'br':
            if n in ('br', 'bra'):
                self.e(f"br label {self.edge(d.target, dirty)}")
            elif n in ('brsl', 'brasl'):
                self.link(d)
                dirty = dirty | {d.rt}
                if d.target == nxt:
                    self.e(f"br label {self.edge(nxt, dirty)}")
                    return
                self.sync(dirty)
                self.store_pc(d.target)
                if d.target in tr.fn_set:
                    self.host_call(tr.fname(d.target), nxt)
                else:
                    self.e("ret void")
            else:
                c = self.cond(d)
                self.e(f"br i1 {c}, label {self.edge(d.target, dirty)}, label {self.edge(nxt, dirty)}")
        elif b.term == 'bi':
            if n == 'bi':
                w, tg = self.pref(d.ra), self.t()
                self.e(f"{tg} = and i32 {w}, {LS_MASK}")
                self.set_de(d, self.e)
                self.sync(dirty)
                self.store_pc(tg)
                if self.jt and d.ra != 0 and not tr.budget:
                    cases = " ".join(f"i32 {a}, label %B_{a:05X}" for a in self.jt if self.in_fn(a))
                    self.e(f"switch i32 {tg}, label %retblk [ {cases} ]")
                else:
                    self.e("ret void")
            elif n == 'bisl':
                w, tg = self.pref(d.ra), self.t()
                self.e(f"{tg} = and i32 {w}, {LS_MASK}")
                self.link(d)
                self.set_de(d, self.e)
                self.sync(dirty | {d.rt})
                self.store_pc(tg)
                self.host_call("spu2_rt_icall", nxt)
            elif n in COND_BI:
                c = self.cond(d)
                taken = self.lab("bit")
                self.e(f"br i1 {c}, label %{taken}, label {self.edge(nxt, dirty)}")
                self.label(taken)
                w, tg = self.pref(d.ra), self.t()
                self.e(f"{tg} = and i32 {w}, {LS_MASK}")
                self.set_de(d, self.e)
                self.sync(dirty)
                self.store_pc(tg)
                self.e("ret void")
            elif n == 'iret':
                v, tg = self.t(), self.t()
                self.e(f"{v} = load i32, ptr %p.srr0, align 4")
                self.e(f"{tg} = and i32 {v}, {LS_MASK}")
                self.set_de(d, self.e)
                self.sync(dirty)
                self.store_pc(tg)
                self.e("ret void")
            elif n == 'bisled':
                w, tg, ev, c = self.pref(d.ra), self.t(), self.t(), self.t()
                self.e(f"{tg} = and i32 {w}, {LS_MASK}")
                self.link(d)
                self.sync(dirty | {d.rt})
                self.store_pc(d.pc)
                self.e(f"{ev} = call i32 @spu2_rt_event(ptr %s)")
                self.e(f"{c} = icmp ne i32 {ev}, 0")
                taken = self.lab("evt")
                self.e(f"br i1 {c}, label %{taken}, label {self.edge(nxt, set())}")
                self.label(taken)
                self.set_de(d, self.e)
                self.store_pc(tg)
                self.e("ret void")
        elif b.term == 'stop':
            self.sync(dirty)
            self.store_pc(nxt)
            self.e(f"store i32 {d.imm}, ptr %p.stop, align 4")
            self.e(f"store i32 {EXIT_STOP}, ptr %p.exit, align 4")
            self.e("ret void")
        elif b.term == 'halt':
            a = self.pref(d.ra)
            rhs = self.pref(d.rb) if n in ('heq', 'hgt', 'hlgt') else str(d.imm)
            c = self.t()
            pred = 'eq' if n in ('heq', 'heqi') else ('sgt' if n in ('hgt', 'hgti') else 'ugt')
            self.e(f"{c} = icmp {pred} i32 {a}, {rhs}")
            stub = self.exit_stub(dirty, d.pc, ["store i32 4096, ptr %p.stop, align 4",
                                               f"store i32 {EXIT_HALT}, ptr %p.exit, align 4"])
            self.e(f"br i1 {c}, label {stub}, label {self.edge(nxt, dirty)}, !prof !1")
        elif b.term in ('rdch', 'wrch', 'rchcnt'):
            if b.term == 'wrch':
                v = self.t()
                self.e(f"{v} = load <4 x i32>, ptr %r.{d.rt}, align 16")
                self.e(f"store <4 x i32> {v}, ptr %tmp, align 16")
            self.sync(dirty)
            self.store_pc(d.pc)
            res = None
            if b.term == 'rdch':
                self.e(f"call void @spu2_rt_rdch(ptr %s, i32 {d.ch}, ptr %tmp)")
            elif b.term == 'wrch':
                self.e(f"call void @spu2_rt_wrch(ptr %s, i32 {d.ch}, ptr %tmp)")
            else:
                res = self.t()
                self.e(f"{res} = call i32 @spu2_rt_rchcnt(ptr %s, i32 {d.ch})")
            ex, c = self.t(), self.t()
            cont = self.lab("ch")
            self.e(f"{ex} = load i32, ptr %p.exit, align 4")
            self.e(f"{c} = icmp ne i32 {ex}, 0")
            if tr.budget:      # the instruction did not complete: take it back off the count
                undo = self.lab("chx")
                self.e(f"br i1 {c}, label %{undo}, label %{cont}, !prof !1")
                self.label(undo)
                ic, ic1 = self.t(), self.t()
                self.e(f"{ic} = load i64, ptr %p.icount, align 8")
                self.e(f"{ic1} = sub i64 {ic}, 1")
                self.e(f"store i64 {ic1}, ptr %p.icount, align 8")
                self.e("ret void")
            else:
                self.e(f"br i1 {c}, label %retblk, label %{cont}, !prof !1")
            self.label(cont)
            after = set()
            if b.term == 'rdch':
                v = self.t()
                self.e(f"{v} = load <4 x i32>, ptr %tmp, align 16")
                self.e(f"store <4 x i32> {v}, ptr %r.{d.rt}, align 16")
                after = {d.rt}
            elif b.term == 'rchcnt':
                v = self.t()
                self.e(f"{v} = insertelement <4 x i32> zeroinitializer, i32 {res}, i64 3")
                self.e(f"store <4 x i32> {v}, ptr %r.{d.rt}, align 16")
                after = {d.rt}
            self.e(f"br label {self.edge(nxt, after)}")
        elif b.term == 'sync':
            v, c = self.t(), self.t()
            self.e(f"{v} = load i32, ptr %p.dirty, align 4")
            self.e(f"{c} = icmp ne i32 {v}, 0")
            stub = self.exit_stub(dirty, nxt)
            self.e(f"br i1 {c}, label {stub}, label {self.edge(nxt, dirty)}, !prof !1")
        elif b.term == 'trap':
            self.sync(dirty)
            self.store_pc(d.pc)
            self.e(f"store i32 {EXIT_TRAP}, ptr %p.exit, align 4")
            self.e("ret void")
        else:
            raise AssertionError(b.term)


class Translator:
    def __init__(self, img, name, budget=False):
        self.img, self.name, self.budget = img, name, budget
        self.n_clamp = self.n_clamp_kept = 0
        self.code, self.leaders, self.seeds, self.entries = explore(img)
        if budget:
            self.leaders = set(self.leaders)
        self.blocks = build_blocks(self.code, self.leaders)
        self.fn_starts = sorted(a for a in self.seeds if a in self.blocks)
        self.fn_blocks = {a: function_blocks(a, self.blocks, self.seeds) for a in self.fn_starts}
        # entries that no function reaches from its start become functions of their own
        covered = set()
        for s in self.fn_blocks.values():
            covered |= s
        for a in sorted(self.entries):
            if a in self.blocks and a not in covered:
                self.seeds.add(a)
                self.fn_starts.append(a)
                self.fn_blocks[a] = function_blocks(a, self.blocks, self.seeds)
                covered |= self.fn_blocks[a]
        self.fn_starts = sorted(set(self.fn_starts))
        self.fn_set = set(self.fn_starts)
        # adding seeds can cut earlier functions short: recompute once everything is known
        self.fn_blocks = {a: function_blocks(a, self.blocks, self.seeds) for a in self.fn_starts}
        addrs = sorted(self.code)
        self.code_lo = addrs[0] if addrs else 0
        self.code_hi = addrs[-1] + 4 if addrs else 0

    def fname(self, addr):
        return f"{self.name}_{addr:05X}"

    @staticmethod
    def merge(addrs):
        out, addrs = [], sorted(addrs)
        if not addrs:
            return out
        lo = prev = addrs[0]
        for a in addrs[1:]:
            if a != prev + 4:
                out.append((lo, prev + 4))
                lo = a
            prev = a
        out.append((lo, prev + 4))
        return out

    def emit(self):
        o = [f"; GENERATED by rebuild/spu/spu_xlate.py from {self.name} -- do not edit.", ""]
        decls = set()
        fns = []
        entry_map = {}
        for start in self.fn_starts:
            fe = FnEmitter(self, start, self.fn_blocks[start])
            fns.append(fe.emit())
            for a in fe.entries:
                entry_map.setdefault(a, start)
        for f in fns:
            for line in f:
                if "call" in line and ("@spu2_op_" in line or "@spu2_ea_" in line or "@spu2_rt_" in line):
                    decls.add(line[line.index("call ") + 5:].strip())
        seen = set()
        for c in sorted(decls):
            ret, rest = c.split(" ", 1)
            nm = rest[:rest.index("(")]
            if nm in seen:
                continue
            seen.add(nm)
            args = rest[rest.index("(") + 1:rest.rindex(")")]
            types = ", ".join(a.strip().split(" ")[0] for a in args.split(","))
            o.append(f"declare {ret} {nm}({types}) #0")
        o.append("")
        for f in fns:
            o.extend(f)
        # image descriptor: the image bytes once, and for each function the ranges it was made from
        n = self.name
        lo, hi = self.code_lo, self.code_hi
        data = b"".join(self.img.bytes[a] for a in range(lo, hi, 4))
        esc = "".join("\\%02X" % x for x in data)
        o.append(f'@{n}.bytes = private unnamed_addr constant [{len(data)} x i8] c"{esc}", align 16')
        rngs, funcs = [], []
        index = {}
        for start in self.fn_starts:
            addrs = set()
            for b in self.fn_blocks[start]:
                addrs.update(d.pc for d in self.blocks[b].insns)
            fr = self.merge(addrs)
            index[start] = len(funcs)
            funcs.append((start, len(rngs), len(fr)))
            rngs += fr
        rl = ", ".join(f"{{ i32, i32 }} {{ i32 {a}, i32 {b} }}" for a, b in rngs)
        o.append(f"@{n}.ranges = private unnamed_addr constant [{len(rngs)} x {{ i32, i32 }}] [{rl}], align 4")
        fl = ", ".join(f"{{ ptr, i32, i32 }} {{ ptr @{self.fname(st)}, i32 {fr}, i32 {nr} }}" for st, fr, nr in funcs)
        o.append(f"@{n}.funcs = private unnamed_addr constant [{len(funcs)} x {{ ptr, i32, i32 }}] [{fl}], align 8")
        ents = sorted(entry_map.items())
        el = ", ".join(f"{{ i32, i32 }} {{ i32 {a}, i32 {index[st]} }}" for a, st in ents)
        o.append(f"@{n}.entries = private unnamed_addr constant [{len(ents)} x {{ i32, i32 }}] [{el}], align 4")
        nm = n.encode() + b"\0"
        esc = "".join("\\%02X" % x for x in nm)
        o.append(f'@{n}.name = private unnamed_addr constant [{len(nm)} x i8] c"{esc}", align 1')
        o.append(f"@{n}_image = constant {{ ptr, i32, i32, i32, i32, ptr, ptr, ptr, ptr }} {{ ptr @{n}.name, i32 {self.img.entry}, "
                 f"i32 {lo}, i32 {hi}, i32 {len(ents)}, ptr @{n}.entries, ptr @{n}.funcs, ptr @{n}.ranges, ptr @{n}.bytes }}, align 8")
        o.append("")
        self.n_entries = len(ents)
        o.append("attributes #0 = { nounwind strictfp }")
        o.append('!1 = !{!"branch_weights", i32 1, i32 2000}')
        o.append("")
        return "\n".join(o)

    def stats(self):
        kinds = {}
        for d in self.code.values():
            if d.kind == 'trap':
                kinds[d.name] = kinds.get(d.name, 0) + 1
        return dict(name=self.name, instructions=len(self.code), blocks=len(self.blocks), functions=len(self.fn_starts),
                    entries=getattr(self, 'n_entries', 0), code_lo=self.code_lo, code_hi=self.code_hi,
                    entry=self.img.entry, untranslatable=kinds,
                    float_clamps=self.n_clamp, float_clamps_kept=self.n_clamp_kept)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument('--raw', help='raw code image')
    src.add_argument('--elf', help='SPU ELF')
    ap.add_argument('--base', default='0x4000', help='load address of a raw image (default 0x4000, the job code buffer)')
    ap.add_argument('--entry', help='entry point (raw images; job modules take it from their header)')
    ap.add_argument('--jobmod', action='store_true', help='raw image is a WWS job module: use its header and idioms to find entries')
    ap.add_argument('--seeds', default='', help='more function starts, comma separated')
    ap.add_argument('--extra-map', help='JSON {"<module name>": ["0x...", ...]} of more entries, looked up with --extra-key')
    ap.add_argument('--extra-key', help='key into --extra-map (default: the input file name without extension)')
    ap.add_argument('--name', required=True, help='symbol prefix; the image descriptor is <name>_image')
    ap.add_argument('--budget', action='store_true', help='count instructions and honour spu2_state.budget (tests)')
    ap.add_argument('-o', '--output', required=True)
    ap.add_argument('--stats', help='write a JSON summary here')
    a = ap.parse_args()

    img = Image()
    if a.raw:
        raw = open(a.raw, 'rb').read()
        base = int(a.base, 0)
        img.load_raw(raw, base)
        if a.jobmod:
            seeds, entries = jobmod_seeds(raw, base)
            img.seeds |= seeds
            img.entries |= entries
            img.entry = base + struct.unpack_from('>I', raw, 0x10)[0]
        if a.entry:
            img.entry = int(a.entry, 0)
        path = a.raw
    else:
        img.load_elf(open(a.elf, 'rb').read())
        path = a.elf
    img.seeds.add(img.entry)
    for s in a.seeds.split(','):
        if s.strip():
            img.seeds.add(int(s, 0))
    if a.extra_map:
        key = a.extra_key or os.path.splitext(os.path.basename(path))[0]
        for s in json.load(open(a.extra_map)).get(key, []):
            img.entries.add(int(s, 0))
    img.seeds = {s for s in img.seeds if s in img.mem}
    img.entries = {s for s in img.entries if s in img.mem}

    tr = Translator(img, a.name, budget=a.budget)
    text = tr.emit()
    with open(a.output, 'w') as f:
        f.write(text)
    st = tr.stats()
    if a.stats:
        with open(a.stats, 'w') as f:
            json.dump(st, f, indent=1)
    print(f"{a.name}: {st['functions']} functions, {st['blocks']} blocks, {st['instructions']} instructions, "
          f"{st['entries']} entries, {st['float_clamps'] - st['float_clamps_kept']} of {st['float_clamps']} float clamps dropped"
          + (f", untranslatable: {st['untranslatable']}" if st['untranslatable'] else ""))


if __name__ == '__main__':
    main()
