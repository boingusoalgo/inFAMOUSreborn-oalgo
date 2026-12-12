"""v258 ultrawide probe: scan memdump\\dump_NNN.bin files (PS3MEM01, big-endian guest memory) for the camera's
16:9 aspect: floats equal to 16/9 or 9/16, and 4x4 matrices whose diagonal has p11/p00 == 16/9 (projection) or
p00/p11 == 16/9 (inverse projection). Addresses that hold the same kind of value in every dump are listed first.
usage: python aspect_scan.py dump_000.bin [dump_001.bin ...]   (no numpy needed)"""
import sys, struct, array
try:
    import numpy as np
except ImportError:
    np = None
A = 16.0 / 9.0
def regions(path):
    with open(path, 'rb') as f:
        assert f.read(8) == b'PS3MEM01'
        frame = struct.unpack('<Q', f.read(8))[0]
        while True:
            h = f.read(8)
            if len(h) < 8: break
            ea, sz = struct.unpack('<II', h)
            yield frame, ea, f.read(sz)
def scan(path):
    hits = {}
    tot = 0
    for frame, ea, b in regions(path):
        tot += len(b)
        a = array.array('f'); a.frombytes(b[:len(b) // 4 * 4]); a.byteswap()
        n = len(a)
        idx = range(n)
        if np is not None:   # candidates only, then the exact checks below
            v = np.frombuffer(b[:n * 4], dtype='>f4').astype(np.float64)
            with np.errstate(all='ignore'):
                c = ((v > 1.7777) & (v < 1.7779)) | ((v > 0.56249) & (v < 0.56251))
                x, y = v[:-5], v[5:]
                r = (x > 0.05) & (x < 20.0) & (y > 0) & ((np.abs(y / x - A) < 2e-4) | (np.abs(x / y - A) < 2e-4))
                c[:-5] |= r
            idx = np.nonzero(c)[0].tolist()
        for i in idx:
            x = a[i]
            if 1.7777 < x < 1.7779: hits[ea + 4 * i] = ('aspect', x)
            elif 0.56249 < x < 0.56251: hits[ea + 4 * i] = ('inv_aspect', x)
            elif 0.05 < x < 20.0 and i + 5 < n:
                y = a[i + 5]
                if y > 0 and abs(y / x - A) < 2e-4 and i + 15 < n:
                    hits[ea + 4 * i] = ('proj', tuple(a[i:i + 16]))
                elif y > 0 and abs(x / y - A) < 2e-4 and i + 15 < n:
                    hits[ea + 4 * i] = ('invproj', tuple(a[i:i + 16]))
    print('# %s: frame %d, %d MB, %d hits' % (path, frame, tot >> 20, len(hits)))
    return hits
all_h = [scan(p) for p in sys.argv[1:]]
common = set(all_h[0])
for h in all_h[1:]: common &= set(h)
def show(ea, v):
    k, x = v
    if isinstance(x, tuple): x = ' '.join('%.5g' % t for t in x)
    else: x = '%.7g' % x
    print('%08X %-10s %s' % (ea, k, x))
print('## in every dump (%d)' % len(common))
for ea in sorted(common)[:400]: show(ea, all_h[0][ea])
print('## first dump only (first 200)')
for ea in sorted(set(all_h[0]) - common)[:200]: show(ea, all_h[0][ea])
