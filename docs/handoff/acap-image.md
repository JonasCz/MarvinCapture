# acap and araw: the analog capture images (phase 4; araw with the lossless line coder)

Date: 2026-12-18. **Two images from one source (owner, 2026-12-18: raw mode moved out of acap to make
room for the coder's MED):** `acap` (design id 2: BT.656 lines + per-line audio + the BT.656 test
generator; `fpga/acap/build.sh`) and `araw` (design id 4: raw ADC capture (rawcap) + per-line audio +
the line coder with MED on Y and LS4 on C; `fpga/acap/build.sh raw`). Same record format (stream 3,
record type 1); each image refuses the other's modes. Status: **format version 2 (per-line A/V
records, owner's design of 2026-12-18, handoff §8.10): built, simulated against real captures, BT.656
checked on hardware (section 12, still the combined image). araw and its line coder (section 6):
built, bit-exact in simulation, not yet on hardware.** **HDL rev 4 (2026-12-18, simulation only):
the LLC domain is clocked through PLL1 (the 500's LLC glitch, section 4) and araw has a raw slip
guard.** **Round 11 (2026-12-18): the glitch's cause was SDATA_OUT at 24 mA (section 12); pads 57 / 61
now drive at minimum current in every image, LLC straight from the pin is the default again (`acap`,
`acap30`, `araw`), PLL1 is the build option `LLC_PLL=1` (`acap_pll`, `araw_pll`) for the VCR
comparison.** IFCLK 48 MHz is the
primary clock (owner, 2026-12-18; own FX2 firmware), 30 MHz a build variant. Plan of record:
[own-bitstreams-plan.md](own-bitstreams-plan.md) phase 4, [handoff-2026-12-17.md](handoff-2026-12-17.md)
§6.4. Packet format and common registers: [stream-format.md](stream-format.md) (unchanged; this file
adds the acap record and image registers). Guesses are marked **(guess)**.

Files: HDL `fpga/acap/` (top `acap.v`; `acap_llc.v` LLC side, `acap_gen656.v` test raster,
`acap_vprod.v` record producer, `acap_coder.v` the line coder (section 6); build `fpga/acap/build.sh`); shared
blocks in `fpga/common` (`afifo.v` dual-clock FIFO, `ac97_cap.v` AC-link, `rec_fifo.v` with the
`PATCH` variant, `pkt_in.v`); bench `fpga/sim/tb_acap.v` + `gen_acap_stim.py` + `check_acap.py`, run
by `fpga/sim/run_acap.sh`; host parser `src/engine/pin_acap.{c,h}` with `tests/engine/test_pin_acap.c`.
LONG-line diagnostics (`acap_diag`, section 14): `fpga/acap/acap_diag.v`, `fpga/sim/check_acapdiag.py`,
`src/engine/pin_acapdiag.{c,h}`, `scripts/hw/round13-longline.sh`.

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
- **Raw mode** (the `araw` image; rawcap; SAA7113 in ADC bypass, VIPB = 1): records every `raw_pairs` LLC
  pairs (register, default 432 = half a PAL line; see section 2), payload = the raw bytes of those
  pairs (both bytes, or one per pair decimated), with that period's audio.
- **Test pattern** (acap): the internal BT.656 generator replaces VPO.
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
| 5 | b2:0 n = number of samples, b3 SOVF (more than 7 arrived: the rest dropped, counted in the index), b4 codec not ready, b5 a sample had slot 3/4 invalid (0 sent), b6 a 12-byte diagnostics trailer follows the samples (`acap_diag` only, section 14), b7 0 |
| 6 | line flags (SHORT and LONG only with a payload; the others are sent on stubs too): b0 SHORT (padded with 0x00), b1 LONG (truncated), b2 NOEAV (no EAV ended the data: a second SAV or the timer), b3 PROT (protection-bit error in this line's EAV or SAV), b4 FVCHG (SAV's F/V differ from the line's EAV), b5 TIMEOUT (no word from the LLC side for 2^16 IFCLK: the record was closed), b6 LOST (bytes lost in the LLC-to-IFCLK FIFO: padded from there), **b7 CLK** (HDL rev 4: the LLC clock (PLL1) was lost inside the stream and the LLC side restarted before this record: a new time base; BT.656 line numbers unknown until the next F change). **Raw records (HDL rev 3):** b0 SHORT, b1 LONG (more than `raw_pairs` pairs before the period's end: truncated), b2 STRAY (a word that is neither data nor a period start came out of the LLC-to-IFCLK FIFO in this record, or data arrived with no record open before it: a damaged word; never in simulation), **b3 SLIP** (rev 4, araw: the slip guard skipped a byte in this period to restore the Y/C pairing, section 4; this record and up to ~3 lines before it may hold the bytes one position off), b5, b6, b7 as above (raw CLK: the record counter goes on, but the pairs do not continue the previous record's, and the Y/C pair phase is new) |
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

Write image registers while streams are off (04 b0 = 0); 2a may also change while streaming (it takes
effect at the next record). Common register 04 b1 (test source) switches
the generator on (acap).

| Reg | R/W | Default | Meaning |
|---|---|---|---|
| 20 | RW | 00 | mode: b0 raw mode (araw: ignored, always raw; acap: ignored, never), b1 test pattern (generator; acap), b2 generator NTSC, b3 raw decimate, b4 raw keep the 2nd byte of the pair, b5 video off (stubs only: audio), **b6 AC-link gate** (rev 3; 0 = SYNC and SDATA_OUT held low at the pads: keep it 0 while the codec's RESET# (PD3) is pulsed, open it once BIT_CLK runs, 30 b2; as aplay's 20 b4) |
| 21-22 | W | 1440 | `line_len`: video bytes per line (1..2047) |
| 23-24 | W | 864 | `line_pairs`: nominal line period in LLC pairs (858 NTSC); a synthetic line is made after `line_pairs` + 32 pairs without an EAV |
| 25-26 | W | 0 | window: first line in field |
| 27-28 | W | 2046 | window: last line in field |
| 29 | W | 00 | window: b0 V = 1 lines too (VBI), b1 skip F = 0, b2 skip F = 1 |
| 2a | W | 00 | line coder (araw; section 6): b1:0 level 0 off, 1 escape only (every block raw: format bring-up), 2 1-D (LEFT on Y), 3 2-D (MED on Y where its reference is there); b2 chroma set NTSC (else PAL); b3 Y is the 2nd byte of each pair on VPO (the host finds it with the coder off: section 6). Taken at each record's start, so it may be written while streaming |
| 2b | W | 108 | `raw_pairs` / 4: raw record period (default 432 pairs) |
| 2c | W | | AC'97 register index (7 bits); keep 2c-2e unchanged until the command completes |
| 2d / 2e | W | | AC'97 data low / high |
| 2f | W | | AC'97 command: b0 write, b1 read (poll 30 b1) |
| 30 | R | | b0 codec ready, b1 AC'97 command busy, b2 BIT_CLK running, b3 LLC running (the default direct-clock images: an LLC edge in the last 80 us; the `_pll` images (`LLC_PLL=1`): PLL1 locked on LLC, filtered: ~85 us locked to set, 8 IFCLK unlocked to clear) |
| 31 / 32 | R | | AC'97 read result low / high |
| 33 | R | | build: b3:0 `AW_V` |
| 34 | R | | (rev 3) highest fill of the LLC-to-IFCLK FIFO in the last stream, words (255 = 255 or more; 248 = full: data lost); cleared at the stream start, kept after it (read it after the stream) |
| 35 | R | | (rev 4, `_pll` images; always 0 in the direct-clock images) PLL1 in the last stream: b3:0 lock drops (PLL `locked` fell, any length; 15 = 15 or more), b7:4 LLC-side restarts (unlocked > 8 IFCLK: the LLC side was held and restarted, the next record has CLK). Cleared at the stream start, kept after it. 0 = the LLC clock was clean all stream |
| 3d | R | | build: b0 generator, b1 raw mode, b2 BT.656 mode, b3 LLC through PLL1, b4 DIAG, b5 the coder codes one-lane (composite) records (section 15) (acap 05, araw 02 / with b5 22; acap_pll 0d, araw_pll 0a / 2a) |
| 3e | R | | coder id: araw 1 = the line coder of section 6; acap 0 (none) |

21-2f read as 0. HDL revision (register 03) 3 = the AC-link gate, register 34 and the raw STRAY / LONG flags; a rev-2 image ignores 20 b6 (its AC-link is never gated). Rev 4 = LLC through PLL1 (register 30 b3 = locked, 35, 3d b3, line flag b7 CLK) and araw's slip guard (raw line flag b3 SLIP). Drops are counted by common register 10-13 and in the stream (VDROP, packet drop
counts, sample-index and line gaps). Codec set-up through 2c-2f as rawcap; its RESET# is FX2 PD3.

## 4. Design

- **LLC clock (`acap.v` `LLC_PLL`; round 11):** the default images (`acap`, `acap30`, `araw`) clock the
  LLC domain straight from pin 17 again: the glitch below was SDATA_OUT at 24 mA coupling onto LLC
  (section 12, round 11), gone with pads 57 / 61 at minimum current, and the direct clock cannot lose
  lock on a VCR's line-phase steps. VPO timing direct (acap): setup +7.51 ns. The PLL1 clock below is
  the build option `LLC_PLL=1` (`acap_pll`, `araw_pll`), kept for the VCR comparison.
  **PLL1 (rev 4, `_pll` images):** the LLC domain runs on PLL1's copy of LLC, not on the pin. On the
  500 the LLC net carries an extra (rarely a missing) edge while the AC'97 codec runs ([../rawcap.md](../reference/rawcap.md)
  "Y/C order"); clocked from the pin, the VPO register took one SAA7113 byte twice (raw: the Y/C pairing
  slipped; BT.656: LONG lines). LLC is on pin 17 = CLK1, a dedicated input of PLL1 (Cyclone: PLL1 takes
  CLK0 or CLK1, one at a time; acap uses no other PLL; the fitter confirms `Inclk0 = llc, Dedicated Pin`,
  PLL_1). altpll x1 (M = 30 / G1 = 30: VCO 810 MHz, phase steps 154 ps), normal mode compensated to the
  VPO input registers, phase `LLC_PS` = 0. 27 MHz is inside the input range (fIN 15.625-387 MHz at -8;
  duty 40-60 %, SAA7113 LLC 40-60 %; Tcy 35-39 ns). Why it filters: the phase-frequency detector reacts
  to a reference edge with an up/down pulse until the matching feedback edge; an extra edge in the middle
  of a period gives one pulse shorter than a period (no extra output edge: the state saturates), a missing
  one a pulse of one period, and the loop filter turns either into a phase wander of a few ns at most,
  decaying over the loop's time constant, far inside the VPO margin below. (Not measured: how the
  Cyclone lock detector reacts to a glitch: register 35 counts its drops.)
  **Lock / loss:** while unlocked (LLC stopped: SAA7113 CE reset, or no clock yet) the PLL output
  free-runs, so `locked` is synchronised into IFCLK and filtered (`lk_ok`: set after 16 x 256 IFCLK
  locked, ~85 us; cleared after 8 IFCLK unlocked); the LLC side (parser / sampler, slip guard) is held in
  reset while `lk_ok` is 0 (async assert, sync release, as with streams off; the CDC FIFO is not reset, so
  the IFCLK side reads on: the open record ends at the next BND as SHORT, or by TIMEOUT). When `lk_ok`
  returns inside a stream, the next record opened gets line flag b7 CLK and register 35 counts it. A PLL
  unlocked with no lock in sight gets `areset` for 256 IFCLK every 2^18 (5.5 ms), so a relock after a long
  stop starts from a reset PLL. With `LLC_PLL = 0` (the default) 30 b3 = LLC edges seen, 35 stays 0.
  **Timing (STA, araw seed 2):** VPO: valid from tPD 22 ns after an LLC edge to tOHD 4 ns after the next
  (datasheet, rise / fall times included), constrained with +-1.5 ns for the board (47 ohm RN5 / RN6 on
  VPO, R53 on LLC with three loads; skew not measured): input delay max 23.5 / min 2.5 at Tcy 35 ns (the
  SAA7113 minimum). The fitter puts the pad-to-input-register delay chain on VPO: tsu 6.29 / th -5.51 ns
  at the pins (the register samples ~5.9 ns before the LLC pin edge); slack **setup +5.21 ns, hold
  +8.0 ns** (at 37 ns: +7.2 / +8.0; without the board allowance +6.7 / +9.5): the window sits nearly
  centred, so phase 0 stays (the PLL can only be re-phased per build: `LLC_PS` in ps, ~154 ps steps; no
  run-time phase register on Cyclone I). LLC-domain logic: fmax 77.8 MHz (27 needed).
