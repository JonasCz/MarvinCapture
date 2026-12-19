# pinmon: pin monitor / logic analyser image (design id 0xD)

The first own image for the 500-USB, and a tool for the 700: it watches every user pad of the
EP1C3T144 except the FX2 write side, and drives nothing else. Plan:
[own-bitstreams-plan.md](../../docs/handoff/own-bitstreams-plan.md) phase 0; stream format and common
registers: [stream-format.md](../../docs/handoff/stream-format.md); pin map:
[fpga-own-design.md](../../docs/handoff/fpga-own-design.md).

## Safety

Driven pads, and nothing else: **FD 144, 1-7** (only while streams are enabled), **127 SLRD, 128 SLWR,
130 PKTEND, 131 FIFOADR0, 132 FIFOADR1, 133 SLOE**, **143 SDA** (open drain: driven low or released).
These are the six FX2 control pads the vendor capture image drives. SCL (142) is an input. All other
pads are plain inputs (no IOE register, no pull-up in `pinmon.rbf`), unused ones are reserved as
tri-stated inputs. FLAGD/INTA# (124), PCI PAR (129; earlier taken for FX2 PA1/INT1#), PA3 (134), the shared video bus
(47-62) and every PCI pad are only read.

**FX2 control pads, corrected 2026-12-17.** The owner re-measured (visible traces, 700): FPGA 130 ->
FX2 39 (PA6/PKTEND), FX2 37 (PA4/FIFOADR0) -> FPGA 131, FX2 35 (PA2/SLOE) -> FPGA 133. Inferred from
that and the vendor capture image (which drives 127, 128, 130-133): 132 = PA5/FIFOADR1 (FX2 38) and
129 = PA1/INT1# (FX2 34). The old map (130 FIFOADR0, 131 FIFOADR1, 132 SLOE, 129 PKTEND) explains the
failed EP6 tests: 131 high selected EP4 (disabled in alt 3, packets swallowed), 130 high only pulsed
PKTEND (no effect on full packets), and SLOE floated. `fpga/common/marvin700_pins.qsf` has the
corrected map.

- SLRD, SLOE and PKTEND are always 0 (inactive; there is no polarity option, so SLOE can never be asserted
  while FD drives). SLWR is active-high and pulses only while streams are enabled.
- FIFOADR is 00 or 10. It changes one IFCLK after the last SLWR of a packet (FX2 hold time tFAH) and
  at least 5 IFCLK before the next SLWR (setup tSFA); the simulation model checks both.
- Drive: FD and strobes 24 mA (slow slew), SDA 4 mA slow: the per-image table `scripts/re/drive-table.txt`, lint `--drive pinmon` (crosstalk-audit.md section 8). Phase 0 finding behind the 24 mA on FD / FIFO: `CURRENT_STRENGTH_NEW "MINIMUM CURRENT"` (4 mA)
  broke the FX2 side on the 500 and the 700: on FD (crc 3d43bf74) the FX2 read every byte as 0x00
  while SLWR and the flags worked; with only FD at 24 mA (crc a74165db) EP2 worked (10.45 MB/s, 205,952
  packets, 0 CRC errors) but every EP6 packet vanished, consistent with FIFOADR not reaching its levels.
  The cause is not understood (fit report and bitstream show the pins as enabled outputs). FD has no
  output-enable register (OE is static while streaming).
- Registers power up 0 (`ALLOW_POWER_UP_DONT_CARE OFF`, to be kept in every own image) and a power-on
  reset holds everything for 16 IFCLK.
- The I2C slave gives up a transfer (goes idle, releases SDA) when SCL has not changed for 50 ms.

**Streams run only in alt setting 3.** Register 04 b0 enables them, but only while FX2 PA3 (pin 134,
synchronised) is low: the vendor firmware sets PA3 = 1 in alt 0 and on every SET_CONFIGURATION, and 0
in alt 3. When PA3 goes high the streams stop within 3 IFCLK: the packet in progress is aborted, FD is
tri-stated, SLWR stays low, the record FIFOs are flushed and the sequence numbers restart (a new stream
session, as when b0 is cleared); b0 keeps its value, and register 06 b5 shows PA3. So an image left
streaming can never strobe SLWR into the alt-0 (bitstream) OUT FIFO. The host should still set b0 only
in alt 3 and clear it before changing the alt setting. The snapshot over I2C works in every alt setting.

