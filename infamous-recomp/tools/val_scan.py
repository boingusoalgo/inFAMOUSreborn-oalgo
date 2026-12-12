"""v258 ultrawide probe: find floats near given values in memdump files (PS3MEM01, big-endian guest memory).
usage: python val_scan.py --vals 2.0668,1.1626 --tol 0.004 [--pair 1.7778] dump_a.bin [dump_b.bin]
--tol is relative. --pair R: instead, list addresses where two floats within 8 words have ratio R (+-tol).
Prints addresses found in every dump (with 16 floats of context from the first dump), capped at --max (300)."""
import sys, struct, argparse
import numpy as np
ap = argparse.ArgumentParser(); ap.add_argument('--vals', default=''); ap.add_argument('--tol', type=float, default=0.003)
ap.add_argument('--pair', type=float, default=0); ap.add_argument('--max', type=int, default=300); ap.add_argument('dumps', nargs='+')
a = ap.parse_args()
vals = [float(x) for x in a.vals.split(',') if x]
def regions(path):
    with open(path, 'rb') as f:
        assert f.read(8) == b'PS3MEM01'; f.read(8)
        while True:
            h = f.read(8)
            if len(h) < 8: break
            ea, sz = struct.unpack('<II', h); yield ea, f.read(sz)
def scan(path):
    out = {}
    for ea, b in regions(path):
        v = np.frombuffer(b[:len(b) // 4 * 4], dtype='>f4').astype(np.float64)
        with np.errstate(all='ignore'):
            if a.pair:
                for d in range(1, 9):
                    x, y = v[:-d], v[d:]
                    m = (np.abs(x) > 1e-3) & (np.abs(x) < 1e3) & (np.abs(y / x / a.pair - 1) < a.tol)
                    for i in np.nonzero(m)[0]: out[ea + 4 * int(i)] = (d, v[i:i + 16])
            else:
                for t in vals:
                    m = np.abs(v / t - 1) < a.tol
                    for i in np.nonzero(m)[0]: out[ea + 4 * int(i)] = (t, v[i:i + 16])
    return out
res = [scan(p) for p in a.dumps]
com = set(res[0])
for r in res[1:]: com &= set(r)
print('# hits per dump', [len(r) for r in res], 'common', len(com))
for ea in sorted(com)[:a.max]:
    k, ctx = res[0][ea]
    print('%08X %-8g %s' % (ea, k, ' '.join('%.6g' % x for x in ctx)))
