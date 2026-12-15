"""Fit lead pitch and phase along one row of QFP leads.
usage: python3 -I leadfit.py IMAGE axis(x|y) FIXED LO HI [HALFWIDTH]
axis=y: leads lie along a vertical line x=FIXED, positions LO..HI in y. Prints the lead centres."""
import sys, cv2, numpy as np
a = sys.argv
img = cv2.imread(a[1], cv2.IMREAD_GRAYSCALE).astype(np.float32)
ax = a[2]; f = int(a[3]); lo, hi = int(a[4]), int(a[5]); hw = int(a[6]) if len(a) > 6 and not a[6].startswith("-") else 10
if ax == 'y':
    prof = img[lo:hi, f - hw:f + hw].mean(axis=1)
else:
    prof = img[f - hw:f + hw, lo:hi].mean(axis=0)
prof = prof - prof.mean()
t = np.arange(len(prof))
best = None
for p in (np.arange(23.5, 26.5, 0.01) if "--pitch" not in sys.argv else np.arange(float(sys.argv[sys.argv.index("--pitch")+1])-1.5, float(sys.argv[sys.argv.index("--pitch")+1])+1.5, 0.01)):
    z = (prof * np.exp(-2j * np.pi * t / p)).sum()
    if best is None or abs(z) > best[0]:
        best = (abs(z), p, z)
_, p, z = best
ph = -np.angle(z) / (2 * np.pi) * p  # brightness peak offset
first = lo + (ph % p)
print('pitch %.3f first peak %.1f' % (p, first))
print('peaks:', ' '.join('%.1f' % (first + k * p) for k in range(int((hi - first) / p) + 1)))
