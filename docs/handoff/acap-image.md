# acap: the analog capture image (phase 4, without the compressor)

Date: 2026-12-18. Status: **built (Quartus, lint), simulated against real captures, not yet on
hardware.** IFCLK 48 MHz is the primary clock (owner, 2026-12-18; own FX2 firmware), 30 MHz a build
variant. Plan of record:
[own-bitstreams-plan.md](own-bitstreams-plan.md) phase 4, [handoff-2026-12-17.md](handoff-2026-12-17.md)
§6.4. Packet format and common registers: [stream-format.md](stream-format.md) (format version 1; this
file only adds the acap record types and image registers). Guesses are marked **(guess)**.

Files: HDL `fpga/acap/` (top `acap.v`; `acap_llc.v` LLC side, `acap_gen656.v` test raster,
`acap_vprod.v` video records, `acap_aprod.v` audio records, `acap_coder.v` compressor slot; build
`fpga/acap/build.sh`), shared blocks new in `fpga/common` (`afifo.v` dual-clock FIFO, `ac97_cap.v`
AC-link from rawcap's), bench `fpga/sim/tb_acap.v` + `gen_acap_stim.py` + `check_acap.py`, run by
`fpga/sim/run_acap.sh`; host parser `src/engine/pin_acap.{c,h}` with `tests/engine/test_pin_acap.c`.

## 1. What it does

- **BT.656 mode** (default): parses the SAA7113's EAV/SAV codes on LLC and sends every line inside a
  line window (register; default: the active lines, V = 0, of both fields) as **line records**: a
  fixed number of bytes per line (register, default 1440 = 720 x 4:2:2), long lines truncated, short
  ones padded with 0x00 (illegal in BT.656 data) and flagged. No gating on field completeness: a line
  is sent whenever it was seen. **Field-start records** mark every F change (LLC pair count + IFCLK
  time stamp). Overflow drops whole lines, counted.
- **Raw mode** (rawcap as a mode): the SAA7113 in ADC bypass (VIPB = 1, set by the host over I2C 0x4a)
  sends samples, not codes; the image sends them in **raw chunk records** with the exact LLC pair index
  of their first byte, both bytes of every pair (27 MB/s) or one byte per pair (decimate, 13.5 MB/s).
- **Audio** (AC'97, EMP202 clocked from LLC): one sample per AC-link frame (48 kHz, every frame, zeros
  and a flag when the codec marks slots 3/4 invalid), in **audio blocks** of N stereo samples (register,
  default 120 = 2.5 ms) with the sample index, the LLC pair count and the IFCLK time of the first
  sample. Own stream and FIFO, **priority on the FD bus**, independent of the video path: it keeps
  flowing through video overflow, sync loss and with video off.
- **Test pattern** (`gen` build only: generator and raw mode together do not fit): an internal
  BT.656 generator (PAL 625 x 1728 or NTSC 525 x 1716 on LLC) replaces VPO, so the whole path can be
  checked byte-exactly with no source (LLC must run: the SAA7113 out of reset). Without it, the
  SAA7113 itself sends a coded raster with no input signal.
- **Compressor insertion point** (section 6): a record filter between the video producer and its FIFO,
  bypass today; the budget left for it is in section 7.

Streams (pkt_in, both endpoints EP2 + EP6 as in stream-format.md):

| pkt_in index | Stream type | FIFO (default) | Contents |
|---|---|---|---|
| 0 (priority) | 4 audio | 1 KB (2 M4K, `AW_A` = 10) | audio blocks |
| 1 | 3 video | 2 KB (4 M4K, `AW_V` = 11) | line segments, field starts, raw chunks |

Raw chunks travel on the video stream (type 3) as record type 3, not on stream type 5: pkt_in's stream
types are a synthesis parameter, and a third stream would cost its own FIFO. (A run-time stream type in
pkt_in would allow type 5; not needed by the host.)

## 2. Record formats

All multi-byte fields little-endian. Record header as stream-format.md section 3 (type in b7:4 of byte
0, 12-bit length). "Pair" = two LLC cycles (13.5 MHz); `vt` = LLC pairs since the video side was
enabled (the same counter rawcap used; audio stamps use it too, so audio maps onto video exactly).

### 2.1 Video stream (type 3)

**Record type 1: line segment.** A line is sent as one or more segments (register `seg_len`, default
**720** data bytes, so 2 records per 1440-byte line). Why segments: a record becomes visible to the
packetizer only when committed, and pkt_in sends only whole 500-byte payloads (a remainder waits for
the next commit or the 1 ms flush), so with the 2 KB FIFO a whole-line record (1447 bytes) starts
while up to ~900 bytes are still queued and every other line would be dropped. 720 follows the
codec study (docs/handoff/codec-reference.md: 360-byte segments cost ~9 % of the compression ratio,
>= 720 bytes is close to whole lines). `seg_len >= line_len` gives one record per line: it works
(bench `bt656_30`) as long as the host keeps up, but has no slack; whole-line records properly need a
4 KB FIFO (`AW_V` = 12, which needs the pkt_in fix in section 10) or a FIFO that writes the record
length at commit (section 10).

Overflow: each segment reserves its own space (`RESERVE_LINE` = 0). A line that cannot start is
dropped; a line cut after a segment (rare: only when the host stalls in the middle of a line) is
counted the same way, and the host discards the segments it got (no last segment). Either way byte 3
of the next line record and the packet-header drop count (one per line) count it. With
`RESERVE_LINE` = 1 (and a 4 KB FIFO) the first segment reserves the whole line, so overflow never
cuts a line.

| Byte | Field |
|---|---|
| 0 | b0 F, b1 V (from the SAV), b2 first segment of the line, b3 last segment, b7:4 segment index |
| 1-2 | b10:0 line in field (0x7ff = unknown: no field start seen yet; such lines are not sent), b15:11 field counter bits 4:0 |
| 3 | first segment: lines dropped (FIFO full) since the previous line record, saturating at 255; other segments: 0 |
| 4.. | data: min(`seg_len`, bytes left of `line_len`) |
| last | last segment only: one byte of line flags (below) |

Line flags: b0 **SHORT** (EAV came before `line_len` bytes: padded with 0x00), b1 **LONG** (more data
than `line_len` before the EAV: truncated), b2 **NOEAV** (no EAV: ended by a new SAV, which is then
not sent itself, or by the 2048-byte limit), b3 **PROT** (a protection-bit error in this line's own
EAV, the one that starts the line, or its SAV), b4 **FVCHG** (F or V of the SAV differ from the line's
own EAV), b5 **TIMEOUT** (the LLC side delivered nothing for 255 IFCLK inside a line: LLC stopped;
padded), b6 **LOST** (bytes lost in the LLC-to-IFCLK FIFO: padded from there), b7 0. A good line has
flags 0. A missing EAV also leaves the line counter one short for the rest of that field (the
generator-based bench shows it; the host sees it in the field's line count).

**Line numbering.** `line in field` counts EAVs since the EAV at which F changed (that line is 0).
With the generator's PAL raster (BT.656 625-line numbering: F = 0 on lines 1-312, F changes on the EAV
of lines 1 and 313; V = 1 on lines 1-22, 311-335, 624-625) the active lines are 22..309 (F = 0, frame
lines 23-310) and 23..310 (F = 1, frame lines 336-623), 288 each. NTSC (525: F = 0 on lines 4-265, V =
1 on 1-19 and 264-282 **(guess: generator only)**): active from 16 (F = 0, line 20) and 17 (F = 1, line
283). What the SAA7113 really does (which line F changes on, how many V = 0 lines) is checked on
hardware with a still (section 9).

**Record type 2: field start** (13 bytes), sent at every EAV where F changes (a code with a
protection error never starts a field). The parameters are copied into the record as they come out of
the clock-crossing FIFO, hence the order:

| Byte | Field |
|---|---|
| 0 | b0 F of the new field, b1 V, b2 0, b3 first field start since the stream started (bytes 7-8 are 0 then) |
| 1-2 | field counter since stream start (the first field start is 0); keeps counting through sync loss (one per F change) |
| 3-6 | `vt` at this EAV: exact, with a constant offset (the pair after the one holding the XY byte) |
| 7-8 | lines (EAVs) since the previous field start |
| 9-12 | IFCLK time stamp (common regs 14-17, cycles at 48 MHz) when the IFCLK side read the code: late by the clock-crossing FIFO's latency (normally < 1 us, at most ~5 us), so use `vt` for A/V |

**Record type 3: raw chunk** (raw mode):

| Byte | Field |
|---|---|
| 0-3 | `vt` (pair index) of the chunk's first byte |
| 4 | b0 decimated (one byte per pair), b1 second byte kept (decimated only; register 20 b4 in full mode), b2 data lost in the LLC-to-IFCLK FIFO before this chunk, b3 test pattern |
| 5.. | `raw_chunk` bytes: full mode, byte 2k and 2k+1 = pair `vt`+k (the pair phase, i.e. which byte is Y on S-Video, is whatever the stream started on, as in rawcap); decimated: byte k = pair `vt`+k |

A chunk that doesn't fit the FIFO is dropped whole (packet drop count); a gap inside a chunk (never
expected: the IFCLK side outruns LLC) aborts the chunk. Either way the next chunk's `vt` shows the gap
exactly.

