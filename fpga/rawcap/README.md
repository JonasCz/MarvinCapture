# rawcap: raw SAA7113 ADC capture design (700-USB)

Our own FPGA design for the EP1C3T144C8 on the 700-USB. The SAA7113 is set to bypass mode (VIPB = 1),
so its ADC samples come out on the VPO bus. The design streams them, plus AC'97 line-in audio, to the
host on EP 0x82 (alt 3). The host program is `MarvinRawCapture` ([docs/reference/rawcap.md](../../docs/reference/rawcap.md)),
and the pin map is [docs/handoff/fpga-own-design.md](../../docs/handoff/fpga-own-design.md).

Build: `fpga/rawcap/build.sh`. It runs Quartus II 11.0 in the OrbStack VM `re` and writes
`out/rawcap.rbf` (78,422 bytes). Copy that file to `firmware/fpga-rawcap.bin`. Lint it before loading
it on a board (fpga-own-design.md section 3):

```
python3 scripts/re/lint_rbf.py fpga/rawcap/out/rawcap.rbf --allow 1,2,3,4,5,6,7,144,127,128,130,131,132,57,61 --od 143
```

Only these pads may drive: FD 1-7/144, 127/128/130-132, 57, 61, and 143 (open drain).

**Pin map caveat (2026-12-17).** rawcap's port names follow the old map. The owner re-measured the FX2
control pads: 130 is PKTEND (FX2 PA6), 131 is FIFOADR0 (PA4), 133 is SLOE (PA2), and 132 is
FIFOADR1 (PA5, inferred). The image built from this tree drives `fifoadr` = 00 on 130/131 and `sloe` = 0
on 132, so PKTEND and FIFOADR0 are held low and FIFOADR1 stays low: EP2, correct by luck. SLOE (133)
is not driven and floats (the FX2 reads it as inactive in practice). `fpga/common/marvin700_pins.qsf` now
has the corrected map, so a rebuild of rawcap from the current tree would put `sloe` on 133 and
`fifoadr` on 131/132; revisit rawcap's ports (add `pktend`) before rebuilding it.

Resources (v1): 1,663 of 2,910 LEs and 11 of 13 M4K blocks. Timing is met at 30 MHz IFCLK and
27 MHz LLC with the I/O delays in `rawcap.sdc` (worst setup slack 9.0 ns, hold slack 0.8 ns).

## Data path

- **LLC domain (27 MHz):** VPO goes through IOE input registers. Two consecutive bytes make one
  18-bit word, written into an 18 x 2048 dual-clock FIFO (one word per LLC/2 = 13.5 MHz). When the
  FIFO is nearly full, pairs are dropped and counted, and a marker word `{2'b10, count}` follows
  once there is room again. `vt`, the pair counter, is the time base: it is gray-coded and sent to
  the AC'97 domain for audio time stamps.
- **IFCLK domain (30 MHz):**
  1. The FIFO words are split into samples. Both bytes are kept, or one of them (decimate).
  2. Each sample is reduced to 8, 7 or 6 bits, by truncating or by rounding to nearest with
     saturation.
  3. The samples are packed MSB-first into a continuous bit stream.
  4. The packetizer writes whole 512-byte packets into the FX2 slave FIFO (EP2, FIFOADR 00). A
     packet starts only when the selected "full" flag is clear (default FLAGB, active-high). After
     each packet it waits 8 cycles for the flag to update.
- **BIT_CLK domain (12.288 MHz):** an AC'97 controller. SYNC and SDATA_OUT change on the rising edge,
  and SDATA_IN is sampled on the falling edge. It handles one register command per request (slots 1
  and 2) and takes PCM from slots 3/4 (top 16 bits). Every 125 frames it writes a time-stamp entry
  into a 33 x 256 FIFO.

FD is driven only while a stream is enabled. SLRD and SLOE are held inactive (low), and PKTEND (129)
is never driven. Measured on the 700-USB: 27.6 MB/s sustained (S-Video, 8 bits, both bytes, plus
audio) for 60 s with no drops, through a USB hub.

## Packet format (EP 0x82, 512 bytes)

| Bytes | Video packet | Audio packet |
|---|---|---|
| 0 | `'V'` (0x56) | `'A'` (0x41) |
| 1 | bits 5:0 format (register 03); 0x40 = samples dropped since the last video header; 0x80 = audio overflow | same |
| 2-5 | sequence number, u32 LE, shared by both packet types, 0 at stream start | same |
| 6-7 | u16 LE: sample pairs dropped since the last video header (0xffff = that many or more) | 125 (frames) |
| 8-511 | 504 bytes of packed samples: 504 / 576 / 672 samples at 8 / 7 / 6 bits | u32 LE time stamp (value of `vt` at the first frame), then 125 x (s16 LE left, s16 LE right) |

**Bit packing:** the samples form an MSB-first bit stream. At 6 bits, samples a b c d become
`aaaaaabb bbbbcccc ccdddddd`. Because 504 bytes always hold a whole number of samples, every packet
starts on a sample boundary.

**Pair phase:** the two bytes of a pair are two consecutive LLC cycles. In S-Video mode they are Y
and C. Which one comes first is fixed for a stream but set when the stream starts: the host tells
them apart (Y has the sync tips).

## Registers (I2C slave 0xf0; first byte written = register pointer, auto-increment)

| Reg | R/W | Meaning |
|---|---|---|
| 00 | R | design id 0x52 (`'R'`) |
| 01 | R | version (1) |
| 02 | RW | control: b0 video, b1 audio, b2 test pattern (an LLC-rate byte counter instead of VPO). 0 = stopped; FD is tri-stated |
| 03 | RW | format: b1:0 depth (0 = 8, 1 = 7, 2 = 6 bits), b2 round, b3 decimate, b4 keep the 2nd byte. Write only while stopped |
| 04 | RW | FX2: b1:0 "full" flag (0 = B, 1 = A, 2 = C), b2 flag active-low, b3 strobes active-low |
| 05 | R | b0-b3 FLAGA..FLAGD, b4 audio stream misaligned, b5 audio overflow, b6 LLC running, b7 BIT_CLK running |
| 06 | R | b0 codec ready, b1 AC'97 command busy |
| 08 / 09 / 0a | RW | AC'97 register index / data low / data high |
| 0b | W | b0 write, b1 read (one command; poll 06 b1) |
| 0c / 0d | R | AC'97 read result |
| 10-13 | R | pairs dropped since start (u32 LE) |
| 14-17 | R | packets sent (u32 LE) |
| 18 / 19 | R | video FIFO fill in words (high / low) |

The codec's RESET# is driven by the FX2 (config opcodes 03/04 0xf2), not by the design.
