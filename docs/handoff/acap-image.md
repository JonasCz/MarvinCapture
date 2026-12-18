# acap: the analog capture image (phase 4, with the lossless line coder for raw mode)

Date: 2026-12-18. Status: **format version 2 (per-line A/V records, owner's design of 2026-12-18,
handoff §8.10): built, simulated against real captures, BT.656 checked on hardware (section 12). Line
coder for raw mode (section 6): built, bit-exact in simulation, in the default image (LEFT + LS4; MED
does not fit), not yet on hardware.** IFCLK 48 MHz is the
primary clock (owner, 2026-12-18; own FX2 firmware), 30 MHz a build variant. Plan of record:
[own-bitstreams-plan.md](own-bitstreams-plan.md) phase 4, [handoff-2026-12-17.md](handoff-2026-12-17.md)
§6.4. Packet format and common registers: [stream-format.md](stream-format.md) (unchanged; this file
adds the acap record and image registers). Guesses are marked **(guess)**.

Files: HDL `fpga/acap/` (top `acap.v`; `acap_llc.v` LLC side, `acap_gen656.v` test raster,
`acap_vprod.v` record producer, `acap_coder.v` the line coder (section 6); build `fpga/acap/build.sh`); shared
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
- **Lossless line coder** (section 6, register 2a, off by default): raw-mode records coded with the
  [codec-reference.md](codec-reference.md) bitstream (adaptive Rice, per-block raw escape; LEFT on Y,
  LS4 PAL / NTSC on C), bit-exact with `pin_codec`; the host decodes them in `pin_acap`.

## 2. Record format (stream type 3, record type 1)

Record header (stream-format.md section 3: type 1, 12-bit length), then:

