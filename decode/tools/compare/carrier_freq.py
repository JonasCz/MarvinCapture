#!/usr/bin/env python3
"""The colour carrier's frequency in a raw composite capture (araw .u8, one byte a sample, 13.5 MHz),
measured from the picture's chroma: band-pass 3.6-5.2 MHz, analytic signal (Hilbert), the unwrapped
phase's slope smoothed over 32 samples, its median over each line's coloured samples. No fH/2 alias
(unlike the bursts): what the decoder's FLL should follow. Colour bars or other saturated flat
colour give a clean reading; grey gives none.

  carrier_freq.py CAPTURE.u8 START_S END_S [EVERY_N_LINES]   ->  time  cycles-a-sample  samples-used
"""
import sys

import numpy as np
from scipy.signal import firwin, hilbert

FS = 13.5e6
N = 864


def main():
    path, t0, t1 = sys.argv[1], float(sys.argv[2]), float(sys.argv[3])
    every = int(sys.argv[4]) if len(sys.argv) > 4 else 10
    d = np.memmap(path, np.uint8, "r")
    x = d[int(t0 * FS):int(t1 * FS)].astype(float)
    c = np.convolve(x, firwin(63, [3.6e6, 5.2e6], pass_zero=False, fs=FS), "same")
    a = hilbert(c)
    fi = np.diff(np.unwrap(np.angle(a))) / (2 * np.pi)
    amp = np.abs(a)[1:]
    sm = np.convolve(fi, np.ones(32) / 32, "same")
    for k in range(0, len(fi) // N, every):
        s, m = sm[k * N:(k + 1) * N], amp[k * N:(k + 1) * N]
        sel = m > 10
        if sel.sum() > 200:
            print(f"{t0 + k * N / FS:.5f} {np.median(s[sel]):.6f} {sel.sum()}")


if __name__ == "__main__":
    main()