**Record type 5: compressed line segment**: reserved for the compressor (section 6). Types 4, 6-15:
reserved.

### 2.2 Audio stream (type 4)

**Record type 1: audio block** (payload 12 + 4N + 2 bytes; N = register 2a):

| Byte | Field |
|---|---|
| 0-3 | sample index of the first sample (AC-link frames since the audio stream started; block k starts at k x N) |
| 4-5 | `vt` bits 15:0 sampled in the BIT_CLK domain at that frame (exact to a pair, as rawcap), **Gray code**; bytes 6-7 are 0. The host decodes and unwraps it: audio is locked to LLC (exactly 281.25 pairs per sample), so the previous block predicts it to a pair; the first block after a start is near 0 (both counters start with the stream). 16 bits and Gray (no decoder) to save ~80 LEs |
| 8-11 | IFCLK time stamp when that sample reached the IFCLK domain (+-2 IFCLK); with `vt` this maps LLC time onto IFCLK time |
| 12.. | N x (s16 left, s16 right): slots 3/4, top 16 of 20 bits |
| last 2 | b0 codec not ready during the block, b1 at least one sample had slot 3/4 invalid (0 sent), b7:2 0; then the number of such samples (saturating at 255) |

`vt` stops while the video side is off (register 20 b5, or streams off) and while LLC stops (the
codec stops with it: BIT_CLK comes from LLC); with video off the audio stamps read 0.

