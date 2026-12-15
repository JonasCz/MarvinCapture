#!/bin/bash
# Full pipeline (run in the Linux VM: needs python3-opencv, numpy, scipy).
# Usage: scripts/pcb/run.sh PNGDIR WORKDIR OUTDIR
set -e
S="$(cd "$(dirname "$0")" && pwd)"; P="$1"; W="$2"; O="$3"
mkdir -p "$W"; cd "$W"
# 1. stitch each side (bundle adjustment: per-photo homography + shared radial lens model)
python3 -I "$S/stitch.py" top.npz "$P"/20261215_110053.png "$P"/20261215_110040.png "$P"/20261215_110047.png "$P"/20261215_110100.png
python3 -I "$S/stitch.py" --prior 0,2,-240,-2520 --prior 1,3,-300,2790 bot.npz "$P"/20261215_105929.png "$P"/20261215_105906.png "$P"/20261215_105922.png "$P"/20261215_105950.png
# 2. full-res mosaics in the reference photo's plane
python3 -I "$S/render.py" top.npz top_m1.png --scale 1
python3 -I "$S/render.py" bot.npz bot_m1.png --scale 1
# 3. metric rectification from IC bodies + lead pitch; 4. bottom->top registration
python3 -I "$S/rectify.py" top_m1.png "$S/top_chips.json" rect.npz
python3 -I "$S/align_bottom.py" top_m1.png bot_m1.png "$S/bottom_pairs.json" align.npz
# 5. final renders at 50 px/mm, crop in mm of the rectified frame
python3 -I "$S/compose.py" . 50 -286 -124 -133 19
python3 -I "$S/render.py" top.npz top.png --T T_top.npy --size $(cat size.txt)
python3 -I "$S/render.py" bot.npz bottom_mirrored.png --T T_bot.npy --size $(cat size.txt)
python3 -I "$S/finalize.py" . "$O"
python3 -I "$S/chip_report.py" "$S/top_chips.json" . 50 -286 -124
