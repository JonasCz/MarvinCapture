# usbtest: the USB stress test image

Design id 6, 48 MHz IFCLK, PRST# held, format version 2, all models. Sources `fpga/usbtest/` (`usbtest.v` top and
registers, `usbtest_gen.v` generator) plus `acap_pkt.v`, `acap_aud.v` and `acap_fifo.v` from `fpga/acap` **unchanged**: packets, FIFO
size and both audio routes are acap's ([fpga-acap.md](fpga-acap.md), [stream-format.md](stream-format.md)), so a change
there means rebuilding this image too. Used by [MarvinUSBtest](../usbtest.md); in the manifest and in git, but not an app image
(no mode-table row, not in `scripts/app-images.sh`).

It drives FD, the FIFO strobes and SDA only. The AC-link, VPO, LLC and PCI pads are no ports: tri-stated inputs. The AC-link
floats meanwhile, so do not pulse the codec's reset (FX2 PD3) under this image.

## Records

Type 1, payload:

| Byte | Field |
|---|---|
| 0 | b0 CUT (the data did not fit), b1 burst phase B, b5:4 pattern |
| 1-4 | u32 LE record counter: every attempt, written or not |
| 5-6 | u16 LE sample index at the record's start |
| 7-9 | u24 LE uptime bits 31:8 at the record's start (5.33 us units) |
| 10.. | data (none when CUT) |

| Pattern | Data |
|---|---|
| 0 PRBS | s = counter ^ 0x1D872B41; byte = s & 255, then s = (s >> 8) ^ T[s & 255] (T: the CRC-32 table, EDB88320) |
| 1 switch | 00 FF 00 FF ... |
| 2 count | (counter + i) & 255 |
| 3 zero | 00 |

Audio sample n (u32, from 0): L = n[15:0], R = ~{n[7:0], n[15:8]} ^ n[31:16]. Verifier: `src/engine/marvin_usbtest.c`.

## Registers

Common registers: [stream-format.md](stream-format.md#common-registers). 04 b1 = generator on (needs b0), 05 b4 = direct audio route.

| Reg | R/W | Power-up | Meaning |
|---|---|---|---|
| 20 | RW | 00 | b1:0 pattern, b2 audio, b3 flat out (waits for room, cuts nothing), b4 burst |
| 21-22 | RW | 1440 | data bytes per record, used within 16..3072 |
| 23-24, 25-26 | RW | 4000 | rate A, B: record bytes per clock x 65536 (record stream = 48 MB/s x rate / 65536; on the wire x 512 / 500) |
| 27, 28 | RW | 0 | records in burst phase A, B minus 1 |
| 29-2a | RW | 999 | audio sample period in clocks minus 1 (999 = 48 kHz; at least 15) |
| 30-31 | R | 0 | video FIFO high-water, bytes |
| 32-33 | R | 0 | longest wait of a full packet's data, 16-clock units, saturates at 21.8 ms |
| 34-37 | R | 0 | records CUT |
| 38-3b | R | 0 | records attempted |
| 3c-3f | R | 0 | samples generated |

- Read the low byte first: it latches the others, and for 30 and 32 clears the maximum. Each counter is latched at its own low
  byte, so in one read of 34-3f the later ones are newer.
- 30-3f start from 0 when the generator starts and are kept after its stop. 10-13 (records dropped whole) are not reset.
- Clearing 04 b1 stops at the end of a record and at a multiple of 120 samples; the FIFOs drain.
- A restart with the streams left on waits until all audio is taken. On the CPU route with the AUDIO op off it therefore
  never starts; turn the streams off first.

## Build and bench

`fpga/usbtest/build.sh` (seed 1): 2,151 logic elements (74 %), 12 / 13 M4K, ifclk setup +4.75 ns, hold +0.86 ns.
`fpga/sim/run_usbtest.sh [-j N] [NAME...]` runs 31 benches (iverilog); each packet file is checked by the host's own
verifier (`tests/engine/usbtest_packets.c`), including injected FD and FIFO errors.
