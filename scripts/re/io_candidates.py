"""Inventory of candidate IOE configuration bits in the three Marvin EP1C3 .rbf images.
usage: python3 -I io_candidates.py OUTDIR ohci.bin capture.bin render.bin

Writes OUTDIR/io_bits.csv: one line per (region, frame, bit) that is set in at least one design
inside the IO-candidate regions, with a 3-bit mask of the designs that set it
(1 = ohci, 2 = capture, 4 = render) -- derived offsets only, no raw data.
Prints per-region summaries, left/right mirror check, and a position-cluster count
(a rough, HYPOTHETICAL estimate of pad slots along each edge).
"""
import sys, os
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rbf_parse as P

EDGE_REGIONS = {
    # name: (frames, bit range)  -- see report.md section 2 for why these are IO candidates
    'L_edge':   (range(0, 3), (0, 632)),
    'L_sparse': (range(3, 16), (0, 632)),
    'L_ic':     (range(16, 23), (0, 632)),
    'R_ic':     (range(915, 922), (0, 632)),
    'R_sparse': (range(922, 935), (0, 632)),
    'R_edge':   (range(935, 938), (0, 632)),
}

def load(paths):
    R = [P.parse(p) for p in paths]
    return np.array([np.unpackbits(np.frombuffer(b''.join(r['main']), np.uint8).reshape(938, 79),
                                   axis=1, bitorder='little') for r in R]).astype(bool)

def clusters(pos, gap):
    pos = sorted(set(pos))
    if not pos: return []
    out = [[pos[0]]]
    for p in pos[1:]:
        if p - out[-1][-1] <= gap: out[-1].append(p)
        else: out.append([p])
    return out

def main(outdir, paths):
    M = load(paths)
    mask = M[0] * 1 + M[1] * 2 + M[2] * 4
    os.makedirs(outdir, exist_ok=True)
    with open(os.path.join(outdir, 'io_bits.csv'), 'w') as fh:
        fh.write('region,frame,bit,mask\n')
        for name, (frs, (lo, hi)) in EDGE_REGIONS.items():
            for f in frs:
                for b in range(lo, hi):
                    if mask[f, b]:
                        fh.write('%s,%d,%d,%d\n' % (name, f, b, mask[f, b]))
    print('== per-region bit-mask histogram (1=ohci 2=capture 4=render, 7=all three) ==')
    for name, (frs, (lo, hi)) in EDGE_REGIONS.items():
        sub = mask[list(frs), lo:hi]
        h = {m: int((sub == m).sum()) for m in range(1, 8)}
        print('%-9s frames %d-%d  %s' % (name, frs[0], frs[-1], h))
    print('\n== left/right mirror check (bits common to all three designs) ==')
    C = mask == 7
    for a, b in ((0, 937), (1, 936), (2, 935)):
        A = set(np.nonzero(C[a])[0].tolist()); B = set(np.nonzero(C[b])[0].tolist())
        print('frame %d (%d bits) vs %d (%d bits): shared %d, left-only %s, right-only %s'
              % (a, len(A), b, len(B), len(A & B), sorted(A - B), sorted(B - A)))
    print('\n== design-exclusive bits in edge frames (candidate per-pad settings) ==')
    for name in ('L_edge', 'R_edge'):
        frs = EDGE_REGIONS[name][0]
        for f in frs:
            for m, lab in ((1, 'ohci'), (2, 'capture'), (4, 'render'), (3, 'ohci+capture'), (5, 'ohci+render'), (6, 'capture+render')):
                pos = np.nonzero(mask[f] == m)[0].tolist()
                if pos: print('  %s frame %d %-15s %s' % (name, f, lab, pos))
    print('\n== position clusters along the frame (gap <= 6 bits) of all bits in edge frames ==')
    print('   (HYPOTHESIS: one cluster ~ one IOE slot or one row; needs Quartus reference designs to confirm)')
    for name in ('L_edge', 'R_edge'):
        pos = [b for f in EDGE_REGIONS[name][0] for b in np.nonzero(mask[f])[0].tolist()]
        cl = clusters(pos, 6)
        print('  %s: %d clusters: %s' % (name, len(cl), ' '.join('%d-%d' % (c[0], c[-1]) for c in cl)))
    for name in ('L_sparse', 'R_sparse'):
        for m, lab in ((1, 'ohci'), (2, 'capture'), (4, 'render')):
            pos = [b for f in EDGE_REGIONS[name][0] for b in np.nonzero(mask[f] & m)[0].tolist()]
            print('  %s %-8s set bits %3d, distinct offsets %3d, clusters(gap<=6) %d'
                  % (name, lab, len(pos), len(set(pos)), len(clusters(pos, 6))))

if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2:5])
