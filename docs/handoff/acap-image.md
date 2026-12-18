# acap: the analog capture image (phase 4, without the compressor)

Date: 2026-12-18. Status: **format version 2 (per-line A/V records, owner's design of 2026-12-18,
handoff §8.10): built, simulated against real captures, not yet on hardware.** IFCLK 48 MHz is the
primary clock (owner, 2026-12-18; own FX2 firmware), 30 MHz a build variant. Plan of record:
[own-bitstreams-plan.md](own-bitstreams-plan.md) phase 4, [handoff-2026-12-17.md](handoff-2026-12-17.md)
§6.4. Packet format and common registers: [stream-format.md](stream-format.md) (unchanged; this file
adds the acap record and image registers). Guesses are marked **(guess)**.

Files: HDL `fpga/acap/` (top `acap.v`; `acap_llc.v` LLC side, `acap_gen656.v` test raster,
`acap_vprod.v` record producer, `acap_coder.v` compressor slot; build `fpga/acap/build.sh`); shared
blocks in `fpga/common` (`afifo.v` dual-clock FIFO, `ac97_cap.v` AC-link, `rec_fifo.v` with the
`PATCH` variant, `pkt_in.v`); bench `fpga/sim/tb_acap.v` + `gen_acap_stim.py` + `check_acap.py`, run
by `fpga/sim/run_acap.sh`; host parser `src/engine/pin_acap.{c,h}` with `tests/engine/test_pin_acap.c`.

## 1. What it does

**One record per line, carrying that line's audio.** Every line period of the video timeline (from
one EAV to the next) becomes exactly one record: a short header, the line's video (optional), and the
stereo audio samples that arrived during that period. There is one stream (type 3), one FIFO and no
audio stream: audio and video can never drift apart in the transport, and the host never aligns two
streams.

- **Why it works:** the EMP202 codec has no crystal; its clock is LLC (measured: BIT_CLK stops with
  the SAA7113 in reset; rawcap's stamps gave exactly **281.25 LLC pairs per sample** = 13.5 MHz /
  48 kHz, locked and free-running, composite and S-Video; pinmon measured BIT_CLK 12.286 MHz). So a
  line of 864 pairs (PAL) carries 3.072 samples on average (3 or 4, a pattern that repeats every 125
  lines), NTSC 858 pairs 3.0507 (every 375 lines). **The format does not depend on that ratio:** a
  record carries whatever samples arrived during its line (0-7). If the codec ran at another rate
  (e.g. a 27 MHz clock taken as 24.576 MHz would give 52.7 kHz = 256 pairs per sample, 3.375 per line)
  only the host's sample rate changes. To measure on hardware: samples per 1000 lines (3072 PAL),
  BIT_CLK (12.288 MHz expected).
- **BT.656 mode** (default): lines inside the window (register; default: active lines, V = 0) carry
  `line_len` video bytes (1440), long lines truncated, short ones padded with 0x00 and flagged; lines
  outside the window (VBI) are **stubs**: header + audio only.
- **Sync loss:** LLC keeps running (the SAA7113 free-runs), so when no EAV comes for `line_pairs` + 32
  pairs (register; 864 + 32 PAL), the FPGA makes a **synthetic line** (flag SYNTH, no video: ~21-byte
  record). Synthetic lines repeat every `line_pairs` + 32 pairs until an EAV comes; that line carries
  RESYNC. No line period is doubled or lost: every LLC pair belongs to exactly one record (a record is
  closed by the next EAV or the timer, whichever first, and both restart the timer).
