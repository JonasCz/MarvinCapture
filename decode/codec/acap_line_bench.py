#!/usr/bin/env python3
"""Size and speed of a small line coder for acap (docs/reference/codec.md#coder-a-acap, "Coder A"), on
BT.656 lines from hardware-decoder captures. Counts code bits and FPGA cycles; writes no bitstream.

usage: acap_line_bench.py FILE.avi [--every N] [--from FRAME] [--one-state] [--noise]
  FILE: a 720-wide 4:2:2 capture recorded through the SAA7113 (read with ffmpeg).
  --noise: synthetic lines instead of a file (uniform and Gaussian noise: the worst cases).

Coder: each component is predicted by its own previous sample (128 at the line start); residual mod 256,
zigzag, adaptive Rice per state (A = 512; k = A's top bit - 7, 0..7; A += 16 z - A/8), quotient cap 12 with an
8-bit escape. States: Y, and Cb + Cr. Samples in wire order (Cb Y Cr Y).
Speed model: one sample per cycle at most, one field of up to 8 bits per cycle, samples arriving at
27 MB/s against a 48 MHz IFCLK (1.778 cycles); backlog = samples waiting in the LLC-to-IFCLK FIFO (512)."""
import subprocess, sys
import numpy as np

ARR = 48.0 / 27.0
HDR = 9                                  # record + acap header

def code_lines(x, one_state=False):
    """x: lines x 1440 (u8, Cb Y Cr Y) -> bits per line, cycles per line, max backlog per line"""
    n, w = x.shape
    x = x.astype(np.int32)
    comp = np.array([1, 0, 2, 0])
    prev = np.full((3, n), 128, np.int32)
    A = np.full((2, n), 512, np.int32)
    bits = np.zeros(n, np.int64); cyc = np.zeros(n, np.int64)
    t = np.zeros(n); back = np.zeros(n)
    for i in range(w):
        c = comp[i & 3]; s = 0 if (c == 0 or one_state) else 1
        e = (x[:, i] - prev[c]) & 255
        prev[c] = x[:, i]
        z = ((e << 1) & 255) ^ np.where(e & 128, 255, 0)
        a = A[s]
        k = np.zeros(n, np.int32)
        for b in range(8, 15):
            k = np.where(a >> b & 1, b - 7, k)
        A[s] = a - (a >> 3) + (z << 4)
        q = z >> k; esc = q >= 12
        rz = np.where(esc, 12, q); tl = np.where(esc, 8, k + 1)
        bits += rz + tl
        r = rz.copy(); cc = np.ones(n, np.int64)
        for _ in range(3):
            more = r + tl > 8
            cc += more; r = np.where(more, r - np.minimum(r, 8), r)
        cyc += cc
        t = np.maximum(t, i * ARR) + cc          # done at t
        back = np.maximum(back, np.minimum(t / ARR, w) - i - 1)
    return bits, cyc, back

def report(name, x, one):
    bits, cyc, back = code_lines(x, one)
    b = (bits + 7) // 8
    usb = (b.mean() + HDR) * 14400 + 49 * 25 * HDR
    usb = (usb * 512 / 500 + 3200 * 64) / 1e6    # + the audio packets
    print(f'{name}: {len(b)} lines, {1440 / b.mean():.2f}x (mean {b.mean():.0f} B, p99 {np.percentile(b, 99):.0f}, '
          f'max {b.max()} B), USB {usb:.1f} MB/s; cycles per line mean {cyc.mean():.0f} max {cyc.max()} of 3072; '
          f'backlog max {back.max():.0f} of 512')
    return b

def main():
    a = sys.argv[1:]
    def opt(n, d): return int(a[a.index(n) + 1]) if n in a else d
    one = '--one-state' in a
    if '--noise' in a:
        r = np.random.default_rng(1)
        report('uniform noise 0-255', r.integers(0, 256, (2000, 1440), np.uint8), one)
        for sg in (10, 20, 30, 40, 60):
            report(f'Gaussian noise, sigma {sg}', np.clip(np.rint(r.normal(128, sg, (2000, 1440))), 1, 254).astype(np.uint8), one)
        sp = np.full((2000, 1440), 128, np.uint8)
        m = r.random(sp.shape) < 0.05; sp[m] = r.integers(1, 255, m.sum())
        report('flat with 5 % impulses', sp, one)
        return
    ev, fr = opt('--every', 13), opt('--from', 0)
    p = subprocess.run(['ffmpeg', '-v', 'error', '-i', a[0], '-vf', f'select=gte(n\\,{fr})*not(mod(n\\,{ev}))',
                        '-fps_mode', 'passthrough', '-f', 'rawvideo', '-pix_fmt', 'uyvy422', '-'], stdout=subprocess.PIPE, check=True)
    x = np.frombuffer(p.stdout, np.uint8).reshape(-1, 1440)
    b = report(a[0].replace('\\', '/').split('/')[-2], x, one)
    f = 1440 / b.reshape(-1, len(b) // (len(p.stdout) // (1440 * 576)))[:].mean(axis=1)
    print(f'  frames {len(f)}: lowest {f.min():.2f}x')

main()
