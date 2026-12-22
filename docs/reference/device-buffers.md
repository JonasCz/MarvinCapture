# Device buffer fill

How full the unit's own buffers get during a stream (the FX2's endpoint FIFOs, the FPGA's FIFOs, the
FW3226's IR FIFO), as a peak and an average over the last 5 minutes. The host buffer between the USB
reads and the decoding is a separate figure (`analog_buffer_percent`, `host_buffer_*`:
[core-runtime.md](core-runtime.md)).

**Status (2026-12-21):** options B and D below were approved by the owner and are implemented: the fill
quartile in every packet header (dv HDL revision 8, acap / araw 7) and dv register 9c (the longest PCI
Retry run). The core turns them into one **device buffer** figure, `62 % peak · 18 % average (device
buffer, last 5 min)` in the frame counter's tooltip (`pin_format_frames_detail`, status fields
`device_buffer_peak` / `_avg`); per buffer in `pin_get_device_buffers` / `pin_format_device_buffers`.
Simulated (iverilog benches) and built (dv 2,893 LEs, 99 %, seed 6; acap / araw: +1 LE), not yet run on
hardware. A and C are not done.

## The buffers

| Buffer | Images | Size | At the stream's rate | Readable today |
|---|---|---|---|---|
| FX2 EP2 + EP6 quad buffers | all IN images | 8 x 512 B = 4 KB | DV ~1.1 ms, araw 27 MB/s ~150 us | **no**: nothing reports their fill (common register 06 b3:0 is the flags *now*, of the FIFOADR-selected endpoint only) |
| FPGA record FIFO (`acap_fifo`) | acap, araw | acap 5.5 KB (11 M4K), araw 4 KB (8 M4K) | acap ~0.6 ms coded, araw ~0.15 ms uncoded | **events only**: VDROP (late cut: the video did not fit, record + 64 bytes), dropped records (common 10-13, packet header drop counts) |
| FPGA audio FIFO (`acap_aud`) | acap, araw | 8 packets (1 M4K) | 2.5 ms | the lost flag and the sample index of the packets |
| FX2 audio ring (CPU route) | acap, araw | 116 packets in the FX2's RAM | 36 ms | EP1 op AUDIO: packets held now and the most since the last op ([audio path](fx2-firmware.md#audio-path)); the app and the tools log the run's peak; not part of the device buffer figure |
| FPGA CDC FIFO (`afifo`, LLC to IFCLK) | acap, araw | 256 x 18 bit | | **high-water since stream start**: register 34 (words; 248 = full, data lost). LLC-domain register read without synchronisation: read twice, take equal reads |
| FPGA stream-1 FIFO + `dv_ir` holding register | dv | 4 KB + 4 B | ~1.1 ms | **no**: back-pressure is PCI Retry, never a drop; the 8-bit Retry count in the status word (3c-3f) wraps (thousands per stall), so a 1 s poll cannot tell 0 from 256 |
| FW3226 IR FIFO | dv | 4 KB (part of it its working set) | ~1.1 ms | **overflows only**: register 9b (desync events = IR FIFO overflows, u8, HDL rev 4+), already polled at 1 Hz by the IR watchdog (`pin_dvlink_watchdog`); OHCI has no IR FIFO fill register |

The record FIFO's size is register 33 (`pin_devbuf_fifo_bytes`: acap 5,632 bytes, araw 4,096).

Before B and D no device buffer had a fill *level* that could be sampled during a stream, only
threshold events and one monotonic high-water mark (the table above). They still give the bounds below;
with B and D the core also has samples (next section).

### Bounds from the events

Each second the core turns these into a bound on the peak fill in that second, `lo <= peak <= hi`
(percent), and keeps them in a window of the last 5 minutes **counted in frames** (7,500 at 25 fps,
8,991 at 29.97: the same window as the status bar's rolling frame figures; a window that does not move
while no frames arrive):

