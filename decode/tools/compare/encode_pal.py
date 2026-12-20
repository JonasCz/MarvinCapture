"""Software PAL encoder for the decoder comparison (decode/ycdecode/README.md "Comparison").

Turns 720 x 576 yuv422p frames (BT.601 limited range) into what the araw image captures: the
SAA7113's ADC samples at 13.5 MHz, line-locked (864 a line), as a .u8 file.

  python encode_pal.py SRC.yuv OUT.u8 --mode svideo|composite [--noise 1.0] [--frames N] [--standard ntsc]

svideo: Y/C byte pairs, Y first (2 bytes a sample); composite: one byte a sample (the decimated
araw composite format). Levels like a capture at the fixed -3 dB gain: sync tip 16, blanking 64,
white 176 (luma and composite), chroma centred on 128 in S-Video. The colour carrier is
283.75 + 1/625 cycles a line, the V switch alternates line by line, burst +-135 degrees, 10 cycles
from 5.6 us; chroma low-passed to ~1.3 MHz before modulation (as an encoder does), luma to
~5.5 MHz. Lines 23-310 / 336-623 carry the picture (frame rows 0, 2, ... / 1, 3, ...).

--standard ntsc: NTSC-M (SMPTE 170M) instead: 858 samples a line, 525 lines, carrier 227.5 cycles a
line (3.579545 MHz), 7.5 IRE setup, sync 40 IRE (tip 16, blanking 64, white 184 codes), chroma
scaled by 0.925 with the luma, burst 9 cycles at 180 degrees (-U) from 5.3 us, 40 IRE p-p. SRC
frames 720 x 480 (crop_ntsc.py makes them from the 576-line set); field 2 lines 285-524 are frame
rows 0, 2, ..., field 1 lines 23-262 rows 1, 3, ... (the bottom field first in time, as DV has it)
"""
import argparse
import sys

import numpy as np

W, H = 720, 576
N = 864
X0 = 132  # first active sample after 0H
FSC = (1135.0 / 4.0 + 1.0 / 625.0) / N  # cycles a sample
TIP, BLANK, WHITE = 16.0, 64.0, 176.0
CMID = 128.0
SYNC = BLANK - TIP  # 300 mV
UNIT = WHITE - BLANK  # 700 mV


def lowpass(x, fc, taps=31, axis=-1):
    """Windowed-sinc low-pass along axis (fc in cycles a sample)."""
    n = np.arange(taps) - taps // 2
    h = 2 * fc * np.sinc(2 * fc * n) * np.blackman(taps)
    h /= h.sum()
    return np.apply_along_axis(lambda r: np.convolve(r, h, mode="same"), axis, x)


def sync_line(ln):
    """Sync / blanking waveform of frame line ln (1..625) in units of 'low' (1 = tip), N samples."""
    t = np.arange(N, dtype=float)
    half = N / 2

    def pulse(x, w):
        r = 1.4
        s = lambda v: 0.5 - 0.5 * np.cos(np.pi * np.clip(v, 0, 1))
        return s((x + r) / (2 * r)) - s((x - w + r) / (2 * r))

    first = t < half
    broad_lines = {1: (1, 1), 2: (1, 1), 3: (1, 0), 313: (0, 1), 314: (1, 1), 315: (1, 1)}
    # (line 623: an hsync, its picture's first half, an equalizing pulse at its middle: BT.470)
    eq_lines = {3: (0, 1), 4: (1, 1), 5: (1, 1), 623: (0, 1), 624: (1, 1), 625: (1, 1), 311: (1, 1),
                312: (1, 1), 313: (1, 0), 316: (1, 1), 317: (1, 1), 318: (1, 0)}
    low = np.zeros(N)
    for h, sl in ((0, first), (1, ~first)):
        x = t - h * half
        b = broad_lines.get(ln, (0, 0))[h]
        e = eq_lines.get(ln, (0, 0))[h]
        if b:
            low += pulse(x, half - 63.0) * sl
        elif e:
            low += pulse(x, 32.0) * sl
        elif h == 0:
            low += pulse(x, 63.0) * sl
    # the next line's leading edge
    low += pulse(t - N, 63.0)
    return np.minimum(low, 1.0)


