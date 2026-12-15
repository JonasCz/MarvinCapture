#!/usr/bin/env python3
"""Register the bottom mosaic to the top mosaic ("seen through the board").

Only plated through-holes are reliably visible from both sides (most vias are
tented on one side, and the photos of the two sides look nothing alike), so:

1. A few hand-picked pairs of through-holes (header pins, mounting/fiducial
   holes, an open via) give an initial homography (it includes the mirror).
2. Circles (holes, pin pads, open vias) are detected in both images with a
   Hough transform; circles that land on each other under the current model
   and have a similar radius are paired; refit robustly, repeat.
3. Final model: homography, or a quadratic polynomial if it cross-validates
   clearly better.

Usage: python3 -I align_bottom.py TOP.png BOT.png PAIRS.json OUT.npz [DEBUG.jpg]
PAIRS.json: [[xt, yt, xb, yb], ...]   top image px <-> bottom image px
OUT.npz: kind ('H' or 'P'), H (top px -> bottom px), coef/c/s/deg for 'P',
         matched points, residuals.
"""
import json
import sys
import numpy as np
import cv2


def apply_h(H, p):
    p = np.asarray(p, float)
    q = p @ H[:, :2].T + H[:, 2]
    return q[:, :2] / q[:, 2:3]


def poly_terms(p, c, s, deg):
    x, y = ((np.asarray(p, float) - c) / s).T
    return np.stack([x ** i * y ** j for i in range(deg + 1) for j in range(deg + 1 - i)], -1)


def fit_poly(a, b, c, s, deg):
    A = poly_terms(a, c, s, deg)
    return np.stack([np.linalg.lstsq(A, b[:, k], rcond=None)[0] for k in range(2)], -1)


def eval_poly(coef, p, c, s, deg):
    return poly_terms(p, c, s, deg) @ coef


def circles(path):
    g = cv2.medianBlur(cv2.imread(path, cv2.IMREAD_GRAYSCALE), 5)
    cc = cv2.HoughCircles(g, cv2.HOUGH_GRADIENT, dp=1, minDist=20, param1=80, param2=24,
                          minRadius=6, maxRadius=60)
    return cc[0].astype(float)


def mutual_nn(a, b, radius):
    fa = cv2.flann_Index(b.astype(np.float32), dict(algorithm=1, trees=4))
    ja, da = fa.knnSearch(a.astype(np.float32), 1, params={})
    fb = cv2.flann_Index(a.astype(np.float32), dict(algorithm=1, trees=4))
    ib, _ = fb.knnSearch(b.astype(np.float32), 1, params={})
    ja, da, ib = ja.ravel(), np.sqrt(da.ravel()), ib.ravel()
    i = np.arange(len(a))
    ok = (ib[ja] == i) & (da < radius)
    return i[ok], ja[ok]


def refine_pair_point(gray, p, r=45):
    """Snap a hand-picked point to the centre of the nearest circle."""
    x, y = int(p[0]), int(p[1])
    o = r + 40
    crop = cv2.medianBlur(np.ascontiguousarray(gray[y - o:y + o, x - o:x + o]), 5)
    cc = cv2.HoughCircles(crop, cv2.HOUGH_GRADIENT, dp=1, minDist=5, param1=80, param2=20,
                          minRadius=6, maxRadius=80)
    if cc is None:
        return np.array(p, float), False
    cc = cc[0]
    d = np.hypot(cc[:, 0] - o, cc[:, 1] - o)
    k = np.argmin(d)
    if d[k] > 25:
        return np.array(p, float), False
    return np.array([x - o + cc[k, 0], y - o + cc[k, 1]]), True


