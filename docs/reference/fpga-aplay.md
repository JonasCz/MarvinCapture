# The aplay image: analog playout

Our FPGA image for analog out: design id **3** (`PIN_FPKT_DESIGN_APLAY`), HDL revision 3 (register 03).
It runs on the units that have the ADV7179 video encoder at I2C 0x54: **700-USB, 710-USB and MovieBox
Deluxe**. The 500 and 510 have no encoder; the app refuses aplay on them. The app uses it through
`MarvinPlayoutAnalog` and the `pin_playout_*` API ([../cli.md](../cli.md#analog-playout-marvinplayoutanalog)).
Other images, loading and the manifest: [fpga-images.md](fpga-images.md). Common registers 00-1f and
the packet format: [stream-format.md](stream-format.md). The host side (pin_anaplay, the A/V checker):
[analog-engine.md](analog-engine.md#playout-feed). Encoder data sheet summary: [adv717x.md](adv717x.md).
Board nets: [../board-schematic.md](../board-schematic.md).

## Overview

- Generates the **whole BT.656 raster** (PAL 625 / NTSC 525 lines, register 20 b2) on **LLC**, the
  SAA7113's 27 MHz clock (the SAA7113 keeps clocking with its VPO tri-stated, 0x11 = 0x04), and
  drives it on the shared VPO / P0-P7 bus (pads 52, 50, 48, 47, 49, 51, 53, 55 = P0..P7) into the
  ADV7179 in subordinate Mode 0 (timing from EAV/SAV, TR0 = 0x08). S-Video and composite are live at
  once.
- Plays **host lines** that come over bulk OUT (alt 2: EP 0x02 + EP 0x06) as records tagged with their
  **timeline position**: late lines are dropped, early lines wait, an empty queue repeats the last
  line; every case is counted.
- Plays **host audio** over the AC-link (slots 3/4, 48 kHz): every line record carries that line's
  samples (3 or 4). A line that does not play sends silence for its share, so audio cannot shift
  against video (A/V sync by construction).
- **Lossless video line coding** (always on): the host codes each line, the image decodes it.
- **Built-in test sources**, no host stream needed: 75 % colour bars, a luma ramp, a frame counter with
  a white flash every N frames, a 1 kHz tone and a beep on the flash frames.
- **Status**: a 48-byte block (counters, timeline position, errors) read over I2C.

Files: `fpga/aplay/` (`aplay.v` top level / IFCLK side, `aplay_video.v` LLC side, `aplay_audio.v`
BIT_CLK side, `aplay_dec.v` line decoder, `aplay_afifo.v`, `build.sh`, README),
`fpga/common/fx2_out_rd.v` (FX2 OUT FIFO reader), `fpga/common/fx2_bus_arb.v` (FD bus sharing, status-IN
variant only), benches `fpga/sim/tb_aplay*.v` + `run_aplay.sh`; host `src/engine/pin_aplay.{c,h}` (record
writer, status decoding, interlocks), `pin_aplay_vcode.{c,h}` (line coder), `pin_anaplay.{c,h}`,
`pin_aplayout.{c,h}` (the device set-up and the playout thread); tests `test_pin_aplay`,
`test_pin_aplay_vcode`, `test_pin_anaplay`.

Clock domains: IFCLK (OUT reader, record parser, registers, status), LLC (raster, player, pixel bus),
BIT_CLK (AC-link). They meet through 2-FF synchronisers, the dual-clock slot RAM and a gray-pointer
audio FIFO; multi-bit settings change only while stopped.

## Safety and driven pads

| Pad | Signal | Driven | Notes |
|---|---|---|---|
| 1-7, 144 | FD[7:0] | **never in `aplay.rbf`** (FD is an input port; the lint proves it). Only in the status-IN variant `aplay_si`, inside IN windows | OUT reads only |
| 127 | SLRD | pulses while reading | launched from a PLL copy of IFCLK ([SLRD timing](#slrd-timing-at-48-mhz)) |
| 128 | SLWR | held 0 (only `aplay_si` pulses it) | |
| 130 | PKTEND | held 0 | |
| 131, 132 | FIFOADR0/1 | yes | |
| 133 | SLOE | high while the OUT reader owns the bus | never high while the FPGA drives FD (arbiter: 2 dead cycles each way, simulated) |
| 57 | AC SDATA_OUT | ANDed with reg 20 b4 (IFCLK domain): 0 when the link is off, even with BIT_CLK stopped | **clear reg 20 b4 before any codec reset (FX2 PD3)**: SDATA_OUT high at RESET# release puts the codec into ATE test mode |
| 61 | AC SYNC | ANDed with reg 20 b4 | |
| 143 | SDA | open drain | |
| **47-53, 55** | **ADV7179 P0-P7 = SAA7113 VPO** | **only while reg 20 b1 (PIXOE) = 1; powers up 0** | the pad enable is an LLC-domain register AND the IFCLK-domain bit, so clearing b1 releases the bus even with LLC stopped |

The pixel bus is shared with the SAA7113's VPO output: two drivers on one net is contention (the 47 ohm
series packs RN5/RN6 limit the current; do not rely on them). So the host must tri-state the SAA7113
first (0x11 = 0x04, read back: bit 3 OEYC clear) and keep LLC running. Reg 20 b0 (RUN), b1 (PIXOE) and
b4 (AC-link) are cleared by the power-on reset, the soft reset and whenever FX2 PA3 goes high
(SET_CONFIGURATION / alt 0: the common interlock line); not by reg 04 b0 (the patterns run with streams
off). The host enforces the order in code ([host side](#host-side-and-interlocks)).

Inputs: 16 IFCLK, 17 LLC, 93 BIT_CLK, 59 SDATA_IN, 139-141 FLAGA-C, 134 PA3, 142 SCL (input only).
Pads 124 (FLAGD) and 126 (INTA#) are unused; all other pads are tri-stated inputs. The PLL is used internally only
(no PLL output pad).

Lint (`build.sh` runs `scripts/re/lint_rbf.py`): `aplay` `--allow 127,128,130,131,132,133,57,61,47-53,55
--od 143 --tristate 47-53,55 --drive aplay`; `aplay_si` adds FD (1-7, 144) to allow and tristate.
**Drive** (`scripts/re/drive-table.txt`): `aplay` FIFO strobes 24 mA fast; VPO, AC-link 57/61 and SDA
4 mA slow; `aplay30` strobes 24 mA slow. Why 4 mA on VPO and the AC-link: at 24 mA SDATA_OUT couples onto
LLC (seen on the 500 with acap), and the VPO lines run next to LLC at the SAA7113 and the ADV7179
([fpga-images.md](fpga-images.md) has the drive table and its reasons).

## OUT stream transport

- Alt 2 of our FX2 firmware: **EP 0x02 and EP 0x06, bulk OUT, 512 bytes, quad-buffered, AUTOOUT**
  (4 KB of FX2 buffer). Flags as the image expects by default (register 22 changes them): FLAGC = empty
  flag of the FIFOADR-selected FIFO, active high; SLRD and SLOE active high; PA3 low while streaming;
  **IFCLK 48 MHz** (`aplay30`: 30 MHz).
- The host sends **only whole 512-byte packets**: the FPGA counts bytes to find packet boundaries.
- **Chunk alternation:** the byte stream is cut into chunks of C packets (C = reg 23 + 1, default 32 =
  16 KB); chunk 0 goes to EP 0x02, chunk 1 to EP 0x06, and so on. The FPGA reads C packets from each in
  turn, so the order is restored. The host queues transfers of exactly C x 512 bytes, alternately, starting
  on 0x02 after each stream reset. Reg 22 b0 = EP2 only (debugging).
- The FPGA reads only when it has room, so the FX2 NAKs and the host's transfers wait: bulk OUT never
  loses data. The real buffer is the host's transfer queue (FPGA: 3 lines; FX2: 4 KB, ~2.8 lines).
- The same transport is used by the dvout image ([fpga-dv.md](fpga-dv.md)).

## Records

`fpga/common/rec_out.v` framing:

```
byte 0     0xA5 (magic)
byte 1     flags (reserved, send 0)
byte 2     seq8: 0 for the first record after a stream reset, then +1 per record (wraps)
bytes 3-4  u16 LE: b11:0 payload length (0..4095), b15:12 tag
payload
```

A wrong magic or seq8 sets a **sticky framing error** (status flags b1, code in b3:2: 1 magic,
2 sequence); from then on every byte is read and discarded (the host's transfers keep completing) until
the stream is reset (reg 04 b0 off/on, or reg 25 b0). Records span packets freely.

| Tag | Record | Payload |
|---|---|---|
| 0 | pad | ignored. Fills a chunk to its end: with r bytes left, length r - 5 (r >= 5) or r - 5 + 512 (r < 5) |
| 1 | **line** (one per timeline line) | u32 LE **TL**; u8 **n** = stereo samples carried (the FPGA plays the first 8); u8 flags (b1:0 video coding: 0 raw, 1 coded 1-D, 2 coded 2-D, 3 black; b7:2 0); n x (s16 LE left, s16 LE right); then the video bytes Cb0 Y0 Cr0 Y1 ... (1440 for a full line; only on content lines). Fewer video bytes: rest of the line black; more: discarded. Raw bytes 0x00 / 0xFF are clipped to 0x01 / 0xFE. Length < 6: ignored |
| 2-15 | reserved | read and discarded |

## Video timeline

- **TL** counts raster lines from the run start: **TL 0 = line 1 of the first frame that starts after
  RUN (reg 20 b0) is set**. TL(frame f, line n) = f x LPF + (n - 1), LPF = 625 / 525. Tags are compared
  **modulo 2^24** (the host sends the low 24 bits correctly).
- Raster and F/V bits follow BT.656 (SAA7113 data sheet tables 6/7, "ITU 656"): PAL F = 0 on lines
  1-312, V = 1 on 1-22, 311-335, 624-625; NTSC F = 1 on 1-3 and 266-525, V = 1 on 1-19, 264-282. A
  line is PAL 1728 LLC (EAV, 280 blanking, SAV, 1440 active), NTSC 1716 (268 blanking). F = 0 is the
  top field (measured).
- **Content window** (lines that take host video; registers 2c-33, 0 = default): PAL 23-310 and 336-623
  (2 x 288), NTSC 23-262 and 285-524 (2 x 240, the DV / SMPTE 314M lines). Other V = 0 lines are black.
- The host sends **one line record for every timeline line**, blanking lines included (those carry
  audio only).
- Queued lines with tag < TL are **late** and dropped at any time (one per LLC clock, so a backlog never
  blocks the lines behind it). At the start of every line while playing: a queued line with **tag = TL**
  is played (its samples go to the AC-link FIFO; on a content line its video goes on screen). Else a
  queued line means **early** (it waits) and none means **underrun**; both repeat the last video line on
  a content line (black if none yet) and insert silence for the line's audio share. played + underrun +
  early = TL.
- The queue is **3 line slots** (1440 video bytes + 32 sample bytes each): one holds the line on screen,
  two wait. The writer takes any free slot and the player picks by tag (a ring deadlocked when late drops
  emptied the queue onto the slot on screen; found in simulation).
- **Records before RUN = 1 are discarded**: set RUN first, then send.
- Register 21 b2:0 replaces the output by a test pattern; the player keeps consuming and counting lines.

## Audio per line

- The codec runs from LLC, so the AC'97 frame rate is locked to the raster: one sample = 562.5 LLC, a
  line = 3.072 (PAL) / 3.0507 (NTSC) samples. **Line TL carries samples A(TL) .. A(TL+1) - 1 with
  A(TL) = floor(TL x 2HT / 1125)** (2HT = 3456 PAL, 3432 NTSC): 3 or 4 per line, a pattern repeating
  every 125 / 375 lines (`pin_aplay_sample_index()`, `pin_aplay_line_samples()`). n is in the record, so
  the format would allow trimming; measured, no trimming is needed (1 kHz tone at exactly 1000.00 Hz, no
  A/V drift in 61 min: [analog-engine.md](analog-engine.md#av-drift)).
- The LLC side copies the samples of each **played** line into a 128-sample FIFO to the AC-link; for a
  line that does not play it inserts the line's nominal count of silent samples ("silence fill").
- The AC-link side starts when the timeline plays and 6 samples are queued (~2 lines, 0.13 ms of
  latency), then takes one per AC'97 frame. An empty FIFO gives a silent frame ("audio empty", should
  stay 0). The codec must run at a fixed 48 kHz (AC'97 0x2A VRA = 0); reg 20 b5 honours SLOTREQ instead
  (not tested on hardware).
- The test tone and the beep go out on slots 3 and 4 (L and R) directly from the BIT_CLK side, without
  the FIFO: the beep starts in the AC'97 frame after the flash frame's line 1.

## Video line coding

Lossless, always on (owner decision 2026-12-19). The host codes the video bytes of every full line;
`aplay_dec.v` decodes them on the IFCLK side, between the record parser and the slot RAM, so the LLC side,
slots, timeline and underrun behaviour do not change. **The C model `src/engine/pin_aplay_vcode.c` is
normative** (encoder `pin_aplay_venc_*`, decoder model `pin_aplay_vdec_*`); the HDL matches it bit for
bit (simulated).

**Format.** Flags b1:0 = 1 coded 1-D, 2 coded 2-D (3: the line is black). A coded line = 180 blocks of
8 output bytes (Cb Y Cr Y Cb Y Cr Y). Each block: a 6-bit header (b2:0 width code of its 4 chroma bytes,
b5:3 of its 4 luma bytes; code 0..6 = that many bits, 7 = 8 bits), then the 8 residuals in order, each
two's complement in its lane's width (width 0: residual 0, no bits). Bits LSB first, the line padded to a
byte. Byte i = clip((p + e) mod 256), clip 00 -> 01, FF -> FE. Predictor p:
- 1-D: the previous byte of the same lane (luma 2 back, Cb/Cr 4 back);
- 2-D: MED(left, up, up-left) (LOCO-I), "up" = the **reference line**: the video bytes of the previous
  line record that carried video, as the image wrote them.

History before byte 0: 128 16 128 16. The decoder stops after 1440 bytes or when the record ends inside a
header or residual (rest of the line black).

**Host.** `pin_aplay_venc_line` codes a 1440-byte line as 1-D and, once a full line has been sent since
the last stream reset, as 2-D, and sends the smaller; if both are >= 1440 bytes the line goes raw. So a
line is **never bigger than raw**. Short lines and lines without video go raw. The writer
(`pin_aplay_add_line`, `pin_aplay_config_t.vcode`, default 1) codes on the caller's thread (the playout
thread in the app, never a USB thread). `pin_aplay_reset` and a raw record (`pin_aplay_add_raw`) make
the coder forget the reference. The image decodes every record it parses (late and early ones too), so
its reference stays in sync.

**Why this scheme** (measured on 3 DV clips from tape): adaptive Rice with MED would give 2.45-3.02x,
block-width packing with MED best-of 2.19-2.71x at a fraction of the logic (a Rice decoder needs 2-3x the
LEs). **Ratios** (video bytes raw / sent): real clips 2.2-2.7x (a 40 s DV clip on hardware: 3.19x), colour
bars 8.9x, ramp 9.0x, noise 1.00x (raw).

**Cost.** Decoder 299 LEs and 3 M4K (the reference line). One step per IFCLK (a header or one residual),
3-stage pipeline. A line takes at most 1620 steps plus its header and audio bytes: 35 us at 48 MHz,
55 us at 30 MHz, against 64 us per line. A coded line costs ~1650 IFCLK (raw ~1470), so the catch-up
rate after a host backlog is ~1.8x real time at 48 MHz, ~1.16x at 30 MHz.

## Registers

I2C 0xf0; 00-1f common ([stream-format.md](stream-format.md)), including the soft reset (register 09).

| Reg | R/W | Meaning (power-up value) |
|---|---|---|
| 20 | RW | control (0x00): b0 RUN (start the timeline at the next frame; 0 = stop, queued lines and audio flushed), b1 PIXOE (drive the pixel bus), b2 NTSC, b3 STATIN (status IN, `aplay_si` only), b4 AC-link on (0 = SYNC / SDATA_OUT held low), b5 honour SLOTREQ. PA3 high clears b0, b1, b4 |
| 21 | RW | sources (0x00): b2:0 video: 0 host lines, 1 75 % bars, 2 luma ramp (Y 16..235 over 720 pixels, Cb = Cr = 128), 3 frame counter + flash, 4-7 black. b5:4 audio: 0 host, 1 1 kHz tone (-12 dBFS square), 2 beep (1 kHz) during flash frames, 3 silence |
| 22 | RW | FX2 OUT (0x00): b0 EP2 only, b2:1 empty flag (0 FLAGC, 1 FLAGA, 2 FLAGB), b3 empty flag active low |
| 23 | RW | chunk length in packets minus 1 (31) |
| 24 | RW | status IN (0x03): b1:0 FIFOADR of the IN endpoint |
| 25 | W | commands (self-clearing): b0 reset the OUT parser (clears the framing error; next seq8 = 0; queues flushed), b1 latch the status block, b2 start the AC'97 command in 26-28 |
| 26 | RW | AC'97 command: b6:0 codec register, b7 1 = read |
| 27, 28 | RW | AC'97 write data, low / high byte |
| 29 | R | b0 AC'97 command busy, b1 codec ready (SDATA_IN slot 0 b15), b2 status latch busy, b3 SLRD PLL locked (1 also in `aplay30`). While the PLL is unlocked the OUT reader is held in reset |
| 2a, 2b | R | AC'97 read data, low / high |
| 2c-2f | RW | content window field 1: first, last frame line (u16 LE, 0 = default) |
| 30-33 | RW | content window field 2: first, last (0 = default) |
| 34 | RW | flash period in frames for source 3 / beep (50) |
| 40-6f | R | status block, as latched by reg 25 b1 |

Multi-bit settings (20 b2, 21, 22, 23, 2c-34) take effect cleanly only while RUN = 0 / streams off.

## Status block

48 bytes at 0x40 (after a latch, reg 25 b1). All u32/u16 LE.

| Off | Field |
|---|---|
| 0 | version (1) |
| 1 | flags: b0 playing, b1 framing error, b3:2 error code, b4 NTSC, b5 codec ready, b6 PIXOE, b7 field (F of the current line) |
| 2 | next expected seq8 |
| 3 | b1:0 lines queued (0..3), b4 a line is on screen |
| 4-7 | TL now (24 bits) |
| 8-11 | S = AC'97 frames taken since the start (24 bits) |
| 12-15 | lines played |
| 16-19 | lines not played: underrun |
| 20-23 | lines not played: a queued line early |
| 24-27 | line records dropped late |
| 28-31 | audio empty (silent AC'97 frames while playing; should stay 0) |
| 32-35 | silence fill (silent samples for lines that did not play) |
| 36-39 | records parsed |
| 40-43 | OUT packets read from the FX2 |
| 44-45 | audio FIFO fill (samples, at the latch) |
| 46-47 | 0 |

**The counters are 16 bits** (bytes 2-3 of each u32 are 0; they wrap): the host polls (pin_anaplay at
least once per ~1 s of lines; the app every 200 ms) and extends them to 64 bits. TL and S are latched a
few microseconds apart (LLC and BIT_CLK domains); bytes 1-3 and 36-45 (IFCLK) are live.

### Status IN path

With the vendor descriptors kept, alt 2 has **no bulk IN endpoint** (01, 81, 02, 06), so status goes
over **I2C polling** (~1.3 ms per 48-byte read at 400 kHz): what the app uses. The FPGA side of a status
IN stream (record type 1 on stream type 0, once per field; reg 20 b3, `fx2_bus_arb`) exists in the HDL as
`aplay_si`, but it **does not fit** the EP1C3 (292 of 291 LABs) and is not built; it would also need a
firmware layout with an IN FIFO (re-enumeration).

## Host side and interlocks

`src/engine/pin_aplay.{c,h}` builds the OUT byte stream (one line record per TL with its samples and
video, seq8, pads to the chunk end, chunk alternation), the timeline and sample helpers (`pin_aplay_tl`,
`pin_aplay_content_tl`, `pin_aplay_sample_index`, `pin_aplay_line_samples`), status decoding and the
**interlocks** (`pin_aplay_guard_fpga_write`, `pin_aplay_guard_saa_write`,
`pin_aplay_guard_codec_reset`, `pin_aplay_pixoe_allowed`):

- refuse reg 20 b1 = 1 unless SAA7113 0x11 reads back with bit 3 (OEYC) clear;
- refuse SAA7113 0x11 bit 3 = 1 while reg 20 b1 reads back set;
- refuse a codec reset while reg 20 b4 (AC-link) is set.

Both `pin_aplayout.c` (the app) and `MarvinFpgaTool` (`wr 20`, `i2c-wr 4a 11`, `reset f2`) read the
registers back right before the write and call these. `test_pin_aplay` round-trips the writer through a
C model of the FPGA parser and covers the checks.

## Device set-up sequence

What `pin_aplayout.c` `device_setup` does (the order matters):

1. Alt 2, PA3 low (FX2 line FPGA_BLK). Check the running image is design 3.
2. Streams off (reg 04 = 0), reg 20 = 0 (RUN, PIXOE, AC-link off).
3. SAA7113 out of reset (FX2 line 0, SAA_CE: low 5 ms, high, 60 ms) and set up for the standard with
   fixed field rate, but **0x11 = 0x04** (VPO off); write 0x11 = 0x04 again and read it back: bit 3 must
   be 0, else the playout is refused. LLC keeps running (it is the raster clock; if LLC stops the
   timeline stops).
4. ADV7179: reset (FX2 line 1 = PD1, ENC_RST: low 10 ms, high, 50 ms), then the [encoder
   registers](#encoder-set-up).
5. Codec out of reset (FX2 line 3 = PD3) **while the AC-link is off** (interlock), 50 ms.
6. OUT parser: reg 22 = 0 (both endpoints), reg 23 = 31 (16 KB chunks), reg 25 = 01 (parser reset),
   reg 21 = 0 (host video and audio).
7. Reg 20 = RUN + PIXOE + AC-link (+ NTSC) = 0x13 / 0x17 (through the interlock).
8. [AC'97 set-up](#ac97-codec-set-up) through registers 26-28.
9. Encoder timing reset: TR0 = 0x88, then 0x08 (TR07 toggle).
10. Streams on; line records follow.

Stop: the last chunk padded, the queue drained, reg 20 = 0 (outputs dark), streams off.

For a bench test with the internal sources only: the same steps with reg 21 = 01 (bars; 02 ramp,
03 counter + flash; audio in b5:4, e.g. 0x11 bars + tone, 0x23 counter + flash + beep) and no stream.
Turn-off check: reg 20 = 0, latch, status byte 1 b6 (PIXOE) must read 0 **before** anything turns
SAA7113 VPO on again.

## Encoder set-up

The ADV7179 (I2C 0x54) settings our code writes by default (`pin_aplayout_adv_regs`), the same in substance
as the vendor driver's; `MarvinPlayoutAnalog`'s Video options change them (`pin_aplayout_adv_regs_for`, below):

| Reg | PAL | NTSC | Meaning |
|---|---|---|---|
| 0x00 MR0 | 0x05 | 0x00 | standard (bits 1:0: 0 NTSC, 1 PAL) + that standard's low-pass luma filter |
| 0x01 MR1 | 0x10 | 0x10 | all three DACs on, interlaced, colour bars off (MR14 must be 1) |
| 0x02 MR2 | 0x00 | 0x00 | genlock off (free-running subcarrier), colour and burst on |
| 0x03 MR3 | 0x08 | 0x08 | DAC A = Y, B = CVBS, C = C: **S-Video and composite at once** |
| 0x04 MR4 | 0x00 | 0x10 | composite / Y-C group; NTSC 7.5 IRE pedestal |
| 0x07 TR0 | 0x08 | 0x08 | subordinate Mode 0 (EAV/SAV in the pixel stream), BLANK input disabled |
| 0x08 TR1 | 0x00 | 0x00 | |
| 0x09-0x0c FSC0-3 | cb 8a 09 2a | 1e 7c f0 21 | subcarrier (FSC0 = LSB at 0x09) |

- The four FSC bytes must go in order from 0x09 (the data sheet asks for one auto-increment burst; we write
  them singly, in order, and that works).
- **TR0 = 0x08, not 0x00**: with TR03 = 0 the BLANK pin is an input, and the board does not drive it;
  0x08 disables it. The vendor also ends at 0x08.
- **TR07 toggle** (0x88 then 0x08) after the set-up and once the FPGA's raster runs: the data sheet asks for
  it after reset and after a timing-mode change. The vendor never toggles it; with our image it is
  harmless and part of every tested set-up.
- The vendor's NTSC FSC low byte is 0x16 (the chip's reset value); the data sheet's NTSC value is 0x1E,
  which we use.
- Other standards (`--std`; the image's raster is 625 lines for PAL / PAL-N, 525 for the others): PAL-N MR0
  bits 1:0 = 1, FSC 46 94 f6 21 (no pedestal: MR44 is invalid in PAL mode); NTSC-J = NTSC without
  pedestal; PAL-60 MR0 = 0x04 (525-line timing, lp-pal, the PAL subcarrier); NTSC-4.43 FSC c6 8a 09 2a. PAL-M
  (a3 ef e6 21) is refused: the ADV7179 cannot do it (ADV7174 only). Not tried on hardware except PAL and
  NTSC.
- The other options are bits of these registers: `--output` composite / svideo powers DACs A + C / B down
  (MR1), `--pedestal` MR44 (525 lines only), `--luma-filter` / `--chroma-filter` MR0 4:2 / 7:5,
  `--luma-delay` TR0 5:4 (the TR07 toggle keeps them), `--narrow-line` / `--mono` / `--no-burst` /
  `--low-power` MR23-26, `--black-zero` MR37, `--active-video-filter` MR45, `--sch-phase` 0x0d, `--wss`
  (625) / `--cgms` (525, CRC by the chip, both fields) 0x16-0x18. Not tried on hardware.
- Not used: the encoder's colour bars (MR1 bit 7; `--bars` uses the image's own, register 21 = 1),
  closed captions, sleep, RGB / YPbPr (the boards wire only S-Video and composite). The ADV7179 has **no
  Macrovision**.
- The encoder's output pipeline is 48 clocks + 7 ns (data sheet); the ADV puts 0H 24 LLC after the input
  EAV.

The pixel bus is launched on the falling LLC edge against the ADV7179's 3.5 ns setup / 4 ns hold (about
half a period of margin); it works on the 700 and the Deluxe.

On the 700 DAC A (Y) and C (C) go to the S-Video jack (ST18), DAC B (CVBS) to composite (ST4)
([../board-schematic.md](../board-schematic.md)). The Deluxe uses the same registers; its DAC-to-jack
wiring is not traced, but its composite output works.

## AC'97 codec set-up

Through registers 26-28 (write: 26 = codec register, 27/28 = data, 25 b2 = go, poll 29 b0), with the
AC-link on (reg 20 b4) and the codec out of reset (29 b1 = ready):

| Codec reg | Value | Why |
|---|---|---|
| 0x2A | 0x0000 | VRA off: fixed 48 kHz (the image sends one sample per AC'97 frame) |
| 0x18 | 0x0808 | PCM out unmuted, 0 dB (the codec's reset value 0x8808 is muted; the vendor driver also leaves it muted at init) |
| 0x02 | 0x0000 | master out unmuted, 0 dB (`--volume`: 1.5 dB attenuation steps in both bytes; `--mute-audio`: 0x8000) |

A codec that does not answer only costs the sound (logged). Measured on the 700: after a power cycle the
codec registers are at their reset values (02/04/06 = 8000, 18 = 8808, 26 = 000f, 28 = 0601, 2c/32 =
bb80), L/R symmetric; 0x7c/0x7e (vendor ID) read ffff through this path; PC-beep 0x0a takes no writes, so
the codec cannot make a test signal itself. The Deluxe's codec is a STAC9751, the 700's an EMP202.

## Build, timing and resources

`fpga/aplay/build.sh` (Quartus 11.0 on the Linux host, seed fixed in `aplay.qsf`; details in
[fpga-images.md](fpga-images.md)):

| Image | IFCLK | LEs | M4K | setup slack (slow) | hold |
|---|---|---|---|---|---|
| `aplay.rbf` (shipped, manifest) | 48 MHz, SLRD from the PLL | 2812 / 2910 (97 %) | 13 / 13 | +0.192 ns (SLRD; LLC +4.0, BIT_CLK +30.7) | +0.822 |
| `aplay30.rbf` (fallback, `build.sh 30`) | 30 MHz, no PLL | ~2800 (96 %) | 13 / 13 | +4.07 ns | +0.822 |
| `aplay_si` (`build.sh si`) | 48 MHz | does not fit | | | |

All 13 M4K are used (3 slots, the reference line, the audio FIFO): anything else that needs RAM must take
it from those. The counters are 16 bits and TL / S 24 bits because 32-bit ones did not fit. The IFCLK
belongs to the image, not the design id: the manifest gives `aplay30` 30 MHz.

## SLRD timing at 48 MHz

The FX2 data sheet leaves a 2.13 ns window for SLRD (tSRD 18.7 ns, tRDH 0 with the FX2 sourcing IFCLK).
The image launches SLRD from a PLL copy of IFCLK that leads it (`SLRD_PS` in `aplay.v`, "19723" = 1.11 ns
lead): +0.19 ns slow-model setup, +0.14 ns fast-model hold, board trace delays not modelled. The PLL does
not lock below ~35 MHz input, so the 30 MHz build has none.

**Measured** (2026-12-18, 700, pad-only stream for 10 s, `MarvinFpgaTool fw-aplay-out --fill pad`):
every lead tried works, 0 framing errors, the FPGA's packet count equal to the host's:

| Lead (`SLRD_PS`) | Host rate |
|---|---|
| 1.11 ns (19723, shipped) | 40.80 MB/s |
| 1.48 ns (19350) | 40.49 MB/s |
| 1.85 ns (18980) | 40.51 MB/s |
| 2.23 ns (18600) | 40.69 MB/s |
| `aplay30` (30 MHz) | 29.31 MB/s |

The working range covers the whole sweep, so its edges are unknown. 40.8 MB/s is far above what playout
needs (PAL ~22 MB/s raw, ~2-10 MB/s coded).

## Simulation

`fpga/sim/run_aplay.sh` (Icarus; ~15 min, `quick` ~5 min). `aplay_gen.c` builds the OUT stream with the
real host writer; `aplay_fx2_model.v` models the FX2 (OUT EP2/EP6 quad); `tb_aplay.v` has an AC'97 codec
model, a BT.656 checker (EAV/SAV protection bits, line length, F/V per line, lines per frame, no 00/FF in
active video, V = 0 lines outside the window black), an SAA7113 VPO driver (contention check) and the pad
release tests (LLC / BIT_CLK stopped, PA3). Runs: `host_pal` (raw, 1-D and 2-D lines, underruns, late /
early lines, a short line, a corrupted record, hand-made coded records), `host_pal_raw`, `host_ntsc`,
`host_pal_30mhz`, and the pattern runs (bars NTSC, ramp PAL with the tone). The decoder alone runs
against the C model (`aplay_dec_gen` + `tb_aplay_dec.v`: random content, cut / long records, input gaps,
random bytes, records aborted by a stream reset): 1500 lines, 0 errors.

## Hardware results

700-USB playing, 500-USB capturing, 2026-12-18 to 2026-12-20:

- **Bars** (21 = 01): correct on the 500's capture, 252 frames, 0 errors; chroma exact, luma through the
  composite chain ~0.9x + 11. NTSC bars on composite (2026-12-20) within 1-2 codes of BT.601, hue
  -0.5 degrees.
- **Luma ramp** (21 = 02, S-Video): monotonic, Cb = Cr = 128: the pixel-bus bit order P0-P7 is right.
- **Frame counter** (21 = 03): +1 per captured frame, flash exactly every 50 frames; F = 0 lines on the
  even capture rows (F = 0 = top field).
- **Host stream** (lines + 1 kHz tone, 21.1 MB/s raw, 22 s): 343,694 lines played, 0 underrun / early /
  late while the host was sending, audio FIFO 3-6 samples, audio empty 0; the tone captured at exactly
  1000.00 Hz with no dropout.
- **Line coding A/B** (2026-12-20, same image, 37 s each): raw 21.10 MB/s vs coded 2.34 MB/s (video 10.6x
  on the generated picture), every packet read, framing clean; the coded capture matches the raw one within
  the capture chain's own noise (no wrong or torn lines).
- **App path** (`pin_playout_*`; then `MarvinCaptureCLI --playout`, now `MarvinPlayoutAnalog`): A/V clip 925 frames, 0 underruns while playing; a DV clip decoded by
  FFmpeg and coded, 936 frames, 0 underruns while playing (lines counted as underrun / late before
  PLAYING are the image waiting for the first records), video 3.19x. 61 min of a QR clip: no A/V drift,
  constant +25-26 samples offset ([analog-engine.md](analog-engine.md#av-drift)).

## Vendor Render design notes

The vendor drove analog playout with its own "Render" bitstream (removed with `MarvinPlayoutAnalog`,
`pinnacle_render.c` and `fpga-render.bin`, 2026-12-19). Facts from it that still matter:

- **Models**: the vendor driver creates render pins only for units with an encoder (700 PID 0212, 710
  0224, MovieBox Deluxe family 0206 / 020a); never for the 500 / 510 (0213 / 0223).
- **Alt 2** has EP 0x01, 0x81, **0x02 and 0x06 bulk OUT, 512 bytes**; no IN endpoint. Our aplay keeps these
  descriptors.
- **Pixel bus sharing**: the vendor clears SAA7113 0x11 bit 3 (OEYC) before render, because the decoder's
  VPO and the encoder's input are the same nets (confirmed by the board). The vendor's capture design
  has a "loop-through" mode that genlocks the encoder to the decoder (MR2 = 6, FSC 0) so the input appears
  on the outputs; inferred from the driver, never tried, not used by our images. The ADV7179's SCRESET/RTC pin and the
  SAA7113's RTCO are not connected on the board, so no real-time-control genlock is possible: a loop-through can
  only be the encoder taking the shared pixel bus on LLC (which already gives it the decoder's timing). Our
  acap capture does that ([fpga-acap.md](fpga-acap.md#host-capture-sequence)).
- **Encoder**: reset, then MR3 = 0x08 (S-Video + composite at once; there is no output switch), TR0 ending
  at 0x08, MR1 = 0x10 to turn the DACs on, genlock off (FSC from the table). Our values above follow it.
- **Clocks**: in the Render design video ran from the encoder's crystal and audio from the codec's own
  clock, 2-15 ppm apart (measured: audio drifted 30 ms per hour unless corrected). In aplay the codec and
  the raster both run from LLC, so there is no drift by construction.
- **USB bandwidth**: raw 720 x 576 playout is 20.7 MB/s; with a capture on another port of the same
  USB 2.0 controller (41 MB/s together) the vendor path lost data. aplay's line coding (2-10x fewer bytes)
  makes this much less likely, but two busy units still belong on separate controllers.
- **No PAL-M, no SECAM** out (ADV7179); no Macrovision.

## Not yet tested on hardware

- SLOTREQ handling (reg 20 b5) and any codec rate other than fixed 48 kHz.
- The status-IN variant (does not fit) and the FIFOADR switch mid-packet that only it would do.
- The Deluxe at the current 4 mA drive on pads 57 / 61 with repeated gated codec starts (planned, not run).
- Both outputs measured live at once on the Deluxe (the 700's are; registers are the same).
