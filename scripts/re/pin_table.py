"""Per-pin table for EP1C3 images: IOE configuration (solve_coded.py database) plus first-hop routing evidence
(route_coded.py candidates), one column per image.

usage: python3 -I pin_table.py DB.json ROUTE.json image.rbf [image2.rbf ...]

IOE column: IN / OUT (output driver configured), +ri / +ro (IOE input / output register), +pu (weak pull-up),
'unused' (Quartus-unused pad), '?' (bits disagree: a setting outside the reference alphabet).
IN OUT OE columns: number of the pin's first-hop route bits set (0 = '.').  On held-out reference designs OUT is
exact; IN misses vendor-style routes (see docs/handoff/fpga-pinout-re.md), so 'IN' with no route hit can be an
unused pad reserved as input; OE catches about 80 % of dynamic output enables.
Old Quartus reserved unused pads as inputs (they look like IN), and pads with an OUT driver but no OUT route
are outputs driving a constant (ground).
"""
import sys, json, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import solve_coded as S, route_coded as R


def main(a):
    db, rt, imgs = a[0], json.load(open(a[1])), a[2:]
    names, feat = S.features(db, imgs)
    C = list(R.CLASSES)
    for path in imgs:
        keys, b = R.load(path); kidx = {R.addr(k): j for j, k in enumerate(keys)}
        feat[os.path.basename(path)]['route'] = {int(p): {c: sum(int(b[kidx[a]]) for a in e[c]) for c in C} for p, e in rt.items()}
    print('pin   ' + ''.join('%-34s' % os.path.basename(f)[:28] for f in imgs) + '\n      ' + ('%-34s' % ('IOE        ' + ' '.join(C))) * len(imgs))
    for p in sorted(int(x) for x in rt):
        cells = []
        for f in imgs:
            F = feat[os.path.basename(f)]; r = F['route'][p]
            cells.append('%-10s %s' % (S.short(F[p]), ' '.join('%d' % r[c] if r[c] else '.' for c in C)))
        print('%-5d ' % p + ''.join('%-34s' % c for c in cells))


if __name__ == '__main__':
    if len(sys.argv) < 4:
        print(__doc__); sys.exit(1)
    main(sys.argv[1:])
