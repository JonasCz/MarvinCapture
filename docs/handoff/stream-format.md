# Own FPGA images: USB stream format and common registers (format version 1)

Date: 2026-12-17. The contract between the common HDL (`fpga/common`) and the host
(`src/engine/pin_fpkt.*` for parsing, `src/core/pinnacle_fpkt.*` for USB). Plan: [own-bitstreams-plan.md](own-bitstreams-plan.md) section 2.
Applies to every own image (pinmon, dv, acap, aplay). Today the vendor FX2 firmware runs (a RAM-loaded
own firmware is being tried, [handoff-2026-12-17.md](handoff-2026-12-17.md) §8.7; its streaming layout
keeps EP2 + EP6 quad, so this format carries over), so all IN traffic uses
**alt setting 3: EP 0x82 (FX2 EP2) and EP 0x86 (FX2 EP6), both 512-byte quad-buffered AUTOIN**.

## 1. Two endpoints, one packet sequence (4 KB of FX2 buffer)

The FPGA writes whole 512-byte packets to **EP2 (FIFOADR 00) or EP6 (FIFOADR 10)**. It prefers
the endpoint it did not use last, but takes whichever FIFO has room: if the preferred one is full
and the other is not, the packet goes to the other. So both quad buffers are used (8 x 512 = 4 KB,
the FX2's whole endpoint RAM) and a stream never does worse than with one endpoint (if the
host's queue on one endpoint runs dry, packets still flow through the other).

The host keeps transfers queued on both endpoints. Packets of one stream arrive in sequence
order on each endpoint, so the host restores the order with a two-way merge by the per-stream
sequence number. A sequence number that neither endpoint delivers, once both have moved past
it, is lost and counted.

Why (measured reasoning, 2026-12-17): the FX2 holds committed AUTOIN packets until the host
controller polls, so this doubles the slack for gaps in polling (2 KB to 4 KB: 76 to 152 us at
27 MB/s, 205 to 410 us at 10 MB/s): as much as four more M4K blocks, at no FPGA RAM cost. It
does not let the host read less often: millisecond stalls of host software are covered by the
transfers it keeps queued, as before.

A packet starts only while the "full" flag of the addressed FIFO is clear (default FLAGB, active
high; quad buffers, so clear = at least one free 512-byte buffer), then all 512 bytes are written
on consecutive IFCLK cycles. FIFOADR changes one IFCLK after the last SLWR of a packet (FX2 hold
time tFAH) and stays stable for at least 5 IFCLK before the next SLWR (setup tSFA). After a FIFOADR
change or a packet the FPGA waits at least 4 IFCLK before it trusts the flag again. In alt 3 the flags belong to the FIFO that FIFOADR selects, so
the FPGA sees one endpoint's "full" at a time: after a packet it addresses the other endpoint,
waits, and writes there if it has room; otherwise it addresses the first one again, and so on,
until one has room. SLOE (pad 133) is driven constantly inactive (low). PKTEND (pad 130) is low in every
image except dv (revision 5): there, once the streams have been idle (no packet started for 0.55-1.1 ms,
nothing ready), it is pulsed once per endpoint that got a data packet since its last one, with the
endpoint's write side empty, so the FX2 sends a **zero-length packet** (needs EPxFIFOCFG.ZEROLENIN = 1)
and the host's read ends. A ZLP carries no data and is not sent while a stream flows at rate (DV /
HDV: a packet every ~0.14 ms); a trickle stream (below ~0.9 MB/s, e.g. only event records) can get a ZLP
between its padded packets (dv-image.md section 15). A reader must accept zero-length completions at any
point (no error, no loss) and keep reading; a read larger than 512 B needs the FX2 firmware's ZEROLENIN
(FX2FW_FEAT_ZEROLENIN), else it waits for the next packets. Data packets stay
512 bytes: there is never a short data packet. dv register 55 b3 = 1 switches it off (dv-image.md
section 15). Register 0x05 b4 selects single-endpoint mode (EP2 only) for debugging.

## 2. Packet (512 bytes)

