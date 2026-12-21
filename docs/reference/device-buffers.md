# Device buffer fill

How full the unit's own buffers get during a stream (the FX2's endpoint FIFOs, the FPGA's FIFOs, the
FW3226's IR FIFO), as a peak (and, once the hardware can say it, an average) over the last 5 minutes. The
host buffer between the USB reads and the decoding is a separate figure (`analog_buffer_percent`,
`host_buffer_*`: [core-runtime.md](core-runtime.md)). Status: what is readable today is implemented
(`src/engine/pin_devbuf.*`, `pin_get_device_buffers`); the HDL and firmware parts below are a proposal
that waits for the owner's decision.

## The buffers

| Buffer | Images | Size | At the stream's rate | Readable today |
|---|---|---|---|---|
| FX2 EP2 + EP6 quad buffers | all IN images | 8 x 512 B = 4 KB | DV ~1.1 ms, araw 27 MB/s ~150 us | **no**: nothing reports their fill (common register 06 b3:0 is the flags *now*, of the FIFOADR-selected endpoint only) |
| FPGA record FIFO (`rec_fifo`) | acap, araw | 4 KB (8 M4K) | acap ~0.2 ms, araw ~0.15 ms | **events only**: VDROP (video not admitted: free room < record + `RESERVE`), dropped records (common 10-13, packet header drop counts) |
| FPGA CDC FIFO (`afifo`, LLC to IFCLK) | acap, araw | 256 x 18 bit | | **high-water since stream start**: register 34 (words; 248 = full, data lost). LLC-domain register read without synchronisation: read twice, take equal reads |
| FPGA stream-1 FIFO + `dv_ir` holding register | dv | 4 KB + 4 B | ~1.1 ms | **no**: back-pressure is PCI Retry, never a drop; the 8-bit Retry count in the status word (3c-3f) wraps (thousands per stall), so a 1 s poll cannot tell 0 from 256 |
| FW3226 IR FIFO | dv | 4 KB (part of it its working set) | ~1.1 ms | **overflows only**: register 9b (desync events = IR FIFO overflows, u8, HDL rev 4+), already polled at 1 Hz by the IR watchdog (`pin_dvlink_watchdog`); OHCI has no IR FIFO fill register |

So no device buffer has a fill *level* that can be sampled during a stream; what exists are threshold
events and one monotonic high-water mark.

### What the core makes of it today

Each second the core turns these into a bound on the peak fill in that second, `lo <= peak <= hi`
(percent), and keeps them in a window of the last 5 minutes **counted in frames** (7,500 at 25 fps,
8,991 at 29.97: the same window as the status bar's rolling frame figures; a window that does not move
while no frames arrive):

| Buffer | Second with ... | lo .. hi |
|---|---|---|
| record FIFO (acap / araw) | dropped records | 100 .. 100, counted as "full" |
| | VDROP lines | admission threshold .. 100 (acap ~60 %, araw ~74 %: 4096 - uncoded record - 128) |
| | neither | 0 .. 99 |
| CDC FIFO (acap / araw) | register 34 rose to v | v .. v (exact: the new high happened in this second; 248+ = 100 %, counted as "full") |
| | no rise | 0 .. the high so far |
| FW3226 IR FIFO (dv) | 9b moved | 100 .. 100, counted as "full" per overflow |
| | no move | 0 .. 99 |
| FX2 endpoints | (always) | not known |

The window's peak is `max lo .. max hi`, shown as one number when they meet, "at least lo" or "below hi"
otherwise. No average: none of these sources can give one. `pin_format_device_buffers` makes the text
(one line per buffer, for a tooltip); `pin_device_buffers_t` carries the numbers.

Indirect estimates considered and rejected: USB completion gaps (the host queues ~500 ms of reads, so a
completion gap says when the host thread ran, not when the FX2 was full); the PCI Retry count (wraps);
DBC breaks (the same events as 9b, seen later and also caused by USB loss).

## Proposal: real fill levels (needs an HDL / firmware change: owner's decision)

