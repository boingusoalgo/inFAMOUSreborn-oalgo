#!/usr/bin/env python3
"""Program image, function layout and control flow for the PPU translator.

The old port's lifter is a line-by-line translation: each function is the instructions of one
address range, a branch inside the range is a goto, a branch out of it is a tail call. How a
branch is treated depends on how the old disassembler *names* it and on string tests on that
name, which gives unusual encodings unusual meanings (a conditional branch with the link bit is
a plain conditional jump, a decrement-and-test-condition branch is unconditional, ...). The old
port is the reference, so branch_action() rebuilds the old name and applies the same tests. For
the encodings compilers produce, this is the PowerPC meaning.
"""
import json
import struct

from ppu_ops import decode


class Image:
    def __init__(self, path):
        data = open(path, 'rb').read()
        if data[:4] != b'\x7fELF' or data[4] != 2 or data[5] != 2:
            raise SystemExit(f'{path}: not a 64-bit big-endian ELF')
        phoff = struct.unpack_from('>Q', data, 0x20)[0]
        phentsize, phnum = struct.unpack_from('>HH', data, 0x36)
        self.segs = []
        for i in range(phnum):
            p_type, p_flags, p_off, p_vaddr, _, p_filesz, p_memsz, _ = struct.unpack_from(
                '>IIQQQQQQ', data, phoff + i * phentsize)
            if p_type == 1 and p_filesz:
                self.segs.append((p_vaddr, p_vaddr + p_filesz, data[p_off:p_off + p_filesz], p_flags))

    def u32(self, addr):
        for lo, hi, d, _ in self.segs:
            if lo <= addr and addr + 4 <= hi:
                return struct.unpack_from('>I', d, addr - lo)[0]
        return None

    def exec_u32(self, addr):
        """A word of an executable segment (what the old lifter disassembled), or None."""
        for lo, hi, d, fl in self.segs:
            if (fl & 1) and lo <= addr and addr + 4 <= hi:
                return struct.unpack_from('>I', d, addr - lo)[0]
        return None


class Layout:
    def __init__(self, path):
        j = json.load(open(path))
        self.funcs = {s: e for s, e in j['functions']}
        self.order = sorted(self.funcs)
        self.entries = set(j['entries'])
        self.jump_tables = {int(k): v for k, v in j['jump_tables'].items()}
        self.hle_stubs = {int(k): v for k, v in j['hle_stubs'].items()}
        self.fallthrough = {int(k): v for k, v in j['fallthrough'].items()}
        self.toc = j['toc']
        self.code_lo = j['code_lo']
        self.code_hi = j['code_hi']

    def outside_code(self, tgt):
        if not self.code_hi:
            return False
        if tgt in self.hle_stubs:
            return False
        return not (self.code_lo <= tgt < self.code_hi)


# ------------------------------------------------------------------------------------------
# the old disassembler's branch names
# ------------------------------------------------------------------------------------------
def _old_cond_suffix(bo, bi):
    cond = bi & 3
    decr = not (bo & 0x04)
    cond_flag = not (bo & 0x10)
    true_cond = bool(bo & 0x08)
    t = ('lt', 'gt', 'eq', 'so')
    f = ('ge', 'le', 'ne', 'ns')
    if not cond_flag and not decr:
        return ''
    if cond_flag and not decr:
        return t[cond] if true_cond else f[cond]
    if decr and not cond_flag:
        return 'dnz' if (bo & 2) == 0 else 'dz'
    return ('dnz' if (bo & 2) == 0 else 'dz') + (t[cond] if true_cond else f[cond])


def old_mnemonic(ins):
    """(mnemonic, has_cr_operand) as tools/ppu_disasm.py prints this branch."""
    aa = (ins.word >> 1) & 1
    if ins.mn == 'b':
        return 'b' + ('l' if ins.lk else '') + ('a' if aa else ''), False
    suf = _old_cond_suffix(ins.bo, ins.bi)
    if ins.mn == 'bc':
        return 'b' + (suf or 'c') + ('l' if ins.lk else '') + ('a' if aa else ''), bool(suf)
    tail = 'lr' if ins.mn == 'bclr' else 'ctr'
    if ins.bo == 20 and ins.bi == 0:
        return 'b' + tail + ('l' if ins.lk else ''), False
    return ('b' + suf + tail if suf else 'bc' + tail) + ('l' if ins.lk else ''), bool(suf)


def old_condition(mn, ins, has_cr):
    """tools/ppu_lifter.py _branch_condition: ('cr', field, bit mask, wanted) | ('dnz',) | ('dz',) | ('always',)."""
    m = mn.rstrip('la')
    if m.startswith('b'):
        m = m[1:]
    m = m.replace('lr', '').replace('ctr', '')
    field = ins.bi >> 2      # printed as an operand only when it is not 0, which the old lifter reads as 0
    table = {'eq': (2, True), 'ne': (2, False), 'lt': (8, True), 'ge': (8, False),
             'gt': (4, True), 'le': (4, False), 'so': (1, True), 'ns': (1, False)}
    if m in table:
        return ('cr', field, table[m][0], table[m][1])
    if m == 'dnz':
        return ('dnz',)
    if m == 'dz':
        return ('dz',)
    return ('always',)