A block that doesn't fit is dropped whole (packet drop count) and its N samples are skipped, so the
next block's sample index shows the gap. The index never resets while the audio stream runs.

## 3. Registers (I2C 0xf0; common registers 00-1f as stream-format.md)

Common register 04 b1 (test source) switches the BT.656 generator on, like register 20 b1. Write the
image registers while streams are off (04 b0 = 0); they are read by the LLC side through plain
synchronisers.

| Reg | R/W | Default | Meaning |
|---|---|---|---|
| 20 | RW | 00 | mode: b0 raw mode, b1 test pattern (generator; `gen` image only), b2 generator NTSC, b3 raw decimate, b4 raw keep the 2nd byte of the pair, b5 video off (audio only), b6 audio off |
| 21-22 | W | 1440 | `line_len`: bytes per line record (1..2047) |
| 23-24 | W | 720 | `seg_len`: data bytes per segment (1..2047; at most 16 segments per line) |
| 25-26 | W | 0 | window: first line in field |
| 27-28 | W | 2046 | window: last line in field |
| 29 | W | 00 | window: b0 V = 1 lines too (VBI), b1 skip F = 0, b2 skip F = 1 |
| 2a | W | 120 | audio samples per block (1..255; with the 1 KB audio FIFO at most 124, so that two blocks fit) |
| 2b | W | 40 | raw chunk length in 16-byte units (default 640 bytes; with the 2 KB video FIFO at most ~760 bytes, (2048 - 499) / 2 - 7, else chunks drop) |
| 2c | W | | AC'97 register index (7 bits); keep 2c-2e unchanged until the command completes |
| 2d / 2e | W | | AC'97 data low / high |
| 2f | W | | AC'97 command: b0 write, b1 read (poll 30 b1) |
| 30 | R | | b0 codec ready, b1 AC'97 command busy, b2 BIT_CLK running, b3 LLC running |
| 31 / 32 | R | | AC'97 read result low / high |
| 33 | R | | build: b3:0 `AW_V`, b7:4 `AW_A` |
| 3d | R | | build: b0 generator, b1 raw mode |
| 3e | R | 0 | compressor id (0 = none, bypass) |

21-2f read as 0 (write-only, to save the read multiplexer). Drops are counted by the common register
10-13 (all records) and in the stream (packet headers, line byte 3, gaps in `vt` / sample index); the
image has no counters of its own (they did not fit).

