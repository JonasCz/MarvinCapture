# Compression study for the acap image (2026-12-17)

Host-side study, done before any HDL: how well can the FPGA compress what the analog capture image
("acap", phase 4 of [own-bitstreams-plan.md](own-bitstreams-plan.md)) sends, and with what logic.
All ratios are **measured** on the local captures in `decode/captures` (2 frames per source, unless
noted). LE counts are **estimates**: nothing was synthesised or timed. Scripts and raw results:
[decode/tools/compression](../../decode/tools/compression/README.md).

Bits are per 8-bit sample after an adaptive Rice coder, unless noted. S-Video pairs: raw = 16 bits per
Y + C pair (27 MB/s). YUY2: raw = 16 bits per pixel (20.7 MB/s of active PAL).

## 1. Summary

| Mode | Lossless, first design | Lossless, recommended layers | NEAR=1 (±1 code) |
|---|---|---|---|
| Raw S-Video, VHS (`vhs.u8`, bars, blank tape) | 2.8-3.2x | **3.0-3.5x** (about 8-9 MB/s) | 5.3-6.5x |
| Raw S-Video, clean DVD | 4.2x | similar (with the MED switch) | 6.1x |
| Raw composite (13.5 MS/s) | 1.8-1.9x | 2.0-2.2x | 2.8-3.4x |
| BT.656 / YUY2 (hardware decoder) | 2.3-2.5x | 2.6-3.0x | 3.3-4.3x |

- **The practical ceiling is close.** VHS luma is noise-limited at about **3.1 bits/sample** (JPEG-XL at
  effort 9: 3.16; the heaviest model tried, with an ideal arithmetic coder: 3.10-3.13; recommended
  design: 3.24). Tape chroma: about 1.6-1.9 b. Composite: about 3.5 b. Clean sources are the
  exception (DVD Y: MED 1.86 b, JPEG-XL 1.28 b; the gap needs codes below 1 bit per sample).
- **Even a blank tape compresses** (2.5x on Y): the anti-alias filter colours the noise. A per-sample
  escape (cap on the Rice quotient, then the raw byte) bounds the worst case at about 1.03x of raw.
- **DV/HDV: no compression in the FPGA.** xz -9 gets 1.23x on `tests/data/dv-ntsc-32k.dv` (a test
  file with a simple picture, so real footage will be a few % at most), and DV/HDV are about
  3.6 MB/s anyway. The win there is the framing work already planned (vendor overhead about 15 % ->
  < 3 %). To measure later: whether HDV streams carry TS null packets (PID 0x1FFF), which are cheap
  to drop and count.
- **Buffering:** put the coder **before** the M4K FIFO, so the same RAM holds about 3x more time
  (10 M4K raw = about 0.19 ms at 27 MB/s; 8 M4K compressed + 2 M4K line buffer = about 0.45 ms). The
  bigger gain is USB headroom: about 9 MB/s against the 30 MB/s ceiling, so a host stall is caught
  up quickly.

## 2. What the data looks like

- **Luma (Y):** tape noise with σ of about 1.8-2.2 codes in flat areas, strongly coloured (lag-1
  autocorrelation about 0.75). Simple predictors: left about 3.5-4.1 b, `2a-b` 3.3-3.75, MED (LOCO-I)
  3.0-3.6. The line above helps 5-10 % on VHS (tape jitter weakens it) and up to 2x on clean DVD.
- **Chroma (C, S-Video):** a narrowband carrier at about fs/3 (PAL 4.43 MHz at 13.5 MHz), which is
  where an audio-style (LPC) predictor pays off: 2-4 taps give 1.7-2.5 b against about 3.5 b for
  neighbour or MED predictors. Fitted PAL weights about `-0.81·x1 - 0.94·x2`. **NTSC needs its own
  set** (the PAL set gives 3.9 b, the NTSC set 1.77 b). The line above adds nothing on tape.
- **An integer predictor needs bias correction:** `(-15·x1 - 16·x2)/16` has the right entropy
  (2.53 b) but costs 3.26 b under Rice, because the residual is offset from zero.
- **Composite:** the luma and the carrier together; LS 8 horizontal + 7 taps from the line above:
  3.75 b, 4 activity classes 3.62 b (MED 4.11 b).
- **YUY2:** Y dominates (4.35-4.7 b) and the line above barely helps it, so a 1-D design that saves
  all line buffers is reasonable for this mode. Needs its own coefficient sets.

## 3. Ideas tried and their verdicts

Independent review and measurements by a Fable subagent (C experiments in
`decode/tools/compression/fable`). Coefficients were trained on other parts of the tapes; the NTSC tape,
the bad tape and `sv-tape-freerun` were held out and show the same gains.

