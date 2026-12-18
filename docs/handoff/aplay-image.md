# The analog playout image "aplay" (phase 5, 700/710 only)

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
- Plays **host audio** over the AC-link (EMP202, slots 3/4, 48 kHz) from records carrying the index
  of their first sample; played, padded with silence or discarded against a running sample counter
  that starts with the video timeline, so A/V sync survives underruns without the host.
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
| 57 | AC SDATA_OUT | yes, 0 while the AC-link is off (reg 20 b4) | driven by rawcap too (proven) |
| 61 | AC SYNC | yes, 0 while the AC-link is off | driven by rawcap too (proven) |
| 143 | SDA | open drain | as every image |
| **47-53, 55** | **ADV7179 P0-P7 = SAA7113 VPO** | **NEW: only while reg 20 b1 (PIXOE) = 1; powers up 0** (output enable from a register in the LLC domain, cleared by the power-on reset and whenever streams/the image are reset) | **Needs an independent review before the first load.** The SAA7113 drives the same net: the host must tri-state its VPO first (`01 4a 02 11 04`, i.e. register 0x11 = 0x04) and keep LLC running. Two outputs on one net = contention (47 ohm series packs RN5/RN6 limit the current, but do not rely on it) |

Inputs: 16 IFCLK, 17 LLC, 93 BIT_CLK, 59 SDATA_IN, 139-141 FLAGA-C, 134 PA3, 142 SCL (**input only,
forever**). Pad 124 (FLAGD = INTA#) is not used. Everything else is reserved as tri-stated input.
Lint (`fpga/aplay/build.sh` runs it): default image `--allow 127,128,130,131,132,133,57,61,47,48,49,
50,51,52,53,55 --od 143 --tristate 47,48,49,50,51,52,53,55`; `aplay_si` adds FD (1-7, 144) to
`--allow` and `--tristate`. **New pads against the allow-lists so far: 47-53, 55 (pixel bus); 57/61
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
| 1 | video line | u32 LE **TL** (timeline line number, 3.3), then the line's bytes Cb0 Y0 Cr0 Y1 Cb1 ... (1440 for a full line). Fewer bytes: the rest of the line is black; more: the extra bytes are discarded. Bytes 0x00 / 0xFF (BT.656 timing codes) are clipped to 0x01 / 0xFE. Length < 4: ignored |
| 2 | audio | u32 LE **first-sample index** (3.4), then k stereo samples, each s16 LE left, s16 LE right; k = (length - 4) / 4 (a remainder is discarded). Up to 1022 samples per record. Length < 4: ignored |
| 3-15 | reserved | ignored (read and discarded) |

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
- **Queued lines with tag < TL are late and are dropped at any time** (one per LLC clock, also in
  blanking and in non-content lines, so a backlog after a host stall never blocks the lines behind
  it; counted). At the start (EAV) of each content line: a queued line with **tag = TL** is played
  (counted) and the previous line's slot is freed; else a queued line means **early** (it waits; the
  last line is repeated, counted as "early"); no queued line = **underrun** (the last line is
  repeated, counted; black if no line was ever shown).
- The queue is **3 line slots** (9 M4K): one holds the line on screen (for repeats), two wait. The
  slots are not a ring: the writer takes any free slot and the player picks by tag (a ring
  deadlocked when late drops emptied the queue onto the slot on screen; found in simulation). The
  host keeps the OUT stream fed in timeline order; early lines in the queue block the stream (by
  design: "early lines wait").
- **Records before RUN = 1 are discarded** (video and audio): set RUN first, then send.
- Source register 21 b2:0 replaces the output by a test pattern; the player keeps running (lines are
  consumed and counted as usual).

### 3.4 Audio timeline

- **S** counts AC'97 frames (48 kHz) from the run start: S = 0 is the first AC-link frame that
  starts after TL 0 begins (0.2-21 us later). The codec must run at a fixed 48 kHz (AC'97 0x2A
  VRA = 0) so every frame takes one sample; reg 20 b5 instead honours the codec's SLOTREQ bits
  (VRA on: S counts only frames in which the codec takes a sample) **(guess: untested)**.
- Per frame: the next queued sample has index N (record index + position). **N < S**: late, discarded
  (counted); **N = S**: played; **N > S**: silence this frame (counted), the sample waits; **no
  sample queued**: silence (counted). So a record that arrives after its time is cut, not shifted, and
  an underrun never moves the audio against the video.
- Audio FIFO: 256 x 33 bit (2 M4K: 255 samples = 5.3 ms). An audio record waits in the OUT stream
  while the FIFO is full, and **the lines behind it wait too**. So the host must send audio in
  timeline order with the video, in small records (the bench: 192 samples, each sent just before the
  first line that plays after its first sample). A record far ahead (the first bench version sent
  960 samples per record) stalls the video until the audio has played down, and the lines arrive
  late. The S counter is 24 bits (5.8 min), indices compared modulo 2^24.

## 4. Registers (I2C 0xf0; 00-1f common, stream-format.md section 4)

