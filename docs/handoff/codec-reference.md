# Lossless line codec for the acap image: reference model and bitstream (format version 1)

Date: 2026-12-18 (prepared offline, no device). Turns [compression-study.md](compression-study.md) into
a bit-exact codec: the **golden model** for the FPGA coder in acap and the **decoder** every host app
uses. Code: `src/engine/pin_codec.{c,h}` (in `pinnacle_engine_pure`, test `tests/engine/test_pin_codec.c`);
tools: `decode/codec/` (bench, fitter, golden-vector trace; [README](../../decode/codec/README.md)).
Everything in sections 2-5 and 10 is normative: `pin_codec.c` and this text must agree, and the
golden-vector test fails when the bytes change. Guesses are marked **(guess)**.

**Status 2026-12-18 (evening): implemented in the FPGA** (`fpga/acap/acap_coder.v`, image `araw`,
MED + LS4, bit-exact with this model, [acap-image.md](acap-image.md) section 6): the acap raw records carry the lanes as headerless
bodies with their blocks interleaved in one bitstream (section 10). Layer measured in LEs: section 6.

## 1. Summary

- **Unit: one lane-line** = 1..4095 8-bit samples of one channel (S-Video Y, S-Video C, composite,
  BT.656 Y / Cb / Cr) of one line or line segment. It plugs into any record format: the coder sees
  only "here is a line of samples (and the previous one of the same lane)". All adaptive state
  resets at every lane-line. 1-D lines depend on nothing; 2-D lines also read the previous line of
  the same lane, so lanes (Y, C) and fields decode on independent threads.
- **Layers, each a header bit or predictor id, so the FPGA can drop any of them:** predictor (LEFT,
  MED, fixed integer least-squares sets with 4 activity classes), context (Rice mean per class),
  SWITCH (per-sample MED / LS choice, for clean sources), RUN (zero groups as one bit), entropy
  (adaptive Rice with exponential-decay mean, quotient cap with an 8-bit escape) and a **per-block
  raw escape** (64-sample blocks by default) that bounds every line at `4 + ceil((8n + blocks)/8)`
  bytes, i.e. raw + 0.2 % + 4 bytes. Integer only, no division, bounded state.
- **Measured** (2 frames per source, whole lines, every line round-tripped exactly: 211 configuration
  runs, 0 mismatches; tests: 260 k checks incl. 40 000 corrupted inputs under ASan/UBSan, 0 failures):

| Source (raw S-Video, Y + C pair, raw = 16 bits) | recommended (LS 2-D + k/class on Y, LS4 on C) |
|---|---|
| VHS `vhs.u8` | 3.32 + 2.08 = 5.41 b: **2.96x**, 9.1 MB/s |
| worn bars / good bars / blank tape | 3.42x / 2.98x / 3.38x |
| held out: bad tape / NTSC tape / free-run tape | 3.36x / 3.44x / 3.52x |
| clean DVD | 3.70x (4.07x with SWITCH) |
| composite (13.5 MS/s, 1 lane) | 3.72 b: 2.15x, 6.3 MB/s |
| BT.656 (hardware-decoder AVI: colour bars only) | 6.22 b/pixel: 2.57x, 8.0 MB/s of active PAL |
| synthetic natural-ish (not footage, section 7.3) | raw pair 2.42x, BT.656 2.65x |

  About 3 % below the study's continuous-lane figures (5.26 b for VHS): the 4-byte header per line
  (0.037 b/sample), the block flags (0.016 b) and the per-line reset (about 0.03 b). **Cutting lines
  into acap's 360-byte segments costs another 9 %** (section 7.2): the codec works on segments, but
  whole lines are better.
- **Decoder** (this Mac, Apple M1 Pro, one core): 12-14 ns per sample for Y (LS 2-D), 8 ns for C,
  i.e. one core does Y + C of raw S-Video (27 MS/s) at about 30 % load. Phone estimate in section 8.

