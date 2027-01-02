# ycdecode (marvindecode)

The software decoder for MarvinCapture's raw analog capture (rawcap FPGA design, SAA7113 in ADC
bypass, horizontal PLL closed: line-locked). Rust (nightly, `rust-toolchain.toml`), built as a
shared library (`marvindecode`) that MarvinCapture loads at run time, one build per CPU level
(x86-64-v2 / v3; aarch64), plus the `ycdec` command-line tool.

What it does (src/decoder.rs has the details):

- **Line TBC on top of the line-locked clock.** The SAA7113's PLL keeps lines close to 864 samples;
  every line's 0H is measured to a fraction of a sample near the flywheel's prediction and the line
  is resampled (8-tap windowed sinc) onto the 864 grid. A VHS head switch (the time base jumps by
  ~150 samples, then the PLL settles with lines ~877 long for a dozen lines) is followed: a wide
  search after a miss, a jump starts the next line at its edge.
- **Field and frame timing.** Broad pulses give the vertical sync and the field; without them the
  fields coast at 312 / 313 lines and frames keep coming, each once, with the pair position it
  starts at. Repeats fill gaps of whole frames; a part of a frame (under half) is dropped. The audio's
  clock is derived from the same LLC; the capture engine fits it to the frame starts.
  A VCR's still picture (also one recorded onto another tape) has other field lengths (measured: 314 and
  314 lines): counted at 312 / 313 the picture slid by the difference and jumped back. Where the vertical
  syncs give both fields the same lengths three times in a row, measured in time, the counter takes them
  (`learn_field_len`), and the standard's again the same way. Test capture: `decode/captures/slv-e730-paused`.
- **PAL S-Video chroma.** Demodulated in raw sample time, not in the TBC'd grid: a VCR's colour
  carrier is crystal-stable and the line-locked clock follows the tape only slowly, so the burst is
  steady there, while in the grid every line's timing error (0.1 sample = 12 degrees) becomes hue
  noise. Phase from every burst (tapes wander tens of degrees over a few lines), ramped across the
  line from the next line's burst, frequency tracked slowly; only the baseband U/V gets the TBC.
  V switch from the burst swing, U/V low-pass, PAL delay line, ACC, colour killer.
- **Levels and gain feedback.** Luma scaled from the sync amplitude; the decoder asks for front-end
  gain steps (`gain_step_db10`) when sync tips or white peaks clip.

- **Threads.** The serial part (sync, flywheel, fields, the burst PLL, levels: `src/decoder.rs`)
  runs on the caller's thread and turns each picture line into a job (`src/render.rs`: line start
  and step, oscillator phase and frequency, burst phase and ramp, V switch, scale factors, a copy of
  its raw samples). Chunks of 24 lines go to worker threads (`src/pipeline.rs`), which demodulate,
  resample, filter and pack them; the rows are put back in order into the frame. The delay line's
  previous line comes along with a chunk's first line. Threads: the cores but one, at most 8
  (`Config::threads`, `MARVINDECODE_THREADS`, `ycdec --threads N`; 1 = everything on the caller's
  thread). Frames come out later than the input that completes them by up to the threads' queue
  (3 x threads + 2 pieces: S-Video 24 lines a piece, about a frame; composite one field a piece, up
  to 13 frames with 8 threads, when the input comes faster than real time: a replay, a backlog);
  `wait_one()` (C: `mcd_wait`, decoder ABI 4) waits for the oldest piece and takes the frames it
  finishes, without handing out partial work (the app's slots wait with it: docs/reference/analog-engine.md
  "Keeping up"); `flush()` (C: `mcd_push` with length 0) waits for the rest at the end of a stream.
  Any thread count gives the same bytes.
- **SIMD.** The kernels use eight f32 lanes (`src/lanes.rs`: NEON, SSE2 or AVX via `core::arch`,
  no fused multiply-add, so a lane computes exactly what scalar code does): the 8-tap sinc runs
  eight outputs at once where their windows are consecutive (nearly always, the TBC step is close
  to 1), the chroma LPF on even / odd split samples, the oscillators and the U/V rotation by
  recurrence (no per-sample `sin_cos`). Luma is bit-identical to the scalar decoder of 5327c04 /
  ece0c30; U / V differ by one code in about one sample in a million (the recurrences). No nightly
  feature is used; x86-64-v2 / v3 builds give the same bytes as aarch64.

