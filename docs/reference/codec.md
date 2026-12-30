# The lossless line coders (araw codec format version 1, acap's coder A)

Two lossless coders: the one for raw analog samples (the FPGA coder in the `araw` image,
[fpga-acap.md](fpga-acap.md#the-line-coder-in-araw), and the decoder every host app uses; this page down to
[Decoder speed](#decoder-speed) and its study) and [coder A](#coder-a-acap) for acap's BT.656 lines. Reference model
and decoder: `src/engine/marvin_codec.{c,h}` (in `marvin_engine_pure`; test `tests/engine/test_marvin_codec.c`);
record level: `marvin_acap` (`marvin_acap_code_raw`, the reference encoder for whole records) and `marvin_rawdec`
(multi-threaded decode). The benchmark tools (`codec_bench`, `acap_line_bench.py`) are in the git history under
`decode/codec/`.

**Normative:** the lane-line format, prediction, adaptive state and entropy coder, encoder rules and the
interleaved lanes below. `marvin_codec.c` and this page must agree; the golden-vector test in
`test_marvin_codec.c` fails when the bytes change. Changing weights or rules changes the format (a new
predictor id or version, this page, the golden vector, the HDL test vectors).

## Summary

- **Unit: one lane-line** = 1..4095 8-bit samples of one channel (S-Video Y, S-Video C, composite,
  BT.656 Y / Cb / Cr) of one line or line segment. All adaptive state resets at each lane-line. 1-D lines
  depend on nothing; 2-D lines also read the previous line of the same lane, so lanes (Y, C) decode on
  independent threads.
- **Layers, each a header bit or predictor id, so the FPGA can drop any of them:** predictor (LEFT, MED,
  fixed integer least-squares sets with 4 activity classes), context (Rice mean per class, KCLASS), SWITCH
  (per-sample MED / LS choice), RUN (zero groups as one bit), entropy (adaptive Rice with an
  exponential-decay mean, quotient cap with an 8-bit escape) and a **per-block raw escape** that bounds
  every line at `4 + ceil((8n + blocks) / 8)` bytes (raw + 0.2 % + 4 bytes at block 64). Integer only, no
  division, bounded state.
- **What araw uses:** block 32, MED (or LEFT) on Y, LS4 PAL / NTSC on C, one interleaved bitstream per
  record ([Block-interleaved lanes](#block-interleaved-lanes)); composite: one lane, MED. Measured: S-Video
  VHS ~2.8x, colour bars 2.6-3.7x, real content ~3.0x; composite real footage ~1.86x, colour bars ~1.5x.

## Lane-line format

```
byte 0     b7:4 format version (1)             b3:0 predictor id (see Prediction)
byte 1     b7:5 block code E                   b4:0 flags
           flags: b0 REF (2-D: reads the previous line of this lane; must be 1 exactly when the
                     predictor is 2-D), b1 KCLASS, b2 RUN, b3 reserved (0), b4 SWITCH
                     (only with a 2-D least-squares predictor)
           E = 0..6: blocks of B = 16 << E samples (default E = 2: 64); E = 7: raw line
byte 2-3   u16 LE: b11:0 n (1..4095 samples), b13:12 NEAR (0 in version 1), b15:14 0
byte 4..   E = 7: the n samples verbatim. Otherwise the bitstream (below), zero-padded to a byte.
```

A decoder rejects any other version, a set reserved bit, NEAR != 0, n = 0, a reserved predictor id
(12-15), REF inconsistent with the predictor, or SWITCH where it is not allowed. With E = 7 the predictor
and flags are informative only.

**Bitstream** (bits MSB first within each byte; fields written MSB first). The line is cut into blocks of
B samples from sample 0 (the last block may be shorter). Each block:

```
1 bit   0 = coded block, 1 = raw block
raw:    m x 8 bits, the m samples of the block
coded:  the block's samples in order, each as one Rice code (below), except with RUN: at every
        position where a group may start, g = G(R) clipped to the samples left in the block; if g > 1,
        1 bit: 0 = all g residuals are zero (no further bits for them), 1 = the g samples follow as
        Rice codes. g = 1: one Rice code.
```

**Rice code** of z (0..255) with parameter k (0..7): q = z >> k. If q < 12: q zero bits, a one bit, then
the k low bits of z. Otherwise (escape): 12 zero bits, then z in 8 bits. A code longer than 20 bits never
occurs; a decoded z > 255 is a corrupt stream.

The model state advances on every sample the same way whether the block is coded or raw: in a raw block
the decoder still computes each sample's prediction and residual to update the state. So the encoder
decides coded / raw per block after the fact, and the decoder's state never depends on that decision.

## Prediction

Positions `i = 0..n-1`. `x[i]` = sample i of this line, `a[j]` = sample j of the previous line of the lane
(2-D only; same n required). Out-of-range samples:

- current line, `x[i-k]` with `i-k < 0`: `a[0]` for 2-D lines, `128` for 1-D lines;
- previous line, `a[j]` with `j < 0` or `j >= n`: `a[0]` resp. `a[n-1]` (replicated edge).

Notation: `x1 = x[i-1]`, `x2 = x[i-2]`, ... ; `aL = a[i-1]`, `a0 = a[i]`, `aR = a[i+1]`.

**Classifier** (picks the weight set and, with KCLASS, the Rice context):

- ACT2D: `d = |x1-x2| + |x2-x3| + |a0-aR| + |a0-aL|`, thresholds 8 / 13 / 24;
- ACT1D: `d = |x1-x2| + |x2-x3| + |x3-x4|`, thresholds 6 / 10 / 18;
- class = 0 if d < t0, 1 if d < t1, 2 if d < t2, else 3. NONE: class 0.

**Predictors:** LEFT `p = x1`. MED `p = med(x1, a0, aL)` (LOCO-I: `aL >= max(x1,a0)` gives `min(x1,a0)`,
`aL <= min` gives `max`, else `x1 + a0 - aL`). Least squares (LS), with the class's weights `w[t]`
(integers, unit `2^-sh`) on taps `v[t]`:

```
ref = x1 (or 128 where the table says so)
s   = sum_t w[t] * (v[t] - ref)                 (signed, fits 16 bits)
p   = ref + floor((s + 2^(sh-1)) / 2^sh)        (arithmetic shift)
```

**SWITCH** (2-D LS sets only): `pm` = MED, `pl` = LS; trackers `Em`, `El` start at 32 each line; use `pl`
if `El <= Em`, else `pm`; after the sample: `Em += |x - pm| - (Em >> 3)`, `El += |x - clip(pl)| - (El >> 3)`.

Finally `p = clip(p, 0, 255)`, `e = ((x - p + 128) mod 256) - 128`, `z = 2e` (e >= 0) or `-2e - 1`. The
decoder inverts: `e` from z, `x = (p + e) mod 256`.

| id | name | 2-D | ref | sh | classes | taps (in weight order) |
|---|---|---|---|---|---|---|
| 0 | left | no | - | - | ACT1D (contexts only) | - |
| 1 | med | yes | - | - | ACT2D (contexts only) | - |
| 2 | sv-y-2d | yes | x1 | 3 | ACT2D | x2 x3 x4 aL a0 aR |
| 3 | sv-y-1d | no | x1 | 3 | ACT1D | x2 x3 x4 |
| 4 | sv-c-pal | no | 128 | 4 | NONE | x1 x2 x3 x4 |
| 5 | sv-c-ntsc | no | 128 | 4 | NONE | x1 x2 x3 x4 |
| 6 | cvbs-2d | yes | x1 | 5 | ACT2D | x2..x8, a[i-3]..a[i+3] |
| 7 | cvbs-1d | no | x1 | 5 | ACT1D | x2..x8 |
| 8 | yuy2-y-2d | yes | x1 | 3 | ACT2D | as 2 |
| 9 | yuy2-y-1d | no | x1 | 3 | ACT1D | as 3 |
| 10 | yuy2-c-2d | yes | x1 | 3 | ACT2D | as 2 (Cb and Cr lanes) |
| 11 | yuy2-c-1d | no | x1 | 3 | ACT1D | as 3 |
| 12-15 | reserved | | | | | |

Weights (class 0..3, one row per class; `g_sets` in `marvin_codec.c`):

```
2  sv-y-2d   {-1,-1,1,-1,1,0} {-4,-1,1,-1,1,0} {-10,3,0,-1,0,1} {-2,0,0,-5,6,0}
3  sv-y-1d   {0,-2,2} {-2,-5,3} {-15,5,0} {-4,1,0}
4  sv-c-pal  {-6,-3,13,4}
5  sv-c-ntsc {5,-9,9,6}
6  cvbs-2d   {-10,18,-19,6,8,-3,-1, -1,0,-2,2,-1,2,-1}  {-15,21,-25,11,4,-1,-2, -1,1,-3,3,-1,4,-2}
             {-27,24,-29,21,-3,1,-2, -1,1,-6,4,-1,6,-3} {-31,44,-53,32,-12,9,-5, 2,-5,-2,-1,5,3,0}
7  cvbs-1d   {-10,19,-13,2,4,-3,1} {-14,19,-17,5,5,-4,1} {-29,22,-24,16,4,-6,1} {-18,16,-31,10,16,-13,2}
8  yuy2-y-2d {-4,-1,1,0,0,0} {-5,-1,1,0,0,0} {-6,0,1,0,-1,1} {-2,-2,1,-4,6,0}
9  yuy2-y-1d {-6,-4,4} {-5,-3,3} {-5,-3,3} {-3,-2,2}
10 yuy2-c-2d {1,-4,1,-3,3,0} {0,-4,2,-3,3,1} {0,-5,2,-3,3,1} {0,-4,1,-3,2,1}
11 yuy2-c-1d {1,-6,2} {-1,-8,3} {0,-5,1} {0,0,-2}
```

### Where the weights come from

The fitting tools were removed on 2026-12-20 (git history under `decode/codec/` and
`decode/tools/compression`); the facts they gave:

- **2, 4, 5, 6: from the compression study.** Integer least-squares weights per activity class (class
  from `|x1-x2| + |x2-x3| + |xW-xW+1| + |xW-xW-1|`, thresholds 8 / 13 / 24), fitted on parts of the local
  tape captures; the NTSC tape, the bad tape and the free-running tape were held out and show the same gain.
  Luma 4-class against one fixed set, Rice-coded: VHS 3.52 -> 3.26 b, NTSC 3.04 -> 2.80, bad tape 3.07 ->
  2.83. Chroma (2-4 taps at the ~fs/3 carrier): 1.7-2.5 b against ~3.5 b for neighbour / MED predictors;
  **PAL and NTSC need their own sets** (the PAL set on NTSC: 3.9 b, the NTSC set 1.77 b). Composite (8
  horizontal + 7 taps from the line above, 4 classes): 3.62 b against MED's 4.11.
- **3 and 7:** fitted with the codec's own taps, classifier and edge rules on the study's training sources
  (set 7 on comp-locked at 0.2 and 0.8 and comp-freerun at 0.6); the fitter reproduced set 2 within one
  LSB.
- **8-11:** fitted on 4 frames of a hardware-decoder AVI that shows **colour bars only**: refit on real
  footage before any image uses them (none does).

## Adaptive state and entropy coder

Per lane-line, reset at its start:

| State | Start | Update after each sample (z = that sample's residual) |
|---|---|---|
| `A[c]`, c = 0..3 (one used without KCLASS) | 512 | `A[c] += 16 z - (A[c] >> 3)` (c = this sample's context) |
| `R` (RUN) | 512 | `R += 16 z - (R >> 3)` |
| `Em`, `El` (SWITCH) | 32 | see Prediction |

`A` and `R` are 128 x the running mean of z (bounded by 32,648: 16 bits). Context c = class with KCLASS,
else 0. Rice parameter: `k = clamp(msb(A[c]) - 7, 0, 7)` (msb = index of the highest set bit; equivalently
mean = A >> 7, k = 0 while (2 << k) <= mean). Run group size at a group start: `G = 4 if R < 19, 2 if R <
64, else 1` (mean below 0.15 / 0.5). Measured worse: start 256 / 1024, a threshold at 0.75 x the power of
two.

**Encoder rule** (normative for the size bound; any choice decodes): a block is sent raw exactly when its
coded size (block flag excluded) is greater than 8 x its sample count. Ties code.

## Encoder rules

- REF is set exactly for 2-D predictors. A 2-D line needs the previous line of the same lane with the same
  n, **as the host will have it**: the encoder uses a 1-D predictor (3, 7, 9, 11, or 0 for MED) for the
  first line of each field and for the line after any line it dropped or that might not reach the host.
  The decoder answers `ENOREF` when it lacks the line; the host conceals until the next 1-D line. (araw:
  2-D only after records committed coded without a break (not uncoded, cut or dropped), 1-D restart every 64
  records.)
- Lanes: raw S-Video: Y and C (even / odd bytes of the pair, whichever is Y); composite (decimated): one
  lane; BT.656: Y (even bytes), Cb, Cr (bytes 1 and 3 of each 4).
- The decoder needs n and the chunk's byte length; the length comes from the record.
- Integrity is the USB packet CRC's job: the codec detects impossible codes and truncation, not every bit
  flip (a flipped bit can decode to wrong samples silently, as in any entropy code).

## Block-interleaved lanes

The FPGA codes the lanes of a raw record at once (S-Video: Y and C alternate byte by byte), so it writes
them as **one bitstream with the lanes' blocks interleaved**: lane 0 block 0, lane 1 block 0, lane 0 block
1, lane 1 block 1, ..., each block exactly as in that lane's own bitstream (flag bit, codes or raw bytes),
zero-padded to a byte at the very end only. All lanes have the same n and block code; each has its own
predictor and flags (RUN is not allowed: its groups would need the other lanes' state). Each lane's model
state is its own: a lane decodes the same whether interleaved or not. `marvin_codec_encode_ilv` /
`marvin_codec_decode_ilv`; worst case `marvin_codec_ilv_bound` = ceil(lanes x (8n + blocks) / 8) bytes. A 2-D
lane without its previous line gives ENOREF, but the other lanes still decode (bit lengths do not depend on
predictions).

The lane-line header is replaced by a shared **lane-set header** in the record (4 bytes: both predictors,
block code, flags, n, which byte of the pair is lane 0, lane-set version 3; layout in
[fpga-acap.md](fpga-acap.md#coded-record) and `marvin_acap.h`): 0.037 b/sample at 432 pairs, against 2 x 4
bytes for two lane-lines. Also in `marvin_codec`: headerless bodies (`marvin_codec_encode_body` /
`marvin_codec_decode_body`, `marvin_codec_check_hdr`) and `MARVIN_CODEC_ENC_FORCE_RAW` (encoder only: every block
raw, the coder's escape-only level).

Why not one bitstream per lane: the FPGA would have to stage one lane and copy it behind the other at the
line's end (up to ~450 cycles: with incompressible input the CDC FIFO overflowed), or interleave 64-byte
chunks with a map (built and bit-exact, ~150 LEs more than the EP1C3 has). Host parallelism comes from the
records instead.

## Hardware mapping

`fpga/acap/acap_coder.v` (structure in [fpga-acap.md](fpga-acap.md#coder-structure)): block 32 (block code
1), lanes Y and C (or one composite lane), pass 1 one sample per IFCLK, pass 2 from a 128 x 24 M4K block
buffer, one byte packer. Pass 1 computes p, class, k, z and the coded length and writes `x, z, k` into the
block buffer; pass 2 emits the codes or the raw bytes. Lossless has no feedback except the A / R / E
accumulators, so it pipelines freely and the state never depends on the pass-2 decision.

Fitted in HDL revision 7:

| Configuration | coder LEs (fitted) | image | fits? |
|---|---|---|---|
| **araw: MED (Y, 2-M4K ring) + LS4 PAL and NTSC (C), + one-lane composite** | ~905 (+13) | 2,866 / 2,910, 13 / 13 M4K | yes (shipped) |
| LEFT + LS4 PAL / NTSC in a combined BT.656 + raw image | 766 | 2,882 | yes (superseded) |
| MED + LS4 in the combined image | - | 3,037 | no |

The exponential-decay k is the only Rice adaptation in this format, so it is in every configuration.
Estimated costs of what does not fit (guesses, not synthesised): LS Y 4-class + KCLASS 300-600 LEs more
(+5 % on tape); SWITCH 60-90; RUN 60-90; composite LS 1-D 250-500, 2-D 500-1000 + 2 M4K.

Ladder (measured ratio of the S-Video pair; VHS / worn bars / NTSC / DVD):

| Tier | Y | C | VHS | worn | NTSC | DVD |
|---|---|---|---|---|---|---|
| A | LEFT | LS4 | 2.67x | 3.08x | 3.22x | 3.25x |
| A2 | LS 1-D + KCLASS | LS4 | 2.79x | 3.23x | 3.33x | 3.37x |
| **B (araw)** | MED | LS4 | 2.81x | 3.26x | 3.23x | 4.09x |
| C | LS 2-D + KCLASS | LS4 | 2.96x | 3.42x | 3.44x | 3.70x |
| D | C + SWITCH | LS4 | 2.94x | 3.40x | 3.42x | 4.07x |

Tier B is the cheapest good point (decided 2026-12-18); tier C would cost 300-600 LEs more for +5 %.

## Measurements

`codec_bench` (2 frames per source, every line encoded, decoded with the decoder's own previous output and
compared: 0 mismatches in all 211 configuration runs; tests: 260 k checks incl. 40,000 corrupted inputs
under ASan / UBSan). Bits per sample including headers, block flags and padding; whole lines, block 64.

| Lane | left | MED | MED+K | LS1D | LS1D+K | LS2D | LS2D+K | +RUN | +SWITCH |
|---|---|---|---|---|---|---|---|---|---|
| VHS Y | 3.904 | 3.612 | 3.588 | 3.736 | 3.658 | 3.351 | **3.323** | 3.323 | 3.356 |
| worn bars Y | 3.308 | 3.033 | 3.006 | 3.137 | 3.066 | 2.822 | **2.801** | 2.802 | 2.830 |
| blank tape Y | 3.403 | 3.131 | 3.112 | 3.219 | 3.164 | 2.890 | **2.873** | 2.874 | 2.903 |
| DVD Y | 2.905 | 1.899 | 1.900 | 2.976 | 2.735 | 2.602 | 2.302 | 2.290 | **1.917** |
| bad tape Y (held out) | 3.424 | 3.125 | 3.107 | 3.230 | 3.160 | 2.887 | **2.870** | 2.871 | 2.900 |
| NTSC tape Y (held out) | 3.116 | 3.114 | 3.036 | 3.009 | 2.963 | 2.880 | **2.810** | 2.813 | 2.836 |
| free-run Y (held out) | 3.270 | 2.998 | 2.966 | 3.075 | 2.997 | 2.751 | **2.725** | 2.694 | 2.752 |
| synthetic Y | 3.170 | 3.108 | 3.104 | 3.235 | 3.250 | 3.100 | 3.094 | 3.094 | **3.066** |

| Chroma lane | left | **LS4 (own standard)** | + RUN | other standard's set |
|---|---|---|---|---|
| VHS C | 3.377 | **2.084** | 2.097 | 2.902 |
| worn / good bars C | 3.07 / 5.56 | **1.879 / 2.509** | 1.902 / 2.518 | 2.61 / 5.03 |
| NTSC tape C | 4.229 | **1.847** | 1.892 | 3.859 |
| synthetic C (PAL, saturated) | 6.603 | **3.525** | 3.525 | 6.137 |

Composite (comp-locked): left 4.43, MED 4.19, cvbs-1d + K 3.97, cvbs-2d + K 3.725. BT.656 AVI (bars), left /
MED / 2-D + K / + SWITCH: Y 4.76 / 4.78 / 4.47 / 4.51; Cb 2.89 / 2.02 / 1.80 / 1.77; Cr 2.28 / 1.72 / 1.66 /
1.65.

Verdicts: **KCLASS** helps everywhere (0.01-0.3 b). **SWITCH** is for clean sources (DVD -0.39 b) and costs
~0.03 b on tape. **RUN** is ~0 lossless (it is for near-lossless). **LOCO-I bias cancellation** was measured
worse on every source (+0.05 to +0.2 b after the per-line reset) and dropped (flag bit 3 reserved). Block 64
vs 1024: 0.015 b, the price of a bounded worst case; 128 gains 0.008 b.

**Record length:** short records cost the header and a state reset each. S-Video VHS pair: whole line
(1728 bytes) 2.96x, 864 bytes 2.91x, 432 bytes 2.81x, 216 bytes 2.63x. araw uses 432-pair records with one
shared 4-byte lane-set header (its measured ratios are ~2 % below the whole-line figures); composite
864-pair records code 1.5 % better than 432.

**Material caveat:** the local captures are VHS test content, colour bars, a DVD test disc and a blank tape;
the synthetic source (`codec_synth.h`) is a stand-in, not real video. On it the tape-trained luma sets hold up
(LS 2-D + K 3.09 b vs MED 3.11); saturated wide-band chroma costs ~3.5 b. On hardware with real content araw
measured 2.95-3.03x (S-Video) and ~1.86x offline on real composite ([fpga-acap.md](fpga-acap.md#hardware-results)).

## Decoder speed

Apple M1 Pro, one core, clang -O2, decode only, whole lines:

| Lane / configuration | ns per sample | MS/s |
|---|---|---|
| raw Y, LS 2-D + K | 12.1-13.8 | 72-82 |
| raw Y, + SWITCH | 17-18 | 56 |
| raw C, LS4 | 8.1 (NTSC set 10.2) | 98-124 |
| composite, cvbs-2d + K | 20.4 | 49 |
| BT.656 Y, 2-D + K + SWITCH | 20.7 | 48 |

Needed: S-Video Y and C at 13.5 MS/s each (74 ns per sample per lane). One M1 core does both at ~30 % load.
Phone (**guess**, scaling only): a Cortex-A76/A78 big core is ~2-2.5x slower than an M1 P-core, a Cortex-A55
little core ~5-6x: Y on a big core ~30 ns (2.4x headroom), on a little core ~70-80 ns (none). araw records
decode in parallel across threads (`marvin_rawdec`); not yet measured on a phone
([analog-engine.md](analog-engine.md)).

## Coder A (acap)

The lossless coder of the `acap` image's video lines ([fpga-acap.md](fpga-acap.md#the-line-coder-in-acap),
`fpga/acap/acap_rice.v`); reference encoder and decoder `src/engine/marvin_acapline.{c,h}`. No header: the line
length n is the image's register 21-22 (`line_len`), the coded length is the record's. Every line stands
alone. **Normative:**

- **Input:** the line's bytes in wire order, Cb Y Cr Y ... (byte i is Y if i is odd, Cb if i mod 4 = 0, Cr if
  i mod 4 = 2).
- **Prediction:** pred = the previous byte of the same component in this line, 128 at the line start.
  e = (x - pred) mod 256 as a signed 8-bit value; z = 2e (e >= 0) or -2e - 1 (0..255; in hardware
  `z = {e[6:0], 0} ^ {8{e[7]}}`).
- **State:** two, A_Y and A_C (Cb and Cr together), both 512 at the line start. k = 0 if A < 256, else
  floor(log2 A) - 7, at most 7 (A's top set bit 8 -> 1, ... 14 -> 7).
- **Code** (MSB first): q = z >> k. q < 12: q zeros, a one, the k low bits of z. q >= 12: 12 zeros, then the
  8 bits of z (at most 20 bits).
- **Update:** A += 16 z - (A >> 3), the state of that component (15 bits, never overflows).
- **Stream:** starts at the first payload byte's bit 7 and is padded with zeros to a byte.

A decoder must produce exactly n bytes and use exactly all payload bytes (padding under 8 bits, all zero);
anything else is a damaged line. The worst case is n x 20 bits (every byte an escape).

### Coder A ratios

Measured with the reference encoder (`acap_line_bench.py`, git history under `decode/codec/`) on PAL composite
recorded through the SAA7113 on a 510-USB; the image codes the same bytes. One tape only; not covered: NTSC,
S-Video, worn tapes, tuner snow.

| Input | Ratio | Mean line | Largest line |
|---|---|---|---|
| VHS tape, from 22 s | 2.45x | 587 B | 899 B |
| the same file from 0 s (blue screen, no-signal stretches), every 21st frame | 2.47x, lowest frame 1.90x | 584 B | 909 B |
| test DVD | 3.01x | 479 B | 683 B |
| Gaussian noise, sigma 20 / 40 / 60 | 1.14 / 1.00 / 0.95x | | 1,283 / 1,453 / 1,526 B |
| uniform noise 0-255 | 0.94x | 1,536 B | 1,552 B |

On the worst noise it grows ~7 % over raw. Alternatives measured the same way: one Rice state for all 2.30x
VHS / 2.58x DVD; coder A with a raw fallback per 32 samples 2.43 / 2.97x (larger and needs a block RAM); MED
(2-D) with a raw fallback 2.66 / 3.15x (needs ~3 M4K of line history, which costs more stall time than the
lower rate gains). The single Rice state is the fallback if logic is short.

## Compression study

The study (2026-12-17, before any HDL; host-side, 2 frames per source; LE counts estimated) chose the
codec's layers. Its key results:

| Mode | Lossless, simple | Lossless, best layers | NEAR = 1 (+-1 code) |
|---|---|---|---|
| Raw S-Video, tape (VHS, bars, blank tape) | 2.8-3.2x | 3.0-3.5x (~8-9 MB/s) | 5.3-6.5x |
| Raw S-Video, clean DVD | 4.2x | similar (with SWITCH) | 6.1x |
| Raw composite (13.5 MS/s) | 1.8-1.9x | 2.0-2.2x | 2.8-3.4x |
| BT.656 / YUY2 | 2.3-2.5x | 2.6-3.0x | 3.3-4.3x |

- **The ceiling is close:** VHS luma is noise-limited at ~3.1 bits/sample (JPEG-XL effort 9: 3.16; the
  heaviest model with an ideal arithmetic coder 3.10-3.13). Tape chroma ~1.6-1.9 b, composite ~3.5 b. Even
  a blank tape compresses (2.5x on Y: the anti-alias filter colours the noise).
- **The data:** tape luma noise sigma ~1.8-2.2 codes, lag-1 autocorrelation ~0.75; the line above helps
  5-10 % on VHS (tape jitter) and up to 2x on clean DVD. Chroma is a narrowband carrier at ~fs/3, where an
  LPC-style predictor pays off; the line above adds nothing on tape. An integer predictor needs its
  residual centred: a biased one with the right entropy (2.53 b) cost 3.26 b under Rice.
- **Verdicts:** activity-classified LS predictor for Y: best win (-0.20 to -0.25 b). Exponential-decay Rice
  k instead of a 32-sample window: -0.04 to -0.13 b, fewer LEs: taken. Rice quotient cap 12 instead of 24:
  < 0.01 b, smaller packer: taken. Run mode: ~0 lossless, needed only for near-lossless. MED / LS switch:
  only for clean sources. k per class: -0.01 to -0.06 b, optional. **Rejected:** chroma amplitude classes,
  long chroma predictors, NLMS / LMS cascades, arithmetic coding / rANS / tANS (-0.06 to -0.13 b for
  600-1000+ LEs; ANS needs reverse-order coding), phase-tracked chroma (worse: tape chroma is not a
  stable-phase sinusoid), Y <-> C cross prediction (0 b), sync / blanking templates.
- **DV / HDV: no compression in the FPGA** (xz -9 gets 1.23x on a simple DV test file; ~3.6 MB/s anyway).
- **Near-lossless** (JPEG-LS NEAR, closed loop, max error exactly +-NEAR): NEAR = 1 adds ~0.82 codes RMS
  (far below tape noise) and beats dropping to 7 bits (same +-1 error, saves less). Not implemented: NEAR is
  reserved in the header (version 1: 0). If added: quantise `q = sign(r)((|r| + NEAR) / (2 NEAR + 1))` with a
  multiply-shift, predict from the reconstruction, send reconstructed values in raw blocks, update the state
  from `quant(rec - p)`. Check sync edges and burst phase with a software decoder first.

## Open

- **BT.656 sets 8-11** are trained on colour bars only: refit on real footage before any image uses them.
- **Composite predictor:** ids 12-14 are free for a cheap composite predictor (e.g. `med(x1, x3, x4)`,
  ~20-30 LEs estimated) if an image ever has room.
- Decoder speed on a phone: not measured.