## 2. Lane-line format

```
byte 0     b7:4 format version (1)             b3:0 predictor id (section 3)
byte 1     b7:5 block code E                   b4:0 flags
           flags: b0 REF (2-D: reads the previous line of this lane; must be 1 exactly when the
                     predictor is 2-D), b1 KCLASS, b2 RUN, b3 reserved (0), b4 SWITCH
                     (only with a 2-D least-squares predictor)
           E = 0..6: blocks of B = 16 << E samples (default E = 2: 64); E = 7: raw line
byte 2-3   u16 LE: b11:0 n (1..4095 samples), b13:12 NEAR (0 in version 1), b15:14 0
byte 4..   E = 7: the n samples verbatim. Otherwise the bitstream (below), zero-padded to a byte.
```

A decoder rejects any other version, a set reserved bit, NEAR != 0, n = 0, a reserved predictor id
(12-15), REF inconsistent with the predictor, or SWITCH where it is not allowed. With E = 7 the
predictor and flags are informative only.

**Bitstream** (bits MSB first within each byte; fields written MSB first). The line is cut into
blocks of B samples from sample 0 (the last block may be shorter). Each block:

```
1 bit   0 = coded block, 1 = raw block
raw:    m x 8 bits, the m samples of the block
coded:  the block's samples in order, each as one Rice code (below), except with RUN: at every
        position where a group may start, g = G(R) clipped to the samples left in the block; if g > 1,
        1 bit: 0 = all g residuals are zero (no further bits for them), 1 = the g samples follow as
        Rice codes. g = 1: one Rice code.
```

**Rice code** of z (0..255) with parameter k (0..7): q = z >> k. If q < 12: q zero bits, a one bit,
then the k low bits of z. Otherwise (escape): 12 zero bits, then z in 8 bits. A code longer than 20
bits never occurs; a decoded z > 255 is a corrupt stream.

The model state (section 4) advances on every sample the same way whether the block is coded or raw:
in a raw block the decoder still computes the prediction and the residual of each sample to update
the state. So an encoder decides coded / raw per block after the fact, and the decoder's state never
depends on that decision.

## 3. Prediction

Positions `i = 0..n-1`. `x[i]` = sample i of this line, `a[j]` = sample j of the previous line of
the lane (2-D only; same n required). Out-of-range samples:

- current line, `x[i-k]` with `i-k < 0`: `a[0]` for 2-D lines, `128` for 1-D lines;
- previous line, `a[j]` with `j < 0` or `j >= n`: `a[0]` resp. `a[n-1]` (replicated edge).

Notation: `x1 = x[i-1]`, `x2 = x[i-2]`, ... ; `aL = a[i-1]`, `a0 = a[i]`, `aR = a[i+1]`.

**Classifier** (picks the weight set and, with KCLASS, the Rice context):

- ACT2D: `d = |x1-x2| + |x2-x3| + |a0-aR| + |a0-aL|`, thresholds 8 / 13 / 24;
- ACT1D: `d = |x1-x2| + |x2-x3| + |x3-x4|`, thresholds 6 / 10 / 18;
- class = 0 if d < t0, 1 if d < t1, 2 if d < t2, else 3. NONE: class 0.

**Predictors:** LEFT `p = x1`. MED `p = med(x1, a0, aL)` (LOCO-I: `aL >= max(x1,a0)` gives
`min(x1,a0)`, `aL <= min` gives `max`, else `x1 + a0 - aL`). Least squares (LS), with the class's
weights `w[t]` (integers, unit `2^-sh`) on taps `v[t]`:

```
ref = x1 (or 128 where the table says so)
s   = sum_t w[t] * (v[t] - ref)                 (signed, fits 16 bits)
p   = ref + floor((s + 2^(sh-1)) / 2^sh)        (arithmetic shift)
```

