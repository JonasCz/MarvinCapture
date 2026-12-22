# dv's two free RAM blocks

**Question:** can dv use its 2 free M4K (1 KB) for something useful? Researched and built 2026-12-22; nothing shipped
was changed, nothing ran on hardware.

**Recommendation: leave the shipped `dv` as it is.** No measurement shows a problem that 0.14-0.28 ms more buffer would
solve. **When dv is rebuilt for any other reason, use the blocks for logic, not for buffer:** the packet sequence
numbers in one block, the reply copy 33-3a in the other, and fold dvout's copies back in the same step. That takes
dv from 2 working seeds of 8 to 7 of 8 and frees ~100 LEs. This changes shared HDL and the dv image: it needs the
owner's yes, a lint and an independent review.

## Built numbers

Quartus 11.0, seeds 1-8, IFCLK 30 MHz. LEs are after the fitter (2,910 available, 291 LABs). "Works" = routed and
timing met. Worst setup slack of the working seeds; hold is +0.82 ns everywhere. Trial builds: not linted.

| dv variant | LEs | LABs | M4K | Seeds that work | Setup slack |
|---|---|---|---|---|---|
| shipped (revision 8) | 2,893 | 291 | 11 | **2 of 8** (6, 7) | +9.00 |
| reply copy 33-3a in RAM | 2,867 (-26) | 289-291 | 12 | 4 of 8 | +7.31 |
| **sequence numbers in RAM** | 2,816 (-77) | 287-291 | 12 | **8 of 8** | +7.09 |
| **both in RAM** | 2,784 (-109) | 284-286 | 13 | **8 of 8** | +6.37 |
| stream-0 FIFO 1 KB | 2,902 (+9) | 292 needed | 12 | 0 of 2 tried | - |
| the same + sequence numbers in RAM | 2,828 | 290-291 | 13 | 6 of 8 | +10.02 |
| stream-1 FIFO 4.5 KB / 5 KB | 2,943 / 2,948 | - | 12 / 13 | do not fit | - |
| the same with `acap_fifo`'s fill counters | 2,961 / 2,961 | - | 12 / 13 | do not fit | - |
| 4.5 KB FIFO + sequence numbers in RAM | 2,867 | 290-291 | 13 | 4 of 8 | +7.09 |
| the same + leaner `pci_master` (below; this combination not simulated) | 2,853 | 290-291 | 13 | 8 of 8 | +9.63 |
| dvout's copies folded in, no RAM change | 2,894 (+1) | 292 needed | 11 | **0 of 8** | - |
| folded + sequence numbers in RAM | 2,809 | 288-291 | 12 | 5 of 8 | +8.79 |
| **folded + both in RAM** | 2,792 | 285-288 | 13 | **7 of 8** | +6.72 |

- A fit was stopped after 8 minutes of CPU time and counted as not working (a good seed takes about 3); so some of the
  failures with free LABs may be slow rather than impossible. The shipped image's six failures all ran to their end.
- With every trial option off, the trial source gives the shipped image bit for bit (seed 6, crc 1a6a9f55).
- `CYCLONE_OPTIMIZATION_TECHNIQUE AREA` (acap and dvout use it) does not help dv: same LEs after synthesis, seeds 1
  and 6 did not route within 5 minutes.
- Tried without RAM: `pci_master` working from `pci_core`'s entry register instead of its own copy. 136 LEs less after
  synthesis, but only 1 LE less after the fitter (5 of 8 seeds), 14 less next to the 4.5 KB FIFO. **Only the fitter's count means anything here.**
- Simulated: the full dv bench set passes for "folded" with the sequence numbers and with both in RAM; the full dvout
  set passes for the fold. The FIFO variants passed the quick set and their own random test.

## The questions

