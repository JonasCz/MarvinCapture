#!/usr/bin/env python3
"""Build the output transforms for both sides and write the transform files.

Usage: python3 -I compose.py WORKDIR PX_PER_MM X0 Y0 X1 Y1
  WORKDIR has top_m1_T.npy, bot_m1_T.npy (mosaic plane -> *_m1.png px, from
  render.py), rect.npz (rectify.py: top_m1 px -> mm) and align.npz
  (align_bottom.py: top_m1 px -> bot_m1 px).  X0..Y1: output crop in mm.
Writes WORKDIR/T_top.npy, T_bot.npy (mosaic plane -> output px) and size.txt.
"""
import os
import sys
import numpy as np

wd = sys.argv[1]
ppm = float(sys.argv[2])
x0, y0, x1, y1 = (float(v) for v in sys.argv[3:7])
L = lambda n: np.load(os.path.join(wd, n))
T0t, T0b = L("top_m1_T.npy"), L("bot_m1_T.npy")
Hmm = L("rect.npz")["Hmm"]
al = L("align.npz")
assert str(al["kind"]) == "H", "only the homography model is supported by render.py"
Hal = al["H"]
S = np.array([[ppm, 0, -ppm * x0], [0, ppm, -ppm * y0], [0, 0, 1.0]])
Tt = S @ Hmm @ T0t
Tb = S @ Hmm @ np.linalg.inv(Hal) @ T0b
np.save(os.path.join(wd, "T_top.npy"), Tt / Tt[2, 2])
np.save(os.path.join(wd, "T_bot.npy"), Tb / Tb[2, 2])
W, H = int(round((x1 - x0) * ppm)), int(round((y1 - y0) * ppm))
open(os.path.join(wd, "size.txt"), "w").write("%d %d\n" % (W, H))
print(W, H)
