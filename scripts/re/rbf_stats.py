"""Statistics / segmentation of the three Marvin EP1C3 .rbf images.
usage: python3 -I rbf_stats.py ohci.bin capture.bin render.bin
Prints: entropy per region, frame-period scan, region segmentation (hypothesis),
pairwise diff statistics per region, zero/identical frame counts.
"""
import sys, os, math, collections
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rbf_parse as P

# Working segmentation of the 938 main frames (see report.md; boundaries of the
# LAB columns are known only modulo +-6 frames).
REGIONS = [
    ('IO-L  edge frames 0-2', 0, 3),
    ('IO-L  sparse 3-15', 3, 16),
    ('IO-L? interconnect 16-22', 16, 23),
    ('LAB L0..L11 (23..382)', 23, 383),
    ('mid: M4K cfg/routing 383..418', 383, 419),
    ('mid: zero block 419..536', 419, 537),
    ('mid: 537..560', 537, 561),
    ('LAB R0..R11 (561..914)', 561, 915),
    ('IO-R? interconnect 915-921', 915, 922),
    ('IO-R  sparse 922-934', 922, 935),
    ('IO-R  edge frames 935-937', 935, 938),
]

def entropy(b):
    c = collections.Counter(b); n = len(b)
    return -sum(v / n * math.log2(v / n) for v in c.values()) if n else 0.0

def bits_of(frames):
    return np.unpackbits(np.frombuffer(b''.join(frames), np.uint8).reshape(len(frames), 79), axis=1, bitorder='little').astype(bool)

def main(paths):
    R = [P.parse(p) for p in paths]
    names = [os.path.basename(p) for p in paths]
    for r, n in zip(R, names):
        print('%s: CRC/structure errors: %s' % (n, r['errors'] or 'none'))
    print('\n== whole-file and per-section byte entropy (bits/byte) and 1-bit density ==')
    for r, n in zip(R, names):
        d = r['raw']; main = b''.join(r['main'])
        secs = [('file', d), ('header 0..75', d[:76]), ('blockA', r['blockA']),
                ('replicated (de-rep)', b''.join(r['rep'])), ('main frames', main)]
        print(n, '; '.join('%s H=%.2f ones=%.3f' % (s, entropy(b), np.unpackbits(np.frombuffer(b, np.uint8)).mean()) for s, b in secs))
    print('\n== frame-period scan on main area (bit autocorrelation, top lags) ==')
    for r, n in zip(R, names):
        d = r['raw'][76:76 + 955 * 82]
        b = np.unpackbits(np.frombuffer(d, np.uint8), bitorder='little').astype(float); b -= b.mean()
        F = np.fft.rfft(b, 2 * len(b)); ac = np.fft.irfft(F * np.conj(F))[:3000]; ac /= ac[0]
        top = sorted(range(100, 3000), key=lambda k: -ac[k])[:5]
        print(n, 'top lags (bits):', top, '-> 656 bits = 82 bytes; data area', len(d), 'bytes =', len(d) / 82, 'x 82')
    print('\n== frame-level period (popcount autocorrelation over main frames) ==')
    for r, n in zip(R, names):
        pc = bits_of(r['main']).sum(1).astype(float); pc -= pc.mean()
        ac = np.correlate(pc, pc, 'full')[len(pc) - 1:]; ac /= ac[0]
        print(n, 'top frame lags:', sorted(range(5, 200), key=lambda k: -ac[k])[:6])
    B = [bits_of(r['main']) for r in R]
    print('\n== per-region statistics (popcount per design; pairwise Hamming; identical/zero frames) ==')
    for lab, a, b in REGIONS:
        pcs = [int(x[a:b].sum()) for x in B]
        ham = {'%d-%d' % (i, j): int((B[i][a:b] ^ B[j][a:b]).sum()) for i in range(3) for j in range(i + 1, 3)}
        allsame = sum(1 for f in range(a, b) if (B[0][f] == B[1][f]).all() and (B[1][f] == B[2][f]).all())
        zero = sum(1 for f in range(a, b) if not (B[0][f] | B[1][f] | B[2][f]).any())
        common = int((B[0][a:b] & B[1][a:b] & B[2][a:b]).sum())
        excl = [int((B[k][a:b] & ~B[(k + 1) % 3][a:b] & ~B[(k + 2) % 3][a:b]).sum()) for k in range(3)]
        print('%-32s frames %4d popcount %s common-to-all %5d exclusive %s hamming %s identical-frames %d zero-frames %d'
              % (lab, b - a, pcs, common, excl, ham, allsame, zero))
    print('\n== LAB column popcounts (30-frame columns, left base 23, right base 561) ==')
    for k, x in enumerate(B):
        L = [int(x[23 + 30 * c: 53 + 30 * c].sum()) for c in range(12)]
        Rr = [int(x[561 + 30 * c: 591 + 30 * c].sum()) for c in range(12)]
        print(names[k], 'L', L, 'R', Rr)

if __name__ == '__main__':
    main(sys.argv[1:4])