SYNCS = [None] + [sync_line(ln) for ln in range(1, 626)]


def frame_lines(y, cb, cr):
    """Per frame line: luma (N samples, codes above blanking, x UNIT) and U, V (fractions of white)."""
    # 13.5 MHz picture row -> line samples
    yl = (y.astype(float) - 16.0) / 219.0
    cbu = np.repeat(cb.astype(float), 2, axis=1)
    cru = np.repeat(cr.astype(float), 2, axis=1)
    # 4:2:2 -> 13.5 MHz: smooth the repeat (half-band)
    cbu = lowpass(cbu, 0.25, 15)
    cru = lowpass(cru, 0.25, 15)
    u = 0.493 * (cbu - 128.0) * 1.772 / 224.0
    v = 0.877 * (cru - 128.0) * 1.402 / 224.0
    # encoder bandwidths: chroma ~1.3 MHz, luma ~5.5 MHz (at 13.5 MHz)
    u = lowpass(u, 1.3 / 13.5, 31)
    v = lowpass(v, 1.3 / 13.5, 31)
    yl = lowpass(yl, 5.5 / 13.5, 15)
    return yl, u, v


def fshift(x, d):
    """x delayed by d samples (fractional, circular over the line: the wrap lands in blanking)."""
    f = np.fft.rfftfreq(len(x))
    return np.fft.irfft(np.fft.rfft(x) * np.exp(-2j * np.pi * f * d), len(x))


class Vcr:
    """VCR-like impairments: time-base error (a slow wander the line-locked PLL half follows, plus
    line-to-line jitter), a head switch a few lines before each vertical sync (the time base
    jumps and settles), colour-under chroma (the carrier on the stable clock, not on the lines,
    with a phase wander and per-line phase noise; the burst follows), dropouts, and noise."""

    def __init__(self, rng):
        self.rng = rng
        self.walk = 0.0
        self.cph = 0.0
        self.hs = 0.0
        self.cjit = 4.0

    def line(self, line_abs, ln):
        r = self.rng
        self.walk = 0.98 * self.walk + r.normal(0, 0.15)
        tb = 2.0 * np.sin(2 * np.pi * line_abs / 157.0) + self.walk + r.normal(0, 0.25)
        if ln in (306, 619):
            self.hs = 12.0
        self.hs *= 0.85
        tb += self.hs
        self.cph = 0.995 * self.cph + r.normal(0, np.radians(2.0))
        cph = self.cph + r.normal(0, np.radians(self.cjit))
        return tb, cph


