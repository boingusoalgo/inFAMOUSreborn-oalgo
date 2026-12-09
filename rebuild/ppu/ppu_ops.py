#!/usr/bin/env python3
"""PowerPC (Cell PPU) instruction decoder for the rebuild's PPU translator.

decode(word, addr) returns an Insn or None (not an instruction this decoder knows).

Mnemonics are the base PowerISA ones. No simplified forms are produced: `li` is `addi` with
ra = 0, `nop` is `ori 0,0,0`, `mr` is `or`, and every conditional branch is `bc`, `bclr` or
`bcctr` with its BO and BI fields. Record forms keep their mnemonic and set `rc`; overflow
forms set `oe`.
"""


class Insn:
    __slots__ = ('addr', 'word', 'mn', 'rc', 'oe', 'd', 'a', 'b', 'c', 'imm', 'sh', 'mb', 'me',
                 'bf', 'bo', 'bi', 'lk', 'target', 'spr', 'crm', 'l')

    def __init__(self, addr, word, mn, **kw):
        self.addr = addr
        self.word = word
        self.mn = mn
        self.rc = 0
        self.oe = 0
        self.lk = 0
        for k, v in kw.items():
            setattr(self, k, v)

    def __repr__(self):
        f = ' '.join(f'{k}={getattr(self, k)}' for k in self.__slots__[3:] if hasattr(self, k))
        return f'<{self.addr:08X} {self.mn} {f}>'