Two numbers per buffer, both clear-on-read so the host's 1 s poll gives the peak of *that* second, and
a 5-minute window of those: **peak** = max of the per-second peaks, **average** = mean of the per-second
averages (or of the in-stream samples, B below).

### A. FX2 firmware: endpoint high-water (cheap, all units but the Deluxe)

A new EP1 op `FIFO_STAT` (protocol 1.5): the main loop samples `EP2CS` / `EP6CS` NPAK (packets committed
and not yet taken by the host, 0-4 each) every pass and keeps, per endpoint, the max since the last
read, a sample count and the NPAK sum (average = sum / count); the reply also gives the passes where
both were full. Cost: ~80-120 bytes of code on marvin56 (7.7 KB free); not on the Deluxe (11 B free:
`NOT_BUILT`, the core shows "not known"). The main loop passes every few tens of us, so a 19 us packet
time at 27 MB/s can slip between samples: the peak is a slight underestimate at araw rates, exact
enough at DV. The host reads it at 1 Hz on EP1, where the I2C ops already go; no USB bandwidth.

### B. FPGA record FIFO: fill quartile in every packet header (cheapest HDL)

Packet header byte 0 b3:2 are reserved (0) and the host ignores them. `pkt_in` puts the top two bits of
the stream FIFO's fill (`rd_avail` of `rec_fifo`, 0 = below 25 %, 3 = 75 % or more) there when it starts
a packet. That is a sample every 512 bytes (19 us at 27 MB/s, 140 us at DV): the host gets a peak and a
true time average from the stream itself, no register, no poll, no I2C. Cost: two compares and a mux,
~4-8 LEs per image; fits dv (49 LEs free) and araw (44 free). Packets are only started when the FX2 has
room, so the samples come right after the FIFO was at its fullest (good for the peak). Format version
stays 1 (reserved bits, old hosts ignore them); `pin_fpkt` reads them into a per-stream histogram.
Finer than quartiles would need more header bits (none free) or a register.

### C. FPGA registers: record FIFO high-water, CDC clear-on-read

- acap / araw: register 34 cleared on read instead of at stream start (~3 LEs), synchronised into
  IFCLK (it is LLC-domain today: ~10 LEs), so each 1 s read is that second's CDC peak.
- A record-FIFO high-water register, clear-on-read (13-bit compare + register + mux, ~30 LEs). Room in
  acap (2,408 LEs, 83 %); araw and dv only with B's cost or by freeing logic (dv: the I2C reply copy
  33-3a ~65 LEs, kept on purpose today). B gives most of this for an eighth of the logic.

### D. dv: back-pressure time (the FW3226 IR FIFO, indirectly)

While `pci_target` Retries region-3 writes, the FW3226 receives ~3.6 KB/ms it cannot write out, so its
IR FIFO fill is about rate x the length of the Retry run (full after ~1.1 ms, overflow after ~3.3 ms
from an empty FX2, [fpga-dv.md](fpga-dv.md#buffering-and-back-pressure)). A register with the longest
continuous Retry run since the last read, in uptime ticks (0.55 ms; u8 saturating, clear-on-read):
~15 LEs. The core turns it into an estimated FW3226 fill (min(100, ticks x 0.55 ms x rate / 4 KB)).
Fits dv only tightly (49 LEs free, seed-sensitive at 98 %): with B, ~25 LEs together.

### Recommended order

1. B (record FIFO quartiles in the header): smallest change, gives peak and average for the FPGA FIFO in
   every image, rebuild of dv, acap, araw (seed search for dv / araw).
2. A (FX2 `FIFO_STAT`): firmware 0.9 / protocol 1.5, the 500 / 510 / 700 / 710.
3. C's clear-on-read 34 (acap / araw) and D (dv) if the owner wants the CDC and FW3226 figures exact.

The core side is ready for them: `pin_devbuf_add` takes a `lo .. hi` per buffer per second plus an
average when one is known (the averaging is the only part to add), and the API struct appends fields.
