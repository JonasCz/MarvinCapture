# Analog engine: capture assembly (acap / araw) and playout feed (aplay)

Date: 2026-12-19 (offline, no device); revised the same day after the owner's review (threaded araw
decompressor, concealment policy, LONG lines as plain bad rows). Package E of the offline session (handoff-2026-12-18 §6).
Status: **built and unit-tested on synthetic streams; nothing here has run on hardware.** Not wired into
the session engine yet (package D defines the hook; section 5 says what it must call). Guesses are
marked (guess).

Files:

| File | What |
|---|---|
| `src/engine/pin_anacap.{c,h}` | capture assembly: USB transfers -> frame slots (UYVY frame + exactly that slot's PCM), counters, araw coder control |
| `src/engine/pin_rawdec.{c,h}` | the araw decompressor on worker threads (coded records in, the same records decompressed out, in order); no video knowledge |
| `src/engine/pin_anacap_swdec.h` | header-only adapter: the software decoder (`pin_swdec.h`, marvindecode) as pin_anacap's raw frame decoder |
| `src/engine/pin_anaplay.{c,h}` | playout feed: frames + PCM -> aplay line records (timeline, per-line audio), underruns, status extension; the flash-and-beep A/V clip and its checker |
| `tests/engine/test_pin_anacap.c`, `test_pin_anaplay.c`, `test_pin_rawdec.c` | unit tests (ctest `test_pin_anacap`, `test_pin_anaplay`, `test_pin_rawdec`) |
| `tests/engine/anacap_synth.h` | synthetic acap / araw record streams and packets (tests, bench, anacheck self-test) |
| `decode/analog/anacheck.c` | analysis of `fw-acap-capture --raw` dumps (VCR comparison, LONG-line hunt, A/V offset); ctest `anacheck_synth` |
| `decode/analog/anabench.c`, `build-android.sh`, `CMakeLists.txt` | decode benchmark (macOS / Linux / Android arm64); ctest `anabench_quick` |
| `scripts/hw/round13-analog.sh`, `round13-lib.sh` | hardware procedure with pass criteria, and the shared round-13 library (roles, box selection, USB bus check, common start; section 7) |
| `tests/check_anacheck.cmake` | the anacheck self-test |

Existing modules: pin_acap, pin_aplay, pin_acapout, marvin_fpga.c unchanged. Two speed changes, both
bit-exact (their tests unchanged and passing): **pin_codec.c** (the interleaved decoder gets one inlined copy
per predictor, as the line decoder already had; an 8-byte bit-reader refill; `rice_k` from the leading-zero
count) and **pin_fpkt.c** (CRC-32 slicing-by-8; it was ~11 % of the araw path and most of the acap path).

## 1. Capture: pin_anacap

Pipeline: `pin_anacap_feed(ep, transfer)` -> pin_fpkt (merge, loss) -> [araw: pin_rawdec, the decompressor
on worker threads] -> pin_acap (records, audio gap fill, Y / C phase) -> pin_anacap -> `on_slot` once per
frame slot.

**Time base = the audio sample count** (the codec runs from LLC). Slot k = samples
[floor(k x spf_num / spf_den), floor((k + 1) x spf_num / spf_den)): PAL 1920, NTSC 1601 / 1602 (8008 per 5).
Every slot is delivered, in order, never skipped, with exactly its samples. A second frame for a slot is
dropped (`frames_extra`); audio lost in transport is silence (`A_FILLED` on the slot, `audio_fill`); jumps
over ~0.68 s are not filled (`audio_jumps`, pin_acap's rule).

**Start and stop edges** (hardware 2026-12-19: a perfectly clean 120 s PAL capture failed round 13's
`stable` step with `audio_fill = 2` and `repeated = 1`; both were the edges, not losses). A stream
starts anywhere in a frame, and the FPGA's sample index counts the samples that arrived before its
first record opened (acap_vprod.v: `sidx` runs from the stream start, a sample with no record open
is dropped), so the first record's index is 0-3, not 0 (seen: 2, 1, 1). The old host filled those as
a gap (`audio_fill` 1-2 in slot 0). At the stop the frame being built is cut; its slot's audio could
be complete (the grid was not tied to frames), so the cut frame became a repeat (over half missing)
or a patched frame. And since slot k was samples [k x 1920, ..) while frame k started anywhere in it,
every slot's audio was off from its frame by the start phase (0-40 ms, random per capture; the
round-13 avsync dump: 702 samples = 14.6 ms in the AVI, 24 samples after the fix). Now (pin_acap,
`align`, default on for BT.656 records):
- **Slot 0 = the first whole frame**: the grid starts at the first frame start B (the FSTART record
  of a `first_f` field, line 0): slot k = samples [B + floor(k x spf), ..), so each slot's audio
  starts with its frame (NTSC +-1 sample); frames are placed by rounding (half a slot early / late
  keeps the slot). The lead-in records before B make no slot; a part frame there is `frames_lead`,
  its audio `audio_lead` (not delivered). Sample positions stay the FPGA's index (`first_sample` =
  device time).
- No frame start within `align_max` (2 slots: no sync at the start): the grid starts at sample 0 as
  before and the held lead-in audio is delivered (unaligned; `align = 0` and raw records the same).
  The samples before the first record are then silence (time base) counted `audio_start_fill`, never
  as a gap.
- **Stop**: the frame being built at `flush` is `frames_cut`; if it is a video frame (rows came, or
  the stop fell in its first blanking after a frame with rows; a field of stubs, video off, is not),
  neither its slot nor any later one is delivered (their audio is `audio_tail`). Aligned, that slot's
  audio is incomplete anyway; this matters for the unaligned grid.
