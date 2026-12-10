"""SPU instruction table and decoder for the rebuild's SPU translator.

One table drives everything: the Python decoder used by the translator, and (through
`python spu_ops.py --emit-c`) the C table `rt/spu2_optable.inc` used by the fallback interpreter.

Each entry: mnemonic -> (format, opcode, kind)
  format  RRR (4-bit opcode), RI18 (7), RI10 (8), RI16 (9), RI8 (10), RR / RI7 (11)
  kind    how the instruction is executed:
            'TAB' 'TA' 'TABC' 'TAI' 'TI'   a data op: spu2_op_<name>(t, a, b / c / imm)
                                            (T is also read by the ops listed in READS_T)
            anything else                   handled by name in the translator and interpreter
"""
import struct
import sys

OPS = {
    # ---- RRR: rt is bits 21-27 (decoded as rc), the third source is bits 0-6
    'selb':  ('RRR', 0x8, 'TABC'), 'shufb': ('RRR', 0xB, 'TABC'), 'mpya': ('RRR', 0xC, 'TABC'),
    'fnms':  ('RRR', 0xD, 'TABC'), 'fma':   ('RRR', 0xE, 'TABC'), 'fms':  ('RRR', 0xF, 'TABC'),
    # ---- RI18
    'hbra': ('RI18', 0x08, 'nop'), 'hbrr': ('RI18', 0x09, 'nop'), 'ila': ('RI18', 0x21, 'TI'),
    # ---- RI16
    'brz':  ('RI16', 0x40, 'br'), 'stqa': ('RI16', 0x41, 'store'), 'brnz': ('RI16', 0x42, 'br'),
    'brhz': ('RI16', 0x44, 'br'), 'brhnz': ('RI16', 0x46, 'br'), 'stqr': ('RI16', 0x47, 'store'),
    'bra':  ('RI16', 0x60, 'br'), 'lqa':  ('RI16', 0x61, 'load'), 'brasl': ('RI16', 0x62, 'br'),
    'br':   ('RI16', 0x64, 'br'), 'fsmbi': ('RI16', 0x65, 'TI'), 'brsl': ('RI16', 0x66, 'br'),
    'lqr':  ('RI16', 0x67, 'load'), 'il': ('RI16', 0x81, 'TI'), 'ilhu': ('RI16', 0x82, 'TI'),
    'ilh':  ('RI16', 0x83, 'TI'), 'iohl': ('RI16', 0xC1, 'TI'),
    # ---- RI10
    'ori': ('RI10', 0x04, 'TAI'), 'orhi': ('RI10', 0x05, 'TAI'), 'orbi': ('RI10', 0x06, 'TAI'),
    'sfi': ('RI10', 0x0C, 'TAI'), 'sfhi': ('RI10', 0x0D, 'TAI'),
    'andi': ('RI10', 0x14, 'TAI'), 'andhi': ('RI10', 0x15, 'TAI'), 'andbi': ('RI10', 0x16, 'TAI'),
    'ai': ('RI10', 0x1C, 'TAI'), 'ahi': ('RI10', 0x1D, 'TAI'),
    'stqd': ('RI10', 0x24, 'store'), 'lqd': ('RI10', 0x34, 'load'),
    'xori': ('RI10', 0x44, 'TAI'), 'xorhi': ('RI10', 0x45, 'TAI'), 'xorbi': ('RI10', 0x46, 'TAI'),
    'cgti': ('RI10', 0x4C, 'TAI'), 'cgthi': ('RI10', 0x4D, 'TAI'), 'cgtbi': ('RI10', 0x4E, 'TAI'),
    'hgti': ('RI10', 0x4F, 'halt'),
    'clgti': ('RI10', 0x5C, 'TAI'), 'clgthi': ('RI10', 0x5D, 'TAI'), 'clgtbi': ('RI10', 0x5E, 'TAI'),
    'hlgti': ('RI10', 0x5F, 'halt'),
    'mpyi': ('RI10', 0x74, 'TAI'), 'mpyui': ('RI10', 0x75, 'TAI'),
    'ceqi': ('RI10', 0x7C, 'TAI'), 'ceqhi': ('RI10', 0x7D, 'TAI'), 'ceqbi': ('RI10', 0x7E, 'TAI'),
    'heqi': ('RI10', 0x7F, 'halt'),
    # ---- RI8
    'cflts': ('RI8', 0x1D8, 'TAI'), 'cfltu': ('RI8', 0x1D9, 'TAI'),
    'csflt': ('RI8', 0x1DA, 'TAI'), 'cuflt': ('RI8', 0x1DB, 'TAI'),
    # ---- RR
    'stop': ('RR', 0x000, 'stop'), 'lnop': ('RR', 0x001, 'nop'), 'sync': ('RR', 0x002, 'sync'),
    'dsync': ('RR', 0x003, 'nop'), 'mfspr': ('RR', 0x00C, 'zero'), 'rdch': ('RR', 0x00D, 'rdch'),
    'rchcnt': ('RR', 0x00F, 'rchcnt'),
    'sf': ('RR', 0x040, 'TAB'), 'or': ('RR', 0x041, 'TAB'), 'bg': ('RR', 0x042, 'TAB'),
    'sfh': ('RR', 0x048, 'TAB'), 'nor': ('RR', 0x049, 'TAB'), 'absdb': ('RR', 0x053, 'TAB'),
    'rot': ('RR', 0x058, 'TAB'), 'rotm': ('RR', 0x059, 'TAB'), 'rotma': ('RR', 0x05A, 'TAB'),
    'shl': ('RR', 0x05B, 'TAB'), 'roth': ('RR', 0x05C, 'TAB'), 'rothm': ('RR', 0x05D, 'TAB'),
    'rotmah': ('RR', 0x05E, 'TAB'), 'shlh': ('RR', 0x05F, 'TAB'),
    'a': ('RR', 0x0C0, 'TAB'), 'and': ('RR', 0x0C1, 'TAB'), 'cg': ('RR', 0x0C2, 'TAB'),
    'ah': ('RR', 0x0C8, 'TAB'), 'nand': ('RR', 0x0C9, 'TAB'), 'avgb': ('RR', 0x0D3, 'TAB'),
    'mtspr': ('RR', 0x10C, 'nop'), 'wrch': ('RR', 0x10D, 'wrch'),
    'biz': ('RR', 0x128, 'bi'), 'binz': ('RR', 0x129, 'bi'), 'bihz': ('RR', 0x12A, 'bi'),
    'bihnz': ('RR', 0x12B, 'bi'), 'stopd': ('RR', 0x140, 'stop'), 'stqx': ('RR', 0x144, 'store'),
    'bi': ('RR', 0x1A8, 'bi'), 'bisl': ('RR', 0x1A9, 'bi'), 'iret': ('RR', 0x1AA, 'bi'),
    'bisled': ('RR', 0x1AB, 'bi'), 'hbr': ('RR', 0x1AC, 'nop'),
    'gb': ('RR', 0x1B0, 'TA'), 'gbh': ('RR', 0x1B1, 'TA'), 'gbb': ('RR', 0x1B2, 'TA'),
    'fsm': ('RR', 0x1B4, 'TA'), 'fsmh': ('RR', 0x1B5, 'TA'), 'fsmb': ('RR', 0x1B6, 'TA'),
    'frest': ('RR', 0x1B8, 'TA'), 'frsqest': ('RR', 0x1B9, 'TA'),
    'lqx': ('RR', 0x1C4, 'load'),
    'rotqbybi': ('RR', 0x1CC, 'TAB'), 'rotqmbybi': ('RR', 0x1CD, 'TAB'), 'shlqbybi': ('RR', 0x1CF, 'TAB'),
    'cbx': ('RR', 0x1D4, 'TAB'), 'chx': ('RR', 0x1D5, 'TAB'), 'cwx': ('RR', 0x1D6, 'TAB'),
    'cdx': ('RR', 0x1D7, 'TAB'),
    'rotqbi': ('RR', 0x1D8, 'TAB'), 'rotqmbi': ('RR', 0x1D9, 'TAB'), 'shlqbi': ('RR', 0x1DB, 'TAB'),
    'rotqby': ('RR', 0x1DC, 'TAB'), 'rotqmby': ('RR', 0x1DD, 'TAB'), 'shlqby': ('RR', 0x1DF, 'TAB'),
    'orx': ('RR', 0x1F0, 'TA'), 'nop': ('RR', 0x201, 'nop'),
    'cgt': ('RR', 0x240, 'TAB'), 'xor': ('RR', 0x241, 'TAB'), 'cgth': ('RR', 0x248, 'TAB'),
    'eqv': ('RR', 0x249, 'TAB'), 'cgtb': ('RR', 0x250, 'TAB'), 'sumb': ('RR', 0x253, 'TAB'),
    'hgt': ('RR', 0x258, 'halt'),
    'clz': ('RR', 0x2A5, 'TA'), 'xswd': ('RR', 0x2A6, 'TA'), 'xshw': ('RR', 0x2AE, 'TA'),
    'cntb': ('RR', 0x2B4, 'TA'), 'xsbh': ('RR', 0x2B6, 'TA'),
    'clgt': ('RR', 0x2C0, 'TAB'), 'andc': ('RR', 0x2C1, 'TAB'), 'fcgt': ('RR', 0x2C2, 'TAB'),
    'dfcgt': ('RR', 0x2C3, 'TAB'), 'fa': ('RR', 0x2C4, 'TAB'), 'fs': ('RR', 0x2C5, 'TAB'),
    'fm': ('RR', 0x2C6, 'TAB'), 'clgth': ('RR', 0x2C8, 'TAB'), 'orc': ('RR', 0x2C9, 'TAB'),
    'fcmgt': ('RR', 0x2CA, 'TAB'), 'dfcmgt': ('RR', 0x2CB, 'TAB'), 'dfa': ('RR', 0x2CC, 'dp'),
    'dfs': ('RR', 0x2CD, 'dp'), 'dfm': ('RR', 0x2CE, 'dp'), 'clgtb': ('RR', 0x2D0, 'TAB'),
    'hlgt': ('RR', 0x2D8, 'halt'),
    'addx': ('RR', 0x340, 'TAB'), 'sfx': ('RR', 0x341, 'TAB'), 'cgx': ('RR', 0x342, 'TAB'),
    'bgx': ('RR', 0x343, 'TAB'), 'mpyhha': ('RR', 0x346, 'TAB'), 'mpyhhau': ('RR', 0x34E, 'TAB'),
    'dfma': ('RR', 0x35C, 'dp'), 'dfms': ('RR', 0x35D, 'dp'), 'dfnms': ('RR', 0x35E, 'dp'),
    'dfnma': ('RR', 0x35F, 'dp'),
    'fscrrd': ('RR', 0x398, 'zero'), 'fesd': ('RR', 0x3B8, 'TA'), 'frds': ('RR', 0x3B9, 'TA'),
    'fscrwr': ('RR', 0x3BA, 'nop'), 'dftsv': ('RR', 0x3BF, 'trap'),
    'ceq': ('RR', 0x3C0, 'TAB'), 'fceq': ('RR', 0x3C2, 'TAB'), 'dfceq': ('RR', 0x3C3, 'TAB'),
    'mpy': ('RR', 0x3C4, 'TAB'), 'mpyh': ('RR', 0x3C5, 'TAB'), 'mpyhh': ('RR', 0x3C6, 'TAB'),
    'mpys': ('RR', 0x3C7, 'TAB'), 'ceqh': ('RR', 0x3C8, 'TAB'), 'fcmeq': ('RR', 0x3CA, 'TAB'),
    'dfcmeq': ('RR', 0x3CB, 'TAB'), 'mpyu': ('RR', 0x3CC, 'TAB'), 'mpyhhu': ('RR', 0x3CE, 'TAB'),
    'ceqb': ('RR', 0x3D0, 'TAB'), 'fi': ('RR', 0x3D4, 'TAB'), 'heq': ('RR', 0x3D8, 'halt'),
    # ---- RI7 (11-bit opcode, the rb field is the immediate)
    'roti': ('RI7', 0x078, 'TAI'), 'rotmi': ('RI7', 0x079, 'TAI'), 'rotmai': ('RI7', 0x07A, 'TAI'),
    'shli': ('RI7', 0x07B, 'TAI'), 'rothi': ('RI7', 0x07C, 'TAI'), 'rothmi': ('RI7', 0x07D, 'TAI'),
    'rotmahi': ('RI7', 0x07E, 'TAI'), 'shlhi': ('RI7', 0x07F, 'TAI'),
    'cbd': ('RI7', 0x1F4, 'TAI'), 'chd': ('RI7', 0x1F5, 'TAI'), 'cwd': ('RI7', 0x1F6, 'TAI'),
    'cdd': ('RI7', 0x1F7, 'TAI'),
    'rotqbii': ('RI7', 0x1F8, 'TAI'), 'rotqmbii': ('RI7', 0x1F9, 'TAI'), 'shlqbii': ('RI7', 0x1FB, 'TAI'),
    'rotqbyi': ('RI7', 0x1FC, 'TAI'), 'rotqmbyi': ('RI7', 0x1FD, 'TAI'), 'shlqbyi': ('RI7', 0x1FF, 'TAI'),
}

