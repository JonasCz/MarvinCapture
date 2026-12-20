# The analog playout image "aplay" (phase 5, models with the encoder: 700, 710, MovieBox Deluxe)

Owner, 2026-12-19: aplay runs on the 700, 710 and the MovieBox Deluxe (it has the ADV717x at I2C 0x54
and played bars and audio with this image in round 9); refused on the 500/510 (no encoder).

Date: 2026-12-18. Status: **built (fits, linted, timing met at IFCLK 48 MHz) and simulated, never
loaded** (no device attached when it was written). Plan: [handoff-2026-12-17.md](handoff-2026-12-17.md) section 6.5,
[own-bitstreams-plan.md](own-bitstreams-plan.md) section 2 "OUT (playout)" and phase 5. Board facts:
[board-unknowns.md](board-unknowns.md) (ADV7179 section 2.1, experiments E4/E5/E7),
[adv717x-reference.md](adv717x-reference.md), [analog-playout-re.md](analog-playout-re.md) (vendor set-up).
Guesses are marked **(guess)**. Design id **3** (`PIN_FPKT_DESIGN_APLAY`).

Files: `fpga/aplay/` (top level `aplay.v`, `build.sh`, README), `fpga/common/fx2_out_rd.v` (FX2 OUT
FIFO reader, new), `fpga/common/fx2_bus_arb.v` (FD bus sharing between the OUT reader and `pkt_in`,
new), benches `fpga/sim/tb_aplay*.v` + `fpga/sim/run_aplay.sh`, host record writer
`src/engine/pin_aplay.{c,h}` + `tests/engine/test_pin_aplay.c`.

## 1. What it does

- Generates the **whole BT.656 raster** (PAL 625 / NTSC 525, register) on **LLC** (27 MHz from the
  SAA7113, which keeps clocking with its VPO tri-stated, `0x11 = 0x04`), and drives it on the shared
  VPO/P0-P7 bus (pads 52, 50, 48, 47, 49, 51, 53, 55 = P0..P7, inferred, E7) into the ADV7179 in
  subordinate Mode 0 (timing from EAV/SAV; vendor TR0 = 0x08).
- Plays **host lines** that come over the OUT endpoints (alt 2: EP 0x02 + EP 0x06, quad 512) as
  records tagged with their **timeline position**; late lines are dropped, early lines wait, an
  empty queue replays the last line; every case is counted.
- Plays **host audio** over the AC-link (EMP202, slots 3/4, 48 kHz): **every line record carries
  that line's samples** (3 or 4; the codec runs from LLC, so a line is exactly 3.072 / 3.0507 sample
  periods). A line that plays sends its samples to the AC-link; a line that does not (late, early,
  missing) sends silence for its share, so A/V sync is fixed by construction (owner's per-line A/V
  record idea, 2026-12-18; replaced separate audio records with a first-sample index).
- **Built-in test sources**, no host stream needed: 75 % colour bars, a luma ramp (E7 bit-order
  check), a frame-counter pattern with a white flash every N frames, a 1 kHz tone and a beep on the
  flash frames.
- **Status**: a 48-byte block (counters, timeline position, errors) readable over I2C, and optionally
  the same block once per field as a record on an IN stream in the common packet format.

## 2. Safety (review before the first load)

