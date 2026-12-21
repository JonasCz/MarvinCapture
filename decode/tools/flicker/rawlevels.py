"""Line levels straight from an araw PAL capture, one byte per sample (864 samples a line, line-locked:
BASE.pal.cvbs.u8 or the luma BASE.pal.y.u8 of MarvinCaptureCLI --write-raw-samples, or a composite cap.u8),
per field type and field line: the ground truth to hold a decoder's brightness against.

  python rawlevels.py BASE.pal.cvbs.u8 [--secs 20] [--white 150:260]

Per field line (from the first broad pulse) and for each of the two field types (312 / 313 lines
to the next vertical sync): the 0H position, sync tip, the blanking (back porch after the burst),
a white area of the picture (samples after 0H; the QR DVD's left margin by default), and the
sync amplitude the decoder's level filter (alpha 0.02 a line) would hold there.
What to look for: blanking that falls over the first ~100 lines of a field (DC tilt after the
vertical interval: a slow clamp lags it), tips / white that differ between the field types (a gain
from a fast sync average then differs per field).
Also prints the average line around 0H (where the burst ends and the picture starts: a clamp
window must sit between them).
"""
import argparse
import numpy as np

L = 864


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("file")
    ap.add_argument("--secs", type=float, default=20)
    ap.add_argument("--white", default="150:260", help="white samples after 0H, a:b")
    a = ap.parse_args()
    wa, wb = (int(v) for v in a.white.split(":"))
    n = int(a.secs * 15625)
    raw = np.fromfile(a.file, np.uint8, count=n * L)
    n = len(raw) // L
    raw = raw[: n * L].reshape(n, L)
    med = np.median(raw[: min(n, 20000)].astype(np.float32), axis=0)
    # the sync's middle (the average line's minimum), its tip and the back porch after it
    c = int(np.argmin(np.convolve(med, np.ones(31) / 31, mode="same")))
    tipl, blkl = med[c - 10:c + 10].mean(), np.median(med[c + 50:c + 70])
    sl = (tipl + blkl) / 2
    # 0H: the first sample below the slice before the sync's middle, per line
    lo = max(c - 80, 0)
    seg = raw[:, lo:lo + 120] < sl
    edge = np.where(seg.any(1), seg.argmax(1) + lo, -1)
    # vertical syncs: lines low over most of either half line (lines rolled to start at 0H)
    r = np.roll(raw, -lo, axis=1)
    broad = (r[:, 100:390].mean(1) < sl) | (r[:, 532:822].mean(1) < sl)
    del r
    idx = np.where(broad)[0]
    st = idx[np.r_[True, np.diff(idx) > 20]]
    sp = np.diff(st)
    print(f"tip {tipl:.1f} blank {blkl:.1f} slice {sl:.1f}, 0H near sample {lo}..{lo + 120}, {len(st)} vertical syncs "
          f"(spacing {dict(zip(*np.unique(sp, return_counts=True)))})")

    tip = np.full(n, np.nan)
    blank = np.full(n, np.nan)
    white = np.full(n, np.nan)
    for i in range(n):
        e = edge[i]
        if e < 0 or e + max(wb, 130) > L:
            continue
        if raw[i, e + 40] < sl and raw[i, e + 75] > sl:
            tip[i] = raw[i, e + 12:e + 50].mean(dtype=np.float32)
            blank[i] = raw[i, e + 107:e + 119].mean(dtype=np.float32)
            white[i] = raw[i, e + wa:e + wb].mean(dtype=np.float32)
    T, B = np.nanmedian(tip), np.nanmedian(blank)
    g = np.zeros(n)
    for i in range(n):
        if not np.isnan(tip[i]) and blank[i] - tip[i] > 12:
            T += 0.02 * (tip[i] - T)
            B += 0.02 * (blank[i] - B)
        g[i] = B - T

    for typ in (312, 313):
        ss = np.array([st[k] for k in range(1, len(st) - 1) if sp[k] == typ])
        print(f"fields of {typ} lines: {len(ss)}")
        for off in (15, 20, 23, 30, 40, 60, 80, 100, 130, 160, 200, 250, 300):
            li = ss + off
            li = li[li < n]
            print(f"  line {off:3d}: 0H {np.mean(edge[li]):6.1f}  tip {np.nanmean(tip[li]):6.2f}  "
                  f"blank {np.nanmean(blank[li]):6.2f}  white {np.nanmean(white[li]):6.2f}  "
                  f"white-blank {np.nanmean(white[li] - blank[li]):6.2f}  IIR sync {g[li].mean():6.3f}")

    # the average line around 0H
    acc = np.zeros(260)
    cnt = 0
    for i in range(0, n, 7):
        e = edge[i]
        if e >= 20 and e + 240 <= L and not np.isnan(tip[i]):
            acc += raw[i, e - 20:e + 240].astype(np.float32)
            cnt += 1
    if cnt:
        acc /= cnt
        print("average line from 0H-20: " + " ".join(f"{k - 20}:{acc[k]:.0f}" for k in range(0, 260, 4)))


if __name__ == "__main__":
    main()
