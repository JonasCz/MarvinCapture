# Analog engine: capture assembly (acap / araw) and playout feed (aplay)

Date: 2026-12-19 (offline, no device). Package E of the offline session (handoff-2026-12-18 §6).
Status: **built and unit-tested on synthetic streams; nothing here has run on hardware.** Not wired into
the session engine yet (package D defines the hook; section 5 says what it must call). Guesses are
marked (guess).

Files:

| File | What |
|---|---|
| `src/engine/pin_anacap.{c,h}` | capture assembly: USB transfers -> frame slots (UYVY frame + exactly that slot's PCM), counters, araw coder control |
| `src/engine/pin_anacap_swdec.h` | header-only adapter: the software decoder (`pin_swdec.h`, marvindecode) as pin_anacap's raw frame decoder |
| `src/engine/pin_anaplay.{c,h}` | playout feed: frames + PCM -> aplay line records (timeline, per-line audio), underruns, status extension; the flash-and-beep A/V clip and its checker |
| `tests/engine/test_pin_anacap.c`, `test_pin_anaplay.c` | unit tests (ctest `test_pin_anacap`, `test_pin_anaplay`) |
| `tests/engine/anacap_synth.h` | synthetic acap / araw record streams and packets (tests, bench, anacheck self-test) |
| `decode/analog/anacheck.c` | analysis of `fw-acap-capture --raw` dumps (VCR comparison, LONG-line hunt, A/V offset); ctest `anacheck_synth` |
| `decode/analog/anabench.c`, `build-android.sh`, `CMakeLists.txt` | decode benchmark (macOS / Linux / Android arm64); ctest `anabench_quick` |
| `scripts/hw/round13-analog.sh` | hardware procedure with pass criteria (section 7) |
| `tests/check_anacheck.cmake` | the anacheck self-test |

Existing modules unchanged (pin_acap, pin_codec, pin_aplay, pin_fpkt, pin_acapout, marvin_fpga.c).

## 1. Capture: pin_anacap

Pipeline: `pin_anacap_feed(ep, transfer)` -> pin_fpkt (merge, loss) -> pin_acap (records, audio gap fill,
lane-set decode, Y / C phase) -> pin_anacap -> `on_slot` once per frame slot.

**Time base = the audio sample count** (the codec runs from LLC). Slot k = samples
[floor(k x spf_num / spf_den), floor((k + 1) x spf_num / spf_den)): PAL 1920, NTSC 1601 / 1602 (8008 per 5).
Every slot is delivered, in order, never skipped, with exactly its samples:

| Slot content | When | Flag |
|---|---|---|
| the slot's frame | a frame whose start (first field's line 0) falls in the slot, all rows good | 0 |
| that frame, bad rows concealed | up to `max_bad_rows` (16) rows missing or flagged | `V_DAMAGED` |
| black | the slot saw synthetic lines (sync loss) and has no frame | `V_BLACK` + `V_NOVIDEO` |
| the last delivered frame again | no usable frame | `V_REPEATED` |
| black | before the first frame | `V_BLACK` |
| nothing (video NULL) | araw without a decoder | `V_NONE` |