| Buffer | Second with ... | lo .. hi |
|---|---|---|
| record FIFO (acap / araw) | dropped records | 100 .. 100, counted as "full" |
| | VDROP lines | admission threshold .. 100 (the FIFO size less 64 bytes: a video byte is written only while the record and 64 more fit) |
| | neither | 0 .. 99 |
| CDC FIFO (acap / araw) | register 34 rose to v | v .. v (exact: the new high happened in this second; 248+ = 100 %, counted as "full") |
| | no rise | 0 .. the high so far |
| FW3226 IR FIFO (dv) | 9b moved | 100 .. 100, counted as "full" per overflow |
| | no move | 0 .. 99 |
| FX2 endpoints | (always) | not known |

The window's peak is `max lo .. max hi`, shown as one number when they meet, "at least lo" or "below hi"
otherwise. These sources give no average.

### The device buffer figure (B + D)

Per second, from the new sources:

- **Record / stream FIFO** (all three images): the packets' fill quartiles since the last poll
  (`pin_fpkt_stream_stats_t.fillq`). Each quartile counts as its middle (12, 37, 62, 87 %): the
  **average** is the mean over every packet, the **peak** the highest quartile's middle. A dropped
  record (analog) counts as 100 %, a VDROP lifts the peak to at least the admission threshold.
- **FW3226 IR FIFO** (dv): register 9c, the longest Retry run in 34 us ticks; while the target Retries
  the FW3226 takes in ~123 bytes per tick (3.6 MB/s) it cannot hand on, so its fill is about
  `ticks x 123` bytes (4 KB = ~33 ticks: the bench measures 33-37 ticks at an overflow). A run of 1 tick
  is ignored (a quadlet held across a tick edge). A 9b overflow counts as 100 %.
- **Device buffer** (`PIN_DEVBUF_TOTAL`): analog the record FIFO; dv the FPGA's stream FIFO and the
  FW3226's IR FIFO as one 8 KB buffer. The FW3226 only fills while the FPGA FIFO is full (back-pressure),
  so a second with a Retry run peaks at `(4096 + ticks x 123) / 8192`, else at half the FPGA FIFO's. The
  average is the FPGA FIFO's samples, halved; the FW3226's share of the average is not measured (9c gives
  the longest run, not the time): it shows only in the peak.

**Why the sum is made on the host, not in the FPGA:** the header sample is taken when a packet starts,
and no packet starts while the FX2 is full, which is exactly when the target Retries and the FW3226
fills; by the next packet the Retry run has ended. A sum in the FPGA would need a running FW3226 byte
estimate beside the quartile (a second counter, an adder and a compare: ~40 LEs) in an image at 98 % logic
that also needs D. The host has both halves each second and adds them for free.

The window is the last 5 minutes **counted in frames**, as above. Peak = the highest per-second peak in it,
average = the mean of all samples in it.

Indirect estimates considered and rejected: USB completion gaps (the host queues ~500 ms of reads, so a
completion gap says when the host thread ran, not when the FX2 was full); the PCI Retry count (wraps);
DBC breaks (the same events as 9b, seen later and also caused by USB loss).

## The options (B and D implemented; A and C not done)

Two numbers per buffer, both clear-on-read so the host's 1 s poll gives the peak of *that* second, and
a 5-minute window of those: **peak** = max of the per-second peaks, **average** = mean of the per-second
averages (or of the in-stream samples, B below).

### A. FX2 firmware: endpoint high-water (cheap, all units but the Deluxe)

