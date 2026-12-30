# Analog engine: capture assembly and playout feed

The host side of analog capture (acap / araw images) and analog playout (aplay image): from USB
transfers to frame slots with exactly their audio, and from frames + PCM to aplay line records. Plain C,
hardware-free, unit-tested; used by the session (`marvin_asrc_anacap.c`) and the playout
(`marvin_aplayout.c`). The images: [fpga-acap.md](fpga-acap.md), [fpga-aplay.md](fpga-aplay.md); the
packets: [stream-format.md](stream-format.md); records and audio packets:
[fpga-acap.md](fpga-acap.md#record-format); the coders: [codec.md](codec.md); how the app
wires it: [core-runtime.md](core-runtime.md).

## Files

| File | What |
|---|---|
| `src/engine/marvin_anacap.{c,h}` | capture assembly: USB transfers -> output frames (UYVY frame + its PCM), every frame once, concealment policy, counters, araw coder control |
| `src/engine/marvin_afit.{c,h}` | fits the audio to the frames: offset filter and controller, resampler |
| `src/engine/marvin_rawdec.{c,h}` | the araw decompressor on worker threads (coded records in, the same records decompressed out, in order) |
| `src/engine/marvin_anacap_swdec.h` | adapter: the software decoder (`marvin_swdec.h`, marvindecode / decode/ycdecode) as marvin_anacap's raw frame decoder |
| `src/engine/marvin_ajoin.{c,h}` | the join of video records and audio packets by sample index |
| `src/engine/marvin_acapline.{c,h}` | acap's line coder ([coder A](codec.md#coder-a-acap)): decoder and reference encoder |
| `src/engine/marvin_acap.{c,h}` | records, audio gap fill, Y/C phase, fields and frames (used by marvin_anacap) |
| `src/engine/marvin_asrc_anacap.c` | the session's analog source: image, set-up, the USB ring, marvin_anacap |
| `src/engine/marvin_keepup.{c,h}` | host buffer sizing and the keep-up verdict (DECODE_SLOW) |
| `src/engine/marvin_anaplay.{c,h}` | playout feed: frames + PCM -> aplay line records, underruns, status extension; the A/V sync checker |
| `tests/engine/test_marvin_anacap.c`, `test_marvin_anaplay.c`, `test_marvin_rawdec.c`, `test_marvin_keepup.c`, `test_marvin_asrc.c` | unit tests |
| `tests/engine/anacap_synth.h` | synthetic acap / araw record streams and packets (tests, bench, anacheck self-test) |
| `decode/analog/anacheck.c` | analysis of `fw-acap-capture --raw` dumps (VCR comparison, LONG lines, A/V offset); ctest `anacheck_synth` (`tests/check_anacheck.cmake`) |
| `decode/analog/anabench.c` | decode benchmark (desktop / Android arm64); `anabench --quick` for a short run |
| `decode/analog/u8dump.c` | a rawcap `.u8` file as an araw `--raw` dump, for replays with the real decoder |

## Capture pipeline

`marvin_anacap_feed(ep, transfer)` -> marvin_fpkt (merge, loss, CRC) -> [araw: marvin_rawdec] -> marvin_ajoin (each
record with its samples; the audio packets come on EP 0x81 or, on the direct route, 0x86, outside marvin_fpkt)
-> marvin_acap (records, coded lines, audio gap fill, Y/C phase, fields) -> marvin_anacap -> `on_slot` once per
frame slot.

**Join** (marvin_ajoin): record k goes out as soon as the audio has reached record k+1's sample index (equal
indexes, a stopped codec: at once); with a hole when a later audio packet has arrived; without its missing
samples ("given up") when the records are 200 ms ahead of the audio, or more than 6,400 records / 8 MB are
held. Samples that come after their record went out are dropped (late). So a loss on either path never moves
audio against video.

**Stop edge:** the stream ends where its audio ends. At the flush, records that start more than
`MARVIN_AJOIN_TAIL` (134) samples past the last audio sample are not delivered (`tail_records`: the FPGA sends
whole packets only, and on the direct route up to seven wait for their USB packet, so the video runs a little
ahead of the audio at the end; no loss).

**Line decoder:** acap's lines are always coded and marvin_acap decodes them
(`marvin_acapline_decode`). A line that does not decode is a missing row (`lines_badcode`), concealed by the
policy below; it counts as transport loss. Speed (anabench `acap-line`): ~300 M samples/s on the Windows PC,
~180 M on the Linux host, 20.7 M needed; arm64 (phones) not measured.

**Time base = the audio sample count** (the codec runs from LLC, so samples are locked to the video).
Slot k = samples [B + floor(k x spf), B + floor((k + 1) x spf)): PAL 1920, NTSC 1601 / 1602 (8008 per 5).
Every slot is delivered, in order, never skipped, with exactly its samples. A second frame for a slot is
dropped (`frames_extra`); audio lost in transport is filled, exactly as many samples as the index shows,
and concealed (below; `A_FILLED`, `audio_fill`); jumps over ~0.68 s are not filled (`audio_jumps`).

