#!/usr/bin/env python3
"""Stitch several phone photos of one flat PCB side into a mosaic.

Model: every photo sees the same plane.  Each photo i has a homography H_i
from its (lens-undistorted) pixel coordinates to a common plane; all photos
share one radial lens distortion (k1, k2).  Parameters are found with a
bundle adjustment over SIFT matches between all overlapping pairs.

Usage: python3 -I stitch.py OUT.npz IMG1 IMG2 ...   (IMG1 is the reference)
Writes OUT.npz with H (n,3,3), k (2,), centre, norm, image paths, match
residual statistics.  Rendering is done by render.py.
"""
import sys
import itertools
import numpy as np
import cv2
from scipy.optimize import least_squares

sys.path.insert(0, __import__("os").path.dirname(__import__("os").path.abspath(__file__)))
from pcbcommon import undistort_pts, distort_pts  # noqa: E402

SCALE = 0.5          # feature detection scale (speed); coordinates mapped back
MAX_PTS_PER_PAIR = 1500


def features(path):
    img = cv2.imread(path, cv2.IMREAD_GRAYSCALE)
    small = cv2.resize(img, None, fx=SCALE, fy=SCALE, interpolation=cv2.INTER_AREA)
    sift = cv2.SIFT_create(nfeatures=40000, contrastThreshold=0.02)
    kp, des = sift.detectAndCompute(small, None)
    pts = np.array([k.pt for k in kp], np.float64) / SCALE + (0.5 / SCALE - 0.5)
    return img.shape, pts, des


def match(f1, f2, ratio=0.75, min_inl=40):
    _, p1, d1 = f1
    _, p2, d2 = f2
    flann = cv2.FlannBasedMatcher(dict(algorithm=1, trees=5), dict(checks=128))
    m = flann.knnMatch(d1, d2, k=2)
    good = [a for a, b in m if a.distance < ratio * b.distance]
    if len(good) < 20:
        return None
    a = p1[[g.queryIdx for g in good]]
    b = p2[[g.trainIdx for g in good]]
    if ratio > 0.75:
        # small overlaps: many outliers, so first a similarity transform
        # (photos are taken at nearly the same distance), then a homography
        S, inl = cv2.estimateAffinePartial2D(a, b, method=cv2.RANSAC, ransacReprojThreshold=25,
                                             maxIters=200000, confidence=0.9999)
        if S is None or inl.sum() < min_inl:
            return None
        sc = np.hypot(S[0, 0], S[0, 1])
        if not 0.7 < sc < 1.4:
            return None
        inl = inl.ravel().astype(bool)
        a, b = a[inl], b[inl]
    H, inl = cv2.findHomography(a, b, cv2.RANSAC, 6.0, maxIters=20000, confidence=0.999)
    if H is None or inl.sum() < min_inl:
        return None
    inl = inl.ravel().astype(bool)
    a, b = a[inl], b[inl]
    if len(a) > MAX_PTS_PER_PAIR:
        sel = np.random.default_rng(0).choice(len(a), MAX_PTS_PER_PAIR, replace=False)
        a, b = a[sel], b[sel]
    return H, a, b


def _subpix(r, x, y):
    def f(m, c, p):
        d = m - 2 * c + p
        return 0.0 if d >= 0 else 0.5 * (m - p) / d
    dx = f(r[y, x - 1], r[y, x], r[y, x + 1]) if 0 < x < r.shape[1] - 1 else 0.0
    dy = f(r[y - 1, x], r[y, x], r[y + 1, x]) if 0 < y < r.shape[0] - 1 else 0.0
    return x + dx, y + dy


def ncc_search(gi, gj, cx, cy, px, py, half, rad):
    """Find patch of gi centred (cx,cy) in gj near (px,py). Returns (x,y,score,second)."""
    h, w = gi.shape
    cx, cy, px, py = int(round(cx)), int(round(cy)), int(round(px)), int(round(py))
    if not (half <= cx < w - half and half <= cy < h - half):
        return None
    t = gi[cy - half: cy + half + 1, cx - half: cx + half + 1]
    if t.std() < 6:
        return None
    x0, y0 = px - half - rad, py - half - rad
    x1, y1 = px + half + rad + 1, py + half + rad + 1
    x0, y0 = max(0, x0), max(0, y0)
    x1, y1 = min(gj.shape[1], x1), min(gj.shape[0], y1)
    if x1 - x0 < 2 * half + 3 or y1 - y0 < 2 * half + 3:
        return None
    r = cv2.matchTemplate(gj[y0:y1, x0:x1], t, cv2.TM_CCOEFF_NORMED)
    _, mx, _, loc = cv2.minMaxLoc(r)
    r2 = r.copy()
    cv2.circle(r2, loc, 6, -1.0, -1)
    second = r2.max()
    sx, sy = _subpix(r, *loc)
    return x0 + sx + half, y0 + sy + half, mx, second