| Byte | Field |
|---|---|
| 0 | BT.656: b0 F, b1 V (from the line's EAV), b2 FSTART (F changed at this EAV: first line of a field, line number 0), b3 SYNTH (no EAV: made by the timer; no video), b4 RESYNC (first real EAV after synthetic lines; after one synthetic line, which stands in for one missed EAV, the numbering goes on and FSTART is possible; after two or more, no FSTART and line numbers are 0x7ff until the next real F change), b5 VDROP (video dropped: FIFO full), b6 PAYLOAD (video bytes follow), b7 RAW = 0. Raw: b0 decimated, b1 2nd byte kept, b2 CODED (the payload is a lane set, section 6), b4:3 0, b5 VDROP, b6 PAYLOAD, b7 RAW = 1 |
| 1-2 | BT.656: b10:0 line in field (0x7ff = not known yet), b15:11 field counter bits 4:0; raw: u16 record counter |
| 3-4 | u16 index of this record's first sample (samples since stream start, the first is 0; mod 2^16): gaps show exactly what was lost, up to 32767 samples (0.68 s); a longer gap is ambiguous (the host counts it as a jump) |
| 5 | b2:0 n = number of samples, b3 SOVF (more than 7 arrived: the rest dropped, counted in the index), b4 codec not ready, b5 a sample had slot 3/4 invalid (0 sent), b7:6 0 |
| 6 | line flags (SHORT and LONG only with a payload; the others are sent on stubs too): b0 SHORT (padded with 0x00), b1 LONG (truncated), b2 NOEAV (no EAV ended the data: a second SAV or the timer), b3 PROT (protection-bit error in this line's EAV or SAV), b4 FVCHG (SAV's F/V differ from the line's EAV), b5 TIMEOUT (no word from the LLC side for 2^16 IFCLK: the record was closed), b6 LOST (bytes lost in the LLC-to-IFCLK FIFO: padded from there), b7 0 |
| 7.. | payload if PAYLOAD: `line_len` bytes (BT.656) or `raw_pairs` x 2 (raw) / x 1 (decimated); CODED: the lane set (section 6), whose length is the record length - 7 - 4n |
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
| 2a | W | 00 | line coder (raw mode; section 6): b1:0 level 0 off, 1 escape only (every block raw: format bring-up), 2 1-D, 3 2-D where built (the default image has no 2-D: as 2); b2 chroma set NTSC (else PAL); b3 Y is the 2nd byte of each pair (the pair phase is whatever the stream started on: find it on an uncoded record first) |
| 2b | W | 108 | `raw_pairs` / 4: raw record period (default 432 pairs) |
| 2c | W | | AC'97 register index (7 bits); keep 2c-2e unchanged until the command completes |
| 2d / 2e | W | | AC'97 data low / high |
| 2f | W | | AC'97 command: b0 write, b1 read (poll 30 b1) |
| 30 | R | | b0 codec ready, b1 AC'97 command busy, b2 BIT_CLK running, b3 LLC running |
| 31 / 32 | R | | AC'97 read result low / high |
| 33 | R | | build: b3:0 `AW_V` |
| 3d | R | | build: b0 generator, b1 raw mode |
| 3e | R | 1 | coder id: 1 = the line coder of section 6 (0 = none) |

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

## 6. The line coder (`acap_coder.v`)

A record filter between the producer and the record FIFO. With register 2a != 0 it codes every
**raw-mode record with a payload** (S-Video pairs: two lanes; decimated: one lane, only in builds with
`CODER_DECI=1`: 13.5 MB/s needs no coder); BT.656 lines, stubs and level 0 pass through untouched.
Bitstream: [codec-reference.md](codec-reference.md) sections 2-4 and 10, bit-exact with `pin_codec`
(reference encoder for whole records: `pin_acap_code_raw`); host decoder in `pin_acap` (`on_raw`
gets the decoded bytes, flags `PIN_ACAP_RAW_CODED` / `BADCODE`).

**Coded record:** the same 7-byte header (byte 0 b2 CODED), then the lane set, then the samples:

| Offset in payload | Field |
|---|---|
| 7 | b3:0 lane 0 predictor (0 LEFT, 1 MED), b7:4 lane 1 predictor (4 LS4 PAL, 5 LS4 NTSC, 15 = one lane) |
| 8 | b7:5 block code (1 = 32 samples), b4:0 codec flags (0) |
| 9-10 | u16: b11:0 n = samples per lane (= raw_pairs), b12 SWAP (lane 0 is the 2nd byte of each pair), b15:13 version 3 |
| 11.. | one bitstream, the lanes' 32-sample blocks interleaved (lane 0 block 0, lane 1 block 0, ...), byte-padded at the end |
| then | n x (s16 L, s16 R) as in every record |

Lanes: lane 0 = Y (the byte selected by 2a b3), lane 1 = C. Layers in the default image: adaptive Rice
(exponential-decay mean, quotient cap 12 + 8-bit escape: the study's layers 0-1), per-block raw
escape (worst case raw + 1 bit per 32 samples + 4 bytes), LEFT on Y, LS4 (PAL or NTSC set) on C. The
**2-D option** (MED on Y; `CODER_2D=1`, a 1024 x 8 ring buffer of Y, 2 M4K) is built and simulated
bit-exact but does not fit (section 7): its reference is the Y sample `line_pairs` pairs earlier
(record k: samples [kR - L, kR - L + n) of lane 0), used only when the L samples before the record
came from coded records without a gap, n <= L <= 1023, and not in the first records after every 64th
(1-D restart, so a host that lost a record recovers, and groups of records decode in parallel).

**Why one interleaved bitstream** (and not one per lane): both lanes are coded at once; a second
lane would have to be staged and copied behind the first at the line's end (up to 450 cycles: with
incompressible input the CDC FIFO overflowed, every record LOST), or interleaved in 64-byte chunks
with a map (built, bit-exact, ~150 LEs more than the device has). The host decodes a record's lanes
in one thread (block by block); parallelism is across records.

**Structure, IFCLK domain (48 MHz):** pass 1, one sample per clock: S0 lane split (and the ring),
S1 prediction, S2 residual / zigzag / k / Rice-mean update, S3 code fields and block cost into a
128 x 24 block buffer (1 M4K: 2 lanes x 2 halves x 32); pass 2 per finished block (Y, C, Y, ...): flag
bit, then each sample's Rice code (or raw byte) as 1-3 fields of <= 8 bits into one byte packer,
straight into the record at the next offset. The raw decision needs the whole block's cost, hence
the buffer; it never feeds back into pass 1, so pass 1 stalls only when both halves of a lane still
belong to pass 2 (`hold` stops the producer, the CDC FIFO waits). The samples go to a 32-byte stash
(1 M4K) and are copied after the bitstream; the producer then writes the header with the coded
length (`c_cod` / `c_clen`). Why IFCLK and not LLC (27 MHz): the coder sits on the record producer's
byte stream and the record FIFO's write port, both IFCLK; IFCLK is faster (48 MHz, 1.8 cycles per
input byte at 27 MB/s), so pass 1 keeps up with one sample per clock, and the end-of-record work
(drain + header + samples, <= ~180 cycles) fits between records. At 30 MHz the full raw rate leaves
too little slack: the coder is for the 48 MHz build.

**Producer hand-shake** (`acap_vprod.v`): `hold` stops payload bytes and keeps a finished record in
S_PAD while the coder drains (samples are still stored then, so a record may carry a sample that came
up to a few microseconds after its line ended; the sample index stays exact); `hhold` delays the
header while the samples are copied (samples frozen, <= ~40 cycles); records reserve 16 bytes more
when the coder is on (`xtra16`).

**Effect on the stream:** VHS S-Video 27 MB/s becomes ~10.3 MB/s (2.6x, 1-D) or ~9.7 MB/s (2.8x, 2-D);
coded records are ~350 bytes instead of 880, so 864-pair (whole-line) raw records would also fit the
FIFO now (not changed: register 2b).

## 7. Resources (Quartus 11.0, EP1C3T144C8, fitted)

| Image (`fpga/acap/build.sh`) | Contents | LEs | M4K | IFCLK slack | Lint |
|---|---|---|---|---|---|
| **`acap` (default, 48 MHz, 2026-12-18 evening)** | BT.656 + raw + audio + **line coder (LEFT + LS4 PAL/NTSC)** | **2,882 / 2,910 (99 %)**, coder 766 | **11 / 13** | +2.30 ns at 48 MHz | PASS (seed 6, crc bd487e5a) |
| same, coder MED + LS4 PAL (`PARAMS="CODER_CSETS=1 CODER_2D=1"`) | | 2,959: does not fit (49 over) | 13 | | |
| same, coder MED + LS4 PAL/NTSC (`PARAMS=CODER_2D=1`) | | 3,037: does not fit (127 over) | 13 | | |
| same, coder LEFT + LS4 PAL only (`PARAMS=CODER_CSETS=1`) | | 2,852 (98 %), coder 727 | 11 | +2.56 ns | (seed 4 FAIL, others not tried) |
| `acap` before the coder (v2) | BT.656 + raw + audio | 2295 / 2910 (79 %) | 9 / 13 | +1.94 ns at 48 MHz | PASS (seed 4) |
| `acap30` (`build.sh 30`) | v2, 30 MHz | 2296 | 9 | +13.2 ns at 30 MHz | PASS |
| `acap_gen` (`build.sh gen`, 2026-12-18 evening) | BT.656 + generator + audio (no raw, so no coder) | 2,292 | 9 | +2.36 ns | PASS (seed 5; seeds 3, 4 fail) |
| raw + BT.656 + generator (`SEED=3 TAG=_all PARAMS=HAS_GEN=1`) | v2: all | 2471 (85 %) | 9 | +2.14 ns (seed 4) | PASS (seed 3) |

The `acap30` / `_all` rows are v2 without the coder (not rebuilt; `acap30` would need ~10 more LEs
than the 48 MHz build and the coder is for 48 MHz anyway). With HAS_RAW=0 the coder is not
instantiated (`acap_gen`). Lint seeds with the coder: 6 and 9 pass; 1, 3, 4, 5, 7, 8 fail on pad 50 (an IOE
input register, one bit), 2 does not fit.

Version 1 (separate audio stream, segments): 2882 LEs (99 %), 7 M4K, and raw + generator did not fit
(3062). Version 2 saves ~590 LEs: pkt_in with one stream 493 (was 758), no audio producer (234), no
`vt` crossing or field/raw-sync records; the producer is 524 (was 643). M4K: CDC 1 + a 4 KB record
FIFO 8 (whole lines + reserve) = 9 (was 1 + 4 + 2 = 7); the coder adds 2 (block buffer, sample stash),
the 2-D option 2 more (ring).

**The budget estimate (~615 LEs free) was optimistic for "layers 0 + 1":** the coder is 727-766 LEs
without MED (the rest of the image packs to ~2,120 when the device is full, which is what makes room),
MED + its ring control ~100 more, the NTSC chroma set ~40-60. What would make MED fit: ~50-130 LEs
elsewhere (a `regs_common` option without the EP6 counter and the latched copies, ~150, see
section 10; or a PAL-only image). Codec ratios per configuration: section 8.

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

The fx2_model checks the FD/SLWR/FIFOADR timing rules and the PA3 interlock throughout. The bench
also reads register 30 before the streams are on and requires b2/b3 (BIT_CLK / LLC running).

**Line coder benches** (`run_acap.sh coder`, all PASS, 48 MHz, 432-pair records unless noted). Each:
the HDL's packets are decoded by the host parser (`test_pin_acap` file mode: pin_fpkt + pin_acap +
pin_codec), every coded record is **re-encoded by the reference encoder and must equal the FPGA's
bytes** (and its per-sample x / p / k / z, tb `+ctrace` vs `--trace-out`, `compare_ctrace.py`), then
`check_acap.py` checks the decoded payloads against the stimulus and the audio as for uncoded records.

