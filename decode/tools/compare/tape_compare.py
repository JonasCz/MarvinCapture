#!/usr/bin/env python3
"""Decoded tape captures against the digital original, aligned by the frame numbers in the
picture: the QR-code test clip (each frame shows its number as a QR code and in digits).

  tape_compare.py ORIGINAL.mkv --test araw=araw.y4m --test acap=acap.avi [--every 25] [--png DIR]

Every test file is read whole (y4m from ycdec, or anything ffmpeg reads); every --every-th frame
is looked at: its QR code gives the original's frame (out_PAL_25_WAV.mkv has 30 s of numbered
colour bars, then QR codes counting from 0: the offset is read off the original's own QR code at
80 s, as ffmpeg seeks), frames without one (the bars) take the offset of the nearest frames that
had one. The original's frame is scaled and moved onto the test frame's geometry (one for the
file: a line fitted to the local horizontal shifts of 64-pixel strips of the QR frames), luma levels fitted
(gain, offset), and compared inside the picture (overscan and the head-switching lines left out):
PSNR and SSIM of the luma, PSNR of the chroma (raw, and with a fitted gain each), and the chroma's
hue and saturation against the original's where it has colour. One JSON line per test file, PNG
crops side by side with --png.

A tape copy is soft and noisy whatever decodes it: the numbers compare decoders on the same tape,
they say little about the decoder alone.
"""
import argparse
import json
import os
import subprocess
import sys

import cv2
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from compare import W, H, FS, frames_of, ssim, psnr  # noqa: E402

# inside the picture: overscan and a VCR's head switching (the last field lines) left out
X0, X1, Y0, Y1 = 24, W - 24, 16, H - 24

QR = cv2.QRCodeDetector()


