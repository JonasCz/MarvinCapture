#!/usr/bin/env python3
"""Write the deliverables from the rendered top / bottom_mirrored images.

Usage: python3 -I finalize.py WORKDIR OUTDIR
Reads WORKDIR/top.png and WORKDIR/bottom_mirrored.png (same size, registered),
writes OUTDIR/top.png, bottom_mirrored.png, bottom.png (mirrored back, i.e.
as seen from below), overlay.png (red = top, cyan = bottom seen through the
board) and ~2000 px wide preview JPEGs of each.
"""
import os
import sys
import numpy as np
import cv2

wd, od = sys.argv[1], sys.argv[2]
top = cv2.imread(os.path.join(wd, "top.png"))
bm = cv2.imread(os.path.join(wd, "bottom_mirrored.png"))
assert top.shape == bm.shape
out = {
    "top": top,
    "bottom_mirrored": bm,
    "bottom": bm[:, ::-1],
}
gt = cv2.cvtColor(top, cv2.COLOR_BGR2GRAY)
gb = cv2.cvtColor(bm, cv2.COLOR_BGR2GRAY)
out["overlay"] = np.dstack([gb, gb, gt])          # BGR: top -> red, bottom -> cyan
del gt, gb
for name, img in out.items():
    cv2.imwrite(os.path.join(od, name + ".png"), img, [cv2.IMWRITE_PNG_COMPRESSION, 6])
    s = 2000.0 / img.shape[1]
    cv2.imwrite(os.path.join(od, name + "_preview.jpg"),
                cv2.resize(img, None, fx=s, fy=s, interpolation=cv2.INTER_AREA),
                [cv2.IMWRITE_JPEG_QUALITY, 88])
    print("wrote", name, img.shape[1], "x", img.shape[0])