**Composite (PAL)** (`src/composite.rs`; input one byte a sample, araw's decimated records;
`--composite`, `--composite-pairs` for old rawcap files with both bytes equal). Per field: the
composite resampled onto the line-locked grid, the burst phase per line, then, if the carrier is
coherent with the lines (broadcast, camera, DVD: the bursts follow the 283.7516-cycle advance),
Transform PAL 2-D separation (32x16 FFT tiles, 50 % overlap; an idea from ld-decode / tbc-tools'
transformpal2d, re-implemented) and demodulation on the grid; else (a tape: the colour carrier is
not locked to the lines) the raw-time demodulator of the S-Video path and the tape comb below. Luma
= composite - chroma. `--sep 1d` / `MCD_SEP_1D` forces the band-pass (and the delay line).

**Burst TBC and the 3-D comb** (stable sources; `composite.rs`; 2026-12-20). On a source whose
carrier is locked to its lines each line's burst phase against its neighbours' (+-8 lines) is its
own timing error, measured to a few thousandths of a sample (the sync edge gives a few hundredths):
the line is resampled again that much moved, and with the mean length of the lines around (the
measured 0H-to-0H length is +-1e-4 noisy: 0.08 samples at the line's end). (ld-decode refines its
line starts from the burst the same way.) Transform PAL 2-D alone gains from it (synthetic composite:
bars luma 42.9 -> 43.7 dB, xlum 0.89 -> 0.65, edges 32.1 -> 32.4, real 39.0 -> 39.1).
Then the 3-D comb (the default; `--sep 2d` / `MCD_SEP_2D` turns it off): PAL's carrier is inverted
on the same line two frames on (1250 x 283.7516 = 354691.5 cycles, same V switch), so on a still
picture chroma = (this - two frames ago) / 2 exactly, at full resolution in every direction. The
history row is first moved onto this one by what the bursts say beyond the half turn. Motion: |this
- four frames ago| (in phase again) and |box(this - two frames ago)| (twice the chroma, nothing
below the chroma band: luma that changed between the two frames the comb takes), boxes of 9 samples
(2.96 carrier cycles) and 3 lines; 3-D below 1.1 x, 2-D above 2.9 x the same difference measured
in each field's blanking (the noise). Only past fields: no latency; the workers share the last
fields' grids (kept while a field handed out later may need them: any thread count gives the same
bytes), a history starts again where sync was lost or the field timing moved. tbc-tools'
transformpal3d (and vapoursynth-composite's transform3d) separate in a 3-D FFT over 8 fields
centred on the output, which needs the fields after it too; this is the classic frame comb with
motion detection, our own code. Measured (synthetic composite, 500 frames, noise 1 code; 2-D with
the burst TBC -> 3-D): zone plate cross-colour 8.03 -> 2.33, its chroma PSNR 33.1 -> 42.0 dB,
edges luma 32.4 -> 34.3 dB (xlum 4.31 -> 3.70), real 39.1 -> 39.5, burst chroma 50.1 -> 52.5, bars
43.70 -> 43.75; a panning photo (1.5 px and 0.5 line a frame) the same as 2-D (40.26 dB). Speed
(Ryzen 9 5950X, machine ~45 % busy with other work): composite 2-D 0.7x real time on one thread,
4.6x on 8; 3-D 0.6x / 3.7x. Memory: the kept grids, ~1 MB a field (36 MB with 8 threads).

**Tape comb** (`composite.rs`, `tape_comb`; 2026-12-20). On a tape no fixed comb works: the carrier's
phase from line to line is whatever the tape did. But each line's demodulation phase theta_k(x) is
known (raw-time oscillator + the burst's phase and ramp), and luma sits on the TBC grid, so a line
demodulates to u_k = U - Im(H b_k), v_k = V + s_k Re(H b_k), b_k = e^{-j theta_k}, with U, V the
chroma, s_k the V switch and H the luma around the carrier (the same down the lines where the picture
has no vertical detail). A least-squares fit of (U, V, H) per output sample over field lines i-1, i,
i+1 (weights 1, 2, 1, the PAL delay line's; five lines where three are ill-conditioned): with a
broadcast carrier it is the PAL line comb, on a tape it separates whatever the phases did. Adaptive:
weighted by the fit's conditioning, its residual against the correction it makes, and whether it
predicts the lines two (three) away better than the 1-D answer does (luma detail down the lines:
much better; a colour edge whose step H took up: no better); else the 1-D answer (band-pass + delay
line). Luma = composite - band-pass + H modulated again (not the comb's chroma modulated again: a
tape's chroma phase errs by degrees from line to line, which would stay in the luma), and H only where
it stands clear of 0.1 x the chroma. (Our own formulation, no code from elsewhere.) Measured on the
synthetic VCR composite set (tools/compare, in the git history; 500 frames, full-bandwidth luma, carrier on its own clock,
line jitter): multiburst 3 / 4 / 4.8 MHz -4.3 / -24.1 / -25.1 dB -> -2.3 / -2.6 / -5.2 dB,
cross-colour (burst) 17.4 -> 11.0, zone 27.3 -> 26.7 (vertical detail: falls back), luma PSNR burst
19.2 -> 22.9 dB, edges 30.6 -> 31.4, real 33.2 -> 33.4, chroma PSNR +0.1..4 dB, xlum unchanged
(0.54-1.08); the extreme jitter set (vj, burst jitter 1.3 rad, the phase jumping at line starts)
burst +3.7 dB, bars / edges luma -0.6 / +0.3 dB (xlum 0.56 -> 1.5). On the VHS copy (vcr-araw.u8) it
changes almost nothing (QR / bars PSNR within 0.04 dB, bad hue rows the same): VHS luma ends near
3 MHz, there is little luma at the carrier for a comb to find. Speed: one thread 1.0x real time
(1-D: 1.6x, with the band-pass filters on lanes now; 1.1x before), 8 threads ~6x.

**Colour on tapes** (both inputs; `decoder.rs`, burst PLL): the oscillator runs in raw sample time
with an FLL from the bursts two lines apart. That change is ambiguous by fH/2 (7.8 kHz) together
with the V switch: the FLL takes the turn nearest its own frequency (continuity: the carrier moves a
few degrees a line from line to line, a turn is 180), and the picture's own chroma decides when that
turn is wrong (adjacent lines' burst-referenced chroma multiplied: |C|^2 turned by twice the drift
since the burst, so its turn along the line is the frequency error, unambiguous to 3.4 cycles a line;
gated to chroma by lines two apart): 30 lines in a row that put the frequency on another turn move it
there. The picture's measure only for a source with a time base error (burst phase jitter > 0.2 rad:
a stable source has ~0.03, a VHS tape 0.25-1); a stable source's carrier is locked to its lines.
Lines whose length is off by > 3 samples (head switch, skew) neither vote on the V switch nor move
the FLL. On a 3rd-generation VHS copy (2026-12-19) the colour carrier sat +0.22 %
(10 kHz) off in the sample clock: before, hues turned along the line (up to 47 degrees); now the
bars are right from the first frame of colour. Tests: `tests/colour.rs` (off-frequency jittered
carrier, both inputs; a carrier swinging +-0.4 % in 1200 lines; composite thread invariance).

*The band of wrong hue after the dropout at 14.01 s (source frames 541-544), root cause* (2026-12-20):
the FLL's turn was the one nearest the picture's *last* measure, kept through blanking and grey
pictures; the tape's carrier (measured from the picture's chroma, a Hilbert transform of the bars:
`carrier_freq.py`) sat 50-80 degrees a line from that stale measure, crossed 90, the FLL
slipped to the next turn and the V switch vote followed it (frames 541, 542). After the dropout the
VCR's own colour loop swung the carrier by +0.4 % (18 kHz) within ~600 lines with the line length
steady; the FLL's gain on jittery bursts (0.01) lagged that ramp by ~70 degrees a line and slipped
the same way (543). Now: continuity as above, gain 0.05 on all bursts (a second-order loop was tried:
it ran away on the very jittery bursts at a recording's start), the picture's measure allowed 3 turns
from the FLL. Measured on the bars of vcr-araw.u8 (rows whose hue is > 12 degrees off or saturation
< 0.6, 255 bars frames): 1069 bad rows in 16 frames before, 597 in 6 now (the dropout's own rows,
the snow's edge); source frames 541-544 clean; the synthetic set unchanged except the jittered VCR
set (edges chroma -0.17 dB). Left: at the start of the recording at 12.7 s the carrier itself sweeps
from -2.5 % to -5 % and back to +0.3 % within 0.3 s (frames 315-324 wrong in every version, outside
the FLL's +-1 % and the picture measure's range).

Measured (synthetic 500 frames; the comparison scripts are in the git history under `decode/tools/compare/`): composite Transform vs 1-D: multiburst
cross-colour 1.2 vs 16.7, flat to 4 MHz (-0.4 dB) vs -28 dB at 4 MHz; real pictures luma PSNR
39.0 / chroma 42.8 / SSIM 0.962 (S-Video 41.1 / 44.1 / 0.967). Saturation 1.004 (burst window now
80..104; was 1.067). On the VCR tape against the original by QR number (`tape_compare.py`, 24 bars and ~70 QR frames each): bars luma SSIM araw 0.519 / acap 0.488, chroma
PSNR 22.6 / 21.8 dB, hue spread 24.5 / 27.9 degrees, hue error -0.9 / -1.0; QR frames luma PSNR
17.1 / 17.4, SSIM 0.677 / 0.685 (the tape's softness dominates; araw has straight vertical edges
where acap wobbles and echoes, see the PNGs). (An earlier "araw 1.6 % narrower" was the tool's
scale fit, a phase correlation of the whole frame, locking on the picture's borders; fitted to
64-pixel strips' local shifts, and read from the QR codes' corners: araw 1.0002, acap 1.0001, the
QR code 379 / 380 / 377 pixels wide in araw / acap / the original. No width error.)

**Sync on damaged tapes** (`decoder.rs`; measured on the 3rd-generation VHS copy,
a 60 s araw capture of 2026-12-19: VCR start in snow, a blank stretch between
recordings, dropouts over the vertical sync):

- **Lines:** an hsync must look like one (low for its 4.7 us, front and back porch at blanking): in
  snow the nearest falling edge to a prediction was always close, so the flywheel "locked" to
  noise. A jump (head switch) goes only to a whole hsync, never to an equalizing pulse at the half
  line; after two lost lines the search widens to +-380 samples (a head switch under a dropout
  moved the lines by 250-340 there). Acquisition takes a pulse only when the next line has one
  too, and only its phase: the line keeps its length, so lines keep following time and the field
  counter stays on the frame grid through any stretch without sync.
- **Fields:** a flywheel. The counter coasts at 312 / 313 lines with the parity alternating; a
  vertical sync where it predicts confirms it; one elsewhere (a dropout's dark band, a damaged
  interval) is believed only when the next field's agrees with it; one or two lines off when the
  next one agrees or three in a row say so (noise moves a sync by that much); the other parity
  one line off (the tape's interlace changing) is taken at once while the syncs are readable; after sync was lost
  the first one is taken and trusted once the next agrees. The field and its line 0 come from the
  vertical interval's pulse pattern, read from the samples a few lines later: pulses classified by
  width, the equalizing pulses' timing against the hsyncs before and after the broad pulses (half
  a line: first field; a whole line: second), counted in lines (the time base jumps inside the
  vertical interval of a VHS copy by ~60 samples and at the head switch just before it). The idea
  of classifying the pulses and reading the field from their pattern, and of snapping to a sync
  only near the previous field's prediction, is ld-decode's / vhs-decode's (and tape-decode-rs's
  line-0 fallback, GPLv3): re-implemented here for a streaming decoder, no code taken.
- **Line count and time:** in noise over the vertical interval (tracking) the line flywheel follows
  edges that are none and is back on the grid a line or two early or late. The samples are line-locked
  (`g.line` a line on average), so the lines' lengths are added up and a whole line gained or lost is put
  right once lines follow again (`follow_time`). On an NTSC tape with hardly any readable vertical sync
  (2026-12-27, 40 s, 2381 of 2424 fields coasted) the field start wandered by -4 to +6 lines before, now it stays
  within 0.75; fields a line off against the one before: 218 -> 79 (nearly all a 6 Hz shake of the camera), more: 5 -> 0
  (after the first frame).
- **Unlocked:** a field is a picture when at least half its lines had their sync where expected and
  its timing came from a vertical sync since sync was last lost. Otherwise its frame carries
  `FRAME_UNLOCKED` (C: `MCD_FRAME_UNLOCKED`): snow, a blank stretch, the first field after sync
  comes back (a rolled picture). The frame grid goes on (A/V sync); the app shows the setting
  `[Analog] unlocked` / `--unlocked` (pass by default, `black`, `repeat`). `FRAME_NO_VLOCK` now means a field
  placed by the counter without its own vertical sync (coasted: a picture). Rows not renewed for a
  frame (the field timing moved) are `FRAME_PARTIAL` with `stale` (the app: bad rows, the 50 %
  rule). Memory: nothing depends on how long sync is missing (the counter, a 16-line ring, the
  samples back to 16 lines).
- **Measured** (vcr-araw.u8, whole 60 s): before, 252 frames emitted and dropped (fields restarted
  in the snow), snow / gap / the first rolled fields came out as pictures, and at the damaged spot
  (13.8-14.2 s) source frames 540 / 541 were lost (one garbled frame). Now 1502 frames, 12 dropped
  (at the three acquisitions), 0 repeated; 47 unlocked (start, snow 8.8-9.4 s, blank 11.5-12.6 s,
  end of tape 46.4 s), 2 partial (one-field interlace flips); 154 fields coasted, 22 vertical syncs
  moved (+-1 line around head-switch disturbances, acquisitions), 1 not believed; source frames
  535-550 all there, in order (bars counter). tape_compare (fair frames): QR luma PSNR / SSIM araw
  18.37 / 0.691, acap 17.10 / 0.672; bars chroma PSNR 22.13 / 21.11 dB, hue spread 27.7 / 32.9
  degrees; QR read rate 1.000 / 0.989. The synthetic set did not change (same numbers to the
  digit). Speed: 60 s of composite in 8.5 s on 8 threads with the machine 45 % busy (7x real
  time; `--bench`: composite 6.5x, S-Video 21x on 8 threads, generic x86-64 build).
- The band of wrong hue after the dropout at 14.01 s (source frames 541-544): fixed, see "Colour on
  tapes".
- Tests: `tests/sync.rs`.

**NTSC** (2026-12-20; `--ntsc`, C `standard = 1`, decoder ABI 3): NTSC-M, S-Video and composite,
720 x 480 frames (field 2, the even rows, then field 1, the odd rows, first in time: y4m `Ib`, as
DV). Geometry (`decoder.rs`): 858 samples a line, carrier 227.5 cycles a line, burst window 74..104
(whole cycles for its amplitude), 7.5 IRE setup (luma from black at the setup, chroma scaled 0.925
with the luma), burst 40 IRE p-p at -U. The vertical sync: NTSC's equalizing pulses after the
broad ones end half a line off PAL's against the hsync, so that vote is read the other way round;
field 1's broad pulses start on a line, field 2's mid-line (line 0 of a field: line 4 / 266).
Composite: Transform 2-D with NTSC's carrier mirror (half a cycle a field line, bins 4 / 8 / 17
horizontally), the 3-D comb one frame back (carrier inverted) and two (in phase) for motion, the
tape comb and the raw-time demodulator as for PAL (no V switch, no delay line). The FLL on NTSC
bursts uses line-to-line differences (no V switch: ambiguous only by fH, 0.44 %), so it pulls in
from +-0.22 % of carrier offset (a PAL tape needs the picture's measure for its fH/2). Measured on
the synthetic set made NTSC (`encode_pal.py --standard ntsc`, frames from `crop_ntsc.py`, `compare.py
--height 480`; 500 frames, noise 1): S-Video luma PSNR bars / burst / zone / edges / real 41.4 /
31.8 / 31.0 / 39.7 / 40.8 dB, chroma 31.8 / 46.0 / 46.0 / 34.1 / 44.4, saturation 0.991, hue -0.15
degrees; composite 1-D / 2-D / 3-D: real luma 32.7 / 35.6 / 36.9 dB, chroma 34.1 / 37.0 / 39.3, zone
cross-colour 49.0 / 10.2 / 1.7, burst cross-colour 37.4 / 16.5 / 1.9 (the 2-D filter leaves more of
the multiburst in the chroma than PAL's: NTSC's carrier at 3.58 MHz sits between its 3 and 4 MHz
packets), saturation 0.992, hue -0.25 degrees. Tests: `tests/ntsc.rs` (bars as PAL decodes them,
both inputs; a tape-like carrier 0.15 % off and jittery; thread invariance), `Synth::ntsc`.
On hardware (the 700's aplay 75 % bars in NTSC into the 500, araw, 2026-12-20):
composite bars within 1-2 codes of BT.601 (hue -0.5 degrees, saturation 1.002), S-Video -0.4 degrees,
0.985; the PAL run the same way +0.4 degrees, 0.990. The core now takes araw for NTSC-M too
(`marvin_asrc_use_raw`; PAL-M, PAL-N, NTSC-J and SECAM stay on acap: the decoder does not do them; before,
PAL-N went to araw and was decoded as PAL).

**NTSC 4.43 and PAL-60** (2026-12-23; `--ntsc443`, `--pal60`, C `standard = 2 / 3`, decoder ABI 5): NTSC's
lines with PAL's 4.43361875 MHz carrier (281.78 cycles a line). NTSC 4.43 has NTSC's levels (7.5 IRE
setup: a VCR passes the tape's on) and no V switch; PAL-60 PAL's levels, V switch and swinging burst.
The carrier is not locked to the lines, so the 2-D filter takes the frequency the FLL measured (the
vertical mirror follows it, nominal 25 of 16) and there is no 3-D comb; a tape goes through the tape comb.
Detection (`--auto`, `MCD_AUTO_COLOUR`; 525 lines only), line by line, also while running, applied at the
next field: the burst's amplitude at 3.58 against 4.43 MHz over the 30-sample window (a VCR tape: 1.2
against 13.4 codes), then the second difference of the burst's phase from line to line, 180 degrees with
PAL's swing, 0 without (that tape: median 3). Both must hold for ~80 lines. A black and white source
changes nothing. On hardware (bars from the 700 into the 500, composite): NTSC and NTSC 4.43 with setup
within 1-2 codes of BT.601, found within a field, also when the source changed during a capture. PAL-60 is
tested on synthetic signals only (`tests/sys443.rs`). Without setup in the source, black is at 1, not 16.


**Full frame** (2026-12-24; `--full-frame`, `MCD_FULL_FRAME`, decoder ABI 6): whole frames, 864 x 628 (525 lines:
864 x 528). The picture is rendered as always, to the byte, at column 144, row 46 (38); ffmpeg's
`crop=720:576:144:46` (`720:480:144:38`) gives the normal output back. Left of it is the line's horizontal blanking
(front porch, hsync, burst; all of it, so the right edge is the picture's), above and below it the vertical
interval, field line n of field f on row 2 (n - act_start) + f + 46 (38). Both are the raw signal through the
line TBC with the luma's levels, no colour and no Y/C separation, so teletext, VITC and captions stay whole;
composite shows the burst there, S-Video does not (it is in C). 525 lines have 858 samples: the first six
columns are the line before's last. PAL's row 0 and last two, NTSC's last three have no line (black, never
stale). Sync tips are below black (about -78) and clip: `--contrast 0.75 --brightness 70` shows them. The field is
known about 9 lines into it, so when the field timing moves (a relock, an edit) the first lines of that field
can be on the rows of the old one. Test: `tests/full.rs`.

`YCDEC_VDEBUG=1`: one line per field (lines, syncs found where expected, vertical sync seen or
coasted, unlocked) and every vertical sync taken / not believed. `ycdec --flags`: one line per
frame; `--unlocked pass|black|repeat` as the app's setting.

Input: the raw samples `MarvinCaptureCLI --decoder software --write-raw-samples BASE` writes (`BASE` or
one of its files: S-Video `BASE.pal.y.u8` + `BASE.pal.c.u8`, composite `BASE.pal.cvbs.u8`, `ntsc` for NTSC;
one byte per sample; input and standard from the names; docs/reference/analog-engine.md#raw-samples), or one
interleaved `.u8` (MarvinFpgaTool `fw-acap-capture`, MarvinRawCapture: S-Video PAL unless `--composite` /
`--ntsc`). The CMake build puts `ycdec` in `build/<platform>/core` (a developer tool, not in dist).

```
rustup run nightly cargo build --release
target/release/ycdec BASE --skip 20 -t 8 --stats -o out.y4m            # y4m 4:2:2, top field first
target/release/ycdec CAPTURE.u8 --composite -o out.y4m                 # an interleaved / older capture
target/release/ycdec --synth -t 3 -o synth.y4m                          # generated colour bars, jittered
target/release/ycdec --bench 10 [--threads N]                          # speed, multiples of real time
YCDEC_DEBUG=1 target/release/ycdec ...                                  # missed / jumped lines
```

Measured (M1 Pro 8P+2E, `--bench`): one thread 9.8x real time (3.4x before the SIMD work), 2 threads
22x, 4 threads 40x, 8 threads 50x (the serial part, ~1 µs a line, is the limit from there on).
Real captures through `ycdec` (file reading and y4m writing included): ~10.5x on one thread, ~39x
on 8; a stretch with lost sync (`--skip 10` of the bars capture, half the lines searched for)
~10x / ~35x.

Building: CMake (`MARVIN_BUILD_DECODER`) runs nightly's own cargo and rustc (`rustup which ...
--toolchain nightly`): `rustup run nightly cargo` can find another cargo (Homebrew's) on PATH,
which then builds with its stable rustc. The crate builds on stable too.
