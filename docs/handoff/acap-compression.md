# Handoff: acap compression + audio through the FX2, in one go

Written 2026-12-22, against `main` at 70ba0c7 (acap / araw HDL rev 7, firmware 0.8). **Nothing here is implemented
in the repo.** Throwaway trial code exists ([where](#trial-code)); it has been built and simulated, never run on
hardware.

**Result of the research: yes, both can be done in one go.** The FPGA then sends video only in its video records;
audio takes its own path through spare FX2 RAM to the host. All four images fit the logic (built, with the EP8 and direct routes).
One thing is not proven and must be tested first on a unit: [how audio gets from the FPGA into the FX2's RAM](#step-1-hardware-probe-the-gate).
There are three ways, in this order: the CPU reads it off the data bus, through EP8, or past the CPU straight to EP6.

**A unit for testing is available: a 510-USB on the owner's Windows PC** (attached when checked on 2026-12-22;
[details](#the-test-unit)).

dv's two free RAM blocks stay a [separate, later topic](#later-dvs-two-free-ram-blocks); nothing was researched there.

## Ground rules

- **From scratch.** No reuse of the "rev 8" code tried earlier on 2026-12-22 (`fpga/acap/out/*_t8*`,
  `build/logs8`, git-ignored: evidence for sizes only, never load or ship). The next image is HDL revision 8. The
  trial code below may be used as a starting point, but it is a size trial: review every line.
- Goal (owner): **no usable capacity on the FPGA or the FX2 should be wasted.**
- Work on `main`, no session branches, no pull requests. `docs/datasheets/` must never be touched (CLAUDE.md).
- Quartus, iverilog and sdcc run on the Linux host only (`scripts/fpga-remote.sh`, `scripts/linux-remote.sh`).
- How sure each number is: **hardware**, **real file**, **built** (Quartus / sdcc), **simulated**, **calculated**,
  **guess**. Keep that distinction when you update this page.

## What we get

| | Shipped (rev 7) | Bus-read route (first choice; 500 / 510 / 700 / 710) | EP8 route (second) | Direct route (Deluxe; last resort) |
|---|---|---|---|---|
| Video | uncoded | lossless coder A, can be switched off | same | same |
| USB rate, VHS tape | 21.6 MB/s | ~8.8 MB/s video + 0.2 audio (calculated) | same | ~9.0 MB/s |
| Host stall before video is lost | ~0.28-0.30 ms (calculated) | **~1.0 ms** (calculated: EP8 route + 1 KB) | ~0.9 ms (simulated: 0.8 clean, 0.9 loses a line) | ~0.8 ms (0.7 clean, 0.8 loses a line) |
| Host stall before audio is lost | ~0.3-0.4 ms (calculated) | **~38 ms** (calculated: EP8 route without EP8's 2.5 ms) | ~40 ms (simulated: 39 clean, 42 loses 1.2 ms) | ~10.8 ms (11 loses 8 samples) |
| FX2 CPU busy before audio is lost | - | ~2.2 ms (calculated: the FPGA's FIFO only) | at least 2.5 ms (2.6 clean in simulation) | not involved |
| acap logic | 2,408 LEs | not built, about the same (guess) | **2,786 of 2,910** (built) | same image as EP8 (built) |
| araw logic | 2,866 LEs | not built, about the same (guess) | **2,836** (built) | same image as EP8 (built) |

A stall means the device gets no USB service at all; delays in the app are covered by the reads it keeps queued.
How often such stalls happen is not measured. Video is still lost first: the gain of the long audio buffer is
unbroken sound across a damaged frame, and audio that no longer costs video buffer.

Compared with the earlier plan (audio in the video records, 1 KB reserve, 0.95-1.0 ms / 4.7 ms calculated), this gives
about the same video time and ~8 times the audio time.

## Architecture

```
FPGA  video FIFO 5.5 KB --- EP2 + EP6 (4 x 512 B each) ----------------------> host 0x82 / 0x86  (as today)
      audio FIFO 0.5 KB --- data bus, write strobe off -> 8051 reads port B
                            -> ring 7.5 KB of program RAM -> EP1 IN (64 B) --> host 0x81  (shared with replies)
```

- **EP2 / EP6 stay exactly as they are:** 4 buffers each, same alternation, same packets.
- **No new host endpoint, no descriptor change.** Alt 3 describes only 0x01, 0x81, 0x82 and 0x86. Anything else would
  need a re-enumeration, which the takeover avoids on purpose (Android permission, open handles). EP1 IN is there
  already and uses no endpoint RAM.
- **The FPGA builds finished 64-byte EP1 packets.** The CPU copies them and never looks inside:

| Byte | Audio packet |
|---|---|
| 0 | 0x71 (never the opcode of a reply) |
| 1 | b0 codec not ready, b1 a sample had an invalid slot, b2 samples were lost just before this packet |
| 2-3 | u16 LE index of the first sample |
| 4-63 | 15 stereo samples (s16 L, s16 R) |

- 3,200 packets/s, 205 KB/s. If anything downstream is full, the FPGA drops samples only between packets, and the next
  index gives the exact gap. All audio loss therefore happens, and is counted, in one place.

### First choice: the CPU reads the data bus

The FX2 TRM (13.4) says that reading a port register gives the state of its pins even while they have an alternate
function. So the FPGA can put audio bytes on FD0-7 **without** the write strobe (nothing enters a FIFO), and the CPU reads
them from port B (IOB). This costs no endpoint RAM. Not yet tried with the FIFOs running.

Two existing wires make the handshake (owner's idea, 2026-12-22):

| Step | Who | Signal | Meaning |
|---|---|---|---|
| 1 | FPGA | SLRD high (pad 127 -> FX2 RDY0) | an audio packet is ready; the CPU never asks for nothing |
| 2 | CPU | PA7 high (FX2 -> pad 124) | request, once there is room in the ring |
| 3 | FPGA | SLRD low | the current video packet is finished, the bus is free |
| 4 | CPU | PA7 low | start: byte 0 comes a fixed number of clocks later, then one byte every 16 clocks |

- **Why step 4:** the CPU sees SLRD only by polling, ~24 clocks imprecise, but each byte is there for only 16. The timing
  must start at the CPU's own edge. IFCLK and the CPU clock are the same 48 MHz, so from there an unrolled loop of 4
  instruction cycles per byte (read IOB, MOVX to the ring) stays in step; sample in the middle of each byte.
- **Bus time:** 21 us per packet + ~1-1.5 us handshake = **~7-7.5 %** (calculated). The 21 us are the CPU's floor. Without
  SLRD the CPU would have to reserve ~12 us for the video packet to end, and ask in vain: ~8-10 %.
- Interrupts are off (EA = 0) from step 4 to the last byte, ~21 us.
- **SLRD** is read from `GPIFREADYSTAT` (0xE6F4) b0, "instantaneous state of the RDY pins". That it works in slave FIFO mode
  is not stated. SLRD is also the FIFO read strobe: harmless for IN endpoints with SLOE off as far as we know, but not promised.
- **If SLRD cannot be used:** the CPU asks on a timer every ~0.3 ms, the FPGA answers after a fixed delay, and byte 0 says
  whether a packet follows (0x71) or not (0x00). Needs only PA7.
- **PA7** is FLAGD today, which acap needs only for register 06. PORTACFG.7 = 0 and OEA.7 = 1 while audio is on, back to
  FLAGD afterwards. Our images never drive pad 124. INTA# is on pad 126, not on this net (board-schematic.md); the
  comment in `fx2fw/src/power.c` that still says so is out of date: correct it.
- Write PA7 only as whole IOA bytes from the shadow (`ports.c`): PA1 (FPGA power) and PA3 (stream stop) are on the same port,
  and a bit instruction would write back misread pins.

**Other wires do not help:** FLAGA-C are FX2 outputs only; nCONFIG low erases the FPGA; DATA0 and DCLK are FPGA inputs for
loading; CONF_DONE and nSTATUS are configuration status. A 9-bit bus does not exist (8 or 16; port D is wired to other
chips). I2C manages ~33 KB/s of the 192 needed.

### Second choice: through EP8

The FPGA writes the same 64-byte packets to EP8, which the host never sees; the CPU copies them out and discards the
buffer. EP8 has a fixed size of 2 x 512 B, so EP2 and EP6 drop to 3 buffers each: TRM Figure 1-17, layout 10, EP2CFG =
EP6CFG = 0xE3, EP8CFG = 0xE0. This is what the trial code does and what was simulated.

### Last resort, and the Deluxe: the direct route

Register 05 b4 (today "EP2 only") = 1: audio goes to EP6 (4 x 512 B) and straight to the host at 0x86, 8 audio packets per
USB packet; video goes to EP2 (4 x 512 B) only. **No new firmware**: today's alt 3 as it is.

The **MovieBox Deluxe** always uses it: with 8 KB of RAM and 11 bytes free it has no room for a ring. So the shipped image
contains the direct route plus the better of the two CPU routes.

### Synchronisation

Exact, by sample index; no time stamps, no estimation:

- The FPGA has **one** sample counter, reset at the stream start. Each video record carries the counter's value at its
  line start (the same bytes 3-4 as today); each audio packet carries the index of its first sample.
- Record k's samples are therefore [index k, index k+1), exactly the assignment today's records make.
- The host rebuilds that before `pin_acap`, so the slot clock, gap concealment and alignment stay as they are.
- A lost packet on either path can never shift audio against video.

## Is compressing audio on the FX2 worth it? No

Measured on our captures (`aud.py`; first difference, 16-value blocks, lossless):

| Recording | 4-bit steps, L / R | 4-bit steps, L / L-R | Exact bit widths, L / L-R |
|---|---|---|---|
| VHS, 60 s, -23 dBFS (one third is no signal) | 1.57x | 1.87x | 2.12x |
| VHS, 20 s, -25 dBFS | 1.40x | 1.62x | 1.99x |
| DVD, 30 s, -12 dBFS | 1.16x | 1.05x | 1.15x |

- **No guaranteed gain.** Loud material gets 5-16 %; the worst 40 ms windows get nothing (0.98x), and the buffer time
  has to be stated for the worst case.
- **Expensive.** The 8051 has no barrel shifter: ~55 cycles per value for 4-bit steps, ~44 % of the CPU on top of the
  ~21-23 % for copying; exact bit widths ~70-90 % (calculated from instruction counts, not run).
- It also ends the simple "CPU only copies" design and slows every EP1 command.
- 38 ms is already ~40 times what video survives. Lossy coding (ADPCM) is out for an archive tool.

If a longer buffer is ever needed, the packet header has free bits for a "coded" flag.

---

# FX2 firmware (0.9, protocol 1.5; 500 / 510 / 700 / 710 full image)

| Part | |
|---|---|
| New op `AUDIO` (0x70), arg 0 / 1 | on: PA7 = output, low; ring empty. Only in alt 3. Off, any alt change, bus reset, SET_CONFIGURATION and POWER stop it and make PA7 FLAGD again. (EP8 route: NAKALL, layout 10, EP8FIFOCFG = 0, FIFORESET, and alt 3's layout back at the end) |
| New feature bit | b5 is the removed LED's and never reused; b0-b7 are taken, so the host tests protocol >= 1.5 |
| `audio_poll()` | in the main loop **and in every I2C wait loop** (a 60-byte I2C read takes ~1.5-2 ms): take at most one packet FPGA -> ring (the handshake above; every wait bounded) and send one ring -> EP1 per call. (EP8 route: copy from EP8, after 8 packets `INPKTEND = 0x88`: skip, never sent to the host) |
| `static_check.py`, `sim_test.py` | new rules: PORTACFG and OEA.7 may change only here; PA7 through `ports.c` |
| Replies | go first: one waits at most for the audio packet already in EP1 IN, never for the ring |
| `CKCON` | set MOVX stretch to 0. The CPU reset leaves it at 1; the vendor firmware sets 0 itself |

**RAM:** xdata (136 of 512 B used) moves to the unused scratch RAM at 0xE000. The ring is 0x2200-0x3FFF: 120 packets =
1,800 samples = 37.5 ms; the FPGA adds up to 2.5 ms (the EP8 route another 2.5). The image is 8,163 B today and must end below 0x2200, which
leaves 541 B. If it grows past that, start the ring higher: each 64 B costs 0.3 ms. `mkimage.py`'s checks and
`PINNACLE_FX2RAM_CODE_END_LP` need the new map.

**Size:** for the EP8 route start, poll and copy are 289 B (built with sdcc); the bus-read version is not written. With the op, the hooks and clean-up ~400 B (guess).

**CPU:** 64 bytes with the two autopointers through `MOVX @Ri` (MPAGE = 0xE6) take ~310 cycles. A packet
needs ~860 of the 3,750 cycles it lasts: **~23 %** (EP8 route ~780, ~21 %). After a stall it could send ~4-5 times faster than real time, if the host
polls EP1 often enough (calculated). The autopointers are free: no other code uses them, and no interrupt may.

# FPGA design

## The coder

"Coder A", chosen by measurement:

- Samples in wire order: Cb Y Cr Y ... Each component (Y, Cb, Cr) is predicted by its **own previous sample**, 128
  at the line start. Every line stands alone: a lost line harms no other.
- Residual mod 256, zigzag, adaptive Rice as in araw's coder ([codec.md](../reference/codec.md)): per state
  A = 512 at the line start, `A += 16 z - A/8`, k from A's top bit (0-7). Quotient q = z >> k: q zeros, a one, k low
  bits; q >= 12: 12 zeros, then the 8 bits of z.
- Two states: one for Y, one for Cb and Cr together. They alternate strictly, so two registers that swap places
  replace the multiplexers, and each state has two cycles for its update.
- No per-block raw fallback: it made real lines slightly larger and needs araw's block buffer.
- The bitstream is padded to a byte at the line's end.
- No block RAM. One output field of up to 8 bits per cycle; a longer code stops the pipeline and the producer.

The trial version equals a Python reference bit for bit on 40 lines (uniform noise, random walk, impulses, flat) and,
through the whole trial data path, on every real line checked.

### Measurements

`python -I decode/codec/acap_line_bench.py FILE` (numpy + ffmpeg). PAL composite recorded through the SAA7113 on a
510-USB. Its USB column still assumes seven audio slots per line: subtract ~0.4 MB/s and add 0.2 for EP1.

| Input | Ratio | Mean line | Largest line | Cycles per line, max (of 3072) |
|---|---|---|---|---|
| VHS tape, frames from 22 s (`composite-pal-510-8660/hw.avi --from 550`) | **2.45x** | 587 B | 899 B | 1,567 |
| the same file from 0 s (blue screen, no-signal stretches) `--every 21` | 2.47x, lowest frame 1.90x | 584 B | 909 B | 1,583 |
| test DVD (`...-flicker/hw.avi --every 19`) | 3.01x | 479 B | 683 B | 1,499 |
| Gaussian noise, sigma 20 / 40 / 60 (`--noise`) | 1.14 / 1.00 / 0.95x | | 1,283 / 1,453 / 1,526 B | 2,123 |
| uniform noise, 0-255 | 0.94x | 1,536 B | 1,552 B | 2,235 |

Growth on the worst noise is ~7 % over raw, below what araw already sends (28 MB/s).

| Alternative | VHS | DVD | Why not |
|---|---|---|---|
| one Rice state for all | 2.30x | 2.58x | the fallback if logic is short |
| A + raw fallback per 32 samples | 2.43x | 2.97x | larger, and needs 1 M4K |
| MED (2-D) + raw fallback | 2.66x | 3.15x | ~3 M4K of line history: loses more stall time than the lower rate gains |

**Not covered:** NTSC, S-Video, worn or third-generation tapes, real tuner snow. Only one tape was measured.

## Record format

Write it into [fpga-acap.md](../reference/fpga-acap.md#record-format) before the HDL. After the 2-byte record header:

| Bytes | Field |
|---|---|
| 0-2 | as today (flags, line number and field counter, or the raw record counter) |
| 3-4 | u16 sample counter at this record's start |
| 5 | b7 CODED (acap), b6 diagnostics trailer as today, rest 0 |
| 6 | line flags as today |
| 7.. | video, if PAYLOAD: `line_len` raw bytes, the coded bitstream, or araw's lane set |

- **No samples in any record, in acap or araw.** Lines without video stay 9-byte records: they keep the line count and
  the sample index complete for 0.02 MB/s.
- One index per line is enough: a line has ~3 samples, the counter wraps after 1.37 s, and field counters resolve
  longer gaps.
- **Old packet dumps** would be misread. Raise the packet's format version (byte 1 b3:0) and refuse old ones with a clear
  message, or keep a parser for the old layout; first find out what still replays them (`tests/engine_replay`, araw dumps).

## Data path

- **Late cut.** Always start a line with video. Allow a video byte only while record + 64 bytes still fit. If it does
  not fit, write no more video and commit the record as a 9-byte one with VDROP. This covers stalls, noise and growing
  lines without a worst-case size or an audio reserve.
- **Sequential writes.** Leave 9 bytes free at the start of the record, write the video, go back, write the header,
  commit. This replaces `rec_fifo`'s offset adders (`PATCH`). (The trial first forgot to leave the 9 bytes; the
  simulation caught it.)
- **Video FIFO 5.5 KB in acap** (4 KB + 1 KB + 512 B, pointers wrap at 5632, one counter of committed bytes): 11 M4K.
  With the audio FIFO and the LLC-to-IFCLK FIFO that is 13 of 13. araw keeps 4 KB; its freed audio stash becomes the
  audio FIFO.
- **Why an audio FIFO in the FPGA** and not 6 KB of video: an EP1 or I2C command can keep the
  CPU busy, and in the EP8 route the FPGA cannot write while the CPU skips a buffer. 512 B covers ~2.2-2.5 ms; as video buffer it is worth
  only ~0.055 ms.
- **Packetizer, bus-read route.** SLRD = a whole packet waits. On PA7 (synchronised) finish the video packet, drop SLRD, wait
  for PA7 low, send 64 bytes of 16 clocks each with SLWR low, go back. A timeout (~10 us) on PA7 returns the bus to video if
  the CPU goes away; the packet is then kept for the next request.
- **Packetizer, EP8 and direct route.** Between two video packets address EP8 (EP6), wait SETTLE, check "full", write 64
  bytes, go back. ~1 % of the bus. If it is full, try again a few microseconds later, so video is not held up.
- **Coder off** by register 2a; 3e = a new coder id; 33 must report 5.5 KB, as AW no longer describes it.
- **Own files** for FIFO and packetizer. `rec_fifo.v` and `pkt_in.v` stay untouched, so dv, dvout and aplay do not
  change. (dv is at 99 % and depends on its seed.)
- `acap_diag` / `acap_acd`: `acap_acd`'s per-sample trailer has no place in the new records. Drop it, or keep it on the
  old producer (owner).

## Logic (built, trial; EP8 + direct route)

| Image | LEs | LABs | M4K | Setup slack | Seeds tried |
|---|---|---|---|---|---|
| acap | 2,786 (96 %) | 289 of 291 | 13 | +2.6 ns (+2.8 / +3.1 before the header fix) | 5, 2: both pass |
| araw | 2,836 (97 %) | 288 of 291 | 13 | +3.5 / +2.5 ns | 4, 2: both pass |
| acap_pll | 2,777 (95 %) | 291 of 291 | 13 | +3.6 ns | 1 |
| araw_pll | 2,826 (97 %) | 286 of 291 | 13 | +3.1 ns | 4 |

- The bus-read route is not built. It replaces the EP8 branch by a handshake and a byte timer: about the same size (guess).
- All with lint PASS. The araw trial keeps today's admission rule (reserve 32 B) and coder, only without samples and
  stash; the late cut there is not built.
- **Room is tight, not critical:** 124 LEs free in acap, 74 in araw, but nearly every LAB is in use.

If it does not fit in the end, in this order:

1. Drop acap's test generator from the shipped image (168 LEs, built). `fw-acap-capture --test-pattern` and several
   benches use it, so keep it as a development build.
2. `regs_common` without the EP6 counter and latched copies (~150 LEs, estimate in fpga-acap.md).
3. One Rice state instead of two (2.30x instead of 2.45x).

## araw

- Same record layout and audio path, late cut, no sample stash and no copy engine.
- **A cut record breaks MED's reference:** treat it as "not coded" and restart 1-D, as after a gap.
- **Existing bug, fix it in any case:** `pin_acap_on_record` counts every raw record without a payload as malformed.
  Today that also throws away its audio. `test_garbage` in `test_pin_acap.c` expects it ("raw without payload").

## Remove the 30 MHz fallback images

Owner decision, 2026-12-22. At 30 MHz the coder would have only 1.1 cycles per byte. **`dv` and `dvout` stay at
30 MHz**: IFCLK is their PCI clock.

| Where | What |
|---|---|
| `fpga/acap/build.sh`, `acap30.sdc` | the `30`, `raw30`, `diag30` cases, seeds |
| `fpga/aplay/build.sh` | the `30` case |
| `scripts/images-manifest.py`, `src/core/pin_images_manifest.c` | `acap30`, `araw30`, `aplay30`; regenerate |
| `scripts/re/drive-table.txt` | `acap30`, `acap30_pll`, `araw30`, `araw30_pll`, `acap_diag30`, `aplay30` |
| `fpga/sim/run_acap.sh`, `run_aplay.sh` | the 30 MHz benches. Move `raw_deci30` and `bt656_30_synth` to 48 MHz instead of deleting them: they also cover decimation and synthetic lines |
| `tests/test_fx2fw_client.c`, `test_pin_image_ident.c`, `test_pin_fpkt.c` | cases that use those names |
| docs | fpga-acap, fpga-aplay, fpga-images, fpga-tool, building, open-items |

Keep the rule that a development image with "30" in its name or lint entry loads at 30 MHz: it is a safety default.

# Host

**1. EP1 has two users now.** Today `pinnacle_fx2fw_xfer` reads EP1 IN synchronously and gives up after 8 foreign
packets. While audio runs:

- The read loop (`pinnacle_fpkt.c`) also keeps reads queued on 0x81. Bytes 0 = 0x71 go to the audio path; anything else is
  handed to the waiting command (mutex + condition variable). No synchronous read on 0x81 in that time.
- **Every packet ends a transfer:** the descriptor says 512 bytes, the packets have 64. That is 3,200 completions/s; DV
  with 512-byte reads already does ~7,000/s. Queue ~200 ms = 640 reads of 512 B (320 KB).
- Opening a unit where a crashed app left audio running: ignore 0x71 packets without counting them as stale, then send
  AUDIO off. Needed because macOS does not pass on an unchanged SET_CONFIGURATION.

**2. Join before `pin_acap`** (new `src/engine/pin_ajoin.{c,h}`, pure and testable): takes video records and audio
packets in any order and gives `pin_acap` each record with its samples.

- Hold record k until the audio has reached index k+1. If the two are equal it needs none and goes out at once, so a
  stopped codec never blocks the picture.
- Give up on missing samples when a later audio packet has arrived (exact loss), or after ~200 ms without audio (guess;
  must exceed the 40 ms ring plus the host's own delays). They then become a normal gap for the concealment.
- Normal added delay: under 1 ms. After a stall up to ~40 ms: video is current while the ring still drains. Records are
  small (~600 B coded), so 200 ms is ~2 MB.
- `pin_acap_poll` must not emit slots past the join point.

| File | Change |
|---|---|
| `src/core/pinnacle_fx2fw.{c,h}`, `pinnacle_fpkt.{c,h}`, `fx2fw_proto.h` | above; op AUDIO |
| `src/engine/pin_acap.{c,h}` | new layout, samples as a separate argument, CODED lines, raw records without payload; reference encoder and decoder for a line |
| `src/engine/pin_anacap.c`, `pin_rawdec.c` | the join; rawdec parses header and payload itself |
| `src/engine/pin_asrc_anacap.c` | route by board (Deluxe: 05 b4 = 1), AUDIO on after SET_INTERFACE 3 and before 04 b0, coder on |
| `src/core/pinnacle_mode.{c,h}` | queue sizes for the lower rate; third endpoint |
| `src/engine/pin_acapout.c` | the tally by sample count goes |
| `src/engine/pin_devbuf.{c,h}`, its test, `pin_session.c` | FIFO size per image |
| `src/cli/marvin_fpga.c`, `decode/analog/anacheck.c`, `tests/engine/acap_packets.c`, `anacap_synth.h` | read header bytes directly; dumps must store both streams |
| `fpga/sim/check_acap.py`, `check_acapdiag.py`, `check_aclink.py` | the same |

- **Decoding cost:** ~20.7 million codes per second. Expected to be easy on a PC; **measure it on an arm64 phone**,
  since phones use acap only. If it is too slow, `pin_rawdec` shows how to spread records over threads.
- **Bad data:** a code that runs past the record or leaves bytes over = a damaged line, never a crash. Fuzz it.

---

# Steps

## Step 1: hardware probe, the gate

Do this before anything else, on [the 510](#the-test-unit), with development images and a small RAM-only test firmware. Go
down the list and stop at the first route that works. The trial images already contain the EP8 and the direct route; the
bus-read route needs its packetizer branch first.

| | Bus-read route (first) | If not |
|---|---|---|
| a | Does IOB read what the FPGA drives on FD while IFCFG = 11 and the FIFOs run? Send a counting pattern | EP8 route |
| b | Does `GPIFREADYSTAT` b0 follow SLRD in slave FIFO mode? | PA7 only, on a timer |
| c | Is video at 28 MB/s (araw uncoded) free of errors while SLRD toggles? | PA7 only, on a timer |
| d | PA7 as an output: does pad 124 follow it, and does it return to FLAGD? | EP8 route |
| e | Is the byte timing safe? Shift the sampling point clock by clock and find the edges; hours without a wrong byte | slower bytes, else EP8 route |

| | EP8 route (second) | If not |
|---|---|---|
| f | Can the CPU read what the FPGA wrote to EP8 before any commit? The TRM says firmware may edit or skip packets in manual IN mode (9.3.8), but not how that behaves while the master still writes | direct route |
| g | Does EP8FIFOBCH:L count up during a fill, so packets can be taken one by one? | wait for 512 B and copy all 8 packets (~0.2 ms); the FPGA's 2.5 ms covers it |
| h | Does "full" go up at 512 uncommitted bytes, and does the skip clear it at once and free a fresh buffer? | direct route |
| i | Do EP2 / EP6 run with three buffers at 28 MB/s? | direct route |

| | Every route | If not |
|---|---|---|
| j | Does EP1 IN sustain 205 KB/s next to the video, and catch up after a stall? On Windows with the 510; Linux, macOS and Android later | direct route |
| k | Does EP2 alone carry 28 MB/s? The direct route needs it, on the Deluxe in any case | araw coded only there |

**The rest of the plan is the same for all three routes.** With the direct route everywhere, audio survives ~10.8 ms, video
~0.8 ms, and there is no firmware work at all.

### The test unit

- **A 510-USB is on the owner's Windows PC (this PC, WinUSB) and may be used for these tests.** One was attached on 2026-12-22
  (2304:0223). The skill test-with-hardware-device lists two: usb:2-1 (...03502862, the test unit) and usb:1-8 (...82338660,
  with the VCR on composite). Check which one it is with `MarvinCaptureCLI` (device table) before starting.
- The owner's rules in that skill apply: an **independent review before anything new runs on hardware** (new image, new
  firmware), lint before every load, no EEPROM writes, stop at the first failure.
- Make sure no app has the unit open. A replug brings the vendor firmware back after a failed test.

## Then

2. Remove the 30 MHz images (own commit).
3. Write record format, audio packet and op into fpga-acap.md, stream-format.md, fx2-firmware.md; the bitstream into
   codec.md.
4. Host: reference encoder / decoder, new parser, join, EP1 sharing, araw fix; unit tests on synthetic streams.
5. Firmware: op, poll, memory map; `make test` (simulator with the audio input of the chosen route), new embedded images.
6. HDL: coder, FIFO, producer, audio, packetizer; then araw's coder.
7. Simulate (below).
8. Build `acap`, `acap_pll`, `araw`, `araw_pll`; lint; regenerate the manifest. **Firmware, images, manifest and host land
   together:** the app refuses images that are not in the manifest and loads its own firmware.
9. Hardware, then the reference pages, open-items and testing-required; remove the finished parts from this page.

Steps 4, 5 and 6 depend only on step 3 and can be worked on side by side.

## Simulation

- **Bit-exact:** decode every coded line and compare with the stimulus, and re-encode it with the reference encoder: the
  bytes must equal the FPGA's (as `acap_packets` does for araw).
- Inputs: real lines, uniform noise, flat lines with impulses, lines too short or too long, coder off, coder switched
  during a stream.
- **Stalls**, CPU route and direct route: 0.5, 3, 10, 36 and 60 ms. No lost sample up to 36 ms (direct: 10); beyond that the index shows
  the exact gap. Include a stall across a field start and one that ends in the middle of a line.
- **Bus read:** a CPU model with the real polling jitter and instruction timing; every byte checked; CPU that stops in the
  middle of the handshake.
- CPU busy for 2 ms: no lost sample. No VDROP without a stall, coder on and off.
- Join: audio late, early, missing, with gaps on either side, index wrap, codec stopped.
- Every existing bench, including `diag` and `aclink`. Run them in parallel as separate `only NAME` jobs, each with its own
  `ACAP_HOST_BUILD` and `ACAP_STIM`; a full serial run takes 15-20 minutes.
- **Stimulus missing on this PC:** `run_acap.sh` expects `marvincapture-GUI-tests/...avi`, the colour bars and the S-Video
  raw captures; only their READMEs are here, and benches without input are **skipped, not failed**. For BT.656 use
  `composite-pal-510-8660/hw.avi` (`gen_acap_stim.py bt656`), for araw composite its `cap.u8` (`rawdup`). There is no
  S-Video raw capture here: ask the owner, or say in the result that S-Video ran only on `worst`.

Already simulated with the trial (EP8 and direct route; new modules only, a simple FX2 / host model, 162-820 lines per run; not the LLC side or
the real FX2): coder on and off without a stall; stalls of 0.3-0.4 ms uncoded and 0.7-1.0, 5, 39, 42, 45 ms coded; direct
route at 0.7, 0.8, 11, 13 ms; CPU busy for 2.0, 2.6 and 5.5 ms. In every run all CRCs, sequence numbers, delivered lines
and samples were right, and each audio gap matched the index. Uncoded video loses lines at a 0.3 ms stall already.

## Hardware checks

[A 510 is on the Windows PC](#the-test-unit); a 500 and a 700 were on the Linux host (rig lock first).

- 10 minutes each of tape and DVD: 0 lost records, 0 VDROP, no undecodable line, 0 audio gaps; note the USB rate.
- **A/V offset unchanged:** `anacheck --avsync`, today +0.52-0.55 ms, on the CPU and the direct route and after a forced stall.
- Commands during a capture (I2C polls, gain changes): no audio gap, no command timeout.
- An untuned or unlocked input for the worst ratio; coder on against off on a still picture.
- Audio gap counters and the longest gap over a long capture on a loaded PC.
- The device-buffer figure in the tooltip (never yet run on hardware, not even with rev 7).
- The Deluxe on the direct route. An Android phone: decode time, EP1 completions, drops.

## Trial code

Under `C:\Users\Jonas\AppData\Local\Temp\claude\s\502819464954\scratchpad\`. **This is a temp folder: a reboot or clean-up can
delete it.** Copy it first if you want to use it.

| Path | What |
|---|---|
| `t\fpga\acap\trial.v` | all new acap modules (EP8 and direct route; **no bus-read route yet**): `ta_coder`, `ta_fifo`, `ta_audio`, `ta_pkt`, `ta_vprod` |
| `t\fpga\acap\acap.v`, `acap.qsf` | acap's top level with them; build from `t\`: `TAG=_x SEED=5 bash fpga/acap/build.sh` |
| `t\fpga\acap\tb_c.v`, `chk.py` | coder alone against the Python reference (`chk.py gen`, simulate, `chk.py cmp`) |
| `t\fpga\acap\tb_t.v`, `dec.py`, `run_t.sh` | whole data path with stalls, and its checker; runs on the Linux host, e.g. `run_t.sh "+one +stall=39" "+one +stall=11 +a6"` (`+raw` coder off, `+a6` direct route, `+cpu=` busy CPU, ms) |
| `t\fpga\acap\v.raw`, `v.hex` | 1,700 real lines as stimulus |
| `r\fpga\acap\` | araw: `acap.v`, `acap_vprod.v`, `trial.v` (audio + packetizer only); build with `... build.sh raw` |
| `t\fpga\acap\out\`, `r\fpga\acap\out\` | reports and `.rbf` files. `acap_t1*` has the header bug: use `acap_t2` |
| `fx\audio.c` | the firmware routine for the EP8 route (289 B), with `include` / `src` copies to compile it |
| `aud.py` | the audio compression measurement |

## Open questions for the owner

1. `acap_acd` (AC-link diagnostics image): drop it, or keep it on the old record format?
2. Old raw packet dumps: refuse them with a message (simplest), or keep a parser?

Neither blocks steps 1-3.

---

# Later: dv's two free RAM blocks

Owner, 2026-12-22: leave this alone for now. Unchanged from the earlier version of this page; research it in its own
session.

**Question:** can dv use its 2 free M4K (1 KB) for something useful?

**Findings so far** (from our docs and build reports; nothing tried): the blocks are free, the logic to use them is
not. dv has 2,893 of 2,910 LEs (17 left) and routes only with some seeds.

| dv's RAM | M4K |
|---|---|
| stream-1 FIFO (DV / HDV data) | 8 (4 KB) |
| stream-0 FIFO (events, replies) | 1 |
| command queue | 1 |
| PCI target RAM | 1 |
| **free** | **2** |

- **Possible gain as buffer:** at 3.6 MB/s, 1 KB is ~0.28 ms on top of ~3.3 ms (FX2 1.1 + FPGA 1.1 + FW3226 1.1):
  about 8 %.
- **Need so far:** on hardware, 1 ms read pauses were lossless and 5 / 20 ms pauses mostly lossless, with 1-2
  overflows per run ([fpga-dv.md](../reference/fpga-dv.md#buffering-and-back-pressure)).
- DV and HDV are already compressed, so a coder like acap's is no option.
- dvout and aplay use all 13 blocks.

**Ideas:**

| Idea | For | Against |
|---|---|---|
| Stream-1 FIFO of 5 KB (4 + 1) | simplest gain; acap's FIFO may be reusable | an earlier 6 KB trial needed ~40 LEs more than a power-of-two FIFO; dv has 17 |
| **RAM in place of logic:** move registers or tables into one block | frees logic, which is what dv lacks | which ones? Candidate: the I2C reply copy 33-3a (~65 LEs, 8 bytes). Also look at the register read mux and latched counters |
| Both: one block frees the logic, the other gives a 4.5 KB FIFO | uses everything | +0.14 ms only |
| Stream-0 FIFO of 1 KB (1 block) | power of two, so almost free in logic; in dvout 512 B was too small with event hold | is it ever full in dv? |

**To find out:**

1. Is there a real problem? Read 9b (overflows) and 9c (longest Retry run) over long DV and HDV captures under load.
   Rev 8 of dv has these but has not run on hardware yet.
2. How many LEs does moving the reply copy into RAM really free? Build it; estimates are worth little at 99 %.
3. Can the stream-0 FIFO overflow or hold up the bus in practice?
4. How many of ~8 seeds route? A change that leaves only one working seed is not worth 0.28 ms.
5. If dv is rebuilt anyway, dvout's copies of `dv_core`, `pci_core` and `pci_target` could be folded back in
   (open-items).

"Leave it as it is" is an acceptable result if 1 shows no overflows.