def guided(path_i, path_j, dx, dy):
    """Patch correlation matching of the overlap of two low-texture photos,
    given a rough translation prior (point in j ~= point in i + (dx, dy))."""
    clahe = cv2.createCLAHE(clipLimit=3.0, tileGridSize=(8, 8))
    gi = clahe.apply(cv2.imread(path_i, cv2.IMREAD_GRAYSCALE))
    gj = clahe.apply(cv2.imread(path_j, cv2.IMREAD_GRAYSCALE))
    h, w = gi.shape
    # coarse: refine the translation with big patches at quarter resolution
    qi = cv2.resize(gi, None, fx=0.25, fy=0.25, interpolation=cv2.INTER_AREA)
    qj = cv2.resize(gj, None, fx=0.25, fy=0.25, interpolation=cv2.INTER_AREA)
    xs = np.clip([0, w - 1], -dx, w - 1 - dx)
    ys = np.clip([0, h - 1], -dy, h - 1 - dy)
    cands = []
    for fx in np.linspace(0.15, 0.85, 7):
        for fy in np.linspace(0.2, 0.8, 3):
            cx, cy = xs[0] + fx * (xs[1] - xs[0]), ys[0] + fy * (ys[1] - ys[0])
            half = int(min(60, (ys[1] - ys[0]) / 8 - 2, (xs[1] - xs[0]) / 8 - 2))
            r = ncc_search(qi, qj, cx / 4, cy / 4, (cx + dx) / 4, (cy + dy) / 4, half, 90)
            if r and r[2] > 0.5:
                cands.append((cx, cy, r[0] * 4, r[1] * 4, r[2]))
    if len(cands) < 2:
        return None
    cands = np.array(cands)
    if len(cands) >= 3:
        M, inl = cv2.estimateAffinePartial2D(np.ascontiguousarray(cands[:, :2]), np.ascontiguousarray(cands[:, 2:4]), method=cv2.RANSAC,
                                             ransacReprojThreshold=16)
    else:
        M = None
    if M is None:
        med = np.median(cands[:, 2:4] - cands[:, :2], 0)
        M = np.array([[1, 0, med[0]], [0, 1, med[1]]], float)
    print("  guided: coarse model from %d patches, prior (%d,%d):" % (len(cands), dx, dy),
          np.round(M, 4).tolist())
    model = np.vstack([M, [0, 0, 1]])
    for half, rad, thr in ((40, 40, 0.6), (32, 10, 0.7)):
        a, b = [], []
        for cy in np.arange(40, h - 40, 40.0):
            for cx in np.arange(40, w - 40, 40.0):
                q = model @ [cx, cy, 1.0]
                px, py = q[:2] / q[2]
                if not (half < px < w - half and half < py < h - half):
                    continue
                r = ncc_search(gi, gj, cx, cy, px, py, half, rad)
                if r and r[2] > thr and r[2] - r[3] > 0.05:
                    a.append((cx, cy)); b.append(r[:2])
        a, b = np.array(a, float), np.array(b, float)
        print("  guided: %d patch matches (radius %d)" % (len(a), rad))
        if len(a) < 12:
            return None
        model, inl = cv2.findHomography(a, b, cv2.RANSAC, 4.0, maxIters=20000)
        print("  guided: %d inliers" % inl.sum())
    H, inl = cv2.findHomography(a, b, cv2.RANSAC, 3.0, maxIters=20000)
    if H is None:
        return None
    inl = inl.ravel().astype(bool)
    return H, a[inl], b[inl]


