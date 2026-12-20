#!/usr/bin/env python3
"""720 x 576 yuv422p frames (gen_patterns.py's set) -> 720 x 480 (the top 480 rows: the index stamp
stays), for encode_pal.py --standard ntsc and compare.py --height 480.

  crop_ntsc.py SRC.yuv OUT.yuv
"""
import sys

import numpy as np

W, H, HN = 720, 576, 480


def main():
    d = np.memmap(sys.argv[1], np.uint8, "r")
    fs = W * H * 2
    with open(sys.argv[2], "wb") as out:
        for k in range(len(d) // fs):
            f = d[k * fs:(k + 1) * fs]
            y = f[:W * H].reshape(H, W)[:HN]
            cb = f[W * H:W * H * 3 // 2].reshape(H, W // 2)[:HN]
            cr = f[W * H * 3 // 2:].reshape(H, W // 2)[:HN]
            out.write(y.tobytes() + cb.tobytes() + cr.tobytes())


if __name__ == "__main__":
    main()