| Bytes | Field |
|---|---|
| 0 | b7:4 stream type, b3:0 flags: b0 records dropped since this stream's previous packet, b1 first packet after the stream was (re)started, b3:2 reserved (0) |
| 1 | b7:4 design id, b3:0 format version (1) |
| 2-5 | u32 LE sequence number of this stream, 0 at stream start; wraps |
| 6-7 | u16 LE: b9:0 offset (0..499, relative to byte 8) of the first record boundary in this packet, 0x3ff = none (one record covers the whole payload); b15:10 records dropped since this stream's previous packet, saturating at 63 |
| 8-507 | 500 bytes of the stream's record stream, continued across this stream's packets |
| 508-511 | CRC-32 over bytes 0-507: IEEE 802.3 / zlib (reflected, poly 0xEDB88320, init and final xor 0xFFFFFFFF), u32 LE |

One packet carries one stream. A record boundary is a byte where a record header or a pad byte
starts. If a packet is the first after a lost one, the host resynchronises at the offset.

**Stream types:** 0 status, 1 1394 isochronous, 2 1394 async/event, 3 video, 4 audio, 5 raw
samples, 6 monitor/trace, 7 test pattern. 8-15 reserved.

**Design ids:** 1 dv, 2 acap, 3 aplay, 0xD pinmon, 0xE test (so far: pciprobe, tag `PC` at registers 20/21). 0 and 0xF are never used.

## 3. Records

```
byte 0: b7:4 record type (1..15), b3:0 length bits 11:8
byte 1: length bits 7:0
then `length` payload bytes (0..4095)
```

A **0x00 byte at a record boundary is a 1-byte pad** (record type 0 does not exist). The FPGA
pads the rest of a packet with 0x00 when a stream has had committed data waiting for 1 ms
(30,000 IFCLK) without filling a packet (the dv image: 0.55-1.1 ms, two edges of its uptime bit 13). Records are committed whole: a producer writes a record
into its stream FIFO and publishes it at the end, or drops the whole record (and counts it) when
the FIFO has no room for it. So a stream that runs dry is always at a record boundary, and padding
can never split a record. Record headers and payloads may span packets. Record types are defined
per stream type by each image.

**Test records (stream type 7, record type 1):** payload = u32 LE record counter, then bytes
`(counter + i) & 0xff` for i = 0.. (the byte index after the counter). Length set by register.

## 4. Common registers (I2C slave 0xf0, 7-bit 0x78)

First byte written = register pointer, auto-increment; reads continue at the pointer (as rawcap).
Writes through config opcode 01, reads through opcode 02. Image registers start at 0x20.

| Reg | R/W | Meaning |
|---|---|---|
| 00 | R | magic 0x4D (`'M'`): an own image in this format |
| 01 | R | design id (as in the packet header) |
| 02 | R | format version (1) |
| 03 | R | HDL revision of the image |
| 04 | RW | control: b0 streams enabled (0 = FD tri-stated, FIFOs flushed, sequence numbers reset), b1 test source on. Image bits from b4. **Interlock:** streams run only while FX2 PA3 (pin 134, synchronised) is low: effective enable = b0 and not PA3. The vendor firmware sets PA3 = 1 in alt 0 and on every SET_CONFIGURATION and 0 in alt 3, so an image left streaming stops at once (packet in progress aborted, FD tri-stated, no SLWR) and can never write into the alt-0 bitstream FIFO; b0 itself keeps its value. Set b0 only in alt 3 |
| 05 | RW | FX2: b1:0 "full" flag (0 = FLAGB, 1 = FLAGA, 2 = FLAGC), b4 single endpoint (EP2 only). Other bits read 0: flags and strobes are fixed active-high (measured with rawcap), SLRD/SLOE are never asserted |
| 06 | R | b0-b3 FLAGA..FLAGD now, b4 a stream overflowed since the last read (cleared by reading), b5 FX2 PA3 (pin 134) now: 1 = streams held off by the interlock |
| 07 | RW | test source: record payload length in 4-byte units (0 = 4 bytes ... 255 = 1020) |
| 08 | RW | test source rate: 0 = as fast as possible, n = one record every n x 1 us |
| 0c-0f | R | packets sent, u32 LE (all streams) |
| 10-13 | R | records dropped, u32 LE (all streams) |
| 14-17 | R | IFCLK cycles since configuration, u32 LE (uptime, 30 MHz) |
| 18-1b | R | packets sent to EP6, u32 LE, latched whole when 0x0c is read: packets to EP2 = (0c-0f) - (18-1b), consistent when 0x0c is read first |
| 1c-1f | - | reserved |

Multi-byte counters are latched when register 0x0c (resp. 0x10, 0x14) is read, so one I2C read
returns a consistent value.
