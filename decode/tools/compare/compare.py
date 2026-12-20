"""Objective comparison of decoded captures against the source (decode/ycdecode/README.md "Comparison").

  python compare.py SRC.yuv TEST.y4m|TEST.avi|TEST.uyvy [--name N] [--png DIR] [--json OUT] [--height 480]

SRC.yuv: the yuv422p frames gen_patterns.py / the source clip holds (720 x 576), every frame with
its index stamped in rows 4-19. TEST: a decoded capture of the same clip (ycdec's y4m, an acap AVI
or raw UYVY frames). Each test frame is matched to its source frame by the stamp, after a global
shift (found by phase correlation on a pattern frame, sub-pixel horizontally). Levels: a global
affine luma fit (gain, offset) and a complex chroma gain (saturation, hue) on the colour bars;
the "fit" metrics use them, so they measure artefacts, not level errors (which are reported).

Segments (source frame index): bars 0-49, burst 50-99, zone 100-149, edges 150-199, real 200-.
"""
import argparse
import json
import os
import subprocess
import sys

import cv2
import numpy as np

W, H = 720, 576
FS = W * H * 2
SEGS = {"bars": (0, 50), "burst": (50, 100), "zone": (100, 150), "edges": (150, 200), "real": (200, 10**9)}
CROP = (slice(26, 570), slice(24, 696))  # rows, cols compared (stamp rows and edges left out)
FSC_C = 4.43361875 / 13.5  # cycles a sample


def read_src(path):
    d = np.memmap(path, np.uint8, "r")
    n = len(d) // FS
    return d[: n * FS].reshape(n, FS)