def qr_number(y):
    img = np.clip(y, 0, 255).astype(np.uint8)
    for im in (img, cv2.resize(img, (W // 2, H // 2))):
        try:
            txt, pts, _ = QR.detectAndDecode(im)
        except cv2.error:
            txt = ""
        digits = "".join(c for c in txt if c.isdigit())
        if digits:
            return int(digits)
    return None


def warp(a, sx, dx, dy):
    """The plane scaled by sx about its centre, then moved by (dx, dy)."""
    w = a.shape[1]
    m = np.float32([[sx, 0, (1 - sx) * w / 2 + dx], [0, 1, dy]])
    return cv2.warpAffine(a, m, (w, a.shape[0]), flags=cv2.INTER_CUBIC, borderMode=cv2.BORDER_REPLICATE)


def original_frame(path, n):
    out = subprocess.run(["ffmpeg", "-v", "error", "-ss", "%.3f" % (n / 25.0), "-i", path, "-frames:v", "1",
                          "-f", "rawvideo", "-pix_fmt", "yuv422p", "-"], capture_output=True).stdout
    if len(out) < FS:
        return None
    f = np.frombuffer(out[:FS], np.uint8)
    y = f[: W * H].reshape(H, W).astype(np.float32)
    cb = f[W * H: W * H + W * H // 2].reshape(H, W // 2).astype(np.float32)
    cr = f[W * H + W * H // 2:].reshape(H, W // 2).astype(np.float32)
    return y, cb, cr


def qr_numbers(path):
    """The QR number of every frame (None: none read)."""
    return [qr_number(f[0]) for f in frames_of(path)]


def assign(nums):
    """The original's frame number for each frame (None: unknown)."""
    known = [(i, n - i) for i, n in enumerate(nums) if n is not None]
    res = []
    for i, n in enumerate(nums):
        if n is not None:
            res.append(n)
            continue
        if not known:
            res.append(None)
            continue
        # the offset of the nearest numbered frame after it (bars before a clip), else before
        after = [o for j, o in known if j > i]
        before = [o for j, o in known if j < i]
        o = after[0] if after else before[-1]
        res.append(i + o)
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("original")
    ap.add_argument("--test", action="append", required=True, help="name=path")
    ap.add_argument("--every", type=int, default=25)
    ap.add_argument("--png")
    a = ap.parse_args()
    tests = [t.split("=", 1) for t in a.test]
    o = original_frame(a.original, 2000)
    q = qr_number(o[0]) if o is not None else None
    if q is None:
        sys.exit("no QR code in the original at 80 s")
    qr_offset = 2000 - q
    cache = {}
    results = {}
    for name, path in tests:
        qs = [None if q is None else q + qr_offset for q in qr_numbers(path)]
        nums = assign(qs)
        # (between the first and the last code read: a capture's start or end with the tape
        # stopped or winding is not the decoder's)
        got = [i for i, q in enumerate(qs) if q is not None]
        in_qr = [i for i in range(got[0], got[-1] + 1) if nums[i] >= qr_offset] if got else []
        read = sum(1 for i in in_qr if qs[i] is not None) / max(len(in_qr), 1)
        # every every-th frame of the original's (the same ones in every file)
        pairs = []
        for i, f in enumerate(frames_of(path)):
            n = nums[i]
            if n is None or n % a.every:
                continue
            if n not in cache:
                cache[n] = original_frame(a.original, n)
            if cache[n] is not None:
                pairs.append((i, n, qs[i] is not None, f, cache[n]))
        if not pairs:
            print(json.dumps({"name": name, "error": "no frame numbers read"}))
            continue
        # one geometry for the file (a tape copy's picture can be wider or narrower): the local
        # horizontal shift of strips 64 pixels wide over the QR frames (sharp edges), fitted with a
        # line (offset + scale about the centre). (A phase correlation of the whole frame per trial
        # scale was fooled by the picture's borders: it found araw 1.6 % narrower where the QR
        # codes' corners and the strips show the same width as acap and the original.)
        win = cv2.createHanningWindow((W, H), cv2.CV_32F)
        qf = [(f, o) for _, _, q, f, o in pairs if q][:12]
        xs, ds = [], []
        for f, o in qf:
            for x0 in range(X0, X1 - 64, 32):
                sa = o[0][Y0:Y1, x0:x0 + 64].astype(np.float32)
                sb = f[0][Y0:Y1, x0:x0 + 64].astype(np.float32)
                if sa.std() < 10:
                    continue
                (ddx, _), r = cv2.phaseCorrelate(sa, sb)
                if r > 0.2:
                    xs.append(x0 + 32 - W / 2), ds.append(ddx)
        sx, dx = 1.0, 0.0
        if len(xs) >= 8:
            xs, ds = np.array(xs), np.array(ds)
            keep = np.ones(len(xs), bool)
            for _ in range(3):
                k, c = np.polyfit(xs[keep], ds[keep], 1)
                res = np.abs(ds - (k * xs + c))
                keep = res < max(3 * np.median(res[keep]), 0.5)
            sx, dx = 1.0 + float(k), float(c)
        dys = [cv2.phaseCorrelate(warp(o[0], sx, dx, 0), f[0].copy(), win)[0][1] for f, o in qf]
        dy = float(np.median(dys)) if dys else 0.0
        acc = {"qr": [], "bars": []}
        for i, n, q, f, o in pairs:
            ty, tcb, tcr = f
            oy = warp(o[0], sx, dx, dy)
            ocb = warp(o[1], sx, dx / 2, dy)
            ocr = warp(o[2], sx, dx / 2, dy)
            sl = (slice(Y0, Y1), slice(X0, X1))
            slc = (slice(Y0, Y1), slice(X0 // 2, X1 // 2))
            t, s = ty[sl].ravel(), oy[sl].ravel()
            if np.corrcoef(t, s)[0, 1] < 0.6:
                continue  # not the original's picture (a blue screen, before the tape's start)
            g, b = np.polyfit(s, t, 1)
            fit = (ty[sl] - b) / g
            e_raw = float(np.mean((ty[sl] - oy[sl]) ** 2))
            e_fit = float(np.mean((fit - oy[sl]) ** 2))
            ss = ssim(np.clip(fit, 0, 255), oy[sl])
            tc = (tcb[slc] - 128) + 1j * (tcr[slc] - 128)
            oc = (ocb[slc] - 128) + 1j * (ocr[slc] - 128)
            e_c = float(np.mean(np.abs(tc - oc) ** 2) / 2)
            gc = np.vdot(oc.ravel(), tc.ravel()) / max(np.vdot(oc.ravel(), oc.ravel()).real, 1e-9)
            e_cf = float(np.mean(np.abs(tc / gc - oc) ** 2) / 2) if abs(gc) > 1e-3 else e_c
            colour = np.abs(oc) > 20
            r = {"i": i, "n": n, "psnr_y_raw": psnr(e_raw), "psnr_y": psnr(e_fit), "ssim_y": ss,
                 "psnr_c": psnr(e_c), "psnr_c_fit": psnr(e_cf), "luma_gain": float(g), "luma_offset": float(b)}
            if colour.mean() > 0.05:
                rel = tc[colour] / oc[colour]
                rel = rel[np.abs(rel) > 1e-3]
                r["hue_err_deg"] = float(np.degrees(np.angle(np.mean(rel / np.abs(rel)))))
                r["hue_spread_deg"] = float(np.degrees(np.std(np.angle(rel))))
                r["sat"] = float(np.median(np.abs(tc[colour]) / np.abs(oc[colour])))
            acc["qr" if n >= qr_offset else "bars"].append(r)
            if a.png and len(acc["qr"]) + len(acc["bars"]) <= 12:
                os.makedirs(a.png, exist_ok=True)
                to_bgr = lambda y, cb, cr: cv2.cvtColor(np.dstack([y, cv2.resize(cr, (W, H)), cv2.resize(cb, (W, H))])
                                                       .clip(0, 255).astype(np.uint8), cv2.COLOR_YCrCb2BGR)
                img = np.hstack([to_bgr(oy, ocb, ocr), to_bgr(ty, tcb, tcr)])
                cv2.imwrite(os.path.join(a.png, "%s_%05d.png" % (name, n)), img)
        results[name] = ({"sx": sx, "dx": dx, "dy": dy, "qr_frames": len(in_qr), "qr_read": round(read, 3)}, acc)
    # each file on its own, and on the original's frames every file has (the fair comparison)
    common = {k: set.intersection(*[{e["n"] for e in acc[k]} for _, acc in results.values()]) for k in ("qr", "bars")}
    for name, (geo, acc) in results.items():
        summ = {"name": name, **geo}
        for k, v in acc.items():
            for tag, vv in ((k, v), (k + "_common", [e for e in v if e["n"] in common[k]])):
                if not vv:
                    continue
                summ[tag] = {"frames": len(vv)}
                for x in [x for x in vv[0] if x not in ("i", "n")] + ["hue_err_deg", "hue_spread_deg", "sat"]:
                    vals = [e[x] for e in vv if x in e]
                    if vals:
                        summ[tag][x] = round(float(np.median(vals)), 3)
        print(json.dumps(summ), flush=True)


if __name__ == "__main__":
    main()