Codec set-up (host, through 2c-2f, as rawcap): unmute line-in and the record path; the codec's RESET#
is FX2 PD3 (opcodes 03/04 0xf2).

## 4. Design

- **LLC domain** (`acap_llc.v`): VPO in IOE registers; the generator (`acap_gen656.v`, `HAS_GEN`) may replace it;
  BT.656 parser (FF 00 00 XY, four-byte delay so the code bytes never reach the data), line counter,
  field detection, `vt`; or the raw sampler. Writes 18-bit words into the clock-crossing FIFO
  (`afifo.v`, 256 x 18 = 1 M4K by default): data pairs, single bytes and control words (LINE + line
  number, END + flags, FIELD + `vt` + line count, RAWSYNC + `vt`: raw data resumes at `vt` + 2, sent
  only at the start and after a loss). Data uses at most every other LLC
  cycle, control words the free ones. A full FIFO ends the line (LOST) and lines are skipped until the
  FIFO is below a quarter. Its reset is asserted asynchronously from the IFCLK side (works with LLC
  stopped).
- **IFCLK domain** (`acap_vprod.v`): the video producer reads the words, applies the window, cuts lines
  into segments, pads/truncates, writes the trailer and commits; raw chunks with their `vt`. Audio
  producer (`acap_aprod.v`) builds the blocks. `pkt_in`, `rec_fifo`, `regs_common` from
  `fpga/common` unchanged.
- **BIT_CLK domain** (`ac97_cap.v`, from rawcap's controller): AC-link frames, codec register
  commands, one sample per frame handed to IFCLK by a toggle + holding registers (stable >= 14 us after
  the toggle; IFCLK reads them directly), `vt[15:0]` in Gray code latched at each frame.
- **Pads:** drives only FD 144/1-7, 127 SLRD (0), 128 SLWR, 130 PKTEND (0), 131/132 FIFOADR, 133 SLOE
  (0), 57 SDATA_OUT, 61 SYNC, 143 SDA (open drain). 142 SCL input only. PCI pads unused (tri-stated
  inputs). Lint: `--allow 1,2,3,4,5,6,7,144,127,128,130,131,132,133,57,61 --od 143`.
- **Reset/enable:** streams run only while `regs_common`'s `stream_en` (04 b0 and FX2 PA3 low);
  disabling clears the FIFOs, the LLC side and the sequence numbers.

## 5. Rates (PAL, 30 MHz IFCLK, ceiling measured 29.5 MB/s)

| Mode | Payload | On USB (512/500, records) |
|---|---|---|
| BT.656, 576 lines, 2 segments | 576 x 25 x 1453 = 20.9 MB/s | 21.4 MB/s |
| Raw, both bytes | 27.0 MB/s + 1.1 % | 28.0 MB/s (at 30 MHz 95 % of the measured ceiling; at 48 MHz the FD bus carries ~46 MB/s, USB ~40 (guess)) |
| Raw, decimated | 13.5 MB/s | 13.9 MB/s |
| Audio | 196 KB/s | 0.2 MB/s |

## 6. Compressor insertion point

`fpga/acap/acap_coder.v` sits between the video producer and stream 1's FIFO; today it is wires.
Its ports are the rec_fifo producer port on both sides (`start/len/ok`, `en/data`, `commit/abort`)
plus side information for every segment (line, F/V, mode, segment index). A coder module with the
same ports replaces it:

- the producer reserves with an upper bound (`len` = raw size), so a coder that keeps the escape to
  raw (bounded worst case) can forward the reservation unchanged;
- a record's length is written first, so the coder needs a staging buffer per segment (or
  ping-pong: a 720-byte segment is 2 M4K each) to know the compressed length before writing the
  header; record type 5, raw escape = the type 1 record unchanged (or a FIFO that writes the length
  at commit, section 10);