def main():
    args = sys.argv[1:]
    priors = {}
    while args and args[0] == "--prior":
        i, j, dx, dy = (int(v) for v in args[1].split(","))
        priors[(i, j)] = (dx, dy)
        args = args[2:]
    out = args[0]
    paths = args[1:]
    n = len(paths)
    feats = []
    for p in paths:
        feats.append(features(p))
        print(p, len(feats[-1][1]), "features", flush=True)
    shape = feats[0][0]
    h, w = shape
    centre = np.array([(w - 1) / 2, (h - 1) / 2])
    norm = float(np.hypot(w, h) / 2)

    pairs = []
    for i, j in itertools.combinations(range(n), 2):
        r = match(feats[i], feats[j])
        if r is None:
            r = match(feats[i], feats[j], ratio=0.9, min_inl=25)
        if r is None and (i, j) in priors:
            r = guided(paths[i], paths[j], *priors[(i, j)])
        print("pair", i, j, "inliers", 0 if r is None else len(r[1]), flush=True)
        if r is not None:
            pairs.append((i, j, r[1], r[2], r[0]))

    # initial homographies by chaining pairwise ones from the reference (BFS)
    Hs = [None] * n
    Hs[0] = np.eye(3)
    changed = True
    while changed:
        changed = False
        for i, j, a, b, Hij in pairs:          # Hij maps i -> j
            if Hs[i] is not None and Hs[j] is None:
                Hs[j] = Hs[i] @ np.linalg.inv(Hij); changed = True
            elif Hs[j] is not None and Hs[i] is None:
                Hs[i] = Hs[j] @ Hij; changed = True
    if any(H is None for H in Hs):
        sys.exit("not all images connected: %s" % [H is None for H in Hs])

    def unpack(x):
        k = x[:2]
        H = [np.eye(3)]
        for t in range(n - 1):
            H.append(np.append(x[2 + 8 * t: 10 + 8 * t], 1.0).reshape(3, 3))
        return k, H

    def proj(H, p):
        q = p @ H[:, :2].T + H[:, 2]
        return q[:, :2] / q[:, 2:3]

    def resid(x):
        k, H = unpack(x)
        r = []
        for i, j, a, b, _ in pairs:
            ua = undistort_pts(a, k, centre, norm)
            ub = undistort_pts(b, k, centre, norm)
            r.append((proj(H[i], ua) - proj(H[j], ub)).ravel())
        return np.concatenate(r)

    def bundle(x0):
        sol = least_squares(resid, x0, loss="huber", f_scale=2.0, x_scale="jac", max_nfev=200)
        r = resid(sol.x).reshape(-1, 2)
        d = np.hypot(r[:, 0], r[:, 1])
        # drop outliers (mostly parallax on tall parts: the model is the board plane)
        keep = d < max(2.0, 3 * np.median(d))
        idx = 0
        newpairs = []
        for i, j, a, b, Hij in pairs:
            m = keep[idx: idx + len(a)]
            idx += len(a)
            newpairs.append((i, j, a[m], b[m], Hij))
        pairs[:] = newpairs
        sol = least_squares(resid, sol.x, x_scale="jac", max_nfev=200)
        r = resid(sol.x).reshape(-1, 2)
        d = np.hypot(r[:, 0], r[:, 1])
        print("k =", sol.x[:2])
        print("rms %.3f px, median %.3f, p95 %.3f, max %.3f (n=%d)" % (
            np.sqrt(np.mean(d ** 2)), np.median(d), np.percentile(d, 95), d.max(), len(d)))
        idx = 0
        for i, j, a, b, _ in pairs:
            dd = d[idx: idx + len(a)]; idx += len(a)
            print("  pair %d-%d n=%d rms %.3f" % (i, j, len(a), np.sqrt(np.mean(dd ** 2))))
        return sol.x, d

    x0 = [0.0, 0.0]
    for H in Hs[1:]:
        H = H / H[2, 2]
        x0 += list(H.ravel()[:8])
    x0 = np.array(x0)
    r0 = resid(x0)
    print("initial rms %.3f px" % np.sqrt(np.mean(r0 ** 2)))
    print("bundle on feature matches:")
    x, d = bundle(x0)

    # dense refinement: correlate small patches of photo i against photo j
    # warped into i's frame by the current model; gives many sub-pixel
    # matches on the board surface, including the weakly textured strips
    clahe = cv2.createCLAHE(clipLimit=3.0, tileGridSize=(8, 8))
    grays = [clahe.apply(cv2.imread(p, cv2.IMREAD_GRAYSCALE)) for p in paths]
    k, H = unpack(x)
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)
    allp = np.stack([xx.ravel(), yy.ravel()], -1)
    und_all = undistort_pts(allp, k, centre, norm)
    dense = []
    for i, j, _, _, Hij in pairs:
        M = np.linalg.inv(H[j]) @ H[i]

        def i2j(p):
            return distort_pts(proj(M, undistort_pts(p, k, centre, norm)), k, centre, norm)
        mp = distort_pts(proj(M, und_all), k, centre, norm).astype(np.float32).reshape(h, w, 2)
        wj = cv2.remap(grays[j], mp[..., 0], mp[..., 1], cv2.INTER_LINEAR, borderValue=0)
        valid = cv2.remap(np.ones_like(grays[j]), mp[..., 0], mp[..., 1], cv2.INTER_NEAREST,
                          borderValue=0)
        del mp
        a = []
        b = []
        half, rad = 20, 6
        for cy in range(60, h - 60, 32):
            for cx in range(60, w - 60, 32):
                if not valid[cy - half - rad: cy + half + rad + 1,
                             cx - half - rad: cx + half + rad + 1].all():
                    continue
                r = ncc_search(grays[i], wj, cx, cy, cx, cy, half, rad)
                if r and r[2] > 0.85 and r[2] - r[3] > 0.05:
                    a.append((cx, cy)); b.append(r[:2])
        if len(a) < 10:
            print("  dense %d-%d: only %d matches, keeping feature matches" % (i, j, len(a)))
            continue
        a = np.array(a, float)
        b = i2j(np.array(b, float))
        if len(a) > 4000:
            sel = np.random.default_rng(1).choice(len(a), 4000, replace=False)
            a, b = a[sel], b[sel]
        print("  dense %d-%d: %d matches" % (i, j, len(a)))
        dense.append((i, j, a, b, Hij))
    del und_all, allp, xx, yy
    # keep the feature matches too for pairs where dense matching failed
    have = {(d_[0], d_[1]) for d_ in dense}
    pairs[:] = dense + [p_ for p_ in pairs if (p_[0], p_[1]) not in have]
    print("bundle on dense matches:")
    x, d = bundle(x)
    k, H = unpack(x)
    np.savez(out, H=np.array(H), k=k, centre=centre, norm=norm, paths=np.array(paths),
             shape=np.array(shape), rms=np.sqrt(np.mean(d ** 2)))


if __name__ == "__main__":
    main()
