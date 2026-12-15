"""Detect vias/holes (Hough circles) on a prepared CLAHE image; writes JSON list of [x, y, r].
usage: python3 -I vias.py CL_PNG OUT_JSON [x0 y0 x1 y1]"""
import sys, json, cv2, numpy as np
a = sys.argv
cl = cv2.imread(a[1], cv2.IMREAD_GRAYSCALE)
x0, y0, x1, y1 = (map(int, a[3:7]) if len(a) > 6 else (0, 0, cl.shape[1], cl.shape[0]))
sub = cv2.medianBlur(cl[y0:y1, x0:x1], 3)
c = cv2.HoughCircles(sub, cv2.HOUGH_GRADIENT, dp=1, minDist=18, param1=90, param2=17, minRadius=9, maxRadius=18)
out = []
if c is not None:
    for x, y, r in c[0]:
        # a via: bright ring, darker centre
        X, Y = int(x), int(y)
        ring = []
        for t in np.linspace(0, 2 * np.pi, 24, endpoint=False):
            u, v = int(X + r * np.cos(t)), int(Y + r * np.sin(t))
            if 0 <= u < sub.shape[1] and 0 <= v < sub.shape[0]:
                ring.append(sub[v, u])
        cen = sub[max(0, Y - 2):Y + 3, max(0, X - 2):X + 3].mean()
        if ring and np.median(ring) - cen > 25:
            out.append([float(x + x0), float(y + y0), float(r)])
json.dump(out, open(a[2], 'w'))
print(len(out), 'vias')