| Pad | Signal | Driven | Notes |
|---|---|---|---|
| 1-7, 144 | FD[7:0] | **never in the default image** (`aplay.rbf`: FD is an input port, not in the lint's allow list). Only in the status-IN variant `aplay_si.rbf`, while reg 20 b3 = 1 and the arbiter has given the bus to `pkt_in` | OUT reads only |
| 127 | SLRD | yes (pulses while reading) | allow-listed; launched from a PLL copy of IFCLK (section 8) |
| 128 | SLWR | held 0 (default image); pulses only for status IN packets (`aplay_si`) | allow-listed |
| 130 | PKTEND | held 0 | allow-listed |
| 131, 132 | FIFOADR0/1 | yes | allow-listed |
| 133 | SLOE | yes (high while the OUT reader owns the bus) | allow-listed. SLOE is never high while the FPGA drives FD (arbiter: 2 dead cycles each way, checked in simulation) |
| 57 | AC SDATA_OUT | yes; ANDed with reg 20 b4 (IFCLK domain), so 0 when the link is off even with BIT_CLK stopped | driven by rawcap too (proven). **Host: clear reg 20 b4 before any codec reset (FX2 PD3)**: SDATA_OUT high at RESET# release puts the EMP202 into ATE test mode |
| 61 | AC SYNC | yes; ANDed with reg 20 b4 like SDATA_OUT | driven by rawcap too (proven) |
| 143 | SDA | open drain | as every image |
| **47-53, 55** | **ADV7179 P0-P7 = SAA7113 VPO** | **NEW: only while reg 20 b1 (PIXOE) = 1; powers up 0.** The pad enable is the LLC-domain output-enable register AND the IFCLK-domain bit, so clearing b1 releases the bus even with LLC stopped. b1 (with b0 RUN and b4 AC-link) is cleared by the power-on reset and whenever FX2 PA3 goes high (SET_CONFIGURATION, alt 0: the common interlock line); not by reg 04 b0 (the pattern test runs with streams off) | **Needs an independent review before the first load.** The SAA7113 drives the same net: the host must tri-state its VPO first (`01 4a 02 11 04`, i.e. register 0x11 = 0x04) and keep LLC running. Two outputs on one net = contention (47 ohm series packs RN5/RN6 limit the current, but do not rely on it) |

Inputs: 16 IFCLK, 17 LLC, 93 BIT_CLK, 59 SDATA_IN, 139-141 FLAGA-C, 134 PA3, 142 SCL (**input only,
forever**). Pad 124 (FLAGD = INTA#) is not used. Everything else is reserved as tri-stated input.
The lint's bitstream gate classifies pads, not the PLL's dedicated outputs (26/27, PLL1_OUT): the
image uses the PLL internally only (`compensate_clock` CLK0, no external output), as the fit report
shows; the gate does not model those two pads.
Lint (`fpga/aplay/build.sh` runs it): default image `--allow 127,128,130,131,132,133,57,61,47,48,49,
50,51,52,53,55 --od 143 --tristate 47,48,49,50,51,52,53,55 --drive aplay`; `aplay_si` adds FD (1-7,
144) to `--allow` and `--tristate`. **Drive (2026-12-19):** per-image table, `aplay`: SLRD/SLWR/strobes 24 mA fast, VPO 47-53,55, AC-link 57/61 and SDA 4 mA slow; `aplay30` strobes 24 mA slow; A/B image `aplay_vpo24` (VPO at 24 mA fast). `lint_rbf.py --drive IMAGE` enforces it (crosstalk-audit.md section 8). Background: at 24 mA SDATA_OUT couples onto LLC on the 500 (acap-image.md section 12). Older build figures: Rebuilt with it: `aplay` 2,737 LEs (SLRD
+0.19 / +0.14 ns unchanged), `aplay30` 2,730, and the SLRD sweep images. **New pads against the allow-lists so far: 47-53, 55 (pixel bus); 57/61
are driven by rawcap already.**

## 3. Host to FPGA: the OUT stream

### 3.1 Transport

- Alt 2 of our FX2 firmware: **EP 0x02 (FX2 EP2) and EP 0x06 (FX2 EP6), both bulk OUT, 512-byte,
  quad-buffered, AUTOOUT** (4 KB of FX2 buffer). FX2 flags (firmware set-up the image expects by
  default; registers 22 change it): FLAGC = empty flag of the FIFOADR-selected FIFO, active-high;
  SLRD and SLOE active-high; PA3 low while streaming (the common interlock); **IFCLK 48 MHz**
  (30 MHz works too, section 8).
- The host sends **only whole 512-byte packets** (never a short packet): the FPGA counts bytes to find
  packet boundaries.
- **Chunk alternation:** the OUT byte stream is cut into chunks of C packets (C = reg 23 + 1, default
  32 = 16 KB); chunk 0 goes to EP 0x02, chunk 1 to EP 0x06, chunk 2 to EP 0x02, ... The FPGA reads C
  packets from EP2, then C from EP6, and so on, so the order is restored. In practice: queue
  transfers of exactly C x 512 bytes, alternately on 0x02 and 0x06, starting with 0x02 after each
  stream reset. Reg 22 b0 = EP2 only (debugging; all chunks on 0x02).
- The FPGA reads only when it has room, so the FX2 NAKs and the host's transfers simply wait: bulk
  OUT never loses data. The real buffer is the host's transfer queue (FPGA: 3 lines + 1 KB audio;
  FX2: 4 KB ~ 2.8 lines).

### 3.2 Records (`fpga/common/rec_out.v` framing)

```
byte 0     0xA5 (magic)
byte 1     flags (reserved, send 0)
byte 2     seq8: 0 for the first record after a stream reset, then +1 per record (wraps)
bytes 3-4  u16 LE: b11:0 payload length (0..4095), b15:12 tag
payload
```

A wrong magic or seq8 sets a **sticky framing error** (status flags b1, code in b3:2: 1 magic,
2 sequence); from then on every byte is read and discarded (the host's transfers keep completing)
until the stream is reset (reg 04 b0 off/on, or reg 25 b0). Records span packets freely.

| Tag | Record | Payload |
|---|---|---|
| 0 | pad | ignored. Fills a chunk to its end: with r bytes left, a pad of length r - 5 (r >= 5) or r - 5 + 512 (r < 5, it runs into the next packet) |
| 1 | **line** (one per timeline line) | u32 LE **TL** (3.3); u8 **n** = stereo samples carried (0..255; the FPGA plays the first 8, drops the rest); u8 flags (b1:0 video coding, 3.5: 0 raw, 1 coded 1-D, 2 coded 2-D, 3 black; b7:2 reserved, 0); n x (s16 LE left, s16 LE right); then the video bytes Cb0 Y0 Cr0 Y1 Cb1 ... (1440 for a full line; only used on content lines, 0 on the others). Fewer video bytes: the rest of the line is black; more: discarded. Video bytes 0x00 / 0xFF (BT.656 timing codes) are clipped to 0x01 / 0xFE (samples are not). Coded lines: "video" is the coded bytes (3.5). Length = 6 + 4n + video; < 6: ignored |
| 2-15 | reserved | ignored (read and discarded). Tag 2 was the separate audio record of the first version |

### 3.3 Video timeline

- **TL** counts raster lines from the run start: **TL 0 = line 1 of the first frame that starts
  after RUN (reg 20 b0) is set**. TL(frame f, line n) = f x LPF + (n - 1), LPF = 625 (PAL) / 525
  (NTSC), n = BT.656 frame line number. The counter is 32 bits (76 h).
- Raster and V/F bits follow BT.656 exactly (SAA7113 data sheet tables 6/7, "ITU 656" column):
  PAL F = 0 on lines 1-312, V = 1 on 1-22, 311-335, 624-625; NTSC F = 1 on 1-3 and 266-525,
  V = 1 on 1-19, 264-282. Lines per line: PAL 1728 clocks (EAV, 280 blanking, SAV, 1440 active),
  NTSC 1716 (268 blanking).
- **Content window** (the lines that take host lines; registers 2c-33, 0 = default): PAL 23-310 and
  336-623 (2 x 288), NTSC 23-262 and 285-524 (2 x 240, the DV/SMPTE 314M lines). V = 0 lines outside
  the window are black.
- Tags are compared **modulo 2^24** (TL counter and tags 24 bits in this build: 17.9 min of lines; the
  host sends the low 24 bits correctly, the upper byte is ignored).
- The host sends **one line record for every timeline line**, blanking lines included (those carry
  audio only).
- **Queued lines with tag < TL are late and are dropped at any time** (one per LLC clock, so a backlog
  after a host stall never blocks the lines behind it; counted). At the start of **every** line
  while playing (h = 3): a queued line with **tag = TL** is played (counted): its samples go to the
  AC-link FIFO; on a content line its video becomes the line on screen and the previous one's slot is
  freed; on other lines its slot is freed after the copy. Else a queued line means **early** (it
  waits) and no queued line **underrun**; both count, repeat the last video line on a content line
  (black if none was shown yet) and **insert silence for the line's audio share** (3.4). The four
  line counters cover all timeline lines: played + underrun + early = TL.
- The queue is **3 line slots** in 9 M4K (slot = 1440 video bytes + 32 sample bytes): one holds the
  line on screen (for repeats), two wait. The slots are not a ring: the writer takes any free slot
  and the player picks by tag (a ring deadlocked when late drops emptied the queue onto the slot on
  screen; found in simulation). Early lines block the stream (by design: "early lines wait").
- **Records before RUN = 1 are discarded**: set RUN first, then send.
- Source register 21 b2:0 replaces the output by a test pattern; the player keeps running (lines are
  consumed and counted as usual).

### 3.4 Audio: per line

- The codec runs from LLC, so the AC'97 frame rate is locked to the raster: one sample = 562.5 LLC,
  a line = 3.072 (PAL) / 3.0507 (NTSC) samples. **Line TL carries samples A(TL) .. A(TL+1) - 1 with
  A(TL) = floor(TL x 2HT / 1125)** (2HT = 3456 PAL, 3432 NTSC): 3 or 4 per line, a pattern repeating
  every 125 (PAL) / 375 (NTSC) lines. `pin_aplay_sample_index()` / `pin_aplay_line_samples()`.
  The format does not depend on the ratio (n is in the record): the host may trim n against the FIFO
  fill in the status block if the codec's rate turns out not to be exactly LLC / 562.5 **(guess:
  measured locked with rawcap, exact ratio not measured)**.
- The LLC side copies the samples of each **played** line into a 128-sample FIFO to the AC-link;
  for a line that does not play (underrun, early, or its record late/missing) it inserts **n_nom
  silent samples, n_nom from the same accumulator** (A(TL+1) - A(TL)), counted as "silence fill". So
  the audio always matches the lines on the timeline and can never shift against the video.
- The AC-link side starts taking samples when the timeline plays and 6 samples are queued (absorbs
  the phase between line starts and AC'97 frames: ~2 lines, 0.13 ms of audio latency), then one per
  AC'97 frame. An empty FIFO gives a silent frame, counted as "audio empty" (should stay 0: the
  fill keeps the FIFO fed). The codec must run at a fixed 48 kHz (AC'97 0x2A VRA = 0); reg 20 b5
  honours SLOTREQ instead **(guess: untested)**. S counts the frames taken since the start (24 bits).
- Gone with this (first version): the separate audio records with a first-sample index, the 1 KB
  IFCLK-side audio FIFO, the per-sample late/early logic and the host rule "small audio records in
  timeline order".

### 3.5 Video line coding (lossless, always on; built 2026-12-19)

Owner decision 2026-12-19: lossless, always on. The host codes the video bytes of every full line
record; `fpga/aplay/aplay_dec.v` decodes them on the IFCLK side, between the record parser and the
slot RAM, so the LLC side (`aplay_video.v`) and the per-line A/V record structure, the slots, the
timeline and the underrun behaviour are unchanged. **The C model `src/engine/pin_aplay_vcode.c` is
normative** (encoder `pin_aplay_venc_*`, decoder model `pin_aplay_vdec_*`); the HDL matches it bit
for bit (sims below).

**Format.** Flags (byte 5 of a line record) b1:0 = video coding: 0 raw (3.2), 1 coded 1-D, 2 coded
2-D, 3 reserved (the line shows black). A coded line = 180 blocks of 8 output bytes (Cb Y Cr Y Cb Y
Cr Y). Each block: a 6-bit header (b2:0 width code of its 4 chroma bytes, b5:3 of its 4 luma bytes;
code 0..6 = that many bits, 7 = 8 bits), then the 8 residuals in that order, each in two's
complement of its lane's width (width 0: residual 0, no bits). Bits LSB first, the line padded to a
byte. Byte i = clip((p + e) mod 256) with clip 00 -> 01, FF -> FE (so a coded line obeys the same
BT.656 rule as a raw one). Predictor p:
- 1-D: the previous byte of the same lane (luma 2 back, Cb/Cr 4 back);
- 2-D: MED(left, up, up-left) (LOCO-I median edge detector), "up" = the **reference line**: the
  video bytes of the previous line record that carried video, raw or coded, as the image wrote
  them (bytes past a short line's end keep their older value).
History before byte 0 (left of the line and of the reference): 128 16 128 16 (Cb Y Cr Y black).
The decoder stops after 1440 bytes or when the record ends inside a header or residual (the
rest of the line black, as for a short raw line).

**Host.** `pin_aplay_venc_line` codes a 1440-byte line as 1-D and, once a full line has been sent
since the last stream reset (`ref_known`), as 2-D, and sends the smaller; if both are >= 1440 bytes
the line goes raw (raw = the clipped input). So a line is **never bigger than raw**: the worst case
(noise) costs exactly today's bandwidth. Short lines (< 1440 video bytes) and lines without video
go raw. The writer (`pin_aplay_add_line`, `pin_aplay_config_t.vcode`, default 1) does it on the
caller's thread: in the app that is pin_anaplay's producer, the playout thread, never a USB thread.
`pin_aplay_reset` and a raw tag-1 record (`pin_aplay_add_raw`) make the coder forget the reference.
The image keeps the reference in sync because it decodes every line record it parses (late and early
lines too: the player decides those later); records skipped before RUN or during a stream reset
are never sent by the host in a coded stream (it resets its coder with the stream).

**Why this scheme** (measured on the host first, C, 3 DV clips from tape, 6-8 frames each, decoded to
UYVY): ideal adaptive Rice with LEFT prediction 2.07-2.50x, with MED 2.45-3.02x; block-width
packing (B = 8, fixed 6-bit header) 1.88-2.30x LEFT only and **2.19-2.71x with MED best-of**. The
Rice decoder needs a run-length unary stage (variable bits per symbol, k adaptation per lane): 2-3x
the LEs of the width decoder, which does one residual of <= 8 bits per clock with a 16-bit window.
Header variants (a "same as before" bit, per-lane headers) gained ~1 %. Block-width packing with
MED gets ~90 % of the ideal at a fraction of the cost, and it fits.

**Ratios** (video bytes raw / sent, from the encoder; test_pin_aplay_vcode, env
PIN_APLAY_VCODE_UYVY): the three real clips **2.74x / 2.30x / 2.21x** (almost every line 2-D);
synthetic: colour bars 8.9x, ramp 9.0x, frame counter 6.5x, black 8.8x, smooth 1.81x, gradient
4.2x, mixed 2.77x, noise 1.00x (raw). The A/V sync clip and the anaplay round-trip frames: 2.02x.
The sim host stream (`aplay_gen`, deliberately hard content): 85160 -> 49938 bytes (PAL).

**Cost and timing.** Decoder alone: 299 LEs and 3 M4K (the 1440 x 8 reference line) with 2-D, 155
LEs without (1-D only, measured, not built). One step per IFCLK (a header or one residual), 3-stage
pipeline (step: REF read; B: REF / up-left registered; C: MED, add, clip, slot + REF write; REF[i]
is read three cycles before it is overwritten). A line takes at most 180 + 1440 = 1620 steps plus
the record's 6 + 4n header and audio bytes: 35 us at 48 MHz, **55 us at 30 MHz** (aplay30), against
63.6 us (NTSC) / 64 us (PAL) per line, so even the slow variant keeps line rate with every line
coded. A coded line always costs ~1650 IFCLK (a raw one ~1470), so the rate at which the image
catches up a host backlog drops: aplay30 ~1.16x real time instead of ~1.3x; aplay (48 MHz) ~1.8x.
The image's HDL revision (register 03) is 2 from this decoder on (1 before: coded lines black). The
host does not check it (owner, 2026-12-18: app and bitstreams ship together, the image is checked by
its hash before the load); for an A/B on hardware `MarvinFpgaTool fw-aplay-out --fill lines
--raw-video` sends every line uncoded. The parser waits (dhold) while a decoder tail runs after the record's last byte; the next
record's bytes then wait in rec_out's FIFO.

| Image | LEs | M4K | setup slack (slow) | hold | lint |
|---|---|---|---|---|---|
| aplay before (2026-12-18) | 2737 / 2910 (94 %) | 10 | +0.192 ns (SLRD) | +0.822 | PASS |
| aplay with the decoder (HDL rev 2) | **2802 / 2910 (96 %)** | 13 / 13 | **+0.192 ns** (SLRD; decoder paths >= +1.8 ns) | +0.822 | PASS |
| aplay30 with the decoder | **2802 / 2910 (96 %)** | 13 / 13 | **+4.066 ns** | +0.822 | PASS |

`aplay_si` (status IN) did not fit before the decoder either (section 8, second session); it is not built.
(A first 2-stage decoder failed at 48 MHz, -0.473 ns on REF address -> MED -> history; the third
stage fixed it. Reading the video length from the record header instead of keeping a "has video"
register saved 65 LEs. All 13 M4K are now used: anything else that needs RAM must take it from
the slots or the audio FIFO.)

**Hardware (2026-12-20, Linux rig: 700 ...60200246 plays, 500 ...61702907 captures S-Video with acap;
`tests/hw/aplay-vcode-ab.sh 12`, APP=1, a 40 s DV clip from tape as FILE).** Same image (aplay.rbf,
HDL rev 2), fw-aplay-out's generated picture + tone, 37 s each:

| Run | Host -> FPGA | FPGA | 500 capture |
|---|---|---|---|
| A: `--raw-video` | 1,524,512 packets, **21.10 MB/s** | every packet read, framing clean, RESULT OK | 172,892 video lines, RESULT OK |
| B: coded | 168,960 packets, **2.34 MB/s**; video 791.6 MB -> 74.6 MB (**10.6x**; 1-D 5726, 2-D 543,987 lines, raw 0) | every packet read, framing clean, RESULT OK | 172,710 video lines, RESULT OK |

`aplay_ab_compare.py` (each B frame against the closest A frame, vs A against itself one 120-frame
period later): noise floor median 2.750 / p99 4.528 / max 4.815, B vs A median 2.869 / p99 4.772 /
max 4.800 mean absolute difference (8-bit): B is within the capture chain's own noise, no garbage
or torn lines (a decoding fault gives whole wrong lines). The app path (`aplay_playcheck`, the
public pin_playout_* API: our firmware, manifest-checked aplay load, set-up, pin_anaplay):
A/V sync clip 925 frames, **0 underruns while playing**, 0 late, 0 host repeats, video 10.66x;
the DV clip (decoded by FFmpeg on the playout thread, then coded) 936 frames, 0 underruns while
playing (80 underrun / late lines counted before PLAYING, the image waiting for the first
records), 0 host repeats, video **3.19x** (776 MB -> 244 MB). Both captures RESULT OK.

**Sims** (`fpga/sim/run_aplay.sh`, Icarus): the decoder alone against the C model
(`aplay_dec_gen` + `tb_aplay_dec.v`: random content, raw / 1-D / 2-D, records cut short and with
extra bytes, input gaps 0 / 30 / 80 %, REF initialised to 0x55; random-byte and aborted records): 1500 lines (1572 records), 0 errors; the whole
image with a coded host stream: `host_pal` (6 raw, 16 1-D, 42 2-D content lines, underruns, late /
early lines, a cut short line, a corrupted record), `host_pal_raw` (vcode 0), `host_ntsc` (the host
scenario on the NTSC raster), `host_pal_30mhz` (the host scenario at a 30 MHz IFCLK), plus the
existing pattern runs. The host scenario's frame 3 also carries hand-made records (a coded line cut
short: the decoded part shown, the rest black; a coded line with 37 extra bytes; coding 3; a coded
flag without video bytes: black). The decoder bench also feeds random bytes as coded records and
aborts records halfway with clr (a stream reset mid-line: the decoder goes idle and writes nothing
more).

## 4. Registers (I2C 0xf0; 00-1f common, stream-format.md section 4)

| Reg | R/W | Meaning (power-up value) |
|---|---|---|
| 20 | RW | control (0x00): b0 RUN (start the timeline at the next frame; 0 = stop, queued lines and audio flushed), b1 PIXOE (drive the pixel bus, pads 47-53/55; preconditions in 6), b2 NTSC (0 = PAL), b3 STATIN (status IN stream, see 5), b4 AC-link on (SYNC/SDATA_OUT; 0 = both held low), b5 honour SLOTREQ. FX2 PA3 high clears b0, b1, b4 |
| 21 | RW | sources (0x00): b2:0 video: 0 host lines, 1 75 % bars, 2 luma ramp (Y 16..235 over 720 pixels, Cb = Cr = 128), 3 frame counter + flash, 4-7 black. b5:4 audio: 0 host, 1 1 kHz tone (-12 dBFS square), 2 beep (1 kHz) during flash frames, 3 silence |
| 22 | RW | FX2 OUT (0x00): b0 EP2 only, b2:1 empty flag (0 FLAGC, 1 FLAGA, 2 FLAGB), b3 empty flag active-low |
| 23 | RW | chunk length in packets minus 1 (31) |
| 24 | RW | status IN (0x03): b1:0 FIFOADR of the IN endpoint (3 = EP8: needs a firmware layout with an IN FIFO, see 5) |
| 25 | W | commands (self-clearing): b0 reset the OUT parser (clears the framing error; next seq8 = 0; queued lines/audio flushed), b1 latch the status block (40-6f), b2 start the AC'97 command in 26-28 |
| 26 | RW | AC'97 command: b6:0 codec register, b7 1 = read |
| 27, 28 | RW | AC'97 write data, low / high byte |
| 29 | R | b0 AC'97 command busy, b1 codec ready (SDATA_IN slot 0 b15), b2 status latch busy, b3 SLRD PLL locked (1 also in the 30 MHz build, which has no PLL). While the PLL is unlocked the OUT reader is held in reset (no SLRD) |
| 2a, 2b | R | AC'97 read data, low / high |
| 2c-2d, 2e-2f | RW | content window field 1: first, last frame line (u16 LE, 0 = default) |
| 30-31, 32-33 | RW | content window field 2: first, last (0 = default) |
| 34 | RW | flash period in frames for source 3 / beep (50) |
| 40-6f | R | status block (6), as latched by reg 25 b1 |

Multi-bit settings (b2 of 20, 21, 22, 23, 2c-34) take effect cleanly only while RUN = 0 / streams off.

## 5. Status

48 bytes, at 0x40 over I2C (after a latch), and as the payload of **record type 1 on stream type 0**
(status) once per field when reg 20 b3 is set:

| Off | Field |
|---|---|
| 0 | version (1) |
| 1 | flags: b0 playing (timeline running), b1 framing error, b3:2 error code, b4 NTSC, b5 codec ready, b6 PIXOE, b7 field (F of the current line) |
| 2 | next expected seq8 |
| 3 | b1:0 lines queued (0..3), b4 a line is on screen |
| 4-7 | TL now (24 bits used) |
| 8-11 | S now (24 bits used) |
| 12-15 | lines played (all timeline lines; played + underrun + early = TL) |
| 16-19 | lines not played: queue empty (underrun) |
| 20-23 | lines not played: a queued line early |
| 24-27 | line records dropped late |
| 28-31 | audio empty: AC'97 frames silent because the audio FIFO was empty while playing (should stay 0) |
| 32-35 | silence fill: silent samples inserted for lines that did not play |
| 36-39 | records parsed |
| 40-43 | OUT packets (512 bytes) read from the FX2 |
| 44-45 | audio FIFO fill (samples, LLC side, at the latch) |
| 46-47 | 0 |

All u32/u16 LE. **The counters are 16 bits in this build** (bytes 2-3 of each u32 are 0; they wrap:
the host polls and extends them; LE budget). TL and S are latched a few microseconds apart (LLC and
BIT_CLK domains), the counters of one domain together; bytes 1-3 and 36-45 (IFCLK) are live.

**Owner decision: the IN path for status.** With the vendor descriptors kept byte for byte (no
re-enumeration, handoff 8.7) alt 2 has **no bulk IN endpoint** (alt 2 = 01, 81, 02, 06), so the
status IN stream cannot reach the host there. Options: (a) **I2C polling** of 0x40-0x6f through the
firmware (EP1 / EP0 -> I2C 0xF0; ~1.3 ms per 48-byte read at 400 kHz), what the image supports today;
(b) the firmware polls the block and returns it on EP 0x81 (as the vendor's op 09 mirrors FPGA
register 8); (c) a layout with an IN FIFO (col. 4: EP2 512 x 4 OUT + EP6 512 x 2 OUT + EP8 512 x 2
IN) — needs re-enumeration. The FPGA side of (c) is built (reg 20 b3, `fx2_bus_arb`), default off.

## 6. Host side

`src/engine/pin_aplay.{c,h}`: builds the OUT byte stream (one line record per TL with its samples
and, on content lines, its video; seq8, pads to the chunk end, chunk alternation EP2/EP6), the
timeline and sample helpers (`pin_aplay_tl`, `pin_aplay_content_tl`, `pin_aplay_sample_index`,
`pin_aplay_line_samples`), status-block decoding and the **PIXOE interlock checks**
(`pin_aplay_pixoe_allowed`, `pin_aplay_check_ctrl_write`, `pin_aplay_check_saa_write`: refuse reg 20
b1 = 1 unless SAA7113 0x11 reads back with bit 3 (OEYC) clear, and refuse SAA 0x11 bit 3 = 1 while
reg 20 b1 reads back set). **Where to enforce:** `MarvinFpgaTool wr 20 ..` and `i2c-wr 4a 11 ..`
(read both registers back right before the write, call the check, refuse with a message), and later
the session code that drives aplay. Not wired into the tool yet. `tests/engine/test_pin_aplay.c`
round-trips the writer through a C model of the FPGA parser and covers the checks.

**Precondition sequence before PIXOE** (first hardware test, no host stream; `T` = MarvinFpgaTool):
1. SAA7113 out of reset with LLC running (`T release 4a`; decoder set-up), then its VPO off:
   `T i2c-wr 4a 11 04`, and `T i2c-rd 4a 11` must read bit 3 = 0.
2. ADV7179: reset (`T reset 54`, `T release 54`, 50 ms), MR0-4 and TR0 per
   [analog-playout-re.md](analog-playout-re.md) section 6 with **TR0 = 0x08** (subordinate Mode 0,
   BLANK input off), MR1 = 0x10 (DACs on), FSC per standard.
3. `T load fpga/aplay/out/aplay.rbf --design 3` (alt 3 after the load); `T wr 04 00`, `T wr 20 00`
   (streams off, AC-link off).
4. `T wr 21 01` (bars; `21 02` = luma ramp for E7), `T wr 20 02` (PIXOE; + 04 for NTSC), then the
   ADV7179 TR07 toggle (`T i2c-wr 54 07 88`, `T i2c-wr 54 07 08`).
5. Turn-off: `T wr 20 00`, `T wr 25 02` (latch), status byte 1 b6 (PIXOE) must read 0 **before** any
   write that sets SAA 0x11 bit 3 (VPO on again).
AC'97 (reg 20 b4 = 1 only with the codec out of reset; clear b4 before `reset f2`): codec reset
release (FX2 PD3), 0x2A = 0 (VRA off), 0x18 = 0x0808 (PCM out unmuted), 0x02 master.

## 7. Untested, needs the hardware

- PIXOE / pixel pads (review first), P0-P7 order (E7: source 2, the luma ramp), ADV7179 RESET on PD1
  (E4), whether the ADV7179 takes our EAV/SAV with TR0 = 0x08, field order and which field is the
  top one; the pixel-bus timing (launched on the falling LLC edge against the ADV7179's 3.5 / 4 ns
  setup / hold: about half a period of margin, board skew between the two LLC loads unknown).
- **SLRD at 48 MHz** (section 8): the FX2 data sheet leaves a 2.13 ns window (tSRD 18.7 ns, tRDH 0
  with the FX2 sourcing IFCLK). Met by launching SLRD from a PLL copy of IFCLK that leads it
  (`SLRD_PS`, default "19723" = 1.11 ns lead): +0.19 ns slow-model setup, +0.14 ns fast-model hold,
  **board trace delays not modelled** (they add to the SLRD arrival: eat setup, add hold, so more lead
  is the likely direction). Variants built and linted (`fpga/aplay/slrd_sweep.sh`, PLL steps ~186 ps):

  | Image | lead | slow setup / hold | fast setup / hold |
  |---|---|---|---|
  | `aplay.rbf` (`SLRD_PS` 19723) | 1.11 ns | +0.19 / +1.94 | +1.99 / +0.14 |
  | `aplay_ps19350.rbf` | 1.48 ns | +0.56 / +1.57 | +2.37 / -0.23 |
  | `aplay_ps18980.rbf` | 1.85 ns | +0.94 / +1.20 | +2.74 / -0.61 |
  | `aplay_ps18600.rbf` | 2.23 ns | +1.31 / +0.83 | +3.11 / -0.98 |
  | `aplay30.rbf` (30 MHz, no PLL) | - | +8.56 / +6.07 | +12.11 / +2.52 |

  **Tuning procedure (first hardware run):** pattern image off, streams on with a **pad-only stream**
  (tag-0 records only: every byte is checked by the parser, nothing is played) at full rate for ~10 s
  per image; read reg 29 b3 (PLL locked), the status block (flags b1 framing error, OUT packets at
  40-43) and compare the packet count with what the host sent. Try 19723, 19350, 18980, 18600 (and
  further down / up while it works); keep the middle of the working range and put it into `aplay.v`.
  If none works at 48 MHz: `aplay30.rbf` with the firmware at 30 MHz (the PLL does not lock below
  ~35 MHz input, so that build has none).
- FIFOADR switch mid-packet between the two OUT FIFOs only happens with the status-IN variant
  (a partly read packet stays in its FIFO: (guess) from the TRM's FIFO model).
- AC-link PCM out, 48 kHz fixed rate, SLOTREQ handling (reg 20 b5, guess), the codec start-up
  sequence; whether the codec's sample rate is exactly LLC / 562.5 (else the host trims n per line
  against the FIFO fill, 3.4).
- The SAA7113 must keep LLC running in free-run with VPO off: if LLC stops, the timeline stops; the
  pixel bus is released by clearing reg 20 b1 even then (simulated).

## 8. Results (2026-12-18, no hardware)

(Per-line A/V records and the review fixes applied the same day: see "Changes after the review"
at the end of this section; the first build's numbers are kept for comparison.)

**Build** (`fpga/aplay/build.sh`, Quartus 11.0 in VM `re`, seed 1, both images pass both lint gates):

| Image | LEs | M4K | IFCLK 48 MHz setup / hold (slow; fast model) | LLC 27 MHz | BIT_CLK | IFCLK 30 MHz |
|---|---|---|---|---|---|---|
| `aplay.rbf` (default, FD input only) | 2553 / 2910 (88 %) | 11 / 13 | +0.19 / +0.82; +1.99 / +0.14 ns (worst path: SLRD) | +6.7 ns setup | +34.9 ns | internal logic met; SLRD needs a 30 MHz build (`INCLK_PS` 33333, own `SLRD_PS`: the PLL is compiled for 48 MHz) |
| `aplay_si.rbf` (status IN, skid 4, area-optimised) | 2830 / 2910 (97 %) | 12 / 13 | +0.19 / +0.82; +1.99 / +0.14 ns | +5.7 ns | +31.0 ns | as left |

Internal IFCLK logic has > 4 ns of margin at 48 MHz; the only tight path is SLRD to the FX2 (above).
FD and flag inputs: +4.9 / +5.5 ns setup, +1.5 / +1.1 ns hold (fast model). The first build (32-bit
counters, 32-bit status latches) needed 3132 LEs and did not fit: counters are now 16 bits, TL/S 24.
`aplay_si` is at 97 %: any addition there needs a cut elsewhere.

**Simulation** (`fpga/sim/run_aplay.sh`, iverilog, IFCLK 48 MHz, ~12 min): all four runs pass.
- `host_pal` (status IN, 2-packet chunks) and `host_pal_noin` (1-packet chunks): the OUT stream
  comes from the real host writer (`fpga/sim/aplay_gen.c` + `src/engine/pin_aplay.c`), 4 PAL frames:
  55 lines played on time, 1 early repeat (a missing line), 16 underrun repeats and 8 late drops
  (a host stall released 2 ms after the lines' time), a short line (200 bytes, rest black); audio
  5745 samples played exactly at their index, 2034 silent frames (a missing 960-sample stretch, the
  stall), 975 late samples discarded; the counters in the status block match what the checker saw
  on the pixel bus and the AC-link; a corrupted magic at the end sets the sticky framing error
  (code 1); 10 status records on the IN stream (CRC, design id 3, TL increasing); AC'97 register
  write + read-back over the link; BT.656 checker: EAV/SAV protection bits, line length, EAV-SAV
  distance, F/V against the line number, 625 lines per frame, no 00/FF in active video, V = 0 lines
  outside the content window black; FX2 model: no SLRD on an empty FIFO, SLRD only with SLOE and a
  stable OUT FIFOADR, no FD contention, SLWR only to EP8.
- `bars_ntsc`: NTSC raster (525 lines, F/V per BT.656), 75 % bar values.
- `ramp_pal`: luma ramp monotonic 16..235 with Cb = Cr = 128 on every content line; 1 kHz tone
  (24 + 24 samples) on the AC-link.

Bugs the bench found (fixed): a slot ring deadlock (late drops emptied the queue onto the slot on
screen while the writer waited for that slot), late lines only dropped at decisions (a stall
backlog then made every following line late), audio records too large/early stalling the video
(a host-side rule now, 3.4).

### Changes after the review and the per-line audio rework (2026-12-18, second session)

| Image | LEs | M4K | IFCLK 48 MHz (slow; fast model) | LLC | BIT_CLK |
|---|---|---|---|---|---|
| `aplay.rbf` before (committed 76ab9a9) | 2553 (88 %) | 11 | setup +0.19 / hold +0.82; +1.99 / +0.14 | +6.7 | +34.0 |
| `aplay.rbf` now | **2737 (94 %)** | **10** | setup +0.19 / hold +0.82; +1.99 / +0.14 (SLRD) | +6.1 | +34.4 |
| `aplay30.rbf` (new, 30 MHz, no PLL) | 2730 (94 %) | 10 | SLRD +8.6 / +6.1; +12.1 / +2.5 (at 30 MHz) | | |
| `aplay_ps19350/18980/18600.rbf` (new) | as `aplay.rbf` | 10 | table in section 7 | | |
| `aplay_si.rbf` | **does not fit** (292 of 291 LABs, even without the bars / frame-counter patterns and the tone) | | | | |

All images that fit pass both lint gates (seed 1). Audio went from a 2-M4K IFCLK FIFO + per-sample
timeline logic to samples in the video slots (32 bytes each, read through the slot RAM's port in
blanking) + a 1-M4K LLC -> BIT_CLK FIFO: one M4K less; LEs rose with the review fixes (pad gating,
PA3 clearing, PLL-lock hold-off), the copy/fill logic and an `fx2_out_rd` fix.

Simulation (`fpga/sim/run_aplay.sh`, all four runs pass): 4 PAL frames of line records for every TL
with their audio; 2444 lines played (55 content lines shown), 77 underrun, 12 early, 44 late; audio
7508 samples played at a constant sample-to-frame offset (A/V lock), 268 silent frames = 273 fill
samples (the FIFO latency accounts for the difference), 0 empty-FIFO frames; plus the SAA7113 VPO
contention check, pad release with LLC / BIT_CLK stopped, PA3 clearing reg 20, reg 29 b3.
**Bug found by the status-IN run and fixed in `fx2_out_rd.v`**: a bus release requested exactly at
a packet end skipped the packet count and the endpoint switch (EP2/EP6 order lost); now the finished
packet is accounted first.


## 9. Hardware results (2026-12-18, 700-USB, fw 0.3 without the LED engine; raw output `build/hw-tests-2026-12-18-r2/` 10-16)

Set-up: `fw-fpga-load aplay.rbf` (IFCLK 48 MHz, PRST# held), SAA7113 `4a 11 = 04` read back 04, ADV7179
reset by `enc-rst` low/high, `54 00 01 10 00 08 00`, `07 08`, `08 00`, `09 cb 8a 09 2a` (read back), then
`f0 04 00`, `20 00`, `21 xx`, `20 02` (the tool's interlock read SAA 0x11 first: "aplay runs", allowed),
TR0 toggle `07 88` / `07 08`. Captured on the 500 with the vendor path (`MarvinCaptureCLI -i composite /
svideo --capture`), YUY2 720 x 576 analysed per pixel.

- **Colour bars (21 = 01): correct.** Y/Cb/Cr per bar on three rows: 175/128/127, 159/44/141, 131/156/44,
  114/72/58, 89/184/197, 72/100/211, 44/211/113, 26/128/128 (sent 180/128/128 ... 16/128/128: chroma
  exact, luma through the composite path ~0.9x + 11). 252 frames, 0 errors.
- **Luma ramp (21 = 02, S-Video): monotonic** (0 negative steps over 84 blocks of 8 pixels, steps 1.7-2.6,
  27 -> 222.5), Cb = Cr = 128: **the pixel-bus bit order P0-P7 is right (E7 settled).**
- **Frame counter (21 = 03):** counts +1 per captured frame, the same value on both fields of each frame
  (capture frames = aplay frames); the white flash every 50 frames exactly (frames 31 and 81); the field
  band shows F = 0 lines on the even capture rows (F = 0 = top field); the moving bar steps 8 pixels/frame.
- Turn-off per section 6: `20 00`, latch, status byte 1 = 00 (PIXOE 0).
- **SLRD sweep (pad-only stream, `MarvinFpgaTool fw-aplay-out --alt 2 --pa3-low --fill pad --secs 10`):
  every image works**, with 0 framing errors and the FPGA's OUT packet count equal to the host's:

  | Image | lead | host rate | packets (host = FPGA) |
  |---|---|---|---|
  | `aplay.rbf` (19723) | 1.11 ns | 40.80 MB/s | 796,896 |
  | `aplay_ps19350` | 1.48 ns | 40.49 MB/s | 790,880 |
  | `aplay_ps18980` | 1.85 ns | 40.51 MB/s | 791,328 |
  | `aplay_ps18600` | 2.23 ns | 40.69 MB/s | 794,688 |
  | `aplay30` (30 MHz, no PLL) | - | 29.31 MB/s | 572,512 |

  The working range covers the whole sweep (1.11-2.23 ns lead), so its edges were not found; the middle
  of the tested range is ~19160 (1.67 ns lead). The PLL locks at 48 MHz (reg 29 = 08). **40.8 MB/s of OUT
  data** at 48 MHz: the image reads faster than any playout needs (PAL lines ~22 MB/s). `aplay30` is
  listed in the manifest as design 3, so the core's per-design table loads it at 48 MHz; the tool now
  loads `*30.rbf` at 30 MHz (a core fix: an IFCLK per image, not per design).
- **Real stream (`fw-aplay-out --fill lines --ctrl 12`, RUN + PIXOE + AC-link):** host lines (luma ramp,
  red and blue bands, a bar moving 6 pixels/frame) + a 1 kHz tone (L = R, -12 dBFS) at 21.1 MB/s for
  22 s: 343,694 lines played, **0 underrun / early / late while the host was sending**, audio FIFO 3-6
  samples, audio empty 0; at the end 992 underruns + 140 late (the host had stopped), packets equal
  (906,816), no framing error. The 500 captured the picture as sent (bands, ramp 27 -> 223, bar steps 6)
  and the tone at **exactly 1000.00 Hz with no dropout in 8 s** (1 ms windows). The right audio channel
  arrives silent at the 500 (also with acap): cabling/board, not aplay (board-unknowns.md 8).
- AC'97 set-up through 26-28 (AC-link on with 20 = 10 first): codec ready (29 = 0a), 0x2a = 0000, 0x18 =
  0808, 0x02 = 0000 read back; 0x7c/0x7e read ffff (vendor ID not readable this way, or the read path).
- Not yet: NTSC, the status-IN variant, a long run, an off-speed reference.

**Round 3 (2026-12-18, fw 0.4; raw output `build/hw-tests-2026-12-18-r3/` 11-12): right channel.**
No register or stream returns what the image puts on SDATA_OUT, so slot 4 could not be read back
directly (acap was not used on the 500: being rebuilt). Checked instead: the HDL sends the tone and
host samples with **slot 3 and 4 valid tags both = pv and sr = sl** for the tone (`aplay_audio.v`); the
700's codec registers after a power cycle are at their reset values (02/04/06 = 8000, 18 = 8808, 26 = 000f,
28 = 0601, 2c/32 = bb80) and **L/R are symmetric**; writes read back per channel (02 := 001f -> 001f,
1f00 -> 1f00). Nothing on the 700 side points to the right channel. Still open: the cable / the 500's
input (owner), or a capture of the 700's codec output with something else.

**Round 4 (2026-12-18, after the owner swapped the two audio cables L/R; raw output
`build/hw-tests-2026-12-18-r4/` 03-08): the right channel is the 700's right output, not aplay and not the
500.** The host tone was made distinct per channel (scratch build of `fw-aplay-out --fill lines`: L 1 kHz,
R 2 kHz, -12 dBFS), codec 02/04 := 0000, 18 := 0808 in one process (`fw-script`; with fw 0.4 every tool
run raises PA3 and so drops 20 b4, which made a separate-process codec write fail with 29 b1 = 0). Played
26 s, packets equal (1,072,352), 0 framing errors; captured 12 s on the 500 with the vendor path
(`fx2-restore-vendor`, then `MarvinCaptureCLI -i composite`): **500 R = 1 kHz at -23.7 dBFS RMS (the
700's L output), 500 L = silence (-83.8 dBFS, no 2 kHz above the noise)**, no dropout in 10 ms windows;
ffmpeg astats agrees. Before the swap 500 L carried the signal and 500 R was silent, so the silent side
followed the swap: **both 500 inputs work; the 700's right output path is dead.** The vendor reference
says the same: the 700 back on the vendor firmware (`fx2-restore-vendor`) playing an AVI with L 1 kHz / R
2 kHz through `MarvinPlayoutAnalog` gave the identical capture (500 R 1 kHz -24.1 dBFS, 500 L silent), so
our image is cleared. Left for the owner: the 700's R line-out (codec pin / jack / board trace), or the
cable if that same cable stayed on the 700's R jack through the swap. The codec's PC-beep register (0a)
does not take writes (0300 reads back 0000), so the codec cannot generate a test signal by itself.

**Round 12 (2026-12-18): not run.** The aplay check with pads 57 / 61 at 4 mA (10 gated codec starts on the
Deluxe, bars + tone captured on the 500, channel mapping) was planned but the round was stopped early
(the drive settings will change again; acap-image.md section 12, round 12). Still open on hardware.
