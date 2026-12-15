#!/usr/bin/env python3
"""Render a stitched PCB side (from stitch.py's .npz) into one image.

Usage: python3 -I render.py MOSAIC.npz OUT.png [--T T.npy | --scale S] [--size W H]
                [--mirror] [--seams SEAMS.png]

Output pixel p_out maps to the mosaic plane by inv(T); without --T the
mosaic plane (reference photo, undistorted) is scaled by S and shifted to the
bounding box of all photos.  Each output pixel takes its colour from the
photos that see it, weighted strongly toward the photo in which the point is
furthest from the image border (sharpest, least distorted), so seams are
narrow feathers rather than wide ghosted blends.
"""
import os
import sys
import numpy as np
import cv2

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pcbcommon import distort_pts, apply_h  # noqa: E402

LOWRES = 8        # low band computed at 1/LOWRES scale
LOW_SIGMA = 40.0  # px: detail/low band split
FEATHER_LOW = 500.0  # px: blend zone of the low band
FEATHER = 6.0    # px: width of the cross-fade at seams (small = crisp, no ghosting)


def main():
    a = sys.argv[1:]
    npz, out = a[0], a[1]
    T = None; scale = 1.0; size = None; seams = None
    i = 2
    while i < len(a):
        if a[i] == "--T":
            T = np.load(a[i + 1]); i += 2
        elif a[i] == "--scale":
            scale = float(a[i + 1]); i += 2
        elif a[i] == "--size":
            size = (int(a[i + 1]), int(a[i + 2])); i += 3
        elif a[i] == "--seams":
            seams = a[i + 1]; i += 2
        else:
            sys.exit("bad arg " + a[i])
    d = np.load(npz)
    Hs, k, c, norm = d["H"], d["k"], d["centre"], float(d["norm"])
    paths = [str(p) for p in d["paths"]]
    h, w = [int(v) for v in d["shape"]]
    if T is None:
        corners = []
        for H in Hs:
            e = np.array([[x, y] for x in np.linspace(0, w - 1, 20) for y in (0, h - 1)] +
                         [[x, y] for y in np.linspace(0, h - 1, 20) for x in (0, w - 1)], float)
            corners.append(apply_h(H, e))  # distortion ignored: bbox only
        corners = np.vstack(corners)
        mn, mx = corners.min(0), corners.max(0)
        T = np.array([[scale, 0, -mn[0] * scale], [0, scale, -mn[1] * scale], [0, 0, 1]])
        if size is None:
            size = tuple(int(v) for v in np.ceil((mx - mn) * scale) + 1)
        np.save(os.path.splitext(out)[0] + "_T.npy", T)
    W, Ht = size

    def make_maps(T, W, Ht):
        """Per photo: source pixel coordinates for every output pixel, and
        each output pixel's distance from that photo's border (in photo px)."""
        Tinv = np.linalg.inv(T)
        xs = np.arange(W, dtype=np.float64)
        maps, bds = [], []
        for H in Hs:
            M = np.linalg.inv(H) @ Tinv          # output -> undistorted photo coords
            mapx = np.empty((Ht, W), np.float32)
            mapy = np.empty((Ht, W), np.float32)
            step = 256
            for y0 in range(0, Ht, step):
                y1 = min(Ht, y0 + step)
                gx, gy = np.meshgrid(xs, np.arange(y0, y1, dtype=np.float64))
                pts = np.stack([gx, gy], -1).reshape(-1, 2)
                u = apply_h(M, pts)
                dd = distort_pts(u, k, c, norm)
                # outside the photo's undistorted domain the polynomial can fold
                # back into the image: mark those points invalid
                far = np.hypot(*((u - c) / norm).T) > 1.02
                dd[far] = -1000
                mapx[y0:y1] = dd[:, 0].reshape(y1 - y0, W)
                mapy[y0:y1] = dd[:, 1].reshape(y1 - y0, W)
            bd = np.minimum(np.minimum(mapx, w - 1 - mapx), np.minimum(mapy, h - 1 - mapy))
            maps.append((mapx, mapy)); bds.append(bd)
        return maps, bds

    # --- low-frequency band (brightness / colour / vignetting), blended over
    # a wide zone so photos with different lighting meet without a tone step
    sm = 1.0 / LOWRES
    Ts = np.diag([sm, sm, 1.0]) @ T
    Ws, Hts = int(np.ceil(W * sm)), int(np.ceil(Ht * sm))
    smaps, sbds = make_maps(Ts, Ws, Hts)
    lows = []
    lacc = np.zeros((Hts, Ws, 3), np.float32)
    lw = np.zeros((Hts, Ws), np.float32)
    for idx, p in enumerate(paths):
        img = cv2.resize(cv2.imread(p, cv2.IMREAD_COLOR), None, fx=sm, fy=sm,
                         interpolation=cv2.INTER_AREA).astype(np.float32)
        mx_, my_ = smaps[idx][0] * sm, smaps[idx][1] * sm
        col = cv2.remap(img, mx_, my_, cv2.INTER_LINEAR, borderMode=cv2.BORDER_CONSTANT)
        m = (sbds[idx] > 2).astype(np.float32)
        sig = LOW_SIGMA * sm
        low = cv2.GaussianBlur(col * m[..., None], (0, 0), sig) / \
            np.maximum(cv2.GaussianBlur(m, (0, 0), sig), 1e-3)[..., None]
        lows.append(low)
        wl = np.clip(sbds[idx] / FEATHER_LOW, 0, 1) ** 2
        lacc += low * wl[..., None]
        lw += wl
    lowblend = lacc / np.maximum(lw, 1e-6)[..., None]
    del smaps, sbds

    # --- detail band: hard seams (no ghosting / blur from blending)
    maps, bds = make_maps(T, W, Ht)
    bdmax = np.maximum.reduce(bds)
    best = np.argmax(np.stack(bds), 0).astype(np.uint8)
    acc = np.zeros((Ht, W, 3), np.float32)
    wsum = np.zeros((Ht, W), np.float32)
    for idx, p in enumerate(paths):
        img = cv2.imread(p, cv2.IMREAD_COLOR)
        bd = bds[idx]
        # the photo in which the point is most interior wins; FEATHER sets the
        # width of the cross-fade where two photos are about equally good
        wt = np.where(bd > 1, np.exp(np.clip((bd - bdmax) / (FEATHER / 4), -30, 0))
                      * np.clip(bd / FEATHER, 0, 1), 0).astype(np.float32)
        col = cv2.remap(img, maps[idx][0], maps[idx][1], cv2.INTER_LANCZOS4,
                        borderMode=cv2.BORDER_CONSTANT).astype(np.float32)
        del img
        col -= cv2.resize(lows[idx], (W, Ht), interpolation=cv2.INTER_LINEAR)
        acc += col * wt[..., None]
        wsum += wt
        del col
        print("rendered", p, flush=True)
    acc /= np.maximum(wsum, 1e-6)[..., None]
    acc += cv2.resize(lowblend, (W, Ht), interpolation=cv2.INTER_LINEAR)
    res = np.where(wsum[..., None] > 0, acc, 0)
    best[bdmax <= 1] = 255
    cv2.imwrite(out, np.clip(res + 0.5, 0, 255).astype(np.uint8))
    if seams:
        cv2.imwrite(seams, np.where(best == 255, 0, (best.astype(np.int16) + 1) * 50).astype(np.uint8))
    print("wrote", out, W, Ht)


if __name__ == "__main__":
    main()
