"""Throwaway study: how compressible are the captures? Entropy of prediction residuals and the
cost of a realistic adaptive Rice coder, per predictor. Not project code."""
import os, sys, numpy as np

def H(r):
    c = np.bincount((r.astype(np.int64) & 0xff), minlength=256).astype(float)
    p = c[c > 0] / c.sum()
    return float(-(p * np.log2(p)).sum())

def Hctx(r, ctx, n):
    tot = 0.0
    rr = r.astype(np.int64) & 0xff
    for k in range(n):
        m = ctx == k
        if m.sum():
            tot += H(rr[m]) * m.sum()
    return tot / len(r)

def fold(r):  # residual mod 256 into signed, then zigzag
    s = ((r.astype(np.int64) + 128) & 0xff) - 128
    return np.where(s >= 0, 2 * s, -2 * s - 1)

def rice_bits(r, shift=4):
    # LOCO-I style adaptive k: A/N running, reset-halving every 64
    z = fold(r)
    A, N, bits = 16, 1, 0
    # vectorised approximation: k from a moving average of |z| over 32 samples
    ma = np.convolve(z, np.ones(32) / 32, mode='full')[:len(z)]
    ma = np.concatenate([[8], ma[:-1]])
    k = np.clip(np.floor(np.log2(np.maximum(ma, 1))).astype(int), 0, 7)
    q = z >> k
    q = np.minimum(q, 24)  # escape: 24 ones + 8 raw bits
    return float((q + 1 + k + np.where(q >= 24, 8, 0)).mean())

def lsq(x, lags, n):
    # fixed linear predictor fitted by least squares (upper bound for a fixed integer filter)
    L = max(lags)
    X = np.stack([x[L - l:len(x) - l] for l in lags], 1).astype(float)
    y = x[L:].astype(float)
    X1 = np.concatenate([X, np.ones((len(y), 1))], 1)
    w, *_ = np.linalg.lstsq(X1[:n], y[:n], rcond=None)
    pred = np.clip(np.round(X1 @ w), 0, 255)
    return (y - pred).astype(np.int64), w

def med(x, W):
    a = x[W:-0 or None][:-1] if False else None
    xi = x.astype(np.int64)
    cur = xi[W + 1:]
    A = xi[W:-1]          # left
    B = xi[1:-W]          # above
    C = xi[:-W - 1]       # above-left
    mx, mn = np.maximum(A, B), np.minimum(A, B)
    p = np.where(C >= mx, mn, np.where(C <= mn, mx, A + B - C))
    grad = np.abs(A - C) + np.abs(B - C) + np.abs(A - B)
    ctx = np.minimum(np.floor(np.log2(grad + 1)).astype(int), 7)
    return cur - p, ctx

def report(name, x, W):
    x = x.astype(np.int64)
    print(f"\n== {name}  ({len(x)/1e6:.1f} M samples, line {W})  raw H0 {H(x):.2f} b")
    rows = []
    rows.append(("left", x[1:] - x[:-1], None))
    rows.append(("2*left-left2", x[2:] - (2 * x[1:-1] - x[:-2]), None))
    rows.append(("above (1 line)", x[W:] - x[:-W], None))
    r, ctx = med(x, W)
    rows.append(("MED (LOCO-I)", r, ctx))
    for lags, lab in [((1, 2, 3, 4), "LS 4 taps horiz"),
                      ((1, 2, 3, 4, W - 1, W, W + 1), "LS 4 horiz + 3 above"),
                      ((1, 2, 3, 4, 2 * W - 1, 2 * W, 2 * W + 1), "LS 4 horiz + 3 two-lines-up"),
                      ((1, 2, 3, 4, 4 * W, 4 * W + 1, 4 * W - 1), "LS 4 horiz + 3 four-lines-up")]:
        r, w = lsq(x, lags, min(len(x) - max(lags) - 1, 400000))
        rows.append((lab, r, None))
    for lab, r, ctx in rows:
        extra = f"  ctx-H {Hctx(r, ctx, 8):.2f}" if ctx is not None else ""
        print(f"  {lab:32s} H0 {H(r):.2f} b  Rice {rice_bits(r):.2f} b  -> {8/rice_bits(r):.2f}x{extra}")

def chunk(path, off_frac, nbytes):
    import os
    sz = os.path.getsize(path)
    off = int(sz * off_frac) & ~1
    with open(path, 'rb') as f:
        f.seek(off)
        return np.frombuffer(f.read(nbytes), np.uint8)

# --- jobs ---
C = os.environ.get("MARVIN_CAPTURES", os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "captures")) + "/"
N = 1728 * 625 * 2  # two frames of bytes
jobs = [
    ("VHS S-Video locked AGC (vhs.u8)", C + "marvin-rawcap-vhs-test/vhs.u8", 0.5, 1),
    ("VHS bars locked (worn tape region)", C + "colorbars-pal-locked/sv-pal-bars-gain-3db.u8", 0.40, 1),
    ("VHS bars good tape", C + "colorbars-pal-locked/sv-pal-bars-gain-3db.u8", 0.9, 1),
    ("blank/stopped tape (noise)", C + "colorbars-pal-locked/sv-pal-bars-gain-3db.u8", 0.10, 1),
    ("bad PAL tape locked AGC", C + "bad-pal-tape-locked/sv-pal-badtape-locked-agc.u8", 0.5, 1),
    ("DVD S-Video", C + "marvin-rawcap-vhs-test/dvd-sv1.u8", 0.5, 1),
    ("NTSC tape locked", C + "marvin-rawcap-vhs-test/sv-ntsc-tape-locked-gain-3db.u8", 0.5, 0),
]
for name, p, fr, yodd in jobs:
    d = chunk(p, fr, N if 'NTSC' not in name else 1716 * 525 * 2)
    W = 858 if 'NTSC' in name else 864
    y = d[yodd::2]; c = d[1 - yodd::2]
    report(name + " Y", y, W)
    report(name + " C", c, W)
d = chunk(C + "marvin-rawcap-vhs-test/comp-locked.u8", 0.5, N)
report("Composite VHS locked (one byte/pair)", d[0::2], 864)