def _sx(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


# primary opcode -> (mnemonic, kind) for the D-forms
_D = {
    7: 'mulli', 8: 'subfic', 12: 'addic', 13: 'addic.', 14: 'addi', 15: 'addis',
    24: 'ori', 25: 'oris', 26: 'xori', 27: 'xoris', 28: 'andi.', 29: 'andis.',
    32: 'lwz', 33: 'lwzu', 34: 'lbz', 35: 'lbzu', 36: 'stw', 37: 'stwu', 38: 'stb', 39: 'stbu',
    40: 'lhz', 41: 'lhzu', 42: 'lha', 43: 'lhau', 44: 'sth', 45: 'sthu', 46: 'lmw', 47: 'stmw',
    48: 'lfs', 49: 'lfsu', 50: 'lfd', 51: 'lfdu', 52: 'stfs', 53: 'stfsu', 54: 'stfd', 55: 'stfdu',
}
_LOGIC_IMM = {24, 25, 26, 27, 28, 29}

# opcode 31, 10-bit extended opcode -> mnemonic, for the forms  op rt/rs, ra, rb
_X31 = {
    20: 'lwarx', 21: 'ldx', 23: 'lwzx', 24: 'slw', 27: 'sld', 28: 'and', 53: 'ldux', 55: 'lwzux',
    60: 'andc', 84: 'ldarx', 87: 'lbzx', 119: 'lbzux', 124: 'nor', 149: 'stdx', 150: 'stwcx.',
    151: 'stwx', 181: 'stdux', 183: 'stwux', 214: 'stdcx.', 215: 'stbx', 247: 'stbux',
    279: 'lhzx', 284: 'eqv', 311: 'lhzux', 316: 'xor', 341: 'lwax', 343: 'lhax', 373: 'lwaux',
    375: 'lhaux', 407: 'sthx', 412: 'orc', 439: 'sthux', 444: 'or', 476: 'nand', 532: 'ldbrx',
    534: 'lwbrx', 535: 'lfsx', 536: 'srw', 539: 'srd', 567: 'lfsux', 599: 'lfdx', 631: 'lfdux',
    660: 'stdbrx', 662: 'stwbrx', 663: 'stfsx', 695: 'stfsux', 727: 'stfdx', 759: 'stfdux',
    790: 'lhbrx', 792: 'sraw', 794: 'srad', 918: 'sthbrx', 983: 'stfiwx',
    # VMX loads and stores
    6: 'lvsl', 38: 'lvsr', 7: 'lvebx', 39: 'lvehx', 71: 'lvewx', 103: 'lvx', 359: 'lvxl',
    135: 'stvebx', 167: 'stvehx', 199: 'stvewx', 231: 'stvx', 487: 'stvxl',
    519: 'lvlx', 551: 'lvrx', 647: 'stvlx', 679: 'stvrx', 775: 'lvlxl', 807: 'lvrxl',
    903: 'stvlxl', 935: 'stvrxl',
    # cache
    54: 'dcbst', 86: 'dcbf', 246: 'dcbtst', 278: 'dcbt', 982: 'icbi', 1014: 'dcbz',
}
# these set CR0 from the result when Rc = 1 (the logical and shift group; rt/rs and ra swapped)
_X31_RC = {24, 27, 28, 60, 124, 284, 316, 412, 444, 476, 536, 539, 792, 794}
# opcode 31, 9-bit extended opcode with OE: op rt, ra, rb
_XO31 = {
    8: 'subfc', 9: 'mulhdu', 10: 'addc', 11: 'mulhwu', 40: 'subf', 73: 'mulhd', 75: 'mulhw',
    104: 'neg', 136: 'subfe', 138: 'adde', 200: 'subfze', 202: 'addze', 232: 'subfme',
    233: 'mulld', 234: 'addme', 235: 'mullw', 266: 'add', 457: 'divdu', 459: 'divwu',
    489: 'divd', 491: 'divw',
}
_X31_UNARY = {26: 'cntlzw', 58: 'cntlzd', 922: 'extsh', 954: 'extsb', 986: 'extsw'}

_A59 = {18: 'fdivs', 20: 'fsubs', 21: 'fadds', 22: 'fsqrts', 24: 'fres', 25: 'fmuls',
        28: 'fmsubs', 29: 'fmadds', 30: 'fnmsubs', 31: 'fnmadds'}
_A63 = {18: 'fdiv', 20: 'fsub', 21: 'fadd', 22: 'fsqrt', 23: 'fsel', 25: 'fmul', 26: 'frsqrte',
        28: 'fmsub', 29: 'fmadd', 30: 'fnmsub', 31: 'fnmadd'}
_X63 = {12: 'frsp', 14: 'fctiw', 15: 'fctiwz', 40: 'fneg', 72: 'fmr', 136: 'fnabs', 264: 'fabs',
        814: 'fctid', 815: 'fctidz', 846: 'fcfid'}

_VA = {32: 'vmhaddshs', 33: 'vmhraddshs', 34: 'vmladduhm', 36: 'vmsumubm', 37: 'vmsummbm',
       38: 'vmsumuhm', 39: 'vmsumuhs', 40: 'vmsumshm', 41: 'vmsumshs', 42: 'vsel', 43: 'vperm',
       44: 'vsldoi', 46: 'vmaddfp', 47: 'vnmsubfp'}
_VX = {
    0: 'vaddubm', 64: 'vadduhm', 128: 'vadduwm', 384: 'vaddcuw', 512: 'vaddubs', 576: 'vadduhs',
    640: 'vadduws', 768: 'vaddsbs', 832: 'vaddshs', 896: 'vaddsws', 1024: 'vsububm',
    1088: 'vsubuhm', 1152: 'vsubuwm', 1408: 'vsubcuw', 1536: 'vsububs', 1600: 'vsubuhs',
    1664: 'vsubuws', 1792: 'vsubsbs', 1856: 'vsubshs', 1920: 'vsubsws',
    2: 'vmaxub', 66: 'vmaxuh', 130: 'vmaxuw', 258: 'vmaxsb', 322: 'vmaxsh', 386: 'vmaxsw',
    514: 'vminub', 578: 'vminuh', 642: 'vminuw', 770: 'vminsb', 834: 'vminsh', 898: 'vminsw',
    1026: 'vavgub', 1090: 'vavguh', 1154: 'vavguw', 1282: 'vavgsb', 1346: 'vavgsh', 1410: 'vavgsw',
    4: 'vrlb', 68: 'vrlh', 132: 'vrlw', 260: 'vslb', 324: 'vslh', 388: 'vslw', 452: 'vsl',
    516: 'vsrb', 580: 'vsrh', 644: 'vsrw', 708: 'vsr', 772: 'vsrab', 836: 'vsrah', 900: 'vsraw',
    1028: 'vand', 1092: 'vandc', 1156: 'vor', 1220: 'vxor', 1284: 'vnor',
    1540: 'mfvscr', 1604: 'mtvscr',
    8: 'vmuloub', 72: 'vmulouh', 264: 'vmulosb', 328: 'vmulosh', 520: 'vmuleub', 584: 'vmuleuh',
    776: 'vmulesb', 840: 'vmulesh', 1544: 'vsum4ubs', 1800: 'vsum4sbs', 1608: 'vsum4shs',
    1672: 'vsum2sws', 1928: 'vsumsws',
    10: 'vaddfp', 74: 'vsubfp', 266: 'vrefp', 330: 'vrsqrtefp', 394: 'vexptefp', 458: 'vlogefp',
    522: 'vrfin', 586: 'vrfiz', 650: 'vrfip', 714: 'vrfim', 778: 'vcfux', 842: 'vcfsx',
    906: 'vctuxs', 970: 'vctsxs', 1034: 'vmaxfp', 1098: 'vminfp',
    12: 'vmrghb', 76: 'vmrghh', 140: 'vmrghw', 268: 'vmrglb', 332: 'vmrglh', 396: 'vmrglw',
    524: 'vspltb', 588: 'vsplth', 652: 'vspltw', 780: 'vspltisb', 844: 'vspltish',
    908: 'vspltisw', 1036: 'vslo', 1100: 'vsro',
    14: 'vpkuhum', 78: 'vpkuwum', 142: 'vpkuhus', 206: 'vpkuwus', 270: 'vpkshus', 334: 'vpkswus',
    398: 'vpkshss', 462: 'vpkswss', 526: 'vupkhsb', 590: 'vupkhsh', 654: 'vupklsb',
    718: 'vupklsh', 782: 'vpkpx', 846: 'vupkhpx', 974: 'vupklpx',
}
# compares: 10-bit extended opcode, Rc in bit 21
_VC = {6: 'vcmpequb', 70: 'vcmpequh', 134: 'vcmpequw', 198: 'vcmpeqfp', 454: 'vcmpgefp',
       518: 'vcmpgtub', 582: 'vcmpgtuh', 646: 'vcmpgtuw', 710: 'vcmpgtfp', 774: 'vcmpgtsb',
       838: 'vcmpgtsh', 902: 'vcmpgtsw', 966: 'vcmpbfp'}
# VX forms whose A field is an immediate
VX_UIMM = {'vspltb', 'vsplth', 'vspltw', 'vcfux', 'vcfsx', 'vctuxs', 'vctsxs'}
VX_SIMM = {'vspltisb', 'vspltish', 'vspltisw'}

SPR_XER, SPR_LR, SPR_CTR, SPR_VRSAVE = 1, 8, 9, 256


def decode(w, addr):
    op = w >> 26
    d = (w >> 21) & 31
    a = (w >> 16) & 31
    b = (w >> 11) & 31
    I = lambda mn, **kw: Insn(addr, w, mn, **kw)

    if op in _D:
        mn = _D[op]
        if op in _LOGIC_IMM:
            return I(mn, d=a, a=d, imm=w & 0xFFFF, rc=1 if op in (28, 29) else 0)
        return I(mn, d=d, a=a, imm=_sx(w & 0xFFFF, 16), rc=1 if op == 13 else 0)
    if op == 10 or op == 11:
        l = (w >> 21) & 1
        mn = ('cmpli' if op == 10 else 'cmpi')
        return I(mn, bf=d >> 2, l=l, a=a, imm=(w & 0xFFFF) if op == 10 else _sx(w & 0xFFFF, 16))
    if op == 2 or op == 3:
        return I('tdi' if op == 2 else 'twi', d=d, a=a, imm=_sx(w & 0xFFFF, 16))
    if op == 16:
        aa = (w >> 1) & 1
        t = _sx(w & 0xFFFC, 16)
        return I('bc', bo=d, bi=a, lk=w & 1, target=(t if aa else addr + t) & 0xFFFFFFFF)
    if op == 17:
        return I('sc') if (w & 2) else None
    if op == 18:
        aa = (w >> 1) & 1
        t = _sx(w & 0x03FFFFFC, 26)
        return I('b', lk=w & 1, target=(t if aa else addr + t) & 0xFFFFFFFF)
    if op == 19:
        xo = (w >> 1) & 0x3FF
        if xo == 16:
            return I('bclr', bo=d, bi=a, lk=w & 1)
        if xo == 528:
            return I('bcctr', bo=d, bi=a, lk=w & 1)
        if xo == 0:
            return I('mcrf', bf=d >> 2, a=a >> 2)
        cr = {33: 'crnor', 129: 'crandc', 193: 'crxor', 225: 'crnand', 257: 'crand',
              289: 'creqv', 417: 'crorc', 449: 'cror'}.get(xo)
        if cr:
            return I(cr, d=d, a=a, b=b)
        if xo == 150:
            return I('isync')
        return None
    if op == 20 or op == 21 or op == 23:
        mn = {20: 'rlwimi', 21: 'rlwinm', 23: 'rlwnm'}[op]
        return I(mn, d=a, a=d, b=b, sh=b, mb=(w >> 6) & 31, me=(w >> 1) & 31, rc=w & 1)
    if op == 30:
        xo = (w >> 2) & 7
        sh = b | (((w >> 1) & 1) << 5)
        m6 = ((w >> 6) & 31) | (((w >> 5) & 1) << 5)
        if xo < 4:
            mn = ('rldicl', 'rldicr', 'rldic', 'rldimi')[xo]
            return I(mn, d=a, a=d, sh=sh, mb=m6, me=m6, rc=w & 1)
        xo4 = (w >> 1) & 15
        if xo4 == 8 or xo4 == 9:
            return I('rldcl' if xo4 == 8 else 'rldcr', d=a, a=d, b=b, mb=m6, me=m6, rc=w & 1)
        return None
    if op == 31:
        xo = (w >> 1) & 0x3FF
        rc = w & 1
        if xo == 0 or xo == 32:
            return I('cmp' if xo == 0 else 'cmpl', bf=d >> 2, l=(w >> 21) & 1, a=a, b=b)
        if xo == 4 or xo == 68:
            return I('tw' if xo == 4 else 'td', d=d, a=a, b=b)
        xo9 = xo & 0x1FF
        if xo9 in _XO31 and xo not in _X31 and xo not in _X31_UNARY and xo not in (
                339, 467, 371, 144, 19, 824, 826, 827, 598, 854):
            return I(_XO31[xo9], d=d, a=a, b=b, oe=(w >> 10) & 1, rc=rc)
        if xo in _X31:
            mn = _X31[xo]
            if xo in _X31_RC:
                return I(mn, d=a, a=d, b=b, rc=rc)
            return I(mn, d=d, a=a, b=b, rc=1 if mn.endswith('.') else 0)
        if xo in _X31_UNARY:
            return I(_X31_UNARY[xo], d=a, a=d, rc=rc)
        if xo == 824:
            return I('srawi', d=a, a=d, sh=b, rc=rc)
        if xo == 826 or xo == 827:
            return I('sradi', d=a, a=d, sh=b | ((xo & 1) << 5), rc=rc)
        if xo == 19:
            return I('mfcr', d=d)
        if xo == 144:
            return I('mtcrf', a=d, crm=(w >> 12) & 0xFF)
        if xo == 339 or xo == 467 or xo == 371:
            spr = ((w >> 16) & 31) | (((w >> 11) & 31) << 5)
            return I({339: 'mfspr', 467: 'mtspr', 371: 'mftb'}[xo], d=d, spr=spr)
        if xo == 598:
            return I('lwsync' if (d & 3) == 1 else 'sync')
        if xo == 854:
            return I('eieio')
        if xo in (342, 374, 822):
            return I('dst')
        return None
    if op == 58:
        mn = ('ld', 'ldu', 'lwa', None)[w & 3]
        return I(mn, d=d, a=a, imm=_sx(w & 0xFFFC, 16)) if mn else None
    if op == 62:
        mn = ('std', 'stdu', None, None)[w & 3]
        return I(mn, d=d, a=a, imm=_sx(w & 0xFFFC, 16)) if mn else None
    if op == 59 or op == 63:
        xo5 = (w >> 1) & 31
        c = (w >> 6) & 31
        tab = _A59 if op == 59 else _A63
        if xo5 in tab:
            return I(tab[xo5], d=d, a=a, b=b, c=c, rc=w & 1)
        if op == 59:
            return None
        xo = (w >> 1) & 0x3FF
        if xo in _X63:
            return I(_X63[xo], d=d, b=b, rc=w & 1)
        if xo == 0 or xo == 32:
            return I('fcmpu' if xo == 0 else 'fcmpo', bf=d >> 2, a=a, b=b)
        if xo == 583:
            return I('mffs', d=d, rc=w & 1)
        if xo in (38, 70, 134, 711, 64):
            return I({38: 'mtfsb1', 70: 'mtfsb0', 134: 'mtfsfi', 711: 'mtfsf', 64: 'mcrfs'}[xo])
        return None
    if op == 4:
        xo6 = w & 63
        if xo6 in _VA:
            mn = _VA[xo6]
            c = (w >> 6) & 31
            if mn == 'vsldoi':
                return I(mn, d=d, a=a, b=b, sh=c & 15)
            return I(mn, d=d, a=a, b=b, c=c)
        xo10 = w & 0x3FF
        if xo10 in _VC:
            return I(_VC[xo10], d=d, a=a, b=b, rc=(w >> 10) & 1)
        xo11 = w & 0x7FF
        if xo11 in _VX:
            mn = _VX[xo11]
            if mn in VX_UIMM:
                return I(mn, d=d, b=b, imm=a)
            if mn in VX_SIMM:
                return I(mn, d=d, imm=_sx(a, 5))
            return I(mn, d=d, a=a, b=b)
        return None
    return None


def mask32(mb, me):
    """rlw* mask as the old port computes it (mb, me are bit numbers 0..31, big-endian)."""
    if mb <= me:
        return ((0xFFFFFFFF >> mb) & (0xFFFFFFFF << (31 - me))) & 0xFFFFFFFF
    return ((0xFFFFFFFF >> mb) | (0xFFFFFFFF << (31 - me))) & 0xFFFFFFFF


def mask64(mb, me):
    M = 0xFFFFFFFFFFFFFFFF
    if mb <= me:
        return ((M >> mb) & (M << (63 - me))) & M
    return ((M >> mb) | (M << (63 - me))) & M