**1. Is there a real problem?** Not shown. In the only runs with overflows (round 8, 2026-12-18) the reads were stopped
for 5 or 20 ms on purpose with only ~1.1 ms of reads queued: 1-2 overflows per run; 1 ms pauses lost nothing. The app
keeps ~500 ms of reads queued, so a late program does not reach these buffers at all; only a stall of the USB bus or
host controller longer than ~3.3 ms does. No long capture has read 9b and 9c, and revision 8 has not run on hardware.
See [the missing measurement](#the-missing-measurement).

**2. RAM in place of logic.** The reply copy frees 26 LEs, not the ~65 estimated. The sequence numbers free three times
as much: two 32-bit counters, the choice between them and half of the packet header's shift register become 8 bytes
of RAM and one 8-bit adder, which adds the 1 byte by byte while header bytes 2-5 go out. The register read mux and
the counters were looked at, not built: their values come from all over the design, so a RAM copy would need the same
mux at its write port. The remaining candidates are 8-bit counters.

**3. Can the stream-0 FIFO overflow or hold up the bus?** It cannot lose replies or DMA events: the serializer waits
for room and the target answers Retry (tb_dv: ~3,400 Retries, every event in order). Only a notice (INTA#, fault) is
dropped when it is full, and counted. IR data has its own slot in the target and is not blocked in the FPGA; whether the
FW3226 itself holds IR back while one of its other writes is Retried is not known. Filling it is unlikely
(calculated): it is sent before stream 1, so it fills only while USB stands still, and one AV/C exchange is ~150-200
bytes, a bus reset ~100, of 512. dvout needed 1 KB because it drains over I2C. So 512 bytes are enough.

**4. Seeds:** the table. The larger FIFO costs +50 / +55 LEs, fits only with the sequence numbers in RAM, and then only
at 4.5 KB (5 KB needs both blocks); reliable seeds need the leaner `pci_master` too.

**5. Fold dvout's copies back?** Yes, but only together with a RAM change (0 of 8 seeds without). dvout itself does not
change: the folded source gives the same image for every seed, the shipped one included (seed 7, crc fcbf377e).
`fpga/dvout/build.sh`, `fpga/sim/run_dvout.sh` and the `u_pkt` paths in `tb_dv.v` / `tb_dv_ir.v` must follow.

**`acap_fifo.v` for a larger stream-1 FIFO:** not directly. It is written header-last and committed with a known length;
dv writes in order. Its fill counters cost 13-18 LEs more here than pointers whose top bits count modulo 5 or 9. Gain,
simulated: the first packet is lost after 3.39 ms (4.5 KB) or 3.51 ms (5 KB) of a host stall instead of 3.26 ms. The
fill quartile (`pkt_in` `FILLQ`) and `PIN_DEVBUF_FIFO_BYTES` assume 4 KB and would have to change.

## The missing measurement

Needs dv revision 8 on a unit (after its review), a DV and an HDV source, and the owner's yes for the unit. On the
Linux rig the 700 can play through dvout into the 500 over FireWire (rig lock first).

1. 60 minutes of DV and 60 of HDV, first idle, then with load on the host: disk copy, CPU load, and above all another
   busy device on the same USB controller (an analog capture), as only the bus can stall these buffers.
2. Record once a second: **9b** (overflows, u8, wraps), **9c** (longest Retry run in 34 us ticks, cleared by the read,
   so only one reader), and the stream-1 fill quartiles from the packet headers.
3. `fw-dv-capture --secs 3600` prints 9b and DBC breaks every second, but **not 9c or the quartiles: add them to its line
   first**. The app shows both combined in the frame counter's tooltip (peak and average of the last 5 minutes).
4. Control: `--pause-ms 5` must move 9c and now and then 9b.

| Result | Then |
|---|---|
| 9b never moves, 9c stays below ~10 ticks | the buffer is large enough: close this |
| 9c often at 25-33 ticks, 9b rarely moves | the only case for the 4.5 KB FIFO (+4 ticks) |
| 9b moves often | stalls are longer than 3.3 ms: 0.14 ms does not help, look at the host / USB side |