**Pull-up variant:** `build.sh pu` builds `out/pinmon_pu.rbf`, the same design with weak pull-ups on 42
of the 43 PCI pads (`pinmon_pullups.qsf`, generated). Comparing PCI levels between the two images tells
floating lines (they follow the pull-up) from driven or pulled ones. Pad 109 (AD22) has no pull-up in
the variant: the lint's reference set counts a routing-multiplexer bit (F:900:82, which unrelated routes
set in some builds) as part of pad 109's pull-up pattern, so a real pull-up there never classifies
exactly.

**FIFOADR experiments (2026-12-17), with the old pin map.** `pinmon.rbf` crc c5c6406c (130 =
"FIFOADR0", 131 = "FIFOADR1"): packets sent with 131 high vanished, the FX2 never reported full.
`pinmon_swap.rbf` crc 3eace62c (the two exchanged): packets sent with 130 high arrived on 0x82. Both
fit the corrected map above. Register 2c (FIFOADR override) stays in the design for tests;
`build.sh dbg` builds the same design as `out/pinmon_dbg.rbf`.

## Build and lint

`fpga/pinmon/build.sh [pu]` (Quartus II 11.0 in the OrbStack VM `re`, as rawcap) writes
`out/<image>.rbf` and the reports `out/<image>.*.rpt`, then runs the lint (bitstream classification and
the fit report's pin table); only on PASS it writes `out/<image>.rbf.lint`:

```
python3 scripts/re/lint_rbf.py fpga/pinmon/out/pinmon.rbf --allow 1,2,3,4,5,6,7,144,127,128,130,131,132,133 --od 143 --drive pinmon
python3 scripts/re/lint_rbf.py fpga/pinmon/out/pinmon_pu.rbf --allow 1,2,3,4,5,6,7,144,127,128,130,131,132,133 --od 143 --drive pinmon \
    --pullup 67,68,69,70,71,72,73,74,75,76,77,78,79,82,83,84,85,91,94,96,97,98,99,100,103,104,105,106,107,108,110,111,112,113,114,119,120,121,122,123,125,126
```

Results (seed 9, corrected FX2 pin map): `PASS: pinmon.rbf (100 pads classified, fit report checked;
allow 1,2,3,4,5,6,7,127,128,130,131,132,133,144, od 143, ...)` (crc e90864b1) and `PASS: pinmon_pu.rbf (...)`
(crc bd41949a).

**What it takes to pass.** `solve_coded.py classify` knows each pad by ~20 configuration bits learnt
from coded reference designs, and the lint wants an exact match. Some of those bits are routing
multiplexers next to the IOE that the reference designs only ever set in one mode (registered input,
bidir with IOE registers, pull-up). A dense design with 86-87 inputs uses such multiplexers for ordinary
routes, so pads that are plain inputs (every output-driver and "not a pure input" bit at its input
value) came out as "no exact match" on 1-2 bits:

- With the first synchroniser stage in the IOE input registers (FAST_INPUT_REGISTER): pads 50, 77, 78,
  126 failed. So the monitored pads are plain inputs and both synchroniser stages are in LEs.
- With free placement: 3-6 of the pads 50, 52, 100, 104, 106, 109, 120, 126, 133 failed, depending on
  the fitter seed (18 seeds tried).
- `s1[i]` (first stage) is placed in the LAB next to its pad (`pinmon_pads.qsf`, generated by
  `gen_pads.py`, with two exceptions in `S1_LOC`), and the 84 single-destination pad nets have fixed
  routes (`pinmon_routes.rcf`, `ROUTING_BACK_ANNOTATION_FILE`). That leaves at most one or two pads
  whose bits are set by an unrelated core net routed past the IOE, depending on the seed.

`pinmon.qsf` sets SEED 9 (for the current design, seed 9 of 9, 12, 14, 15, 19 and 21-23 was clean, for both
images). **Any
change to the design can move routes again**: build.sh lints every build; if it fails, run
`fpga/pinmon/seed_search.sh [pu] SEED...` (parallel fits on the Linux build host, prints the pads the bitstream gate
would reject per seed), set a clean seed, and rebuild both images. Do not loosen the lint.

## Resources and timing (v1)

Quartus II 11.0, EP1C3T144C8, seed 9:

| | Used |
|---|---|
| Logic elements | 2,858 / 2,910 (98 %) |
| Registers | 1,763 |
| M4K | 13 / 13: trace 8 (2 x 512 x 36), snapshot pages 1, edge counters 1, monitor FIFO 1, test FIFO 2 |
| Global clocks | 4: IFCLK, LLC, BIT_CLK, PCI clock |

Timing (TimeQuest, slow model, drive table of 2026-12-19 not re-timed here): setup slack IFCLK 6.98 ns, LLC 33.6, PCI clock
30.8, BIT_CLK 80.0 ns; hold slack >= 0.86 ns everywhere. The clock domains meet
only through synchronisers (set_clock_groups -asynchronous). The monitored pads are asynchronous inputs
(not constrained); FLAGA-C have the FX2 input delays, FD/SLWR/FIFOADR the FX2 output delays
(`pinmon.sdc`).

Simulation: `fpga/sim/run.sh` (tb_pinmon: snapshots, frequencies, trace, the I2C copy, test records, the
PA3 interlock aborting a packet mid-stream and a second stream session after it).

## Streams

| Stream | Type | FIFO | Records |
|---|---|---|---|
| 0 | 6 monitor | 512 bytes (1 M4K) | type 1 snapshot (every 1 ms, if register 20 b0), type 2 trace chunk |
| 1 | 7 test | 1024 bytes (2 M4K) | type 1 test record (stream-format.md section 3), on when register 04 b1 |

Packets: stream-format.md section 2, design id 0xD (byte 1 = 0xD1). Use test records of at most
about 500 bytes for rate tests (register 07 <= 120): a record needs room for all of it in the
1024-byte FIFO, so 1 KB records only go in when the FIFO is nearly empty. Simulated: 28.8 MB/s of
payload with 124-byte records (the ceiling: 500 bytes per 512 + 8 IFCLK).

## Records (all values little-endian)

### Snapshot: stream 0, record type 1, payload 113 bytes

The same 113 bytes are readable over I2C at 0x40-0xb0 (below).

| Offset | Size | Field |
|---|---|---|
| 0 | u32 | uptime: IFCLK cycles since configuration when the snapshot started (register 14-17 time base) |
| 4 | u16 | snapshot number (+1 per ms, wraps; counts also while streams are off) |
| 6 | u8 | trace status: b0 armed (recording, waiting for the trigger), b1 triggered (recording the rest), b2 done, b3 records pending/being sent |
| 7 | u8 | pad index of frequency meter 3 (register 21) |
| 8 | 11 bytes | levels: bit i of byte i/8 (LSB first) = synchronised level of pad index i; bits 86, 87 = 0 |
| 19 | 4 x u16 | frequency meters, edges per 10 ms gate (the last complete gate): [0] LLC (pin 17) / 8, [1] BIT_CLK (pin 93) / 8, [2] PCI clock (pin 92) / 8, [3] the selected pad (rising edges, not divided). Saturate at 65535. **f = n x 800 Hz** for [0]-[2], **f = n x 100 Hz** for [3] |
| 27 | 86 x u8 | edge counters, pad index order: both edges, wrapping (see below) |

The trace status bits and the snapshot fields are sampled while the snapshot is written (about 120
IFCLK); the counters are sampled in index order within 86 IFCLK.

**Edge counters:** 8-bit counters kept in an M4K and updated by a scan that visits each pad every
86 IFCLK (2.9 us). Between visits a pad counts its edges in a 2-bit saturating counter, so the
count is exact while a pad has at most 3 edges per 2.9 us (toggle rates up to about 500 kHz, e.g.
I2C, FX2 GPIO, resets); faster pads count 3 per 2.9 us (about 1.03 M per s). Use frequency meter 3
for a fast pad. Activity between two snapshots = difference mod 256.

**Frequency meters:** each clock (LLC, BIT_CLK, PCI clock) is divided by 8 in its own domain; only
the divider's MSB crosses into IFCLK (2 flip-flops) and its rising edges are counted per gate of
300,000 IFCLK (10 ms of the FX2's 30 MHz). Expected: LLC 33,750 (27 MHz), BIT_CLK 15,360 (12.288
MHz), PCI 37,500 (30 MHz, it is IFCLK), all +-1. A dead clock reads 0. Meter 3 counts rising edges of
the synchronised level of the pad selected by register 21 (up to 15 MHz in theory; it saturates at
6.55 MHz per 10 ms).

### Trace chunk: stream 0, record type 2, payload 328 bytes (16 per capture)

| Offset | Size | Field |
|---|---|---|
| 0 | u16 | index of the first sample in this chunk: 0, 64, ..., 960 (0 = oldest sample of the capture) |
| 2 | u16 | trigger position: index of the trigger sample (= the pre-trigger count of the capture) |
| 4 | u8 | group (0-3) |
| 5 | u8 | capture number (register 29 after the capture completed) |
| 6 | u8 | divider: one sample every (n + 1) IFCLK |
| 7 | u8 | flags: b0 the capture was forced (register 28 b1) |
| 8 | 64 x 5 bytes | samples, 40-bit LE each: bit c = channel c of the group (0-35), bits 39-36 = 0 |

A capture is 1024 samples: `pre` samples before the trigger sample (index `pre`), the trigger sample,
and 1023 - `pre` after it. The trigger is taken only once `pre` samples have been recorded since the
arm, so all 1024 samples are from this capture. Channels are synchronised levels (2 IFCLK late,
same delay for all). The chunks are sent once when the capture completes (records wait for room in
the monitor FIFO, they are never dropped for lack of room; they are sent when streams are enabled,
also later), and again on command (register 28 b2). A chunk is written only when the monitor FIFO has room for it and
for a snapshot, so snapshots are never pushed out; at the snapshot rate the 16 chunks take about 16 ms. Arming or stopping while chunks are being sent
abandons the chunk in progress (it is not committed).

### Test record: stream 1, record type 1

stream-format.md section 3: u32 counter, then (counter + i) & 0xff. Length: register 07 (n = 1..255:
4n bytes; 0: 4 bytes). Rate: register 08 (0 = as fast as the FIFO takes them, never dropped; n = one
attempt every n us, dropped whole when there is no room, the counter value is then skipped).

## Registers (I2C 0xf0)

00-1f: common registers, stream-format.md section 4 (00 = 0x4D, 01 = 0x0D, 02 = 1, 03 = HDL revision 1).
Register 05 keeps only b1:0 (full flag: 0 FLAGB, 1 FLAGA, 2 FLAGC) and b4 (EP2 only); b2/b3 (flag and
strobe polarity) were removed and read 0: polarities are fixed active-high (measured with rawcap).
Register 04 b0 is effective only while PA3 (pin 134) is low (see Safety); register 06 b5 = PA3 now.
Registers 18-1b: packets sent to EP6 (u32, latched with 0x0c; EP2 = 0c-0f minus 18-1b), to compare
with what the host received on each endpoint.
Image registers (reset values in brackets):

| Reg | R/W | Meaning |
|---|---|---|
| 20 | RW | b0 snapshot records on the stream [1] |
| 21 | RW | frequency meter 3: pad index 0-86 [0]; larger values clamp to 86 |
| 22 | RW | trace group 0-3 [0] (taken at arm) |
| 23 | RW | trace divider: one sample every (n + 1) IFCLK [0 = 30 MHz] (taken at arm) |
| 24 | RW | trigger channel 0-35 within the group [0]; larger values clamp to 35 |
| 25 | RW | trigger mode [0]: 0 immediately (as soon as `pre` samples are in), 1 rising edge, 2 falling edge, 3 either edge, 4 level high, 5 level low, 6-7 never (use force) |
| 26, 27 | RW | pre-trigger samples, u16 LE, 0-1023 [512] (bits above 9 ignored; taken at arm) |
| 28 | W | command: b0 arm (start a new capture), b1 force the trigger (as soon as `pre` samples are in), b2 send the chunks of the completed capture again, b3 stop (disarm, drop pending chunks) |
| 28 | R | trace status (as snapshot offset 6) |
| 29 | R | capture number (+1 per completed capture) |
| 2a, 2b | R | ring address of the trigger sample, u16 LE (debug) |
| 2c | RW | FIFOADR debug override [0]: b0 = 1 forces the FIFOADR pins for every packet (no EP2/EP6 alternation; packets count as EP2 in 18-1b): b1 = FIFOADR0 (pin 131), b2 = FIFOADR1 (pin 132): 0x01 = EP2, 0x05 = EP6, 0x03 = EP4, 0x07 = EP8 (EP4/EP8 are disabled in alt 3). The pins follow it at once, also while streams are off (flags then show the selected FIFO). Change it only while streams are off |
| 30 | R | number of pads: 86 |
| 31 | R | snapshot length: 113 |
| 40-b0 | R | the latched snapshot (113 bytes, layout as the record payload) |

**Reading the snapshot over I2C** (works without streams, e.g. in alt 1): a pointer write of
exactly 0x40 latches the newest complete snapshot (three pages in an M4K: the one being written,
the newest complete one, the one I2C reads). Then read up to 113 bytes; reads continue from the
latched copy at any pointer 0x41-0xb0, so a second read starting at e.g. 0x7c (config opcode 02 reads
up to 60 bytes) returns the same snapshot. Snapshots are taken every 1 ms also while streams are off.

**Trace procedure:** set 22-27, write 28 = 0x01 (arm), enable streams (04 b0) at any time; when
status (28) b2 is set the 16 chunks are (or will be) on stream 0.

## Pads

86 monitored pads, index = position in this list (gen_pads.py, the single source; it also writes
`pinmon_pads.vh`, `pinmon_pads.qsf` and the testbench connections). "AD (order unknown)": one of the
26 unmapped PCI AD lines. Not monitored: the clock inputs 16 (IFCLK), 17, 92, 93 (frequency meters
instead) and the driven pads.

<!-- pads begin -->
| Index | Pin | Net |
|---|---|---|
| 0 | 10 |  |
| 1 | 11 |  |
| 2 | 12 |  |
| 3 | 25 |  |
| 4 | 26 |  |
| 5 | 27 |  |
| 6 | 28 |  |
| 7 | 31 |  |
| 8 | 32 |  |
| 9 | 33 |  |
| 10 | 34 |  |
| 11 | 35 |  |
| 12 | 36 |  |
| 13 | 37 |  |
| 14 | 38 |  |
| 15 | 39 |  |
| 16 | 40 |  |
| 17 | 41 |  |
| 18 | 42 |  |
| 19 | 47 | VPO3 |
| 20 | 48 | VPO2 |
| 21 | 49 | VPO4 |
| 22 | 50 | VPO1 |
| 23 | 51 | VPO5 |
| 24 | 52 | VPO0 |
| 25 | 53 | VPO6 |
| 26 | 54 | enc? |
| 27 | 55 | VPO7 |
| 28 | 56 | enc? |
| 29 | 57 | AC SDATA_OUT |
| 30 | 58 | ? |
| 31 | 59 | AC SDATA_IN |
| 32 | 60 | ? |
| 33 | 61 | AC SYNC |
| 34 | 62 | ? |
| 35 | 67 | AD0 |
| 36 | 68 | AD1 |
| 37 | 69 | AD (order unknown) |
| 38 | 70 | AD (order unknown) |
| 39 | 71 | AD (order unknown) |
| 40 | 72 | AD (order unknown) |
| 41 | 73 | AD (order unknown) |
| 42 | 74 | AD (order unknown) |
| 43 | 75 | C/BE3# |
| 44 | 76 | AD (order unknown) |
| 45 | 77 | AD (order unknown) |
| 46 | 78 | AD (order unknown) |
| 47 | 79 | AD (order unknown) |
| 48 | 82 | AD (order unknown) |
| 49 | 83 | AD (order unknown) |
| 50 | 84 | AD (order unknown) |
| 51 | 85 | AD15 |
| 52 | 91 | C/BE2# |
| 53 | 94 | C/BE1# |
| 54 | 96 | STOP# |
| 55 | 97 | DEVSEL# |
| 56 | 98 | TRDY# |
| 57 | 99 | IRDY# |
| 58 | 100 | FRAME# |
| 59 | 103 | AD (order unknown) |
| 60 | 104 | AD (order unknown) |
| 61 | 105 | AD (order unknown) |
| 62 | 106 | AD (order unknown) |
| 63 | 107 | AD (order unknown) |
| 64 | 108 | AD (order unknown) |
| 65 | 109 | AD22 |
| 66 | 110 | AD23 |
| 67 | 111 | C/BE0# |
| 68 | 112 | AD24 |
| 69 | 113 | AD (order unknown) |
| 70 | 114 | AD (order unknown) |
| 71 | 119 | AD (order unknown) |
| 72 | 120 | AD (order unknown) |
| 73 | 121 | AD (order unknown) |
| 74 | 122 | AD (order unknown) |
| 75 | 123 | AD (order unknown) |
| 76 | 124 | FLAGD/INTA# |
| 77 | 125 | GNT# |
| 78 | 126 | PAR? |
| 79 | 129 | PCI PAR (measured 2026-12-17; was taken for FX2 PA1/INT1#) |
| 80 | 134 | FX2 PA3 |
| 81 | 139 | FLAGC |
| 82 | 140 | FLAGB |
| 83 | 141 | FLAGA |
| 84 | 142 | SCL |
| 85 | 143 | SDA |

**Group 0** (bit = channel): 0: 142, 1: 143, 2: 35, 3: 134, 4: 124, 5: 129, 6: 141, 7: 140, 8: 139, 9: 52, 10: 50, 11: 48, 12: 47, 13: 49, 14: 51, 15: 53, 16: 55, 17: 54, 18: 56, 19: 58, 20: 60, 21: 62, 22: 57, 23: 59, 24: 61, 25: 10, 26: 11, 27: 12, 28: 25, 29: 26, 30: 27, 31: 28, 32: 31, 33: 32, 34: 33, 35: 34

**Group 1** (bit = channel): 0: 67, 1: 68, 2: 69, 3: 70, 4: 71, 5: 72, 6: 73, 7: 74, 8: 75, 9: 76, 10: 77, 11: 78, 12: 79, 13: 82, 14: 83, 15: 84, 16: 85, 17: 91, 18: 94, 19: 96, 20: 97, 21: 98, 22: 99, 23: 100, 24: 103, 25: 104, 26: 105, 27: 106, 28: 107, 29: 108, 30: 109, 31: 110, 32: 111, 33: 112, 34: 113, 35: 114

**Group 2** (bit = channel): 0: 119, 1: 120, 2: 121, 3: 122, 4: 123, 5: 125, 6: 126, 7: 100, 8: 99, 9: 98, 10: 97, 11: 96, 12: 111, 13: 94, 14: 91, 15: 75, 16: 124, 17: 35, 18: 36, 19: 37, 20: 38, 21: 39, 22: 40, 23: 41, 24: 42, 25: 142, 26: 143, 27: 60, 28: 134, 29: 129, 30: 141, 31: 140, 32: 139, 33: 54, 34: 56, 35: 58

**Group 3** (bit = channel): 0: 67, 1: 68, 2: 69, 3: 70, 4: 71, 5: 72, 6: 73, 7: 74, 8: 76, 9: 77, 10: 78, 11: 79, 12: 82, 13: 83, 14: 84, 15: 85, 16: 103, 17: 104, 18: 105, 19: 106, 20: 107, 21: 108, 22: 109, 23: 110, 24: 112, 25: 113, 26: 114, 27: 119, 28: 120, 29: 121, 30: 122, 31: 123, 32: 100, 33: 99, 34: 98, 35: 97

<!-- pads end -->