| Bench | Input | Coder | Records bit-exact | Coded / raw (incl. 4-byte lane-set header, without the 7-byte record header and audio) |
|---|---|---|---|---|
| coder_bars | S-Video colour bars (real) | LEFT + LS4 PAL (the image) | 208 / 208 | 2.58x (3.10 b/sample) |
| coder_bars2d | same | MED + LS4 PAL (`CODER_2D=1`) | 208 (200 2-D) | 2.62x |
| coder_vhs | VHS tape (real, `vhs.u8`) | LEFT + LS4 PAL | 270 | **2.62x** (27 -> 10.3 MB/s) |
| coder_vhs2d | same | MED + LS4 PAL | 269 (259 2-D) | 2.79x |
| coder_ntsc | NTSC tape (real), 858-pair lines | LEFT + LS4 NTSC | 270 | **3.08x** |
| coder_ntsc2d | same | MED + LS4 NTSC | 270 (260 2-D) | 3.10x |
| coder_synth2d | synthetic pictures (`codec_bench -w`) | MED + LS4 PAL | 270 | 2.38x |
| coder_comp2d | composite (real), decimated, 864-pair records | MED, one lane (`CODER_DECI=1`) | 134 | 1.90x |
| coder_esc | colour bars | escape only (level 1) | 114 (all blocks raw) | 0.991x (the bound: raw + 1 bit / 32 + 4 bytes) |
| coder_worst / _2d | noise, spikes (escapes in coded blocks), 0/255, ramps, half-noise blocks (`gen_acap_stim.py worst`) | both | 333 / 333 | 1.27x / 1.16x; 3,181 / 4,053 of 9,324 blocks raw; **no LOST, no drop** |
| coder_stall2d | bars, 3 ms host stall | MED + LS4 | 319 | 2.70x; 60 VDROP stubs and 16 dropped records, 2-D restarts after the gap, 0 noref |
| coder_bt656 | BT.656 frame, coder on | (bypass) | - | unchanged records, PASS |