- **Slip guard (rev 4, araw, `acap_llc.v` `SLIP`; raw with both bytes, off when decimated):** a cheap
  defence (+38 LEs) against a remaining LLC glitch, in both araw builds (the direct one and araw_pll). Per lane of the pair a run counter of bytes below 0x30; the 24th in a row is a
  sync tip (Y; chroma swings around 0x80 at the subcarrier and never stays low that long). The first tip
  fixes the Y lane; a tip in the other lane on two lines in a row means the pairing slipped: the next
  first byte of a pair (not a period's first) is dropped (the byte counter holds one cycle), so pairs are
  Y/C again, and the period's record gets SLIP (b3). After an extra LLC edge (the usual case) the time
  base is then exact again; after a missing edge it is one pair short. Bytes between the slip and the fix
  (up to ~2 lines, 3-4 records) stay one position off and are not flagged (the host can treat the records
  before a SLIP as suspect). The guard keeps the lane it found first; which lane is Y stays the host's
  (register 2a b3).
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
  (0), 57 SDATA_OUT, 61 SYNC, 143 SDA (open drain); 142 SCL input only; PCI pads unused. Drive:
  per-bus drive + slew table (2026-12-19): FD and FIFO strobes 24 mA fast at 48 MHz (slow in the 30 MHz
  images), 57 / 61 and SDA 4 mA slow; `scripts/re/drive-table.txt`, enforced by `lint_rbf.py --drive
  IMAGE` (crosstalk-audit.md section 8). Lint: `--allow 1,2,3,4,5,6,7,144,127,128,130,131,132,133,57,61
  --od 143 --drive acap`.

## 5. Rates (PAL)

| Mode | On USB |
|---|---|
| BT.656, 576 video lines + 49 stubs | 576 x 25 x (9 + 1440 + 12.3) + 49 x 25 x 21 = 21.1 MB/s payload, ~21.6 MB/s with packets |
| Raw, both bytes (432-pair records) | 27.0 MB/s + 2 % (headers, audio) = ~28.2 MB/s with packets |
| Raw, decimated | ~14 MB/s |
| Video off (stubs) | 15,625 x 21 = 0.33 MB/s |

## 6. The line coder (`acap_coder.v`)

In `araw` only (acap has no raw mode, so no coder). A record filter between the producer and the
record FIFO. With register 2a != 0 it codes every
**raw-mode record with a payload** (S-Video pairs: two lanes; decimated composite: one lane, `CODER_DECI=1`,
the default since 2026-12-19, section 15); BT.656 lines, stubs and level 0 pass through untouched.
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

Lanes: lane 0 = Y (the byte selected by 2a b3), lane 1 = C. Layers in `araw`: adaptive Rice
(exponential-decay mean, quotient cap 12 + 8-bit escape: the study's layers 0-1), per-block raw escape
(worst case raw + 1 bit per 32 samples + 4 bytes), **MED on Y** (level 3) or LEFT (level 2), **LS4 on
C** (PAL or NTSC set, 2a b2). MED's reference is the Y sample `line_pairs` pairs earlier (record k:
samples [kR - L, kR - L + n) of lane 0; a 1024 x 8 ring of Y, 2 M4K), used only when the L samples
before the record came from coded records without a gap, n <= L <= 1023, and not in the first
records after every 64th (1-D restart, so a host that lost a record recovers, and groups of records
decode in parallel); otherwise the record's lane 0 is LEFT (the header says which).

**Y / C phase (host side, owner 2026-12-18):** which byte of a pair is Y depends on where the pair
counter started (no phase marker on VPO, docs/reference/rawcap.md), and the coder must know it (2a b3) before it
codes: with Y and C on the wrong lanes colour bars coded at 1.25x instead of 2.6x (measured). It costs no FPGA logic:
the host starts the stream with the coder off, `pin_acap` finds the phase from the first lines (Y's
sync tips, 4 lines = 8 records, ~0.25 ms; `pin_acap_raw_phase`), the host writes 2a =
`pin_acap_coder_reg(3, ntsc, phase)` and the coder starts at the next record (2a is taken per record;
the first coded records are 1-D until MED has its L samples: bench `coder_late`). No sync tips (no
signal, composite) = phase unknown: code with 2a b3 = 0 (Y taken as the 1st byte; the default, still
lossless, only less compression) and keep watching; `pin_acap` delivers Y first whenever it knows the
phase (`raw_y_first`, flag `PIN_ACAP_RAW_SWAPPED`), else the bytes as they came (`PHASE_UNKNOWN`).
Within a stream the phase cannot change (the LLC side always moves whole pairs). Wired into
`MarvinFpgaTool fw-acap-capture` (section 13); not in the app yet.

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

**Effect on the stream:** VHS S-Video 27 MB/s becomes ~9.7 MB/s (2.8x with MED; 2.6x 1-D);
coded records are ~350 bytes instead of 880, so 864-pair (whole-line) raw records would also fit the
FIFO now (not changed: register 2b).

## 7. Resources (Quartus 11.0, EP1C3T144C8, fitted)

| Image (`fpga/acap/build.sh`) | Contents | LEs | M4K | IFCLK slack | Lint |
|---|---|---|---|---|---|
| **`acap`** rev 4, round 11 (48 MHz) | direct LLC, pads 57 / 61 at minimum current | **2,349 / 2,910 (81 %)**, 0 PLL | 9 / 13 | +1.95 ns; VPO setup +7.51 ns | PASS (seed 4, crc 66a83044) |
| **`acap30`** round 11 | the same at 30 MHz | 2,350 | 9 | +14.8 ns at 30 MHz | PASS (seed 9, crc 042e4967) |
| **`araw`** rev 4, round 11 (48 MHz) | direct LLC + slip guard, 57 / 61 minimum current | **2,786 / 2,910 (96 %)**: 124 LEs free | 13 / 13 | +2.09 ns | PASS (seed 7, crc f4ca8ae8; seeds 1, 2, 3, 5 fail on pad 50, 6 passes) |
| **`acap_pll`** round 11 (`LLC_PLL=1`) | PLL1 clock (rev 4's), 57 / 61 minimum current | 2,339, 1 / 1 PLL | 9 / 13 | +2.25 ns | PASS (seed 4, crc c130dd99) |
| **`araw_pll`** round 11 (`LLC_PLL=1 build.sh raw`) | PLL1 + slip guard, 57 / 61 minimum current | 2,780 | 13 / 13 | +2.14 ns | PASS (seed 2, crc b95015f7) |
| **`acap`** rev 4 (48 MHz) | rev 3 + LLC through PLL1 (lock filter, register 35, CLK flag) | **2,339 / 2,910 (80 %)**, 1 / 1 PLL | 9 / 13 | +2.25 ns (ifclk fmax 53.8 MHz); VPO +5.21 / hold +8.0 ns | PASS (seed 4, crc ac77ba12; 5 fails) |
| **`acap30`** rev 4 | | 2,340 | 9 | +14.9 ns at 30 MHz | PASS (seed 9, crc 5b171f5d; 5, 4 fail) |
| **`araw`** rev 4 (48 MHz) | rev 3 + LLC through PLL1 + **slip guard** | **2,780 / 2,910 (96 %)**: 130 LEs free; PLL part +43, slip guard +38 (`SLIP_GUARD=0`: 2,742) | 13 / 13 | +2.14 ns (ifclk fmax 53.5 MHz); VPO as acap | PASS (seed 2, crc d417727c) |
| **`acap`** rev 3 (design 2, 48 MHz) | BT.656 + per-line audio + test generator, AC-link gate, register 34 | **2,305 / 2,910 (79 %)** | 9 / 13 | ifclk fmax 52.4 MHz | PASS (seed 5, crc 4e085010) |
| **`araw`** rev 3 (`build.sh raw`, 48 MHz) | as rev 2 below + AC-link gate, register 34, raw STRAY / LONG | **2,699 / 2,910 (93 %)**: ~210 LEs free | 13 / 13 | ifclk fmax 56.1 MHz (seed 6: 50.0) | PASS (seed 2, crc a9962651; seeds 1, 5 pass, 3, 4 fail) |
| `acap30` rev 3 | | 2,306 | 9 | ifclk fmax 54.2 MHz | PASS (seed 5, crc d0a643cc) |
| `acap` rev 2 (design 2, 48 MHz) | BT.656 + per-line audio + test generator | 2,296 / 2,910 (79 %) | 9 / 13 | +2.20 ns at 48 MHz | PASS (seed 5, crc 33a5dd2d; seeds 4, 9 pass too, 6, 7 fail) |
| `acap30` (`build.sh 30`) | same at 30 MHz | 2,297 | 9 | +9.0 ns at 30 MHz | PASS (seed 5) |
| `araw` rev 2 (`build.sh raw`, design 4, 48 MHz) | raw + per-line audio + **line coder MED + LS4 PAL/NTSC** (coder 905 LEs) | 2,690 / 2,910 (92 %) | **13 / 13** | +2.50 ns at 48 MHz | PASS (seed 6, crc e1cc5f38) |
| `araw30` | not built: the coder is for 48 MHz (raw at 27 MB/s leaves no slack at 30 MHz) | | | | |
| before the split (combined BT.656 + raw), coder LEFT + LS4 | | 2,882 (99 %) | 11 | +2.30 ns | PASS (superseded) |
| combined, coder MED + LS4 | | 3,037: did not fit | 13 | | |

Splitting saves ~350 LEs in araw (the BT.656 parser, line numbering, window and synthetic-line logic:
`acap_llc` takes HAS_656 as a parameter so the unused path synthesises away) and the coder (~900) in
acap. araw has ~220 LEs and no M4K left (block buffer 1, sample stash 1, MED ring 2, CDC 1, FIFO 8).
`acap_gen` is gone: the generator is in acap (register 20 b1 / common 04 b1).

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

- **Build:** `fpga/acap/build.sh [30|raw]` (Quartus 11.0 in the VM `re`, through FEX-Emu:
  `fpga/tools/quartus`; then the two-gate lint, `out/<image>.rbf.lint`). `LLC_PLL=1` builds the PLL1
  images (`acap_pll`, `araw_pll`; round 11: direct LLC is the default). `SEED=n`, `TAG=_x`, `PARAMS=`
  (`SLIP_GUARD=0`; the PLL phase `LLC_PS` is a string parameter in ps, edit acap.v). Default seeds
  per image: acap 4, acap30 9, araw 7, acap_pll 4, araw_pll 2.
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
| coder_bars | S-Video colour bars (real) | MED + LS4 PAL (level 3) | 208 (200 2-D) | 2.62x (3.05 b/sample) |
| coder_bars1d | same | LEFT + LS4 PAL (level 2) | 208 | 2.58x |
| coder_vhs | VHS tape (real, `vhs.u8`) | MED + LS4 PAL | 269 (259 2-D) | **2.79x** (27 -> 9.7 MB/s) |
| coder_vhs1d | same | LEFT + LS4 PAL | 270 | 2.62x |
| coder_ntsc | NTSC tape (real), 858-pair lines | MED + LS4 NTSC | 270 (260 2-D) | **3.10x** |
| coder_synth | synthetic pictures (`codec_bench -w`) | MED + LS4 PAL | 270 | 2.38x |
| coder_comp | composite (real), decimated, 864-pair records | MED, one lane (`CODER_DECI=1`, not in the image) | 134 | 1.90x |
| coder_esc | colour bars | escape only (level 1) | 114 (all blocks raw) | 0.991x (the bound: raw + 1 bit / 32 + 4 bytes) |
| coder_worst | noise, spikes (escapes in coded blocks), 0/255, ramps, half-noise blocks (`gen_acap_stim.py worst`) | MED + LS4 | 333 | 1.16x; 4,053 of 9,324 blocks raw; **no LOST, no drop** |
| coder_stall | bars, 3 ms host stall | MED + LS4 | 319 | 2.70x; 60 VDROP stubs and 16 dropped records, 2-D restarts after the gap, 0 noref |
| coder_late | bars; the coder switched on (2a) after 2 ms, as the host does once it knows the Y / C phase | MED + LS4, Y 2nd byte (2a 0b) | 67 uncoded, then 144 coded (138 2-D) | 2.61x; pin_acap found phase 1 after 7 records and delivered Y first |

**LLC clock benches (rev 4).** The bench drives the DUT's LLC pin with the SAA7113's LLC plus injected
faults (`tb_acap` `+llc_glitch=N`: a 3 ns pulse in the low phase every N periods; `+llc_miss=N`: one
rising edge missing; `+llc_stop_at / +llc_stop`: LLC held low, the VPO stimulus pauses with it); VPO
changes 10 ns after LLC (SAA7113 tPD). PLL1 is `fpga/sim/acap_pll_model.v` (`-DACAP_SIM`): a clean
output at the reference period with zero delay, the phase reference following the input with a gain of
1/8, an edge more than 12 % early ignored, a missing one filled, locked after 64 periods, unlocked after
two missing edges (then free-running, as the VCO). It stands for what a PLL does with single edges, not
for the loop dynamics (the real loop: section 4). Round 11: `tb_acap`'s `LLC_PLL` default is 0 like the
images', so every other bench runs the direct clock; the PLL benches pass `-Ptb_acap.LLC_PLL=1`
(`acap_pll` / `araw_pll`), and raw_slipguard is now the default araw.

| Bench | Image, LLC | Faults | Result |
|---|---|---|---|
| raw_glitch | araw_pll | extra edge every 20,000 periods, missing every 150,000 (13 + 2 at the pin) | 208 records byte-exact at their counter, register 35 = 0 |
| raw_glitch_direct | araw, direct, no guard (`LLC_PLL=0 SLIP_GUARD=0`) | extra edges | **slips: 40 records differ** (the hardware symptom; the bench requires it) |
| raw_slipguard | araw (direct + guard) | extra edges | 9 slips undone (SLIP flag), 28 records before the fixes one byte off (all within 6 records of a SLIP), every record after each fix exact at its counter |
| raw_llcstop / raw_llcstop_long | araw_pll | LLC stopped 0.3 / 2 ms | the cut record SHORT / TIMEOUT, the next CLK (b7), exact again from there; register 35 = 11 (1 drop, 1 restart); no record from the free-running PLL |
| bt656_glitch | acap_pll | extra edges every 15,000, missing every 120,000 (52 + 7) | 399 records, 105 lines exact, no LONG, register 35 = 0 |
| bt656_glitch_direct | acap (direct) | extra edges | 11 LONG lines (the bench requires them) |

All benches run the image they belong to (`tb_acap` parameters `DESIGN`, `HAS_656`, `HAS_RAW`,
`HAS_GEN`: acap for gen / bt656 / gen_ntsc, araw for raw / raw_deci30 / coder_*). Host Y / C phase on
the real captures (`test_pin_acap --u8 FILE OFFSET`, both pair phases): VHS, bars, NTSC tape, bad tape,
DVD, free-run tape: the right phase after 4 lines (7 records), Y first in every record after;
no-signal stretch of the bars capture and composite: unknown, bytes as they came.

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
- **Rev 4, LLC through PLL1 (`acap_pll`, `araw_pll` since round 11):** that PLL1 runs on the 500 from CLK1 (aplay runs PLL1 from CLK0 on the
  700, so VCCA_PLL1 is powered on the family); register 30 b3 after configuration and after each
  SAA7113 CE pulse; **register 35 per run** (00 = clean; drops without restarts = lock-detector
  flicker); with the codec running on the 500: 0 Y/C flips (araw, coder off) and 0 LONG lines (acap,
  composite), as on the 700; CLK records only around SAA7113 resets; SLIP records (araw) should be 0
  with the PLL (if not: the guard is working around slips the PLL let through). Whether a source change
  or VCR stop makes the PLL lose lock (the SAA7113 keeps LLC running free, so it should not).

## 10. Changes made to shared files (owned for this rework)

- `fpga/common/rec_fifo.v`: parameter `PATCH` (default 0 = unchanged): writes at `start + wr_off`,
  commit with `wr_clen` (length written at commit), simulation checks for both.
- `fpga/common/pkt_in.v`: `avail_b` widened to 13 bits per stream (a 4 KB FIFO holding exactly 4096
  bytes no longer looks empty); parameter `PATCH` and ports `p_off` / `p_clen` passed to rec_fifo
  (other images leave them unconnected). `fpga/sim/run.sh quick` and `run_dv.sh quick` pass.
- Still open (optional): a per-stream flush threshold in pkt_in (the 500-byte hold-back sets the
  FIFO sizes here), a `regs_common` option without the EP6 counter and the latched copies (~150 LEs).

## 11. Owner decisions

0. **Line coder scope: decided 2026-12-18:** raw mode moved into its own image `araw` with the coder
   at MED + LS4 (section 7). Y / C phase: on the host (section 6), no FPGA logic.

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

**Round 6 (2026-12-18, fw 0.4, `MarvinFpgaTool fw-acap-capture` (section 13) on the 500, Release build of
857e618; raw output `build/hw-tests-2026-12-18-r6/`).** Source: the 700 with `aplay.rbf` (built-in bars /
luma ramp / frame counter + 1 kHz tone, one `fw-script` kept alive per pattern; the codec must be taken out
of reset (`fw-line codec-rst`) after a power cycle, else reg 29 b1 = 0), later the 700 on the vendor
firmware playing real content (`MarvinPlayoutAnalog --loop`, the QR test-disc capture
`decode/captures/marvincapture-GUI-tests/analog-hardware-decoder-0001.avi`).

- **acap, test pattern:** 21.5 MB/s, 0 errors; 50 frames of the `--yuv` file **byte-exact** against the
  generator formula (+3 per line in a field, +1 per frame, rows interleaved F = 0 first); the first slot
  is black (no complete frame yet).
- **acap, 700 composite / S-Video:** `.avi` (YUY2 + PCM) reads in ffmpeg. Bars (composite) 176/128/128,
  160/45/142, 132/156/45, 115/73/58, 89/184/197, 72/100/211, 45/211/114, 27/128/128 (as round 2); luma ramp
  (S-Video) monotonic, 0 negative steps, 26.9 -> 222.3, Cb = Cr = 128; frame counter: every frame that was
  not a repeat = frame index + const (+1 per frame, none lost), both fields equal, flash every 50.
  312 / 313 lines per field, 3.0720 samples per line, 0 VDROP / SYNTH. **The SAA7113 AGC re-settles in every
  run** (CE is pulsed): luma ramps up over the first ~1.9 s (bar 0: 134 -> 176).
- **Composite only: LONG lines** (flag b1, 1440 bytes reached before EAV): 0-18 per 4-5 s in most runs,
  970 in one run (S-Video: 0 in every run). **pin_acap then drops the whole frame** (`max_bad_rows` 0):
  the slot is a repeat, or black before the first good frame (one run: all 100 slots black). Suggest
  accepting LONG-only rows (data truncated, not missing).
- **AC'97 BIT_CLK missing after the codec reset (5 of ~40 runs):** reg 30 = 08 / 09 / 0b, "AC'97 write
  ... still busy" (exit 2) or no audio; `fw-power cycle` recovers. Cause (likely): `ac97_cap` keeps SYNC / SDATA_OUT as
  BIT_CLK-domain registers without a gate, so when the host pulses PD3 they freeze wherever BIT_CLK stopped;
  SYNC or SDATA_OUT high at RESET# release = test mode (aplay gates both with reg 20 b4 for this reason).
  Fix: the same gate in acap / araw (or skip the PD3 pulse when the codec already answers).
- **araw S-Video, coder off:** 28.1 MB/s, 0 lost / VDROP over many runs (one run on a loaded host: 19
  packets lost, 251 records); `.u8` decodes with `ycdec` (yph 0, H/V/C locked, jitter 0.03, line 863.99;
  bars after decoding 182/128/127 ... 15/128/128) — but the sync tips clip at 0 (`tipclip` 0.999, ycdec
  asks for -5 dB: the vendor gain is too high for ADC bypass). Composite (decimated): 14.3 MB/s, 0 lost,
  13.5 MS/s, phase unknown as expected.
- **araw coder, losslessness: confirmed on hardware.** A coded stream recorded with `fw-stream --raw`
  (2a = 03) replayed through `test_pin_acap --design 4`: **94,437 coded records re-encoded bit-exact by
  `pin_acap_code_raw`, 0 mismatches**, 0 undecodable. Ratio on bars 3.37-3.43x (9.2 MB/s on the USB), equal
  to the golden model over a coder-off file of the same signal (3.415x); coded vs coder-off `.u8`: means /
  std equal to 0.06 codes.
- **Y / C phase does change within a stream** (section 6 says it cannot). (a) Coder off, real content
  (vendor playout): 2 clean flips in 5 s in VPO-order records with no line flag (27 phase settings in a 10 s
  capture); none on aplay's bars (4 x 5 s). So the SAA7113's pair order itself moves on some input
  disturbance. (b) **Coder on: records with SHORT (b0) and LOST (b6)** (7 + 1 in 4 s on bars; coder off:
  0 in 20 s) and phase flips after them: the coder's hold lets the LLC -> IFCLK FIFO lose bytes (an FPGA
  bug). (c) The host then rewrites 2a, and in some runs this **oscillates** (phase set 409 times in 10 s on
  real content, 1061 in 3.6 s once): ratio 1.92x instead of 2.88x (golden model over the coder-off file of
  the same content); the `.u8` stays Y first except ~1 % of line windows written before re-detection. In
  the 1061 run **the stream stopped after 3.6 s** (no records, no error) and the tool still said RESULT OK.
- **Audio:** 3.0720 samples per line (acap), 281.25 pairs per sample (araw, 281.2495-281.2567), the tone
  at 999.93-1000.08 Hz, -20.7 dBFS, no 1 ms dropout, on the 500's **right** input (the cables are swapped
  since round 4; left: -72 .. -84 dBFS, 15.625 kHz line crosstalk). Every acap run fills 1-2 samples at
  the stream start (a gap before the first record).
- **Forced host stalls** (SIGSTOP of the tool; 16 x 64 KB per endpoint queued): 50 ms: nothing lost
  (acap and araw decimated). 150 ms: acap 71 ms of audio lost (3404 samples, 9 VDROP stubs: whole records
  dropped once the 4 KB FIFO is full), araw 523 records. 500 ms: ~0.42 s lost. Audio always resumes at the
  exact index (silence filled, 0 jumps), frame slots stay at 25/s.