A new EP1 op `FIFO_STAT` (a new protocol minor): the main loop samples `EP2CS` / `EP6CS` NPAK (packets committed
and not yet taken by the host, 0-4 each) every pass and keeps, per endpoint, the max since the last
read, a sample count and the NPAK sum (average = sum / count); the reply also gives the passes where
both were full. Cost: ~80-120 bytes of code on marvin56, which has 75 B below the audio ring (the ring would have to move
up: [fx2-firmware.md](fx2-firmware.md#memory-map)); not on the Deluxe (6 B free:
`NOT_BUILT`, the core shows "not known"). The main loop passes every few tens of us, so a 19 us packet
time at 27 MB/s can slip between samples: the peak is a slight underestimate at araw rates, exact
enough at DV. The host reads it at 1 Hz on EP1, where the I2C ops already go; no USB bandwidth.

### B. FPGA record FIFO: fill quartile in every packet header (cheapest HDL)

Packet header byte 0 b3:2. `pkt_in` (acap / araw: `acap_pkt`) puts the top two bits of
the stream FIFO's fill (`rd_avail` of `rec_fifo`, 0 = below 25 %, 3 = 75 % or more) there when it starts
a packet. That is a sample every 512 bytes (19 us at 27 MB/s, 140 us at DV): the host gets a peak and a
true time average from the stream itself, no register, no poll, no I2C. Cost: two compares and a mux,
~4-8 LEs per image (`pkt_in` parameter `FILLQ`, a bit per stream: acap / araw stream 0, dv stream 1 only
(its event stream 0 does not need it); 0 in dvout and aplay, so their images are unchanged); fits dv (49 LEs free) and araw (44 free). Packets are only started when the FX2 has
room, so the samples come right after the FIFO was at its fullest (good for the peak). The bits were reserved
before, so the format version did not change for them; `pin_fpkt` reads them into a per-stream histogram.
Finer than quartiles would need more header bits (none free) or a register.

### C. FPGA registers: record FIFO high-water, CDC clear-on-read

- acap / araw: register 34 cleared on read instead of at stream start (~3 LEs), synchronised into
  IFCLK (it is LLC-domain today: ~10 LEs), so each 1 s read is that second's CDC peak.
- A record-FIFO high-water register, clear-on-read (13-bit compare + register + mux, ~30 LEs). Room in
  acap (2,408 LEs, 83 %); araw and dv only with B's cost or by freeing logic (dv: the I2C reply copy
  33-3a: only 26 LEs when moved to RAM, the packet sequence numbers 77: [../handoff/dv-ram.md](../handoff/dv-ram.md)). B gives most of this for an eighth of the logic.

### D. dv: back-pressure time (the FW3226 IR FIFO, indirectly)

While `pci_target` Retries region-3 writes, the FW3226 receives ~3.6 KB/ms it cannot write out, so its
IR FIFO fill is about rate x the length of the Retry run (full after ~1.1 ms, overflow after ~3.3 ms
from an empty FX2, [fpga-dv.md](fpga-dv.md#buffering-and-back-pressure)). A register with the longest
continuous Retry run since the last read, clear-on-read: register 9c (`dv_ir`: the run is the holding
register staying full, which is when region-3 writes are answered Retry), counted in ticks of uptime
bit 9 (34 us: the 0.55 ms ticks of bit 13 would give only 2 ticks to a full FIFO), 6 bits saturating
at 63 (2.1 ms, past the ~33 ticks to a full FIFO; 6 rather than 8 bits to fit dv). The core turns it into an estimated FW3226 fill (min(4 KB, ticks x 123 bytes)). Fits dv only
tightly (49 LEs free, seed-sensitive at 98 %): with B, ~25 LEs together.

### To check on the unit (B and D)

- dv: a DV capture's tooltip shows the device buffer line with a low average (a few %) and a peak that
  rises on host stalls (e.g. drag a window, load the disk); a stall long enough to lose DV (9b counts)
  shows 100 %. `MarvinFpgaTool` / an I2C read of 9c during a stall: up to ~33 ticks before an overflow.
- acap / araw: the line in the analog tooltip; araw at 27 MB/s should sit mostly in the lowest quartile.
- Old images (dv rev 7, acap / araw 6) give no line (the core checks the HDL revision).
- The images' resources and timing after the rebuild (dv at 98 % logic).