# data ops whose result also depends on the old value of rt
READS_T = {'iohl', 'addx', 'sfx', 'cgx', 'bgx', 'mpyhha', 'mpyhhau'}

# double-precision arithmetic: spu2_rt_dp(op, t, a, b); t is also read by the multiply-add forms
# float instructions whose operands are clamped (spu2_sem.h): they take a mask of operands to clamp
XF_OPS = {'fa', 'fs', 'fm', 'fma', 'fms', 'fnms', 'fceq', 'fcgt', 'fcmeq', 'fcmgt'}
# results that are always finite single floats when the SPU float mode (round toward zero) is on
XF_FINITE = {'fa', 'fs', 'fm', 'fma', 'fms', 'fnms', 'csflt', 'cuflt'}
DP_OPS = {'dfa': 0, 'dfs': 1, 'dfm': 2, 'dfma': 3, 'dfms': 4, 'dfnms': 5, 'dfnma': 6}

DATA_KINDS = ('TAB', 'TA', 'TABC', 'TAI', 'TI')

_BY_FMT = {}
for _n, (_f, _o, _k) in OPS.items():
    key = (_f if _f != 'RI7' else 'RR', _o)
    assert key not in _BY_FMT, (_n, _BY_FMT.get(key))
    _BY_FMT[key] = _n