def branch_action(ins, fstart, fend, lay):
    """What the old lifter does with a branch instruction.

    Returns (kind, cond, target):
      ret        return to the caller
      goto       jump inside the function
      tail       leave to another function
      call       direct call, then continue
      icall      indirect call through CTR, then continue
      itail      indirect call through CTR, then return (a computed jump)
      lrcall     indirect call through LR (CTR = low 32 bits of LR first), then continue
      nop        nothing
      switch     bctr with a known jump table (target = list of case addresses)
    cond is None for unconditional, or an old_condition() tuple.
    """
    mn, has_cr = old_mnemonic(ins)

    def route(tgt):
        if fstart <= tgt < fend and tgt != fstart and tgt in lay.entries:
            return 'tail'
        if fstart <= tgt < fend:
            return 'goto'
        if lay.outside_code(tgt):
            return 'ret'
        return 'tail'

    if mn == 'blr':
        return ('ret', None, None)
    if mn == 'blrl':
        return ('lrcall', None, None)
    if mn == 'b':
        return (route(ins.target), None, ins.target)
    if mn == 'bl':
        if lay.outside_code(ins.target):
            return ('nop', None, None)
        return ('call', None, ins.target)
    if mn.endswith('lr') and mn not in ('bl', 'blr', 'blrl') and not mn.startswith('blr'):
        return ('ret', old_condition(mn, ins, has_cr), None)
    if mn.endswith('lrl') and mn != 'blrl':
        return ('lrcall', old_condition(mn, ins, has_cr), None)
    if mn not in ('bctr', 'bctrl') and (mn.endswith('ctr') or mn.endswith('ctrl')):
        cond = old_condition(mn, ins, has_cr)
        return ('icall' if mn.endswith('ctrl') else 'itail_drain', cond, None)
    if mn == 'bctr':
        cases = lay.jump_tables.get(ins.addr)
        if cases:
            return ('switch', None, cases)
        return ('itail', None, None)
    if mn == 'bctrl':
        return ('icall', None, None)
    # everything else that starts with b: a conditional jump to the printed target
    return (route(ins.target), old_condition(mn, ins, has_cr), ins.target)


CONTINUES = ('call', 'icall', 'lrcall', 'nop')


def normalize_cond(cond):
    return None if cond is None or cond == ('always',) else cond


# ------------------------------------------------------------------------------------------
# control flow of one function
# ------------------------------------------------------------------------------------------
class Block:
    __slots__ = ('start', 'insns', 'term', 'succs')

    def __init__(self, start):
        self.start = start
        self.insns = []      # Insn or None (a word that is not an instruction: the old port skips it)
        self.term = None     # (kind, cond, target, insn) | ('fall', None, next_addr, None) | ('end', None, None, None)
        self.succs = []


def explore(img, lay, fstart):
    """Blocks of the function at fstart, as the old lifter's linear translation executes it.

    A block's insns are (addr, Insn or None, action or None): None for a word that is not an
    instruction (the old port skips it), an action for calls, which do not end a block.
    """
    fend = lay.funcs[fstart]
    leaders = {fstart}
    seen = set()
    work = [fstart]
    acts = {}
    while work:
        a = work.pop()
        while fstart <= a < fend and a not in seen:
            seen.add(a)
            w = img.exec_u32(a)
            ins = decode(w, a) if w is not None else None
            if ins is not None and ins.mn in ('b', 'bc', 'bclr', 'bcctr'):
                kind, cond, tgt = branch_action(ins, fstart, fend, lay)
                cond = normalize_cond(cond)
                acts[a] = (kind, cond, tgt, ins)
                if kind == 'goto':
                    leaders.add(tgt)
                    work.append(tgt)
                elif kind == 'switch':
                    for c in tgt:
                        if fstart <= c < fend:
                            leaders.add(c)
                            work.append(c)
                if kind not in CONTINUES:
                    if cond is None:
                        break                          # unconditional transfer
                    leaders.add(a + 4)
            a += 4
    blocks = {}
    for lead in sorted(leaders):
        b = Block(lead)
        blocks[lead] = b
        if lead not in seen:
            # a branch target with nothing decoded behind it: the old port returns there
            b.term = ('end', None, None, None)
            continue
        a = lead
        while True:
            if a >= fend:
                b.term = ('offend', None, None, None)
                break
            if a != lead and a in leaders:
                b.term = ('fall', None, a, None)
                break
            w = img.exec_u32(a)
            ins = decode(w, a) if w is not None else None
            act = acts.get(a)
            if act is not None and act[0] not in CONTINUES:
                b.term = act
                break
            b.insns.append((a, None if (act is not None and act[0] == 'nop') else ins, act))
            a += 4
    return blocks