def main():
    topf, botf, pairsf, outf = sys.argv[1:5]
    dbg = sys.argv[5] if len(sys.argv) > 5 else None
    pairs = np.array(json.load(open(pairsf)), float)
    gt = cv2.imread(topf, cv2.IMREAD_GRAYSCALE)
    gb = cv2.imread(botf, cv2.IMREAD_GRAYSCALE)
    h, w = gt.shape
    snapped = 0
    for k in range(len(pairs)):
        pa, oa = refine_pair_point(gt, pairs[k, :2])
        pb, ob = refine_pair_point(gb, pairs[k, 2:])
        if oa and ob:
            pairs[k] = np.r_[pa, pb]; snapped += 1
    H, _ = cv2.findHomography(pairs[:, :2], pairs[:, 2:], 0)
    e = np.hypot(*(apply_h(H, pairs[:, :2]) - pairs[:, 2:]).T)
    print("hand pairs: %d (%d snapped to circles), homography rms %.2f px, max %.2f" % (
        len(pairs), snapped, np.sqrt(np.mean(e ** 2)), e.max()))

    ct, cb = circles(topf), circles(botf)
    print("circles: top %d, bottom %d" % (len(ct), len(cb)))
    for radius in (20, 12, 8, 6):
        i, j = mutual_nn(apply_h(H, ct[:, :2]), cb[:, :2], radius)
        ratio = ct[i, 2] / cb[j, 2]
        ok = (ratio > 0.75) & (ratio < 1.33)
        a = np.vstack([ct[i[ok], :2], pairs[:, :2]])
        b = np.vstack([cb[j[ok], :2], pairs[:, 2:]])
        Hn, inl = cv2.findHomography(a, b, cv2.RANSAC, 4.0, maxIters=20000)
        inl = inl.ravel().astype(bool)
        a, b = a[inl], b[inl]
        H = cv2.findHomography(a, b, 0)[0]
        r = np.hypot(*(apply_h(H, a) - b).T)
        print("radius %2d: %d circle pairs, %d inliers, homography rms %.2f px, p95 %.2f, max %.2f" % (
            radius, ok.sum(), len(a), np.sqrt(np.mean(r ** 2)), np.percentile(r, 95), r.max()))

    c = np.array([w / 2, h / 2]); s = max(w, h) / 2
    rng = np.random.default_rng(0)
    fold = rng.integers(0, 5, len(a))
    cvres = {}
    for kind in ("H", 2):
        cv = np.zeros(len(a))
        for f in range(5):
            tr, te = fold != f, fold == f
            if kind == "H":
                Hf = cv2.findHomography(a[tr], b[tr], 0)[0]
                cv[te] = np.hypot(*(apply_h(Hf, a[te]) - b[te]).T)
            else:
                cf = fit_poly(a[tr], b[tr], c, s, kind)
                cv[te] = np.hypot(*(eval_poly(cf, a[te], c, s, kind) - b[te]).T)
        cvres[kind] = cv
        print("cross-validated (5-fold) %s: rms %.2f px, median %.2f, p95 %.2f" % (
            "homography" if kind == "H" else "quadratic", np.sqrt(np.mean(cv ** 2)),
            np.median(cv), np.percentile(cv, 95)))
    use_poly = np.sqrt(np.mean(cvres[2] ** 2)) < 0.85 * np.sqrt(np.mean(cvres["H"] ** 2))
    coef = fit_poly(a, b, c, s, 2)
    if use_poly:
        r = np.hypot(*(eval_poly(coef, a, c, s, 2) - b).T)
        cv = cvres[2]
    else:
        r = np.hypot(*(apply_h(H, a) - b).T)
        cv = cvres["H"]
    print("model: %s; fit rms %.2f px, max %.2f; cross-validated rms %.2f px" % (
        "quadratic" if use_poly else "homography", np.sqrt(np.mean(r ** 2)), r.max(),
        np.sqrt(np.mean(cv ** 2))))
    np.savez(outf, kind="P" if use_poly else "H", H=H, coef=coef, c=c, s=s, deg=2,
             top_pts=a, bot_pts=b, resid=r, cv=cv)
    if dbg:
        img = cv2.imread(topf)
        for (x, y), rr in zip(a, cv):
            col = (0, 255, 0) if rr < 3 else (0, 255, 255) if rr < 6 else (0, 0, 255)
            cv2.circle(img, (int(x), int(y)), 30, col, 8)
        cv2.imwrite(dbg, cv2.resize(img, None, fx=0.2, fy=0.2, interpolation=cv2.INTER_AREA))


if __name__ == "__main__":
    main()