def _sx(v, bits):
    m = 1 << (bits - 1)
    return (v ^ m) - m


class Insn:
    __slots__ = ('pc', 'word', 'name', 'kind', 'rt', 'ra', 'rb', 'rc', 'imm', 'target', 'ch', 'de')

    def __repr__(self):
        return f"{self.pc:05X}: {self.name} rt={self.rt} ra={self.ra} rb={self.rb} rc={self.rc} imm={self.imm} tgt={self.target}"


def decode(word, pc):
    """Decode one instruction word. Unknown words decode as name 'unknown', kind 'trap'."""
    d = Insn()
    d.pc, d.word = pc, word
    d.rt, d.ra, d.rb, d.rc = word & 0x7F, (word >> 7) & 0x7F, (word >> 14) & 0x7F, (word >> 21) & 0x7F
    d.ch = d.ra
    d.imm, d.target, d.de = 0, None, 0
    i10 = _sx((word >> 14) & 0x3FF, 10)
    i16 = _sx((word >> 7) & 0xFFFF, 16)
    name = _BY_FMT.get(('RRR', word >> 28))
    if name:
        d.name, d.kind = name, OPS[name][2]
        d.rt, d.rc = d.rc, d.rt          # destination is bits 21-27, third source bits 0-6
        return d
    name = _BY_FMT.get(('RI18', word >> 25))
    if name:
        d.name, d.kind = name, OPS[name][2]
        d.imm = (word >> 7) & 0x3FFFF
        return d
    name = _BY_FMT.get(('RI16', word >> 23))
    if name:
        d.name, d.kind = name, OPS[name][2]
        if name in ('lqa', 'stqa'):
            d.target = ((i16 & 0xFFFF) << 2) & 0x3FFF0
        elif name in ('lqr', 'stqr'):
            d.target = (i16 * 4 + pc) & 0x3FFF0
        elif name in ('br', 'brsl', 'brz', 'brnz', 'brhz', 'brhnz'):
            d.target = (i16 * 4 + pc) & 0x3FFFC
        elif name in ('bra', 'brasl'):
            d.target = (i16 * 4) & 0x3FFFC
        elif name == 'il':
            d.imm = i16
        else:
            d.imm = i16 & 0xFFFF
        return d
    name = _BY_FMT.get(('RI10', word >> 24))
    if name:
        d.name, d.kind = name, OPS[name][2]
        d.imm = (i10 << 4) if name in ('lqd', 'stqd') else i10
        return d
    name = _BY_FMT.get(('RI8', word >> 22))
    if name:
        d.name, d.kind = name, OPS[name][2]
        d.imm = (word >> 14) & 0xFF
        return d
    name = _BY_FMT.get(('RR', word >> 21))
    if name:
        d.name, d.kind = name, OPS[name][2]
        if OPS[name][0] == 'RI7':
            d.imm = _sx(d.rb, 7)
        elif name in ('stop', 'stopd'):
            d.imm = word & 0x3FFF
        elif d.kind == 'bi':
            d.de = (word >> 18) & 3      # bit 0 = E (enable interrupts), bit 1 = D (disable)
        return d
    d.name, d.kind = 'unknown', 'trap'
    return d


