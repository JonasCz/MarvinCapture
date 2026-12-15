"""Side-by-side crops of top.png and bottom_mirrored.png at the same board region, with markers.
usage: python3 -I pair.py DIR X0 Y0 X1 Y1 SCALE OUT [--mark x,y ...] [--chips U4,FX2] [--grid N]"""
import sys, os, cv2, numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import chips
a = sys.argv
D = a[1]; x0, y0, x1, y1 = map(int, a[2:6]); s = float(a[6]); out = a[7]
marks = [tuple(map(float, a[i + 1].split(','))) for i in range(len(a)) if a[i] == '--mark']
names = a[a.index('--chips') + 1].split(',') if '--chips' in a else []
grid = int(a[a.index('--grid') + 1]) if '--grid' in a else 0
tiles = []
for f in ('top.png', 'bottom_mirrored.png'):
    c = cv2.imread(os.path.join(D, f))[y0:y1, x0:x1]
    c = cv2.resize(c, None, fx=s, fy=s, interpolation=cv2.INTER_CUBIC if s > 1 else cv2.INTER_AREA)
    P = lambda x, y: (int((x - x0) * s), int((y - y0) * s))
    for m in marks:
        cv2.drawMarker(c, P(*m), (0, 0, 255), cv2.MARKER_CROSS, 14, 1)
    for ch in names:
        for i, (p, n) in chips.pins(ch).items():
            if x0 <= p[0] < x1 and y0 <= p[1] < y1:
                q = p + n * 10
                cv2.putText(c, str(i), P(*q), cv2.FONT_HERSHEY_SIMPLEX, 0.35, (0, 255, 255), 1)
    if grid:
        for gx in range((x0 // grid + 1) * grid, x1, grid):
            cv2.putText(c, str(gx), (int((gx - x0) * s), 12), cv2.FONT_HERSHEY_SIMPLEX, 0.35, (0, 255, 0), 1)
        for gy in range((y0 // grid + 1) * grid, y1, grid):
            cv2.putText(c, str(gy), (0, int((gy - y0) * s)), cv2.FONT_HERSHEY_SIMPLEX, 0.35, (0, 255, 0), 1)
    tiles.append(c)
sep = np.full((tiles[0].shape[0], 6, 3), 255, np.uint8)
cv2.imwrite(out, np.hstack([tiles[0], sep, tiles[1]]))