- pin_anacap: `audio_lead`, `audio_start_fill`, `frames_edge` (lead + cut + unemitted),
  `slot0_sample`, `aligned`; anacheck `edge_*` keys. `repeated`, `damaged` and `audio_fill` count
  only real losses. pin_acap's own tests (test_pin_acap) run the grid unaligned; the edges are tested
  in test_pin_anacap (`test_acap_edges`: PAL / NTSC, aligned / not, start in either field, stop in
  either field or the blanking, a start without video; anacap_synth's `phase` < 0 makes the
  first record's index > 0).

**Concealment policy** (`pin_anacap_policy_t`, owner 2026-12-19). A row is *missing* (its line never came:
lost packets, FPGA drops, VDROP, a field cut by a sync loss or CLK) or *bad* (it came flagged: LONG, SHORT,
NOEAV, PROT, FVCHG, TIMEOUT, LOST; araw: its records were lost, not decodable, or flagged LONG / SHORT /
STRAY / TIMEOUT / LOST, and for SLIP the ~3 lines before it). Defaults:

| Case | Default | Flags |
|---|---|---|
| good frame | shown | 0 |
| bad + missing rows <= `heavy_frac` (0.5) of the rows | `light` = PATCH: those rows from the previous frame | `V_DAMAGED` |
| more than half bad / missing | `heavy` = REPEAT: the previous frame whole | `V_REPEATED` + `V_DAMAGED` |
| no frame for the slot | `missing` = REPEAT | `V_REPEATED` |
| sync loss (synthetic lines; araw: decoder unlocked), no frame | `novideo` = BLACK | `V_BLACK` + `V_NOVIDEO` |
| before the first frame | black | `V_BLACK` |
| araw without a decoder | nothing (video NULL) | `V_NONE` |

Each case takes any strategy: PATCH, REPEAT, BLACK or PASS (the frame as received: bad rows as sent, missing
rows black). An optional hook (`decide`) sees each damaged frame (row states, counts, fraction) and may
change the choice. Every slot carries `conceal` (what was done) and `rows` (per row GOOD / PATCHED / BAD /
MISSING; for a frame replaced whole, which rows made it so), so a later tool can render the alternatives
side by side (e.g. what USB stalls of different lengths look like). "Previous frame" = the last frame shown
fresh (after its own patching; a PASS frame is kept with its bad rows patched). Counters: slots patched /
passed / repeated, frames heavy / missing, rows missing / bad / patched. pin_acap is set to hand every frame
over (`max_bad_rows` unlimited, `novideo_black`), so the policy alone decides.

**acap (BT.656):** a LONG line is a bad row like any other flagged line (counted per flag); no special
handling (the owner expects the cause fixed at the source: bitstream, set-up or clocks).

**araw (raw ADC):** coded records are decompressed by pin_rawdec (section 4) before pin_acap; lost records
are filled with repeats of the last pair (the time base stays exact);
records from before the Y / C phase is known are held (up to `raw_hold_max`, 1 MiB) and released Y first
once it is (beyond the hold: sent as they came, counted `raw_unknown`); the bytes go to `on_raw` (the
rawcap .u8 format) and to the raw frame decoder (`pin_anacap_decoder_t`: push / pull / drain). A decoded
frame's `pair_pos` (pairs pushed) is mapped to a sample position through the records' first-sample
indexes (a 16384-record map; a filled record's position is interpolated), then slotted with a
default latency of 3 slots (the decoder's delay). **araw slot grid (2026-12-20, agent "arawsync"):**
pin_anacap keeps its own grid for araw (pin_acap's raw grid is the stream start). Lead-in: no slot
is delivered until two decoded frames in a row are locked (not REPEATED / unlocked / NO_HLOCK) and
one frame apart (+-2.5 samples; the decoder's first frame, the part from the stream start with
`pair_pos` 0, and a start it moved by a line or more are not taken); slot 0 = the first of them
(B = its sample position, `slot0_sample`, `aligned` 1), the audio before it is `audio_lead`, the
frames before it `frames_edge`. Then the grid never moves: each frame goes to the nearest slot
start (half a slot early / late keeps its slot), so a re-lock that moves the decoder's frame start
by a few lines changes nothing, and a real phase jump of the source (an edit) shows as one repeated
(or one extra) slot, as on acap. No such pair within `raw_align_max` (3 s: no signal or snow at the
start): B = 0 (unaligned, the old placement: the slot holding the frame's first sample).
`acap.align` 0 or no decoder: no lead-in. The decoder's own stand-in frames (`MCD_FRAME_REPEATED`)
are ignored (pin_anacap repeats itself); `NO_VLOCK` frames mark the slot V_UNLOCKED (the unlocked policy
below; before 2026-12-20 NOVIDEO, black). A decoded frame's bad
rows come from the pair ranges of its bad records, mapped to rows by the BT.656 line numbers of the
geometry (frame line t from the frame's start; (guess) the decoder's rows follow them: check with
marvindecode); then the policy as for acap.

**Off-speed source:** LLC is line-locked to the source and the codec runs from LLC, so a source 2 % fast
gives 2 % more lines and samples per host second; slots stay one frame per 1920 samples, nothing is
resampled or dropped, the file plays 2 % slow with picture and sound together. `stats.speed` = samples
per host second / 48000 (test: 1.0199 measured for 1.02).

**VCR stop / unplug:** the SAA7113 free-runs, the FPGA makes synthetic lines: NOVIDEO black slots, audio
continuous (no fill: the codec runs on), `sync_losses` +1 per run; the frames cut by the stop and the first
part frame after it are mostly missing, so the previous frame is shown; frames come back at the first field
start after RESYNC. Irregular fields (trick play) move frames against the grid: repeats and extras,
counted, frames never go backwards (tested with +200 / +300-line fields).

**CLK records (HDL rev 4, `_pll` images):** counted as `clk_restarts` (= lock drops seen in the stream).
pin_acap parses CLK records itself since package B's merge (its own count: `clk_records`); pin_anacap
only counts them (no workaround any more). In BT.656 a CLK record closes the frame being built (a new time
base): that cut frame goes through the concealment policy like any damaged frame (typically over 50 %
missing: the previous frame whole); the field after the CLK, whose first field is unknown, becomes a frame
one field earlier, i.e. a second frame for the same slot, dropped as `frames_extra` (not counted twice as
heavy). araw: the CLK only counts (and lets the coder control follow a Y / C phase change).

**Coder control (araw, register 2a):** `pin_anacap_coder_poll(t, &reg)` / `_coder_written()`: the policy
of `fw-acap-capture` moved into the engine: off until the phase is known, then
`pin_acap_coder_reg(3, ntsc, phase)`; after 0.5 s without a phase on with Y taken as the 1st byte, rewritten
when the phase shows up; later a phase change is followed only after a CLK record.

### Fields without a field start, and the unlocked decoder (2026-12-20, agent "fieldfix")

On a worn VHS copy (3rd generation, `build/hw-tests-vcr-2026-12-19/vcr-acap2.raw`, analysis
`build/agents/vsync-report.md`) the SAA7113 kept its V blanking every 312/313 lines while its F bit
stopped toggling: no field start for 2-7 real fields, so the host merged them into one "field" of up to
2180 lines (the FPGA's line number saturates at 0x7fe, then 0x7ff) and kept only the first 288 lines.
Source frames 541, 542 and 546 were lost at the damaged spot. pin_acap now (owner's option b1):

- keeps a **host line count** (one per BT.656 record, plus the gaps the line numbers show; across a lost
  field start by the time that passed) and places rows from each field's first active line;
- **cuts a field at the end of V blanking** (the first V = 0 line after V = 1) when no field start came
  since the last end of V blanking and 280-350 lines passed since it (NTSC 235-294): parity = the other
  one than the field before, field number + 1 (`fields_vcut`);
- a decoder **field start begins at the end of its V blanking**, its first row at that line when within
  3 lines of the geometry's (fields whose F says 0 but whose first active line is 23 lose no row any
  more). **Parity follows the alternation, not F**, while locked: after fields with F stuck, F came
  inverted for a few fields, and the frame counter on the picture showed the alternation right
  (`parity_alt`); F is followed after 4 disagreeing field starts in a row, while unlocked, after a dead
  field and for the first field;
- **dead field**: 700 lines (NTSC 588) from a field's line 0 with no start and no valid cut: the frame
  being built is closed, its lines are not placed (`lines_dead`), its slots are NOVIDEO (the novideo
  policy, black) until a start or a valid cut (`fields_dead`). At most 288 rows per field, the rest
  `lines_outside`; nothing is allocated by field length;
- **unlocked**: 3 V periods in a row outside 310-315 (NTSC 260-265) = vertically unlocked until 2 in
  range (`unlocks`, `vperiods_bad`, `fields_unlocked`). The fields of that stretch (from the first odd
  period; not the 2 that relock) mark their slots FRAME_UNLOCKED, also retroactively for slots not yet
  emitted (the 1.5-slot latency covers 3 fields). The damaged spot's single odd periods (305 + 320,
  321 + 305) stay locked, so its real pictures are kept.

pin_anacap: a slot is **V_UNLOCKED** when pin_acap marked it, when the SAA7113's status (0x1f HLVLN, read
by the session's status poll, acap only: `pin_anacap_set_decoder_lock`) says not locked, or (araw) the
software decoder's frame is NO_VLOCK. `policy.unlocked` decides what it shows: **PASS (default, owner
2026-12-19)** = the frame as the decoder made it, through the other rules; BLACK; REPEAT (the last fresh
frame). V_UNLOCKED slots are not counted good (`slots_unlocked`): a free-running decoder with no signal no
longer makes "good" slots. The session's control **PIN_CTL_UNLOCKED** (pass / black / repeat; settings
`[Analog] unlocked`, CLI `--unlocked`, the desktop GUIs' Additional options, group "Lost sync"; not on
Android) sets it live (`pin_anacap_set_policy` through the source's `set_policy`, from the next slot); the
session logs each unlocked stretch and its end. Every slot carries `transport_loss` (records lost or
dropped while its frame was made): a frame repeated for its missing rows is logged as "came short ... USB"
only then, else as the new cause "damaged at the source" (`PIN_DROP_ANALOG_DAMAGED`, "not a USB problem").

**Measured on the dump** (anacheck, offline; the CLI replay gives the same slots): before: 1501 slots =
1467 good, 23 damaged, 11 repeated; source frames 541, 542, 546 missing, 539 / 540 / 545 twice. After:
1501 slots = 1478 good, 22 damaged, **0 repeated**, 1 extra frame dropped; 20 fields cut at V blanking
(= the report's 20 missing F toggles), 3 unlocked stretches (VCR snow 8.2-8.6 s, the no-sync gap
10.9-11.1 s, the rolled pull-in 12.0 s), 16 unlocked slots; no dead field. Slots 330-341 show source
frames 537 ... 548, each once and in order (read from the counter on the picture, field by field); 541's
first field is the tape's dropout (noise), its second field sits 8 lines low (the decoder's V glitch).
The damaged slots: 15 in the unlocked stretches (snow / gap / pull-in), 2 at the first picture after
the snow (servo settling), 2 at the damaged spot (4 and 8 rows), and 3 one-field frames. Fields whose F
is inverted against their timing (F0 with li 23) are placed one frame line high (before: one low with
row 0 missing): a slight comb on those frames (QR clip slots 761, 1192, 1458).

Tests: `test_pin_acap` (`test_vsync_*`: F stuck 2 / 8 / 9 fields PAL and NTSC incl. the line number's
saturation, no V blanking (dead), unlocked 321 / 342 runs vs the 305 + 320 glitch, the 2180-line snow
field), `test_pin_anacap` (unlocked PASS / BLACK / REPEAT for araw, the decoder's lock, transport_loss),
`test_pin_controls`, `test_pin_drop_log`, `test_replay_analog` (the control and the conceal API).

### araw composite and the software decoder's own sync loss (2026-12-20, agent "composite")

- **Composite on araw:** `pin_asrc_use_raw` takes PAL composite too (decimated records, one byte a
  sample; the decoder is made for the input in `run_new`; an S-Video <-> composite switch keeps the
  source). NTSC still falls back to acap (since 2026-12-20 it does not: see below).
- **The decoder's sync (decode/ycdecode README "Sync on damaged tapes"):** fields coast through a
  missing / damaged vertical sync (a picture, `MCD_FRAME_NO_VLOCK` = coasted); a vertical sync off
  the prediction is believed only when the next field's agrees; snow, a blank stretch and the first
  field after sync returns are `MCD_FRAME_UNLOCKED` -> `PIN_ANACAP_RF_NO_VLOCK` -> V_UNLOCKED under
  `policy.unlocked` (the same `[Analog] unlocked` setting as acap). Rows the decoder did not renew
  (`MCD_FRAME_PARTIAL`, `mcd_frame_t.stale`, ABI 2) are bad rows (the 50 % rule).
- **Measured** (vcr-araw.u8, 60 s, the tape of the vsync report): 1502 frames, 0 repeated, 12
  dropped (acquisitions; before: 252 in the snow), 47 unlocked (start, snow, blank stretch, end of
  tape), 2 partial; at the damaged spot 13.8-14.2 s source frames 535-550 all present in order
  (before: 540 / 541 lost; acap's app path loses 541, 542, 546 there). tape_compare: araw QR luma
  PSNR / SSIM 18.37 / 0.691 vs acap 17.10 / 0.672; horizontal scale araw 1.0002, acap 1.0001 (the
  "1.6 % narrower" was the tool's fit).

### NTSC on araw, the combs, the hue bands (2026-12-20, agent "comb")

Details and every number: decode/ycdecode/README.md ("Colour on tapes", "Burst TBC and the 3-D
comb", "Tape comb", "NTSC").

- **NTSC-M on araw** (decoder ABI 3, `mcd_config_t.standard = 1`): `pin_asrc_use_raw` takes NTSC
  (S-Video and composite) since the decoder does it; `pin_asrc_raw_standard`: PAL (B/G/D/H/I) and
  NTSC (M) only, so PAL-M, PAL-N, PAL-60, NTSC 4.43, NTSC-J and SECAM stay on acap (before, PAL-N went
  to araw and was decoded as PAL). `src_set_standard` refuses those on araw (the session restarts on
  acap). Hardware (Linux rig, the 700's aplay 75 % bars into the 500, 10 s each, build/hw-tests-comb-
  2026-12-20): NTSC composite bars within 1-2 codes of BT.601, hue -0.5 degrees, saturation 1.002;
  NTSC S-Video -0.4 degrees, 0.985; PAL composite +0.4 degrees, 0.990. The round-13 script never set
  aplay's NTSC raster (register 20 b2): fixed in round13-lib.sh. The CLI replay of the NTSC araw dump
  goes through the session as araw NTSC (720 x 480); replays of araw dumps (PAL too) repeat ~half the
  slots ("ring full: the run thread fell behind", 113 of 206 repeated in PAL): a replay-pacing matter,
  not the decoder's (open).
- **The 500's composite araw** (acap-image.md 15.4): fine; the round-13 flat capture had no source.
- **Hue bands after the dropout at 14.01 s** (frames 541-544 of vcr-araw.u8): the burst FLL picked
  its fH/2 turn near the picture's stale last measure, and lagged the VCR's own carrier swing (+0.4 %
  in ~600 lines with the line length steady); now continuity + gain 0.05: bad bar rows 1069 in 16
  frames -> 597 in 6. Left: the recording's start at 12.7 s, where the carrier itself sweeps -2.5 %
  .. -5 % .. +0.3 % in 0.3 s (frames 315-324 wrong colour in every version).
- **Combs**: tape comb (least-squares fit with each line's demodulation phase; synthetic VCR
  multiburst 4 MHz -24 -> -2.6 dB, cross-colour 17.4 -> 11.0; on the VHS copy no change: VHS luma
  has nothing at the carrier); stable sources: burst TBC + 3-D frame comb with motion detection, the
  default (zone plate cross-colour 8.0 -> 2.3; a panning picture as 2-D). Speed on the Ryzen 9 5950X
  (~45 % busy): composite 3-D 3.7x real time on 8 threads, tape comb ~6x.

### Keeping up: the host buffer, DECODE_SLOW, replays (2026-12-20, agent "decspeed")

- **Replays repeated ~half the slots** (113 of 206 in the comb agent's PAL replay): not pacing. The
  software decoder hands its threads composite one field per piece, up to 3 x threads + 2 pieces in
  flight (13 frames with 8 threads), and a frame comes out only when its field is rendered. pin_anacap
  delivers a slot once the audio is 3 frames past its end; input pushed faster than real time (a replay,
  and equally the backlog after a host stall) overtook the threads and the slots went out as repeats.
  Now a due slot without its frame waits for the decoder's oldest piece in flight (decoder ABI 4,
  `mcd_wait`; `pin_anacap_decoder_t.wait`) until a frame of it or a later slot is out (the output is in
  order). Replayed PAL composite bars (`u8dump` of build/hw-tests-comb-2026-12-20/araw-500-pal-composite-
  3s.u8, `PIN_REPLAY`-style `-d DUMP --decoder software`, Windows): slots 72, repeated 32 -> 0, black at
  the start 11 -> 1; `dec_waits` 35 (slots that waited). `decode/analog/u8dump.c`: a rawcap .u8 as an
  araw --raw dump (anacap_synth.h `raw_pair`), for replays with the real decoder.
- **The host buffer** (`pin_usbring`, USB thread -> run thread) was 8.6 MB: 0.6 s of araw composite,
  0.3 s of S-Video (twice the queued reads, 8 MB at least). Now sized for a host stall of 3 s at the
  stream's highest USB rate (`pin_keepup_ring_bytes`): araw 87 MB (29 MB/s, uncoded S-Video; composite
  measured 14.3 MB/s on the 500: 6 s; coded S-Video ~9 MB/s: ~9 s), acap 65 MB (21.6 MB/s); phones 8 MB
  as before. The memory is touched as the ring wraps: 87 MB resident with araw (the writer queue in
  front of the disk is 512 MB for analog already). The decoder's own queue is bounded (above) and the
  frames go to the writer queue (512 MB, ~25 s), so the USB ring is the one that matters.
- **Keep-up verdict** (`src/engine/pin_keepup.c`, each tick on the run thread of a live run): the lag
  (now - arrival of the record taken last), the fill, whether the ring ran empty, transfers thrown away.
  CANNOT when the ring is 80 % full and no emptier than a second before, 95 % full, the lag grew by
  >= 250 ms in each of two 10 s windows without the ring running empty (decoder <= 0.975x), or a
  transfer was thrown away (a stall longer than the ring). A stall it absorbs grows the lag once and
  shrinks it after: BEHIND, then OK. The session ends a capture on CANNOT with **PIN_STOP_DECODE_SLOW**
  (abnormal: GUI dialog, CLI exit 4): "this computer could not run the software decoder fast enough
  (it fell 2.7 s behind and the host buffer (87 MB) is 81 % full); set Decoder to Hardware
  (MarvinCaptureCLI: --decoder hardware), or close other programs" (acap: "could not keep up with the
  analog stream"), the file complete up to there, no repeated frame in it. Status: `pin_status_snapshot_t`
  analog_buffer_percent / analog_buffer_lag_ms / analog_behind (CLI REC line "behind N s (buffer P %)"),
  `pin_analog_stats_t` host_buffer_* / host_lag_* / host_lost / host_behind; log lines when it falls
  behind, catches up, cannot. The run thread hands the decoder at most a tick's worth before each tick
  (a slow decoder still gets its verdict), and the end-of-run drain stops after 2 s.
- **Decoder speed** (ycdec on real captures, file in, y4m to NUL; Ryzen 9 5950X with the machine ~70 %
  busy with other work; the best of two runs), multiples of real time, rendering threads 1 / 2 / 4 / 8:
  PAL composite stable (3-D comb) 0.37 / 0.70 / 1.34 / 2.35; PAL composite VHS (tape comb, vcr-araw.u8
  at 20 s) 0.57 / 1.25 / 2.35 / 4.27; NTSC S-Video 3.9 / 8.7 / 11.2 / 11.1. So a 3 s stall: S-Video caught
  up in < 1 s; composite 3-D on 8 threads in 2.2 s, on 4 threads (a laptop-class CPU, estimated from
  these) in ~9 s; with 2 threads composite 3-D is too slow and stops with DECODE_SLOW after ~16 s (80 %
  of 87 MB at 4.3 MB/s of growth). (The speed work itself is a to-do: section 8.)
- **Hardware** (Linux rig, 2026-12-20, logs in build/hw-tests-decspeed-2026-12-20; the 700 playing the
  avsync clip into the 500's composite, araw, the line coder on: ~4 MB/s on USB, so the 87 MB buffer
  holds ~21 s of it): `MARVINDECODE_THREADS=1` (3-D comb ~0.39x on that host): the REC line went
  "behind 14.3 s (buffer 62 %)" ... "behind 18.0 s (buffer 78 %)", then DECODE_SLOW after 30 s
  ("it fell further behind for 20 s (18.3 s behind now)"), exit 4, the file 293 frames, 0 dropped,
  0 repeated, 0 thrown away. Default threads (5): 40 s, 1000 frames, 0 dropped, the buffer 152 KiB at
  most, never behind. Without a signal the decoder is fast (unlocked frames). Seen on the way: the
  700's playout from this tree (main's aplay.rbf, md5 600a0d1a..., the coded playout) stopped after
  ~3 s twice ("EP 02: transfer timed out (6656 of 16384 bytes)"); the comb agent's build (aplay.rbf
  d9600841...) played fine: not this work's, for the aplay owner.
- Tests: test_pin_keepup (a modelled ring: 3 s stall at 1.5x absorbed, 2.6 s at 29 MB/s absorbed, a 2 s
  stall at 1.05x absorbed, 0.95x stopped after 20 s before a loss, 0.5x S-Video stopped at 80 %, a 4 s
  stall at 29 MB/s stopped); test_pin_asrc keepup (the unit model at its own pace through the real
  source, ring and pin_anacap, a fake decoder: 0.5x stopped at 86 % of 16 MB after 1.9 s, nothing
  lost, 0 repeated; a 1.5 s stall in a 32 MB ring absorbed: 1.45 s behind at most, 93 of 93 slots
  fresh, caught up); test_pin_anacap (a decoder 6 frames late: every slot its frame, it waited);
  cargo `wait_one_takes_what_is_in_flight`; test_pin_stop (the wording).

### Counters (`pin_anacap_stats_t`, for the UI and logs)

slots (good / damaged / repeated / black / novideo / unlocked), fields cut at V / dead, unlocks, odd V
periods, frames extra / late / rejected; lines, LONG, SHORT,
other flags, missing, VDROP, rows missing / concealed; sync losses, synthetic lines, resyncs, CLK, field
parity; raw records / lost / fill bytes / LONG / SHORT / STRAY, Y/C slips (SLIP), Y/C phase changes, coded /
badcode / noref, held / unknown; decoder frames / repeated / unlocked / errors; audio samples / fill /
gaps / jumps / tail (samples after the last whole slot at the end) / SOVF / not ready / invalid; packets /
lost / CRC errors / FPGA drops; speed. `pin_anacap_summary()` gives one log line.

## 2. Playout: pin_anaplay

Frames (UYVY) and PCM in, pin_aplay's OUT stream out. TL 0 = line 1 of the first frame after RUN; frame f
= TL f x LPF ..; line TL carries samples A(TL) .. A(TL + 1) - 1 (pin_aplay), so frame f carries exactly
samples floor(f x 1920) .. (PAL) / floor(f x 8008 / 5) .. (NTSC) of the PCM pushed. Rows: field 0's
window (PAL 23-310, NTSC 23-262) on the even rows when `top_field` = 0 (PAL default), field 1's
(336-623 / 285-524) on the even rows when 1 (NTSC default, bottom field first).

- `push_frame` / `push_audio` queue (8 frames, 2 s of audio; full: refused, counted).
- `produce(max_lines, allow_underrun)`: a frame's lines are made only when the frame and all of its
  samples are queued; with `allow_underrun` (the session's transfer queue runs low) a missing frame is the
  last one again (or black before any / `black_on_underrun`) and missing samples are silence, **and the
  same number of samples is skipped from the next pushes**, so the audio stays in place after an underrun
  (tested).
- Video coding (2026-12-19, always on): the writer codes every full content line lossless (1-D / 2-D
  block-width packing, raw when that does not pay; aplay-image.md 3.5) on the producer's thread, the
  playout thread in the app. `pin_anaplay_stats_t` / `pin_playout_status_t` give video bytes raw /
  sent (the round-trip test frames 2.02x; real DV clips 2.2-2.7x; bars ~9x); the playout logs the
  ratio and the line counts at its end. Encoder ~4.3 us per line (6.8 % of a PAL line).
- `status(block)`: extends the image's counters (TL / S 24 bits, event counters 16 bits) to 64 bits and
  gives the host's lead (lines made - FPGA TL). Poll at least once per ~1 s of lines.
- `flush()` pads the last chunk.

**A/V sync clip:** `pin_avsync_frame` / `_audio`: every 50 frames (from frame 10) a white frame (Y 235) and,
from exactly its first sample, 1 kHz sine at -12 dBFS for one frame; else black (+ an 8-bit frame
counter in the corner) and silence. **Checker** (`pin_avsync_check_*`): flash = mean luma at least 64
above the dark level (the last non-flash frame's mean; the real chain's "black" is aplay's counter
pattern, mean luma 89-128 through composite, so a fixed 128 was on it); beeps per channel (crossed /
one-sided cables): armed after 480 samples below 500, a candidate at the first sample above 1000, a
beep only if each of the next 4 windows of 48 samples peaks above 500 (else a spike: counted, still
armed), onset walked back to the last sample <= the beep's peak / 8; the channel with more beeps is
used. Pairing: each flash with the nearest unused beep within 12000 samples (250 ms); leftovers are
unpaired, or edge when their window reaches past the capture's start / end; offset = onset - flash
start (samples, positive = sound late), mean / min / max / spread, beep peak and length. Tests: direct 0
samples; **loopback** pin_anaplay -> pin_aplay's FPGA model -> wire (audio delayed by D) -> synthetic
acap stream -> pin_anacap -> checker: offset = D exactly for D = 0, +96, -48 (5 of 5 flashes paired);
**bench** (`test_avsync_real`, the 2026-12-19 failure: 25 "beeps" for 15 flashes, single full-scale
spikes paired up to 0.8 s away): R-only square beeps with the ADC's pre-ringing, noise, 12 spikes, a
capture starting inside a beep, a counter whose brightness changes every frame; also a tone on the
other channel, 3-frame beeps with one missing, a stray beep: counts, unpaired ones and the offset exact.

## 3. anacheck (VCR comparison, LONG lines, A/V offset)

`anacheck [--std pal|ntsc] [--mode acap|araw] [--minutes] [--avsync] [--avi F] [--wav F] [--kv]
[--max KEY=N] [--eq KEY=N] DUMP...` reads `fw-acap-capture --raw FILE` dumps (mode from the design id),
runs pin_fpkt + pin_anacap on them and tallies the records. Several dumps print side by side (acap vs
acap_pll, araw vs araw_pll on the same tape), with per-hour rates and (`--minutes`) a per-minute table of
LONG / sync losses / CLK / SLIP. Keys: seconds, records, packets_lost, fpga_drops, crc_errors, lines,
long, short, flagged, missing, vdrop, sync_losses, synth, resyncs, clk, slips, phase_changes, raw_long,
raw_stray, frames, spf_min, spf_max, spf_bad (frames not 1920 / 1601-1602 samples), spf5_bad (NTSC 5-frame
groups not 8008), fields, field_min, field_max, fields_odd, slots, good, damaged, repeated, black,
novideo, extra, audio_fill, audio_gaps, audio_jumps, edge_lead, edge_start_fill, edge_tail, edge_frames
(the start / stop edges, section 1: not losses), pairs_per_sample (araw, 281.25); content (always):
luma_range (p95 - p5 per frame, median; acap), chroma (mean |Cb - 128| + |Cr - 128|, median; acap),
audio_l_db / audio_r_db / audio_db (RMS dBFS; louder channel), audio_active_pct (10 ms windows above
-45 dBFS, louder channel); with --avsync (any av_* criterion turns it on): av_flashes, av_beeps,
av_pairs, av_unpaired_flashes, av_unpaired_beeps, av_edge, av_spikes, av_offset_mean, av_offset_abs,
av_offset_min, av_offset_max, av_spread, av_beep_len. Criteria `--max`, `--min`, `--eq`. Frame and field
lengths are measured from field starts and line numbers; fields cut by a sync loss, a CLK or a lost
field-start record are not measured. `--avi` writes what the app would write (YUY2 + PCM, acap).
Self-test (ctest `anacheck_synth`): synthetic dumps with 3 LONG, 1 CLK, a one-frame sync loss and a lost
packet (acap PAL / NTSC), 1 SLIP + 1 LONG + 1 CLK (araw): all counts exact, 1920 / 1601-1602 samples per
frame, 312/313 / 262/263 lines per field, 281.2500 pairs per sample.

### A/V offset: where the 0.5 ms comes from (2026-12-19, offline analysis)

The measurement: Deluxe (aplay, 21 = 23) -> composite + audio -> 500 (acap), dump
`build/hw-tests-round13-2026-12-19/r13/500-61702907/avsync.raw`. anacheck: offset +24 samples, spread 0,
15 pairs. Re-analysed offline: the decoded WAV (anacheck `--wav`, index 0 = slot 0) and the line records
(the record headers' first sample index and sample count, read through pin_fpkt by a scratch tool; not in the repo).

**Result: +24 = 26.08 (both codecs' filter delay + the playout box's AC-link phase) - 0.5 (where a step
lies between two samples) - 0.93 (where the capture's frame-start sample sits) - 0.65 (how the onset is
defined).** The video path cancels to within 0.02 samples. The frame and field definitions add nothing:
the line mapping was checked to the line. The one number that is not split is 26.08: it is the STAC9751
DAC delay plus the EMP202 ADC delay plus phi_p (0-1 sample). So the codecs' digital filters make up
25.1-26.1 samples (522-543 us) in total. No datasheet gives that figure for either chip. Unit: 1 sample
= Ts = 20.833 us = 562.5 LLC = 256 BIT_CLK. Sources: [DS] datasheet, [HDL] our source, [M] measured
in this dump, [G] guess.

**Reference: t0** = the Deluxe's LLC edge at h = 0 of line 1 of the flash frame. `flash` goes high there
(aplay_video.v:111-113) and the frame is white on all its content lines (aplay_video.v:275).

**Audio side: the beep.**

| term | samples | source |
|---|---|---|
| `flash` crosses to BIT_CLK (2 FFs, aplay_audio.v:55), and the beep starts in the next AC'97 frame: `sl`/`sr` = +-0x2000 at `fstart`, in slots 3/4 of the frame that starts there (aplay_audio.v:104-122). **No FIFO, no PREFILL:** the 2-line PREFILL latency applies to host audio only. Call the gap from t0 to that frame's SYNC phi_p | phi_p in (0.008, 1.008], **unknown per run** | [HDL] |
| The step lies between samples n0-1 and n0: after linear-phase reconstruction its 50 % point is half a sample before n0 | -0.5 | [HDL] + theory |
| STAC9751 DAC (the Deluxe has a STAC9751, not an EMP202: fpga-pinout-re.md) + cable + EMP202 ADC (500): latch, interpolator, analog, decimator. STAC9750/51 DS table 4: "Group Delay (48KHz sample rate)", max 1 ms (one figure for A/D and D/A). EMP202 DS 7: pass band 19.2 kHz, stop band 28.8 kHz, **no delay given**. Analog parts (output stage, coupling caps, AFILT anti-alias pole): < 0.1 sample | D: **unknown split** | [DS] bound only |

**Capture side: the frame-start sample B** (the first sample of the line-0 record of an F = 0 field:
pin_acap.c `is_frame_start` / `lead_align`; slot k = B + 1920 k; the flash = the slot whose mean luma
jumps, pin_anaplay.c:390).

| term | samples | source |
|---|---|---|
| aplay: EAV on the pixel bus 2.5 LLC after h = 0 (b1, ob, negedge pr: aplay_video.v:297-314) | +0.004 | [HDL] |
| ADV7179 pipeline 48 clocks + 7 ns (tPD5/6) | +0.086 | [DS] |
| SAA7113: analog 15-75 ns + 157 LLC ADCIN -> VPO, YDEL = 0 (table 79). No comb or delay line in the luma path for PAL; the PAL chroma delay line is a chroma-only average and moves no timing reference | +0.283 | [DS] |
| Sync references: the ADV puts 0H 24 LLC after the input EAV, and the SAA puts its EAV 24 LLC before the delayed 0H, so the two cancel. Rest: **captured content sits 1.08 pixels early** (aplay's 45-pixel blocks at 449.5 / 539.5 / 584.5 measured at 448.42 / 538.41 / 583.42; frame-counter block centre -1.06 / -1.11), so the capture's EAV is 2.2 LLC late | +0.004 | [M] |
| acap_llc: EAV detected at the XY byte, plus input registers (~4 LLC); then BND -> CDC FIFO -> acap_vprod S_HDR (record boundary for samples), epsilon ~0.3 us | +0.022 +-0.01 | [HDL] + [G] |
| Video lines: **no whole-line term.** F changes at line 1 on both sides (aplay f_now; SAA7113 table 10 "position of the F-bit is constant"). Checked: aplay's counter rows (lif 32, 80, 112 = lines 55, 103, 135) start at record lines 54 / 102 / 134 exactly, and content starts at record line 22 (line 23). One line would be 3.07 samples | 0 | [M] |
| A sample reaches the record producer 97 BIT_CLK after its frame's SYNC (ac97_cap.v:97-103: `smp_tog` after slot 4), plus 2-3 IFCLK (acap_vprod.v:97-98) | -0.381 | [HDL] |
| u: the phase of the 500's AC'97 grid against its record boundaries. From the record sample counts of all 625 lines of a frame (each record's first sample = B + ceil((k x 1728 - u) / 562.5)): u = 513.0-517.4 LLC, the same in every frame | +0.916 +-0.004 | [M] |
| **So B's AC'97 frame starts at t0 + 0.934 Ts** (+-0.03) | 0.934 | |

**The measurement's own definition.** The beep's 50 % point in the capture is x50 = B + 24.65 (+-0.05).
The first edge's samples are -203 then 2376, plateau ~2930. The 2nd and 3rd square edges cross zero
at +20.64 / +44.66 from the first loud sample, i.e. exactly 21 / 45 DAC samples after the first edge
(the tone counter was at ~3 at the flash, so the first half period has 21 samples). The step response
is sharp: pre-ringing -7 %, overshoot +15 %, rise within one sample. The checker's onset is the last
sample <= peak / 8 (pin_anaplay.c:421-427; level 3878 / 8 = 484), the sample before the edge:
B + 24 = x50 - 0.65. All 15 beeps are identical to +-3 LSB.

**The sum:** x50 - B = phi_p - 0.5 + D - 0.934 = 24.65, so **D + phi_p = 26.08 +-0.06**, and the
codecs' combined delay D = 25.07-26.07 samples (522-543 us). A typical sigma-delta codec of this
era has a linear-phase FIR group delay of ~10-18 / fs per direction [G], so a combined 25-26 / fs fits.
The STAC's 1 ms bound is far from it.

**Why the spread is 0, and what changes between runs.** All phases repeat exactly every flash
(50 frames = 96000 samples = 2000 tone periods; both AC'97 clocks are locked to the video). phi_p and u
are set by when each codec's AC-link started against the video, so they are random per run (codec
restart, image load). Prediction: the reported offset is 24 +-1 between runs (23, 24 or 25), never
more. A value outside 22-26 means this account is wrong.

**Side finding:** the HDL sends the beep on L and R (aplay_audio.v:122), but L in this dump is flat
(|L| <= 8 at the 99.9th percentile, apart from the spikes). That is the L conductor between the Deluxe's
output and the 500's input, the known bad cable from this round if this is that cable; else check it.

**What would pin the rest (proposal, not done).** The two splits that matter are DAC vs ADC (the
capture delay is what an acap capture of a VCR needs corrected: audio late by D_adc, give or take a per-run grid phase under one sample) and
phi_p. **One capture with the existing images, no scope or HDL:** Deluxe aplay 21 = 23, S-Video to
the 500's video input (acap, S-Video). Composite out, 75-ohm terminated, to the 500's **audio L** input
(1 Vpp, under the ~2.8 Vpp full scale). Audio R to the 500's R. On L, the PAL vertical interval shows
as a step in the mean level at line 1's 0H: the broad pulses start there, and the equalising/broad
pulse rate (31.25 kHz) is in the ADC's stop band. That step goes through the same EMP202 ADC as the
beep. Average the ~750 frames, all in phase. Then:
line 1's 0H leaves the ADV at t0 + 0.133 (0.004 + 24 LLC + 0.086), so D_adc = (L50 - B) + 0.934 -
0.133 and R50 - L50 = phi_p - 0.5 + D_dac - 0.133 (L50 / R50 = 50 % points as sample positions).
That gives D_adc and the playout box's own A/V offset, each to ~0.1-0.2 sample. Cheap additions that
make each run exact: an aplay status register latching `bc` at the `flash` edge (phi_p to 1 BIT_CLK),
and anacheck printing u from the record sample counts.

### A/V drift through the app: QR-code clip, 700 -> 500 (2026-12-19 evening, Linux rig)

Owner's ask: the ~0.5 ms offset stays, but check for **drift**. Set-up, all through the app's own paths:

- **Source:** `Z:\tests\out_PAL_25_WAV.mkv` (61 min, 720 x 576 / 25, a QR code with the frame number per
  frame, LTC timecode on the **left** audio channel; the right one is silent, so the 700's faulty right
  line-out does not matter and nothing was swapped). H.264 is not in our FFmpeg build (decoders: DV,
  MPEG-2, FFV1, PCM, FLAC, MP2), so it was converted once, losslessly in audio and frame-exact:
  `ffmpeg -i out_PAL_25_WAV.mkv -c:v mpeg2video -q:v 2 -g 12 -c:a copy qr.mkv` (1.77 GB; the analyzer
  reads it as 0 missing / 0 duplicate / offset 0.000 ms).
- **Playout:** the 700 (...60200246) with `MarvinCaptureCLI -d 60200246 --playout qr.mkv` (new CLI verb
  over `pin_playout_*`, aplay image, S-Video + composite + audio out).
- **Capture:** the 500 (...61702907) with `MarvinCaptureCLI -d 61702907 -i svideo --std pal --format
  ffv1-mkv --capture qr_sv --wait-any nosignal=00:00:10,captured=01:01:30` (session path, acap = the
  default decoder, FFV1 + FLAC).
- **Check:** the file transcoded on the Linux host to H.264 (audio copied bit-exact) and run through
  `analyze_qrcode_video.py` (QR frame numbers + `ltcdump`, Python 3.11 on the Windows PC; its per-frame
  "found audio offset" has 0.04 ms steps); per-minute medians and the least-squares slope of that offset
  over the capture by a small script (scratch, not in the repo).

**Why no drift is expected (the known reason):** on both boxes the AC'97 codec has no crystal of its own;
its clock is the SAA7113's LLC (acap-image.md "Why it works"; aplay-image.md 3.4). On the 700 the ADV7179
and the codec both run from that LLC, and aplay places 1920 samples per PAL frame by timeline line; on the
500 the codec runs from the LLC locked to the incoming video, and every frame slot carries exactly 1920
samples (pin_anacap). The host resamples nothing (48 kHz file -> 48 kHz). So audio and picture share one
clock at each end, and an offset can only be constant. (The vendor Render design was different: video
from the ADV's crystal, audio from the codec's, 2-15 ppm apart, docs/playout-analog.md.)

**Results:**

| Run | Length | Offset (audio late) | Drift | Frames |
|---|---|---|---|---|
| 1 (8 OUT transfers per endpoint) | 6.2 min (9249 frames judged) | **+0.520 ms** in every minute (p1..p99 +0.520 .. +0.520) | slope +0.05 ms/h (from the underrun minutes only; per-minute medians all +0.520) | 0 duplicate; 57 missing / undecodable and 301 audio frames missing, all after 4:08 = the playout's underruns (host load, see app-integration.md 12) |
| 2 (250 ms OUT queue) | **61 min** (89,950 frames judged, the whole clip) | **+0.520 ms** in every one of the 60 minutes (p1..p99 +0.520 .. +0.520; peak +0.52 ms) | **0.000 ms/h** | 0 duplicate; 65 missing / undecodable in two runs (clip frames 21734+35, 21796+30) and 69 audio frames, all from one 2-3 s hold of the playout thread on the loaded host (app-integration.md 12.1 item 5); capture side 91,536 frames, 0 USB loss, the 6 damaged + 2 repeated at the very end where the playout stopped |
| 3: **araw** (software decoder, S-Video, 2026-12-20) | 20.5 min (30,199 frames judged) | **+2.240 ms** in every minute (p1..p99 +2.240 .. +2.240); two more 80 s araw runs: +36.48 and +13.96 ms (below) | **0.000 ms/h** | 0 missing, 0 duplicate, 0 audio missing; capture 30,753 frames, 0 errors |

+0.520 ms = 25 samples (0.013 frame; the analyzer resolves 0.04 ms): the codecs' filter delay of analog-engine.md 3 (prediction 23-25 samples), the same
through the 700 as through the Deluxe. **No drift.**

**araw: no drift, but the offset changes from capture to capture** (2026-12-20, three araw captures of
the same clip: **+2.24 ms** (20.5 min), **+36.48 ms** and **+13.96 ms** (80 s each), each constant
within its run; acap: +0.52 ms every time). Known reason: in araw the slot grid starts at the stream
start (pin_acap `base` 0, summary "slot grid from the stream start (raw records), slot 0 at sample 0");
acap's lead-in instead waits for the first frame start and puts slot 0 there (`lead_align`). A decoded
araw frame goes into the slot that holds its first sample (pin_anacap `raw_frame` / `slot_of_pos`), so
each frame is paired with audio that starts up to one frame (0-40 ms) before the picture: audio late by
the codec delay plus the phase of the stream start against the frame grid, random per capture.

**Fixed (2026-12-20, agent "arawsync"; section 1 "araw slot grid"):** pin_anacap aligns araw's grid to the
decoder's first two locked frames one frame apart; slot 0 = the first of them. Synthetic test
(test_pin_anacap `test_araw_phase`, 24 random stream start phases, PAL / NTSC / composite, with and without
the decoder's part frame): each slot's audio starts with its frame within -2 .. 0 samples (NTSC: the
1601.6 grid adds one), against -1911 .. -15 with the old grid. Hardware (700 plays the QR clip, 500 S-Video,
80 s each, Linux, merged main; offsets to 0.01 sample from the analyzer's LTC times and frame indexes,
its csv rounds to 0.04 ms):

| Capture | Decoder | Offset (audio late) | Spread in the run | Frames |
|---|---|---|---|---|
| s2 | araw (slot 0 at sample 2603) | **+0.5525 ms = 26.52 samples** | p1..p99 26.50 .. 26.52 | 1390 judged, 0 missing / duplicate |
| s3 | araw (2753) | **+0.5315 ms = 25.51** | 25.51 .. 25.51 | 1339, 0 / 0 |
| s4 | araw (2884) | **+0.5315 ms = 25.51** | 25.51 .. 25.51 | 1338, 0 / 0 |
| h1 | acap (slot 0 at sample 305) | **+0.5315 ms = 25.51** | 25.51 .. 25.51 | 1385, 0 / 0 |
| a1 | acap (earlier build) | +0.5525 ms = 26.52 | 26.50 .. 26.52 | 1392, 0 / 0 |

araw = acap within one sample; both move by one sample between runs (the codecs' AC-link phases
against the video, section 3 above: "24 +-1 between runs"; araw adds the record map's +-1). The
"+0.520 ms" of the earlier runs is the analyzer's 0.013-frame rounding of the same 25-26 samples. The
decoder's frame start was checked on its own generator (ycdecode `Synth`): `pair_pos` = 0H of line 1
within one pair, the same reference as acap's FSTART record. (Captures r1-r3 of this agent's first
build said `--decoder software` but ran acap: main's fix 948f92c was not in it; they gave 28.49 /
26.52 / 26.52 samples, acap's run-to-run spread.)

**After a source phase change** (capture j1, araw: the 700's playout stopped at ~35 s and started again
4 s later): 33 slots decoder-unlocked, 0 repeated, 3 damaged, the grid stayed (no slot lost, audio
continuous). Before the restart +25.51 samples; after it **-802 samples (-16.7 ms, audio early)**,
constant (p1..p99 -804.5 .. -798.5): the restarted source's frames sit 0.42 frame off the grid and keep
their nearest slot. acap does the same (its grid never re-aligns either). A decoder re-lock on the same
source timing (tape dropout, snow) moves nothing (test_pin_anacap `test_araw_relock`: starts moved +-2
and +-7 lines keep every frame in its slot). **Owner 2026-12-20: no re-align**; up to one frame's worth (+-20 ms PAL) after a source
restart is fine as long as it never accumulates, and dropping / repeating frames to keep the output
timing is part of the design. **The bound, tested** (test_pin_anacap `test_acap_jumps`,
`test_araw_jumps`, PAL with two seeds and NTSC): 26 source phase jumps in one stream, 7 frames apart,
random phases (1-624 lines; NTSC 1-524) plus ten jumps of +0.42 frame in a row; acap by extra lines at
a field end, araw by the decoder's frames starting that much later. After every jump each fresh frame's
audio starts within half a frame of the frame (PAL -882 .. +943 samples, NTSC -769 .. +769 of +-800.8),
the slots stay in order with exactly 1920 (8008 per 5) samples, no fill, and each jump costs at most one
repeated (or patched-from-the-frame-before) slot or dropped frame (12-13 for 26 jumps). The offset is the
new phase against the fixed grid, so it never adds up: the grid does not move, a frame always takes the
nearest slot. acap and araw give the same numbers.

## 4. The araw decompressor (pin_rawdec) and the benchmark (anabench)

**Separation.** Three layers, each with a plain interface: (1) **pin_rawdec**, the decompressor: acap
records in (coded or not), the same records out in order with the lane sets replaced by the raw ADC bytes;
it calls only `pin_acap_decode_raw` (stateless, takes the 2-D reference line) and knows nothing about video;
(2) pin_acap + pin_anacap: phase, fill, hold, the raw byte stream (`on_raw`: the rawcap .u8 format) and the
slots; (3) the **frame decoder** behind `pin_anacap_decoder_t` (push raw bytes / pull frames with their pair
position); the Rust Y/C decoder (decode/ycdecode) plugs in through the thin optional adapter
`pin_anacap_swdec.h`, a test double or nothing. pin_acap.c is not changed: pin_anacap puts pin_rawdec in
front of it and hands it uncoded records.

**Threading.** Per **record group (segment)**, not per frame: a frame is ~1250 records (40 ms of latency
and 1250 records of work per task); the coder restarts 1-D every 64 records, so the stream splits into
independent ~64-record segments (~2 ms) without waiting for a frame. Records collect in batches (1024 =
~33 ms); a full batch is cut where no 2-D record reaches back past the cut (checked per record from the
headers and the counters, so lost records, FPGA drops and other reference distances (NTSC: 858 pairs, two
records) are handled; nothing assumes the restart period), its segments go to the worker pool (cores - 1,
at most 8; `rawdec.threads`), and the parse thread goes on filling the next batch; a batch is delivered in
order when the next one is full, by `pin_anacap_poll` once a part batch is `rawdec_hold_ms` (40) old, or at
the end. The first segment of a batch takes its reference from the previous batch's last records (complete
by then). Records without their reference (lost records) or corrupt are passed on still coded: pin_acap
decodes them itself and reports BADCODE / noref exactly as before. Test: `test_pin_rawdec` feeds the same
stream (MED + LS4, escape blocks, FPGA drops, lost packets so 2-D records lose their reference; PAL and
NTSC) straight into pin_acap and through pin_rawdec with 1 / 2 / 4 / 8 threads and batches of 1 / 7 / 100 /
1024: pin_acap's output is identical byte for byte, in the same order (also clean under ASan, UBSan and
TSan). Latency added: up to two batches (~66 ms) while streaming.

**Single thread: profile** (macOS `sample`, the araw path, relative shares; the machine was busy with
Quartus builds, so only shares are reported, no times):

| Before | Share | After the changes | Share |
|---|---|---|---|
| `pin_codec_decode_ilv` (the generic per-block decoder: predictor table read at run time) | 80 % | `dec_block_p` (one inlined copy per predictor) + `br_rice` inlined | ~87 % of the decompressor run |
| `pin_fpkt_parse_header` (CRC-32, byte at a time) | 11 % | CRC slicing-by-8 | small |
| pin_acap / pin_anacap / memmove | ~7 % | reference-line copy in pin_rawdec (was a division per sample, now a range copy) | ~8 % -> small |

What should help (to be measured on an idle machine): the per-predictor copies of the interleaved block
decoder (the line decoder had them; the interleaved one, the one araw uses, did not), the 8-byte bit refill,
`rice_k` from `clz`, and the CRC. The remaining cost is the adaptive Rice decode per sample itself
(prediction, model update), ~2 lanes x 13.5 MS/s.

**anabench** (`decode/analog/anabench`, ctest `anabench_quick`): `--threads LIST` (default `1,2,4,0`: 1 =
no worker threads, 0 = auto), `--batch N`, `--frames N`, `--seconds S`, `--u8 FILE [--skip B] [--yodd]`;
prints the load average before and after (only an idle machine gives comparable numbers), then per thread
setting `araw-dec` (pin_rawdec alone) and `araw-full` (the whole host path), then `araw-acap` (pin_acap's
sequential decode) and `acap-full`. **No numbers are claimed here:** the runs today had a load average of
~14-17 on 10 CPUs (other agents' Quartus builds). To measure: `anabench --threads 1,2,4,8 --seconds 5` on an
idle machine, and on the phone (below).

**Phone estimate** (guess, scaling only): before these changes one M1 P-core ran the araw path at ~2.8x real
time (measured earlier, machine state not recorded); a Cortex-A76/A78 big core is ~2-2.5x slower on this
code (codec-reference.md §8). With the decompressor spread over the phone's cores (4 big / 4 little
typical; segments are ~64 records so even little cores help) the decode is no longer one core's job; what
stays serial is pin_fpkt (CRC, now faster) + pin_acap's phase / audio + pin_anacap. To be measured:
`decode/analog/build-android.sh` (builds `build/android-arm64-v8a/analog/anabench` and `anacheck`; NDK 27.1
here, the pinned 29 is not installed: the newest NDK is used with a warning), then
`adb push build/android-arm64-v8a/analog/anabench /data/local/tmp/ && adb shell /data/local/tmp/anabench
--threads 1,2,4,0` (and with `taskset` for big / little cores). acap (BT.656) needs no decompression: the
phone default either way (guess).

## 5. The hook the session engine must call (for package D)

Wired 2026-12-19: `src/engine/pin_asrc_anacap.c` (capture) and `src/engine/pin_aplayout.c` (playout,
`pin_playout_*`); app-integration.md section 5 has what was done and what remains.

Capture (acap / araw image loaded, design id 2 / 4 checked):

```c
pin_anacap_config_t cfg;
pin_anacap_config_default(&cfg, design == 4 ? PIN_ANACAP_ARAW : PIN_ANACAP_ACAP, ntsc);
cfg.on_slot = session_on_slot;        /* frame (UYVY) + its PCM -> preview, sinks (AVI: swap to YUY2) */
cfg.on_raw = NULL;                     /* araw: the .u8 writer if the user keeps raw files */
cfg.user = session;
/* araw: pin_anacap_swdec_open(&sd, pin_swdec_load(...), &mc); cfg.decoder = pin_anacap_swdec_decoder(&sd); */
pin_anacap_t *ac = pin_anacap_new(&cfg);
/* USB thread, every completed bulk IN transfer (ep 0 = 0x82, 1 = 0x86): */
pin_anacap_feed(ac, ep, data, len, now_ms);
/* tick (20-100 ms, same thread or under the same lock); araw: also hands a part batch of the
 * decompressor on once it is 40 ms old, so call it before pin_anacap_coder_poll: */
pin_anacap_poll(ac, now_ms);
if (pin_anacap_coder_poll(ac, t_since_stream_start, &reg) && fpga_write(0x2a, reg) == 0)
    pin_anacap_coder_written(ac, reg, t);
/* stop: */ pin_anacap_finish(ac); /* counters: pin_anacap_stats(ac) */ pin_anacap_free(ac);
```

Not thread-safe: the slot callback runs on the feeding thread (the decompressor's workers never call
back); the sink should copy and queue. Policy: `cfg.policy` (section 1); `cfg.rawdec.threads` /
`.batch` for the decompressor. Image
registers, SAA7113 and AC'97 set-up stay as in `fw-acap-capture` (`pin_acapout_image_regs`,
`pin_acapout_codec_*`, `pin_acapout_ac97_init`).

Playout (aplay, 700 / 710 / Deluxe): `pin_anaplay_new` (writer.on_chunk = queue a bulk OUT transfer of
chunk_packets x 512 bytes on the endpoint given); stream reset (25 b0) and RUN (20 b0), `pin_anaplay_start`;
app thread `push_frame` / `push_audio` (back-pressure: -1 / partial); OUT thread
`produce(lines, lead_lines < threshold)` while transfers can be queued; tick: latch + read the status block,
`pin_anaplay_status`; stop: `flush`, RUN off. The PIXOE / codec-reset interlocks stay
pin_aplay's (`pin_aplay_guard_*`).

## 6. Test results (2026-12-19, after the revision)

Own build dir `build/agent-E` (Release, Ninja), full ctest: see the lead's report for the final count; the
failures outside this package: `pin_images` and `images_manifest_current` (the manifest, regenerated by
the lead), `test_pin_fpkt` ("guard: random read allowed", `pinnacle_cfg_request_forbidden` in src/core:
fails the same without this package's changes) and, on a heavily loaded machine, the timing test
`test_replay_preview_pacing` (passes when run alone). New / changed tests: `test_pin_anacap`,
`test_pin_anaplay`, `test_pin_rawdec` (ASan + UBSan clean; test_pin_rawdec also TSan), `anacheck_synth`,
`anabench_quick`; `test_pin_codec`, `test_pin_acap`, `test_pin_fpkt`'s CRC parts, `test_pin_aplay`,
`test_pin_acapout` pass with the codec / CRC changes (bit-exact).

test_pin_anacap covers: PAL and NTSC clean (slot k = frame k, every row in place: field order; each slot
exactly 1920 / 1601-1602 samples equal to what was sent); the policy: 3 bad rows (2 LONG, 1 SHORT) and 20
PROT rows patched from the previous frame (row mask PATCHED / GOOD checked), 400 VDROP lines (65 % of the
rows missing) -> the previous frame whole, the CLK record (counted, not malformed; the frame it cuts
-> the previous frame whole, the half frame after it dropped as a second frame for the slot), PASS (bad row as sent and marked, missing row black and marked), REPEAT for any
damage, the hook (called per damaged frame; its BLACK applied); 7 lost packets + 2 FPGA-dropped records +
4 VDROP lines through the packet layer; VCR stop of 3.5 frames (cut frames -> previous frame, no-video slots
black, audio continuous) + a one-line dropout; +200 / +300-line fields; a 2 % fast source; araw with a fake
decoder through pin_rawdec: uncoded / coded, C first on VPO (phase 1: held, then swapped), escape blocks,
lost records filled (their frames' rows patched), packets, YUY2 decoder output, NTSC, decimated, no decoder,
decoder unlocked (NOVIDEO), hold limit; the coder policy; the swdec adapter.

## 7. Needs hardware (round 13: `scripts/hw/round13-analog.sh`, `round13-longline.sh`)

**Set-up (owner, 2026-12-19):** one playout box (MovieBox Deluxe or 700-USB, running aplay) feeding S-Video
AND composite at once, and two capture boxes recording at once (any two of the 500, 510, 700: one on
S-Video, one on composite); the playout box's audio out to both capture boxes (a Y cable). Capture on the
700 counts too (as a capture box; a box is never playout and capture in the same run: one image at a time).

**The library** `scripts/hw/round13-lib.sh` (sourced by the round-13 scripts; package A's
`round13-drive.sh` is to move onto it later):

- Roles from the environment or `--conf FILE` (a shell file): `PLAYOUT=deluxe|700|710|none[@SEL]`,
  `CAPTURE="500:svideo 510:composite"` (`MODEL[@SEL]:INPUT`), `STD`, `OUT`, `TOOL`, `CLI`, `ANACHECK`.
  SEL = the USB id (`usb:BUS-PORT.PORT`, as `MarvinCaptureCLI --list-devices` prints it) or the label
  serial (last digits). The units are found from `--list-devices`; the scripts then always pass the USB
  id with `-d` (stable across our firmware's takeover and the Deluxe's re-enumeration).
  **Tool support:** `MarvinFpgaTool -d` and `MarvinCaptureCLI -d` both take an id or a serial
  (`pin_devsel_pick`): no gap. Small gap: the listing is a text table (parsed with sed); a
  machine-readable listing (`--list-devices --kv`) would be sturdier.
- Per-box directories `OUT/MODEL-SERIAL/` (or `MODEL-usbBUS-PORTS` when the serial is not known), logs
  and dumps named by step; `OUT/summary.txt` gets one line per box and step.
- Captures: our firmware (skipped when it runs) and power, the image loaded on each box first, then all
  `fw-acap-capture` runs start together (background) and are waited for; `anacheck` per box with the
  step's criteria. `--dry-run` prints every command (with stand-in units when none are attached).
- **USB bandwidth rule:** each capture box on its own USB bus (root hub / controller), unless the boxes'
  rates fit one bus: acap ~21.5 MB/s, araw coded ~11 (uncoded 27), USB 2.0 bulk ~35-40 MB/s in practice,
  so the limit per bus is `BUS_MAX_MBS` = 30. Two acap on one bus (a hub, a dock, one controller) are
  refused (`R13_FORCE_BUS=1` to try anyway); two coded araw fit; a box behind a hub gets a note. The bus
  is the number in the USB id (libusb's bus = one root hub; on macOS one per controller; a USB 3 hub puts
  all its USB 2 devices on one bus). The playout box's internal sources use no USB bandwidth.
- Disk: transfer dumps are ~1.3 GB per minute per acap box; the scripts check free space
  (`R13_DUMP=0`: no dumps, as `round13-longline.sh` uses by default).

**S-Video and composite out at once (aplay):** yes, with no HDL change: the ADV7179's DAC matrix MR3 = 0x08
gives DAC A = Y, B = CVBS, C = C (adv717x-reference.md §5) and MR1 = 0x10 powers all three DACs; on the 700
they go to the S-Video (ST18) and composite (ST4) jacks (board-unknowns.md, settled). This is what the
vendor writes and what the earlier aplay tests used; `r13_playout_setup` writes it explicitly (MR0 0x05 PAL /
0x00 NTSC, MR4 0x10 NTSC pedestal, FSC per standard, TR0 0x08, TR07 toggle) together with the SAA7113 VPO-off
check, the codec (AC-link, VRA off, PCM unmuted) and the source (21 = 11 bars + tone, 23 counter + flash +
beep). **Needs hardware confirmation:** the Deluxe's jack wiring (same encoder registers; DAC to jack not
traced), both outputs live at once on either box, and whether the internal sources need RUN (guess: no,
as in round 2). There is no host code for the encoder set-up in the core yet (the session's aplay path is
package D's / later work).

**Steps** (`round13-analog.sh [--dry-run] [--conf F] [--out D] STEP [SECONDS]`):

1. `devices`: roles, buses, hub depth, the bandwidth check; nothing loaded.
2. `first510`: first contact with the 510-USB (PID 0223; our firmware and images untested on it): probe on
   the vendor firmware, takeover without re-enumeration (`fw-load --full`; it refuses on a descriptor
   difference: then stop and report), probe ours, info, power up, acap load, registers (magic 4D, design 2)
   and the SAA7113, a 10 s capture checked by anacheck. Untested on the 510: the takeover, the PID 0223
   path, POWER on PA1 / IFCLK 48 MHz, the same FPGA pinout as the 500. Only a replug brings its vendor
   firmware back (no EEPROM dump for `fx2-restore-vendor`).
3. `stable`: playout bars + tone; 300 s acap, then araw (coded), on all capture boxes at once: 0 LONG / CLK
   / sync losses / SLIP / packet loss / audio fill, every frame 1920 samples, every field 312/313, 281.25
   pairs per sample, per box.
4. `vcr`: the same tape section on acap, acap_pll, araw, araw_pll, all capture boxes at once (the VCR's
   S-Video to one, composite to the other, if it has both), compared per box side by side.
5. `stop`: VCR stop / play / cable unplug during an acap capture (`STOPS=n`): every slot delivered, 0 audio
   jumps / fill, sync losses = n, per box.
6. `avsync`: playout counter + flash + beep (21 = 23) into every capture box: the A/V offset per box
   (guess: < 2 ms, codec DAC + ADC), spread <= 2 samples; pass also needs the flash count (secs x fps /
   50, +-1), every flash paired and no beep left over, at most AV_MAX_SPIKES (0) spikes; `stable` also
   checks the content (luma spread, chroma, tone level / coverage), so a black / silent player fails.
   2026-12-19 (Deluxe -> 500 composite, 30 s): 15 flashes, 15 beeps (R only), 15 paired, offset +24
   samples (+0.50 ms), spread 0; 12 single-sample full-scale spikes (L 2, R 10). The host clip through
   pin_anaplay needs a
   streaming path in the tool or the session (open item 3).
7. Not scripted: araw through the real decoder (marvindecode; pair_pos semantics assumed), and the phone
   (anabench on an arm64 phone, section 4).

`round13-longline.sh` (package B's LONG-line series) runs on the same library: every step on all capture
boxes at once (summary per box and run), bars + tone from the playout box when `PLAYOUT` is set, no dumps.

## 8. Open items / decisions

1. Done (package B): pin_acap accepts CLK records (line flags b7); pin_anacap's workaround is removed.
2. **NTSC geometry:** pin_acap's NTSC rows (guess: active from frame lines 20 / 283) differ from aplay's
   window (23-262 / 285-524, the DV lines) by 3 / 2 lines. Settle with the SAA7113 on hardware, then make
   both agree.
3. Done (2026-12-19 evening): the host A/V clip plays through the app's path, `MarvinCaptureCLI
   --playout avsync` (pin_playout_*); files with `--playout FILE` (section 3, A/V drift).
4. Phones: measure anabench with threads (section 4) before araw is offered there; acap as the phone
   default (guess).
5. LONG lines: a bad row under the policy, counted, nothing else (owner 2026-12-19: to be fixed at the
   source).
6. Concealment experiments (later): the policy and the per-slot row states are in place; a tool that
   renders the strategies side by side for given USB stall lengths is not built (owner: not now).
7. **To do (owner 2026-12-20, later): the software decoder's speed.** Composite 3-D is 0.37x on one
   thread, 1.34x on 4, 2.35x on 8 (above; machine busy): marginal on a slow computer, and a 2-thread
   machine stops with DECODE_SLOW. Profile per stage and thread (PAL composite 3-D, tape comb, S-Video),
   then SIMD (x86-64-v2 / v3 builds exist, aarch64 NEON for macOS arm64), data layout, fewer passes and
   allocations, thread scaling 1-16; bit-identical output where the algorithm is unchanged (the
   determinism tests). Goal: comfortably real time on a 4-core laptop-class CPU for the default paths.
   Also later: a full 3-D transform comb with one frame of latency (not built).