- **Overflow (host stall):** a line's video is admitted only if the FIFO has room for the whole line
  **plus a reserve** (`RESERVE`, 128 bytes) for stubs; otherwise the record is sent as a stub with
  VDROP. Only if even the stub does not fit is the record dropped whole (packet drop count; the next
  record's sample index shows the exact gap). Audio survives a stall for as long as stubs fit after
  the FIFO filled with video: guaranteed the reserve (~6 lines, 0.4 ms), typically more (when the
  last line is refused, up to a line's worth of space is still free: 7-76 stubs). Simulated: a 3 ms
  stall gave 31 VDROP stubs, then 13 records dropped (40 samples, counted). A larger reserve competes
  with whole-line admission in normal running (free space must stay above line + reserve while one
  line is queued: with 4 KB, ~2.1 KB is free then, so the reserve can grow to ~600 bytes, ~1.8 ms,
  at the cost of margin); a longer guarantee needs a bigger FIFO (8 KB = 16 M4K: not available).
  Stalls longer than ~1 ms are the host queue's job (stream-format.md section 1).
- **Raw mode** (rawcap as a mode; SAA7113 in ADC bypass, VIPB = 1): records every `raw_pairs` LLC
  pairs (register, default 432 = half a PAL line; see section 2), payload = the raw bytes of those
  pairs (both bytes, or one per pair decimated), with that period's audio.
- **Test pattern** (`gen` build): the internal BT.656 generator replaces VPO.
- **Compressor insertion point** (section 6): whole-line records with the length written at commit,
  so a coder writes its output sequentially and patches the header last; no staging buffer.

## 2. Record format (stream type 3, record type 1)

Record header (stream-format.md section 3: type 1, 12-bit length), then:

| Byte | Field |
|---|---|
| 0 | BT.656: b0 F, b1 V (from the line's EAV), b2 FSTART (F changed at this EAV: first line of a field, line number 0), b3 SYNTH (no EAV: made by the timer; no video), b4 RESYNC (first real EAV after synthetic lines; after one synthetic line, which stands in for one missed EAV, the numbering goes on and FSTART is possible; after two or more, no FSTART and line numbers are 0x7ff until the next real F change), b5 VDROP (video dropped: FIFO full), b6 PAYLOAD (video bytes follow), b7 RAW = 0. Raw: b0 decimated, b1 2nd byte kept, b4:2 0, b5 VDROP, b6 PAYLOAD, b7 RAW = 1 |
| 1-2 | BT.656: b10:0 line in field (0x7ff = not known yet), b15:11 field counter bits 4:0; raw: u16 record counter |
| 3-4 | u16 index of this record's first sample (samples since stream start, the first is 0; mod 2^16): gaps show exactly what was lost, up to 32767 samples (0.68 s); a longer gap is ambiguous (the host counts it as a jump) |
| 5 | b2:0 n = number of samples, b3 SOVF (more than 7 arrived: the rest dropped, counted in the index), b4 codec not ready, b5 a sample had slot 3/4 invalid (0 sent), b7:6 0 |
| 6 | line flags (SHORT and LONG only with a payload; the others are sent on stubs too): b0 SHORT (padded with 0x00), b1 LONG (truncated), b2 NOEAV (no EAV ended the data: a second SAV or the timer), b3 PROT (protection-bit error in this line's EAV or SAV), b4 FVCHG (SAV's F/V differ from the line's EAV), b5 TIMEOUT (no word from the LLC side for 2^16 IFCLK: the record was closed), b6 LOST (bytes lost in the LLC-to-IFCLK FIFO: padded from there), b7 0 |
| 7.. | payload if PAYLOAD: `line_len` bytes (BT.656) or `raw_pairs` x 2 (raw) / x 1 (decimated) |
| then | n x (s16 left, s16 right): AC'97 slots 3/4, top 16 of 20 bits |

Payload length = record length - 7 - 4n (0 or the fixed size). The field counter has 5 bits: after
32 fields without a field start (e.g. a long sync loss) it is ambiguous; the host re-locks on the next
FSTART. Stubs (video off, VBI, SYNTH) carry F, V, FSTART and the line number like video lines. Every record is written whole and its
length and header are written last (offset-addressed writes into the open record, section 4), so the
audio samples go straight to their final place after the fixed-size payload while the video still
arrives: no sample buffer.

**Line numbering (BT.656):** a line starts at its EAV; `line in field` counts EAVs (and synthetic
lines) since the EAV at which F changed. Generator PAL raster (625-line numbering, F changes on the
EAV of lines 1 and 313, V = 1 on 1-22, 311-335, 624-625): active lines 22..309 (F = 0) and 23..310
(F = 1). NTSC (generator only, **guess** for the SAA7113): active from 16 / 17. The real SAA7113
numbering is checked on hardware with a still.

**Raw records:** the period is `raw_pairs` pairs counted from the stream start, so record k covers
pairs k x `raw_pairs` .. (k + 1) x `raw_pairs` - 1 exactly; the record counter in bytes 1-2 gives the
position (a lost record shows as a counter gap). The pair phase (which byte is Y) is whatever the
stream started on, as in rawcap. Default 432 pairs (864 bytes): a full 864-pair record (1735 bytes)
does not leave the 4 KB FIFO enough room for the next one plus pkt_in's up-to-499-byte hold-back at
27 MB/s; 432 halves the record and costs nothing (2 records per line period).

**Removed from version 1:** the audio stream and its FIFO and bus priority, the field-start record
(FSTART flag instead), the raw chunk record and RAWSYNC (fixed periods instead), the line segments
(whole lines), per-block audio time stamps, `vt` and the Gray-coded stamp. The host needs no A/V
alignment: frame slots come from the sample index of each frame's first line.

**Overflow alternative considered:** discarding video already queued in the FIFO (instead of a
reserve) would keep the oldest lines and drop newer ones or vice versa at the same rate, but needs a
linked structure in the FIFO (payloads are inside committed records, the packetizer reads
sequentially). The reserve gives nearly the same result (the newest line's video is dropped) for one
compare.

## 3. Registers (I2C 0xf0; common registers 00-1f as stream-format.md)

Write image registers while streams are off (04 b0 = 0). Common register 04 b1 (test source) switches
the generator on (`gen` build).

| Reg | R/W | Default | Meaning |
|---|---|---|---|
| 20 | RW | 00 | mode: b0 raw mode, b1 test pattern (generator; `gen` build), b2 generator NTSC, b3 raw decimate, b4 raw keep the 2nd byte of the pair, b5 video off (stubs only: audio) |
| 21-22 | W | 1440 | `line_len`: video bytes per line (1..2047) |
| 23-24 | W | 864 | `line_pairs`: nominal line period in LLC pairs (858 NTSC); a synthetic line is made after `line_pairs` + 32 pairs without an EAV |
| 25-26 | W | 0 | window: first line in field |
| 27-28 | W | 2046 | window: last line in field |
| 29 | W | 00 | window: b0 V = 1 lines too (VBI), b1 skip F = 0, b2 skip F = 1 |
| 2b | W | 108 | `raw_pairs` / 4: raw record period (default 432 pairs) |
| 2c | W | | AC'97 register index (7 bits); keep 2c-2e unchanged until the command completes |
| 2d / 2e | W | | AC'97 data low / high |
| 2f | W | | AC'97 command: b0 write, b1 read (poll 30 b1) |
| 30 | R | | b0 codec ready, b1 AC'97 command busy, b2 BIT_CLK running, b3 LLC running |
| 31 / 32 | R | | AC'97 read result low / high |
| 33 | R | | build: b3:0 `AW_V` |
| 3d | R | | build: b0 generator, b1 raw mode |
| 3e | R | 0 | compressor id (0 = none) |

21-2f read as 0. Drops are counted by common register 10-13 and in the stream (VDROP, packet drop
counts, sample-index and line gaps). Codec set-up through 2c-2f as rawcap; its RESET# is FX2 PD3.

## 4. Design

- **LLC domain** (`acap_llc.v`): VPO in IOE registers (or the generator); BT.656 parser (FF 00 00 XY,
  four-byte delay so the code bytes never reach the data), line counter, field detection, the line
  timer (synthetic lines), or the raw sampler with its fixed periods. Writes 18-bit words into the
  clock-crossing FIFO (`afifo.v`, 256 x 18 = 1 M4K): data pairs, single bytes and control words: BND
  (a line period starts: F/V/flags + line number) and END (the flags of the period that ends). Data
  uses at most every other LLC cycle, control words the free ones. A full FIFO ends the line's data
  (LOST); data restarts on a later line once the FIFO is below a quarter.
- **IFCLK domain** (`acap_vprod.v`): one record always open (closed and the next opened at each BND):
  admission (payload if the window wants it and the FIFO has room for it plus the reserve, else a
  stub, else a drop), video bytes at offset 7.., samples at offset 7 + payload + 4k as they arrive
  (priority over video; the CDC FIFO waits), padding, then the 9 header bytes (2-byte record header +
  the 7 of section 2) and the commit with the
  real length.
  `rec_fifo` (`PATCH` = 1) takes a write offset per byte and the length at commit.
  `pkt_in` with one stream.
- **BIT_CLK domain** (`ac97_cap.v`): AC-link frames, codec commands, one sample per frame handed over
  by a toggle + holding registers (stable >= 14 us; IFCLK reads them directly).
- **Pads:** drive only FD 144/1-7, 127 SLRD (0), 128 SLWR, 130 PKTEND (0), 131/132 FIFOADR, 133 SLOE
  (0), 57 SDATA_OUT, 61 SYNC, 143 SDA (open drain); 142 SCL input only; PCI pads unused. Lint:
  `--allow 1,2,3,4,5,6,7,144,127,128,130,131,132,133,57,61 --od 143`.

## 5. Rates (PAL)

| Mode | On USB |
|---|---|
| BT.656, 576 video lines + 49 stubs | 576 x 25 x (9 + 1440 + 12.3) + 49 x 25 x 21 = 21.1 MB/s payload, ~21.6 MB/s with packets |
| Raw, both bytes (432-pair records) | 27.0 MB/s + 2 % (headers, audio) = ~28.2 MB/s with packets |
| Raw, decimated | ~14 MB/s |
| Video off (stubs) | 15,625 x 21 = 0.33 MB/s |

## 6. Compressor insertion point

`fpga/acap/acap_coder.v` sits between the producer and the FIFO (bypass today). With whole-line
records written by offset and committed with their length, a coder can write its output sequentially
from offset 7, keep the samples (written at their own offsets after the coded data: the producer
tells it the offset), and patch the header last: no staging buffer, one record per line as the codec
study prefers. Escape to raw = the uncoded record. Effect on docs/handoff/codec-reference.md: one
lane-line per record becomes one line (both lanes) per record with a shared 7-byte header; the audio
sits after the coded payload; a lost USB packet costs whole lines.

## 7. Resources (Quartus 11.0, EP1C3T144C8, fitted)

| Image (`fpga/acap/build.sh`) | Contents | LEs | M4K | IFCLK slack | Lint |
|---|---|---|---|---|---|
| `acap` (default, 48 MHz) | BT.656 + raw + audio | **2295 / 2910 (79 %)** | **9 / 13** | +1.94 ns at 48 MHz | PASS (seed 4) |
| `acap30` (`build.sh 30`) | same, 30 MHz | 2296 | 9 | +13.2 ns at 30 MHz | PASS |
| `acap_gen` (`build.sh gen`) | BT.656 + generator + audio | 2297 | 9 | +2.52 ns | PASS (seed 4) |
| raw + BT.656 + generator (`SEED=3 TAG=_all PARAMS=HAS_GEN=1`) | all | 2471 (85 %) | 9 | +2.14 ns (seed 4) | PASS (seed 3) |

Version 1 (separate audio stream, segments): 2882 LEs (99 %), 7 M4K, and raw + generator did not fit
(3062). Version 2 saves ~590 LEs: pkt_in with one stream 493 (was 758), no audio producer (234), no
`vt` crossing or field/raw-sync records; the producer is 524 (was 643). M4K: CDC 1 + a 4 KB record
FIFO 8 (whole lines + reserve) = 9 (was 1 + 4 + 2 = 7).

**Budget left for a compressor: ~615 LEs and 4 M4K (2 KB) in the default image** (~440 LEs with the
generator too). The fitter spreads a design into free space, so the real headroom is somewhat larger.
Codec study (compression-study.md section 4): layer 0 (MED for Y, LS4 for C, adaptive Rice, escape,
bit packer) is estimated at 400-500 LEs with a 2-M4K line buffer for MED: **it fits**; layer 1
(exponential-decay k) costs no extra LEs: fits; layer 2 (the 4-class Y predictor, +100-300) is
borderline. A 1-D variant (no line above, about +0.25 b on Y) saves the line buffer.

## 8. Build, simulation, results

- **Build:** `fpga/acap/build.sh [30|gen]` (Quartus 11.0 in the VM `re`, through FEX-Emu:
  `fpga/tools/quartus`; then the two-gate lint, `out/<image>.rbf.lint`). `SEED=n`, `TAG=_x`, `PARAMS=`.
- **Simulation:** `fpga/sim/run_acap.sh [quick] [only NAME]` (iverilog, ~25 min). Stimulus generated
  from the local captures into `$TMPDIR/acap_stim` (`gen_acap_stim.py`); `check_acap.py` is an
  independent Python reference of the period cutting (EAV, timer, raw periods), the payloads, the
  flags and the audio assignment.

| Bench | Mode | Result |
|---|---|---|
| gen | generator PAL, 48 MHz, codec slots invalid for 5 frames | 712 records = every period, 353 video lines byte-exact, 359 stubs; audio exact: 2187 samples, 661 records with 3 and 51 with 4 (3.072 per line), the 5 invalid flagged |
| raw | raw S-Video bars, both bytes, 48 MHz | 1270 records (432 pairs) byte-exact at their counter, audio exact, 0 drops |
| raw_deci30 | raw decimated, 2nd byte, 30 MHz | 801 records exact |
| bt656 | 3 real frames + faults, 48 MHz, 3 ms host stall | 1559 records, 1131 lines exact (SHORT, LONG, NOEAV+LONG, PROT x2), the missing EAV bridged by one synthetic line with numbering kept; stall: 31 VDROP stubs then 13 records dropped (40 samples, exact gap); audio otherwise continuous |
| bt656_30_synth | 1 frame then no signal, 30 MHz | 189 synthetic lines after the source stops, audio continuous (2408 samples), 288 lines exact |
| gen_ntsc | generator NTSC, 858-pair lines, stream restart | 639 records over two sessions, 563 lines exact |

The fx2_model checks the FD/SLWR/FIFOADR timing rules and the PA3 interlock throughout.

- **Host:** `src/engine/pin_acap.{c,h}`, `test_pin_acap` (ctest; build in
  `build/wip-acap-host` with `-DPIN_BUILD_DECODER=OFF`): clean PAL/NTSC (pixel-exact, frame k in
  slot k), packet loss, VDROP stalls, whole-record drops (fill = the lost samples exactly), sync loss
  (SYNTH, RESYNC), flags, video off, raw full/decimated with drops, 16-bit wrap, garbage; audio exact
  and continuous in all. File mode on the bench's packets: `test_pin_acap packets.txt` (the BT.656
  bench parses cleanly: 1561 records, 0 malformed, fill 33 = the samples lost in the stall).

## 9. Untested, needs hardware

- Everything on the board: the SAA7113's BT.656 (where F changes, V = 0 lines, numbering on a still;
  PAL and NTSC), field order and the frame geometry defaults in pin_acap (NTSC is a guess).
- **Samples per line:** expected 3.072 (PAL) = 281.25 pairs per sample; measure over 1000 lines and
  BIT_CLK (12.288 MHz). The format and host do not depend on it.
- The SAA7113 with no input: does it keep sending EAV/SAV? Either way synthetic lines carry the audio.
- 48 MHz IFCLK with our FX2 firmware: FX2 flag timing at 48 MHz (the SDC uses the 30 MHz figures),
  the real USB ceiling, raw at 28 MB/s without VDROP.
- AC'97 register access (same logic as rawcap), line-in level, an off-speed VCR.
- VCR stop/start/unplug: SYNTH / RESYNC on real signals, audio continuous; forced host stalls (how
  long audio survives with the 128-byte reserve).
- LLC stopping (SAA7113 reset): TIMEOUT closes the record; simulated only in normal running.

## 10. Changes made to shared files (owned for this rework)

- `fpga/common/rec_fifo.v`: parameter `PATCH` (default 0 = unchanged): writes at `start + wr_off`,
  commit with `wr_clen` (length written at commit), simulation checks for both.
- `fpga/common/pkt_in.v`: `avail_b` widened to 13 bits per stream (a 4 KB FIFO holding exactly 4096
  bytes no longer looks empty); parameter `PATCH` and ports `p_off` / `p_clen` passed to rec_fifo
  (other images leave them unconnected). `fpga/sim/run.sh quick` and `run_dv.sh quick` pass.
- Still open (optional): a per-stream flush threshold in pkt_in (the 500-byte hold-back sets the
  FIFO sizes here), a `regs_common` option without the EP6 counter and the latched copies (~150 LEs).

## 11. Owner decisions

1. Compressor: layer 0 (+1) fits in the default image (section 7); layer 2 borderline. Decide the
   coder scope with that budget; the generator then stays in the `gen` bring-up image.
2. Stub reserve (128 bytes) vs whole-line admission margin (section 1, "Overflow").
3. Raw period 432 pairs (two records per line period) because of the 4 KB FIFO.

## 12. Hardware results (2026-12-18, 500-USB, fw 0.3, `acap.rbf` at 48 MHz; raw output `build/hw-tests-2026-12-18-r2/` 17-21)

Our firmware on the 500 (`fw-load --full`, after the vendor capture session had powered it up), `fw-fpga-load
acap.rbf` (48 MHz, PRST# held), design 2 rev 2, reg 30 = 05 (codec ready, BIT_CLK running; b3 "LLC
running" read 0 although video arrives: check that bit), SAA7113 left as the vendor set it (composite,
0x11 = 0c). Source: the 700's aplay colour bars (+ its 1 kHz tone). Captured with `MarvinFpgaTool fw-stream
--alt 3 --pa3-low --secs 4 --out FILE` (the `stream` command with registers through our firmware), records
checked per field by a script.

- **Streaming:** 21.5 MB/s, 63,536 records in 4.1 s, 0 lost / CRC / framing errors, 0 dropped, no VDROP,
  SYNTH, RESYNC, SOVF or line flags.
- **Line records / fields:** 312 and 313 lines per field alternating; FSTART fields F = 1, 0, 1, ...,
  field counter +1 per field. F = 0 field: lines 0-311, V = 1 on 24 lines, **active 22-309 (288)**; F = 1:
  lines 0-312, V = 1 on 25, **active 23-310 (288)**; payload 1440 bytes on exactly the active lines, stubs
  elsewhere. Matches the generator numbering assumed in section 2.
- **Video:** line 150 bars 175/128/127, 159/44/141, 131/156/44, 114/73/57, 88/183/197, 71/99/211,
  44/211/114, 26/128/128 (as the vendor capture of the same signal).
- **Audio per line: 3.0720 samples per line exactly** (3072 in 1000 lines; 3/4 pattern, no sample-index
  gap over 195,183 samples): **281.25 LLC pairs per sample confirmed on acap itself.** The 700's tone
  came through at 1000.0 Hz (L peak 3556; R silent, cabling, board-unknowns.md 8).
- **No input** (the 700's PIXOE off, its tone still on; SAA status 1f c0 instead of 81): the SAA7113
  keeps sending EAV/SAV in free-run (black, Y 26), so **no SYNTH lines**; field structure, 3.072
  samples/line and the audio unchanged. SYNTH needs LLC or EAV to stop (not tested).
- Not yet: S-Video, NTSC, raw mode, forced host stalls, VCR start/stop.