**Audio gaps** (marvin_acap `gap_fill`): samples are missing when audio packets were lost (the FPGA's audio
FIFO or the FX2's ring overflowed in a long host stall, or a USB loss); the sample index of the next packet or
record shows exactly how many. The fill is always that many samples (the slot clock counts them;
`audio_fill` / `audio_gaps`), but a hard cut to 0 and back pops, so it is concealed. A gap shorter than
`MARVIN_ACAP_FADE` waits for the first sample after it (the records' indexes keep their positions exact
meanwhile); a longer one is filled at once:

- **Up to 96 samples (2 ms, `MARVIN_ACAP_INTERP_MAX`)**: a straight line per channel from the last emitted
  sample to the next record's first (`audio_gaps_interp`). No step; over 2 ms or less the missing content is
  a dull spot, not a click. A longer line would be an audible dropout anyway.
- **Longer** (or the end of the gap is not known yet): the fill starts with the audio before the gap mirrored at
  its last sample (`x[e+k] = x[e-k]`: continuous, real spectral content) under a raised-cosine fade-out over
  min(gap, 144) samples (3 ms, `MARVIN_ACAP_FADE`), then silence; the 144 received samples after the gap fade
  in (raised cosine). The largest step stays the signal's own plus the fade slope (test: a 1 kHz sine at
  -4 dBFS, step 2616 against 20000 with zeros).
- Fading the real audio *before* the gap would need a lookahead (delaying `on_audio` by the fade length);
  the mirrored continuation gives the same edge without it. A short gap during a fade-in aims at the next
  sample as it will go out (faded).