- Tool: `fw-script` splits lines at spaces (an image path with a space fails: `fw-fpga-load IMAGE.rbf` usage error); the summary has no per-flag
  line counts (a scratch patch printed them; `build/hw-tests-2026-12-18-r6/scripts/r6-debug-patch.diff`).

**Round-6 follow-up (2026-12-18, simulation only; HDL revision 3, to be run on hardware):**

- **Coder-on SHORT / LOST: not reproduced in simulation.** The bench now records the CDC FIFO's highest
  fill (`tb.log`, `CDCMAX`) and can run LLC off-frequency with jitter (`+llc_ppm=N +llc_jit=PS
  +llc_seed=N`: every LLC / IFCLK phase, not only the 9:16 grid of the exact ratio). Coder on at 48 MHz,
  bars / VHS / `worst` / the wrong Y-C lane order, 0 / +1300 / -2100 ppm with 0.8-1.5 ns jitter: the FIFO
  never holds more than **27-33 of 256 words**, no SHORT / LOST / STRAY, bit-exact. So the RTL cannot
  overflow it without an IFCLK-side stall of ~17 us, which nothing in the design produces (pass 2 lags at
  most ~400 cycles; the producer never waits for the host: a full record FIFO gives VDROP stubs, 0 on
  hardware). And SHORT without LOST (7 of the 8 hardware records; 30183 SHORT, 30184 SHORT, 30185 LOST in
  a row) is impossible in the RTL: the LLC side writes exactly `raw_pairs` pair words per period unless it
  sets LOST. What does reproduce it: **IFCLK at 30 MHz** (`IFCLK_MHZ=30`): FIFO full, 178 of 182 records
  LOST, so a slower IFCLK is ruled out only by the "48 MHz" print of the load, not by a measurement.
  Remaining candidates are electrical / timing: an LLC glitch (one net to the SAA7113, the ADV7179 and the
  FPGA) or a marginal IFCLK path (araw fmax 50-55 MHz at 48 MHz). Three of the eight flagged records fell
  within ~0.1 s of the tool's once-a-second status reads (record index / 31,250 per s; weak evidence). **Diagnostics added (rev 3) so the next run tells
  them apart:** register 34 = the CDC FIFO's highest fill in the stream (248 = it overflowed: LOST from
  back-pressure; low with SHORT records = words damaged, not lost); raw line flag b2 STRAY (a word that is
  neither data nor a period start, or data with no record open: a damaged CDC word) and b1 LONG in raw
  mode (more than `raw_pairs` pairs before the BND: a BND lost or read late); the tool prints the line
  flags per bit, the CDC fill and the **measured IFCLK** (uptime register vs host clock). Hardware run:
  araw S-Video bars, coder on, 4 x 10 s; per run note IFCLK, register 34, SHORT / LONG / STRAY / LOST, and
  whether the flagged records coincide with the status lines (run once with `--secs 10` and no `--out`).
- **AC'97 BIT_CLK missing: fixed (rev 3) and reproduced in simulation.** Register 20 b6 gates SYNC and
  SDATA_OUT at the pads (default closed); the tool resets the codec only with the gate closed and opens it
  once BIT_CLK runs, and skips the reset when the codec already runs and answers (section 13). Bench
  (`codec_reset`, `codec_reset_ungated`): a codec model whose BIT_CLK stops while RESET# is low and does
  not start if SYNC or SDATA_OUT is high at its release; the reset lands while SYNC is high. Ungated (the
  old sequence): test mode, register 30 = 09 (hardware: 08 / 09 / 0b); gated: BIT_CLK runs, audio exact.
- **Composite LONG lines:** used truncated (`long_ok`), no more dropped frames (section 13).
- **Sync tips at 0 / the gain ramp:** araw now captures at a fixed -3 dB (section 13).
- **The stream that stopped:** a stall (no records for 300 ms) is reported and gives RESULT CHECK; 2 s
  without records end the capture.

**Rev 4 (2026-12-18, simulation only): LLC through PLL1 and the slip guard** (section 4; benches in
section 8). The Y/C "flips" and LONG lines on the 500 are one-byte slips from an extra LLC edge while the
codec runs ([../rawcap.md](../reference/rawcap.md) "Y/C order"); acap / araw now clock the LLC side from PLL1,
which does not pass single extra or missing edges. New: register 30 b3 = PLL locked, register 35 (lock
drops / LLC-side restarts per stream), 3d b3, line flag b7 CLK (both modes), raw line flag b3 SLIP.
**(2026-12-19: `pin_acap` accepts CLK records now (it had counted them as malformed, so every lock drop gave
RESULT CHECK and the CLK-gated lane rewrite never fired); `clk_records` counts them, a BT.656 CLK record closes
the frame being built and its field is not used; the tool prints the count.)** **Host side, still to do in `fw-acap-capture` (`src/cli/marvin_fpga.c`, not changed here):** read
register 35 after the stream next to 34 and print it ("PLL: n lock drops, m restarts"); count CLK (b7)
and, for araw, SLIP (b3) in the per-flag line summary (`raw_line_flag[3]` / `[7]` are lumped into
"other" today; `PIN_ACAP_LINE_SLIP` / `PIN_ACAP_LINE_CLK` are in `pin_acap.h` now); after a CLK record
the Y/C phase can change, so the 2a lane bit must follow `pin_acap_raw_phase` whenever it changes (not
only once). Expect 3d = 0d / 0a and register 03 = 04.

**Round 10 (2026-12-18, rev 4 on hardware: 500, fw 0.4, `fw-acap-capture`, Release build of 3e6005a plus a
scratch patch printing registers 30 / 35 / 3d and every line-flag bit (`r10-diag-patch.diff`); raw output
`build/hw-tests-2026-12-18-r10/`).** Source: the Deluxe (the 700's replacement): aplay bars + 1 kHz tone
(our Deluxe firmware), then the vendor `MarvinPlayoutAnalog --loop` of the round-6 clip (QR test-disc
capture). The images load as design 2 / 4 rev 4, 3d = 0d / 0a, IFCLK 48.01 MHz. "Codec reset" below =
`fw-line codec-rst low`, 200 ms, `high` before the run.

- **The PLL does not remove the glitch; it turns it into lock drops.** Each codec start puts the 500 in one
  of two states (the round-6 "level set per codec reset"; it mostly survives new runs and CE pulses: four
  runs in a row stayed bad, but it changed once between two runs without a codec reset, files 16 -> 18):
  - **clean (most starts):** register 35 = 00, 0 CLK / SLIP / SHORT / LONG / LOST, CDC fill 3-8 (coded:
    29-30). acap composite bars **70 s: 0 LONG** (1,009,009 video lines, 1751 / 1752 frames good,
    3.0720 samples per line, 0 audio gaps); araw coder off **180 s: phase found once, never changed, 0 SLIP,
    0 CLK**; araw coder on, real content, **180 s: 5,626,792 records, 0 flags, 0 lost, 3.034x**.
  - **bad (after acap 4 of 13 codec resets, araw 5 of 9):** PLL1 loses lock, the LLC side restarts:
    register 35 = 12 (1 restart, 2 drops) to ff (15+ / 15+), **~70-110 events per second** in the worst runs,
    CDC FIFO 244-248 (full). Each event in araw: one SHORT record carrying 5-6 audio samples (taken as
    malformed / lost by `pin_acap`), then the next record flagged CLK, a new Y / C phase (coder off: phase
    set 1550 times in 30 s); with the coder on also **LOST on ~6 % of records** (361,912 in 180 s),
    205,268 records without a reference, ratio 1.8-2.1x, audio 21 SOVF / 13,671 fill gaps. acap: SHORT
    lines (739 in 30 s), field lengths up to 623 lines, 1169 malformed records, 505 SOVF, 603 of 752 slots
    repeated. The record counter stays continuous; the CLK record is not in the per-flag counts (they count
    accepted records only). Record pattern of a bad run: `09-araw-off-badstate-records.txt` (from
    `09-araw-off-badstate.raw`, a `--raw` file for the bench).
  - **The slip guard had nothing to do:** SLIP 0 in every run but one (1 in the worst bad run): between
    restarts the PLL clock is clean, so the earlier one-byte slips are now lock losses (each > 8 IFCLK).
    Whether the PLL's output during the short unlock was still usable (a longer lock filter instead of a
    restart) is open; register 35's drops are ~2 x its restarts.
- **Coder on, real content (clean state):** 8 s `--raw` replayed through `test_pin_acap --design 4`:
  **249,846 coded records re-encoded bit-exact, 0 mismatches**, ratio **2.945x** (the round-6 golden
  model on the same clip: 2.88x); 180 s run 3.03x (2.71 -> 3.04 as the clip loops). Bars from the Deluxe's
  aplay: 3.58x. **No SHORT / LOST from the coder itself in any clean run**: the round-6 coder-on SHORT /
  LOST were the same LLC disturbance. (A 6 s check on the free-running SAA7113 after the aplay hold had
  ended: phase never found, 2a = 03 by default, 1.66x, 170,446 records still bit-exact.)
- **Audio:** the tone source (1 kHz L, 2 kHz R through the vendor playout) arrives **L/R crossed** on the
  500 (its L input carries 2 kHz, R 1 kHz; 64-66 dB separation): the cables are still swapped. Levels equal
  within 0.2 dB.
- **Host load:** one 180 s coder-off run lost 108 USB packets (16,425 records, 1,703+ FPGA drops) while the
  Mac's load average was 18-35 (another job); clock counters unaffected. Not an image problem.
- **Tool:** the IFCLK measurement reads 0.35 MHz on runs > 89 s (the 32-bit uptime counter wraps at
  48 MHz; extend it with the status polls). Register 35 and the CLK / SLIP counts are still to be added to
  the summary (scratch patch above).
- Not done: the rev-3 A/B (no rev-3 `.rbf` kept; an `LLC_PLL = 0` build of rev 4 would serve).

