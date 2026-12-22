# USB stream format of our FPGA images

The contract between the common HDL (`fpga/common`: `pkt_in.v`, `rec_fifo.v`, `crc32_8.v`, `regs_common.v`,
`rec_out.v`, `fx2_out_rd.v`; acap / araw: `fpga/acap/acap_fifo.v`, `acap_pkt.v`, `acap_aud.v`) and the host
(`src/engine/pin_fpkt.*` parses, `src/engine/pin_ajoin.*` joins acap / araw audio and video,
`src/core/pinnacle_fpkt.*` reads the USB). Format version 2 in acap / araw / usbtest, 1 in dv, dvout and aplay. It
applies to every image of ours: dv, dvout, acap, araw, aplay
([fpga-images.md](fpga-images.md)). Each image defines its own record types and image registers
(0x20 and up): [fpga-dv.md](fpga-dv.md), [fpga-acap.md](fpga-acap.md), [fpga-aplay.md](fpga-aplay.md).

Our FX2 firmware ([fx2-firmware.md](fx2-firmware.md)) provides the endpoints:

| Alt | Direction | Endpoints | Used by |
|---|---|---|---|
| 3 | IN (device to host) | EP 0x82 (FX2 EP2) and EP 0x86 (FX2 EP6), each 512-byte, quad-buffered AUTOIN, ZEROLENIN set | dv, acap, araw |
| 2 | OUT (host to device) | EP 0x02 (FX2 EP2) and EP 0x06 (FX2 EP6), each 512-byte, quad-buffered AUTOOUT | aplay, dvout |