| Idea | Measured | Est. cost | Verdict |
|---|---|---|---|
| **Activity-classified predictor for Y**: 4 fixed integer sets picked by `|x1-x2| + |x2-x3| + |xW-xW+1| + |xW-xW-1|` (thresholds 8 / 13 / 24) | -0.20 to -0.25 b on every tape (VHS 3.52 -> 3.26, NTSC 3.04 -> 2.80, bad tape 3.07 -> 2.83) | 100-300 LE, same line buffer as MED (2 M4K) | **Best win** |
| **Exponential-decay Rice k** (`A += z - A>>3`) instead of a 32-sample window | -0.04 to -0.13 b | fewer LEs than the window | **Do it** |
| **Run mode** (2-4 zero residuals coded as 1 bit when the mean is low) | about 0 b lossless on tape; -0.3 to -0.55 b on NEAR=1 chroma and YUY2 chroma | about 50 LE | **Needed for near-lossless and YUY2** |
| Per-sample switch between MED and the 4-class predictor | DVD Y 2.57 -> 1.86 b (the 4-class predictor alone is bad on clean sources); +0.04 b on tape | about 135 LE | Only if clean sources matter (a host mode bit also works) |
| k accumulator per class | -0.01 to -0.06 b | about 50 LE | Optional |
| Composite: 8 horizontal + 7 above taps, 4 classes | 3.62 b against 4.11 (MED) | 400-500 LE, 2 M4K | Good, expensive |
| Chroma amplitude classes | -0.03 to -0.08 b, +0.2 b on saturated bars | about 100 LE | Not as is |
| Long chroma predictor (16-32 taps) | helps only saturated bars | too many taps | No |
| NLMS / LMS cascades (Monkey's Audio style), sign-LMS | an unlimited float version is worse than the 4-class fixed predictor | 16-32 multipliers | No |
| Arithmetic coding (ideal, 16 contexts) / rANS / tANS | -0.06 to -0.13 b on tape | 600-1000+ LE; ANS needs reverse-order coding, which doesn't suit backward-adaptive prediction | No |
| Phase-tracked (demodulated) chroma prediction | worse (2.25-2.5 b against 1.8-2.0) | - | No: tape chroma is not a stable-phase sinusoid |
| Y <-> C cross-channel prediction | 0 b (residual correlation <= 0.03) | - | No |
| Sync / blanking templates | blanking already codes at the noise cost (2.3-2.9 b) | - | No |
| Rice quotient cap 12 instead of 24 | < 0.01 b | smaller packer | Yes |

## 4. Recommended layers (S-Video, bits per Y + C pair, raw = 16)

| Layer | VHS | Worn bars | Good bars | LE (est.) |
|---|---|---|---|---|
| 0. MED (Y) + LS4 (C) + 32-window Rice | 5.68 (2.82x) | 4.90 (3.26x) | 5.58 (2.87x) | base, about 400-500 with the bit packer and escape |
| 1. Exponential-decay k | 5.54 | 4.79 | 5.41 | <= 0 |
| 2. Y 4-class predictor replaces MED | 5.28 | 4.57 | 5.22 | +100 to +300 |
| 3. k per class | 5.26 (3.04x) | 4.56 (3.51x) | 5.20 (3.08x) | +50 |
| 4. Run mode (near-lossless, YUY2, clean sources) | same | same | same | +50 |
| 5. MED switch (clean sources) | +0.04 | +0.04 | +0.04 | +135 |
| (an ideal arithmetic coder on top, for reference) | 5.06 | 4.35 | - | - |

- The layers cut back cleanly: without layer 2 the design falls back to MED; without the line buffer
  it falls back to 1-D at about +0.25 b on Y.
- M4K: 2 for the Y line buffer, none for C. Chroma coefficients: two hardwired sets (PAL, NTSC) and a
  mode bit; YUY2 gets its own sets.
- One symbol per clock per lane (13.5 MHz) is easy; lossless mode has no feedback loop, so it pipelines
  freely. Y and C (or Y, Cb, Cr) are independent lanes, which also lets the host decode them on
  separate threads. Host decoding is 3-6 multiply-adds, 4 absolute differences and a Rice decode per
  sample: expected fine on a phone at 27 MS/s, **not measured**.
- Line/record boundaries reset the coder state.

## 5. Near-lossless (JPEG-LS NEAR), an option for later

Closed loop (the encoder predicts from its own reconstruction), max error exactly ±NEAR:

| Source | Lossless | NEAR=1 (±1, about 50 dB PSNR) | NEAR=2 (±2, about 45 dB) |
|---|---|---|---|
| VHS S-Video pair (with run mode) | 3.04x | 5.3x | 6.7x |
| Worn bars pair | 3.51x | 6.5x | 8.2x |
| Composite (8h + 7 above, 4 classes) | 3.62 b | 2.36 b | 2.00 b |
| YUY2 | 2.6-3.0x | 3.9-4.3x | 4.8-5.3x |

- NEAR=1 adds about 0.82 codes RMS, comparable to `--bits 7 --round` (about 0.7) and far below the tape
  noise (total noise up about 8 %, about 0.6 dB). Dropping to 7 bits has the same ±1 error but saves
  1.0 b against up to 1.58 b for NEAR=1, so NEAR=1 is the better trade. On YUY2 from a real analog
  source it should be invisible; very clean flat content (DVD menus, borders, synthetic gradients)
  could show faint contouring from the 3-code step.
- Cost: a divide by a constant 3 (or 5) and a reconstruction loop, about 30-50 LE per lane; fine at
  13.5 MHz per lane, tight at 27 MHz interleaved with the classified predictor.
- Without the run mode, Rice codes cannot go below 1 bit per sample, which is why NEAR=2 gains little
  without it.
- Policies that need no extra logic: raise NEAR only when the FIFO is nearly full (a bounded worst case
  without the raw escape); keep the sync and burst columns lossless.
- **To check before using it:** run vhs-decode / cvbs-decode on a NEAR=1 round-trip against the
  original (sync edges and burst phase).
- The mode register `NEAR = 0/1/2` shares the logic with lossless, so the decision can wait.

## 6. Caveats

- The material is test content: `vhs.u8` and the DVD are a test disc with large flat white borders,
  and most of the rest is colour bars. Natural video will cost more bits, and the gains between flat
  and edge regions may shift. Repeat on real footage before freezing the format.
- Only 2 frames per source.
- The "bad PAL tape" capture has Y on the even byte, so the Y/C rows of the first Python study are
  swapped for that file (the Fable experiments use the right phase).
- The YUY2 planes used by `fable/exp6.c` (`yuy2_*.bin`) were extracted from
  `analog-hardware-decoder-0001.avi` by a step that was not kept; `near_yuy2.py` reads the AVI directly.