**SWITCH** (2-D LS sets only): `pm` = MED, `pl` = LS; trackers `Em`, `El` start at 32 each line;
use `pl` if `El <= Em`, else `pm`; after the sample: `Em += |x - pm| - (Em >> 3)`,
`El += |x - clip(pl)| - (El >> 3)` (plain absolute differences).

Finally `p = clip(p, 0, 255)`, `e = ((x - p + 128) mod 256) - 128`, `z = 2e` (e >= 0) or `-2e - 1`.
The decoder inverts: `e` from z, `x = (p + e) mod 256`.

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

Weights (class 0..3, one row per class; see `g_sets` in `pin_codec.c`):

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

Origins: 2, 4, 5, 6 are the compression study's sets (fable exp4); 3 and 7 fitted with
`decode/codec/codec_fit` on the study's training sources (rawcap Y / composite; the fitter reproduces
the study's set 2 within one LSB); 8-11 fitted on 4 frames of the hardware-decoder AVI, which shows
**colour bars only**: they must be refitted on real footage before the format is frozen (section 9).

## 4. Adaptive state and entropy coder

Per lane-line, reset at its start:

| State | Start | Update after each sample (z = that sample's residual) |
|---|---|---|
| `A[c]`, c = 0..3 (one used without KCLASS) | 512 | `A[c] += 16 z - (A[c] >> 3)` (c = this sample's context) |
| `R` (RUN) | 512 | `R += 16 z - (R >> 3)` |
| `Em`, `El` (SWITCH) | 32 | section 3 |

`A` and `R` are 128 x the running mean of z (bounded by 32 648: 16 bits). Context c = class with
KCLASS, else 0. Rice parameter: `k = clamp(msb(A[c]) - 7, 0, 7)` (msb = index of the highest set bit;
equivalently mean = A >> 7, k = 0 while (2 << k) <= mean). Run group size at a group start:
`G = 4 if R < 19, 2 if R < 64, else 1` (mean below 0.15 / 0.5). Measured alternatives that were worse:
start 256 / 1024, a threshold at 0.75 x the power of two.

**Encoder rule (normative for the size bound, any choice decodes):** a block is sent raw exactly when
its coded size (block flag excluded) is greater than 8 x its sample count. Ties code.

## 5. Encoder obligations, record-level rules

- REF is set exactly for 2-D predictors. A 2-D line needs the previous line of the same lane with the
  same n, **as the host will have it**: the encoder must use a 1-D predictor (3, 7, 9, 11, or 0 for
  MED) for the first line of each field, and for the line after any line it dropped or that might not
  reach the host (FIFO overflow is known at the writer). The decoder answers `ENOREF` when it lacks
  the line; the host then conceals until the next 1-D line (at the latest the next field).
- Lanes: raw S-Video: Y and C (even / odd bytes of the pair, whichever is Y); composite (decimated):
  one lane; BT.656: Y (even bytes), Cb, Cr (bytes 1 and 3 of each 4). Each lane its own lane-line.
- The decoder needs n and the chunk's byte length; the length comes from the record. To put several
  lanes in one record (proposal for acap's record type 5, the acap image doc owns it): after acap's
  side-info bytes, one u16 LE coded length per lane except the last, then the lane-lines back to back.
- Integrity is the USB packet CRC's job: the codec detects impossible codes and truncation but not
  every bit flip (a flipped bit can decode to wrong samples silently, as in any entropy code).

## 6. Hardware mapping (for `acap_coder.v`)

**Built and measured (2026-12-18), Quartus 11.0** (details in [acap-image.md](acap-image.md) sections
6-7). Block 32 (block code 1), two lanes (S-Video Y, C), pass 1 one sample per IFCLK, pass 2 from a
128 x 24 M4K block buffer, one byte packer. **Since the evening of 2026-12-18 the coder lives in its
own image `araw`** (raw capture + audio + coder; owner: raw mode moved out of acap to make room for
MED):

| Coder configuration | coder LEs (fitted) | image total | fits? |
|---|---|---|---|
| **araw: MED (Y, ring 2 M4K) + LS4 PAL and NTSC (C) = tier B, "layers 0 + 1"** | 905 | **2,690 / 2,910 (92 %), 13 / 13 M4K** | **yes** |
| in the combined BT.656 + raw image: LEFT + LS4 PAL / NTSC | 766 | 2,882 | yes (superseded) |
| combined image: MED + LS4 PAL / NTSC | - | 3,037 | no (127 over) |

The estimates below were about right for the coder (tier B ~ 900 LEs here); what was optimistic is
the free space (the fitter packs the rest of acap from 2,295 down to ~2,120 LEs under pressure, which
is what lets the default in). The study's "layer 1" (exponential-decay k) is the only Rice adaptation
in this format, so it is in every configuration; "MED" is what does not fit.

The encoder is two passes over a block: pass 1 (one sample per clock per lane, pipelined; lossless
has no feedback except the A / R / E accumulators, one add-and-shift per sample) computes p, class,
k, z, the run group size and the coded length, and writes `x, z, k` (19 bits) into a block buffer;
pass 2 reads the block back and emits either the codes or the raw bytes. The state never depends on
the pass-2 decision, so pass 1 never stalls. Line buffer for 2-D: the previous line of the lane
(raw S-Video Y: 864 bytes = 2 M4K); C needs none.

**Size estimate per layer, Cyclone I EP1C3 (2,910 LE, 13 M4K, no multipliers, no LUT RAM).
All (guess): nothing synthesised; operator widths as above, constant weights as shift-adds.**

| Layer | LE (guess) | M4K | Why |
|---|---|---|---|
| Base: LEFT, residual + zigzag, A + k, Rice length / code, escape, block cost + raw decision, header | 250-300 per lane | 1 (block ping-pong, 2 x 64 x 19 bit; two lanes may need 2) | 15-bit accumulator, 8-bit barrel shift, 11-bit cost counter |
| Bit packer (variable length <= 20 bit into the FIFO, header length back-patch) | 150-200, shared by all lanes | 0 | 20-to-32 bit barrel shifter dominates; output rate is ~9 MB/s, so one packer serves all lanes |
| C: LS4 PAL + NTSC (constant weights, mode bit) | 120-200 | 0 | 4 taps x 2 sets, <= 2 adders each, 3 adder tree |
| 2-D: line buffer + MED | 60-90 | 2 | MED = 2 compares + adder; addressing |
| Classifier ACT2D (or ACT1D) | 100-130 | 0 | 4 abs differences, adder tree, 3 compares |
| KCLASS (4 accumulators instead of 1) | 50-70 | 0 | 3 more 15-bit A registers + mux |
| LS Y 4-class (6 taps, 5-bit class weights) | 250-400 (half if time-shared over 2 clocks) | 0 | 6 small 9x5 multipliers in LEs or 4 constant variants + mux, 6-input adder tree |
| SWITCH | 60-90 (with MED already there) | 0 | two 12-bit trackers, compare, mux |
| RUN | 60-90 | 0 | R accumulator, group zero test in pass 2, one flag bit |
| BT.656 sets (8-11) in the same LS engine | +30-60 | 0 | wider weight table (8 entries per tap) |
| composite 2-D (14 taps, 7-bit weights) | 500-1000 | 2 | too big next to S-Video; 1-D (7 taps) 250-500 |

Ladder (VHS / worn bars / NTSC / DVD, measured ratio of the pair; LE for Y + C, guess):

| Tier | Y | C | M4K | LE (guess) | VHS | worn | NTSC | DVD |
|---|---|---|---|---|---|---|---|---|
| A | LEFT | LS4 | 1-2 | 700-900 | 2.67x | 3.08x | 3.22x | 3.25x |
| A2 | LS 1-D + k/class | LS4 | 1-2 | 1,100-1,400 | 2.79x | 3.23x | 3.33x | 3.37x |
| B | MED | LS4 | 3-4 | 800-1,000 | 2.81x | 3.26x | 3.23x | 4.09x |
| **C (rec.)** | LS 2-D + k/class | LS4 | 3-4 | 1,200-1,600 | **2.96x** | **3.42x** | **3.44x** | 3.70x |
| D | C + SWITCH | LS4 | 3-4 | 1,300-1,700 | 2.94x | 3.40x | 3.42x | 4.07x |

Tier B (MED) is the cheapest good point; tier C costs 300-600 LE more for +5 %. Whether any of this
fits depends on acap's leftover LEs (unknown until the acap fit, [acap-image.md](acap-image.md) §7).

## 7. Measurements

Tool: `decode/codec/codec_bench` (README). 2 frames per source at the study's positions; every line
encoded, decoded with the decoder's own previous output as reference, and compared (0 mismatches in
all 211 configuration runs). Bits per sample including headers, block flags and padding.

### 7.1 Layer combinations (bits per sample, whole lines, block 64)

| Lane | left | MED | MED+K | LS1D | LS1D+K | LS2D | **LS2D+K** | +RUN | +SWITCH | block 32 / 128 / 1024 |
|---|---|---|---|---|---|---|---|---|---|---|
| VHS Y | 3.904 | 3.612 | 3.588 | 3.736 | 3.658 | 3.351 | **3.323** | 3.323 | 3.356 | 3.339 / 3.315 / 3.308 |
| worn bars Y | 3.308 | 3.033 | 3.006 | 3.137 | 3.066 | 2.822 | **2.801** | 2.802 | 2.830 | |
| blank tape Y | 3.403 | 3.131 | 3.112 | 3.219 | 3.164 | 2.890 | **2.873** | 2.874 | 2.903 | |
| DVD Y | 2.905 | 1.899 | 1.900 | 2.976 | 2.735 | 2.602 | 2.302 | 2.290 | **1.917** | |
| bad tape Y (held out) | 3.424 | 3.125 | 3.107 | 3.230 | 3.160 | 2.887 | **2.870** | 2.871 | 2.900 | |
| NTSC tape Y (held out) | 3.116 | 3.114 | 3.036 | 3.009 | 2.963 | 2.880 | **2.810** | 2.813 | 2.836 | |
| free-run Y (held out) | 3.270 | 2.998 | 2.966 | 3.075 | 2.997 | 2.751 | **2.725** | 2.694 | 2.752 | |
| synthetic Y | 3.170 | 3.108 | 3.104 | 3.235 | 3.250 | 3.100 | 3.094 | 3.094 | **3.066** | 3.109 / 3.086 / 3.079 |

| Chroma lane | left | **LS4 (own standard)** | + RUN | other standard's set |
|---|---|---|---|---|
| VHS C | 3.377 | **2.084** | 2.097 | 2.902 |
| worn / good bars C | 3.07 / 5.56 | **1.879 / 2.509** | 1.902 / 2.518 | 2.61 / 5.03 |
| NTSC tape C | 4.229 | **1.847** | 1.892 | 3.859 |
| synthetic C (PAL, saturated, section 7.3) | 6.603 | **3.525** | 3.525 | 6.137 |

Composite (comp-locked): left 4.43, MED 4.19, cvbs-1d + K 3.97, cvbs-2d 3.73, + K **3.725**.
BT.656 AVI (bars), left / MED / 2-D + K / + SWITCH: Y 4.76 / 4.78 / 4.47 / 4.51; Cb 2.89 / 2.02 /
1.80 / 1.77; Cr 2.28 / 1.72 / 1.66 / 1.65 b. Synthetic BT.656: Y MED 3.11, 2-D + K 3.23, + SWITCH 3.15.

Verdicts: **KCLASS** helps everywhere (0.01-0.3 b). **SWITCH** is for clean sources (DVD -0.39 b,
synthetic -0.03 to -0.17 b) and costs ~0.03 b on tape: a per-line header bit, so the host (or an
auto rule) can set it per source. **RUN** is ~0 lossless (it is for near-lossless later): -0.03 b on the free-run
tape's Y, +0.01 to +0.045 b on chroma. **LOCO-I bias cancellation** was implemented and measured: worse on every
source (+0.05 to +0.2 b, it chases noise after the per-line reset), so it was dropped (bit 3 reserved).
Block 64 vs 1024: 0.015 b, the price of a bounded worst case with one M4K of buffer.

### 7.2 Segment length (acap `seg_len`, the line record cut into segments, each lane its share)

| Segment | raw S-Video VHS pair | BT.656 AVI | synthetic BT.656 |
|---|---|---|---|
| whole line (1728 / 1440 bytes) | 2.96x | 2.57x | 2.65x |
| 864 / 720 bytes | 2.91x | 2.49x | 2.59x |
| 432 / 360 bytes (acap default 360) | 2.81x | 2.35x | 2.46x |
| 216 / 180 bytes | 2.63x | 2.11x | - |

Short segments cost the 4-byte header per lane chunk and a state reset each. Suggestion for acap:
code whole lines (records of up to ~1.5 KB, worst case raw + 0.2 %), and write the record length at
commit (the FIFO is a RAM: reserve the header, write the payload, patch the length, then publish), so
no staging buffer is needed; or at least `seg_len` >= 720.

### 7.3 Natural footage caveat

No natural footage exists locally: the captures are VHS test content, colour bars, a DVD test disc
and a blank tape, and the AVIs are colour bars too. The **synthetic** source (`codec_synth.h`:
octaves of value noise + soft shapes, VHS-like band limits, AR(1) noise sigma ~2, PAL-modulated chroma
with burst; BT.656 planes) is a stand-in, not a measurement of real video. It says: the tape-trained
luma sets hold up (LS 2-D + K 3.09 b vs MED 3.11), the BT.656 sets trained on bars do not (2-D + K
worse than MED: refit), and saturated, wide-band chroma costs ~3.5 b (the study saw the same on good
bars). **Repeat on real footage before freezing:** `codec_bench` on a rawcap / BT.656 recording of a
film, then `codec_fit` for the sets that lose.

## 8. Decoder speed

Measured on this Mac (Apple M1 Pro, one core, clang -O2, best of 3, decode only, whole lines):

| Lane / configuration | ns per sample | MS/s |
|---|---|---|
| raw Y, LS 2-D + K (rec.) | 12.1-13.8 | 72-82 |
| raw Y, + SWITCH | 17-18 | 56 |
| raw C, LS4 | 8.1 (NTSC set 10.2) | 98-124 |
| composite, cvbs-2d + K | 20.4 | 49 |
| BT.656 Y, 2-D + K + SWITCH | 20.7 | 48 |
| BT.656 Cb / Cr, 2-D + K + SWITCH | 13-14 | 72-75 |

Needed: raw S-Video Y and C at 13.5 MS/s each (27 MS/s), i.e. 74 ns per sample per lane thread.
This Mac: 5.4x headroom on Y, 9x on C (one core does both at ~30 % load).

Phone, **(guess)**, scaling by a factor for scalar, branchy integer code: Cortex-A76/A78-class big
core about 2-2.5x slower than an M1 Pro P-core, Cortex-A55 little core about 5-6x slower. Then Y on a
big core ~30 ns (2.4x headroom), on a little core ~70-80 ns (no headroom). With Y and C on two
threads a mid-range phone's big cores are enough; on little cores only, decode Y fields in parallel
(the first line of each field is 1-D, so fields are independent: 4+ threads). Measure on a phone
before freezing (owner's note 8.5): build `codec_bench` with the NDK and run with `-s synth` (needs no
captures).

## 9. Open decisions for the owner

1. **Segments vs whole lines** (section 7.2): 360-byte segments lose ~9 % of the ratio. Whole-line
   records with a back-patched length are the better trade if acap's FIFO allows it. **Done** in acap v2
   (BT.656: one record per line; raw: 432-pair records, 864 possible with the coder on).
2. **Header size:** 4 bytes per lane-line cost 0.037 b/sample (1 %). A shared per-record header (or
   n implied by the mode) could save most of it; kept self-describing for now.
3. **BT.656 weights:** sets 8-11 are trained on colour bars only. Refit on real footage (or use MED +
   SWITCH, which needs no trained weights for Y) before freezing.
4. **Default block size:** 64 (one M4K ping-pong per lane). 128 gains 0.008 b and needs 2 M4K.
5. **Tier** (section 6): **decided 2026-12-18: tier B (MED + LS4) in a raw-only image `araw`** (220 LEs
   left there, no M4K). Layer 2 (LS Y 4-class + KCLASS, +5 % on tape) would need ~300 more LEs and the
   KCLASS state: not now.
6. **NEAR (near-lossless)** is reserved in the header, not implemented. If added: quantise
   `q = sign(r)((|r| + NEAR) / (2 NEAR + 1))` with a multiply-shift (|r| <= 255), predict from the
   reconstruction, send **reconstructed** values in raw blocks, and update the state from
   `quant(rec - p)` so raw and coded blocks advance it identically. RUN exists for it.
7. **Where the codec runs on the host:** in `pinnacle_engine_pure` now (no API yet). A record-level
   wrapper (record type 5 -> lanes -> threads) belongs next to acap's host record parser.

## 10. Block-interleaved lanes (acap coded raw records)

The FPGA codes the lanes of a raw record at once (S-Video pairs: Y and C alternate byte by byte), so
it writes them as **one bitstream with the lanes' blocks interleaved**: lane 0 block 0, lane 1 block 0,
lane 0 block 1, lane 1 block 1, ..., each block exactly as in that lane's own bitstream (section 2:
flag bit, codes or raw bytes), zero-padded to a byte at the very end only. All lanes have the same n
and block code; each has its own predictor and flags (RUN is not allowed: its groups would need the
other lanes' state). Each lane's model state is its own, as in section 4: a lane decodes the same
whether it is interleaved or not. `pin_codec_encode_ilv` / `pin_codec_decode_ilv`; worst case
`pin_codec_ilv_bound` = ceil(lanes x (8n + blocks) / 8) bytes. A 2-D lane without its previous line
gives ENOREF, but the other lanes still decode (bit lengths do not depend on predictions).

The lane-line header (section 2) is replaced by a shared lane-set header in the record (acap: 4 bytes:
both predictors, block code, flags, n, which byte of the pair is lane 0, version 3; `pin_acap.h`).
Measured: 4 bytes per 432-pair record = 0.037 b/sample, against 2 x 4 for two lane-lines.

Why not one bitstream per lane (independent lanes inside a record): the coder would have to stage
one lane and copy it behind the other when the line ends (up to ~450 cycles: with incompressible
input the CDC FIFO overflowed, every record LOST), or interleave 64-byte chunks with a map (built and
bit-exact, but ~150 LEs more, which the EP1C3 does not have). Host parallelism comes from the records
instead: a record depends on others only through a 2-D lane 0 (the coder restarts 1-D every 64
records), and lanes within a record are one thread (~8-14 ns per sample on an M1 core, section 8).

Also new in `pin_codec`: headerless bodies (`pin_codec_encode_body` / `pin_codec_decode_body`,
`pin_codec_check_hdr`) and `PIN_CODEC_ENC_FORCE_RAW` (encoder only: every block raw, the coder's
escape-only bring-up step). The golden vector is unchanged.