def split422p(f):
    y = f[: W * H].reshape(H, W).astype(np.float32)
    cb = f[W * H: W * H + W * H // 2].reshape(H, W // 2).astype(np.float32)
    cr = f[W * H + W * H // 2:].reshape(H, W // 2).astype(np.float32)
    return y, cb, cr


def frames_of(path):
    """Yield (y, cb, cr) float planes (4:2:2) of a test file."""
    if path.endswith(".y4m"):
        with open(path, "rb") as fh:
            hdr = fh.readline()
            assert hdr.startswith(b"YUV4MPEG2"), hdr
            while True:
                tag = fh.readline()
                if not tag:
                    return
                buf = fh.read(FS)
                if len(buf) < FS:
                    return
                yield split422p(np.frombuffer(buf, np.uint8))
    elif path.endswith(".uyvy") or path.endswith(".yuv"):
        d = np.memmap(path, np.uint8, "r")
        for k in range(len(d) // FS):
            f = d[k * FS:(k + 1) * FS].reshape(H, W // 2, 4)
            yield (f[:, :, [1, 3]].reshape(H, W).astype(np.float32), f[:, :, 0].astype(np.float32),
                   f[:, :, 2].astype(np.float32))
    else:
        p = subprocess.Popen(["ffmpeg", "-v", "error", "-i", path, "-f", "rawvideo", "-pix_fmt", "yuv422p", "-"],
                             stdout=subprocess.PIPE)
        while True:
            buf = p.stdout.read(FS)
            if len(buf) < FS:
                break
            yield split422p(np.frombuffer(buf, np.uint8))
        p.wait()


def shift_plane(a, dx, dy):
    """Shift a plane by (dx, dy) (output(x) = input(x + dx)), sub-pixel in x, edges replicated."""
    m = np.float32([[1, 0, dx], [0, 1, dy]])
    return cv2.warpAffine(a, m, (a.shape[1], a.shape[0]), flags=cv2.INTER_CUBIC | cv2.WARP_INVERSE_MAP,
                          borderMode=cv2.BORDER_REPLICATE)


def find_shift(ty, sy):
    """(dx, dy) that maps the test luma onto the source: test(x + dx, y + dy) ~ source(x, y)."""
    win = cv2.createHanningWindow((W, H), cv2.CV_32F)
    a = sy[:, :].astype(np.float32)
    b = ty[:, :].astype(np.float32)
    a[:24] = a[24:48].mean()
    b[:24] = b[24:48].mean()
    (dx, dy), resp = cv2.phaseCorrelate(a, b, win)
    return dx, dy, resp


def read_stamp(y):
    v = []
    for bit in range(16):
        x = 72 + bit * 36
        v.append(y[8:16, x + 8:x + 28].mean())
    v = np.array(v)
    lo, hi = v.min(), v.max()
    if hi - lo < 60:
        return None
    thr = (lo + hi) / 2
    # every block clearly one side
    if np.min(np.abs(v - thr)) < (hi - lo) * 0.25:
        return None
    return int(sum((1 << (15 - i)) for i, b in enumerate(v > thr) if b))


def ssim(a, b):
    c1, c2 = (0.01 * 255) ** 2, (0.03 * 255) ** 2
    a = a.astype(np.float64)
    b = b.astype(np.float64)
    k = (11, 11)
    mu_a = cv2.GaussianBlur(a, k, 1.5)
    mu_b = cv2.GaussianBlur(b, k, 1.5)
    saa = cv2.GaussianBlur(a * a, k, 1.5) - mu_a ** 2
    sbb = cv2.GaussianBlur(b * b, k, 1.5) - mu_b ** 2
    sab = cv2.GaussianBlur(a * b, k, 1.5) - mu_a * mu_b
    m = ((2 * mu_a * mu_b + c1) * (2 * sab + c2)) / ((mu_a ** 2 + mu_b ** 2 + c1) * (saa + sbb + c2))
    return float(m[5:-5, 5:-5].mean())


def psnr(mse):
    return float(10 * np.log10(255 ** 2 / max(mse, 1e-9)))


def bandpass_rows(a, f0, f1, taps=31):
    n = np.arange(taps) - taps // 2
    h = (2 * f1 * np.sinc(2 * f1 * n) - 2 * f0 * np.sinc(2 * f0 * n)) * np.hamming(taps)
    return cv2.filter2D(a.astype(np.float32), -1, h[None, :].astype(np.float32), borderType=cv2.BORDER_REFLECT)


class Acc:
    def __init__(self):
        self.d = {}

    def add(self, seg, key, v, w=1.0):
        s = self.d.setdefault(seg, {}).setdefault(key, [0.0, 0.0])
        s[0] += v * w
        s[1] += w

    def mean(self, seg, key):
        s = self.d.get(seg, {}).get(key)
        return s[0] / s[1] if s and s[1] else float("nan")


def bars_geometry():
    """Interior columns of the 8 bars (source)."""
    return [(i * W // 8 + 12, (i + 1) * W // 8 - 12) for i in range(8)]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("test")
    ap.add_argument("--name", default=None)
    ap.add_argument("--png", default=None)
    ap.add_argument("--json", default=None)
    ap.add_argument("--max", type=int, default=100000)
    ap.add_argument("--shift", default=None, help="dx,dy instead of searching")
    ap.add_argument("--height", type=int, default=576, help="480: NTSC frames (encode_pal.py --standard ntsc)")
    a = ap.parse_args()
    global H, FS, CROP
    H = a.height
    FS = W * H * 2
    CROP = (slice(26, H - 6), slice(24, 696))
    name = a.name or os.path.basename(a.test)
    src = read_src(a.src)
    nsrc = len(src)

    # load the test frames (as many as asked)
    tests = []
    for k, f in enumerate(frames_of(a.test)):
        if k >= a.max:
            break
        tests.append(tuple(np.asarray(x, np.uint8) for x in f))
    if not tests:
        sys.exit("no test frames")

    # global shift from the 'edges' pattern: pick the test frame with the best response against src 175
    sy175 = split422p(src[175])[0]
    if a.shift:
        dx, dy = map(float, a.shift.split(","))
    else:
        best = (0, 0, -1)
        for k in range(0, len(tests), 5):
            r = find_shift(tests[k][0].astype(np.float32), sy175)
            if r[2] > best[2]:
                best = r
        dx, dy, resp = best
        dy = round(dy)
    # stamps
    pairs = []
    for k, (ty, tcb, tcr) in enumerate(tests):
        ys = shift_plane(ty.astype(np.float32), dx, dy)
        idx = read_stamp(ys)
        if idx is None or idx >= nsrc:
            continue
        pairs.append((k, idx))
    if not pairs:
        sys.exit("no stamps read")

    def aligned(k):
        ty, tcb, tcr = (x.astype(np.float32) for x in tests[k])
        return shift_plane(ty, dx, dy), shift_plane(tcb, dx / 2, dy), shift_plane(tcr, dx / 2, dy)

    # level fits on the bars (frames 5..45)
    bar_cols = bars_geometry()
    ys_l, yt_l, cs_l, ct_l = [], [], [], []
    for k, idx in pairs:
        if 5 <= idx < 45:
            ty, tcb, tcr = aligned(k)
            sy, scb, scr = split422p(src[idx])
            for (c0, c1) in bar_cols:
                r = slice(60, H - 36)
                ys_l.append(sy[r, c0:c1].mean())
                yt_l.append(ty[r, c0:c1].mean())
                cs_l.append(complex(scb[r, c0 // 2:c1 // 2].mean() - 128, scr[r, c0 // 2:c1 // 2].mean() - 128))
                ct_l.append(complex(tcb[r, c0 // 2:c1 // 2].mean() - 128, tcr[r, c0 // 2:c1 // 2].mean() - 128))
    if ys_l:
        ga, gb = np.polyfit(ys_l, yt_l, 1)
        cs_v, ct_v = np.array(cs_l), np.array(ct_l)
        cg = np.vdot(cs_v, ct_v) / np.vdot(cs_v, cs_v)
        bar_err = float(np.sqrt(np.mean(np.abs(ct_v - cs_v) ** 2)))
    else:
        ga, gb, cg, bar_err = 1.0, 0.0, 1.0 + 0j, float("nan")

    acc = Acc()
    rows, cols = CROP
    png_done = set()
    mb_ratio = {}
    for k, idx in pairs:
        seg = next(s for s, (lo, hi) in SEGS.items() if lo <= idx < hi)
        ty, tcb, tcr = aligned(k)
        sy, scb, scr = split422p(src[idx])
        # raw
        ey = ty[rows, cols] - sy[rows, cols]
        acc.add(seg, "mse_y_raw", float((ey ** 2).mean()))
        # fitted
        fy = (ty - gb) / ga
        z = ((tcb - 128) + 1j * (tcr - 128)) / cg
        fcb, fcr = z.real + 128, z.imag + 128
        ey = fy[rows, cols] - sy[rows, cols]
        cr2 = slice(cols.start // 2, cols.stop // 2)
        ec = np.concatenate([(fcb[rows, cr2] - scb[rows, cr2]).ravel(), (fcr[rows, cr2] - scr[rows, cr2]).ravel()])
        acc.add(seg, "mse_y", float((ey ** 2).mean()))
        acc.add(seg, "mse_c", float((ec ** 2).mean()))
        if idx % 5 == 2:
            acc.add(seg, "ssim_y", ssim(fy[rows, cols], sy[rows, cols]))
        # cross-colour: chroma where the source has none (burst, zone)
        if seg in ("burst", "zone"):
            acc.add(seg, "xcol", float(np.sqrt(((tcb[rows, cr2] - 128) ** 2 + (tcr[rows, cr2] - 128) ** 2).mean())))
        # cross-luma / dot crawl: the luma error near fsc (3.9-4.9 MHz) where the source has chroma
        if seg in ("bars", "edges", "real"):
            bp = bandpass_rows(ey, FSC_C - 0.037, FSC_C + 0.037)
            scu = np.repeat(np.abs(scb[rows, cr2] - 128) + np.abs(scr[rows, cr2] - 128), 2, axis=1)
            src_hf = np.abs(bandpass_rows(sy[rows, cols], FSC_C - 0.06, FSC_C + 0.06))
            m = (scu > 20) & (cv2.blur(src_hf, (9, 3)) < 3)
            if m.sum() > 1000:
                acc.add(seg, "xlum", float(np.sqrt((bp[m] ** 2).mean())))
        # bars: overshoot at luma steps, chroma transition width
        if seg == "bars" and 5 <= idx < 45:
            prof = fy[60:H - 36].mean(axis=0)
            sprof = sy[60:H - 36].mean(axis=0)
            osh = []
            for i in range(1, 8):
                e = i * W // 8
                lo_l, hi_l = sprof[e - 20:e - 8].mean(), sprof[e + 8:e + 20].mean()
                step = hi_l - lo_l
                if abs(step) < 10:
                    continue
                seg_t = prof[e - 14:e + 14]
                tl, tr = prof[e - 20:e - 8].mean(), prof[e + 8:e + 20].mean()
                over = max(seg_t.max() - max(tl, tr), min(tl, tr) - seg_t.min())
                osh.append(over / abs(tr - tl) * 100)
            if osh:
                acc.add(seg, "overshoot_pct", float(np.mean(osh)))
            # Cr profile red (bar 5) -> blue (bar 6): 10-90 % width in luma pixels
            for plane, sp in ((fcr, scr), (fcb, scb)):
                cp = plane[60:H - 36].mean(axis=0)
                e = 6 * W // 16  # chroma sample of the 5/6 boundary
                a0, a1 = cp[e - 12:e - 5].mean(), cp[e + 5:e + 12].mean()
                if abs(a1 - a0) > 20:
                    seg_c = (cp[e - 12:e + 12] - a0) / (a1 - a0)
                    i10 = np.argmax(seg_c > 0.1)
                    i90 = np.argmax(seg_c > 0.9)
                    acc.add(seg, "c_rise_px", float(2 * (i90 - i10)))
        # multiburst response (source frame 50-99, rows 30-190)
        if seg == "burst":
            freqs = [0.5, 1, 2, 3, 4, 4.8]
            pw = (W - 60) // 6
            for i, fq in enumerate(freqs):
                c0 = 30 + i * pw + 6 + 8
                c1 = c0 + pw - 12 - 16
                ta = fy[30:190, c0:c1].std()
                sa = sy[30:190, c0:c1].std()
                mb_ratio.setdefault(fq, []).append(ta / max(sa, 1e-6))
        # side-by-side crops
        if a.png and seg not in png_done and idx in (25, 75, 125, 175, 260, 330, 400, 470):
            png_done.add(seg + str(idx))
            os.makedirs(a.png, exist_ok=True)

            def bgr(y, cb, cr):
                cbf = cv2.resize(cb, (W, H), interpolation=cv2.INTER_LINEAR)
                crf = cv2.resize(cr, (W, H), interpolation=cv2.INTER_LINEAR)
                ycc = np.dstack([y, crf, cbf]).clip(0, 255).astype(np.uint8)
                return cv2.cvtColor(ycc, cv2.COLOR_YCrCb2BGR)
            tb = bgr(ty, tcb, tcr)
            cv2.imwrite(os.path.join(a.png, f"{name}_{idx:03d}.png"), tb)
    out = {"name": name, "frames": len(tests), "matched": len(pairs), "shift": [round(dx, 2), dy],
           "luma_gain": round(float(ga), 4), "luma_offset": round(float(gb), 2),
           "sat": round(float(abs(cg)), 4), "hue_deg": round(float(np.degrees(np.angle(cg))), 2),
           "bars_chroma_err": round(bar_err, 2), "seg": {}}
    for seg in SEGS:
        if seg not in acc.d:
            continue
        r = {}
        r["psnr_y_raw"] = round(psnr(acc.mean(seg, "mse_y_raw")), 2)
        r["psnr_y"] = round(psnr(acc.mean(seg, "mse_y")), 2)
        r["psnr_c"] = round(psnr(acc.mean(seg, "mse_c")), 2)
        r["ssim_y"] = round(acc.mean(seg, "ssim_y"), 4)
        for key in ("xcol", "xlum", "overshoot_pct", "c_rise_px"):
            v = acc.mean(seg, key)
            if not np.isnan(v):
                r[key] = round(v, 2)
        out["seg"][seg] = r
    if mb_ratio:
        out["multiburst_db"] = {str(f): round(float(20 * np.log10(np.mean(v))), 2) for f, v in mb_ratio.items()}
    print(json.dumps(out))
    if a.json:
        with open(a.json, "a") as fh:
            fh.write(json.dumps(out) + "\n")


if __name__ == "__main__":
    main()
