# Compression study scripts

Throwaway research code for [docs/handoff/compression-study.md](../../../docs/handoff/compression-study.md):
how well the acap FPGA image could compress raw SAA7113 samples and BT.656. Not part of the build.

The scripts read the captures in `decode/captures` (not in git), or in `$MARVIN_CAPTURES` if that is
set.

- `comp_study.py`: predictors (left, `2a-b`, MED, least-squares fits) with an adaptive Rice coder, per
  capture and lane. `comp_study2.py`: integer predictors, sign-sign LMS, BT.656 (YUY2), and DV with
  zstd/xz/gzip. `near_study.py`, `near_yuy2.py`: closed-loop near-lossless (NEAR = 0/1/2).
  Run with `python3 -I <script>` (numpy needed).
- `fable/`: the independent study (C). `lib.h` and `pl.h` hold the shared coders and predictors;
  `exp1.c` ... `exp6.c` are the experiments (exp3 = luma classes, exp4 = layered lossless + NEAR,
  exp5 = blanking / cross-channel / chroma extras, exp6 = YUY2). Build one with
  `cc -O2 -o /tmp/exp4 exp4.c -lm` and run it from this folder (`exp4 [source index]`).
  `results/` holds the outputs of the runs the doc quotes (`out4_all.txt` = the layered table).
  `exp6` needs `yuy2_*.bin` planes that were extracted by a step that was not kept.
