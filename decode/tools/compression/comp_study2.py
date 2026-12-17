"""Throwaway study part 2: FPGA-realistic predictors (integer shift-add, sign-sign LMS), LOCO-style
per-context Rice, BT.656 (YUY2) and DV."""
import os, subprocess, numpy as np
exec(open(os.path.join(os.path.dirname(__file__), 'comp_study.py')).read().split("# --- jobs ---")[0])

# --- jobs ---
C = os.environ.get("MARVIN_CAPTURES", os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "captures")) + "/"

def fixed(x, taps, sh):
    """integer predictor: p = (sum c_i*x[n-i] + bias) >> sh  (shift-add in HW)"""
    x = x.astype(np.int64); L = len(taps)
    acc = sum(c * x[L - 1 - i:len(x) - 1 - i] for i, c in enumerate(taps))
    off = 128 * ((1 << sh) - sum(taps))     # chroma rides on 128
    p = np.clip((acc + off + (1 << (sh - 1))) >> sh, 0, 255)
    return x[L:] - p

def sslms(x, order=8, mu_sh=10, pre=None):
    """sign-sign LMS cascaded after a fixed stage; python loop on a slice (slow but fine)"""
    e = x.astype(np.int64) if pre is None else pre
    e = e[:200000]
    w = np.zeros(order, np.int64); out = np.zeros(len(e), np.int64)
    for n in range(order, len(e)):
        h = e[n - order:n][::-1]
        p = int(w @ h) >> 12
        r = e[n] - p; out[n] = r
        w += np.sign(r) * np.sign(h) << (12 - mu_sh + 6)
    return out[order:]

def ctx_rice(r, ctx, n):
    z = fold(r); tot = 0
    for k in range(n):
        m = ctx == k
        if m.sum():
            zz = z[m]
            kk = max(0, int(np.floor(np.log2(max(zz.mean(), 1)))))
            q = np.minimum(zz >> kk, 24)
            tot += (q + 1 + kk + np.where(q >= 24, 8, 0)).sum()
    return tot / len(r)

def show(lab, r):
    print(f"  {lab:40s} H0 {H(r):.2f}  Rice {rice_bits(r):.2f} -> {8/rice_bits(r):.2f}x")

# print LS weights for chroma and luma, then integer versions
d = chunk(C + "colorbars-pal-locked/sv-pal-bars-gain-3db.u8", 0.9, 1728 * 1250)
y, c = d[1::2].astype(np.int64), d[0::2].astype(np.int64)
for nm, x in [("Y good bars", y), ("C good bars", c)]:
    r, w = lsq(x, (1, 2, 3, 4), 400000)
    print(nm, "LS4 weights", np.round(w, 3))
print("\nC good bars, integer predictors:")
show("LS4 (float, fitted)", lsq(c, (1, 2, 3, 4), 400000)[0])
show("resonator: -x1 - x2 (fsc~fs/3)", c[2:] - np.clip(384 - c[1:-1] - c[:-2], 0, 255))
show("x[n-3] (one subcarrier cycle)", c[3:] - c[:-3])
show("(-15 x1 - 16 x2)/16", fixed(c, [-15, -16], 4))
show("x3 then SS-LMS(8)", sslms(c, 8, pre=c[3:] - c[:-3]))
print("\nY good bars:")
show("2a-b", y[2:] - (2 * y[1:-1] - y[:-2]))
show("(3a - b + ... ) MED", med(y, 864)[0])
show("left then SS-LMS(8)", sslms(y, 8, pre=y[1:] - y[:-1]))
r, ctx = med(y, 864)
print(f"  MED + per-context Rice (8 ctx)          {ctx_rice(r, ctx, 8):.2f} b")

# composite: chroma+luma together
d = chunk(C + "marvin-rawcap-vhs-test/comp-locked.u8", 0.5, 1728 * 1250)[0::2].astype(np.int64)
print("\nComposite:")
show("x[n-3]", d[3:] - d[:-3])
show("x3 then SS-LMS(16)", sslms(d, 16, pre=d[3:] - d[:-3]))
show("left then SS-LMS(16)", sslms(d, 16, pre=d[1:] - d[:-1]))
r, _ = lsq(d, tuple(range(1, 9)), 400000); show("LS8 float", r)
r, _ = lsq(d, tuple(range(1, 9)) + (1727, 1728, 1729), 400000); show("LS8 + 2 lines up (PAL 1728: 2 lines)", r)

# BT.656 / YUY2 from the hardware decoder avi
def avi_frames(p, nframes=4, skip=100):
    with open(p, 'rb') as f:
        buf = f.read(200_000_000)
    out, pos, k = [], buf.find(b'movi'), 0
    while len(out) < nframes:
        pos = buf.find(b'00dc', pos + 4)
        if pos < 0: break
        ln = int.from_bytes(buf[pos + 4:pos + 8], 'little')
        if ln == 720 * 576 * 2:
            k += 1
            if k > skip: out.append(np.frombuffer(buf[pos + 8:pos + 8 + ln], np.uint8))
        pos += 8
    return np.concatenate(out)
f = avi_frames(C + "marvincapture-GUI-tests/analog-hardware-decoder-0001.avi").astype(np.int64)
Y = f[0::2]; U = f[1::4]; V = f[3::4]
print("\nBT.656 (YUY2 720x576, hardware decoder):  raw 16 b/pixel")
for nm, x, W in [("Y", Y, 720), ("Cb", U, 360), ("Cr", V, 360)]:
    r, ctx = med(x, W)
    print(f"  {nm}: MED Rice {rice_bits(r):.2f}  ctx-Rice {ctx_rice(r, ctx, 8):.2f}  left Rice {rice_bits(x[1:]-x[:-1]):.2f}")

# DV
for p in [os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tests", "data", "dv-ntsc-32k.dv")]:
    raw = os.path.getsize(p)
    for cmd in (["zstd", "-19", "-c", p], ["xz", "-9", "-c", p], ["gzip", "-9", "-c", p]):
        try:
            n = len(subprocess.run(cmd, capture_output=True).stdout)
            print(f"DV {os.path.basename(p)} {cmd[0]}: {raw/n:.3f}x")
        except FileNotFoundError:
            pass
