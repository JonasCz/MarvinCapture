# MarvinUSBtest: USB stress test

A command-line developer tool (not packaged in releases). It loads the FPGA image `usbtest`
([reference/fpga-usbtest.md](reference/fpga-usbtest.md)), which generates video records and audio samples at a set rate
through the FIFOs, packetizer and audio routes of our analog capture image, and verifies every byte on the host.
No video or audio source is needed, and nothing is stored in the unit; the next program that opens it loads its own image.

    MarvinUSBtest                            the default ramp: 9 steps of 5 s
    MarvinUSBtest --soak 1h                  one rate (23 MB/s), a line per minute
    MarvinUSBtest --rate 23,28 --time 30s    chosen rates (max = flat out)
    MarvinUSBtest --json result.json         the same as JSON (no serial number in it)

`--help` lists all options. The program stays in `build/windows-x86_64/core` (Windows) or `dist` (macOS, Linux). The
image and its `.lint` are looked for in `firmware/` next to the program, in `./firmware`, and in `fpga/usbtest/out` of the
source tree it was built from: on another PC, copy both files.

## Steps

| MB/s on the wire | Stands for |
|---|---|
| 9, 13, 18 | acap, coded: VHS; a clean source or DVD; noisy |
| 23 | acap, coded, worst noise |
| 28 | araw, uncoded |
| 33, 38, 42 | headroom |
| flat out | as fast as image and bus go; the image itself ends at about 44 (CPU route) to 45 MB/s (no audio) |

## Result

| Result | Exit | When |
|---|---|---|
| PASS | 0 | nothing below |
| MARGINAL | 6 | loss at a step above 23 up to 28 MB/s, or flat out; or no loss, but up to 28 MB/s the video FIFO passed 75 % or the FX2's audio ring 50 % |
| FAIL | 4 | any corruption, any loss at 23 MB/s or below, or the generator did not make what was asked |
| INCOMPLETE | 5 | a step has no readable end, or not all steps ran |
| - | 1, 2, 130 | usage, device error, Ctrl-C |

Loss at a paced step above 28 MB/s only lowers "clean up to".

Reading the lines of a step:

- **video / audio lost**: records / samples that never came. "on USB" = packets that left the unit and did not arrive;
  "unit dropped" = the unit's FIFO was full. **cut** = records sent without their data because the FIFO was nearly full.
  **bad** = arrived with wrong content (corrupt, duplicate, malformed).
- **FIFO quartiles**: packets sent with the video FIFO below 1/4, 1/2, 3/4, and above; **high-water** of 5,632 bytes.
- **longest wait**: how long a full packet waited in the unit for the bus (saturates at 21.8 ms). About 0.02 ms is normal on
  the CPU route: the FX2 reading an audio packet.
- **delay**: arrival against the unit's clock, relative to the fastest one. **read gap**, **queue empty**, **event gap**: the
  host's reads; an event gap of about 60 ms at a step's start or end is normal.
- **audio ring**: high-water of the FX2's 116 packets (36 ms), CPU route only.

A step is judged up to a mark: the unit's counters are read while the generator still runs, and everything up to them
must arrive.

## Forced stalls

`--stall MS[/EVERY]` stops the host's reads. Reads already queued go on, so a short stall never reaches the unit: the tool
prints how much the queue covers. To see the unit's own buffers use a small queue (`--queue-ms 20`, video) or a stall
longer than the queue (audio: 640 reads = 200 ms, then the 36 ms ring).

## Measured

2026-12-22, 510-USB on Windows 10, AMD xHCI controller (1022:149C), directly on the PC, 275 x 8 KiB reads per endpoint
unless noted, 5 s per step (3-6 s in some runs):

| Run | Result |
|---|---|
| Ramp 9-42 MB/s and flat out, CPU route | no loss, no corruption; flat out 43.76 MB/s. FIFO high-water 1,252 bytes at 9, 2,389 at 23, 2,574 at 28, 3,903 at 42 |
| Direct route 9, 23, 28, 38, flat out | no loss; flat out 44.67 MB/s |
| No audio, 23 and flat out | no loss; flat out 45.06 MB/s |
| Bursts (1.5 x / 0.5 x) at 18, 23, 28 | no loss, high-water 2,904 bytes at 28 |
| Register reads all the time, 23 and 28 | no loss |
| Pattern 00 FF, 23 and 28 | no loss |
| Pattern 00 FF, 42 MB/s, 4 steps | 37 to 84 of ~78,400 records cut or dropped in every step; PRBS (4 steps) and zeros (2) none |
| Stall 100 ms at 23, queue covers it | no loss |
| Stall 25 / 60 ms at 23, queue 8 ms | about 270 / 815 records lost or cut per stall, all counted by the unit; none lost on USB |
| Stall 220 / 300 ms at 9 (audio reads 200 ms) | ring 62 %, no loss / ring full, 64 ms of audio lost per stall, as calculated (300 - 200 - 36) |
| **Soak, 1 hour at 23 MB/s, CPU route** | 82.8 GB: 56,235,040 records and 172,812,263 samples made, all arrived, no corruption. FIFO high-water 2,436 bytes, audio ring 3 %, longest read gap 3 ms |

The 00 FF loss at 42 MB/s fits USB bit stuffing (a run of six 1 bits costs an extra bit), which leaves less than 42 MB/s of
margin; that cause is not proven. Nothing we capture comes near that rate.
