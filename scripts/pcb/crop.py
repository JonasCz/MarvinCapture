"""Crop a region of a registered board image, optionally scaled, with a mm/px grid label.
usage: python3 -I crop.py IMAGE X0 Y0 X1 Y1 SCALE OUT [--grid STEP]"""
import sys, cv2
a = sys.argv
img = cv2.imread(a[1], cv2.IMREAD_COLOR)
x0, y0, x1, y1 = map(int, a[2:6]); s = float(a[6]); out = a[7]
grid = int(a[a.index('--grid') + 1]) if '--grid' in a else 0
c = img[y0:y1, x0:x1].copy()
c = cv2.resize(c, None, fx=s, fy=s, interpolation=cv2.INTER_AREA if s < 1 else cv2.INTER_CUBIC)
if grid:
    for gx in range((x0 // grid + 1) * grid, x1, grid):
        X = int((gx - x0) * s); cv2.line(c, (X, 0), (X, 8), (0, 255, 255), 1)
        cv2.putText(c, str(gx), (X + 2, 18), cv2.FONT_HERSHEY_SIMPLEX, 0.4, (0, 255, 255), 1)
    for gy in range((y0 // grid + 1) * grid, y1, grid):
        Y = int((gy - y0) * s); cv2.line(c, (0, Y), (8, Y), (0, 255, 255), 1)
        cv2.putText(c, str(gy), (2, Y - 2), cv2.FONT_HERSHEY_SIMPLEX, 0.4, (0, 255, 255), 1)
cv2.imwrite(out, c)
