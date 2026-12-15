#!/usr/bin/env python3
"""Print IC positions and pin-1 locations in output-image coordinates.

Usage: python3 -I chip_report.py CHIPS.json WORKDIR PX_PER_MM X0 Y0 [CHECK.jpg OUT.png]
Uses WORKDIR/rect.npz (top_m1 px -> mm).  Body corners: refined ones from
rect.npz where available, else the approximate ones from CHIPS.json.
Pin 1 is the corner pin on the side entered when walking counter-clockwise
(as seen in the image) from the index-dot corner; numbering continues CCW.
With CHECK.jpg and OUT.png (the final top image), writes a contact sheet of
each chip with its outline, dot and pin 1 marked.
"""
import json
import os
import sys
import numpy as np
import cv2

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pcbcommon import apply_h  # noqa: E402

chips = json.load(open(sys.argv[1]))
r = np.load(os.path.join(sys.argv[2], "rect.npz"))
ppm, x0, y0 = (float(v) for v in sys.argv[3:6])
Hmm = r["Hmm"]
S = np.array([[ppm, 0, -ppm * x0], [0, ppm, -ppm * y0], [0, 0, 1.0]])
T = S @ Hmm
refined = dict(zip([str(n) for n in r["names"]], r["refined"]))
tiles = []
img = cv2.imread(sys.argv[7]) if len(sys.argv) > 7 else None
for n, ch in chips.items():
    cm = refined.get(n, np.array(ch["corners"], float))
    c = apply_h(T, cm)                       # output px, TL TR BR BL
    ctr = c.mean(0)
    dot = apply_h(T, np.array([ch["dot"]], float))[0]
    sx, sy = np.sign(dot - ctr)
    N, p = ch["pins_per_side"], ch["pitch_mm"] * ppm
    half = (N - 1) / 2 * p
    side = np.mean([np.hypot(*(c[1] - c[0])), np.hypot(*(c[2] - c[1])),
                    np.hypot(*(c[3] - c[2])), np.hypot(*(c[0] - c[3]))])
    out = side / 2 + (0.75 * ppm if ch["pkg"] == "QFP" else 0.15 * ppm)
    if sx < 0 and sy < 0:   pin1, name = ctr + [-out, -half], "left side, top end"
    elif sx > 0 > sy:       pin1, name = ctr + [half, -out], "top side, right end"
    elif sx > 0 and sy > 0: pin1, name = ctr + [out, half], "right side, bottom end"
    else:                   pin1, name = ctr + [-half, out], "bottom side, left end"
    corner = {(-1, -1): "top-left", (1, -1): "top-right", (1, 1): "bottom-right",
              (-1, 1): "bottom-left"}[(int(sx), int(sy))]
    print("%-11s %s" % (n, ch["part"]))
    print("   body centre (%d, %d), body bbox x %d..%d y %d..%d, %.1f px = %.2f mm wide" % (
        ctr[0], ctr[1], c[:, 0].min(), c[:, 0].max(), c[:, 1].min(), c[:, 1].max(), side, side / ppm))
    print("   index dot at (%d, %d) = %s corner; pin 1 = %s, approx (%d, %d)" % (
        dot[0], dot[1], corner, name, pin1[0], pin1[1]))
    if img is not None:
        x_0, y_0 = (c.min(0) - 2 * ppm).astype(int)
        x_1, y_1 = (c.max(0) + 2 * ppm).astype(int)
        t = img[y_0:y_1, x_0:x_1].copy()
        cv2.polylines(t, [np.round(c - [x_0, y_0]).astype(np.int32)], True, (0, 0, 255), 3)
        cv2.circle(t, tuple(np.round(dot - [x_0, y_0]).astype(int)), 15, (255, 0, 255), 3)
        cv2.circle(t, tuple(np.round(pin1 - [x_0, y_0]).astype(int)), 20, (0, 255, 255), 4)
        tiles.append(cv2.resize(t, (500, 500)))
if img is not None:
    cv2.imwrite(sys.argv[6], np.hstack(tiles))