- `audio_plain_fill = 1`: zeros as before (exact-compare tests, e.g. test_marvin_acapout's WAV check). Jumps
  and the unaligned start fill (`audio_start_fill`) stay unfilled / silence.

**Off-speed source:** LLC is line-locked to the source, so a source 2 % fast gives 2 % more lines and
samples per host second; slots stay 1920 samples, nothing is resampled or dropped, the file plays 2 % slow
with picture and sound together. `stats.speed` = samples per host second / 48000.

**VCR stop / unplug:** the SAA7113 free-runs, the FPGA makes synthetic lines: NOVIDEO black slots, audio
continuous, `sync_losses` +1 per run; frames come back at the first field start after RESYNC. Irregular
fields (trick play) are shown as they come; frames never go backwards.

**CLK records** (`_pll` images): counted (`clk_restarts`; marvin_acap's `clk_records`). In BT.656 a CLK record
closes the frame being built (a new time base); of it and the half frame after it the one with more rows is shown
(`frames_extra`). araw: the CLK only counts and lets the
coder control follow a Y/C phase change.

## Slot 0, start and stop

**acap** (marvin_acap `align`, default on for BT.656 records):

- **Slot 0 = the first whole frame**: the grid starts at the first frame start B (the FSTART record of a
  `first_f` field, line 0), so each slot's audio starts with its frame (NTSC +-1 sample). The lead-in before B makes no slot
  (`frames_lead`, `audio_lead`). Sample positions stay the FPGA's index (`first_sample` = device time). The
  FPGA's first record's index is 0-3, not 0 (samples before the first record opened are counted).
- No frame start within `align_max` (2 slots): the grid starts at sample 0 and the lead-in audio is
  delivered; the samples before the first record are silence counted `audio_start_fill`, not a gap.
- **Stop**: the frame being built at `flush` is `frames_cut`; if it is a video frame, neither its slot nor
  any later one is delivered (`audio_tail`).
- Counters: `audio_lead`, `audio_start_fill`, `frames_edge` (lead + cut + unemitted), `slot0_sample`,
  `aligned`; anacheck `edge_*`. `repeated`, `damaged` and `audio_fill` count only real losses.

**araw**: nothing is delivered until two decoded frames in a row are locked and one frame apart (+-2.5
samples); slot 0 = the first of them (B = its sample position). No such pair within `raw_align_max` (1 s):
slot 0 = the last frame that came, not locked (`aligned` 0); the audio follows once the decoder locks.

marvin_anacap takes every frame as it ends (marvin_acap `on_every`, the software decoder's frames); marvin_acap's own slot grid is
only for the tools that use it directly (`MarvinFpgaTool`).

## Every frame once, the audio fitted to it

Owner, 2026-12-23 (before: a fixed grid, frames dropped / repeated to fit it, audio up to half a frame off
after a jump). The output is constant 25 / 29.97 fps, never VFR: output frame k is one frame period and has a
frame period's samples (1920; 8008 per 5).

- **Frames** (`emit_next`): every frame received is delivered once, in order. If none starts within half a
  frame of where the next one is due, a stand-in fills that frame period (concealment policy), so the file
  keeps the source's time: lost data, no signal, a jump of more than half a frame.
- **Not a frame**: a part less than half a frame long before the next start (cut by a jump or a CLK record).
  Of the two the one with more rows is shown (`frames_extra`). The software decoder does the same itself;
  it has no frame grid of its own any more.
- **Audio** (`marvin_afit.{c,h}`): the offset (frame start - audio position) is the median of the last 5 frames.
  Below 48 samples (1 ms, 15 lines) nothing happens and the samples are **copied bit for bit**: a steady
  source, also an off-speed one, is never resampled (its codec clock follows its lines). Above it the audio is
  read up to 1 % faster or slower, eased in and out, until the offset is 0; then copied again (0.4 frame: about 2 s).
- **Frames of another length** (524 / 624 lines, trick play): after 8 frames (25 when it is under 8 samples a
  frame) the audio follows that length, up to 5 %; this pitch change is the source's own.
- **More than 0.75 frame off** (jumps faster than they can be worked off): a cut with a 5 ms crossfade
  (`audio_cuts`).
- Unlocked frames are shown but their positions do not steer the audio.
- Resampler: windowed sinc, 32 taps, no state between slots, about 90 dB (test). libswresample is not in our
  FFmpeg build, and its blocks do not come out at an exact count.
- Flags and counters: slot `A_FITTED`, `ntaken`; `audio_fitted`, `audio_cuts`, `av_offset`, `av_offset_max`
  (in the log line at the end of a stream). `speed` (source speed) is measured and shown, nothing uses it.

Tests: `test_follow`, `test_acap_jumps` / `test_araw_jumps` (26 random jumps per stream), `test_afit_resample`.

## Concealment policy

`marvin_anacap_policy_t` (owner 2026-12-19). A row is *missing* (its line never came: lost packets, FPGA
drops, VDROP, a coded line that does not decode, a field cut by a sync loss or CLK) or *bad* (it came flagged: LONG, SHORT, NOEAV, PROT, FVCHG,
TIMEOUT, LOST; araw: records lost, not decodable, or flagged LONG / SHORT / STRAY / TIMEOUT / LOST, and ~3
lines before a SLIP).

| Case | Default | Flags |
|---|---|---|
| good frame | shown | 0 |
| bad + missing rows <= `heavy_frac` (0.5) | `light` = PATCH: those rows from the previous frame | `V_DAMAGED` |
| more than half bad / missing | `heavy` = REPEAT: the previous frame whole | `V_REPEATED` + `V_DAMAGED` |
| no frame for the slot | `missing` = REPEAT | `V_REPEATED` |
| sync loss (synthetic lines), no frame | `novideo` = BLACK | `V_BLACK` + `V_NOVIDEO` |
| decoder vertically unlocked | `unlocked` = PASS | `V_UNLOCKED` |
| before the first frame | black | `V_BLACK` |
| araw without a decoder | nothing (video NULL) | `V_NONE` |

Each case takes PATCH, REPEAT, BLACK or PASS (as received: bad rows as sent, missing rows black). An
optional hook (`decide`) sees each damaged frame and may change the choice. Every slot carries `conceal`
(what was done) and `rows` (per row GOOD / PATCHED / BAD / MISSING). "Previous frame" = the last frame
shown fresh. marvin_acap hands every frame over (`max_bad_rows` unlimited), so the policy alone decides.

**LONG lines** are bad rows like any other flagged line, counted per flag; no special handling (owner: the
cause is to be fixed at the source).

**Unlocked** (`V_UNLOCKED`): marvin_acap marked the slot, the SAA7113's status (0x1f HLVLN, from the session's
status poll, acap: `marvin_anacap_set_decoder_lock`) says not locked, or (araw) the software decoder's frame
is NO_VLOCK. `policy.unlocked` decides: PASS (default), BLACK or REPEAT. Unlocked slots are not counted
good (`slots_unlocked`). The session control **MARVIN_CTL_UNLOCKED** (settings `[Analog] unlocked`, CLI
`--unlocked`, the desktop GUIs' "Lost sync" option; not on Android) sets it live.

**Transport loss:** every slot carries `transport_loss` (records lost or dropped while its frame was made):
a repeated frame is logged as "came short ... USB" only then, else as "damaged at the source"
(`MARVIN_DROP_ANALOG_DAMAGED`).

## Fields without a field start

Found on a worn VHS copy (2026-12-20): the SAA7113 kept its V blanking every 312/313 lines while its F bit
stopped toggling for 2-7 fields, so fields merged into one of up to 2180 lines (the FPGA's line number
saturates at 0x7fe / 0x7ff) and source frames were lost. marvin_acap now:

- keeps a **host line count** (one per BT.656 record plus the gaps the line numbers show) and places rows
  from each field's first active line;
- **cuts a field at the end of V blanking** when no field start came and 280-350 lines (NTSC 235-294)
  passed: parity = the other one, field number + 1 (`fields_vcut`);
- a field start begins at the end of its V blanking; **parity follows the alternation, not F**, while
  locked (F came inverted for a few fields after a stuck stretch); F is followed after 4 disagreeing
  field starts in a row, while unlocked, after a dead field and for the first field (`parity_alt`);
- **dead field**: 700 lines (NTSC 588) with no start and no valid cut: the frame is closed, its lines not
  placed (`lines_dead`), slots NOVIDEO until a start or cut (`fields_dead`); at most 288 rows per field;
- **unlocked**: 3 V periods in a row outside 310-315 (NTSC 260-265) until 2 in range (`unlocks`,
  `vperiods_bad`, `fields_unlocked`); those fields' slots are marked unlocked, also retroactively (the
  latency covers 3 fields). Single odd periods stay locked.

Measured on that tape (anacheck): 1501 slots = 1478 good, 22 damaged, 0 repeated (before: 11 repeated and
3 source frames lost); 20 fields cut at V blanking, 3 unlocked stretches. Fields whose F is inverted
against their timing are placed one frame line high (a slight comb on those frames).

### Fields in the wrong place (short loss of vertical sync)

Found on a VHS tape (510, composite PAL, 2026-12-26): five V periods of 321, 317, 305, 309 and 310 lines, together
exactly 5 x 312.5. The tape's timing never changed; the SAA7113 ended its V blanking late and F came late or not at
all, so three fields were placed 9, 10 and 2 lines too high against the one before: two frames with a doubled picture.

marvin_acap (`cadence`, only with `on_move`, so in marvin_anacap) keeps the source's cadence (PAL 313 / 312, NTSC 263 /
262 lines from one end of V blanking to the next). While V is more than a line off it, fields are placed as described
above and remembered (up to 15). Then:

- **V ends on the old cadence twice in a row**: the timing never changed. The fields placed elsewhere are moved
  (`on_move`: marvin_anacap shifts the rows of the frame it still holds, and its position), their unlocked marks are
  taken back (`fields_moved`).
- **V keeps another cadence for 6 periods, or none for 15 fields** (a new recording, snow, a gap, pull-in): nothing is
  moved, the new cadence counts from there.

The **latency is 3 slots** (before: 1.5; the example needs 1.54). It covers 6 disturbed fields; one whose frame is
already out stays as it was shown (`fields_unmoved`). A moved field's first or last rows are missing (the decoder
called those lines blanking, so they came without video) and patched from the previous frame.

