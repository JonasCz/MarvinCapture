"""Count traces crossing a line segment: red-channel profile peaks.
usage: python3 -I profile.py IMAGE X0 Y0 X1 Y1 [MINPROM]"""
import sys, cv2, numpy as np
a = sys.argv
img = cv2.imread(a[1], cv2.IMREAD_COLOR)[..., 2].astype(np.float32)
img = cv2.GaussianBlur(img, (0, 0), 1.5)
x0, y0, x1, y1 = map(float, a[2:6]); mp = float(a[6]) if len(a) > 6 else 12
n = int(np.hypot(x1 - x0, y1 - y0))
t = np.linspace(0, 1, n)
xs, ys = x0 + t * (x1 - x0), y0 + t * (y1 - y0)
v = cv2.remap(img, xs.astype(np.float32)[None], ys.astype(np.float32)[None], cv2.INTER_LINEAR)[0]
peaks = []
for i in range(3, n - 3):
    if v[i] == v[i - 3:i + 4].max():
        lo = min(v[max(0, i - 15):i].min(), v[i + 1:i + 16].min())
        if v[i] - lo > mp:
            if not peaks or i - peaks[-1][0] > 5:
                peaks.append((i, v[i], v[i] - lo))
print(len(peaks), 'peaks')
for i, val, pr in peaks:
    print('  (%.0f,%.0f) val %.0f prom %.0f' % (xs[i], ys[i], val, pr))
