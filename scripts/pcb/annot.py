"""Crop with chip pin labels and optional traced polylines.
usage: python3 -I annot.py IMAGE X0 Y0 X1 Y1 SCALE OUT [--chips U4,FX2] [--every N] [--off PX] [--grid STEP]
       [--path 'label:x,y;x,y;...'] ... (paths drawn in magenta with label at the start)"""
import sys, os, cv2, numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import chips
a = sys.argv
img = cv2.imread(a[1], cv2.IMREAD_COLOR)
x0, y0, x1, y1 = map(int, a[2:6]); s = float(a[6]); out = a[7]
def opt(k, d):
    return a[a.index(k) + 1] if k in a else d
names = [c for c in opt('--chips', '').split(',') if c]
every = int(opt('--every', '1')); off = float(opt('--off', '45')); grid = int(opt('--grid', '0'))
mirror_lbl = '--mirror' in a
c = img[y0:y1, x0:x1].copy()
if '--enh' in a:  # red channel (copper under green mask shows best there), local contrast stretch
    r = c[..., 2]
    r = cv2.createCLAHE(clipLimit=3.0, tileGridSize=(max(1, (x1 - x0) // 100), max(1, (y1 - y0) // 100))).apply(r)
    c = cv2.cvtColor(r, cv2.COLOR_GRAY2BGR)
c = cv2.resize(c, None, fx=s, fy=s, interpolation=cv2.INTER_AREA if s < 1 else cv2.INTER_CUBIC)
def P(x, y):
    return int(round((x - x0) * s)), int(round((y - y0) * s))
fs = max(0.35, 0.45 * min(s, 2))
for ch in names:
    for i, (p, n) in chips.pins(ch).items():
        if not (x0 <= p[0] < x1 and y0 <= p[1] < y1):
            continue
        cv2.circle(c, P(*p), max(2, int(3 * s)), (0, 0, 255), 1)
        if i % every == 0 or i in (1,):
            q = p + n * off
            X, Y = P(*q)
            col = (0, 255, 255) if i % 5 else (0, 128, 255)
            cv2.line(c, P(*(p + n * 8)), (X, Y), col, 1)
            cv2.putText(c, str(i), (X - 8, Y + 4), cv2.FONT_HERSHEY_SIMPLEX, fs, (0, 0, 0), 3)
            cv2.putText(c, str(i), (X - 8, Y + 4), cv2.FONT_HERSHEY_SIMPLEX, fs, col, 1)
k = 0
while '--path' in a[k + 1:]:
    k = a.index('--path', k + 1)
    lbl, pts = a[k + 1].split(':', 1)
    pts = [tuple(map(float, q.split(','))) for q in pts.split(';')]
    for u, v in zip(pts, pts[1:]):
        cv2.line(c, P(*u), P(*v), (255, 0, 255), 1)
    for u in pts:
        cv2.circle(c, P(*u), 3, (255, 0, 255), -1)
    cv2.putText(c, lbl, (P(*pts[0])[0] + 4, P(*pts[0])[1] - 4), cv2.FONT_HERSHEY_SIMPLEX, fs, (255, 0, 255), 1)
if grid:
    for gx in range((x0 // grid + 1) * grid, x1, grid):
        X = int((gx - x0) * s); cv2.line(c, (X, 0), (X, 8), (0, 255, 0), 1)
        cv2.putText(c, str(gx), (X + 2, 18), cv2.FONT_HERSHEY_SIMPLEX, 0.4, (0, 255, 0), 1)
    for gy in range((y0 // grid + 1) * grid, y1, grid):
        Y = int((gy - y0) * s); cv2.line(c, (0, Y), (8, Y), (0, 255, 0), 1)
        cv2.putText(c, str(gy), (2, Y - 2), cv2.FONT_HERSHEY_SIMPLEX, 0.4, (0, 255, 0), 1)
cv2.imwrite(out, c)