def emit_c():
    """The interpreter's table: X(name, format, opcode, kind)."""
    out = ["/* GENERATED by rebuild/spu/spu_ops.py --emit-c -- do not edit. */"]
    for n, (f, o, k) in sorted(OPS.items()):
        kind = k if k in DATA_KINDS else 'SPECIAL'
        if n in XF_OPS:
            kind += 'K'      # takes the clamp mask
        out.append(f"SPU2_OP({n}, {f}, 0x{o:03X}, {kind}, {1 if n in READS_T else 0})")
    return "\n".join(out) + "\n"


def emit_ctl():
    """The insertion-control tables for cbd/chd/cwd/cdd (and the x forms), in the host register layout:
    guest byte i is host byte 15-i. Entry [pos & 15] of the table for a width."""
    out = ["/* GENERATED by rebuild/spu/spu_ops.py --emit-ctl -- do not edit. */"]
    for width in (1, 2, 4, 8):
        out.append(f"static const uint8_t spu2__ctl{width}[16][16] __attribute__((aligned(16))) = {{")
        for pos in range(16):
            g = [0x10 + i for i in range(16)]
            p = pos & (16 - width)
            for k in range(width):
                g[p + k] = k + (0 if width == 8 else 4 - width)
            host = [g[15 - h] for h in range(16)]
            out.append("    { " + ", ".join(f"0x{x:02X}" for x in host) + " },")
        out.append("};")
    return "\n".join(out) + "\n"


if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1] == '--emit-c':
        sys.stdout.write(emit_c())
    elif len(sys.argv) > 1 and sys.argv[1] == '--emit-ctl':
        sys.stdout.write(emit_ctl())
    else:
        data = open(sys.argv[1], 'rb').read()
        base = int(sys.argv[2], 0) if len(sys.argv) > 2 else 0
        for off in range(0, len(data) - 3, 4):
            print(decode(struct.unpack_from('>I', data, off)[0], base + off))