**Why not by the picture's content** (measured, 5 minutes of a hand-held camera, fields correctly timed): the best
match against the field before moves 4 % of them by 3 lines or more, against the one 5 fields before 42 %: a pan looks
the same as a displacement. As a check of the cadence it added nothing on the recordings we have.

Measured (anacheck): the example: 3 fields moved, 2 frames patched, 0 unlocked, the fields' mismatch 9.3 and 7.8 lines
-> 0.3 and 0.2. The worn tape above: one field moved by 8 lines and one by 1, the snow, the gap and the pull-in as before. 5
minutes without an event: nothing touched. Test: `test_acap_vsync_loss`.

### Own field timing (noise over the vertical interval)

Found on an NTSC VHS tape with the tracking set so that its noise lies over the vertical interval (510, composite,
2026-12-27, 60 s). The SAA7113 reports "locked" all the time, but its V ends a line late or early in about half of the
fields, 9-10 lines late now and then, and for 1.5 s anywhere (up to 14 fields in a row 6 lines late). The tape's lines keep
the 263 / 262 rhythm throughout: after the 60 s, and after that stretch, V is on the same timing.

marvin_acap (`fw_*`, only with `on_move`) then times the fields by its own line count:

- **On**: of the last 32 ends of V at least 26 are within 2 lines of one 263 / 262 (313 / 312) timing, but at least 6 of
  those not on it. A steady decoder never gets there, so those tapes go the ways described above, unchanged.
- **While on**: fields begin by the count (`fields_timed`), with the parity alternating; V and F are only watched. Lines
  the chip called blanking are missing and patched. Fields count as unlocked ("no sync") only once fewer than 3 of 80 V came
  near the timing, until 8 in a row do; they are still placed by it.
- **Off** (V is followed again): V keeps another timing for 30 fields (a new recording; until then its picture is rolled,
  0.5 s), or hardly comes near this one for 800 fields (13 s of snow), or is exactly on it 200 times in a row (steady again).
  25 in a row late (or early): the timing moves by a line.

These are that patient because the chip is that wrong: in 4 minutes of the tape it lost V several times, for up to 9 s, ran at
271 lines a field or stayed on wrong places for up to 14 fields in a row, and came back to the old timing (within a line) each
time.

Lines of mostly zeros (the data slicer's, sent as video when the chip's field timing is off; green rows) count as missing.

Measured (anacheck; displacement of each field against the one before of the same parity, best match):

