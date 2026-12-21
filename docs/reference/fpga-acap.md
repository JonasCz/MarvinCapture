# acap and araw: the analog capture images

Two FPGA images from one source (`fpga/acap/acap.v`) capture the SAA7113's video and the EMP202's
line-in audio. Overview of all images, loading, manifest, drive table and lint:
[fpga-images.md](fpga-images.md). Packet format and common registers 00-1f:
[stream-format.md](stream-format.md). The line coder's bitstream: [codec.md](codec.md). The host side
(capture assembly, decoder, counters): [analog-engine.md](analog-engine.md).

| Image | Design id | What it carries | Built by |
|---|---|---|---|
| `acap` | 2 | BT.656 lines from the SAA7113's decoder + per-line audio + a BT.656 test generator | `fpga/acap/build.sh` |
| `araw` | 4 | raw SAA7113 ADC samples (ADC bypass) + per-line audio + the lossless line coder | `fpga/acap/build.sh raw` |

Both use the same record format (stream type 3, record type 1); each refuses the other's modes. Why two
images: raw mode moved out of acap (owner, 2026-12-18) to make room for the coder's MED predictor; the
split saves ~350 LEs in araw (no BT.656 parser, line numbering, window, synthetic lines) and the coder
(~900 LEs) in acap. IFCLK is 48 MHz (our FX2 firmware); the `30` images are 30 MHz fallbacks. HDL
revision (common register 03) is 6. The app's desktop default is acap; araw + the software decoder is
opt-in; phones use acap only (owner, 2026-12-20).

Files: `fpga/acap/` (`acap.v` top, `acap_llc.v` LLC side, `acap_gen656.v` test raster, `acap_vprod.v`
record producer, `acap_coder.v` line coder, `acap_diag.v` diagnostics); shared `fpga/common/`
(`afifo.v`, `ac97_cap.v` + `ac97_fe.v` AC-link, `rec_fifo.v` with `PATCH`, `pkt_in.v`); bench
`fpga/sim/tb_acap.v` + `gen_acap_stim.py` + `check_acap.py` (+ `check_acapdiag.py`, `check_aclink.py`),
run by `fpga/sim/run_acap.sh`; host `src/engine/pin_acap.{c,h}` (parser + decoder), `pin_acapout`
(capture outputs), `pin_acapdiag` (diagnostics), tests in `tests/engine/test_pin_acap*.c`.

## What it does

**One record per line period, carrying that line's audio.** Every line period of the video timeline
(EAV to EAV) becomes exactly one record: a short header, the line's video (optional) and the stereo
samples that arrived during that period. One stream, one FIFO, no audio stream: audio and video cannot
drift apart in the transport and the host never aligns two streams.

- **Why it works:** the EMP202 has no crystal; its clock is LLC (XTL-IN on the LLC net, 27 MHz strap;
  BIT_CLK = LLC x 512/1125 = 12.288 MHz; BIT_CLK stops with the SAA7113 in reset). So audio runs at
  exactly **281.25 LLC pairs per sample** (13.5 MHz / 48 kHz): a PAL line of 864 pairs carries 3.072
  samples on average (3 or 4, a pattern repeating every 125 lines), NTSC 858 pairs 3.0507 (every 375
  lines). Measured on hardware (below). The format does not depend on the ratio: a record carries
  whatever arrived during its line (0-7 samples).
- **BT.656 mode** (acap): lines inside the window (registers 25-29; default: active lines, V = 0) carry
  `line_len` video bytes (1440); long lines are truncated, short ones padded with 0x00 and flagged. Lines
  outside the window (VBI) are **stubs**: header + audio only.
- **Sync loss:** LLC keeps running (the SAA7113 free-runs), so if no EAV comes for `line_pairs` + 32
  pairs the FPGA makes a **synthetic line** (SYNTH, no video, ~21 bytes), repeated every `line_pairs` + 32
  pairs until an EAV comes; that line carries RESYNC. Every LLC pair belongs to exactly one record.
  (On hardware the SAA7113 keeps sending EAV/SAV with no input, so SYNTH needs LLC or EAV to stop.)
- **Overflow (host stall):** a line's video is admitted only if the FIFO has room for the whole line plus
  a **reserve** (`RESERVE`, 128 bytes) for stubs; otherwise the record goes out as a stub with VDROP. Only
  if even the stub does not fit is the record dropped (packet drop count; the next record's sample index
  shows the exact gap). Audio survives a stall as long as stubs fit (guaranteed ~6 lines, 0.4 ms;
  typically more). Why a reserve and not discarding queued video: discarding needs a linked structure in
  the FIFO; the reserve gives nearly the same result for one compare. Longer stalls are the host queue's
  job.
- **Raw mode** (araw; SAA7113 ADC bypass, VIPB = 1): a record every `raw_pairs` LLC pairs (register 2b,
  default 432 = half a PAL line), payload = the raw bytes of those pairs (both bytes, or one per pair
  decimated) plus that period's audio.
