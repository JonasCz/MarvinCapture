"""Run the tracer from chip pins (outward) and draw all paths on one crop.
usage: python3 -I tracepins.py WORKPREFIX IMAGE CHIP PINLIST OUT X0 Y0 X1 Y1 SCALE [--start-off PX] [--enh]
PINLIST: e.g. 18-25,29"""
import sys, os, cv2, numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import chips, tracer
a = sys.argv
W, IMG, CH, PL, OUT = a[1:6]
x0, y0, x1, y1 = map(int, a[6:10]); s = float(a[10])
off = float(a[a.index('--start-off') + 1]) if '--start-off' in a else 12
pl = []
for part in PL.split(','):
    if '-' in part:
        u, v = map(int, part.split('-')); pl += list(range(u, v + 1))
    else:
        pl.append(int(part))
tr = tracer.Tracer(W + '_t.png', W + '_silk.png', W + '_vias.json')
P = chips.pins(CH)
img = cv2.imread(IMG)
c = img[y0:y1, x0:x1].copy()
if '--enh' in a:
    r = cv2.createCLAHE(3.0, (8, 8)).apply(c[..., 2]); c = cv2.cvtColor(r, cv2.COLOR_GRAY2BGR)
c = cv2.resize(c, None, fx=s, fy=s, interpolation=cv2.INTER_CUBIC if s > 1 else cv2.INTER_AREA)
cols = [(255, 0, 255), (0, 255, 255), (255, 255, 0), (0, 128, 255), (0, 255, 0), (255, 0, 0), (0, 0, 255), (255, 255, 255)]
for j, i in enumerate(pl):
    p, n = P[i]
    r = tr.follow(p + n * off, n)
    col = cols[j % len(cols)]
    pts = [(int((q[0] - x0) * s), int((q[1] - y0) * s)) for q in r['path']]
    for u, v in zip(pts, pts[1:]):
        cv2.line(c, u, v, col, 1)
    cv2.putText(c, str(i), (pts[0][0] + 3, pts[0][1] - 3), cv2.FONT_HERSHEY_SIMPLEX, 0.45, col, 1)
    cv2.putText(c, str(i), (pts[-1][0] + 3, pts[-1][1] + 12), cv2.FONT_HERSHEY_SIMPLEX, 0.45, col, 1)
    print(CH, i, r['end'], [round(v) for v in r['at']], 'len', r['len'], r['notes'][:3])
cv2.imwrite(OUT, c)