def encode(src, out, mode, noise, frames, seed=1, vcr=False, cjit=None):
    rng = np.random.default_rng(seed)
    vc = Vcr(np.random.default_rng(seed + 1)) if vcr else None
    if vc is not None and cjit is not None:
        vc.cjit = cjit
    fs = W * H * 2
    nfr = len(src) // fs if frames is None else frames
    t = np.arange(N, dtype=float)
    burst_win = ((t >= 76) & (t < 106)).astype(float)
    # soft burst envelope
    burst_env = np.convolve(burst_win, np.hanning(7) / np.hanning(7).sum(), mode="same")
    line_abs = 0
    for fi in range(nfr):
        f = src[fi * fs:(fi + 1) * fs]
        y = f[:W * H].reshape(H, W)
        cb = f[W * H:W * H + W * H // 2].reshape(H, W // 2)
        cr = f[W * H + W * H // 2:].reshape(H, W // 2)
        yl, u, v = frame_lines(y, cb, cr)
        ys = np.empty((625, N))
        cs = np.empty((625, N))
        for ln in range(1, 626):
            n0 = line_abs * N
            ph = 2 * np.pi * FSC * (n0 + t)
            vsw = 1.0 if line_abs % 2 == 0 else -1.0
            lum = np.full(N, BLANK) - SYNC * SYNCS[ln]
            c = np.zeros(N)
            act = 23 <= ln <= 310 or 336 <= ln <= 623
            has_burst = not (ln <= 6 or 310 <= ln <= 318 or ln >= 623)
            if vc is None:
                if act:
                    row = 2 * (ln - 23) if ln <= 310 else 2 * (ln - 336) + 1
                    lum[X0:X0 + W] = BLANK + UNIT * yl[row]
                    c[X0:X0 + W] = UNIT * (u[row] * np.sin(ph[X0:X0 + W]) + vsw * v[row] * np.cos(ph[X0:X0 + W]))
                if has_burst:
                    c += burst_env * (0.15 / 0.7 * UNIT) * (-np.sin(ph) + vsw * np.cos(ph)) / np.sqrt(2)  # 300 mV p-p
            else:
                tb, cph = vc.line(line_abs, ln)
                uu = np.zeros(N)
                vv = np.zeros(N)
                if act:
                    row = 2 * (ln - 23) if ln <= 310 else 2 * (ln - 336) + 1
                    lum[X0:X0 + W] = BLANK + UNIT * yl[row]
                    uu[X0:X0 + W] = u[row]
                    vv[X0:X0 + W] = v[row]
                    if vc.rng.random() < 0.003:  # dropout: a white streak
                        a0 = vc.rng.integers(X0, X0 + W - 160)
                        ln_d = vc.rng.integers(20, 150)
                        lum[a0:a0 + ln_d] = BLANK + UNIT * (0.9 + 0.1 * vc.rng.random(ln_d))
                        uu[a0:a0 + ln_d] = 0
                        vv[a0:a0 + ln_d] = 0
                lum = fshift(lum, tb)
                uu = fshift(uu, tb)
                vv = fshift(vv, tb)
                be = fshift(burst_env, tb) if has_burst else 0.0
                phv = ph + cph  # colour-under: the carrier on the clock, with its own wander
                c = UNIT * (uu * np.sin(phv) + vsw * vv * np.cos(phv))
                c += be * (0.15 / 0.7 * UNIT) * (-np.sin(phv) + vsw * np.cos(phv)) / np.sqrt(2)
                if ln in range(306, 311) or ln in range(619, 624):  # head-switch noise
                    lum += vc.rng.normal(0, 6.0, N)
            if ln == 623:  # the second half is the equalizing pulse's
                lum[N // 2 - 12:] = (BLANK - SYNC * SYNCS[ln])[N // 2 - 12:]
                c = np.asarray(c, dtype=float) * (np.arange(N) < N // 2 - 12)
            ys[ln - 1] = lum
            cs[ln - 1] = c
            line_abs += 1
        if mode == "svideo":
            a = ys + rng.normal(0, noise, ys.shape)
            b = CMID + cs + rng.normal(0, noise, cs.shape)
            pairs = np.stack([a, b], axis=-1)
            out.write(np.clip(np.rint(pairs), 0, 255).astype(np.uint8).tobytes())
        else:
            a = ys + cs + rng.normal(0, noise, ys.shape)
            out.write(np.clip(np.rint(a), 0, 255).astype(np.uint8).tobytes())
        if fi % 50 == 0:
            print(f"frame {fi}/{nfr}", file=sys.stderr)


NN = 858
FSC_N = 227.5 / NN
HN = 480


def sync_line_ntsc(ln):
    """NTSC sync / blanking of frame line ln (1..525, SMPTE 170M numbering) in units of 'low'."""
    t = np.arange(NN, dtype=float)
    half = NN / 2

    def pulse(x, w):
        r = 1.4
        sm = lambda v: 0.5 - 0.5 * np.cos(np.pi * np.clip(v, 0, 1))
        return sm((x + r) / (2 * r)) - sm((x - w + r) / (2 * r))

    # half-line slots counted from line 1's start: 2 * (ln - 1) + h
    eq = set(range(0, 6)) | set(range(12, 18)) | set(range(525, 531)) | set(range(537, 543))
    broad = set(range(6, 12)) | set(range(531, 537))
    low = np.zeros(NN)
    for h in (0, 1):
        k = 2 * (ln - 1) + h
        x = t - h * half
        sl = (t < half) if h == 0 else (t >= half)
        if k in broad:
            low += pulse(x, half - 63.0) * sl
        elif k in eq:
            low += pulse(x, 31.0) * sl
        elif h == 0:
            low += pulse(x, 63.0) * sl
    nxt = ln % 525 + 1
    kn = 2 * (nxt - 1)
    low += pulse(t - NN, (half - 63.0) if kn in broad else 31.0 if kn in eq else 63.0)
    return np.minimum(low, 1.0)


def encode_ntsc(src, out, mode, noise, frames, seed=1):
    rng = np.random.default_rng(seed)
    syncs = [None] + [sync_line_ntsc(ln) for ln in range(1, 526)]
    tip, blank = 16.0, 64.0
    ire = (blank - tip) / 40.0
    unit = 100 * ire
    fs = W * HN * 2
    nfr = len(src) // fs if frames is None else frames
    t = np.arange(NN, dtype=float)
    win = ((t >= 72) & (t < 72 + 9 / FSC_N)).astype(float)
    benv = np.convolve(win, np.hanning(7) / np.hanning(7).sum(), mode="same")
    x0 = 122
    line_abs = 0
    for fi in range(nfr):
        f = src[fi * fs:(fi + 1) * fs]
        y = f[:W * HN].reshape(HN, W)
        cb = f[W * HN:W * HN + W * HN // 2].reshape(HN, W // 2)
        cr = f[W * HN + W * HN // 2:].reshape(HN, W // 2)
        yl, u, v = frame_lines(y, cb, cr)
        ys = np.empty((525, NN))
        cs = np.empty((525, NN))
        for ln in range(1, 526):
            ph = 2 * np.pi * FSC_N * (line_abs * NN + t)
            lum = np.full(NN, blank) - (blank - tip) * syncs[ln]
            c = np.zeros(NN)
            row = 2 * (ln - 23) + 1 if 23 <= ln <= 262 else 2 * (ln - 285) if 285 <= ln <= 524 else None
            if row is not None:
                a = slice(x0, x0 + W)
                lum[a] = blank + unit * (0.075 + 0.925 * yl[row])
                c[a] = 0.925 * unit * (u[row] * np.sin(ph[a]) + v[row] * np.cos(ph[a]))
            if not (ln <= 9 or 264 <= ln <= 272):
                c += benv * (20 * ire) * -np.sin(ph)
            ys[ln - 1] = lum
            cs[ln - 1] = c
            line_abs += 1
        if mode == "svideo":
            a = ys + rng.normal(0, noise, ys.shape)
            b = CMID + cs + rng.normal(0, noise, cs.shape)
            out.write(np.clip(np.rint(np.stack([a, b], axis=-1)), 0, 255).astype(np.uint8).tobytes())
        else:
            a = ys + cs + rng.normal(0, noise, ys.shape)
            out.write(np.clip(np.rint(a), 0, 255).astype(np.uint8).tobytes())
        if fi % 50 == 0:
            print(f"frame {fi}/{nfr}", file=sys.stderr)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("out")
    ap.add_argument("--mode", default="svideo", choices=["svideo", "composite"])
    ap.add_argument("--noise", type=float, default=1.0)
    ap.add_argument("--frames", type=int)
    ap.add_argument("--start", type=int, default=0)
    ap.add_argument("--vcr", action="store_true", help="VCR-like impairments (see class Vcr)")
    ap.add_argument("--cjit", type=float, help="VCR: per-line chroma phase noise, degrees (default 4)")
    ap.add_argument("--standard", default="pal", choices=["pal", "ntsc"])
    a = ap.parse_args()
    src = np.memmap(a.src, np.uint8, "r")
    if a.standard == "ntsc":
        src = src[a.start * W * HN * 2:]
        with open(a.out, "wb") as out:
            encode_ntsc(src, out, a.mode, a.noise, a.frames)
        return
    src = src[a.start * W * H * 2:]
    with open(a.out, "wb") as out:
        encode(src, out, a.mode, a.noise, a.frames, vcr=a.vcr, cjit=a.cjit)


if __name__ == "__main__":
    main()
