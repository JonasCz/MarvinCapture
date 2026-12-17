"""Throwaway: closed-loop near-lossless (JPEG-LS style) vs lossless, same predictors as before."""
import os, numpy as np
exec(open(os.path.join(os.path.dirname(__file__), 'comp_study.py')).read().split("# --- jobs ---")[0])
# --- jobs ---
C = os.environ.get("MARVIN_CAPTURES", os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "captures")) + "/"

def code_near(x, W, kind, near, w=None):
    """returns quantised residuals (what gets entropy coded) and max reconstruction error"""
    x = x.astype(np.int64).tolist(); n = len(x)
    rec = [0] * n; out = []; d = 2 * near + 1; maxerr = 0
    start = W + 2 if kind == 'med' else 4
    for i in range(start): rec[i] = x[i]
    for i in range(start, n):
        if kind == 'med':
            a, b, c = rec[i - 1], rec[i - W], rec[i - W - 1]
            p = min(a, b) if c >= max(a, b) else (max(a, b) if c <= min(a, b) else a + b - c)
        else:  # LPC with fitted weights (chroma)
            p = int(round(w[0] * rec[i-1] + w[1] * rec[i-2] + w[2] * rec[i-3] + w[3] * rec[i-4] + w[4]))
            p = min(max(p, 0), 255)
        r = x[i] - p
        q = (r + near) // d if r >= 0 else -((-r + near) // d)
        rv = min(max(p + q * d, 0), 255)
        rec[i] = rv; maxerr = max(maxerr, abs(rv - x[i])); out.append(q)
    return np.array(out), maxerr

def bits(q):
    return rice_bits(np.array(q) & 0xff) if False else rice_bits(q)

N = 300000
jobs = [("VHS S-Video", C + "marvin-rawcap-vhs-test/vhs.u8", 0.5, 1),
        ("VHS bars good tape", C + "colorbars-pal-locked/sv-pal-bars-gain-3db.u8", 0.9, 1),
        ("blank tape noise", C + "colorbars-pal-locked/sv-pal-bars-gain-3db.u8", 0.10, 1),
        ("DVD S-Video", C + "marvin-rawcap-vhs-test/dvd-sv1.u8", 0.5, 1)]
for name, p, fr, yodd in jobs:
    d = chunk(p, fr, 2 * N)
    y, c = d[yodd::2], d[1 - yodd::2]
    _, w = lsq(c.astype(np.int64), (1, 2, 3, 4), N - 10)
    res = {}
    for near in (0, 1, 2):
        qy, ey = code_near(y, 864, 'med', near)
        qc, ec = code_near(c, 864, 'lpc', near, w)
        by, bc = rice_bits(qy), rice_bits(qc)
        res[near] = (by, bc, ey, ec)
    print(f"\n{name}")
    for near, (by, bc, ey, ec) in res.items():
        print(f"  NEAR={near}: Y {by:.2f} b, C {bc:.2f} b, pair {by+bc:.2f} b/16 -> {16/(by+bc):.2f}x  "
              f"(max err Y {ey}, C {ec})  -> {27*(by+bc)/16:.1f} MB/s")
x = chunk(C + "marvin-rawcap-vhs-test/comp-locked.u8", 0.5, 2 * N)[0::2].astype(np.int64)
_, w8 = lsq(x, (1, 2, 3, 4), N - 10)
print("\nComposite VHS (LPC4)")
for near in (0, 1, 2):
    q, e = code_near(x, 864, 'lpc', near, w8)
    b = rice_bits(q); print(f"  NEAR={near}: {b:.2f} b -> {8/b:.2f}x (max err {e}) -> {13.5*b/8:.1f} MB/s")