A second frame for a slot is dropped (`frames_extra`); audio lost in transport is silence (`A_FILLED` on
the slot, `audio_fill`); jumps over ~0.68 s are not filled (`audio_jumps`, pin_acap's rule).

**acap (BT.656):** frames from pin_acap's slots, with `long_ok = 0`: **a LONG line is never a good row**
(it is an extra byte from a stray LLC edge, handoff §3.2; package B is root-causing it). Flagged rows
(LONG, SHORT, NOEAV, PROT, ...) are counted and, with `conceal` (default), replaced by the same row of
the previous delivered frame (a one-byte shift would swap Y and C for the rest of the line); missing
rows come from the previous frame (pin_acap). A frame with more than 16 bad rows is rejected (the slot
repeats).

**araw (raw ADC):** lost records are filled with repeats of the last pair (the time base stays exact);
records from before the Y / C phase is known are held (up to `raw_hold_max`, 1 MiB) and released Y first
once it is (beyond the hold: sent as they came, counted `raw_unknown`); the bytes go to `on_raw` (the
rawcap .u8 format) and to the raw frame decoder (`pin_anacap_decoder_t`: push / pull / drain). A decoded
frame's `pair_pos` (pairs pushed) is mapped to a sample position through the records' first-sample
indexes (a 16384-record map; a filled record's position is interpolated), then slotted as above with a
default latency of 3 slots (the decoder's delay). The decoder's own stand-in frames (`MCD_FRAME_REPEATED`)
are ignored (pin_anacap repeats itself); `NO_VLOCK` frames mark the slot NOVIDEO.

**Off-speed source:** LLC is line-locked to the source and the codec runs from LLC, so a source 2 % fast
gives 2 % more lines and samples per host second; slots stay one frame per 1920 samples, nothing is
resampled or dropped, the file plays 2 % slow with picture and sound together. `stats.speed` = samples
per host second / 48000 (test: 1.0199 measured for 1.02).

**VCR stop / unplug:** the SAA7113 free-runs, the FPGA makes synthetic lines: NOVIDEO black slots, audio
continuous (no fill: the codec runs on), `sync_losses` +1 per run; frames come back at the first field
start after RESYNC. Irregular fields (trick play) move frames against the grid: repeats and extras,
counted, frames never go backwards (tested with +200 / +300-line fields).

**CLK records (HDL rev 4, `_pll` images):** counted as `clk_restarts` (= lock drops seen in the stream).
**pin_acap (HDL rev 3 format) rejects line flags b7 as malformed** (test_pin_acap asserts it): pin_anacap
counts the CLK and hands pin_acap a copy with b7 cleared (line numbers / record counter already carry what
the restart means). See open item 1.

**Coder control (araw, register 2a):** `pin_anacap_coder_poll(t, &reg)` / `_coder_written()`: the policy
of `fw-acap-capture` moved into the engine: off until the phase is known, then
`pin_acap_coder_reg(3, ntsc, phase)`; after 0.5 s without a phase on with Y taken as the 1st byte, rewritten
when the phase shows up; later a phase change is followed only after a CLK record.

### Counters (`pin_anacap_stats_t`, for the UI and logs)

slots (good / damaged / repeated / black / novideo), frames extra / late / rejected; lines, LONG, SHORT,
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
- `status(block)`: extends the image's counters (TL / S 24 bits, event counters 16 bits) to 64 bits and
  gives the host's lead (lines made - FPGA TL). Poll at least once per ~1 s of lines.
- `flush()` pads the last chunk.

**A/V sync clip:** `pin_avsync_frame` / `_audio`: every 50 frames (from frame 10) a white frame (Y 235) and,
from exactly its first sample, 1 kHz sine at -12 dBFS for one frame; else black (+ an 8-bit frame
counter in the corner) and silence. **Checker** (`pin_avsync_check_*`): flash = mean luma > 128 after a
frame that was not; onset = the first sample above 1500 after 480 quiet samples, walked back to the last
sample <= 1500 / 16; each onset paired with the nearest flash within 1 s; offset = onset - flash start
(samples, positive = sound late). Tests: direct 0 samples; **loopback** pin_anaplay -> pin_aplay's FPGA
model -> wire (audio delayed by D) -> synthetic acap stream -> pin_anacap -> checker: offset = D exactly
for D = 0, +96, -48 (5 of 5 flashes paired).

## 3. anacheck (VCR comparison, LONG lines, A/V offset)

`anacheck [--std pal|ntsc] [--mode acap|araw] [--minutes] [--avsync] [--avi F] [--wav F] [--kv]
[--max KEY=N] [--eq KEY=N] DUMP...` reads `fw-acap-capture --raw FILE` dumps (mode from the design id),
runs pin_fpkt + pin_anacap on them and tallies the records. Several dumps print side by side (acap vs
acap_pll, araw vs araw_pll on the same tape), with per-hour rates and (`--minutes`) a per-minute table of
LONG / sync losses / CLK / SLIP. Keys: seconds, records, packets_lost, fpga_drops, crc_errors, lines,
long, short, flagged, missing, vdrop, sync_losses, synth, resyncs, clk, slips, phase_changes, raw_long,
raw_stray, frames, spf_min, spf_max, spf_bad (frames not 1920 / 1601-1602 samples), spf5_bad (NTSC 5-frame
groups not 8008), fields, field_min, field_max, fields_odd, slots, good, damaged, repeated, black,
novideo, extra, audio_fill, audio_gaps, audio_jumps, pairs_per_sample (araw, 281.25). Frame and field
lengths are measured from field starts and line numbers; fields cut by a sync loss, a CLK or a lost
field-start record are not measured. `--avi` writes what the app would write (YUY2 + PCM, acap).
Self-test (ctest `anacheck_synth`): synthetic dumps with 3 LONG, 1 CLK, a one-frame sync loss and a lost
packet (acap PAL / NTSC), 1 SLIP + 1 LONG + 1 CLK (araw): all counts exact, 1920 / 1601-1602 samples per
frame, 312/313 / 262/263 lines per field, 281.2500 pairs per sample.

## 4. Decode benchmark (anabench)

The app's per-byte host work for araw without the video decoder: pin_fpkt + pin_acap (lane-set decode,
phase) + pin_anacap (fill, hold, slots), single thread; source coded like the araw image (MED on Y with
1-D restarts every 64 records, LS4 on C, 32-sample blocks, 432-pair records with their audio), in 512-byte
packets. Apple M1 Pro, one P-core, Release (`-O3`), 1 s of PAL content:

| Source | Ratio | araw-full (whole path) | araw-acap (pin_acap only) | acap-full (BT.656) |
|---|---|---|---|---|
| synthetic VHS-like S-Video | 2.36x | 77.7 MB/s, **2.88x real time**, 12.9 ns/sample | 90.4 MB/s, 3.35x | 258 MB/s, **12.7x** |
| rawcap VHS (`vhs.u8`) | 2.44x | 75.6 MB/s, 2.80x, 13.2 ns | 89.8 MB/s, 3.32x | 274 MB/s, 13.5x |
| rawcap bad tape | 4.17x | 100.2 MB/s, 3.71x, 10.0 ns | 114.6 MB/s, 4.24x | |

Needed: araw 27 MB/s (1x), acap 20.7 MB/s of lines. pin_acap's decode is ~85 % of the araw path.

**Phone margin (guess, not measured):** a Cortex-A76/A78 big core is ~2-2.5x slower than an M1 Pro P-core
on this scalar code (codec-reference.md §8), so **araw on one big core ~1.1-1.4x real time: too thin**
(the video decoder and the sinks also need CPU); a little core (5-6x slower) cannot. acap needs no
decoding: ~5-6x real time on a big core (guess). Consequences: (1) the phone default should be acap
(BT.656); (2) araw on phones needs the lane-set decode on worker threads: records decode independently
within each 64-record group (the coder restarts 1-D every 64 records), and `pin_acap_decode_raw` is
already stateless (takes the reference line); pin_acap's `on_raw` would hand groups to a pool (a change in
pin_acap.c: after package B's edits). Run on a phone: `decode/analog/build-android.sh` (builds
`build/android-arm64-v8a/analog/anabench` and `anacheck`; NDK 27.1 here, the pinned 29 is not installed:
the script uses the newest NDK with a warning), then
`adb push build/android-arm64-v8a/analog/anabench /data/local/tmp/ && adb shell /data/local/tmp/anabench`
(and with `taskset` for big / little cores). No phone was attached today.

## 5. The hook the session engine must call (for package D)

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
/* tick (20-100 ms, same thread or under the same lock): */
pin_anacap_poll(ac, now_ms);
if (pin_anacap_coder_poll(ac, t_since_stream_start, &reg) && fpga_write(0x2a, reg) == 0)
    pin_anacap_coder_written(ac, reg, t);
/* stop: */ pin_anacap_finish(ac); /* counters: pin_anacap_stats(ac) */ pin_anacap_free(ac);
```

Not thread-safe: the slot callback runs on the feeding thread; the sink should copy and queue. Image
registers, SAA7113 and AC'97 set-up stay as in `fw-acap-capture` (`pin_acapout_image_regs`,
`pin_acapout_codec_*`, `pin_acapout_ac97_init`).

Playout (aplay, 700 / 710 / Deluxe): `pin_anaplay_new` (writer.on_chunk = queue a bulk OUT transfer of
chunk_packets x 512 bytes on the endpoint given); stream reset (25 b0) and RUN (20 b0), `pin_anaplay_start`;
app thread `push_frame` / `push_audio` (back-pressure: -1 / partial); OUT thread
`produce(lines, lead_lines < threshold)` while transfers can be queued; tick: latch + read the status block,
`pin_anaplay_status`; stop: `flush`, RUN off. The PIXOE / codec-reset interlocks stay
pin_aplay's (`pin_aplay_guard_*`).

## 6. Test results (2026-12-19)

Own build dir `build/agent-E` (Release, Ninja), full ctest: **132 / 135 pass**; the 3 failures are outside
this package: `pin_images` and `images_manifest_current` (the manifest, regenerated by the lead after the
FPGA rebuilds) and `test_pin_fpkt` ("guard: random read allowed", `pinnacle_cfg_request_forbidden` in
src/core; no file of this package involved). New tests: `test_pin_anacap` (2.7 s; also clean under ASan +
UBSan), `test_pin_anaplay` (1.7 s; ASan + UBSan clean), `anacheck_synth`, `anabench_quick`; existing
`test_pin_acap`, `test_pin_aplay`, `test_pin_codec`, `test_pin_acapout` pass unchanged.

test_pin_anacap covers: PAL and NTSC clean (slot k = frame k, every row in place: field order; each slot
exactly 1920 / 1601-1602 samples equal to what was sent); LONG / SHORT rows concealed from the previous
frame (and kept as sent with conceal off); 20 PROT rows -> frame rejected -> slot repeated; CLK record
(counted, not malformed; the field after it unplaced, slot repeated, next frame good); 7 lost packets + 2
FPGA-dropped records + 4 VDROP lines through the packet layer (audio total exact, fill flagged, damaged
frames, no black); VCR stop of 3.5 frames + a one-line dropout (no audio fill, NOVIDEO black, frames back);
+200 / +300-line fields; a 2 % fast source; araw with a fake decoder: uncoded / coded, C first on VPO
(phase 1: held, then swapped), escape blocks (100 noise records), lost records filled, packets, YUY2
decoder output, NTSC (1601.6), decimated, no decoder, decoder unlocked (NOVIDEO), hold limit; the coder
policy; the swdec adapter against a fake pin_swdec_t.

## 7. Needs hardware (round 13: `scripts/hw/round13-analog.sh`)

1. `stable`: 300 s acap + araw on a stable source: 0 LONG / CLK / sync losses / SLIP / packet loss /
   audio fill, every frame 1920 samples, every field 312/313, 281.25 pairs per sample.
2. `vcr`: the same tape section on acap, acap_pll, araw, araw_pll, compared side by side (per hour: LONG /
   SLIP, CLK, sync losses, frames off 1920, odd fields) -> direct vs PLL.
3. `stop`: VCR stop / play / cable unplug during an acap capture: every slot delivered, 0 audio jumps / fill,
   sync losses = interruptions, NOVIDEO slots.
4. `avsync`: the Deluxe's aplay internal flash + beep (21 = 23) into the 500's acap: offset (guess: < 2 ms,
   codec DAC + ADC), spread <= 2 samples. The host clip through pin_anaplay needs a streaming path in the
   tool or the session (open item 3).
5. araw through the real decoder (marvindecode): frame positions vs the audio slots (pair_pos semantics:
   pairs pushed since the decoder was made, assumed).
6. The phone: anabench on a mid-range arm64 phone (big and little cores).

## 8. Open items / decisions

1. **pin_acap rejects CLK records (line flags b7) as malformed** (HDL rev 4 sends them in the `_pll`
   images). Effect today: `fw-acap-capture` on acap_pll / araw_pll counts every LLC-side restart as a
   malformed record (RESULT CHECK) and its CLK-gated lane rewrite never fires. pin_anacap works around it
   (counts, clears b7 for pin_acap). Fix belongs in pin_acap.c (package B has it open).
2. **NTSC geometry:** pin_acap's NTSC rows (guess: active from frame lines 20 / 283) differ from aplay's
   window (23-262 / 285-524, the DV lines) by 3 / 2 lines. Settle with the SAA7113 on hardware, then make
   both agree.
3. The host A/V clip needs a playout path: `fw-aplay-out` has no clip mode (marvin_fpga.c is not this
   package's) and the session's aplay path is not written yet.
4. Phones: parallel lane-set decode (section 4) before araw is offered there; acap as the phone default.
5. LONG-line policy: concealed + counted, never good (owner 2026-12-18: fix at the source). If the FPGA fix
   lands, `max_bad_rows` / `conceal` stay as protection for genuine bad lines (VCR relock).
