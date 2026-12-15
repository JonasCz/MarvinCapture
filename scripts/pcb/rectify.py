#!/usr/bin/env python3
"""Metric rectification of the stitched top side using IC packages.

1. Refine the body outline of each listed IC (approximate corners given) by
   fitting straight lines to the body edges.
2. Fit a homography from mosaic pixels to millimetres in which every body is
   a square and all bodies are parallel (axis-aligned).  Body sizes are free
   (the body top is ~1-1.5 mm above the board, so it looks slightly bigger
   than its nominal size); this fixes perspective, aspect ratio and rotation.
3. Fix the absolute scale from the lead pitch (periodogram along each row of
   leads, measured at the lead feet, i.e. at board level).

Usage: python3 -I rectify.py MOSAIC.png CHIPS.json OUT.npz [DEBUGDIR]
CHIPS.json: {"name": {"corners": [[x,y]*4 TL,TR,BR,BL], "body_mm": 20,
              "pitch_mm": 0.5, "pins_per_side": 36, "foot_mm": 0.75}, ...}
(pitch_mm / pins_per_side / foot_mm optional: chips without them only
constrain the shape).  OUT.npz holds Hmm (mosaic px -> mm) and stats.
"""
import json
import os
import sys
import numpy as np
import cv2
from scipy.optimize import least_squares

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pcbcommon import apply_h  # noqa: E402


def bilinear(img, pts):
    m = pts.astype(np.float32).reshape(-1, 1, 2)
    return cv2.remap(img, m[..., 0], m[..., 1], cv2.INTER_LINEAR).ravel()


def refine_edges(gray, corners, R=22, debug=None):
    """Return refined corners (TL,TR,BR,BL) of a dark body outline."""
    corners = np.asarray(corners, float)
    centre = corners.mean(0)
    lines = []
    for s in range(4):
        p0, p1 = corners[s], corners[(s + 1) % 4]
        t = p1 - p0
        L = np.linalg.norm(t)
        t /= L
        nrm = np.array([t[1], -t[0]])
        if np.dot(nrm, (p0 + p1) / 2 - centre) < 0:
            nrm = -nrm               # outward
        pts = []
        offs = np.arange(-R, R + 0.01, 0.5)
        for f in np.linspace(0.08, 0.92, 120):
            base = p0 + f * L * t
            prof = bilinear(gray, base + offs[:, None] * nrm)
            prof = np.convolve(prof, np.ones(5) / 5, mode="same")
            g = np.gradient(prof)
            g[:4] = g[-4:] = 0
            i = np.argmax(g)            # dark body -> brighter outside
            if g[i] < 3:
                continue
            # sub-sample peak
            if 0 < i < len(g) - 1:
                den = g[i - 1] - 2 * g[i] + g[i + 1]
                di = 0.5 * (g[i - 1] - g[i + 1]) / den if den < 0 else 0
            else:
                di = 0
            pts.append(base + (offs[i] + di * 0.5) * nrm)
        pts = np.array(pts, np.float32)
        # robust line fit (iteratively drop far points)
        for _ in range(3):
            vx, vy, x0, y0 = cv2.fitLine(pts, cv2.DIST_HUBER, 0, 0.01, 0.01).ravel()
            d = np.abs((pts[:, 0] - x0) * vy - (pts[:, 1] - y0) * vx)
            keep = d < max(1.5, 2.5 * np.median(d))
            pts = pts[keep]
        lines.append((np.array([x0, y0]), np.array([vx, vy]), float(np.sqrt(np.mean(d[keep] ** 2))),
                      len(pts)))
    out = []
    for s in range(4):
        (pa, va, _, _), (pb, vb, _, _) = lines[(s - 1) % 4], lines[s]
        A = np.array([va, -vb]).T
        ab = np.linalg.solve(A, pb - pa)
        out.append(pa + ab[0] * va)
    return np.array(out), [(l[2], l[3]) for l in lines]


