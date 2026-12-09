#!/usr/bin/env python3
"""Remove from a generated PPU source file the functions the new translator replaces.

usage: ppu_strip.py IN.cpp OUT.cpp --translated ppu.json

Part of wiring the translation into the game (wire.cmake). ppu.json is what ppu_xlate.py wrote;
every function it lists as translated is defined by the new objects under the old symbol
(ppu_xlate.py --as-old), so its old definition has to go. Everything else in the file stays
as it is: helpers, the functions kept on the old code, the function table.

A definition is the line `void func_XXXXXXXX(ppu_context* ctx) {` up to the next line that is
just `}`, which is how the lifter writes every function.
"""
import argparse, json, re, sys

DEF = re.compile(rb'^void func_([0-9A-Fa-f]{8})\(ppu_context\* ctx\) \{[^\n]*\n', re.M)


def strip(data, translated):
    out, pos, cut = [], 0, 0
    for m in DEF.finditer(data):
        addr = int(m.group(1), 16)
        if addr not in translated:
            continue
        end = data.find(b'\n}', m.end())
        if end < 0:
            sys.exit(f'func_{addr:08X}: no end of function found')
        end += 2
        nxt = DEF.search(data, m.end())
        if nxt and nxt.start() < end:
            sys.exit(f'func_{addr:08X}: another function starts inside it')
        out.append(data[pos:m.start()])
        out.append(b'/* func_%08X: translated by rebuild/ppu */' % addr)
        pos = end
        cut += 1
    out.append(data[pos:])
    return b''.join(out), cut


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('src')
    ap.add_argument('dst')
    ap.add_argument('--translated', required=True)
    a = ap.parse_args()
    translated = set(json.load(open(a.translated))['translated'])
    data, cut = strip(open(a.src, 'rb').read(), translated)
    with open(a.dst, 'wb') as fh:
        fh.write(data)
    print(f'{a.dst}: {cut} functions removed')


if __name__ == '__main__':
    main()
