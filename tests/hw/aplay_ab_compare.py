#!/usr/bin/env python3
"""Compares two analog captures (fw-acap-capture --yuv: UYVY 720 x H frames) of the same generated
playout (MarvinFpgaTool fw-aplay-out --fill lines: the picture repeats every 120 frames), one with the
video lines sent uncoded (A, --raw-video) and one coded (B, the line coding of aplay-image.md 3.5).

For each frame of B (after SKIP) the closest frame of A (mean absolute difference over the active
picture) is found; the same for each frame of A against the other frames of A that are >= 60 frames
away (the same picture one period later: the analog noise floor of the chain). A decoding fault
(wrong prediction, desync of the reference line) would give whole lines of garbage: B's distances far
above the floor. Pass: B's median and 99th percentile within FACTOR of A's own, and no B frame above
MAXMAD.

Usage: aplay_ab_compare.py A.yuv B.yuv [--ntsc] [--skip N] [--factor F] [--maxmad M]
"""
import sys

import numpy as np


def frames(path, h, skip):
    n = 720 * 2 * h
    raw = np.fromfile(path, dtype=np.uint8)
    k = raw.size // n
    f = raw[: k * n].reshape(k, h, 1440)
    # active picture without the outer rows / columns (blanking edges, the capture's first lines)
    return f[skip:, 8: h - 8, 16: 1440 - 16].astype(np.int16)


def best(a, b, exclude_near=None):
    out = []
    # coarse: every 8th row, 4th byte for the search, full frame for the winner
    ac = a[:, ::8, ::4]
    for i in range(b.shape[0]):
        d = np.abs(ac - b[i, ::8, ::4]).mean(axis=(1, 2))
        if exclude_near is not None:
            lo, hi = max(0, i - exclude_near), min(a.shape[0], i + exclude_near + 1)
            d[lo:hi] = np.inf
        j = int(np.argmin(d))
        if not np.isfinite(d[j]):
            continue
        out.append(float(np.abs(a[j] - b[i]).mean()))
    return np.array(out)


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    pa, pb = args[0], args[1]
    h = 480 if "--ntsc" in args else 576
    opt = lambda k, d: float(args[args.index(k) + 1]) if k in args else d
    skip = int(opt("--skip", 25))
    factor = opt("--factor", 1.5)
    maxmad = opt("--maxmad", 8.0)
    a, b = frames(pa, h, skip), frames(pb, h, skip)
    if a.shape[0] < 130 or b.shape[0] < 10:
        print("FAIL: too few frames (A %d, B %d; A needs > 120 for its floor)" % (a.shape[0], b.shape[0]))
        return 1
    floor = best(a, a, exclude_near=59)
    ab = best(a, b)
    fm, f99 = np.median(floor), np.percentile(floor, 99)
    bm, b99, bmax = np.median(ab), np.percentile(ab, 99), ab.max()
    print("A %s: %d frames; B %s: %d frames" % (pa, a.shape[0], pb, b.shape[0]))
    print("noise floor A vs A (one period apart): median %.3f, p99 %.3f, max %.3f (n %d)" % (fm, f99, floor.max(), floor.size))
    print("B vs A (closest frame):                median %.3f, p99 %.3f, max %.3f (n %d)" % (bm, b99, bmax, ab.size))
    ok = bm <= factor * fm + 0.25 and b99 <= factor * f99 + 0.25 and bmax <= maxmad
    print("RESULT %s" % ("OK" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