| | V followed | own timing |
|---|---|---|
| 60 s: fields a line off | 1084 of 3642 | 31 of 3592 (10 before it starts, 20 the camera's own shake) |
| 2 lines or more | 56 | 0 |
| slots good / damaged / repeated / unlocked | 1557 / 234 / 30 / 21 | 1635 / 157 / 5 / 0 |
| 4 minutes: slots good / damaged / repeated or black / unlocked | 5760 / 1192 / 207 / 603 | 4939 / 2203 / 52 / 193 |
| 40 s of these with the 9 s loss: fields a line off / more | 439 / 535 of 2398 | 91 / 23 (the camera moves) |

(Damaged: frames with patched rows. More of them than before because rows the chip blanked, or sent as filler, now show
as missing in a picture that is in place.) The two fields' rows are half a line apart as they should be (measured to a quarter
of a line in all recordings).

The PAL recordings we have (three from a steady deck, the worn tape) come out byte for byte as before (the 5-minute one:
by its counters). Test: `test_acap_vsync_noise`.

The software decoder has its own flywheel for both (decode/ycdecode/README.md, "Fields").

## araw specifics

- **Records**: decompressed by marvin_rawdec before marvin_acap; lost records are filled with repeats of the last
  pair (the time base stays exact); records before the Y/C phase is known are held (up to `raw_hold_max`,
  1 MiB) and released Y first (beyond: passed as they came, `raw_unknown`). The bytes go to `on_raw` (the
  rawcap `.u8` format; [Raw samples](#raw-samples)) and to the frame decoder (`marvin_anacap_decoder_t`: push / pull / drain / wait).
- A decoded frame's `pair_pos` is mapped to a sample position through the records' first-sample indexes
  (a 16384-record map), then slotted with a latency of 3 slots. The decoder's `pair_pos` = 0H of line 1
  within one pair (checked on its own generator), the same reference as acap's FSTART.
- The decoder's own stand-in frames (`MCD_FRAME_REPEATED`) are ignored (marvin_anacap repeats itself);
  `MCD_FRAME_UNLOCKED` / NO_VLOCK frames make the slot V_UNLOCKED; rows the decoder did not renew
  (`MCD_FRAME_PARTIAL`, `stale`) are bad rows. A frame's bad rows come from the pair ranges of its bad
  records, mapped to rows by the BT.656 line numbers of the geometry.
- **Standards on araw**: PAL (B/D/G/H/I), NTSC-M, NTSC 4.43 and PAL-60, S-Video and composite
  (`marvin_asrc_raw_standard`); PAL-M, PAL-N, NTSC-J and SECAM stay on acap (the session restarts on acap).
  With Auto the decoder finds the 60 Hz colour system itself (`MCD_AUTO_COLOUR`), without a restart;
  the session shows what it reports (`mcd_status_t.standard`, `marvin_hw_analog_status_t.sw_std`).
- **Whole frames** (`MARVIN_CTL_SW_FULL_FRAME`, `--full-frame`; `MCD_FULL_FRAME`): the source's geometry is
  864 x 628 / 528, the picture at 144,46 / 144,38 (`marvin_anacap_config_t.full_y`: bad records in the vertical
  interval are then bad rows too). Fixed at open: a change is a new bring-up, as for the field order. Same
  pixel aspect as 720; the preview's display aspect is widened to match. Layout: decode/ycdecode/README.md.
- **Coder control** (register 2a): `marvin_anacap_coder_poll` / `_coder_written`: off until the Y/C phase is
  known, then `marvin_acap_coder_reg(3, ntsc, phase)`; after 0.5 s without a phase on with Y taken as the 1st
  byte, rewritten when the phase shows; later a phase change is followed only after a CLK record.
- **Decoder waits**: a due slot without its frame waits for the decoder's oldest piece in flight
  (`mcd_wait`, decoder ABI 4) until that frame or a later one is out, so input pushed faster than real time
  (a replay, the backlog after a host stall) never turns slots into repeats (`dec_waits`). Measured on a
  replay: 32 repeated slots -> 0.

## Raw samples

`MarvinCaptureCLI --decoder software --write-raw-samples BASE` (`marvin_session_set_raw_samples`, a developer
option) writes the bytes the decoder gets (`on_raw`, so after decompression, the Y/C phase hold and the
fill of lost records) into files, one byte per sample at the line-locked 13.5 MHz (864 samples a line
PAL, 858 NTSC). The names carry the format, the rest follows from it and the file size: S-Video as
`BASE.pal.y.u8` + `BASE.pal.c.u8` (sample i of one is sample i of the other), composite as
`BASE.pal.cvbs.u8`; `ntsc` in place of `pal` for NTSC (`marvin_rawsamples.[ch]`, test
`test_marvin_rawsamples`; the hook in `test_marvin_asrc`). The session makes the writer at the first araw open
and keeps it across re-opens; every run after the first is appended and is a break in the time base: the
log says at which sample it starts. A run with another input or standard is not written. Writing starts when the input comes up, not with `--capture`, so a capture
next to it holds the same pictures the files decode to. Existing files are never written over; with the
hardware decoder nothing is written (logged). `ycdec BASE` decodes them offline
(`build/<platform>/core/ycdec`, built with the decoder; decode/ycdecode/README.md).

## The araw decompressor

**Layers**: (1) marvin_rawdec: acap records in (coded or not), the same records out in order with the lane
sets replaced by raw ADC bytes; it calls only `marvin_acap_decode_raw` and knows nothing about video;
(2) marvin_acap + marvin_anacap: phase, fill, hold, `on_raw`, slots; (3) the frame decoder behind
`marvin_anacap_decoder_t` (the Rust decoder through `marvin_anacap_swdec.h`, a test double, or none).

**Threading per record group**, not per frame: the coder restarts 1-D every 64 records, so the stream
splits into independent ~64-record segments (~2 ms). Records collect in batches (1024, ~33 ms); a full
batch is cut where no 2-D record reaches back past the cut (checked per record, so lost records and other
reference distances are handled), its segments go to the worker pool (cores - 1, at most 8;
`rawdec.threads`) while the next batch fills. A batch is delivered in order when the next one is full, by
`marvin_anacap_poll` once a part batch is `rawdec_hold_ms` (40) old, or at the end. Records without their
reference or corrupt pass on still coded: marvin_acap decodes them and reports BADCODE / noref as before.
Latency added: up to two batches (~66 ms). `test_marvin_rawdec`: output identical byte for byte to marvin_acap
alone, with 1-8 threads and batch sizes 1-1024 (clean under ASan, UBSan, TSan).

**Single-thread cost**: the adaptive Rice decode per sample dominates (~87 % after inlining one block
decoder per predictor); CRC-32 in marvin_fpkt is slicing-by-8 (it was 11 %).

## Keeping up

- **Host buffer** (`marvin_usbring`, USB thread -> run thread) sized for a 3 s host stall at the stream's
  highest USB rate (`marvin_keepup_ring_bytes`): araw 87 MB (29 MB/s uncoded S-Video), acap 70 MB
  (sized for 23.3 MB/s, coded pure noise; a real picture is 7-10 MB/s, so it lasts ~7-9 s); phones 8 MB. The writer queue in front of the disk is 512 MB (~25 s).
- **Verdict** (`marvin_keepup.c`, each tick on the run thread): CANNOT when the ring is 80 % full and no
  emptier than a second before, 95 % full, the lag grew by >= 250 ms in each of two 10 s windows without
  the ring running empty, or a transfer was thrown away. A stall it absorbs shows as BEHIND, then OK.
  CANNOT ends the capture with **MARVIN_STOP_DECODE_SLOW** (GUI dialog, CLI exit 4), the file complete up to
  there. Status: `analog_buffer_percent`, `analog_buffer_lag_ms`, `analog_behind` (CLI "behind N s
  (buffer P %)"); `marvin_analog_stats_t` `host_buffer_*`, `host_lag_*`, `host_lost`, `host_behind`.
- **Decoder speed** (ycdec, Ryzen 9 5950X, busy machine; multiples of real time with 1 / 2 / 4 / 8
  threads): PAL composite 3-D comb 0.37 / 0.70 / 1.34 / 2.35; PAL composite VHS (tape comb) 0.57 / 1.25 /
  2.35 / 4.27; NTSC S-Video 3.9 / 8.7 / 11.2 / 11.1. A 2-thread machine stops with DECODE_SLOW on
  composite 3-D.
- Hardware (2026-12-20, composite araw coded, ~4 MB/s): 1 decoder thread -> DECODE_SLOW after 30 s, the
  file 293 frames, 0 dropped / repeated; default threads: 40 s, buffer <= 152 KiB, never behind.

### USB bandwidth per bus

USB 2.0 bulk moves ~35-40 MB/s in practice, so ~30 MB/s per bus is the working limit. acap is ~7-10 MB/s
(23 at worst, pure noise), araw coded ~11 MB/s (uncoded ~27): two or three acap units with real pictures, or
two coded araw units, fit on one bus (a hub, a dock, one controller); units that see noise, or an uncoded araw
stream, want a bus of their own. A USB 3 hub puts all its USB 2 devices on one bus. A playout unit's internal
test sources use no USB bandwidth.

## Counters

`marvin_anacap_stats_t`, for the UI and logs: slots (good / damaged / repeated / black / novideo / unlocked),
fields cut at V / dead, unlocks, odd V periods, frames extra / late / rejected; lines, LONG, SHORT, other
flags, missing, VDROP, coded lines and their bytes, undecodable (`lines_badcode`), rows missing / concealed; sync losses, synthetic lines, resyncs, CLK, field parity;
raw records / lost / fill bytes / LONG / SHORT / STRAY, Y/C slips, Y/C phase changes, coded / badcode /
noref, held / unknown; decoder frames / repeated / unlocked / errors / waits; audio samples / fill / gaps /
jumps / tail, audio packets (not ready / invalid), late samples, the longest gap, the most records held for
their audio (the join's own, `marvin_anacap_join_stats`: also given up, tail records, lost runs); packets / lost / CRC errors / FPGA drops; speed; the edge
counters above. `marvin_anacap_summary()` gives one log line.

## Playout feed

Frames (UYVY) and PCM in, marvin_aplay's OUT stream out ([fpga-aplay.md](fpga-aplay.md#video-timeline)).
TL 0 = line 1 of the first frame after RUN; line TL carries samples A(TL) .. A(TL + 1) - 1, so frame f
carries exactly samples floor(f x 1920) .. (PAL) / floor(f x 8008 / 5) .. (NTSC). Rows: field 0's window
(PAL 23-310, NTSC 23-262) on the even rows when `top_field` = 0 (PAL default), field 1's (336-623 /
285-524) when 1 (NTSC). Field 0 goes out first, so PAL plays top field first and NTSC bottom field
first; for a source of the other order (the file's field order, or `--field-order`) field 0 comes
from the frame before, so the rows stay in place and the picture is one field later.

- `push_frame` / `push_audio` queue (8 frames, 2 s of audio; full: refused, counted).
- `produce(max_lines, allow_underrun)`: a frame's lines are made only when the frame and all its samples
  are queued; with `allow_underrun` (the transfer queue runs low) a missing frame is the last one again
  (or black) and missing samples are silence, **and the same number of samples is skipped from the next
  pushes**, so the audio stays in place after an underrun.
- Video coding: every full content line is coded lossless on the producer's thread (the playout thread);
  `marvin_anaplay_stats_t` / `marvin_playout_status_t` give video bytes raw / sent. Encoder ~4.3 us per line.
- `status(block)`: extends the image's counters (TL / S 24 bits, events 16 bits) to 64 bits and gives
  the host's lead (lines made - FPGA TL). Poll at least once per ~1 s of lines.
- `flush()` pads the last chunk.

The device side (set-up, transfers, interlocks) is `marvin_aplayout.c`: [fpga-aplay.md](fpga-aplay.md#device-set-up-sequence).

### A/V sync clip and checker

`marvin_avsync_frame` / `_audio`: every 50 frames (from frame 10) a white frame (Y 235) and, from exactly its
first sample, 1 kHz sine at -12 dBFS for one frame; else black with an 8-bit frame counter and silence.
The playout no longer plays it (`MarvinCaptureCLI --playout avsync` was removed on 2026-12-21); the
generator now lives in `tests/engine/test_marvin_anaplay.c` as the checker's stimulus. On a bench the aplay
image's own flash-and-beep source (register 21 = 0x23) does the same job.

**Checker** (`marvin_avsync_check_*`): flash = mean luma at least 64 above the last non-flash frame's mean;
beeps per channel: armed after 480 samples below 500, a candidate at the first sample above 1000, a beep
only if each of the next 4 windows of 48 samples peaks above 500 (else a spike), onset walked back to the
last sample <= the beep's peak / 8; the channel with more beeps is used. Each flash pairs with the nearest
unused beep within 12000 samples; offset = onset - flash start (samples, positive = sound late). Tests:
direct (0), a loopback through marvin_aplay's FPGA model and a synthetic acap stream (offset = the inserted
delay exactly), and a bench with the ADC's pre-ringing, noise, spikes and a counter.

## anacheck

`anacheck [--std pal|ntsc] [--mode acap|araw] [--minutes] [--avsync] [--avi F] [--wav F] [--kv]
[--max KEY=N] [--min KEY=N] [--eq KEY=N] DUMP...` reads `fw-acap-capture --raw FILE` dumps (mode from the
design id), runs marvin_fpkt + marvin_anacap and tallies the records. Several dumps print side by side, with
per-hour rates and (`--minutes`) a per-minute table of LONG / sync losses / CLK / SLIP. Keys include
records, packets_lost, fpga_drops, crc_errors, lines, long, short, missing, vdrop, sync_losses, clk, slips,
frames, spf_bad (frames not 1920 / 1601-1602 samples), spf5_bad, fields, slots, good, damaged, repeated,
black, novideo, audio_fill, audio_gaps, edge_*, pairs_per_sample (araw, 281.25); content: luma_range,
chroma, audio levels, audio_active_pct; with `--avsync`: av_flashes, av_beeps, av_pairs, av_unpaired_*,
av_spikes, av_offset_*, av_spread. `--avi` writes what the app would write (YUY2 + PCM, acap). Self-test
`anacheck_synth`: synthetic dumps with LONG lines, a CLK, a sync loss, a lost packet, a SLIP: all counts
exact.

## anabench

`decode/analog/anabench`: `--threads LIST` (default `1,2,4,0`: 1 = no workers,
0 = auto), `--batch N`, `--frames N`, `--seconds S`, `--u8 FILE [--skip B] [--yodd]`; prints the load
average before and after (only an idle machine gives comparable numbers), then `araw-dec` (marvin_rawdec
alone), `araw-full` (the whole host path), `araw-acap` and `acap-full`. Android: `decode/analog/build-android.sh`
builds `build/android-arm64-v8a/analog/anabench` and `anacheck`; push with adb and run there. No idle-machine
or phone numbers have been taken yet.

## A/V offset

**Measured:** audio arrives late by a constant that depends on the pair of units:

| Playout -> capture | Audio late | Notes |
|---|---|---|
| Deluxe or 700 -> 500 (HDL up to 7) | 25-26 samples (+0.52-0.55 ms) | the same for acap and araw, constant within a run, moving by one sample between runs |
| 700 -> 510, HDL revision 7 (2026-12-22) | 21-22 samples | spread 0 within a run |
| 700 -> 510, HDL revision 8 (2026-12-22) | 21-23 samples | spread 0 within a run; both audio routes the same |

Where it comes from (measured on the first pair: Deluxe aplay -> composite + audio -> 500 acap, 2026-12-19; unit 1 sample = 20.833 us
= 562.5 LLC = 256 BIT_CLK):

| Term | Samples | Source |
|---|---|---|
| Both codecs' digital filters (playout DAC + capture ADC) + the playout box's AC-link phase phi_p (0-1) | 26.08 +-0.06 | derived from the sum |
| A step lies half a sample before its first sample | -0.5 | theory |
| Capture frame start B: aplay EAV (+0.004), ADV7179 pipeline 48 clocks + 7 ns (+0.086), SAA7113 157 LLC + analog (+0.283), sync references cancel (+0.004), acap EAV detect (+0.022), sample to record producer (-0.381), the 500's AC'97 grid phase u (+0.916, measured) | -0.934 total | HDL, data sheets, measured |
| The checker's onset is the last sample <= peak / 8 | -0.65 | measured |
| **Reported** | **+24** | |

So the two codecs' filters make up 25.1-26.1 samples (522-543 us) together; no data sheet gives that figure
(STAC9750/51: group delay max 1 ms; EMP202: none). The video path cancels to within 0.02 samples; no
whole-line term (F changes at line 1 on both sides). The phases phi_p and u depend on when each codec's
AC-link started, so the offset is 24 +-1 between runs (never outside 22-26 if this account is right).

How to split DAC from ADC (not done): feed the composite signal into the 500's audio L input and the beep
into R; the vertical interval's step in the mean level goes through the same ADC as the beep, which gives
the ADC delay and the playout box's own offset to ~0.1-0.2 sample.

### A/V drift

Both boxes clock the codec from the SAA7113's LLC (no codec crystal): the 700's ADV7179 and codec run from
that LLC and aplay places 1920 samples per PAL frame by timeline line; the 500's codec runs from the LLC
locked to the incoming video and every slot carries exactly 1920 samples. The host resamples nothing on a steady source. So
audio and picture share one clock at each end and the offset can only be constant.

Measured with a 61 min QR-code + LTC clip, 700 (`--playout`) -> 500 S-Video, all through the app:

| Run | Length | Offset (audio late) | Drift |
|---|---|---|---|
| acap, FFV1 | 61 min, 89,950 frames judged | +0.520 ms in every minute | 0.000 ms/h |
| araw, software decoder | 20.5 min | constant per run | 0.000 ms/h |
| araw (aligned grid) and acap, 80 s each | 1340-1390 frames each | 25.51-26.52 samples | constant within each run |

The frames missing in the 61 min run all came from one 2-3 s hold of the playout thread on a loaded host
(playout underruns), not from the capture.

## Tests

The synthetic BT.656 streams (`anacap_synth.h`, `test_marvin_acap`) carry video on the lines where the SAA7113 has
V = 0 (`saa7113_vwin.h`, from register 0x10; `test_saa7113_regs` checks that the core writes that value), not on
the host's rows: a row geometry that does not fit the chip shows up as missing rows.

`test_marvin_anacap`: PAL / NTSC clean (slot k = frame k, field order, exact samples per slot); the policy
(patched rows, VDROP -> previous frame, CLK, PASS, REPEAT, the hook); lost packets and FPGA drops; VCR stop;
irregular fields; a 2 % fast source; araw with a fake decoder through marvin_rawdec (coded / uncoded, phase,
escape blocks, lost records, NTSC, decimated, no decoder, unlocked, hold limit, phase alignment over 12
start phases, re-locks, source jumps); the coder policy; the swdec adapter; start / stop edges.
`test_marvin_acap` `test_vsync_*` (stuck F, dead fields, unlocked runs), `test_marvin_anaplay` (underrun audio
skip, the A/V checker, the loopback), `test_marvin_rawdec`, `test_marvin_keepup`, `test_marvin_asrc` (keep-up through
the real source and ring), `test_replay_analog`.