- **Test pattern** (acap): the internal BT.656 generator replaces VPO (register 20 b1 or common 04 b1).
- **Line coder** (araw, register 2a, off at reset): raw records coded losslessly ([The line coder in
  araw](#the-line-coder-in-araw)).

## Record format

Record header ([stream-format.md](stream-format.md): type 1, 12-bit length), then:

| Byte | Field |
|---|---|
| 0 | BT.656: b0 F, b1 V (from the line's EAV), b2 FSTART (F changed at this EAV: first line of a field, line number 0), b3 SYNTH (made by the timer; no video), b4 RESYNC (first real EAV after synthetic lines; after one synthetic line the numbering goes on, after two or more line numbers are 0x7ff until the next F change), b5 VDROP (video dropped: FIFO full), b6 PAYLOAD, b7 RAW = 0. Raw: b0 decimated, b1 2nd byte kept, b2 CODED (the payload is a lane set), b4:3 0, b5 VDROP, b6 PAYLOAD, b7 RAW = 1 |
| 1-2 | BT.656: b10:0 line in field (0x7ff = not known yet), b15:11 field counter bits 4:0. Raw: u16 record counter |
| 3-4 | u16 index of this record's first sample (samples since stream start, mod 2^16): gaps show exactly what was lost, up to 32767 samples (0.68 s); a longer gap is ambiguous |
| 5 | b2:0 n = number of samples, b3 SOVF (more than 7 arrived: the rest dropped, counted in the index), b4 codec not ready, b5 a sample had slot 3/4 invalid (0 sent), b6 a 12-byte diagnostics trailer follows the samples (`acap_diag`, `acap_acd` only), b7 0 |
| 6 | line flags. BT.656: b0 SHORT (padded), b1 LONG (truncated), b2 NOEAV (a second SAV or the timer ended the data), b3 PROT (protection-bit error in EAV or SAV), b4 FVCHG (SAV's F/V differ from the EAV's), b5 TIMEOUT (no word from the LLC side for 2^16 IFCLK), b6 LOST (bytes lost in the LLC-to-IFCLK FIFO, padded), b7 CLK (the LLC side restarted before this record, `_pll` images: a new time base, line numbers unknown until the next F change). SHORT / LONG only with a payload. Raw: b0 SHORT, b1 LONG (more than `raw_pairs` pairs before the period's end), b2 STRAY (a damaged word from the LLC-to-IFCLK FIFO; never seen), b3 SLIP (the slip guard skipped a byte in this period), b5-b7 as above (raw CLK: the record counter goes on, the pairs do not continue, the Y/C phase is new) |
| 7.. | payload if PAYLOAD: `line_len` bytes (BT.656), `raw_pairs` x 2 (raw) or x 1 (decimated); CODED: the lane set ([Coded record](#coded-record)) |
| then | n x (s16 left, s16 right): AC'97 slots 3/4, top 16 of 20 bits |

Payload length = record length - 7 - 4n (- 12 with a trailer). The 5-bit field counter is ambiguous
after 32 fields without a field start; the host re-locks on the next FSTART. Stubs carry F, V, FSTART and
the line number like video lines. Every record is written whole, its header and length last
(offset-addressed writes into the open record): the samples go straight to their place after the
fixed-size payload while the video still arrives, so no sample buffer is needed.

**Line numbering (BT.656):** a line starts at its EAV; `line in field` counts EAVs (and synthetic lines)
since the EAV at which F changed. Measured on the SAA7113 (PAL, 2026-12-18): fields alternate 312 / 313
lines; F = 0: lines 0-311, V = 1 on 24 lines, active 22-309 (288); F = 1: lines 0-312, V = 1 on 25,
active 23-310 (288). The generator uses the same numbering. NTSC: the generator's numbering (active from
16 / 17) is assumed for the SAA7113, not checked on a still.

**Raw records:** record k covers pairs k x `raw_pairs` .. (k + 1) x `raw_pairs` - 1 from the stream
start; the counter in bytes 1-2 gives the position. Which byte of a pair is Y is whatever the stream
started on ([Y/C order](#yc-order)). Why 432 pairs: a full 864-pair record (1735 bytes) does not leave the
4 KB FIFO room for the next one plus pkt_in's up-to-499-byte hold-back at 27 MB/s; 432 halves the record
and costs nothing. With the coder on, 864-pair records would fit too (not changed).

**No separate A/V alignment:** frame slots come from the sample index of each frame's first line. (Format
version 1 had an audio stream, field-start and raw-chunk records, line segments and time stamps; all
removed in version 2.)

## Registers

I2C 0xf0; common registers 00-1f as [stream-format.md](stream-format.md) (04 b1 =
test source switches the generator on in acap). Write image registers while streams are off (04 b0 = 0);
2a may change while streaming (taken at each record's start).

| Reg | R/W | Default | Meaning |
|---|---|---|---|
| 20 | RW | 00 | mode: b0 raw (araw: always raw; acap: never), b1 test pattern (acap), b2 generator NTSC, b3 raw decimate, b4 raw keep the 2nd byte of the pair, b5 video off (stubs only), **b6 AC-link gate** (0 = SYNC and SDATA_OUT held low at the pads: keep it 0 while the codec's RESET# (FX2 PD3) is pulsed, open it once BIT_CLK runs, 30 b2) |
| 21-22 | W | 1440 | `line_len`: video bytes per line (1..2047) |
| 23-24 | W | 864 | `line_pairs`: nominal line period in LLC pairs (858 NTSC); also MED's reference distance |
| 25-26 | W | 0 | window: first line in field |
| 27-28 | W | 2046 | window: last line in field |
| 29 | W | 00 | window: b0 V = 1 lines too (VBI), b1 skip F = 0, b2 skip F = 1 |
| 2a | W | 00 | line coder (araw): b1:0 level 0 off, 1 escape only (every block raw), 2 1-D (LEFT on Y), 3 2-D (MED on Y); b2 chroma set NTSC (else PAL); b3 Y is the 2nd byte of each pair. One lane: b2 / b3 ignored |
| 2b | W | 108 | `raw_pairs` / 4 (default 432 pairs) |
| 2c | W | | AC'97 register index (7 bits); keep 2c-2e unchanged until the command completes |
| 2d / 2e | W | | AC'97 data low / high |
| 2f | W | | AC'97 command: b0 write, b1 read (poll 30 b1) |
| 30 | R | | b0 codec ready, b1 AC'97 command busy, b2 BIT_CLK running, b3 LLC running (direct images: an LLC edge in the last 80 us; `_pll` images: PLL1 locked, filtered) |
| 31 / 32 | R | | AC'97 read result low / high |
| 33 | R | | b3:0 `AW_V` (record FIFO size 2^AW_V) |
| 34 | R | | highest fill of the LLC-to-IFCLK FIFO in the last stream, words (248 = full: data lost); cleared at stream start, kept after |
| 35 | R | | `_pll` images (0 in the direct ones): b3:0 PLL1 lock drops, b7:4 LLC-side restarts (15 = 15+), this stream |
| 36-3c, 80-ff | | | `acap_diag` only ([LONG-line diagnostics](#long-line-diagnostics)) |
| 3d | R | | build: b0 generator, b1 raw, b2 BT.656, b3 LLC through PLL1, b4 DIAG, b5 the coder codes one-lane (composite) records, b6 `acap_acd`. acap 05, araw 22, acap_pll 0d, araw_pll 2a, acap_diag 14 |
| 3e | R | | coder id: araw 1, acap 0 |
| 3f | R | | AC-link: BIT_CLK runts / dips rejected this stream (u8 saturating; cleared at stream start) |

21-2f read as 0. Drops are counted by common registers 10-13 and in the stream (VDROP, packet drop counts,
sample-index and line gaps). HDL revisions: 3 = AC-link gate, register 34, raw STRAY / LONG; 4 = LLC through
PLL1 (`_pll`), register 35, CLK flag, slip guard; 5 = AC-link on IFCLK, register 3f; 6 = soft reset (common
register 09).

## Design

### LLC clock: direct or PLL1

The shipped default (`acap`, `acap30`, `araw`, `araw30`) clocks the LLC domain straight from pin 17. The
build option `LLC_PLL=1` (`acap_pll`, `araw_pll`) clocks it from PLL1 with LLC (pin 17 = CLK1, a dedicated
PLL1 input) as the reference: x1, normal mode compensated to the VPO input registers, phase `LLC_PS` = 0
(VCO 810 MHz, 154 ps phase steps, per build only). Why both: the direct clock cannot lose lock on a VCR's
line-phase steps and its failure mode is cheaper (an isolated LONG line, used truncated); PLL1 filters a
single extra or missing edge, but a real disturbance makes it drop lock and restart the LLC side (a SHORT
line, a malformed record, a repeated frame). Direct is the default (round 12 evidence, below); PLL1 stays
for the VCR comparison.

PLL1 details: while not locked (LLC stopped: SAA7113 CE reset, no clock yet) the PLL output free-runs, so
`locked` is synchronised into IFCLK and filtered (`lk_ok`: set after ~85 us locked, cleared after 8 IFCLK
unlocked); the LLC side is held in reset while `lk_ok` is 0, the open record ends SHORT or by TIMEOUT, and
the next record gets CLK and is counted in register 35. An unlocked PLL gets `areset` for 256 IFCLK every
5.5 ms.

**VPO timing:** VPO valid from tPD 22 ns after an LLC edge to tOHD 4 ns after the next (datasheet),
constrained with +-1.5 ns for the board (47 ohm RN5 / RN6 on VPO, R53 on LLC with three loads): input
delay max 23.5 / min 2.5 at Tcy 35 ns (the SAA7113 minimum). Direct clock: setup slack +7.51 ns. PLL1:
setup +5.21 / hold +8.0 ns (window nearly centred, so phase 0). LLC-domain fmax 77.8 MHz (27 needed).

### Slip guard

In both araw builds (`acap_llc.v` `SLIP`; raw with both bytes, off when decimated; +38 LEs): a defence
against a remaining LLC glitch. Per lane of the pair a run counter of bytes below 0x30; the 24th in a row
is a sync tip (Y: chroma swings around 0x80 and never stays that low that long). The first tip fixes the Y
lane; a tip in the other lane on two lines in a row means the pairing slipped: the next first byte of a
pair is dropped, pairs are Y/C again, and the record gets SLIP (b3). After an extra LLC edge the time base
is then exact again; after a missing one it is one pair short. Up to ~2 lines (3-4 records) before the fix
stay one byte off unflagged. Which lane is Y stays the host's call (register 2a b3). On hardware it has had
nothing to do (SLIP 0 in every run but one).

### Data path

- **LLC domain** (`acap_llc.v`): VPO in IOE registers (or the generator); BT.656 parser (FF 00 00 XY,
  four-byte delay so code bytes never reach the data), line counter, field detection, line timer, or the
  raw sampler with fixed periods. Writes 18-bit words into the clock-crossing FIFO (`afifo.v`, 256 x 18 =
  1 M4K): data pairs, single bytes, BND (a period starts: F/V/flags + line number) and END (the ending
  period's flags). A full FIFO ends the line's data (LOST); data restarts once it is below a quarter.
- **IFCLK domain** (`acap_vprod.v`): one record always open, closed at each BND: admission (payload,
  stub or drop), video at offset 7.., samples at offset 7 + payload + 4k as they arrive (priority over
  video), padding, then the 9 header bytes and the commit with the real length. `rec_fifo` (`PATCH` = 1)
  takes a write offset per byte and the length at commit (`pkt_in.v` `avail_b` is 13 bits so a full 4 KB
  FIFO does not look empty); `pkt_in` with one stream. Record FIFO 4 KB (8 M4K).
- **AC-link** (`ac97_cap.v` + `ac97_fe.v`, on IFCLK since rev 5): AC-link frames, codec commands, one
  sample per frame handed to the producer ([AC-link audio on IFCLK](#ac-link-audio-on-ifclk)).
- **Pads:** drive only FD 144/1-7, 127 SLRD (0), 128 SLWR, 130 PKTEND (0: acap never pulses PKTEND,
  `pkt_in` ZLP = 0), 131/132 FIFOADR, 133 SLOE (0), 57 SDATA_OUT, 61 SYNC, 143 SDA (open drain); 142 SCL
  input only; PCI pads unused. Drive from the per-image table (`scripts/re/drive-table.txt`): 48 MHz
  images FD and FIFO strobes 24 mA fast, 30 MHz images 24 mA slow, AC-link 57 / 61 and SDA 4 mA slow
  ([fpga-images.md](fpga-images.md)). Lint: `--allow 1,2,3,4,5,6,7,144,127,128,130,131,132,133,57,61
  --od 143 --drive IMAGE`.

## Rates

PAL, on USB:

| Mode | Rate |
|---|---|
| BT.656, 576 video lines + 49 stubs | 576 x 25 x (9 + 1440 + 12.3) + 49 x 25 x 21 = 21.1 MB/s payload, **~21.6 MB/s** with packets (measured 21.5) |
| Raw, both bytes (S-Video), 432-pair records | 27.0 MB/s + 2 % = **~28.2 MB/s** (measured 28.1) |
| Raw, decimated (composite) | ~14 MB/s (measured 14.3) |
| araw coded, S-Video | ~9.2-9.7 MB/s (2.8-3.7x) |
| araw coded, composite | ~7.3 MB/s on real footage (1.86x), ~9 MB/s on colour bars (1.5x) |
| Video off (stubs) | 15,625 x 21 = 0.33 MB/s |

## The line coder in araw

`acap_coder.v`, araw only: a record filter between the producer and the record FIFO. With register 2a != 0
it codes every **raw record with a payload**: S-Video pairs as two lanes (Y, C), decimated composite as
one lane ([Composite coding](#composite-coding)); level 0 passes through. The bitstream is
[codec.md](codec.md) (lane-lines, interleaved blocks), bit-exact with `pin_codec`; the reference encoder
for whole records is `pin_acap_code_raw`, the host decoder `pin_acap` (`on_raw` gets the decoded bytes,
flags `PIN_ACAP_RAW_CODED` / `BADCODE`) and `pin_rawdec` (multi-threaded).

Layers in araw: adaptive Rice (exponential-decay mean, quotient cap 12 + 8-bit escape), per-block raw
escape (block 32; worst case raw + 1 bit per 32 samples + 4 bytes), **MED on Y** (level 3) or LEFT
(level 2), **LS4 on C** (PAL or NTSC set, 2a b2). Codec ids: Y 0 LEFT / 1 MED, C 4 LS4 PAL / 5 LS4 NTSC.

### Coded record

The same 7-byte header (byte 0 b2 CODED), then the lane set, then the samples:

| Offset | Field |
|---|---|
| 7 | b3:0 lane 0 predictor (0 LEFT, 1 MED), b7:4 lane 1 predictor (4 LS4 PAL, 5 LS4 NTSC, 15 = one lane) |
| 8 | b7:5 block code (1 = 32 samples), b4:0 codec flags (0) |
| 9-10 | u16 LE: b11:0 n = samples per lane (= raw_pairs), b12 SWAP (lane 0 is the 2nd byte of each pair), b15:13 lane-set version 3 |
| 11.. | one bitstream, the lanes' blocks interleaved (lane 0 block 0, lane 1 block 0, ...), byte-padded at the end |
| then | n x (s16 L, s16 R) as in every record |

Lane-set length = record length - 7 - 4n. MED's reference is the Y sample `line_pairs` pairs earlier
(record k: samples [kR - L, kR - L + n) of lane 0; a 1024 x 8 ring, 2 M4K), used only when those L samples
came from coded records without a gap, n <= L <= 1023, and not in the first records after every 64th (a
1-D restart: a host that lost a record recovers, and groups of records decode in parallel); otherwise lane
0 is LEFT (the header says which). The host keeps the last 64 records' lane-0 samples and needs
`pairs_per_line` = register 23-24. Integrity is the USB packet CRC's job.

### Y/C phase on the host

Which byte of a pair is Y depends on where the pair counter started ([Y/C order](#yc-order)), and the coder
must know it (2a b3): with Y and C on the wrong lanes colour bars code at 1.25x instead of 2.6x. It costs no
FPGA logic: the host starts with the coder off, `pin_acap` finds the phase from Y's sync tips over 4 lines
(8 records, ~0.25 ms; `pin_acap_raw_phase`), the host writes 2a = `pin_acap_coder_reg(3, ntsc, phase)` and
the coder starts at the next record (1-D until MED has its reference). No sync tips (no signal) = phase
unknown: code with b3 = 0 (still lossless, less compression) after 0.5 s and keep watching. `pin_acap`
delivers Y first whenever it knows the phase (`raw_y_first`, `PIN_ACAP_RAW_SWAPPED`), else the bytes as
they came (`PHASE_UNKNOWN`). The phase can change only at a CLK record (the LLC side moves whole pairs);
the host follows it then.

### Coder structure

IFCLK domain (48 MHz). Pass 1, one sample per clock: lane split (and the ring), prediction, residual /
zigzag / k / Rice-mean update, code fields and block cost into a 128 x 24 block buffer (1 M4K: 2 lanes x 2
halves x 32). Pass 2 per finished block (Y, C, Y, ...): flag bit, then each sample's Rice code (or raw
byte) as 1-3 fields of <= 8 bits into one byte packer, straight into the record. The raw decision needs the
whole block's cost (hence the buffer) but never feeds back into pass 1, so pass 1 stalls only when both
halves of a lane still belong to pass 2 (`hold` stops the producer). The samples go to a 32-byte stash (1
M4K) and are copied after the bitstream; the producer then writes the header with the coded length.
Producer hand-shake: `hold` keeps a finished record in S_PAD while the coder drains (a record may carry a
sample that came a few microseconds after its line ended; the index stays exact), `hhold` delays the
header while the samples are copied; records reserve 16 bytes more when the coder is on.

- **Why IFCLK, not LLC:** the coder sits on the producer's byte stream and the record FIFO's write port,
  both IFCLK; 48 MHz gives 1.8 cycles per input byte at 27 MB/s, and the end-of-record work (<= ~180
  cycles) fits between records. **The coder needs 48 MHz for S-Video's full rate:** at 30 MHz the CDC FIFO
  filled in simulation (178 of 182 records LOST). `araw30` is a fallback, not run on hardware.
- **Why one interleaved bitstream** and not one per lane: staging the second lane behind the first at the
  line's end (up to 450 cycles) overflowed the CDC FIFO with incompressible input (every record LOST);
  64-byte chunks with a map were built, bit-exact, but ~150 LEs over the device. The host decodes a record's
  lanes in one thread; parallelism is across records.

## Composite coding

Composite is captured decimated (20 b3: one byte per LLC pair, 13.5 MB/s, both bytes of a pair are the
same sample), so a record carries one lane of CVBS samples at 13.5 MS/s. araw codes it with the coder's
one-lane path (`CODER_DECI` = 1, +13 LEs; shipped since 2026-12-20): lane 0 is LEFT / MED with the ring
holding one line of composite (MED's reference is the sample `line_pairs` earlier), lane 1 is "none"
(15), 2a b2 / b3 are ignored. Register 3d b5 says the image does it; the host switches composite coding on
only then (`pin_acap_coder_lanes(svideo, r3d)`: 2 S-Video, 1 composite, 0 = leave composite uncoded), with
2a = `pin_acap_coder_reg(3, ntsc, -1)` (03 / 07) at the stream start: one lane has no phase.

**Why MED and no CVBS predictor:** the subcarrier (4.4336 MHz at 13.5 MS/s, 3.045 samples per cycle; PAL
phase -90 degrees per line) defeats every cheap predictor about equally. Measured offline (432-sample
records, exact coded size, bits per sample):

| Predictor | comp-locked (real) | comp-freerun (real) | VHS as composite | bad tape as composite |
|---|---|---|---|---|
| LEFT | 4.54 (1.76x) | 4.01 (1.99x) | 5.48 (1.46x) | 4.59 (1.74x) |
| **MED (shipped)** | **4.29 (1.86x)** | **3.75 (2.14x)** | 5.23 (1.53x) | 4.34 (1.84x) |
| med(x1, x3, x4) | 4.33 (1.85x) | 3.82 (2.10x) | 4.71 (1.70x) | 4.15 (1.93x) |
| cvbs-1d (7 taps, 4 classes) | 4.07 (1.97x) | 3.53 (2.26x) | 4.58 (1.75x) | 3.97 (2.02x) |
| cvbs-2d + KCLASS (14 taps) | 3.86 (2.07x) | 3.38 (2.37x) | 4.33 (1.85x) | 3.77 (2.12x) |
| LS4 S-Video chroma set | 8.04 (0.99x) | | 7.59 | 7.16 |

On real composite MED is within 1 % of the best cheap candidate; the LS sets gain 5-11 % at 250-1000 LEs
the device does not have. Four lines back (where the PAL subcarrier repeats) needs a 4-M4K ring and loses
on real content anyway. The lane-set header names the predictor per record (ids 12-14 free), so a later
image can add a composite predictor without a format change. 864-pair composite records (2b = 216) code
1.5 % better than 432 (the host keeps 432; NTSC would need 856 to keep MED on).

## Resources

Quartus 11.0, EP1C3T144C8 (2,910 LEs, 13 M4K). Current builds (HDL rev 6, `out/<image>.fit.rpt`):

| Image | LEs | M4K | Notes |
|---|---|---|---|
| `acap` | 2,408 (83 %) | 9 | direct LLC |
| `acap30` | 2,408 | 9 | 30 MHz |
| `acap_pll` | 2,399 | 9 | PLL1 (1 / 1 PLL) |
| `araw` | 2,866 (98 %) | 13 / 13 | direct LLC, slip guard, coder MED + LS4 PAL/NTSC + one lane |
| `araw30` | 2,868 | 13 | 30 MHz fallback |
| `araw_pll` | 2,856 | 13 | PLL1 |
| `acap_diag` / `acap_diag30` | 2,673 / 2,678 (92 %) | 11 | dev only, `--dev-image` |

The coder is ~905 LEs (727-766 without MED; MED + its ring control ~100; the NTSC chroma set ~40-60). araw
has no M4K left (block buffer 1, sample stash 1, MED ring 2, CDC 1, record FIFO 8) and almost no LEs. A
combined BT.656 + raw image with MED did not fit (3,037 LEs). Possible savings if ever needed: a
`regs_common` option without the EP6 counter and the latched copies (~150 LEs), a per-stream flush
threshold in `pkt_in` (its 500-byte hold-back sets the FIFO sizes). The fitter seed per image is in
`build.sh`; some seeds fail the lint's classifier gate on pad 50 (placement-sensitive).

## Build and simulation

- **Build:** `fpga/acap/build.sh [30|raw|raw30|diag|diag30|acd]`, `LLC_PLL=1` for the `_pll` images;
  `SEED=n`, `TAG=_x`, `PARAMS=` (e.g. `SLIP_GUARD=0`, `CODER_DECI=0`), `DRYRUN=1`. Quartus on the Linux
  host via `scripts/fpga-remote.sh`, then the lint ([fpga-images.md](fpga-images.md)). `out/<image>.aclink_paths.txt`
  holds the AC-link pad delays (`aclink_paths.tcl`).
- **Simulation:** `fpga/sim/run_acap.sh [quick] [only NAME] [coder|diag|aclink]` (iverilog). Stimulus from
  the local captures (`gen_acap_stim.py`); `check_acap.py` is an independent reference of the period
  cutting, payloads, flags and audio assignment; the fx2_model checks the FX2 timing rules and the PA3
  interlock. Coder benches decode the HDL's packets with the host parser and **re-encode every coded record
  with the reference encoder: it must equal the FPGA's bytes** (and the per-sample trace). LLC fault
  benches inject extra / missing LLC edges at the pin (`+llc_glitch`, `+llc_miss`, `+llc_stop`); AC-link
  benches inject runts / dips on BIT_CLK. Full run: SIM PASS (38 benches including diag; `aclink`
  28 more).
- Measured in simulation: a 3 ms host stall gave 31 VDROP stubs, then 13 dropped records (40 samples,
  exact gap); the CDC FIFO never holds more than 27-33 of 256 words with the coder on at 48 MHz (bars, VHS,
  worst-case noise, +-2100 ppm LLC with jitter).

Coder ratios in simulation (432-pair records, lane-set header included): S-Video colour bars MED 2.62x
(LEFT 2.58x), VHS 2.79x (LEFT 2.62x; 27 -> 9.7 MB/s), NTSC tape 3.10x, synthetic 2.38x, escape-only
0.991x (the bound), worst-case noise 1.16x with no LOST and no drop; composite comp-locked 1.879x (864-pair
1.902x, LEFT 1.725x).

## Host capture sequence

`MarvinFpgaTool fw-acap-capture` (`src/cli/marvin_fpga.c`, usage in
[fpga-tool.md](fpga-tool.md)) and the app's source `src/engine/pin_asrc_anacap.c` run the same
sequence (pure parts in `pin_acapout`):

1. The image (manifest identity, IFCLK 48 MHz with PRST# held, power-up when cold), alt 3, PA3 low,
   registers 00-03 (design 2 or 4), 3d / 3e; streams and coder off.
2. SAA7113: CE pulsed low (5 ms, then 60 ms), the vendor bring-up's writes
   (`pinnacle_analog_decoder_regs`; composite `02 = c0`, S-Video `c9`); araw then `11 |= 0a` (VIPB, ADC
   bypass) and `13 = 00`.
3. Image registers 20-2b (`pin_acapout_image_regs`: araw `20 = 01`, composite `09` = decimated; the AC-link
   gate 20 b6 closed).
4. The codec (`pin_acapout_codec_next`): if BIT_CLK already runs (30 b2), open the gate; a codec that
   answers (30 b0 within 1 s) is **not reset**. Otherwise RESET# (PD3) low 5 ms **with the gate closed**, the
   gate opens once BIT_CLK runs, then ready is awaited (failure: no audio; `fw-power cycle` recovers). Then
   the AC'97 set-up through 2c-2f (record source stereo mix, line-in 0 dB), read back. Why the gate:
   SYNC or SDATA_OUT high at RESET# release puts the codec in test mode (BIT_CLK never starts); ungated,
   39 of 40 resets failed so.
5. The stream (FIFORESET, 04 = 01), records into `pin_acap`; araw S-Video switches the coder on once the
   phase is known, composite at once.

**Loop-through** (the app only; units with the ADV717x: 700, 710, Deluxe): after step 4 the encoder is reset
(PD1 low 10 ms, then 50 ms) and set up as aplay sets it (`pin_aplayout_adv_regs`, then the TR0 toggle 88 /
08). It reads the decoder's BT.656 from the shared pixel bus on LLC (subordinate mode 0, timing from the EAV /
SAV codes), so the input appears on composite and S-video out while the source is open; a standard change
sets it up again. araw holds it in reset (the bus carries raw samples), so does close, and so does settings
`[Analog] loop_through=0`. No genlock pin is wired (board-schematic.md 3.10): the subcarrier is the
encoder's own. Not yet seen on hardware.

### araw front-end gain

araw captures at a **fixed -3 dB** (the SAA7113's minimum; `--gain DB` -3..6, `--gain agc` = the vendor
AGC): 0x03 GAFIX with 0x04 / 0x05 = 0 (`PIN_ACAPOUT_BYPASS_GAIN_DB10`). Why: with the AGC the S-Video sync
tips clipped at 0 in bypass (ycdec `tipclip` 0.999, it asked for -5 dB) and the gain ramped for ~1.9 s
after every start (CE pulse); the AGC's targets are for the decoder path, not the ADC codes in bypass. At
-3 dB line-locked sync tips sit at 14-17, peaks ~208. acap (BT.656) keeps the AGC.

### Output files

- acap: `BASE.avi` (OpenDML, YUY2 = the UYVY frames byte-swapped, one per slot, the audio interleaved before
  each frame as it arrived; `--yuv`: raw UYVY 720 x 576 / 480 frames) and `BASE.wav`.
- araw: **`BASE.u8`**, the raw sample format the software decoder (`decode/`) reads: one byte per sample
  in stream order, S-Video as Y C Y C ... with **Y first** (records before the phase was known are held, up
  to 16 MiB, and written Y first once it is; a never-known phase: the bytes as they came, said in
  `BASE.txt`), composite one byte per sample at 13.5 MS/s; a record lost in transport is filled with
  repeats of the last pair so the time base stays right. `BASE.wav` (48 kHz stereo s16, continuous: lost
  samples as silence). `BASE.txt`: key = value lines (input, standard, sample rate, layout, Y phase,
  counters, records, lost records, the coder register and ratio, the measured LLC pairs per audio sample).
- Summary and exit codes: [fpga-tool.md](fpga-tool.md). Composite LONG-only rows (an over-long line, its
  first 1440 bytes kept) are good rows (`pin_acap_config_t.long_ok`, `lines_truncated`); other flags still
  reject the frame.

## LLC glitch on the 500 and the drive fix

On the 500-USB the FPGA's LLC input saw extra (rarely missing) edges while the AC'97 codec ran: the VPO
register clocked twice on one SAA7113 byte. In araw the Y/C pairing slipped by one byte; in acap a line
reached 1440 bytes before its EAV (LONG). The 700 never showed it (0 in 20 segments); the SAA7113 itself
stayed locked and undisturbed.

- **Root cause (round 11, 2026-12-18): the FPGA's SDATA_OUT (pad 57) switching at 24 mA couples into LLC.**
  The level was set per codec reset (~20 % of gated resets gave a "bad state" that persisted: 28-150 lock
  drops/s with PLL1, up to ~400 LONG lines/s direct). SDATA_OUT held low: 0; SYNC held low with SDATA_OUT
  switching: still bad; the codec's registers identical in good and bad states. Inference: the codec's
  frame counter starts at an arbitrary BIT_CLK at RESET# release, so SDATA_OUT's few edges per frame sit at
  a reset-dependent phase against LLC; when one lands within a few ns of an LLC edge, the 24 mA edge puts a
  glitch on the FPGA's LLC input.
- **Fix: SDATA_OUT and SYNC at minimum current (4 mA)**, in every image (and aplay). 4 mA is ample for the
  AC-link (12.288 MHz into one CMOS input through the 100 ohm row; the 4 mA failures elsewhere were FD /
  FIFOADR at 48 MHz). Result: 0 of 120 gated resets bad; 81 more gated resets in round 12 with both clocks:
  no bad state.
- Round 12 (4 mA, moving real content, 2026-12-18): direct `acap` 40 x 10 s: 9 LONG lines in 400 s (used
  truncated), 300 s run 0 LONG; `acap_pll`: 2 of 41 runs with one lock drop + restart each. So direct is the
  default. **Round 13 with the per-image drive + slew table (2026-12-19): 0 LONG lines and 0 detections**
  in every `acap_diag` run (500 3 x 10 min Mac, 510 3 x 10 min, 500 Linux 2 runs); round 12 had ~80 per hour.
  The drive table looks like the fix for the residue.
- PLL1 vs the codec glitch (round 10, before the drive fix): the PLL did not ride over it; it lost lock
  ~70-110 times a second in a bad state, each loss a SHORT record, a CLK record and a new random Y/C phase.
  A VHS proxy (SAA7113 input switched away and back, 130 relocks) gave 0 PLL1 lock drops; real head-switch
  steps are untested.

## LONG-line diagnostics

`acap_diag` (`build.sh diag`, `diag30` at 30 MHz; dev only, `--dev-image`) is `acap` (direct LLC, no
generator) built with `DIAG=1`; the shipped images contain none of it. It tells a stray LLC edge at the FPGA
from a line the SAA7113 really made longer, and which of our outputs switched at that moment. Same pads,
drive and lint as acap; one more IFCLK register in front of FD / FD enable / SLWR / FIFOADR (all delayed
alike, the FX2 timing rules hold: pkt_in keeps 4 of 8 SETTLE cycles).

- **L / S:** LLC edges EAV to EAV (1728 PAL, 1716 NTSC) and to the SAV, as the LLC side counted them (an
  extra edge in the blanking makes L 1729 without a LONG flag).
- **Step detector against IFCLK** (the FX2's own crystal): a free 4-bit **true Gray counter** of LLC edges
  (one flip-flop changes per edge, so a runt advances it by 0 or 1, never more), synchronised into IFCLK
  and unwrapped (N). Block = B IFCLK = 9 LLC periods (B = 16 at 48 MHz, 10 at 30). D = A(k) - A(k-2) - 18 B
  (A = sum of N over a block): |D| <= 3 on a clean clock; one extra edge reaches +B, a missing one -B. A
  detection = |D| crossing the threshold (register 39, default 3B/4 = 12 / 8) from below, logged with its
  position and D. A frequency error e gives D = 18 B e (threshold at e ~ 4.2 %): a VCR head switch may
  reach it (such detections have dN = L and are not +-B shaped).
- **dN:** the detector's own edge count over the period, mod 32; dN = L in every clean period. dN != L: a
  runt clocked the data path and not the counter (FPGA side).
- **Windows:** SLWR cycles, FD bit edges, SDATA_OUT edges, I2C edges over the 32 IFCLK ending at the
  detection, against a control window at a pseudo-random position each period (not at the period's end:
  the packet writes are locked to the line end).
- **Trace:** a 512-entry ring (2 M4K) of N, FD edges, SLWR, FIFOADR1, SDATA_OUT, SCL, SDA, period start,
  detections and the injector, frozen half a ring after the first detection after an arm.
- **A/B controls without a rebuild:** the FD injector (register 3c: FD toggles in every idle cycle; the FX2
  takes FD only with SLWR, so data stays exact), video off (20 b5), the AC-link gate (20 b6), the codec held
  in reset (PD3), the host's I2C load and speed, `acap_diag30` for 30 MHz IFCLK.

### Trailer and registers

Record byte 5 b6 = 1: 12 trailer bytes after the samples (`pin_acap` strips it, `on_diag` ->
`pin_acapdiag`).

| Trailer byte | Field |
|---|---|
| 0-1 | b10:0 **L**, b14:11 LLC period counter (mod 16), b15 dN b0 |
| 2-3 | b10:0 **S** (0x7ff none), b14:11 IFCLK period counter (equal to the LLC one when aligned), b15 I2C edges in the period |
| 4 | b1:0 + detections (sat 3), b3:2 - detections, b4 FD injector on, b7:5 SDATA_OUT edges in the event window |
| 5-6 | b10:0 first detection's position (LLC edges since the period start; 0x7ff none), b11 sign (1 = missing edge), b12 an I2C edge in the event window, b15:13 I2C edges in the period |
| 7 / 8 | event window: b5:0 SLWR cycles, b7:6 dN b2:1 / FD bit edges (sat 255) |
| 9 | D at the first detection (s8; +-B = one whole edge) |
| 10 / 11 | control window: b5:0 SLWR cycles, b7:6 dN b4:3 / FD bit edges |

| Reg | R/W | Meaning |
|---|---|---|
| 36-37 / 38 | R | + / - detections while streaming (u16 / u8, saturating; cleared at stream start and by an arm) |
| 39 | RW | detection threshold |
| 3a | W / R | W: b0 arm the trace (clears 36-38), b1 trigger by hand, b3:2 trigger on - / + detections; R: b0 triggered, b1 frozen, b3:2 mask |
| 3b | W / R | W: trace page (0-15, 32 entries each); R: write address b7:0 |
| 3c | RW | b0 FD injector on, b2:1 pattern (0 all 8 bits every idle cycle, 1 every 2nd, 2 FD0 / pad 7, 3 FD7 / pad 144); R b7 write address b8 |
| 80-ff | R | the trace page: 4 bytes per entry |

Trace entry: b5:0 N mod 64, b9:6 FD bit edges, b10 SLWR, b11 FIFOADR1, b12 SDATA_OUT, b13 SCL, b14 SDA, b15
period-start toggle, b16 detection, b17 injector active.

### Reading the evidence

Host: `pin_acapdiag` (report, statistics, `pin_acapdiag_trace_analyse`); `fw-acap-capture` with the
diag image prints it; `test_pin_acap --diag packets.txt` runs it on a dump. **L + 1 with a + detection** =
a stray edge at the FPGA. **L +- 1 without a detection and dN = L** = most likely the SAA7113's own line (or
a sub-threshold step: lower register 39 and repeat). **dN != L** = a runt seen by only one of the two. A
cluster in the position histogram points at something line-locked. **SLWR busy in event windows >> in
controls** = FD-bus coupling; likewise SDATA_OUT and I2C. Result so far: 0 detections in round 13 (above).

## AC-link audio on IFCLK

**Symptom (500-USB, 2026-12-19):** isolated full-scale one-sample clicks (0x7fff, 0x8000, 0xbfff ...)
and, rarely, a mid-stream record with "codec not ready" + "invalid", on mid-grey video (~11 events in 30 s;
14 spike frames in 120 s on Linux). The 510 and the 700 showed 0. Not the transport (CRC-good packets, the
values are in the FPGA's record bytes), not the source or the codec's ADC (two oversampling filters cannot
make a one-sample impulse).

### The slip

- **Pattern:** a one-bit-early read from some point in the frame to its end: value = {the bit before the
  slot, true value >> 1} (0xbfff = a two-bit slip). L and R wrong in the same frame and NR + INV in one
  frame rule out a single flipped bit. The next frame is always clean (realigned at SYNC). Half of all slips
  are invisible in silence (the value just halves); loud content makes every slip a click.
- **Trigger: the SAA7113's VPO bus switching all 8 bits at once** (Y ~ 0x7f / 0x80 on mid-grey: ~1150 full
  toggles per line, against 65-72 on bars and 0 on black). VPO off (SAA7113 0x11 = 04): 0. Not related to
  USB packets, the field or LLC.
- **Root cause (H2, `acap_acd`, 2026-12-20):** every click sat on a frame the old BIT_CLK-clocked receiver
  counted one BIT_CLK short (86 short frames in 120 s, -3.9 IFCLK each), while an IFCLK sampler on the same
  pad counted exactly the real rises and no extra transition (0 of 86): the extra edge is shorter than the
  10.4 ns sample spacing, a sub-nanosecond double crossing at a BIT_CLK edge inside the FPGA's BIT_CLK clock
  path (pad 93's input buffer and clock net) while VPO switches (ground bounce / threshold shift on a slow
  edge). The codec is innocent (its frame stays 256 bits). A clocked design counts such a glitch; a sampled
  one cannot.

### The fix

HDL rev 5 (`fpga/common/ac97_fe.v`, `ac97_cap.v` `SAMPLED` = 1; every shipped acap / araw image): BIT_CLK
(pad 93) never clocks a flip-flop. BIT_CLK and SDATA_IN (pad 59) are sampled as data on both IFCLK edges
(96 MHz at 48 MHz IFCLK, 60 MHz at 30 MHz); the link runs on IFCLK with one `tick` per BIT_CLK period.

- **Rise detector with blanking:** a rise is accepted at the first high sample at least B samples after the
  last accepted one (B = 7 at 96 MHz, 4 at 60 MHz; real rises are 7-8 / 4-5 apart), and only after a low
  sample since then (BIT_CLK stuck high gives no tick, so 30 b2 stays honest). A runt or dip inside the
  blanking is ignored and counted (**register 3f**). A single event moves an acceptance by at most one
  sample and never adds or loses a period (4-5 consecutive runts in the last pre-edge sample could; 2-3 at
  30 MHz).
- **SDATA_IN** is taken D samples after the accepted one (D = 4 / 2): 42-52 ns after the codec's rising
  edge at 48 MHz.
- **SYNC / SDATA_OUT** change a fixed 3 (48 MHz) / 2 (30 MHz) IFCLK after the edge (a negedge copy for
  negedge acceptances, glitch-free select): with the build's pad delays (`out/<image>.aclink_paths.txt`) that
  is 66.5-85.5 ns after the codec's rising edge at 48 MHz, inside its window of 55-107.4 ns (hold 10 ns
  after its falling edge, setup 10 ns before the next). The codec takes a change one BIT_CLK later than
  before: SDATA_IN bit 0 is the sample with `dpos = bc - 2`. The `.sdc` treats BIT_CLK as a data input.
- **30 MHz images (`acap30`, `araw30`):** nominal ~71-96 ns; with an event 56-113 ns, so a late acceptance
  can miss the codec's setup and an early one samples SDATA_IN ~14.6 ns after the edge (codec tco <= 15
  ns). Documented limit, never seen; the app uses the 48 MHz images.
- Simulation: 28 aclink benches (runts 1-18 ns before an edge, dips, 36 / 45 ns high time with jitter, pad
  delays 6-18 ns, codec tco 0 / 15 ns, BIT_CLK floating high in reset; the codec's setup / hold checked at
  every falling edge): bit-exact at 48 and 30 MHz.
- **Hardware (500, worst case grey + tone, 2026-12-20): 0 clicks in 420 s** (old receiver ~0.7 per second),
  0 halved samples by a period test, 0 NR / INV, register 3f = 0 (the blanking never had to act).
- aplay keeps its own BIT_CLK-clocked AC-link (`aplay_audio.v`; the 700's playout measured clean, aplay has
  no room). Codec register writes happen only before streaming and are read back.

`acap_acd` (`build.sh acd`, dev only, 3d b6): the old receiver (`SAMPLED` = 0) with an `ac97_fe` beside
it and a 12-byte trailer per record: per sample k < 6, byte 2k = IFCLK between this sample and the previous
minus 1000, byte 2k+1 = {b7:4 extra edges the sampler ignored, b3:0 its accepted rises - 256}
(`fw-acap-capture --acd-out FILE`). An extra edge at the pad shows as -3.9 IFCLK with an extra edge counted;
a codec slip would show a clean interval.

### Host click counter

`pin_acap` counts damaged audio and never hides it (owner: the root cause is fixed in the HDL; nothing is
concealed on the host). Over every received sample (a gap empties its 5-sample window; output not delayed or
changed) a sample is a **click** when |x[n] - (x[n-1] + x[n+1]) / 2| >= 16384 while |x[n-1] - x[n+1]|,
|x[n-2] - x[n-1]| and |x[n+1] - x[n+2]| are all < 2048 (the n+-2 terms exclude a full-scale ~12 kHz tone
sampled at its peak). Counted as `audio_spikes[2]` (L, R); records with NR or INV after the first good
record count as `audio_aclink_errors` (the slot-0 form of the same slip). Carried through
`pin_anacap_stats_t`, `pin_analog_stats_t` ("audio damaged: N clicks ..."), the session log (a WARN line,
at most one per 10 s), `fw-acap-capture` (an "Audio clicks" line, RESULT CHECK) and anacheck
(`audio_spikes`, `aclink_errors`). It catches the visible half of slips only (sign change / full scale).
Test: `test_pin_acap` `test_spikes`.

## USB loss findings

Offline analysis of the round-13 `--raw` dumps (39.7 M packets, 2026-12-19); fixes made and confirmed on
hardware the same day.

- **No packet was ever lost on the USB.** Every transfer was 65,536 bytes; no short or zero-length
  completion, no CRC error or bad header; the FX2 never ended a read early (acap never pulses PKTEND), the
  FPGA never wrote into a full FIFO, SLWR never double-clocked. ZEROLENIN, I2C at 400 kHz and the drive
  table are not involved.
- **The "lost" count at the end was a stop artefact:** at the stop each endpoint had a partly filled read in
  flight; it was cancelled and its data thrown away, and the flush counted the other endpoint's packets
  past the cut as lost. Fixed: cancelled reads deliver their data (`pinnacle_fpkt.c`), the summary counts a
  cut at the stop apart from loss.
- **The real losses were VDROP stubs and dropped records:** the host's read queue ran **empty** (one
  endpoint ran on alone for exactly one transfer, then the FPGA dropped). Mac: pauses of ~0.25-0.4 s at a
  30 s wall-clock period, caused by **file writes on the USB thread** (`fw-acap-capture` wrote AVI / WAV /
  dump inside the completion callback; without files 0 drops, with files 189 drops / 141 VDROP in 300 s).
  Linux: VDROP every second with 64 KiB reads and deep C-states. Fixed: a ring + worker thread (as the app),
  the per-mode queue (8 KiB reads), `pin_thread_boost`; after: 0 drops / 0 VDROP / 0 fill on both, endpoints
  equal. Held-thread statistics (longest interval between completions, longest callback) now show a stalled
  event thread, which "longest time with no read queued" could not.
- Forced host stalls (old 16 x 64 KiB queue): 50 ms nothing lost; 150 ms acap lost 71 ms of audio; audio
  always resumed at the exact index (silence filled, 0 jumps) and frame slots stayed at 25/s.

## Hardware results

Measured facts that the code and these docs rely on (500-USB and 510 unless noted; sources the 700 /
Deluxe playing aplay patterns or real content). The LLC glitch rounds (6, 10-12) are in [LLC glitch on the 500 and
the drive fix](#llc-glitch-on-the-500-and-the-drive-fix), the AC-link clicks in [AC-link audio on
IFCLK](#ac-link-audio-on-ifclk), the USB rounds in [USB loss findings](#usb-loss-findings).

- **Streaming:** acap 21.5 MB/s, 0 lost / CRC / framing errors over minutes; araw S-Video coder off 28.1
  MB/s; composite decimated 14.3 MB/s. 300 s acap: 7,499 of 7,501 slots good, 0 SHORT / LONG / CLK.
- **Audio rate:** 3.0720 samples per line exactly (3072 per 1000 lines, no index gap over 195,183
  samples); araw 281.2495-281.2567 pairs per sample. Tone at 999.93-1000.08 Hz. Every acap run fills 1-2
  samples at the stream start.
- **No input:** the SAA7113 keeps sending EAV/SAV in free-run (black, Y 26): no SYNTH lines, field
  structure and audio unchanged.
- **AGC:** the SAA7113 AGC re-settles in every run (CE is pulsed): luma ramps up over ~1.9 s (acap keeps
  it; araw uses a fixed gain).
- **acap test pattern:** 50 frames byte-exact against the generator formula. Bars match the vendor capture
  of the same signal (line 150: 176/128/128, 160/45/142, ...).
- **Coder losslessness on hardware:** every coded record of recorded streams re-encoded bit-exact by
  `pin_acap_code_raw`: 94,437 (bars), 249,846 (real content), 1,249,474 (S-Video 40 s, rev 5) and
  1,248,263 / 622,556 / 623,458 (composite, araw and araw_pll): 0 mismatches. Ratios: S-Video bars
  3.37-3.67x, real content 2.95-3.03x (180 s, 5.6 M records, 0 flags); composite colour bars 1.47-1.50x.
  Without a phase (free-running SAA7113, b3 = 0): 1.66x, still bit-exact.
- **Composite araw on the 500 (2026-12-20):** PAL raw level 16..159, sync tips in 97 % of records, decoded
  bars within 1-2 codes of BT.601 75 % (hue +0.4 degrees, saturation 0.990); NTSC level 19..157, hue -0.5
  degrees. (A flat round-13 capture was the player sending nothing.)
- **Codec start:** BIT_CLK starts 0-2 ms after RESET# release; AC'97 registers on the 500: `26 = 000f,
  28 = 0601` (ID 00, XTL-OUT grounded, 27 MHz strap), `6c = 0002, 6e = 1000`.
- **IFCLK** measured 48.00-48.01 MHz (uptime register 14-17 against the host clock; the 32-bit counter wraps
  after 89.5 s at 48 MHz, the tool unwraps it with a read every 60 s).

## Raw SAA7113 samples

Hardware facts of the SAA7113 in ADC bypass, measured with the former MarvinRawCapture program on the
700-USB (2026-12-16) and with araw on the 500 (2026-12-18). The output format is [Output
files](#output-files).

### Sample format and clocks

- **Bypass:** register 0x11 b1 VIPB = 1 (araw also sets OEYC: `11 |= 0a`). The two 9-bit ADCs sample at
  LLC/2 = **13.5 MHz**, line-locked to the input: **864 samples per line at 625/50, 858 at 525/60**. VPO
  carries the 8 high bits (0x13 b7 ADLSB: the 8 low bits); the 9th bit is on RTS0/RTS1, not wired to the
  FPGA. No timing reference codes are generated. The analog front end still applies: clamp, anti-alias
  filter, AGC or fixed gain.
- **S-Video:** VPO alternates between the Y and C ADCs: Y C Y C ... at 27 MB/s.
- **Composite:** one ADC, but the bus still runs at LLC: **both bytes of each pair are the same sample**
  (identical in every pair of 1 M, 2026-12-16), so decimating to either byte gives the same 13.5 MB/s
  stream.
- Levels at -3 dB fixed gain, line-locked: sync tips 14-17, peaks ~208. Chroma never went below 0x30 in
  any line of the 700's captures (bars included), but saturated chroma does reach 0x1f (up to ~60 samples
  per line below 0x30 on the QR test disc and a bad tape).
- Because the sample clock is line-locked, a source with an unstable time base (a VCR) moves the clock,
  not the samples within a line. Without lock the clock runs free at its nominal rate. Measured against
  the host over 60 s: line-locked to a composite source -7 ppm; free-running LLC +47 ppm.

### Audio clock

The EMP202's sample clock is derived from LLC (XTL-IN, 27 MHz; datasheet 4.5, XTL-OUT to ground): exactly
**281.25 LLC pairs per audio frame** (13.5 MHz / 48 kHz), +-0.0000 ppm over 60 s, line-locked and
free-running, composite and S-Video (700, 2026-12-16; confirmed on acap and araw on the 500). So audio and
video cannot drift against each other, and line-locked audio follows the source's line rate (tape wow
included) just as the video does.

### Data rates

700-USB behind a hub, macOS, 30 MHz IFCLK: 8 bits both bytes 27.6 MB/s with no drops in 60 s; decimated
13.6 MB/s (7 / 6 bits: 24.1 / 20.6 MB/s, decimated 11.9 / 10.2). The FX2's 8-bit FIFO tops out at 30 MB/s
at 30 MHz IFCLK, so the full rate used ~92 % of it; araw at 48 MHz has headroom.

### Y/C order

Which byte of an S-Video pair is Y depends on where our pair counter started: random per stream. **The
SAA7113 never swaps.** VIPB mode gives no phase marker: the Y/C multiplex phase is the state of an internal
LLC2 divider set at power-on / CE reset, not by any register; the pin list has LLC (17) only, and RTS0 /
RTS1 / RTCO (which could carry HS / HREF on LLC2 steps) reach no FPGA pad
([../board-schematic.md](../board-schematic.md)). So the phase is found from the content
([Y/C phase on the host](#yc-phase-on-the-host)): Y is the lane with sync tips.

Within a stream the order is fixed as long as the FPGA's LLC clock is clean. The flips once seen on the 500
were **one-byte slips, not swaps**: lines stayed 1728.00 bytes, the hsync grid moved by +1.0 byte (6 of 7)
or -1.0, the slip lay anywhere in the line, and the extra byte repeated the one before it: the VPO register
clocked twice on one SAA7113 byte ([LLC glitch on the 500 and the drive fix](#llc-glitch-on-the-500-and-the-drive-fix)).
The 700's captures (523 s of S-Video, 30 MHz IFCLK) had 0 flips. A slip tracker must look for a lane
change of the sync-tip run (>= 24 samples below 0x30), not a count of low samples, because saturated chroma
also goes below 0x30; the FPGA's slip guard does that.

### Free-run and the clamp

The SAA7113's HPLL bit (0x08 b2) opens the horizontal PLL: LLC then runs at its nominal rate from the
24.576 MHz crystal and no longer follows the input (software must find the lines; the decoder reports no
lock, status `c0` / `d0` / `48`). The clamp pulse (HCL) comes from that same open PLL, so it lands anywhere
in the line and the DC level wanders from line to line: on an NTSC tape at -3 dB, 5.75 % of Y samples sat
at 0 (none line-locked at the same gain). No fixed gain avoids it; HLNRS (0x03 b6) gives a flat level (~136)
instead of video. **Not solved:** the SAA7113 has no clamp input and the FPGA cannot time the clamp. Ideas,
none tried: line-locked capture with the time base left to software (the shipped approach: the software
decoder has its own TBC); a gentler PLL (HTC, 0x08 b4:3) instead of an open one; the host closing HPLL over
I2C at the right moments; a separate clamp before the SAA7113. Leaving out the horizontal blanking is not
done on purpose: without timing codes the FPGA would have to find syncs itself, and a poor input would lose
whole lines.

## Open on hardware

- VCR comparison: `acap` vs `acap_pll`, `araw` vs `araw_pll` on a tape with head-switch steps, pause / play
  and search (LONG / SHORT lines, CLK records, register 35, SLIP); `acap_diag` on the VCR to separate the
  SAA7113's own irregular lines from ours.
- SYNTH / RESYNC on a real LLC or EAV stop (SAA7113 reset, VCR stop / unplug): simulated only; TIMEOUT on
  LLC stop likewise.
- NTSC BT.656 line numbering of the SAA7113 (acap) on a still.
- `araw30` and the 30 MHz AC-link timing limit: never run on hardware.
