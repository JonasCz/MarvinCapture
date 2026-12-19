"""Software PAL encoder for the decoder comparison (decode/ycdecode/README.md "Comparison").

Turns 720 x 576 yuv422p frames (BT.601 limited range) into what the araw image captures: the
SAA7113's ADC samples at 13.5 MHz, line-locked (864 a line), as a .u8 file.

  python encode_pal.py SRC.yuv OUT.u8 --mode svideo|composite [--noise 1.0] [--frames N]

svideo: Y/C byte pairs, Y first (2 bytes a sample); composite: one byte a sample (the decimated
araw composite format). Levels like a capture at the fixed -3 dB gain: sync tip 16, blanking 64,
white 176 (luma and composite), chroma centred on 128 in S-Video. The colour carrier is
283.75 + 1/625 cycles a line, the V switch alternates line by line, burst +-135 degrees, 10 cycles
from 5.6 us; chroma low-passed to ~1.3 MHz before modulation (as an encoder does), luma to
~5.5 MHz. Lines 23-310 / 336-623 carry the picture (frame rows 0, 2, ... / 1, 3, ...).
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
    eq_lines = {3: (0, 1), 4: (1, 1), 5: (1, 1), 623: (1, 1), 624: (1, 1), 625: (1, 1), 311: (1, 1),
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


def encode(src, out, mode, noise, frames, seed=1):
    rng = np.random.default_rng(seed)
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
            if 23 <= ln <= 310 or 336 <= ln <= 623:
                row = 2 * (ln - 23) if ln <= 310 else 2 * (ln - 336) + 1
                lum[X0:X0 + W] = BLANK + UNIT * yl[row]
                c[X0:X0 + W] = UNIT * (u[row] * np.sin(ph[X0:X0 + W]) + vsw * v[row] * np.cos(ph[X0:X0 + W]))
            if not (ln <= 6 or 310 <= ln <= 318 or ln >= 623):
                c += burst_env * (0.15 / 0.7 * UNIT) * (-np.sin(ph) + vsw * np.cos(ph)) / np.sqrt(2)  # 300 mV p-p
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


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("out")
    ap.add_argument("--mode", default="svideo", choices=["svideo", "composite"])
    ap.add_argument("--noise", type=float, default=1.0)
    ap.add_argument("--frames", type=int)
    ap.add_argument("--start", type=int, default=0)
    a = ap.parse_args()
    src = np.memmap(a.src, np.uint8, "r")
    src = src[a.start * W * H * 2:]
    with open(a.out, "wb") as out:
        encode(src, out, a.mode, a.noise, a.frames)


if __name__ == "__main__":
    main()