- segment boundaries reset the coder (a lost USB packet costs only its records), and Y/C (or Y/Cb/Cr)
  lanes stay separable for parallel host decoding (owner's decision 8.5);
- parameters `CODER_ID` (register 3e) and the M4K/LE budget below.

## 7. Resources (Quartus 11.0, EP1C3T144C8, fitted)

| Image (`fpga/acap/build.sh`) | Contents | LEs | M4K | IFCLK slack | Lint |
|---|---|---|---|---|---|
| `acap` (default, 48 MHz) | BT.656 + raw + audio | **2882 / 2910 (99 %)** | 7 / 13 | **+2.35 ns at 48 MHz** (Fmax 54.1 MHz); LLC +9.0 ns, BIT_CLK +30 ns, hold >= +0.82 | PASS (seed 3; seeds 1, 2 fail on pad 50) |
| `acap30` (`build.sh 30`) | same, FLUSH and constraints for 30 MHz | 2886 (99 %) | 7 | +11.7 ns at 30 MHz | PASS (seed 3) |
| `acap_gen` (`build.sh gen`) | BT.656 + generator + audio, no raw | 2782 (96 %) | 7 | +2.48 ns at 48 MHz | PASS (seed 4; seeds 3 and 5 fail on pad 50, an IOE input register, by one bit, as seen with pinmon) |
| raw + BT.656 + generator | all | 3062: **does not fit** | | | |

Fitted per block in `acap`: pkt_in 758 (two streams, CRC, EP2/EP6) and regs_common 468 (I2C slave,
common counters) = 1226 shared; acap_vprod 643, acap_llc 378, acap_aprod 234, ac97_cap 157, afifo 100,
top 144. Raw mode costs ~290 LEs (synthesis), the generator ~150. A variant without raw and
generator synthesises ~300 LEs smaller (it fitted at 2623 in an earlier build; the fitter spreads a
design into free space, so fitted counts of smaller variants overstate their need).

**Budget left for the compressor: M4K 6 of 13 (3 KB); logic: ~30 LEs in the default image, ~300 in
a BT.656-only image.** The compression study's first layer (MED + LS4 + adaptive Rice, escape, bit
packer) is estimated at 400-500 LEs, so **no coder fits beside the capture paths in the EP1C3**. What
it took to get here (all done): no image counters (the stream counts drops), write-only image
registers, AC-link slots parsed from a 20-bit shift register, audio `vt` 16 bits in Gray code, field
parameters copied straight from the clock-crossing FIFO, segment geometry computed once per stream.
Options (owner's decision, section 11): separate images per mode, slimmer shared blocks, or a
coder that replaces raw mode.

## 8. Build, simulation, results

- **Build:** `fpga/acap/build.sh [30|gen]` (Quartus 11.0 in the VM `re`, then the two-gate lint,
  writes `out/<image>.rbf.lint`). `SEED=n`, `TAG=_x` (separate image name for parallel builds) and
  `PARAMS="HAS_GEN=1 HAS_RAW=0 AW_V=11 ..."` override the defaults.
- **Simulation:** `fpga/sim/run_acap.sh [quick] [only NAME]` (iverilog, ~25 min for all; ~1 ms of
  simulated time per second). Stimulus from the local captures (`decode/captures`, not in git;
  generated into `$TMPDIR/acap_stim` by `gen_acap_stim.py`): BT.656 built from three YUY2 frames of
  `analog-hardware-decoder-0001.avi` (real picture, PAL raster, with injected faults: a short line,
  a long line, an EAV and an SAV with protection errors, a missing EAV), raw bytes from the
  `sv-pal-bars-gain-3db.u8` capture (bars, S-Video), audio from its WAV through an AC'97 codec model
  (BIT_CLK at exactly 562.5 LLC per 256, as on the board), and the generator's own raster.
  `check_acap.py` runs an independent Python reference of the record semantics over the same
  stimulus and compares every record.

| Bench | Mode | Result |
|---|---|---|
| gen | generator PAL, 48 MHz, codec slots invalid for 5 frames | 354 lines byte-exact, 2 field starts, 17 audio blocks exact incl. the 5 invalid samples flagged, 0 drops |
| raw | raw S-Video bars, both bytes, 48 MHz | 1715 chunks byte-exact at their `vt`, contiguous, 0 drops (with 960-byte chunks: 498 dropped; hence the 640 default) |
| raw_deci30 | raw decimated, 2nd byte, 30 MHz | 540 chunks exact, 0 drops |
| bt656 | real frames + faults, 48 MHz, 1.5 ms host stall | 1154 lines exact (data, F/V, numbers, flags: SHORT, LONG, NOEAV+LONG, PROT x2), 5 field starts with exact `vt` spacing, 21 lines dropped whole during the stall (one of them cut after its first segment), all counted (byte 3 = packet drop counts); audio 39 blocks, no gap through the stall |
| bt656_30 | the same, 30 MHz, no stall | 834 lines exact, 0 drops. With `seg_len` 1440 (one record per line): 416 of ~834 lines dropped (2 KB FIFO, section 2.1) |
| gen_ntsc | generator NTSC, 360-byte segments, 60-sample blocks, stream restart | 565 lines exact over two sessions, 30 audio blocks |

The fx2_model checks every FD/SLWR/FIFOADR timing rule and the PA3 interlock in all benches; streams
are stopped the way an alt change does it (PA3 high, then 04 = 0).

- **Host:** `src/engine/pin_acap.{c,h}`, test `test_pin_acap` (ctest), built in its own tree:
  `cmake -G Ninja -S . -B build/wip-acap-host -DCMAKE_BUILD_TYPE=Debug -DPIN_BUILD_DECODER=OFF`,
  `cmake --build build/wip-acap-host --target test_pin_acap`. It parses the records through pin_fpkt,
  assembles lines, fields and frames (geometry in a config; PAL defaults from section 2.1, NTSC
  defaults marked guess), keeps audio continuous (gaps filled with silence, counted) and emits exactly
  one frame per audio-timed slot (1920 / 1601.6 samples), repeating the last good frame when a slot
  has none. Tests: clean PAL, random and burst packet loss, FPGA drops, every line flag, lost field
  starts, audio-only stretches, raw gaps, NTSC slot arithmetic, segment sizes, `vt` wrap, garbage. A
  file mode reads a bench's `packets.txt`: `test_pin_acap [--ntsc] packets.txt`.

## 9. Untested, needs hardware

- Everything on the board: the SAA7113's real BT.656 output (which line F changes on, V = 0 line
  counts, line numbering on a still; PAL and NTSC), field order and the frame geometry defaults in
  pin_acap (NTSC is a guess).