Ratios match the codec study for these sources (VHS pair LEFT + LS4: 3.904 + 2.084 b = 2.67x there;
MED: 2.81x) less ~2 % for 432-pair records and their header.

- **Host:** `src/engine/pin_acap.{c,h}`, `test_pin_acap` (ctest; build in
  `build/wip-acap-host` with `-DPIN_BUILD_DECODER=OFF`): clean PAL/NTSC (pixel-exact, frame k in
  slot k), packet loss, VDROP stalls, whole-record drops (fill = the lost samples exactly), sync loss
  (SYNTH, RESYNC), flags, video off, raw full/decimated with drops, 16-bit wrap, garbage; audio exact
  and continuous in all. Coded raw records: 1-D / 2-D / swapped / escape-only / one lane, a record
  lost in transport (the 2-D records that need it are flagged BADCODE, the others decode, all again
  after the 64-record restart), noise (bound and block order), 4,000 corrupted records (flagged or
  decoded, never an overrun; ASan). `pin_acap` keeps the last 64 records' lane-0 samples for the 2-D
  references and needs `pairs_per_line` = register 23-24. File mode on the bench's packets: `test_pin_acap packets.txt` (the BT.656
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

0. **Line coder scope** (section 7): the default image has LEFT + LS4 (PAL / NTSC); MED (2-D, +0.2 to
   0.3 b per Y sample saved on PAL tape) needs ~50-130 LEs from somewhere. Which feature gives way, if
   any?

1. Compressor: layer 0 (+1) fits in the default image (section 7); layer 2 borderline. Decide the
   coder scope with that budget; the generator then stays in the `gen` bring-up image.
2. Stub reserve (128 bytes) vs whole-line admission margin (section 1, "Overflow").
3. Raw period 432 pairs (two records per line period) because of the 4 KB FIFO.

## 12. Hardware results (2026-12-18, 500-USB, fw 0.3, `acap.rbf` at 48 MHz; raw output `build/hw-tests-2026-12-18-r2/` 17-21)

Our firmware on the 500 (`fw-load --full`, after the vendor capture session had powered it up), `fw-fpga-load
acap.rbf` (48 MHz, PRST# held), design 2 rev 2, reg 30 = 05 (codec ready, BIT_CLK running; b3 "LLC
running" read 0 although video arrives: **fixed** in the coder build: the detector divided the LLC
byte counter, which is held in reset while the streams are off; now a free-running LLC / 8 divider,
and the bench checks the bit before streaming), SAA7113 left as the vendor set it (composite,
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