acap / araw also send audio, in its own 64-byte packets, on EP 0x81 or EP 0x86 ([audio routes](#audio-routes)).
Alt 2 has no IN endpoint: the playout images report status through their I2C registers.

## Two endpoints for one stream

The FPGA writes whole 512-byte packets to **EP2 (FIFOADR 00) or EP6 (FIFOADR 10)**. It prefers the endpoint it
did not use last, but takes whichever FIFO has room: if the preferred one is full and the other is not, the
packet goes to the other. So both quad buffers are used (8 x 512 = 4 KB, the FX2's whole endpoint RAM), and a
stream never does worse than with one endpoint: if the host's queue on one endpoint runs dry, packets still flow
through the other.

The host keeps transfers queued on both endpoints. Packets of one stream arrive in sequence order on each
endpoint, so the host restores the order with a two-way merge by the per-stream sequence number. A sequence
number that neither endpoint delivers, once both have moved past it, is lost and counted.

**Why (2026-12-17):** the FX2 holds committed AUTOIN packets until the host controller polls, so two endpoints
double the slack for gaps in polling (2 KB to 4 KB: 76 to 152 us at 27 MB/s, 205 to 410 us at 10 MB/s), as much
as four more M4K blocks would give, at no FPGA RAM cost. It does not let the host read less often: millisecond
stalls of host software are covered by the transfers it keeps queued.

Register 05 b4 selects single-endpoint mode (EP2 only): in dv for debugging, the host then reads only EP 0x82;
in acap / araw it is the [direct audio route](#audio-routes), with EP 0x86 carrying the audio.

## FX2 write side

- A packet starts only while the "full" flag of the addressed FIFO is clear (default FLAGB, active high; quad
  buffers, so clear = at least one free 512-byte buffer); then all 512 bytes go out on consecutive IFCLK cycles.
- In alt 3 the flags belong to the FIFO that FIFOADR selects, so the FPGA sees one endpoint's "full" at a time:
  after a packet it addresses the other endpoint, waits, and writes there if it has room; otherwise it
  addresses the first again, and so on.
- FIFOADR changes one IFCLK after the last SLWR of a packet (FX2 hold tFAH) and is stable for at least 5 IFCLK
  before the next SLWR (setup tSFA 25 ns). After a FIFOADR change or a packet the FPGA ignores the flag for 8
  IFCLK (`SETTLE`). Timing values: [fpga-images.md](fpga-images.md#fx2-slave-fifo-timing).
- Flags and strobes are active high (fixed in the HDL; the firmware sets FIFOPINPOLAR to match). SLOE (pad 133)
  is held inactive by every IN image: SLOE active while FD drives would be bus contention. SLRD (pad 127) is
  held inactive too, except in acap / araw, where on the CPU route it means "an audio packet waits" (the FX2
  reads it as RDY0; it is not used as a read strobe, and toggling it does not disturb the IN FIFOs).
- FD is driven and SLWR can pulse only while streams are enabled (register 04 b0 and the PA3 interlock below).

## Audio routes

acap / araw send audio outside the video records, as 64-byte packets of 15 stereo samples with the index of
the first ([layout](fpga-acap.md#audio-packets)). Register 05 b4 picks the route; both send only between two
video packets.

| 05 b4 | Route | Models | Audio reaches the host on | Video |
|---|---|---|---|---|
| 0 | CPU: the FX2's 8051 copies each packet off FD into a ring in its RAM ([audio path](fx2-firmware.md#audio-path); SLWR stays low) | 500 / 510 / 700 / 710 (the host's choice) | EP 0x81 (EP1 IN), one packet per USB transfer, between the replies of EP1 commands (byte 0: 0x71) | EP2 and EP6 |
| 1 | direct: the FPGA writes them into the EP6 FIFO | MovieBox Deluxe (the host's choice; no RAM for a ring) | EP 0x86, 8 packets per 512-byte USB packet | EP2 only (EP 0x82) |

The CPU route needs firmware protocol 1.5 and op AUDIO; its host order is in
[fx2-firmware.md](fx2-firmware.md#audio-path). A USB packet of eight audio packets on EP 0x86 is no stream
packet (no header, no CRC; USB's own CRC covers it).

## Zero-length packets

PKTEND (pad 130) is held low in every image except **dv**. There, once the streams have been idle (no packet
started for 0.55-1.1 ms, nothing ready), it is pulsed once per endpoint that got a data packet since its last
one, with the endpoint's write side empty, so the FX2 sends a **zero-length packet** (needs EPxFIFOCFG.ZEROLENIN,
which our firmware sets in alt 3 and advertises as `FX2FW_FEAT_ZEROLENIN`) and the host's read ends.

- A ZLP carries no data and is not sent while a stream flows at rate (DV / HDV: a packet every ~0.14 ms); a
  trickle stream (below ~0.9 MB/s, e.g. only event records) can get one between its padded packets.
- Data packets stay 512 bytes: there is never a short data packet.
- A reader must accept a zero-length completion at any point (no error, no loss) and keep reading. A read
  larger than 512 B in dv mode is only safe with ZEROLENIN; without it the read waits for the next packets.
- dv register 55 b3 = 1 switches ZLPs off ([fpga-dv.md](fpga-dv.md)).

## Packet

512 bytes, one stream per packet:

| Bytes | Field |
|---|---|
| 0 | b7:4 stream type; b3:0 flags: b0 records dropped since this stream's previous packet, b1 first packet after the stream was (re)started, b3:2 the stream FIFO's fill quartile when the packet started (0 below 1/4, 1 below 1/2, 2 below 3/4, 3 from 3/4 up to full, of the FIFO's real size: acap 5,632 bytes, araw 4,096; dv stream 1 from HDL revision 8 (`pkt_in` `FILLQ`), acap / araw from 7; 0 in the other images; [device-buffers.md](device-buffers.md)) |
| 1 | b7:4 design id, b3:0 format version (2 in acap / araw / usbtest, 1 in the others) |
| 2-5 | u32 LE sequence number of this stream, 0 at stream start; wraps |
| 6-7 | u16 LE: b9:0 offset (0..499, relative to byte 8) of the first record boundary in this packet, 0x3ff = none (one record covers the whole payload); b15:10 records dropped since this stream's previous packet, saturating at 63 |
| 8-507 | 500 bytes of the stream's record stream, continued across this stream's packets |
| 508-511 | CRC-32 over bytes 0-507: IEEE 802.3 / zlib (reflected, poly 0xEDB88320, init and final xor 0xFFFFFFFF), u32 LE |

A record boundary is a byte where a record header or a pad byte starts. After a lost packet the host
resynchronises at the offset, so a lost packet costs the records in it, not the rest of the stream. There is no
end marker: the fixed length and the CRC make one redundant. The CRC covers what USB's CRC does not: the FD bus to
the FX2, the clock-domain FIFOs and the PCI path.

**Stream types:** 0 status, 1 1394 isochronous, 2 1394 async / event, 3 video, 4 audio, 5 raw samples,
6 monitor / trace, 7 test pattern; 8-15 reserved.

**Design ids:** 1 dv, 2 acap, 3 aplay, 4 araw, 5 dvout, 6 usbtest ([fpga-usbtest.md](fpga-usbtest.md)) (`pin_fpkt.h`, `pin_images.h`). 0 and 0xF are never used.
0xD and 0xE belonged to test images that were removed on 2026-12-20; they are free but not reused.

## Records

```
byte 0: b7:4 record type (1..15), b3:0 length bits 11:8
byte 1: length bits 7:0
then `length` payload bytes (0..4095)
```

- A **0x00 byte at a record boundary is a 1-byte pad** (record type 0 does not exist).
- **Flush:** the FPGA pads the rest of a packet with 0x00 when a stream has had committed data waiting for 1 ms
  without filling a packet (`FLUSH` IFCLK cycles: 30,000 at 30 MHz, 48,000 at 48 MHz). dv counts it in ticks of
  its uptime bit 13 instead: after 0.55-1.1 ms.
- **Whole records only:** a producer writes a record into its stream FIFO and publishes it at the end, or drops
  the whole record (and counts it) when the FIFO has no room. So a stream that runs dry is always at a record
  boundary, and padding never splits a record.
- Record headers and payloads may span packets. Record types are defined per stream type by each image.
- **Test records** (stream type 7, record type 1, from the common test source `testsrc.v`): payload = u32 LE
  record counter, then bytes `(counter + i) & 0xff` for i = 0.. (the byte index after the counter); length and
  rate set by registers 07 / 08. The shipped images do not build the test source.

## OUT records

The playout images (aplay, dvout) read a record stream from the FX2 OUT FIFOs in alt 2 (`fx2_out_rd.v`,
`rec_out.v`). Bulk OUT cannot lose data and the FPGA reads only when it has room (the FX2 NAKs the host
meanwhile), so the OUT format has no CRC and no packet header.

- **Packets and chunks:** the host sends only whole 512-byte packets, in chunks of N packets that alternate
  between EP 0x02 and EP 0x06, starting with EP 0x02 after the stream is cleared. N is an image register
  (aplay 23, dvout 61: packets per chunk minus 1; host default 32 packets). The FPGA follows the same order, so
  the record stream continues across packets and chunks. Single-endpoint mode (EP2 only) is an image bit.
- **Record:** a 5-byte header, then the payload:

| Bytes | Field |
|---|---|
| 0 | magic 0xA5 |
| 1 | flags (image-defined, passed through) |
| 2 | seq8: 0 for the first record after the stream is cleared, then +1 per record (wraps) |
| 3-4 | u16 LE: b11:0 payload length (0..4095), b15:12 tag (record kind) |

- Tag 0 is a pad record (read and discarded); the host uses it to fill packets. Other tags are image-defined:
  aplay tag 1 = a video line with its audio ([fpga-aplay.md](fpga-aplay.md)); dvout tag 1 = one isochronous
  packet, tag 2 = the underrun template ([fpga-dv.md](fpga-dv.md)). Tags an image does not know are discarded.
- A wrong magic or sequence number sets a sticky framing error (code 1 magic, 2 sequence); from then on every
  input byte is read and discarded until the host clears the stream. The images report it in their status.

## Common registers

Every image has an I2C slave at 0xf0 (7-bit 0x78) on SCL 142 / SDA 143 (`regs_common.v`). The first byte written
is the register pointer, with auto-increment; reads continue at the pointer. The host reaches it through our FX2
firmware's I2C ops (60 bytes per transfer). Image registers start at 0x20.

| Reg | R/W | Meaning |
|---|---|---|
| 00 | R | magic 0x4D (`'M'`): an image of ours in this format |
| 01 | R | design id (as in the packet header) |
| 02 | R | format version (2 in acap / araw / usbtest, 1 in the others) |
| 03 | R | HDL revision of the image (informational; the host checks only the design id) |
| 04 | RW | control: b0 streams enabled (0 = FD tri-stated, FIFOs flushed, sequence numbers reset), b1 test source on; image bits from b4. Streams run only while b0 = 1 and PA3 is low (interlock below); b0 keeps its value |
| 05 | RW | FX2: b1:0 "full" flag (0 = FLAGB, 1 = FLAGA, 2 = FLAGC), b4 single endpoint (EP2 only; acap / araw: the [direct audio route](#audio-routes)). Other bits read 0: flags and strobes are fixed active high, SLOE is never asserted |
| 06 | R | b3:0 FLAGA..FLAGD now; b4 a stream overflowed since the last read (cleared by reading); b5 FX2 PA3 (pad 134) now: 1 = streams held off by the interlock |
| 07 | RW | test source: record payload length in 4-byte units minus one (0 = 4 bytes ... 255 = 1020) |
| 08 | RW | test source rate: 0 = as fast as possible, n = one record every n us |
| 09 | W | soft reset: writing 0xA5 restarts the image's power-on reset at the I2C STOP that ends the write (all logic as right after configuration, the bitstream stays; reads 0). The host keeps a running image of ours this way instead of loading it again ([fpga-images.md](fpga-images.md#loading-an-image)) |
| 0c-0f | R | packets sent, u32 LE (all streams) |
| 10-13 | R | records dropped, u32 LE (all streams) |
| 14-17 | R | IFCLK cycles since configuration or the last soft reset, u32 LE (uptime) |
| 18-1b | R | packets sent to EP6, u32 LE, latched whole when 0c is read: packets to EP2 = (0c-0f) - (18-1b), consistent when 0c is read first |
| 1c-1f | - | reserved |

The multi-byte counters are latched when their low byte (0c, 10, 14) is read, so one I2C read returns a
consistent value.

**dv and dvout** build the register block lean (`regs_common` parameter `LEAN` = 3, to free logic elements):
packets sent and records dropped are u16 (0e-0f and 12-13 read 0), 18-1b is not built (reads 0), uptime 15-17
read live (not latched: a read of 14-17 may straddle a carry), and 07 / 08 read 0 (no test source).

**Identity:** dv and dvout also answer registers 20-21 with the tag `DV` / `DO`. In acap, araw and aplay
register 20 is an image control register.

## PA3 interlock

FX2 PA3 reaches FPGA pad 134 (the "FPGA I2C-block reset" line of the vendor design). In our images it is an
enable: high = held. While PA3 is high, streams stop at once (a packet in progress is aborted, FD tri-stated, no
SLWR) and the images clear their other outputs (aplay's pixel bus and AC-link, the dv PCI layer).

Our firmware raises PA3 on a USB bus reset and on SET_CONFIGURATION (a host session starts or the host went
away), never on SET_INTERFACE, and every open of the core raises it. The host lowers it (EP1 `LINE fpga-blk`)
when it starts streaming. So a crashed or re-opened host never leaves an image streaming or driving.

## Host side

- `pinnacle_fpkt` keeps transfers queued on both endpoints (per-mode transfer size and count) and hands every
  completed transfer to the parser (acap / araw also take audio: from EP 0x81 or, direct route, the audio
  packets on EP 0x86; `pin_ajoin_feed` sorts them, and `pin_fpkt_one_endpoint` then expects the video on EP
  0x82 only); a zero-length completion is counted and the read resubmitted. The data of a
  read cancelled at the stop is delivered too.
- `pin_fpkt` checks each packet (CRC first, then the design's format version, design id, offset, stream type;
  so an acap / araw dump from before HDL revision 8, version 1, is refused), merges the two
  endpoints per stream and rebuilds the records. A packet ahead of the next expected sequence number is held
  until the missing one arrives on the other endpoint, until both endpoints have delivered a later packet of
  that stream (then the missing one is lost), or until the hold limit (default 4096 packets) or the time limit
  (default 1 s) is reached (lost by timeout).
- At the end of a stream, missing packets behind the last ones received are a read cut at the stop, counted as
  `cut_at_stop` apart from losses on the USB.
- Counters per stream: delivered, lost, loss events, duplicates, restarts, records, pad bytes, FPGA drops (from
  the headers), framing errors (offset disagrees: resynchronised), broken records, skipped bytes.

## Measured

On the 500 and 700 (2026-12-15 to 12-17, test source and raw capture images, macOS):

| Test | Result |
|---|---|
| FD bit order and flag / strobe polarity | right on both models (56 M test-pattern bytes in order; FLAGB = full of the FIFOADR-selected FIFO, active high) |
| Rate, EP2 only, 700 via a hub | 29.5 MB/s (98 % of the 30 MB/s IFCLK ceiling) with 100-248-byte records, 0 errors |
| EP2 + EP6, 500 | 288,256 packets on each endpoint at 29.48 MB/s, 0 CRC errors, 0 lost, every test record correct |
| Forced host stalls (20 ms every 500 ms) at 24.8 MB/s offered | 218,471 records dropped, every one whole and counted by the FPGA; 0 packets lost, 0 records broken |
| Dual endpoint vs EP2 only, 1 ms stall every 20 ms at 24.8 MB/s | 5,043 vs 5,614 records dropped (10 % fewer), all whole and counted; same 29.5 MB/s ceiling (the gain is slack, not rate) |
| Raw capture at 27.6 MB/s, 700 behind a hub | 60 s with no drops |

Audio beside video (510, 2026-12-22, probe image): 3,200 audio packets/s with 0 wrong bytes next to video at
up to 43.7 MB/s on the CPU route; direct route (EP2 video, EP6 audio) at 29 and 44.1 MB/s with no error
([fx2-firmware.md](fx2-firmware.md#audio-path)).

Analog capture on the 510 and the 500 (2026-12-19): the drops once seen came from file writes on the host's USB
thread, not from the USB; with the ring and worker thread, 0 lost packets in 300 s with files
([core-runtime.md](core-runtime.md)).