- The SAA7113 with no input: does it keep sending EAV/SAV (fields keep coming)? Audio must keep
  flowing either way.
- 48 MHz IFCLK with our FX2 firmware: FX2 flag timing at 48 MHz (the SDC uses the 30 MHz figures),
  the real USB bulk ceiling, raw mode both bytes (28 MB/s) without drops.
- AC'97: codec register writes/reads through 2c-2f (same logic as rawcap, proven there), line-in
  level, an off-speed VCR (audio stays locked to LLC).
- VCR stop/start/unplug: audio 100 % continuous, every missing frame counted; forced host stalls.
- `vt` at the field start: the constant offset (pair after the XY byte) is fine for the host; check
  the audio-to-video alignment on a flash-and-beep clip.
- LLC stopping mid-line (SAA7113 reset): TIMEOUT path and the asynchronous reset of the crossing FIFO
  are simulated only in their normal use.

## 10. Changes needed in files this image does not own

- **`fpga/common/pkt_in.v`: `avail_b` is 12 bits per stream** (`wire [12*N-1:0] avail_b`), but a
  stream FIFO with `AW` = 12 has a 13-bit `avail`: when exactly 4096 committed bytes wait, the
  packetizer reads 0, sends pad-only packets forever and the stream never drains. Widen to 13 bits
  before anyone uses a 4 KB stream FIFO (acap's `AW_V` = 12 for whole-line records / `RESERVE_LINE`).
- **pkt_in / rec_fifo: record length written at commit** (a write-port back-patch of the header at
  the record's start address) would let whole-line records and compressed records go without a
  staging buffer (codec study's preference). A new variant, not a change to the proven blocks.
- **pkt_in: per-stream flush or a "send what is committed when the FIFO is above X"** would cut the
  ~500-byte hold-back that limits segment and chunk sizes with small FIFOs.
- **regs_common: an option to leave out the EP6 packet counter and the latched copies** (~150 LEs)
  would give acap room; likewise pkt_in for two streams is 758 LEs.

## 11. Owner decisions

1. The compressor does not fit beside BT.656 + raw + audio in the EP1C3 (section 7). Choose: (a)
   separate images, e.g. `acap` (BT.656 + audio, ~300 LEs free) and `acap-raw` (raw + audio), the
   coder in one of them, with slimmer shared blocks to reach 400-500 LEs; (b) the coder in place of
   raw mode; (c) no FPGA compression (48 MHz IFCLK already carries raw at 28 MB/s).
2. Default segment size 720 (2 records per line) vs whole-line records with a 4 KB FIFO (4 more
   M4K, the pkt_in fix): a choice for when the compressor is designed.
3. Raw chunk 640 bytes (fits the 2 KB FIFO); larger needs `AW_V` = 12.
4. The generator ships only in the `gen` bring-up image.