def main():
    mosaic, chipsf, outf = sys.argv[1:4]
    dbg = sys.argv[4] if len(sys.argv) > 4 else None
    img = cv2.imread(mosaic)
    gray = cv2.GaussianBlur(cv2.cvtColor(img, cv2.COLOR_BGR2GRAY), (0, 0), 1.0).astype(np.float32)
    chips = json.load(open(chipsf))
    names = [n for n in chips if chips[n].get("fit", True)]
    refined = {}
    for n in names:
        c, st = refine_edges(gray, chips[n]["corners"])
        shift = np.abs(c - np.asarray(chips[n]["corners"])).max()
        refined[n] = c
        print("%-8s corners refined (max shift %.1f px); edge line rms/n:" % (n, shift),
              " ".join("%.2f/%d" % s for s in st))
        if dbg:
            x0, y0 = (c.min(0) - 60).astype(int)
            x1, y1 = (c.max(0) + 60).astype(int)
            crop = img[y0:y1, x0:x1].copy()
            cv2.polylines(crop, [np.round((c - [x0, y0]) * 4).astype(np.int32)], True,
                          (0, 0, 255), 1, cv2.LINE_AA, shift=2)
            cv2.imwrite(os.path.join(dbg, "rect_%s.png" % n), crop)

    # --- homography to mm: unknowns H (8, H[2,2]=1), per chip centre (2), size (1);
    # all chips axis-aligned; Altera-type reference chip size fixed to nominal
    ref = names[0]
    sq = np.array([[-0.5, -0.5], [0.5, -0.5], [0.5, 0.5], [-0.5, 0.5]])
    # initial H: similarity from reference chip corners to nominal square
    s0 = chips[ref]["body_mm"]
    H0, _ = cv2.findHomography(refined[ref], sq * s0)
    x0 = list((H0 / H0[2, 2]).ravel()[:8])
    for n in names:
        c = apply_h(H0, refined[n]).mean(0)
        x0 += [c[0], c[1], chips[n]["body_mm"]]

    def unpack(x):
        H = np.append(x[:8], 1).reshape(3, 3)
        return H, {n: x[8 + 3 * i: 11 + 3 * i] for i, n in enumerate(names)}

    rows = []          # (A_mosaic, B_mosaic, true length mm)
    WROW = 3.0         # weight of a pitch constraint relative to a body corner

    def resid(x, fix_ref):
        H, par = unpack(x)
        r = []
        for n in names:
            cx, cy, s = par[n]
            if n == ref and fix_ref:
                s = chips[ref]["body_mm"]
            r.append((apply_h(H, refined[n]) - (sq * s + [cx, cy])).ravel())
        for A, B, L in rows:
            a_, b_ = apply_h(H, np.array([A, B]))
            r.append([WROW * (np.hypot(*(a_ - b_)) - L)])
        return np.concatenate(r)

    def measure_rows(H, par, verbose):
        """Lead pitch along every row, at the lead feet (board level)."""
        Hinv = np.linalg.inv(H)
        out = []
        for n in names:
            ch = chips[n]
            if "pitch_mm" not in ch or ch.get("pkg") == "QFN":
                continue
            cx, cy, s = par[n]
            p, N = ch["pitch_mm"], ch["pins_per_side"]
            half_row = (N - 1) * p / 2 + p
            for side in range(4):
                u = np.linspace(-half_row, half_row, 4000)
                off = s / 2 + ch.get("foot_mm", 0.75)
                prof = []
                for dd in np.linspace(-0.15, 0.15, 7):
                    o = off + dd
                    if side == 0:   pts = np.stack([cx + u, cy - o + 0 * u], -1)
                    elif side == 1: pts = np.stack([cx + o + 0 * u, cy + u], -1)
                    elif side == 2: pts = np.stack([cx + u, cy + o + 0 * u], -1)
                    else:           pts = np.stack([cx - o + 0 * u, cy + u], -1)
                    prof.append(bilinear(gray, apply_h(Hinv, pts)))
                prof = np.mean(prof, 0)
                prof = prof - prof.mean()
                win = np.hanning(len(prof))
                per = np.linspace(p * 0.9, p * 1.1, 4001)
                pw = [np.abs(np.sum(prof * win * np.exp(-2j * np.pi * u / q))) for q in per]
                q = per[int(np.argmax(pw))]
                ends = pts[[0, -1]]
                ends = np.array([ends[0], ends[1]])
                Lp = np.hypot(*(ends[0] - ends[1]))
                A, B = apply_h(Hinv, ends)
                out.append((A, B, Lp * p / q, n, side, q / p))
                if verbose:
                    print("  pitch %-10s side %d: %.4f mm measured (nominal %.3f), local scale err %+.2f%%"
                          % (n, side, q, p, (q / p - 1) * 100))
        return out

    sol = least_squares(lambda x: resid(x, True), np.array(x0), x_scale="jac")
    for it in range(3):
        H, par = unpack(sol.x)
        meas = measure_rows(H, par, verbose=(it > 0))
        if it > 0:
            e = np.array([m[5] - 1 for m in meas])
            print("iteration %d: pitch scale errors rms %.3f%%, max %.3f%%" % (
                it, np.sqrt(np.mean(e ** 2)) * 100, np.abs(e).max() * 100))
        rows[:] = [(m[0], m[1], m[2]) for m in meas]
        sol = least_squares(lambda x: resid(x, False), sol.x, x_scale="jac")
    H, par = unpack(sol.x)
    meas = measure_rows(H, par, verbose=True)
    e = np.array([m[5] - 1 for m in meas])
    print("final: pitch scale errors rms %.3f%%, max %.3f%%" % (np.sqrt(np.mean(e ** 2)) * 100,
                                                            np.abs(e).max() * 100))
    r = resid(sol.x, False)
    nc = 8 * len(names)
    rc = r[:nc].reshape(-1, 2)
    print("body corner fit rms %.3f mm" % np.sqrt(np.mean(rc ** 2)))
    for i, n in enumerate(names):
        print("  %-10s apparent body %.3f mm (nominal %.2f), corner err %s" % (
            n, par[n][2], chips[n]["body_mm"], np.round(np.hypot(*rc[4 * i: 4 * i + 4].T), 3)))
    Hmm = H
    np.savez(outf, Hmm=Hmm, refined=np.array([refined[n] for n in names]), names=np.array(names),
             centres=np.array([par[n][:2] for n in names]), sizes=np.array([par[n][2] for n in names]),
             pitch_err=e)


if __name__ == "__main__":
    main()