| Reg | R/W | Meaning (power-up value) |
|---|---|---|
| 20 | RW | control (0x00): b0 RUN (start the timeline at the next frame; 0 = stop, queued lines and audio flushed), b1 PIXOE (drive the pixel bus, pads 47-53/55), b2 NTSC (0 = PAL), b3 STATIN (status IN stream, see 5), b4 AC-link on (SYNC/SDATA_OUT; 0 = both held low), b5 honour SLOTREQ |
| 21 | RW | sources (0x00): b2:0 video: 0 host lines, 1 75 % bars, 2 luma ramp (Y 16..235 over 720 pixels, Cb = Cr = 128), 3 frame counter + flash, 4-7 black. b5:4 audio: 0 host, 1 1 kHz tone (-12 dBFS square), 2 beep (1 kHz) during flash frames, 3 silence |
| 22 | RW | FX2 OUT (0x00): b0 EP2 only, b2:1 empty flag (0 FLAGC, 1 FLAGA, 2 FLAGB), b3 empty flag active-low |
| 23 | RW | chunk length in packets minus 1 (31) |
| 24 | RW | status IN (0x03): b1:0 FIFOADR of the IN endpoint (3 = EP8: needs a firmware layout with an IN FIFO, see 5) |
| 25 | W | commands (self-clearing): b0 reset the OUT parser (clears the framing error; next seq8 = 0; queued lines/audio flushed), b1 latch the status block (40-6f), b2 start the AC'97 command in 26-28 |
| 26 | RW | AC'97 command: b6:0 codec register, b7 1 = read |
| 27, 28 | RW | AC'97 write data, low / high byte |
| 29 | R | b0 AC'97 command busy, b1 codec ready (SDATA_IN slot 0 b15), b2 status latch busy |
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
| 12-15 | lines played |
| 16-19 | lines repeated: queue empty (underrun) |
| 20-23 | lines repeated: a queued line early |
| 24-27 | lines dropped late |
| 28-31 | audio frames of silence while playing (underrun or early) |
| 32-35 | audio samples discarded late |
| 36-39 | records parsed |
| 40-43 | OUT packets (512 bytes) read from the FX2 |
| 44-45 | audio FIFO fill (33-bit words, as the writer sees it) |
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

`src/engine/pin_aplay.{c,h}`: builds the OUT byte stream (records, seq8, pads to the chunk end,
chunk alternation EP2/EP6), timeline helpers (frame/field/line -> TL, content windows), status-block
decoding; `tests/engine/test_pin_aplay.c` round-trips it through a C model of the FPGA parser
(`rec_out` + the chunk merge + the record dispatcher, as in 3.2).

Host set-up for a first test (no host stream needed): ADV7179 reset (`03 54`, `04 54`, 50 ms), MR0-4
and TR0 per [analog-playout-re.md](analog-playout-re.md) section 6 with **TR0 = 0x08** (subordinate
Mode 0, BLANK input off) and MR1 = 0x10 (DACs on), FSC per standard, TR07 toggle; SAA7113 free-running
with VPO off (`0x11 = 0x04`; vendor render start: RMW 0x08 |= 0x04); then reg 21 = 0x01 (bars),
reg 20 = 0x02 (PIXOE) [+ 0x04 for NTSC]; then the TR07 toggle once more. AC'97 (reg 20 b4 = 1):
codec reset release (FX2 PD3), 0x2A = 0 (VRA off), 0x18 = 0x0808 (PCM out unmuted), 0x02 master.

## 7. Untested, needs the hardware

- PIXOE / pixel pads (review first), P0-P7 order (E7: source 2, the luma ramp), ADV7179 RESET on PD1
  (E4), whether the ADV7179 takes our EAV/SAV with TR0 = 0x08, field order and which field is the
  top one; the pixel-bus timing (launched on the falling LLC edge against the ADV7179's 3.5 / 4 ns
  setup / hold: about half a period of margin, board skew between the two LLC loads unknown).
- **SLRD at 48 MHz** (section 8): the FX2 data sheet leaves a 2.13 ns window (tSRD 18.7 ns, tRDH 0
  with the FX2 sourcing IFCLK). Met by launching SLRD from a PLL copy of IFCLK that leads it by
  1.11 ns (`SLRD_PS` = "19723"), but only with +0.19 ns (slow model setup) / +0.14 ns (fast model
  hold) and **board trace delays not modelled**. Plan for the first hardware run: if bytes go
  missing or double (framing errors with a known-good stream), rebuild with other `SLRD_PS` values
  (each 0.5 ns step moves setup and hold slack by 0.5 ns in opposite directions) and keep the middle
  of the working range. At 30 MHz the window is 14.6 ns wide, but the PLL is compiled for a 48 MHz
  input: a 30 MHz image needs `INCLK_PS` = 33333 and its own `SLRD_PS`.
- FIFOADR switch mid-packet between the two OUT FIFOs only happens with the status-IN variant
  (a partly read packet stays in its FIFO: (guess) from the TRM's FIFO model).
- AC-link PCM out, 48 kHz fixed rate, SLOTREQ handling (reg 20 b5, guess), the codec start-up sequence;
  S = 0 alignment with TL 0 (simulated: within one AC'97 frame).
- The SAA7113 must keep LLC running in free-run with VPO off: if LLC stops, the pixel bus and the
  timeline stop (the output enable stays as it was).

## 8. Results (2026-12-18, no hardware)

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