**Round 11 (2026-12-18, the two codec-start states on the 500; raw output `build/hw-tests-2026-12-18-r11/`).**
500 with fw 0.4, acap rev 4 composite, source: the Deluxe's vendor `MarvinPlayoutAnalog --bars`. Tool: a
scratch study mode in `fw-acap-capture` (`r11-scratch.diff`: env `R11=1`; per iteration a **gated** codec
reset (gate closed, PD3 low 5 ms, gate opened once BIT_CLK runs, then the AC'97 init), then 10 x 100 ms
windows with streams on (no USB reads), register 35 read per window; AC'97 registers 00-7e; SAA status
1f; test actions in between). Scratch images (not committed, `rbf/` there): `acap_r11a` = rev 4 + register
20 b7 holding SDATA_OUT low and 2a b7 holding SYNC low; `acap_r11b` = rev 4 with **SDATA_OUT / SYNC (pads
57 / 61) at 4 mA** (minimum current) instead of 24 mA; `acap_r11c` = r11b with `LLC_PLL = 0` (LLC straight
from the pin, seed 2).

- **Root cause: the FPGA's SDATA_OUT output switching couples into LLC.** With the stock drive (24 mA)
  gated resets gave the bad state in **27 of 135** (20 %) (03: 11/40, 05: 4/25, 08: 2/30, 10: 10/40); each bad
  state persists (re-measured 1 s and more later: same level, 28-150 drops/s), i.e. it is set at the reset.
  In a bad state: **SDATA_OUT held low: 0 drops** (10: 40/40 resets clean with SDO low, the 10 bad ones go
  back to their level as soon as SDO switches again); **SYNC held low (SDO still switching): still bad**
  (08: 2/2); both held low: 0 (05: 4/4). With SYNC low the codec sends no frames, so the codec's own
  SDATA_IN is not the source either; and **the codec's state is not**: AC'97 registers 00-7e are identical in
  bad and clean starts (`6a90 ... 26 = 000f, 28 = 0601` (ID 00, XTL-OUT grounded, 27 MHz strap), `6c = 0002,
  6e = 1000`); power-down bits (26 = 2000 PR5, 0f00, 8000 EAPD), register reset (00) change nothing; BIT_CLK
  starts in 0-2 ms and audio runs at exactly 48 kHz in both states (3.0720 samples per line; the lower
  "LLC pairs per sample" of round 10's bad files is pairs lost in the LLC-side restarts, not a rate change).
  The SAA7113 stays locked (1f = 81) in both: the SAA itself is undisturbed, only what the FPGA's CLK1
  input sees. LLC had been running and locked for seconds before every reset, so "release RESET# only once
  LLC is stable" is already the case and does not make it deterministic.
- **Why per reset (inference, not measured):** the codec's PLL makes BIT_CLK = LLC x 512/1125, phase-locked,
  but its frame counter starts at an arbitrary BIT_CLK at RESET# release, so SDATA_OUT's few edges per frame
  (the frame-valid tag bit; commands only during set-up) sit at a fixed, reset-dependent phase against the
  LLC edges. When one lands within a few ns of an LLC edge, the 24 mA edge puts a glitch on the FPGA's LLC
  input (an extra edge: the round-6 slips; rev 4: PLL1 loses lock). ~25 % of the possible phases are bad.
- **Fix: SDATA_OUT and SYNC at minimum current (4 mA).** `acap_r11b`: **0 of 120 gated resets bad** (11:
  40/40 clean also with SDO switching; 12: 80/80, 0 lock drops in 800 windows), BIT_CLK started every time;
  3 x 10 s captures after a fresh reset: register 35 = 00, 0 SHORT / LONG / CLK, 750/751 slots good,
  audio 0 not-ready / invalid. 4 mA is ample for the AC-link (12.288 MHz into one CMOS input through the
  100 ohm row; the 4 mA failures were FD / FIFOADR at 48 MHz). **Direct LLC (`acap_r11c`, no PLL) + 4 mA:
  20 resets x 3 s captures: 0 SHORT, 1 LONG line in 60 s in total** (stock direct clock in a bad state: up
  to ~400 LONG lines per second). Holding SDATA_OUT low after the codec set-up (r11a 20 b7) also works for
  capture (5 s acap in a bad state: 35 = 00, audio clean), but drive strength fixes it for aplay too, whose
  SDATA_OUT carries PCM. No retry loop needed.
- **LLC steps (VHS proxy):** PLL1 (r11b) while the SAA7113 input is switched to an unconnected one
  (02 = c2: horizontal lock lost, 1f = 40, free-run) for 2 / 10 / 100 ms and back (relock; HTC is already
  VTR mode, 08 = a8): **130 lock losses / relocks of the SAA7113, 0 PLL1 lock drops.** This is a proxy: the
  free-run and locked LLC differ little in frequency here; head-switch steps of a real VCR (line phase jumps
  of several us, ~50/s) are untested; that needs a VCR (or the 700 / Deluxe playing a tape) into the 500.
- **Ungated reset (the round-10 method, `fw-line codec-rst` while the image runs):** 04: BIT_CLK never
  started after 39 of 40 such resets (SDATA_OUT frozen high at RESET# release = test mode, round 6); those
  "clean" results only mean no codec clock. Always reset with the gate closed.
- **The 700** never showed it (0 in 20 segments, round 6): same image and drive, so its board routes
  SDATA_OUT farther from the LLC net / its loads (note only, not checked).
- Recommendation: 4 mA on pads 57 and 61 in acap, araw (same `acap.qsf`; araw not run with it yet) and aplay
  (`set_instance_assignment -name CURRENT_STRENGTH_NEW "MINIMUM CURRENT"`); keep the gated reset. PLL1 vs
  direct LLC: with the coupling gone both are clean on bars; the direct clock cannot lose lock on a VCR's
  steps, PLL1 filters any rest (1 LONG in 60 s direct, 0 with PLL1) and survived the relock proxy. Decide
  on a real VHS run with both images (r11b / r11c are ready for it).

**Round 11 follow-up (2026-12-18, no device): the fix in the images.** `acap.qsf` / `aplay.qsf` set
`CURRENT_STRENGTH_NEW "MINIMUM CURRENT"` on `ac_sdata_out` (pad 57) and `ac_sync` (61); the fit reports
show `4mA` on exactly these two, 24 mA everywhere else. The lint checks drive strength now
(at the time `--lowdrive 57,61`; since 2026-12-19 the lint takes `--drive IMAGE`, a per-image drive +
slew table, see crosstalk-audit.md section 8). Default clock again
direct LLC (`acap`, `acap30`, `araw` = r11c's configuration); PLL1 as `LLC_PLL=1` (`acap_pll`,
`araw_pll` = r11b's), both in the manifest; araw's slip guard stays in both. Builds and benches: section
7 and 8. **Hardware confirmation (to schedule):**
1. 500, Deluxe vendor bars into it, `fw-acap-capture` with `acap` (direct): **40 gated codec resets x 10 s
   captures with the codec running** (audio on): register 35 = 00, 0 SHORT / LONG lines, audio 0
   not-ready / invalid; then one 300 s capture (the 523 s run on the 700 is the reference).
2. The same with `acap_pll` (40 x 10 s + 300 s): additionally 0 lock drops (35 = 00).
3. `araw` and `araw_pll`, S-Video, coder on: 20 resets x 10 s each: 0 SLIP records, coded records
   bit-exact (the host's check), 0 Y/C flips.
4. aplay on the Deluxe / 700 (57 / 61 at 4 mA now): codec starts and PCM out still clean (10 starts).
5. **VHS comparison (when a VCR is available):** the same tape section (with head-switch steps, a
   pause / play, a search) captured with `acap` and `acap_pll`, then `araw` / `araw_pll`: LONG / SHORT
   lines, CLK records and register 35 per run, SLIP records; pick the default from that (direct if both
   are clean: simpler, cannot lose lock).

**Round 12 (2026-12-18, partial: stopped early by the owner because the drive settings will change again;
raw output `build/hw-tests-2026-12-18-r12/`).** HEAD 1a48d6c images (57 / 61 at 4 mA; `acap` direct LLC,
`acap_pll` PLL1), Release `MarvinFpgaTool` of HEAD, 500 with fw 0.4. Source: the Deluxe on the vendor
firmware, `MarvinPlayoutAnalog --loop` of the round-6 real clip (QR test disc, moving). Each run: a
separate `fw-line codec-rst low` (holds RESET#), then `fw-acap-capture --input composite --secs 10`, which
finds BIT_CLK stopped and does its own **gated** reset ("after a reset" in all 81 acap / acap_pll runs);
summaries `*-summary.txt`.

- **`acap` (direct), 40 resets x 10 s (`11-acap-reset-*`):** 40/40 RESULT OK, 0 SHORT, 0 CLK, CDC FIFO
  max fill 4; **LONG lines 9 in 400 s** (6 runs with 1-3, used truncated, no frame lost), audio 0 jumps /
  SOVF / not ready / invalid (the 0-3 filled samples at the start are the start-up). "repeated 1" in some
  runs is the incomplete last frame at the stop, not mid-stream.
- **`acap` 300 s (`12-acap-300s-1.txt`):** 7,501 slots, 7,499 good; **0 SHORT / LONG / CLK**, audio
  14,402,651 samples, 0 gaps / jumps. RESULT CHECK only for one host-side USB hiccup at ~50 s (21 packets
  lost, 8 broken records, 7 VDROP, 2 repeated slots) while another job (OrbStack ~790 % CPU) loaded the Mac;
  not an image event. (IFCLK reads 5.09 MHz: the known uptime-counter wrap on runs > 89 s.)
- **`acap_pll`, 40 resets x 10 s (`14-acap_pll-reset-*`) + the load run (`13-...`):** 39/40 clean
  (35 = 00); **2 of 41 runs had one single event each**: register 35 = 12 (2 lock drops, 1 LLC-side
  restart), 1 SHORT line, 1 malformed record, 2 repeated slots, 2 filled audio samples, CDC FIFO 248
  (full during the restart). One event per 10 s run, never the round-10 "bad state" (70-110/s); the clean
  runs show 35 = 00 for the whole run. Not caused by the codec start state (single events mid-run, e.g. at
  6-7 s).
- **Reading so far:** the 4 mA fix holds: no bad codec start in 81 gated resets with either clock. Both
  builds still see rare single LLC disturbances on this moving source: direct as an isolated LONG line
  (harmless, used truncated), PLL1 as a lock drop + restart (costs a SHORT line, a malformed record and a
  repeated frame). So on this evidence **direct is the better default** (its failure mode is cheaper);
  PLL1 stays the VCR comparison build. Whether the residual events are left-over coupling (other pads still
  at 24 mA) or the source is open.
- **Not run:** acap_pll 300 s, araw / araw_pll (20 resets, coder on, re-encode check), aplay on the Deluxe
  with 57 / 61 at 4 mA, the L / R mapping (an L 1 kHz / R 2 kHz test clip was prepared, not played).

## 13. Usage: `MarvinFpgaTool fw-acap-capture` (host side, 2026-12-18; not yet run on hardware)

One process with our FX2 firmware (`fw-load --full` first): `src/cli/marvin_fpga.c` (`fw_acap_capture`),
the pure parts in `src/engine/pin_acapout.{c,h}` (`tests/engine/test_pin_acapout.c`).

```
MarvinFpgaTool fw-acap-capture fpga/acap/out/acap.rbf --input composite --secs 5 --out cap   # cap.avi + cap.wav
MarvinFpgaTool fw-acap-capture fpga/acap/out/araw.rbf --input svideo --secs 5 --out raw      # raw.u8 / .wav / .txt
MarvinFpgaTool fw-acap-capture fpga/acap/out/araw.rbf --input svideo --coder off --out raw   # uncoded (27 MB/s)
MarvinFpgaTool fw-acap-capture --input composite --secs 2                                    # the running image, no files
```

Steps: the image (`pinnacle_fx2fw_load_image`: manifest identity, IFCLK 48 MHz with PRST# held, power-up
when cold), alt 3, PA3 low, registers 00-03 (design 2 or 4), 3d / 3e; streams and coder off; SAA7113
CE pulsed low (5 ms, then 60 ms) and the vendor bring-up's writes (`pinnacle_analog_decoder_regs`:
init table, standard, input, picture; composite `02 = c0`, S-Video `c9`), araw then `11 |= 0a` (VIPB,
ADC bypass) and `13 = 00`; image registers 20-2b (`pin_acapout_image_regs`: araw `20 = 01`, composite
`09` = decimated, one byte per pair; `--test-pattern` acap `20 b1`; the AC-link gate 20 b6 closed); the codec
(`pin_acapout_codec_next`, round-6 follow-up): if BIT_CLK already runs (30 b2), the gate is opened and a
codec that answers (30 b0 within 1 s) is **not reset**; otherwise RESET# (PD3) is pulsed low 5 ms **with
the gate closed**, the gate opens once BIT_CLK runs, then ready is awaited (one more reset if a codec found
running does not answer; failure after 1 s: no audio, `fw-power cycle` recovers); then MarvinRawCapture's
AC'97 set-up through 2c-2f (record source stereo mix, line-in 0 dB); then the stream as `fw-stream`
(FIFORESET, 04 = 01; `--transfers` / `--transfer-kb` apply), records into `pin_acap`.
- **araw front-end gain:** fixed **-3 dB** (`--gain DB`, -3 .. 6; `--gain agc` = the vendor AGC):
  0x03 GAFIX with 0x04 / 0x05 = 0 (`pinnacle_saa7113_reg`, `PIN_ACAPOUT_BYPASS_GAIN_DB10`). With the AGC
  the S-Video sync tips clipped at 0 in bypass (ycdec `tipclip` 0.999, it asked for -5 dB) and the gain
  ramped for ~1.9 s after every start (CE pulse); -3 dB is the SAA7113's minimum, where rawcap measured
  line-locked sync tips at 14-17 and peaks ~208 (docs/reference/rawcap.md; its bars capture was made at -3 dB).
  The AGC acts on the decoder path, whose targets do not fit the ADC codes in bypass; a fixed gain also
  makes the level reproducible. acap (BT.656) keeps the AGC. Check on hardware: `ycdec` tipclip ~0.

- **araw S-Video coder:** starts off; each 100 ms the main thread reads `pin_acap_raw_phase` and writes
  2a = `pin_acap_coder_reg(3, ntsc, phase)` once it is known (MED + LS4; printed with the time), or
  after 0.5 s without a phase with b3 = 0 (rewritten if the phase shows up later). Composite (decimated)
  and `--coder off`: never on. The coded records are decoded in the USB thread (`-O2`: ~0.3 s CPU per
  second of capture on an M-series Mac; a Debug + ASan build is ~3x too slow for the full rate: use the
  release build).
- **Outputs (`--out BASE`):** acap: `BASE.avi` (OpenDML, YUY2 = the UYVY frames byte-swapped, one per
  slot from `pin_acap`, the audio interleaved before each frame as it arrived; `--yuv`: `BASE.yuv`, raw UYVY 720 x 576 / 480
  frames), `BASE.wav`. araw: `BASE.u8` (docs/reference/rawcap.md: one byte per sample, Y first; records before the
  phase was known are held, up to 16 MiB, and written Y first once it is; a record lost in transport is
  filled with repeats of the last pair; never-known phase: the bytes as they came, said in `BASE.txt`),
  `BASE.wav` (continuous: the lost samples as silence, from the sample index), `BASE.txt` (rawcap's keys
  plus records, lost records, the coder register and ratio, the measured LLC pairs per audio sample).
- **Summary:** records (malformed), samples per record with the 0-7 histogram; BT.656: field starts,
  lines per field per F (min..max), video lines, stubs, VDROP, SYNTH, RESYNC, frames and slots; raw:
  records, lost, VDROP, coded / 2-D, the ratio (decoded / coded payload bytes, lane-set header included),
  undecodable, the phase and when the coder went on, LLC pairs per sample; audio received, filled,
  jumps, SOVF / not ready / invalid; line flags per bit (raw: SHORT, LONG, STRAY, TIMEOUT, LOST; BT.656:
  all, and the LONG lines used truncated); the IFCLK measured (uptime register 14-17 against the host
  clock over the stream: must read 48.00 MHz) and the CDC FIFO's highest fill (register 34, rev 3).
  Exit 4 (`CHECK`) on packet loss, framing errors, malformed or undecodable records, audio jumps, a
  **stall** (no records for 300 ms: printed with the time; after 2 s without records the capture ends) or
  a write error. (Round 6: the stream stopped after 3.6 s and the tool said RESULT OK.)
- **Composite LONG lines:** `pin_acap_config_t.long_ok` (default 1): a row flagged LONG only (over-long
  line, its first 1440 bytes kept) is a good row (`lines_truncated`), so the frame is used; other flags
  still reject the frame (`max_bad_rows` 0). Round 6: 0-18 LONG lines per 4-5 s, once 970, and every one
  made a whole frame repeat (one run: 100 black slots).

## 14. `acap_diag`: the LONG-line diagnostics (2026-12-19, simulation only; not run on hardware)

Goal (handoff-2026-12-18 section 3.2, owner: "we don't want extra bytes"): find the cause of the residual
LONG lines (round 12: direct LLC 9 in 400 s; `acap_pll` 2 lock-drop restarts in 41 runs) and prove the fix
with 0 per hour. `acap_diag` is `acap` (direct LLC, 48 MHz) built with `DIAG=1` (`fpga/acap/build.sh diag`;
`diag30` = the same at 30 MHz). Same pads, drive and lint as `acap`; no new outputs. Not in the manifest:
load with `--dev-image` (the `.lint` must pass). The shipped images are built with `DIAG=0` and do not
contain any of it (the parameter removes every hook).

### 14.1 What the evidence must discriminate

A LONG line on a stable source has two possible origins: (1) a stray LLC edge at the FPGA pin (the VPO
register takes one byte twice), or (2) a line the SAA7113 really made longer. And for (1), which aggressor
makes the edge: the FD bus / FIFO strobes (IFCLK domain, 24 mA fast), the 48 MHz IFCLK itself (pad 16 next
to LLC on pad 17), the AC-link (fixed in round 11, but SYNC / SDATA_OUT still switch), I2C (SDA 24 mA, SCL
from the FX2), or something not ours. So `acap_diag` measures, for every line period:

- **L**: LLC edges from EAV to EAV as the FPGA's LLC side counted them (1728 PAL, 1716 NTSC), and **S**: edges
  to the SAV. Every LLC edge, active part or blanking, is counted; an extra edge in the blanking makes the
  period 1729 long without a LONG flag, so L shows the real stray-edge rate (about 1.2x the LONG rate if
  the edges are uniform in time).
- **A step detector against an independent time base.** The FX2's IFCLK comes from its own crystal. A free
  4-bit true Gray counter of LLC edges (the state is the Gray code: one flip-flop changes per edge, so a
  runt pulse advances it by 0 or 1, never more; 14.9) is synchronised into IFCLK and unwrapped (N). One block = B IFCLK cycles =
  exactly 9 LLC periods (B = 16 at 48 MHz, 10 at 30 MHz). A = sum of N over a block;
  D = A(k) - A(k-2) - 18 B. With a clean clock every term of the sum is 18 (rarely 17 / 19 when an edge sits
  on a sampling instant: |D| <= 3); one extra edge adds +1 to every term for the next 2 B cycles, so D runs
  16 (1 - f), 16, 16 f and reaches +B once whatever its phase f; a missing edge gives -B. A frequency offset
  or a VCR's line-rate wander moves D by 18 B x the relative error: nothing (a fast one, a VCR head switch, may not be: 14.6). A
  detection = |D| crossing the threshold (register 39, default 3 B / 4 = 12) from below, for any |D| (a
  step of k edges gives up to k B; D is logged saturated to s8); it is logged with its position (N since the
  period start, LLC edges: within 0..+18 of the edge, simulated 0..15) and D.
  So: **L + 1 with a + detection = a stray edge at the FPGA; L + 1 without one and with dN = L = most
  likely the SAA7113's line** (14.6 for the limits of that reading).
- **What our outputs did at that moment:** over the two blocks (32 IFCLK, 0.67 us) ending at the detection:
  SLWR cycles, FD bit edges (sum of popcounts), SDATA_OUT edges, an I2C edge (SCL or SDA). The same window
  is taken once per period at a pseudo-random position (LFSR) as a **control**; event and control windows
  come from the same runs, so the comparison is direct. (Not at the period's end: in simulation that window
  had 0 % SLWR, because a line's record goes into the FIFO right after it ends: the packet writes are locked
  to the line phase. The random control reads 15.2 % against 14.5 % from the packet count.)
- **A trace** (2 M4K ring, 512 IFCLK cycles) of N[5:0], FD edges, SLWR, FIFOADR1, SDATA_OUT, SCL, SDA, the
  period start, detections and the injector, frozen half a ring after the first detection after an arm:
  where exactly the step is and what switched in the cycles around it (`pin_acapdiag_trace_analyse`).

A/B controls in the one image (no rebuild): the **FD injector** (register 3c: in every cycle without SLWR
the FD pins toggle: all 8 bits, all 8 every 2nd cycle, only FD0 = pad 7 (nearest LLC / IFCLK), only FD7 =
pad 144; the FX2 takes FD only with SLWR, so the data stays exact) makes the FD bus the strongest possible
aggressor; **video off** (20 b5, stubs only) makes it nearly idle while the LLC side runs exactly as
before; the **AC-link gate** (20 b6) and the **codec held in reset** (PD3) remove the AC-link / the codec;
the host's **I2C load** and **speed** add or remove I2C traffic (the tool does no I2C while streaming by
default). IFCLK 30 vs 48 MHz: `acap_diag30`.

Not chosen: per-line counts of all IFCLK-domain activity (SLWR, FD toggles, FIFOADR, PKTEND) in the
trailer, as first planned: the host knows them exactly from the stream (SLWR = 512 per packet, FD = the
packet bytes, FIFOADR once per packet, PKTEND never driven), and only the timing at the event is unique to
the FPGA (the windows). A PLL1 copy of LLC as the reference (instead of IFCLK): PLL1 lost lock on these
events in round 12, so it would fail exactly when needed, and a running PLL next to pads 15-19 changes the
experiment.

### 14.2 Changes to the HDL (all under `DIAG`; `acap.v` parameter, default 0)

- `acap_diag.v` (new, IFCLK): synchronisers, N, the detector, the windows, the per-period latches and the
  trailer mux, the trace ring, registers 36-3c and the 80-ff window, the injector pattern.
- `acap_llc.v` (`DIAG`): per period the edge counter (dbc), its value at the first SAV, a period counter
  (mod 16) and a toggle at each period start (`pst_tog`); two parameter words after END and before BND
  (`Q_DL`, `Q_DS`: b15 0 = {seq, L}, 1 = S). The other images' FIFO words are unchanged.
- `acap_vprod.v` (`DIAG`): records 12 bytes longer (admission sizes too), the trailer written in S_HDR
  before the header (offset 9 + P + 4n), byte 7 b6 set; the parameter words of the open record go to
  acap_diag (`d_par`).
- `acap.v` (`DIAG`): a 4-bit Gray counter on LLC; **one more IFCLK register in front of FD / FD enable /
  SLWR / FIFOADR** (the IOE registers; all four one cycle later, in the same relation to each other and to
  nothing else on the FX2 side: the flag loop gets one cycle less of pkt_in's SETTLE margin, 4 of 8; the
  bench's fx2_model checks every FX2 timing rule) whose FD input the injector XORs in cycles without SLWR;
  register 3d b4 = DIAG; reads 36-3c and 80-ff from acap_diag. The generator is left out (`HAS_GEN=0`, LEs).

### 14.3 Record trailer and registers

Record byte 5 (the sample-count byte) **b6 = 1: the record ends with 12 trailer bytes after its samples**
(payload length = record length - 7 - 4n - 12). `pin_acap` strips it and calls `on_diag`.

| Trailer byte | Field |
|---|---|
| 0-1 | u16: b10:0 **L** (LLC edges from the previous period start to this one's end: EAV to EAV), b14:11 LLC period counter (mod 16), b15 **dN** b0 |
| 2-3 | u16: b10:0 **S** (edges to the period's first SAV, 0x7ff none), b14:11 IFCLK period counter (equal to the LLC one when both describe this record), b15 I2C edges in the period |
| 4 | b1:0 + detections (sat 3), b3:2 - detections, b4 FD injector on, b7:5 SDATA_OUT edges in the event window (sat 7) |
| 5-6 | u16: b10:0 first detection's position (LLC edges since the period start; 0x7ff none), b11 its sign (1 = missing edge), b12 an I2C edge in the event window, b15:13 I2C edges (SCL + SDA) in the period (sat 7) |
| 7 / 8 | event window: b5:0 SLWR cycles (0..2B), b7:6 **dN** b2:1 / FD bit edges (sat 255) |
| 9 | D at the first detection (s8; +-B = one whole edge) |
| 10 / 11 | control window (random position): b5:0 SLWR cycles, b7:6 **dN** b4:3 / FD bit edges |

**dN** (since 14.9): the step detector's own LLC edge count (N) over the IFCLK period, mod 32. In every
simulated clean period dN = L mod 32 exactly (offset 0, also with jitter and a 300 ppm offset). dN != L
means the data path and the counter saw different edges.

| Reg | R/W | Meaning |
|---|---|---|
| 36-37 / 38 | R | + / - detections while streams were on (u16 / u8, saturating; cleared at the stream start and by an arm; kept after the stream) |
| 39 | RW | detection threshold (default 3 B / 4: 12 at 48 MHz, 8 at 30) |
| 3a | W / R | W: b0 arm the trace (also clears 36-38), b1 trigger by hand, b3:2 trigger on - / + detections (power-up 11); R: b0 triggered, b1 frozen, b3:2 the mask |
| 3b | W / R | W: trace page (0-15, 32 entries each); R: write address b7:0 (= the oldest entry once frozen) |
| 3c | RW | b0 FD injector on, b2:1 pattern (0 all 8 bits each idle cycle, 1 every 2nd, 2 FD0 / pad 7, 3 FD7 / pad 144); R b7 write address b8 |
| 3d | R | as section 3, plus b4 = DIAG: `acap_diag` / `acap_diag30` read 14 (BT.656, no generator) |
| 80-ff | R | the page: entry {page, ptr[6:2]}, 4 bytes each (b7:0, b15:8, b17:16, 0) |

Trace entry: b5:0 N mod 64, b9:6 FD bit edges in the cycle, b10 SLWR, b11 FIFOADR1, b12 SDATA_OUT, b13 SCL,
b14 SDA, b15 the period-start toggle, b16 detection, b17 injector active. The I2C pads are sampled as seen
on the pins (SCL is an input only; SDA open drain), through 3-FF synchronisers (edges at 48 MHz resolution).

### 14.4 Simulation (`fpga/sim/run_acap.sh diag`; checker `check_acapdiag.py`)

The bench (`tb_acap -P DIAG=1 -P HAS_GEN=0`) injects LLC faults at the FPGA pin as for the round-11
benches (an extra 3 ns pulse in the low phase; a missing rising edge) and logs each with the LLC side's
period index and edge count. `check_acapdiag.py` requires: a trailer on every record, both period counters
equal, L and S per record = the stimulus' period +- the faults in it, exactly one detection of the right sign
per fault within -4..+40 edges, none without a fault, registers 36-38 = the faults, the trace frozen with
the detection at entry 255 and N stepping by +-1 across it, the I2C page = the ring, the control windows'
SLWR duty within 0.5-1.5x the packets'. Clean benches also pass the full record check (`check_acap.py`
with the trailer stripped) and the host parser.

| Bench | Set-up | Result |
|---|---|---|
| diag_glitch | 48 MHz, direct LLC, an extra edge every 15,000 LLC periods, a missing one every 52,500 | 399 records, **59 of 59 faults detected** once each with the right sign (46 +, 13 -), position 0..+16 edges after the fault, D 12..16 (-16 for missing); L and S exact in every record (340 nominal, 59 off by one); registers 36-38 = the faults; trace frozen with the detection at entry 255, N steps +0.99 across it; control SLWR duty 15.2 % vs 14.5 % from the packets; host parser on the same packets: 399 trailers, 46 + / 13 - |
| diag_clean | no fault, LLC +300 ppm, 0.8 ns jitter | 0 detections, every L = the stimulus', the records exact (check_acap with the trailers stripped) |
| diag_clean_neg | no fault, LLC -2100 ppm, 1.5 ns random-walk jitter | 0 detections (with the first default threshold 10 this bench gave 2 false detections at D = 10: the bench's jitter accumulates as a random walk, 5 ns rms over a window, far beyond a real PLL clock; the default is now 3 B / 4 = 12, and D is logged so the host can tell a whole step (+-B) from noise) |
| diag_inject | injector pattern 0 (all FD bits every idle cycle), manual trace trigger | the stream byte-exact (check_acap), FD edges in the control windows >= 8 per idle cycle, trace frozen by hand, injector bit set; no detection |
| diag_inject2 | injector pattern 1 (every 2nd cycle) | byte-exact, no detection |
| diag30_glitch | 30 MHz IFCLK (B = 10, threshold 8), faults as diag_glitch | 59 of 59 detected, position 0..+17, trace step -1.00 (a missing edge first) |

The shipped-image benches (DIAG = 0) all pass unchanged with the edited sources (gen, raw, codec_reset*,
raw_glitch*, raw_slipguard, raw_llcstop*, bt656, ... : `run_acap.sh` full run).
In simulation the FD bus does not couple, of course: the injector benches only prove that it leaves the
data exact and is visible in the windows and the trace.

### 14.5 Build (Quartus 11.0, EP1C3T144C8)

| Image | LEs | M4K | IFCLK slack | VPO (llc) setup | Lint |
|---|---|---|---|---|---|
| `acap_diag` (`build.sh diag`, 48 MHz) | **2,625 / 2,910 (90 %)** | 11 / 13 | +2.23 ns | +7.51 ns (as acap) | PASS (seed 5, crc e6e0fc66; seeds 3, 9, 4 fail on pad 50) |
| `acap_diag30` (`build.sh diag30`) | 2,630 | 11 / 13 | +12.5 ns at 30 MHz | +7.51 ns | PASS (seed 9, crc 9515aa0e; 3 fails) |

acap is 2,349 LEs with the generator; the diagnostics cost ~350 LEs (the generator, ~70, is left out) and
2 M4K (the trace). Drive as acap (57 / 61 at 4 mA, everything else 24 mA fast); the fit report shows the FD
output registers in the IOEs as in acap, but FD's output-enable register is not packed into the IOE here
(acap: it is); it only changes at the stream start / stop. Not in the manifest (`--dev-image`). Rebuild
when package A's per-image drive table lands (the .qsf / lint change).

### 14.6 Host side and how to read the evidence

`src/engine/pin_acapdiag.{c,h}` (test `tests/engine/test_pin_acapdiag.c`): trailer parsing, statistics
(`pin_acapdiag_feed` from `pin_acap`'s `on_diag`), the report, the trace analysis. `MarvinFpgaTool
fw-acap-capture` with the `acap_diag` image (register 3d b4) arms the trace, prints the detections each
second and at the end the report, the registers and the trace verdict; `--diag-inject 0..3|off`,
`--diag-thresh N`, `--diag-trace FILE`; A/B options for every image: `--video-off`, `--aclink-off`,
`--codec-hold`, `--i2c-speed 100|400`, `--i2c-load N`. `test_pin_acap --diag packets.txt` runs the same
statistics on a bench's or a `--raw` capture's packets.

Reading a run (the report's lines):
1. **"L ... +1 N (with a + detection M)"**: M = stray LLC edges at the FPGA. "+-1 without a detection"
   with **dN = L** ("of them dN != L" = 0): no step against IFCLK and the counter saw the same edges as
   the data path: most likely lines the SAA7113 made longer or shorter, or a step below the threshold
   (lower register 39 and repeat to tell). With **dN != L**: the data path and the counter disagree,
   i.e. a runt pulse that clocked the one and not the other (the FPGA side, not the SAA7113). A single
   +-1 in dN - L that the next record undoes (+1 then -1) is the two synchronisers taking the period start
   a cycle apart (metastability; never seen in simulation), not a runt. The "dN - L" line of the report
   gives the histogram. A whole extra edge seen by both is always a step against IFCLK; a sub-threshold
   step (a partial / slow phase change) is not detected.
   **VCR sources:** a frequency error e of LLC against IFCLK over the last two blocks gives D = 18 B e
   (288 e at 48 MHz, 180 e at 30): the threshold (12 / 8) is e = 4.2 % / 4.4 %. A head switch, where the
   SAA7113's PLL pulls the line phase by ~1 us within ~10 us, can reach that (guess): such detections sit
   on the head-switch lines, have dN = L and a D that is not +-B-shaped; they are not stray edges.
2. **"first in a period: active part / blanking"**: both should appear in proportion 1440 / 288 if the edges
   are uniform in time; a cluster in the position histogram points at something line-locked (the AC-link is
   locked to LLC; the FIFO writes are locked to the line end, see 14.1).
3. **"windows: SLWR busy events x % vs controls y %"** (and FD edges): x >> y = the detections happen while
   the FD bus / strobes switch: FD-bus coupling (confirm with A2 = 0 and A3 >> A0). x ~ y: not the FD bus.
   SDATA_OUT edges / I2C edges in the event windows likewise against A6 / A7 / A8-A10.
4. The trace: the step's cycle and what switched within +-8 cycles of it (one event per run, the first).
5. Rates: detections per hour in A0 vs each A/B step (`scripts/hw/round13-longline.sh`, 30 min per step at
   ~80 per hour gives ~40 events: a drop to 0 is significant, p ~ e^-40).

### 14.7 Hardware test plan (round 13; `scripts/hw/round13-longline.sh`)

Stable source (Deluxe vendor bars, then the round-6 clip), composite, the codec running unless noted,
3 x 10 min per step: A0 acap_diag baseline; A1 acap_diag30 (30 MHz IFCLK); A2 --video-off; A3-A5 the FD
injector (all bits, FD0 / pad 7, FD7 / pad 144); A6 --aclink-off; A7 --codec-hold; A8 / A9 I2C load at 100 /
400 kHz; A10 100 vs 400 kHz without load (two runs, A10-100 / A10-400; the Deluxe runs 400 kHz since fw 0.7, its
EEPROM dumped and compared around every run); B0-B4 acap, acap_pll and package A's drive variants (acap_fdslow,
acap_fd16, acap_sda24; LONG lines only). **Pass: 0 LONG lines and 0 detections in every run of the chosen
configuration.** Then the VCR (section 12 round 11 item 5) with acap_diag: L off without a detection there
= the SAA7113's own irregular lines, to be separated from ours.

### 14.8 For the reviewer (Fable) before it runs on hardware

- `acap.v` pin stage: FD / SLWR / FIFOADR / FD enable one cycle later in DIAG builds only; the injector
  can change FD only when `slwr_pk` (the next SLWR) is 0 and FD is enabled; SLOE / SLRD / PKTEND unchanged
  (0). Confirm nothing else on the FX2 side depends on the cycle (pkt_in's SETTLE: 4 cycles of margin left).
- The injector at 48 MHz with all 8 FD bits is a strong aggressor by design (24 mA): is it safe for the FX2
  (inputs only while SLWR is low, SLOE 0) and for the USB link? Default off; host-controlled.
- `acap_llc.v`: the two extra words per period (CDC FIFO bandwidth in the blanking; the sequencer now 6
  states long) and that the non-DIAG images' word stream is unchanged.
- `acap_vprod.v`: S_HDR now writes trailer bytes before the header, commit with the last header byte;
  admission lengths include the trailer.
- `acap_diag.v`: Gray counter crossing (a true Gray counter since 14.9: one flip-flop per LLC edge, so
  a runt pulse cannot jump it), D's modular arithmetic, the period-latch alignment (trailer of record k = period k:
  the period counters in bytes 1 and 3 check it in every record), the trace RAM inference (2 M4K).
- `--codec-hold` leaves PD3 low after the run (the next capture resets the codec, gated).
- Lint: same allow-list as acap, `--drive acap_diag` / `acap_diag30` (per-image table, crosstalk-audit.md
  section 8).

### 14.9 Pre-hardware review fixes (2026-12-19)

- **|D| of any size is detected.** `ge_p` / `ge_n` required D[10:7] = 0, so |D| >= 128 (a step of 8 or
  more edges at 48 MHz) was never a detection; worse, D falling back below 128 two blocks later then
  counted as a "crossing from below" at the wrong position. Now any |D| >= threshold counts (D8 still
  saturates for the trailer). Mutation check: with the old comparison the new `diag_jump` bench fails
  (29 errors: detections without a fault, misplaced).
- **A true Gray counter on LLC** (acap.v): the state register holds the Gray code and the next state is
  gray(bin(g) + 1). Per edge exactly one flip-flop's D differs from its Q, so a runt pulse that clocks only
  some flip-flops (or leaves one metastable) gives the old or the next value: the count cannot jump.
  The former binary counter + registered Gray code could jump by up to 15 on such a pulse, and the report
  would then have read it as the SAA7113's line. Same 4 flip-flops; a few LEs of next-state logic.
- **dN per period** (trailer spare bits, 14.3): the counter's edge count over the IFCLK period, mod 32.
  dN = L in every clean simulated period; dN - L tells a runt seen by only one of the two from a line the
  SAA7113 made longer (14.6 item 1, softened accordingly). Host: `pin_acapdiag_rec_t.dn`,
  `pin_acapdiag_dn_diff`, report line "dN - L", `l_off_nodet_dnx`.
- **Trailer can no longer tear:** acap_vprod raises `d_busy` while it writes the 12 trailer bytes; a period
  start in that window is taken over (`ps_go`) when it ends. N is taken at the real start, so positions and
  dN stay exact; a detection in the deferred cycles counts to the old period (position >= its length).
- **Trace trigger gated with `on`:** a detection triggers the ring only while the streams are on (a stray
  edge before the start no longer freezes it early); the manual trigger always. (No host change.)
- **VCR false detections:** documented in 14.6 (D = 18 B e; a head switch can reach the threshold).
- DIAG = 0 is untouched in function: `d_busy` is `DIAG != 0 && ...` (constant 0), the Gray counter and
  acap_diag are inside `g_diag`. The shipped acap / araw images were not rebuilt (their HDL output is the
  same; the DIAG = 0 benches pass, below).

Simulation (`run_acap.sh diag`; new benches `diag_jump` / `diag30_jump`: the detector's counter alone
jumps by K = 9 (48 MHz) / 13 (30 MHz) every 15,000 LLC periods, so |D| reaches K B = 144 / 130, L stays
nominal and dN - L = K): see the table below. `check_acapdiag.py` now also checks dN - L in every record
(`--dn-off`, default 0, +-1) and D up to min(127, K B) for jumps.

| Bench | Result (2026-12-19, review-fix HDL) |
|---|---|
| diag_glitch | 59 / 59 faults detected (46 + / 13 -), position 0..+16, trace step -1.01; dN - L = 0 in all 399 records (extra / missing edges are seen by both) |
| diag_clean, diag_clean_neg | 0 detections; dN - L = 0 in all 399 / 240 records; records exact |
| diag_inject, diag_inject2 | byte-exact, 0 detections, dN - L = 0 |
| **diag_jump** (48 MHz, K = 9) | 28 / 28 jumps detected, position 0..+19, D up to 127 (saturated), trace step +8.99; dN - L = +9 in exactly those 28 records, 0 elsewhere; L nominal |
| **diag30_jump** (30 MHz, K = 13) | 27 / 27 detected, position 0..+22, trace step +13.00; dN - L = +13 in those 27 records |
| diag30_glitch | 59 / 59, position 0..+17, trace step +1.00 |

The DIAG = 0 benches (gen, raw, codec_reset*, raw_glitch*, raw_slipguard, raw_llcstop*, raw_deci30, bt656*,
gen_ntsc, coder_*) all pass: `run_acap.sh` full run, SIM PASS (34 benches).

Builds (Quartus 11.0, lint PASS with the new hard floors; 14.5 superseded):

| Image | Seed | LEs | ifclk setup | FD / SLWR pad slack | Hold | .lint crc |
|---|---|---|---|---|---|---|
| `acap_diag` | 2 | 2,673 / 2,910 (92 %) | +2.32 | +5.19 / +5.08 (IOE registers, as acap) | +0.86 | 66164a01 |
| `acap_diag30` | 2 | 2,678 (92 %) | +11.70 (30 MHz) | +14.59 / +14.48 (slow) | +0.85 | 9afcbf1c |
| `acap_diag_fdslow` | 3 | 2,673 | +2.70 | +2.81 / +2.70 | +0.86 | beef6116 |
| `acap_diag_fd16` | 3 | 2,673 | +3.93 | +4.97 / +4.85 | +0.86 | 15dbf1b1 |

llc setup +7.51 ns in all. +48 LEs against the first build (dN, the deferral, the wider compare). Seeds 1
and the old 8 fail the classifier gate on pad 50 (as before: placement-sensitive).

## 15. The line coder on composite (one lane; 2026-12-19, simulation only, not run on hardware)

Owner's request (2026-12-19): the araw coder also codes **composite**. Composite is captured decimated
(register 20 b3: one byte per LLC pair, 13.5 MB/s, one ADC: both bytes of a pair are the same sample,
[../rawcap.md](../reference/rawcap.md)), so a record carries one lane of CVBS samples at 13.5 MS/s.

### 15.1 Design decision: the existing one-lane path with MED, no new predictor

- **No new HDL datapath.** `acap_coder.v` already had a one-lane mode behind the build parameter
  `HAS_DECI` (`CODER_DECI` in `acap.v`, simulated in round 10 as `coder_comp`, left out of the image
  for LEs): the decimated byte stream goes to lane 0 (LEFT / MED, the ring holds one line of composite
  samples: MED's reference is the sample one line, `line_pairs`, earlier), lane 1 is "none" (lane-set
  byte 0 b7:4 = 15), register 2a b2 (chroma set) and b3 (lane bit) are ignored. Turning it on costs
  **+13 LEs** (2,802 -> 2,815): `CODER_DECI` now defaults to 1 (araw images). The bitstream is the
  existing one (codec-reference.md sections 2-4, 10), so `pin_codec`, `pin_acap`, `pin_rawdec` and
  `anacheck` decode it unchanged (they already handled one-lane lane sets).
- **Register 3d b5 = 1:** the image codes one-lane records (`PIN_ACAP_3D_CODER_ONE_LANE`). The host
  switches the coder on for composite only when it is set (`pin_acap_coder_lanes(svideo, r3d)`: 2
  S-Video, 1 composite, 0 = leave composite uncoded), so an older araw still runs uncoded.
- **Host start:** one lane has no Y / C phase, so 2a = `pin_acap_coder_reg(3, ntsc, -1)` (= 03 / 07)
  is written at the stream start (fw-acap-capture: `x->one_lane`; the app path: `pin_anacap_coder_lanes`
  1 from `pin_asrc_anacap` with register 3d). The first records are 1-D until MED has its line of history
  (2 records of 432), as on S-Video.
- **Why MED and not a CVBS predictor** (measured below): the subcarrier (4.4336 MHz at 13.5 MS/s, 3.045
  samples per cycle; PAL phase -90 degrees per line, +180 two lines back, ~0 four lines back) defeats
  every cheap predictor about equally. On real composite MED is within 1 % of the best cheap candidate
  (`med(x1, x3, x4)`, a MED over the sample one subcarrier period back, which wins only on composite
  made from S-Video captures); LS sets on the subcarrier (cvbs-1d, 7 taps x 4 classes) gain 5 % and
  cvbs-2d (14 taps) 11 %, at 250-1000 LEs the EP1C3 does not have (97 % used). Four lines back (the PAL
  subcarrier repeats) needs a 3,456-sample ring (4 M4K, none left) and loses on real content anyway.
- **Kept flexible:** the lane-set header names the predictor per record (pin_codec ids; 12-14 are free),
  so a later image can add a composite predictor (e.g. `med(x1, x3, x4)` as id 12: the MED comparator
  fed from the idle lane-1 shift registers, estimated 20-30 LEs) without a format or host change beyond
  the id; `decode/codec/codec_cvbs` re-ranks candidates on new captures. Record period: 864-pair
  composite records (register 2b = 216, one record per line) code 1.5 % better than the host's 432 (both
  simulated bit-exact); the host keeps 432 for now (`pin_acapout_mode_t.raw_pairs` changes it; NTSC
  would need 856 so that n <= line_pairs keeps MED on).

### 15.2 Offline measurement (`decode/codec/codec_cvbs`, exact coded size, lane-set header included)

Records of 432 samples (the host default; 864 in brackets where measured), 8 chunks of 4 frames per
source, the coder's 2-D / restart rules. Bits per sample (ratio against 8 bits):

| Predictor | comp-locked (real composite, 700 rawcap, 2026-12-16) | comp-freerun (real) | VHS as composite (S-Video Y + C - 128) | bad tape as composite | round-13 araw composite: NO PICTURE (flat 56-83, a dead input, not bars; 15.4) |
|---|---|---|---|---|---|
| LEFT (level 2) | 4.54 (1.76x) [864: 4.47] | 4.01 (1.99x) | 5.48 (1.46x) | 4.59 (1.74x) | 2.12 (3.77x) |
| **MED (level 3, shipped)** | **4.29 (1.86x)** [864: 4.24, 1.89x] | **3.75 (2.14x)** [3.70, 2.16x] | 5.23 (1.53x) | 4.34 (1.84x) | 1.98 (4.03x) |
| med(x1, x3, x4) (comb MED) | 4.33 (1.85x) | 3.82 (2.10x) | 4.71 (1.70x) | 4.15 (1.93x) | 2.11 (3.79x) |
| med(x3, a0, a3) | 4.46 (1.79x) | 3.99 (2.01x) | 4.95 (1.62x) | 4.30 (1.86x) | 1.98 (4.03x) |
| x1 + x3 - x4 | 4.47 (1.79x) | | 4.85 (1.65x) | 4.32 (1.85x) | 2.71 (2.95x) |
| med(x1, x[i-4L], x[i-4L-1]) (needs 4 lines of ring) | 4.44 (1.80x) | 3.87 (2.07x) | 5.33 (1.50x) | 4.47 (1.79x) | 2.00 (4.00x) |
| LS ref x1, taps x2-x4 + a[i+1], a0, a[i-1], fitted on comp-locked | 4.16 (1.92x) | 3.68 (2.18x) | 4.94 (1.62x) | 4.20 (1.90x) | 2.54 (3.15x) |
| cvbs-1d (7 taps, 4 classes) | 4.07 (1.97x) | 3.53 (2.26x) | 4.58 (1.75x) | 3.97 (2.02x) | 2.58 (3.11x) |
| cvbs-2d + KCLASS (14 taps) | 3.86 (2.07x) | 3.38 (2.37x) | 4.33 (1.85x) | 3.77 (2.12x) | 2.44 (3.28x) |
| LS4 S-Video chroma set on composite | 8.04 (0.99x) | | 7.59 | 7.16 | 8.11 |

So composite at 13.5 MB/s becomes **~7.3 MB/s (1.86x)** on real footage with MED, ~6.3 MB/s with
`cvbs-2d` if an image ever has room. Fitted 4-tap LS sets with reference 128 lose ~1 b to their DC gain
error; fitted sets with reference x1 generalise badly (fitted on one source, worse than MED on the others).

### 15.3 Reference model, simulation, host (all PASS)

- **C model:** `pin_acap_code_raw` one lane (unchanged). New `test_pin_acap` case `test_coded_composite`:
  a slice of the round-13 capture (`tests/engine/acap_comp_slice.h`, 8 records; no picture, a flat level:
  see 15.4) and a synthetic PAL
  composite (sync, burst, ramp, PAL-switched chroma; 96 records), MED (2-D where the FPGA would) and
  LEFT: through `pin_acap` byte-exact, `raw_coded_raw` exact, every record's coded length equal to an
  **independent cost model** in the test, golden total size + FNV hash pinned (918 / 31,142 / 34,609
  bytes). `pin_acap_stats_t.raw_coded_raw` (raw bytes the coded records stand for) replaces the
  `2 x 432` ratio arithmetic in fw-acap-capture (wrong for one byte per pair). `test_pin_anacap`:
  `pin_anacap_coder_lanes` (one lane on at t = 0, 0 lanes never). The codec_cvbs cost model agreed with
  the HDL's coded sizes (coder_comp 1.879x simulated vs 1.86x modelled on a different slice).
- **Simulation** (`run_acap.sh coder`, araw with `CODER_DECI` = 1 by default now; every coded record
  re-encoded by the reference encoder and equal to the FPGA's bytes, per-sample trace equal):

| Bench | Input | Records | Ratio |
|---|---|---|---|
| coder_comp | comp-locked, 432-pair records, MED, 2nd byte | 269 (259 2-D), 0 mismatch | 1.879x |
| coder_comp864 | same, 864-pair records | 134 (131 2-D) | 1.902x |
| coder_comp1d | same, LEFT, 1st byte, 2a = 0e (b2 / b3 set: ignored for one lane) | 269 | 1.725x |
| coder_comp_late | coder switched on after 2 ms (host start) | 208 coded (200 2-D) | 1.881x |
| coder_comp13 | round-13 araw composite, NO PICTURE (flat level 56-83, 15.4; `gen_acap_stim.py rawdup`: each sample twice on VPO) | 269 (259 2-D) | 4.031x (a flat signal, not a composite ratio) |

Full `run_acap.sh` with `CODER_DECI` = 1 as the default: **SIM PASS, 38 benches** (every S-Video coder,
raw, BT.656 and diag bench unchanged). ctest 142/142 (`test_pin_rawdec` now also runs one-lane coded
PAL / NTSC streams with transport losses through 1-8 threads, identical to pin_acap).

### 15.4 Builds (Quartus 11.0, dev names: load with `--dev-image`; the lead renames them after review)

| Image | Seed | LEs | worst setup (clock) / ifclk setup / worst hold (ifclk) | Lint (drive table of the base image) | sha256 |
|---|---|---|---|---|---|
| `araw_cvbs` (= araw + one lane) | 1 | 2,815 / 2,910 (97 %), 13 / 13 M4K | +3.085 (ifclk) / +3.085 / +0.822 ns (llc +7.511) | PASS, crc db1e1873 | 7f82defa... |
| `araw_pll_cvbs` (`LLC_PLL=1`) | 4 (1, 2, 3, 5 fail the classifier gate on pad 50) | 2,809 (97 %) | +2.508 (ifclk) / +2.508 / +0.822 (PLL1 clk +5.214) | PASS, crc c3b65c7a | d547f8ac... |
| `araw30_cvbs` (30 MHz) | 9 | 2,816 (97 %) | +7.511 (**llc**) / +10.558 / +0.822 | PASS, crc 65e7a4d3 | 59dbdab3... |

(Slack from `out/<image>.sta.txt`, quartus_sta worst case per clock. Review fix: the first version of this
table gave araw30_cvbs's worst setup, +7.511 ns on `llc`, as its ifclk slack; ifclk is +10.558 there.)

**Loading the dev images (review fix, 2026-12-19):** an unlisted image's IFCLK comes from its name or its
`.lint`'s `drive=` entry, 30 MHz if either says so (`pinnacle_fx2fw_dev_image_clock`: a name part ending
in `30`, so `araw30_cvbs` loads at 30 MHz), else its design's row (araw, design 4, now 48 MHz: before
this fix design 4 had no row and an unlisted araw image, `araw_cvbs` included, loaded at **30 MHz**).
`MarvinFpgaTool image-check IMAGE.rbf --dev-image` prints the IFCLK fw-fpga-load will use, no device needed.
`fpga/acap/build.sh` now builds the shipped names with `CODER_DECI=0` and the `_cvbs` names (`CVBS=1` or
`TAG=_cvbs`) with `CODER_DECI=1` (araw_pll_cvbs seed 4); `DRYRUN=1` prints the settings only.

`TAG` does not change the bitstream (araw_cvbs is byte-identical to the same HDL built as `araw`), so
shipping is a rename + `images-manifest.py`. **Seed for araw_pll after the switch: 4** (build.sh's
default 1 fails the lint with this HDL).

**Finding (round 13 data):** `stable-araw.u8` (composite, Deluxe -> 500) holds **no picture**: every
sample 56-83 (mean 59.6, no sync tip below 40 anywhere in the 120 s), while acap's BT.656 capture of the
same source had video lines. The araw composite ADC path on the 500 (0x11 = 0e, composite input) gave a
flat level: check the input / ADC selection for composite in bypass on the hardware before trusting
composite araw ratios; the 4.03x above is that flat signal, not bars.

**Checked on the 500 (2026-12-20, comb agent): not a register setting, not a board difference.** The
700 playing aplay bars (composite out) into the 500's composite input, the shipped araw image, the same
SAA7113 set-up (0x11 = 0e, gain fixed -3 dB, 02 = c0): PAL 10 s: raw level 16..159, sync tips in 304,203
of 312,970 records, 1f = 91 (locked, 50 Hz) start to end, the software decoder's bars within 1-2 codes of
BT.601 75 % (hue +0.4 degrees, saturation 0.990); NTSC (700 raster NTSC: aplay register 20 b2, which
round13-lib.sh did not set before) 1f = b1, raw level 19..157, bars hue -0.5 degrees, saturation 1.002.
So the round-13 flat capture was the player sending nothing (as the Fable review said, handoff-2026-12-18
section 7.4 row "araw composite flat (withdrawn)"); the 500's composite araw path is good. Samples and
decodes: build/hw-tests-comb-2026-12-20 (README.txt).

### 15.5 Left to do

Fable review; on hardware: register 3d = 22 (araw_cvbs), composite araw with a real picture (15.4's
flat input: no fault, checked 2026-12-20), coded vs uncoded the same source (re-encode check with anacheck), 0 BADCODE, ratio
~1.9x on tape; then rename to the shipped names, manifest, araw_pll seed 4 in build.sh.

## 16. Audio spikes: AC-link bit slips under VPO switching (2026-12-19; root cause and fix: 16.5, HDL rev 5)

**Finding (round 13, 500 + Deluxe composite):** the avsync capture (`build/hw-tests-round13-2026-12-19/r13/500-61702907/avsync.raw`,
30 s, Deluxe playing aplay 21 = 23: frame counter + flash, beep on R) holds 12 isolated full-scale samples
(single samples of 0x7fff / 0x7ffe / 0x7ffd / 0x7ffb / 0xbfff / 0x8001 / 0x8000, the neighbours at +-10). They
are in 10 AC-link frames (8 R only, 2 L and R in the same frame). Plus one record in the middle of the
stream with "codec not ready" and "invalid" set (record 457371, samples 1405046-48, no spike): that is
the "codec not ready 1, invalid 1" in the tool log. It is not a start-up record.

### 16.1 Where they come from (evidence)

Analysis tool: a stand-alone reassembler that sorts the dump's packets by sequence number, so every byte
keeps its packet and offset, and parses the records itself (not pin_acap / pin_fpkt). The source and the
per-sample / per-line extracts are in the session scratchpad; not in the repo.

- **(c) host parser / transport: excluded.** The values are in the record bytes as the FPGA sent them.
  All packets are CRC-good, with no sequence gaps, and the parse is independent of pin_acap. The spike
  records have normal headers: byte 5 = 0x03 (n = 3, no SOVF, NR or INV) and line flags 0. The samples sit
  at packet offsets 0-445, on both endpoints. pin_acap's output (`avsync.wav`) has the same 12 values at
  the same sample positions.
- **(d) the source (the Deluxe's DAC) and the codec's ADC: excluded.** Each spike is one sample with normal
  neighbours. Analog audio passes two oversampling filters (the Deluxe DAC's interpolator and the EMP202
  ADC's decimator), and neither can produce a one-sample impulse. The corruption is digital, between
  the ADC filter and our record.
- **The bit pattern is a one-bit-early read from some point in the frame to its end.** Value read =
  {the bit before the slot, the true value >> 1}. Small negative values (0xfffx) become 0x7fff-like (the
  bit before slot 3 / 4 is slot 2's / slot 3's LSB, mostly 0). Small positive values become 0x8000 / 0x8001
  when that bit is 1. 0xbfff is a two-bit slip: {L b1, L b0} = "10", then R >> 2 ~ -1..-4. Two cases
  rule out a single-bit error at the slot's MSB:
  - **L and R wrong in the same frame (sample 379517):** L 0x7fff (true ~ -1), R 0x7ffe (true ~ -4). Two
    independent bit errors in one frame at today's rate would be ~1e-10 per frame.
  - **The NR + INV frame:** a slip inside slot 0 reads `t_rdy` from the previous frame's last bit (0:
    "not ready") and `t_s3` from tag bit 13 (slot 2 valid, 0: L invalid, sent as 0; the record does
    have L = 0 at sample 1405047). `t_s4` comes from tag bit 12 (slot 3 valid, 1), so R stays valid.
    A single flipped bit cannot set both flags.

  **The next frame is always clean:** every event is one sample. So the link realigns at the next SYNC,
  and the slip lasts until the end of the frame only.
- **Not SYNC (the 4 mA SYNC drive).** If the codec took SYNC one bit late, every event would start in
  slot 0, with NR + INV. Only 1 of 11 does; the others start mid-frame (after bit 56 for the R-only ones).
- **Not a timing margin.** SDATA_IN is sampled on the falling edge, 40.7 ns after the codec launches it
  (EMP202 tco <= 15 ns; STA slack on bitclk +32.8 ns). A one-bit-early read needs an edge-count
  disagreement: the FPGA's `bc` counted one BIT_CLK edge more than the codec's serializer (a runt / false
  edge at FPGA pad 93), or the codec's serializer lost one internally. The dumps cannot tell these apart
  (16.3 H2 can).
- **Trigger: the SAA7113's VPO bus switching all 8 bits at once.** In avsync, the picture area of every
  spike line is mid-grey: Y 126-127 and C ~128, so VPO alternates 0x7f / 0x80 (and similar) at 27 MHz.
  - Measured: 7-8-bit toggles between consecutive VPO bytes, per line.
  - avsync: lines 150-310 have ~1150 of 1439 transitions toggling 7-8 bits. All 11 event lines are such
    lines (1171-1335 toggles; lines 142-296, F = 0 and 1).
  - Bars (stable-acap, sv700): 65-72 per line. Black (run1, run2-black): 0.

  | Dump | Content | Full toggles / line | Time | Events |
  |---|---|---|---|---|
  | avsync | grey field + flash, beep R | ~1150 (in 70 % of lines) | 30 s | **10 spike frames + 1 NR/INV frame** |
  | stable-acap | bars + tone | 72 | 120 s | 0 |
  | run2-black | black, silent | 0 | 120 s | 0 |
  | run1 | black, silent | 0 | 120 s | 1 (R 0x7fff at 78.5 s: the owner was re-cabling then; USB loss burst at ~80 s) |
  | A0-1..3 (wav, acap_diag) | bars + tone | (bars) | 30 min | 0 |
  | linux700/svideo-acap (700 source) | bars | 65 | 60 s | 0 |

  In the tone runs a slip would be visible as well (R = +-3000: a 1-bit slip gives +-1500 or +-31000).
  None was found (isolated |step| > 1200 on both sides).

  **No relation to:**
  - USB packet boundaries or the endpoint.
  - The beep (spikes 0.2-1.9 s after beep onsets, the beep every 2 s).
  - The field.
  - LLC at the FPGA (avsync: 0 LONG, 0 PROT, 0 CLK).

  Sample position k in its 3-sample record: 0 (5) or 1 (6), never 2. That is weak evidence (p ~ 1 %).

  **Where in the frame:** the slips cluster after bit 56 (R only: 8, L too: 2, slot 0: 1). If they were
  spread evenly over the frame, L would be involved more often than R alone. So they are most likely
  while the codec drives slot 3 (L) on SDATA_IN. That fits a false BIT_CLK edge caused by SDATA_IN edges
  on a ground that the VPO current spikes disturb, on the board around the EMP202 / FPGA (crosstalk-audit:
  BIT_CLK, SDATA_IN and XTL_IN = LLC leave one corner of the EMP202). This is an inference; H2 below
  tests it.

**Verdict:** (b)-side receive problem: a BIT_CLK edge-count slip on the AC-link, triggered by
board-level SSO from the SAA7113's VPO (the content is the aggressor, not our outputs). Not (c) and not (d).
Not (a) as an ADC fault, but "the codec's serializer lost an edge" is not yet excluded against "the
FPGA saw an extra edge". Rate with the worst-case content: ~0.4 visible events/s, ~2x that in actual
slips. Half of all slips are invisible in silence: when the shifted-in bit equals the true MSB, the value
just halves (true / 2). With loud content, every slip is a click (-6 dB, or a full-scale flip). Real
footage with large mid-grey areas (fades, overcast skies, grey walls) will hit it.

### 16.2 Proposed HDL fix (`ac97_cap.v`, `acap_vprod.v`; also aplay's AC-link)

1. **Detect FPGA-side edge slips against IFCLK (the real fix for the detection; ~30 LEs).** An AC-link
   frame is 256 BIT_CLK = 1000.0 IFCLK at 48 MHz (625 at 30 MHz). In `acap_vprod` (IFCLK), measure each
   `smp_tog` interval (10-bit counter) and compare it with the mean of the previous 8 intervals (sum >> 3,
   which absorbs ppm and VCR wander).
   - One extra `bc` count makes the frame 255 bits: -3.9 IFCLK (-2.4 at 30 MHz). A missing one: +3.9.
   - Flag a frame whose interval differs by >= 2 IFCLK at 48 MHz. 30 MHz needs a finer measure: count
     both IFCLK edges, or average 2 frames.
   - Measured quantisation is +-1, and BIT_CLK jitter is 0.75 ns, so a clean frame never reaches 2.
   - The interval that ends at frame k's hand-off (bit 95) covers bits 96..255 of frame k-1 and 0..95 of
     frame k, so a slip that corrupted sample k is always caught. A slip after bit 95 of frame k-1 only
     costs one good sample.
2. **Detect codec-side slips from the zero-stuffed bits.** The EMP202 stuffs unimplemented slots and bits
   with 0 (datasheet 8.2), so SDATA_IN tag bits 10..0 and slots 5-12 (bits 96..255) should be 0. After a
   1-bit slip, bit 96 is slot 4's LSB (noise: caught ~50 %). Check this in `ac97_cap`. To flag the same
   frame's sample, move the hand-off to bit 255 with a second holding stage. Verify first in the diag
   build that clean frames really are all-zero there.
3. **Conceal and flag in the FPGA.** For a flagged frame, `acap_vprod` writes the previous sample again
   (both channels; one sample at 48 kHz is inaudible) and sets **record byte 5 b7 = AC-link error**
   (today always 0, the spare bit of `hb` 4'd7). It also counts events in a new register (u8 saturating,
   cleared at stream start). A mid-stream NR / INV frame (a slot-0 slip) gets the same treatment: hold,
   not 0.
4. **Root cause, if H1 / H2 point at the FPGA pad:** take BIT_CLK out of the clock tree. Sample BIT_CLK
   and SDATA_IN on both IFCLK edges (96 MHz effective, no PLL: PLL1 is free in the direct-clock images,
   but BIT_CLK on CLK2 cannot reach it). Run the AC-link from IFCLK with a 2-sample glitch filter on
   BIT_CLK, which rejects runts < ~10-20 ns (real half periods are >= 36 ns, ~3.5 samples).
   - Take SDATA_IN a fixed 2-3 samples after the filtered rising edge: ~45-60 ns after the codec's launch
     (tco <= 15 ns), inside the 81 ns bit.
   - Change SYNC / SDATA_OUT on the filtered falling edge: the codec samples them at the next falling
     edge (setup ~60 ns, hold > 10 ns).
   - This is a rewrite of `ac97_cap` (shared by acap / araw / aplay / rawcap). Do it only once H2
     confirms extra edges at the FPGA. If the codec loses the edge, only 1-3 apply (plus whatever lowers
     the SSO; nothing on our side drives VPO in capture).
5. **Codec register writes:** an extra edge in slots 0-2 while a write is in flight could hand the codec
   a shifted address / data. Writes happen only before streaming, and `pin_acapout` reads back what it
   writes. Keep it that way.

aplay (playout) uses the same AC-link idea on the Deluxe / 700 / 500. A slip there corrupts DAC samples:
a click on the analog output. Treat aplay the same way after H1 / H2.

### 16.3 Checks to confirm

- **Sim (`fpga/sim`, ac97 codec model of `tb_acap`):** inject one 3 ns runt on BIT_CLK at the FPGA
  input (as diag_glitch does on LLC) at frame bits 10, 30, 60, 85, 150. Expected today:
  - bit 10: NR + INV, L = 0, R halved.
  - bit 30: L and R shifted.
  - bit 60: R only.
  - bits 85 / 150: no visible change.
  - Next frame clean in every case (if the codec model resyncs on SYNC as the EMP202 does).

  With 16.2 (1)/(3), all five are flagged, the held sample is written, the 85 / 150 ones cost at most one
  good sample, and 0 flags on clean benches with +-300 ppm and 0.75 ns jitter.
- **H1, hardware, no rebuild (500, Deluxe composite, `acap`):**
  1. 120 s with the Deluxe's aplay 21 = 33 (frame counter + flash on the grey field, audio silence). Count
     isolated full-scale samples in the wav (|x - x[n+-1]| > 16384); expect ~50.
  2. The same with SAA7113 0x11 = 04 (VPO off: OEYC = 0). LLC and the codec run on, acap sends SYNTH
     stubs with audio. Expect **0**: this proves VPO switching is the aggressor.
  3. The same with bars (21 = 31). Expect 0 (36 min so far: 0).
  4. Optional: the luma ramp (21 = 32), where only the Y ~ 0x7f / 0x80 columns toggle all bits. The
     events should fall at that point of the line (sample k vs line position).
  5. Also on the 700 (series 100 ohm on the AC-link) with the grey field.
- **H2, diag build:** the IFCLK frame-interval check of 16.2 (1) and the zero-bit check of 16.2 (2),
  counted into the `acap_diag` trailer or registers. Grey field, 120 s.
  - Interval steps at the spike frames: the FPGA counted an extra edge, so 16.2 (4) is the fix.
  - Only zero-bit violations, intervals clean: the codec slipped, and 16.2 (1)-(3) is all we can do.

### 16.4 Host treatment until the HDL flag exists

**Built 2026-12-19 (evening), counting only (owner: the root cause is fixed in the HDL; nothing is
concealed on the host):** `pin_acap` runs the detector below over every received sample (a gap empties
its 5-sample window; the output is not delayed or changed) and counts `audio_spikes[2]` (L, R) and
`audio_aclink_errors` (records with NR or INV after the first good record). Carried through
`pin_anacap_stats_t`, `pin_analog_stats_t` (`audio_spikes_l` / `_r`, `audio_aclink_errors`;
`pin_format_analog_stats` adds "audio damaged: N clicks ..."), the session log (a WARN line when they rise,
at most one per 10 s, and the stream's summary line), MarvinFpgaTool fw-acap-capture (an "Audio clicks"
line; RESULT CHECK when any), and anacheck (`audio_spikes`, `audio_spikes_l`, `audio_spikes_r`,
`aclink_errors`). round13-analog.sh `spikes` and `avsync` pass only with `audio_spikes <= AV_MAX_SPIKES` (0)
and `aclink_errors = 0`. Test: test_pin_acap `test_spikes` (the 16.1 patterns under a 1 kHz tone counted;
12 kHz full scale, sine, square, noise and gap edges not; start-up NR / INV not errors). The
"Conceal" item below is not done (owner).

Never pass these samples silently. A full-scale one-sample click in a capture is worse than a concealed
sample.

- **Detect.** In `pin_acap` (`audio_out`), flag a sample when |x[n] - (x[n-1] + x[n+1]) / 2| >= 16384 per
  channel, while |x[n-1] - x[n+1]|, |x[n-2] - x[n-1]| and |x[n+1] - x[n+2]| are all < 2048.
  - The n+-2 terms exclude a full-scale ~12 kHz tone sampled at its peak (0, A, 0, -A), the one natural
    pattern that looks similar.
  - The output is delayed by 2 samples.
- **Conceal and count.** Replace the sample with the neighbours' mean and count `audio_spikes` (per
  channel) in `pin_acap_stats_t`, carried through `pin_anacap` into the log and anacheck. Count
  mid-stream NR / INV records as AC-link errors too: they are the slot-0 form of the same slip.
- **Report it.** A capture with spikes is "audio damaged", not OK. round 13's `AV_MAX_SPIKES` 0 stays.
- **Limits.** This catches only the visible half (values that change sign / go full scale). Halved values
  in loud passages pass, so it is a stop-gap. Once 16.2 (3) is in, the host counts byte-5 b7 and drops
  the heuristic, or keeps it as a counter only.

### 16.5 The fix: the AC-link on IFCLK (HDL rev 5, 2026-12-19)

**Design (`fpga/common/ac97_fe.v`, `ac97_cap.v` SAMPLED = 1, every shipped acap / araw image).** BIT_CLK
(pad 93) never clocks a flip-flop any more. BIT_CLK and SDATA_IN (pad 59) are sampled as data on both
IFCLK edges (96 MHz at 48 MHz IFCLK, 60 MHz at 30 MHz) and the whole link runs on IFCLK with one `tick`
per BIT_CLK period:

- **Rise detector with blanking.** A rise is accepted at the first high sample at least B samples after
  the last accepted one (B = 7 at 96 MHz, 4 at 60 MHz: real rises are 7-8 / 4-5 samples apart, the high
  phase ends within 5 / 3), and only after a low sample since then (BIT_CLK stuck or floating high gives
  no tick, so register 30 b2 "BIT_CLK running" stays honest). A runt in the low phase or a dip in the high
  phase inside the blanking is ignored and counted (**register 3f**, u8 saturating, cleared at the stream
  start). A single event moves an acceptance by at most one sample (a runt in the last pre-edge sample:
  one early; a dip on the first high sample: one late) and never adds or loses a period. Not covered:
  runts in that last pre-edge sample in 4-5 consecutive periods (2-3 at 30 MHz) compound into an extra
  period.
- **SDATA_IN** is taken D samples after the accepted one (D = 4 / 2): 42-52 ns after the codec's rising
  edge at 48 MHz (33-63 ns with an event), less the pads' skew (pad 59's path is 1.6-4 ns longer).
- **SYNC / SDATA_OUT** change a fixed 3 (48 MHz) / 2 (30 MHz) IFCLK after the sample that saw the edge:
  a newer-slot (negedge) acceptance goes out through a negedge copy, the select switching at the negedge
  while both copies are equal (glitch-free). With the build's pad delays (`out/<image>.aclink_paths.txt`,
  written by `aclink_paths.tcl`: pad 93 -> sampler 1.1-2.6 ns, registers -> pads 3.0-9.9 ns, fast / slow
  model) that is 66.5-85.5 ns after the codec's rising edge at 48 MHz (~58-96 ns with an event), inside
  its window of 55-107.4 ns (hold 10 ns after its falling edge at <= 45 ns, setup 10 ns before the next
  one at >= 117.4). So the codec takes a change one BIT_CLK later than before: SDATA_IN bit 0 is the
  sample with `dpos = bc - 2` (was `bc - 1`).
- **30 MHz images (acap30, araw30; the app uses the 48 MHz ones):** nominal ~71-96 ns, inside; with an
  event 56-113 ns, so a late acceptance can miss the codec's setup when the high time is short, and an
  early one samples SDATA_IN ~14.6 ns after the edge (codec tco <= 15 ns). Both need a runt / dip in the
  one critical sample; documented limit.

**Diagnostics image `acap_acd` (`build.sh acd`, dev only, register 3d b6).** The old BIT_CLK-clocked
receiver (SAMPLED = 0) plus an `ac97_fe` beside it, and a 12-byte trailer per record (record byte 5 b6,
stripped by pin_acap): per sample k < 6, byte 2k = IFCLK between this sample's arrival and the previous
one's minus 1000, byte 2k+1 = {b7:4 extra edges the sampler ignored in that interval, b3:0 its accepted
rises - 256}. `fw-acap-capture --acd-out FILE` writes them, `scripts/hw/aclink-acd.py` reads them. An
extra edge at the FPGA pad shows as a short interval (-3.9 IFCLK) with 256 accepted rises and an extra
edge counted; a slip inside the codec would show a clean interval.

**Simulation (`fpga/sim/run_acap.sh aclink`, 28 benches, all pass).** tb_acap models the pads: runts at
the FPGA pin only (+runt_every, at frame bits 10 / 30 / 60 / 85 / 150, 3-12 ns), runts swept 1-18 ns
before a real edge (+runt_sweep), dips 0-20 ns after it (+dip_every), BIT_CLK high time 36 / 45 ns with
0.75-1.5 ns jitter, SYNC / SDATA_OUT pad delay 6-18 ns (+tco), the codec's SDATA_IN tco 0 / 15 ns
(+sdi_tco), BIT_CLK floating high during RESET# (+bclk_stop_hi), and checks the codec's 10 / 10 ns setup /
hold at every falling edge (gate writes excepted). Results:
- Shipped receiver, 48 and 30 MHz: every runt / dip / sweep / duty / tco bench bit-exact against the codec
  model's counter audio, 0 setup / hold violations, register 3f <= the events injected (8 ns runts: 152
  of 205 seen at 48 MHz, 102 at 30 MHz; 3 ns: 60). Codec RESET# gated / ungated / floating high: pass.
- `acap_acd`: the old receiver slips exactly as on the 500: a runt at bit B < 96 corrupts that frame's
  sample with an interval of -3.9 IFCLK per runt and the sampler's rises 256 - k; at bit 10 the tag's
  ready / valid bits are already in and L / R come halved (NR / INV records need a runt in bits 0-4); at
  bit 150 the next frame is short and both samples are exact. Clean: every interval within +-2.

**Builds (Quartus 11.0, lint PASS; LEs of 2,910):**

| Image | Seed | LEs (before) | Setup slack | crc |
|---|---|---|---|---|
| acap | 5 (1-4 fail on pad 50) | 2,404 (2,358) | +2.814 | 7442a6f1 |
| acap30 | 9 | 2,405 (2,359) | +5.820 | 478c8aaa |
| acap_pll | 5 | 2,396 (2,349) | +2.323 | 921bf7d7 |
| araw (composite coder, CODER_DECI = 1) | 1 (7 fails) | 2,854 (2,802 without both) | +2.361 | 95796d28 |
| araw30 (composite coder) | 3 (9, 1, 2 fail) | 2,862 (2,803) | +5.768 | 26b1d100 |
| araw_pll (composite coder) | 4 | 2,848 (2,796) | +2.167 | 4f0fcac2 |
| acap_acd (dev) | 1 | 2,500 | +3.256 | df4fac77 |

aplay keeps its own BIT_CLK-clocked AC-link (`aplay_audio.v`): the 700's playout measured 0 clicks
(VPO-off control, section 16), aplay is ~94 % full and its codec work runs in parallel; the same front end
fits there if a board ever shows slips in playout.

**Hardware (500 ...61702907 on Linux, composite from the 700 ...60200246 playing aplay; 2026-12-20;
`scripts/hw/round13-analog.sh aclink`, period test = a sample that differs by > 1000 from the samples one
tone period (48) before and after while those two agree: catches halved samples, not only clicks):**

| Image, source | s | Clicks (L / R) | Period-test odd samples (L / R) | Short frames (old receiver) | Extra edges seen by the IFCLK sampler | NR / INV |
|---|---|---|---|---|---|---|
| acap_acd, grey + tone, VPO on | 120 | 4 / 8 (10 frames) | 18 / 27 | **86** (85 x -3 / -4 IFCLK = one bit, 1 x -7) | **0** (rises = window, 0 glitches) | 0 / 0 |
| acap_acd, grey + tone, VPO off | 120 | 0 | - | 0 | 0 | 0 |
| acap_acd, bars + tone | 120 | 0 | 0 / 0 | 0 | 0 | 0 |
| **acap rev 5**, grey + tone, VPO on | 120 | **0** | **0 / 0** | - | register 3f = 0 | 0 / 0 |
| **acap rev 5**, grey + tone, VPO on | 300 | **0** | **0 / 0** | - | register 3f = 0 | 0 / 0 |
| acap rev 5, grey + tone, VPO off | 120 | 0 | 0 / 0 | - | 0 | 0 |
| acap rev 5, bars + tone | 120 | 0 | 0 / 0 | - | 0 | 0 |

All runs: RESULT OK, 0 silence fill, 0 jumps, every slot good (VPO off: black, as expected).

**araw and the composite coder switch (section 15, the same session; 700 playing bars + tone; each
capture's `--raw` dump replayed by `test_pin_acap --design 4` through `scripts/hw/raw-dump-packets.py`,
which re-encodes every coded record with the reference encoder and compares it with the FPGA's bytes):**

| Image (rev 5) | Input | s | Records (lost) | Coded | Ratio | Re-encoded bit-exact / mismatches | Audio |
|---|---|---|---|---|---|---|---|
| araw (CODER_DECI = 0 build) | S-Video | 40 | 1,252,611 (0) | 1,249,474 (2-D 1,210,426) | 3.673x | 1,249,474 / **0** | 0 fill, NR / INV 0 |
| araw_cvbs (= shipped araw now) | composite | 40 | 1,251,399 (0) | 1,248,263 | 1.497x | 1,248,263 / **0** | 0 fill, NR / INV 0 |
| araw_cvbs | composite | 20 | 625,694 (0) | 622,556 | 1.474x | 622,556 / **0** | 0 fill |
| araw_pll_cvbs (= araw_pll) | composite | 20 | 626,594 (0) | 623,458 | 1.486x | 623,458 / **0** | 0 fill |

(The rev 4 araw_cvbs, 40 s composite: 1,249,075 coded records, 1.470x, also 0 mismatches.) With the
check passed, `build.sh` builds the shipped araw images with the composite coder (araw seed 1, araw30 3,
araw_pll 4; the `CVBS=1` / `_cvbs` dev names are gone); the shipped bitstreams are byte-identical to the
tested `_cvbs` builds (same crc). fw-acap-capture's start line now says "coder MED (one lane,
composite), on at once" for composite. araw30 was not run on hardware (fallback image; same HDL).

**Root cause (H2).** Every click sits on a short frame of the old BIT_CLK-clocked receiver (10 of 10),
and a short frame is exactly one BIT_CLK (-3.9 IFCLK): the FPGA's frame counter took one clock edge
more than BIT_CLK has. In the same frames the IFCLK sampler on the same pad counted exactly the real
rises and **no extra transition at all** (0 of 86): the extra edge is shorter than the 10.4 ns sample
spacing, i.e. a sub-nanosecond double crossing at a BIT_CLK edge inside the FPGA's BIT_CLK clock path
(pad 93's input buffer and the clock net) while the VPO bus switches all 8 bits (ground bounce / input
threshold shift on a slow edge). The codec is not involved (its frame stays 256 bits; VPO off and bars:
0). A clocked design counts such a glitch; a sampled one cannot (a double crossing within one sample
period at an edge is one transition). Rev 5 removes it at the root: 0 slips in 420 s of the worst case
where the old receiver showed ~0.7 per second, and the sampler's glitch counter (register 3f) stayed 0,
so the blanking never even had to act.


## 17. USB packet loss in round 13 (2026-12-19, offline analysis of the dumps; dev firmware built, not run)

**Result: no packet was lost on the USB.** The "N lost in N runs" of every round-13 summary is a stop
artefact of the host tool. The real loss is the FPGA's VDROP stubs and dropped records. They have two
different causes:

- **Mac:** the host stops resubmitting reads for ~0.1-0.4 s at a wall-clock period of 30 s.
- **Linux:** a steady shortfall in service (64 KiB reads on that xHCI, a known case in `docs/reference/analog.md`).

The FX2 firmware changes since 0.4 (ZEROLENIN, I2C 400 kHz), the drive table and the FPGA's FIFO
interface are ruled out by the data. Tools: `build/agent-usbloss/rawloss.py DUMP.raw` (gaps, transfer
lengths, per-endpoint sequence steps, drop counts) and `dropctx.py DUMP.raw` (endpoint pattern around
each FPGA drop).

### 17.1 What the dumps show (11 `--raw` dumps, 39.7 M packets)

Dumps checked:

- 510, Mac: first510, spikes-grey / bars / vpooff, stable-acap (17:40 and 17:44).
- 500, Mac: stable-acap, run1, run2-black, avsync.
- 500 with the 700 as source: linux700/svideo-acap.

Findings:

- **Every transfer is 65,536 bytes.** There is no short transfer, no zero-length completion and no CRC
  error or bad header in any dump. Every packet is whole. The FX2 never ended a read early: no PKTEND
  ZLP or short packet, spurious or not. The FPGA never wrote into a full FIFO (that would lose a whole
  packet mid-stream, with no CRC error), and SLWR never double-clocked (that would give CRC errors).
- **Every missing sequence number is at the very end.** The gaps are runs of one packet, spaced exactly
  2 apart, all on one endpoint's side, all after the last complete transfer of the other endpoint.
  Example: spikes-grey, 25 "lost" = sequence numbers 5059431..5059479 (odd), all inside EP 0x82's last
  transfer (positions 102-126 of 128). EP 0x86's matching last transfer never completed: it is one
  transfer short (19764 / 19763).
- **The per-second status line says `lost 0` in every second of every log, Linux included.** The count
  appears only in the final summary, after `pin_fpkt_flush`.
- **Round 12's "0 gaps" 300 s run had the same artefact.** `12-acap-300s-1.txt`: "21 lost in 21 runs",
  8 broken records. Nothing changed there.

**Mechanism of the artefact.** At the stop, each endpoint has a partly filled 64 KiB read in flight.
The FPGA's streams are off, so it never fills. The loop cancels it, and `on_xfer`
(`src/core/pinnacle_fpkt.c`) delivers data only for `LIBUSB_TRANSFER_COMPLETED`. The partial data of a
cancelled read is thrown away. The flush then counts the other endpoint's packets past the cut as lost.
The "broken records" and "skipped bytes" of those summaries come from the same cut.

The image's packet counter agrees. spikes-grey: 5,059,529 packets sent. The highest received sequence
number + 1 is 5,059,481, so 48 packets went past it, plus the 25 "lost" = 73 = what the two cancelled
reads held.

**The real losses are VDROP and dropped records, and their pattern locates them.**

- With no event, the two endpoints are fed in perfect alternation: per-endpoint sequence steps are all 2.
  At each event in the dumps, one endpoint goes on alone for exactly one transfer (128 packets in a row,
  "step 1": EP 0x82 at seq 3291656-3291783 in the 510's 17:44 run), then the FPGA drops (dcnt 63 + 1),
  then the other endpoint takes the burst.
- So the controller kept polling until the host's queue was **empty**. One endpoint ran out one transfer
  before the other: the reads were simply not resubmitted. This is not a bus or controller stall (that
  would stop both endpoints at once), and not the FX2 (it serves whichever endpoint has a read).
- `longest time with no read queued: 0 / 0 ms` cannot see this. `note_queue` runs only in the completion
  callback, so while the event thread is held, the bookkeeping still shows reads queued that the
  hardware has already used up.

### 17.2 Mac: a 30 s wall-clock event

**Every Mac event falls on the same second of the wall clock.** All round-13 Mac VDROP / drop events
were converted to wall-clock time (stream start = log mtime - elapsed; ±1 s from the 1 s status lines).
23 of 24 events fall at **hh:mm:08.2-09.3 or hh:mm:38.2-39.3** (one outlier, 16:31:20):

- A0-1/2/3 (500, acap_diag, 10 min each): 16:12:38, 14:08, 16:38, 17:38, 19:08, 21:38, 22:38, 24:08,
  25:08, 26:38, 27:38, 29:09, 30:38, 32:38, 34:08, 35:08, 36:38, 37:38, 39:08.
- run1 (500): 15:48:38.
- 510: spikes-grey 17:24:38, spikes-bars 17:28:39, stable-acap 17:45:38.

Two boxes, two images and two hours, so it is not the device. Not every 30 s mark gives an event.

**Size of the pauses.** The queue covers 16 x 64 KiB per endpoint = 2 MiB = ~97 ms at 21.6 MB/s. The
drops past that (a record is ~64 us) put the pauses at ~0.25 s (510 17:44: 2309 records + 48 VDROP) to
~0.39 s (A0-1 at 16:16:38: 14,159 samples filled = 295 ms of records). For comparison, the engine's acap
policy (`pinnacle_mode.c`: 8 KiB x 250 ms) would not cover 0.39 s either.

**Why round 12 was clean.** `fw-acap-capture` writes the AVI, the WAV and the `--raw` dump
**synchronously inside the USB completion callback**:

- `on_data` → `pin_fpkt_feed` → `ac_on_record` → `pin_wav_write` / AVI / `fwrite(raw)`, on the thread
  that handles libusb events and resubmits.
- The round-13 runs wrote ~21 MB/s (A0: AVI + WAV) to ~43 MB/s (AVI + raw dump).
- The round-12 300 s run wrote no file (its log lists no .avi / .wav) and had 7 VDROP, 0 drops.

The app's path (`pin_asrc_anacap.c`) instead hands transfers through a ring to a run thread.

**Not yet decided:** whether the 30 s host event blocks our `write()` (a periodic flush of the dirty
pages: most likely, given the write load) or pauses libusb's completion delivery (an IOKit / CFRunLoop
thread, or another process touching the USB bus at :08 / :38). This decides whether the app is affected
too. A/B M1-M2 below separates the two.

### 17.3 Linux (500 on usb:1-10, own root hub with the 700)

The pattern is different: **VDROP in every second from the first** (~150-290 a second, 21,388 in
120 s), plus occasional dropped records (2,805). USB throughput is 21.1-21.3 MB/s against the 21.6
needed. The endpoints drift apart (grey-comp: EP 0x82 2,499,072 vs EP 0x86 2,490,240 packets): the
FPGA found the preferred endpoint full thousands of times. On the Mac they stay equal.

So the host serves the FX2 too slowly all the time. Two points:

- `docs/reference/analog.md` ("USB transfer size matters", "Power saving") measured exactly this on Linux
  xHCI / usbfs: 64 KiB reads lose data (a scatter-gather list per read), and on the i5-9500T, C-state
  exits cause 15-35 ms gaps. The app's Linux default for that reason is many 4-8 KiB reads.
  `fw-acap-capture` uses 16 x 64 KiB everywhere (`o->transfers = 16; o->transfer_kb = 64`) and does
  not use the per-mode table.
- The disk writes on the USB thread add to it (raw + AVI as on the Mac).

All four Linux runs had no input signal (SAA7113 1f = c0). Unlocked VPO carries the same data rate
(15,619 lines/s), so this does not explain the VDROP. No Linux dump was fetched, but its per-second
`lost 0` and summary counts match the stop artefact.

### 17.4 FX2 TRM check (why the firmware is not involved)

- **ZEROLENIN** (`fx2.txt` §15.6.4 bit 2; §9.2.5 PKTEND): it changes only what a PKTEND pulse on an
  empty buffer does (a ZLP is committed). fw 0.6 changed alt 3 from 0x48 to 0x4C, so only this bit
  changed (INFM1 and AUTOIN were set before).
- **acap never pulses PKTEND.** It builds `pkt_in` with `ZLP = 0`, so `pktend` is constant 0 at the
  pin stage; FIFOPINPOLAR 0x3F makes PKTEND active high in alt 3.
- **AUTOIN** with AUTOINLEN 512 commits exactly at 512 bytes, and the FPGA writes whole packets only.
- **A spurious PKTEND** (crosstalk on pad 130) would show as short or zero-length completions. There are
  none in 39.7 M packets and ~310,000 transfers.
- **Read size** (4 KiB / 16 KiB / 64 KiB) cannot end a read early here: with no ZLP and no short
  packet, a bulk read ends only when full or cancelled.
- **I2C at 400 kHz** and the 8051 do not take part in AUTOIN streaming. `fw-acap-capture` does no I2C
  while streaming by default (`--i2c-load 0`).
- **The drive table** (FD / strobes 24 mA fast): its failure modes are CRC errors, double SLWR, or a
  misread FLAGB (a whole packet written into a full FIFO, a mid-stream gap). None occur.

### 17.5 Dev firmware built (for a confirming A/B only)

**`build/agent-usbloss/fx2fw-0.7-nozerolenin.ihx`** (sha256 `86153a62b41855a4...`; `.bin` next to it):

- fw 0.7, marvin56 full (500 / 510 / 700 / 710).
- Alt 3: `EP2FIFOCFG = EP6FIFOCFG = 0x48` (INFM1 | AUTOIN, ZEROLENIN off: the fw 0.5 value).
- PROBE features 0x5F (bit 0x80 cleared): the host then limits DV reads to 512 B, which does not matter
  for acap.

The flat image differs from the shipped `fx2fw/build/marvin56-full/fx2fw.bin` in exactly 4 bytes (two
0x4C → 0x48, two feature bytes). It was built from a patched copy of `fx2fw/` in
`build/agent-usbloss/fx2fw-nozlp/`. The shipped source and arrays are untouched. Rebuild with:

```
cd build/agent-usbloss/fx2fw-nozlp
make BOARD=marvin56 VARIANT=full one EEPROM=ee700.bin EXTRACT=tools/fx2_desc_extract.py
```

The local copies avoid the space in the repo path, which breaks make's prerequisites.

Given 17.4, the expected result is **no change**. Its only use is to close the question.

### 17.6 The decisive hardware A/B

`T = MarvinFpgaTool -d ID`, image `fpga/acap/out/acap.rbf`, any locked source. Note `date +%T` at the
start and let each run cross several :08 / :38 marks.

**Mac (510, usb:0-1):**

| Run | Command | Expected if the pause is our disk writes | Expected if it is the OS's USB / completion path |
|---|---|---|---|
| M1 | `$T fw-acap-capture acap.rbf --input composite --secs 300` (no `--out`, no `--raw`: nothing written; as round 12) | 0 VDROP, 0 drops | events at :08 / :38 |
| M2 | M1 + `--out /tmp/x --raw /tmp/x.raw` (round 13's load) | events at :08 / :38 | events at :08 / :38 |
| M3 | M2 + `--transfers 256` (64 KiB x 256 = 16 MiB per endpoint, ~1.5 s) | 0 drops | 0 drops (a pause up to ~1.5 s is covered) |
| M4 (optional) | `$T fw-load --ihx build/agent-usbloss/fx2fw-0.7-nozerolenin.ihx --yes`, then M2 | as M2 | as M2 |

- **M1 clean, M2 not:** the cause is our synchronous writes. The fix is in the tool (17.7). The app's
  ring path should then be clean: check it with a 10 min app capture to a file.
- **M1 also shows :08 / :38 events:** the cause is outside our writes. Look for what runs at :08 / :38
  (e.g. `sudo fs_usage -w -f filesys` or `log show --start` around one mark, other processes polling
  USB). The app then needs a deeper queue than its 250 ms.

**Linux (500, usb:1-10):**

| Run | Command | Expected |
|---|---|---|
| L1 | `$T fw-acap-capture acap.rbf --test-pattern --secs 60` (generator, no signal needed, no files) | VDROP every second if the 64 KiB reads are the cause |
| L2 | L1 + `--transfer-kb 8 --transfers 256` (2 MiB per endpoint, ~190 ms) | 0 VDROP; endpoints balanced |
| L3 | L1 + `--transfer-kb 4 --transfers 256` | as L2 |
| L4 | L2 with one `yes > /dev/null` running (the C-state check of analog.md) | 0 if L2 still has a few |

Pass condition, beyond 0 VDROP / 0 dropped: `packets: EP 0x82` = `EP 0x86` in the summary, and
`rawloss.py` reports per-endpoint steps of 2 only.

### 17.7 Host fixes proposed (not made; `src/core/pinnacle_fpkt.c`, `src/cli/marvin_fpga.c`)

**Status 2026-12-19:** items 1-3 are made (offline, ctest only): app-integration.md section 11 (worker
ring in the read loop, cancelled reads delivered, `cut_at_stop`, held-thread stats, the queue table in
fw-acap-capture, and the vendor-era USB lessons ported). The lead's M1 / M2 on the 510 (M1 clean, M2
189 drops / 141 VDROP) put the Mac cause on our writes; the before / after A/B is in section 11.6.

1. **No more false losses at the stop.**
   - Deliver the data of a cancelled read: in `on_xfer`, also call `cb` for
     `LIBUSB_TRANSFER_CANCELLED` with `actual_length > 0` while not quitting. libusb fills
     `actual_length` for a cancelled transfer on Linux (usbfs); check the darwin backend.
   - Additionally or instead, `pin_fpkt_flush` reports gaps in the last ≤ 2 transfers of an endpoint
     as "cut at the stop", not "lost".
   - Until then, read loss from the per-second `lost` line, or with `rawloss.py`.
2. **See a held event thread.** Per endpoint, add the longest interval between completions and the
   longest time spent in `cb`, each with its wall-clock time, to `pinnacle_fpkt_loop_stats_t`, and print
   them in `run_stream`. Today's "longest time with no read queued" cannot see this case.
3. **`fw-acap-capture`: writes off the USB thread** (a ring and a writer thread, as
   `pin_asrc_anacap.c`), and the queue from `pinnacle_mode_usbq(PINNACLE_MODE_ACAP, ...)` per platform
   instead of the fixed 16 x 64 KiB (keep `--transfers` / `--transfer-kb` as overrides). Round-13 loss
   numbers taken with the tool say nothing about the app until then.
4. **If M1 shows the 30 s event:** raise the acap row's `queued_ms` (250 ms → ≥ 600 ms; ~13 MB per
   stream at 21.6 MB/s) and check araw at 28 MB/s likewise.
