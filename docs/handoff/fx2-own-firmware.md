# Our own FX2 firmware (`fx2fw/`): design, EP1 protocol, load procedure, review checklist

Date: 2026-12-18. Status: **built and simulated, never run on hardware.** Implements handoff-2026-12-17.md
§8.7 steps 2 ("minimal") and 3 ("full") for the 500/510/700/710 (QFN56 CY7C68013A, takeover without
re-enumeration) and the MovieBox Deluxe (100-pin CY7C68013, original FX2, re-enumerates). Facts about the
vendor firmware: [fx2-vendor-firmware.md](fx2-vendor-firmware.md) (700/500),
[fx2-deluxe-firmware.md](fx2-deluxe-firmware.md) (Deluxe). Licence AGPL-3.0-or-later, sdcc 4.6, plain C
with our own register header (no fx2lib).

## 1. Files and build

| Path | What |
|---|---|
| `fx2fw/Makefile` | `make` builds 4 images ({marvin56, deluxe} x {full, minimal}) and audits each; `make test` adds the host unit tests, descriptor checks and the simulator run of all four |
| `fx2fw/include/fx2regs.h` | FX2 SFR/XDATA register definitions (TRM ch. 15), only what we use |
| `fx2fw/include/fx2fw_proto.h` | **EP1 protocol constants, shared with the host** (plain C) |
| `fx2fw/src/board.h` | BOARD switch: port maps, port-write policy masks, FPGA pin macros (pure macros, host-includable) |
| `fx2fw/src/config.h` | build switches (variant, alt mask, IFCLK default, I2C speed, re-enumeration pulse, FPGA timing) |
| `fx2fw/src/policy.c/.h` | pure safety logic: I2C allow-list, port-write mask, line map, alt check, IFCONFIG value, request lengths |
| `fx2fw/src/main.c` | start-up (takeover or Deluxe cold init), main loop, Deluxe power-sense gate |
| `fx2fw/src/usb.c` | INT2 ISR, EP0 standard requests, alt set-up, FIFORESET, re-enumeration (Deluxe) |
| `fx2fw/src/ep1.c` | EP1 command dispatcher |
| `fx2fw/src/i2c.c` | polled I2C master with timeouts (full only) |
| `fx2fw/src/fpga.c` | Cyclone PS loader: bit-bang (500/700) / UART1 mode 0 (Deluxe) (full only) |
| `fx2fw/src/delay.c` | busy-wait delays |
| `fx2fw/tests/test_policy.c` | host unit test of `policy.c`, built for both boards |
| `fx2fw/tools/mkimage.py` | .ihx -> flat `.bin` + C array; memory-map and start-up checks (fails the build) |
| `fx2fw/tools/static_check.py` | audits the compiled asm: which function writes ports / I2C / IFCONFIG (fails the build) |
| `fx2fw/tools/sim_test.py` | runs an image in ucsim (`s51`) and checks start-up, EP0, alts, EP1 replies |
| `scripts/re/fx2_desc_extract.py` | extracts the descriptors from `ee700.bin`, emits `startup.asm` (vectors, descriptors, info block, and what sdcc would put in a C `main()` module: area order, GSFINAL jump, RAM-clear/XINIT hooks, stack), `--check`, `--verify-bin`, `--compare` |

Outputs per image in `fx2fw/build/<board>-<variant>/` (git-ignored): `fx2fw.ihx`, `fx2fw.bin` (flat RAM
image from 0x0000 = what `pinnacle_fx2_download()` writes), `fx2fw.map`, and
`fx2fw_<board>_<variant>.c/.h` (`const unsigned char fx2fw_<board>_<variant>_image[]`, `..._LEN`).
Needs `sdcc`, `sdas8051`, `python3`, a host `cc`; `s51` for the simulator test.

**For the host-side generator (owner 2026-12-18: a generated C file with the images is committed and
checked against `fx2fw/` when sdcc is present).** Consume, after `make -C fx2fw` (works from any cwd,
exit status 0 = all builds and checks passed):

| Image | Flat binary (load from 0x0000) | Byte array / length |
|---|---|---|
| 500/510/700/710, full | `fx2fw/build/marvin56-full/fx2fw.bin` | `fx2fw/build/marvin56-full/fx2fw_marvin56_full.c/.h` |
| 500/510/700/710, minimal | `fx2fw/build/marvin56-minimal/fx2fw.bin` | `.../fx2fw_marvin56_minimal.c/.h` |
| Deluxe, full | `fx2fw/build/deluxe-full/fx2fw.bin` | `.../fx2fw_deluxe_full.c/.h` |
| Deluxe, minimal | `fx2fw/build/deluxe-minimal/fx2fw.bin` | `.../fx2fw_deluxe_minimal.c/.h` |

Use the `.bin` files (the `.c` arrays are the same bytes). Patch points and the info block:
`fx2fw/include/fx2fw_proto.h` (`FX2FW_PATCH_*`, `FX2FW_INFO_*`). **Deterministic:** a clean rebuild gives
byte-identical `.ihx`, `.bin`, `.c`, `.h` (checked 2026-12-18) — for the same sdcc version (built with
4.6.0 #16555); another sdcc version may legitimately produce different code, so the committed-file check
should report the sdcc version on a mismatch rather than fail silently.

**Test results (2026-12-18, no hardware):** all four images compile with zero warnings (a warning fails
the build); `test_policy` OK for both boards; descriptors byte-identical to `ee700.bin` 0x0060-0x01AF
(Deluxe: exactly the 3 expected patches); `--compare` with `ee500.bin` shows exactly PID low byte and
bMaxPower; static audit OK for all four; simulator OK for all four. The simulator found **two real
bugs, both fixed**: (1) sdcc keeps caller values in r6/r7 across calls to `__naked` asm functions
(`fpga_shift`, `delay_us`), so the FPGA byte counters were never decremented — they now save every register
they use; (2) with no C `main()` sdcc emits no GSFINAL jump and no RAM-clear hooks, so the start-up fell
through into whichever function the linker put first (the 500/700 build worked by luck) and IRAM was not
cleared (after a takeover it holds the vendor's values) — `startup.asm` now supplies both and `mkimage.py`
checks the jump.

## 2. What is byte-identical to the vendor, and how

The descriptor block lives at **the vendor's own RAM addresses**, 0x0060-0x01AF (device 0x0060, qualifier
0x0072, HS config 0x007C, FS config 0x0120, strings 0x0140/0x0144/0x0172), generated from `ee700.bin` by
`fx2_desc_extract.py` into an absolute asm area together with the reset/INT2 vectors. Consequences:

- **PID / power patch points are the vendor's:** 0x006A/0x006B (idProduct), 0x0083 (HS bmAttributes),
  0x0084 (HS bMaxPower). The vendor 700/500 images differ in exactly 0x006A and 0x0084 (`--compare`); the
  vendor does **not** patch the PID at run time on the 700 (its read of EEPROM[3..4] into 0xE034 has no
  reader); the Deluxe vendor image patches 0x006A/0x006B from its C0 EEPROM at 0x50. **We patch per build
  (defaults 0x0212 / 0x0206) and the host patches per model before the load** (it knows the PID it
  enumerated). We never read an EEPROM.
- The config type bytes are patched in RAM exactly as the vendor's reset ISRs do (0x007D / 0x0121 = 02 for
  the current speed, 07 for the other), so an 0xA0 read of 0x0078-0x007F (the Deluxe "GUID",
  `read_guid_a0`) returns the vendor's bytes `ff 40 01 00 09 02 a4 00` at high speed.
- Served with SUDPTR auto mode (TRM §8.7: EP0 max packet 64, word-aligned; all offsets are even; length
  taken from the descriptor and clipped to wLength by the core).
- 16 KB vs 8 KB doesn't matter: the block is below 0x0200.

Not identical, on purpose: GET_CONFIGURATION answers correctly (the 700 vendor answers a stale byte);
SET_INTERFACE to the current alt re-applies it and resets the data toggles (USB requires it; the vendor
skipped it); requests with a wrong bmRequestType, unknown alts, vendor/class requests, SET_DESCRIPTOR,
SYNCH_FRAME and TEST_MODE STALL (the vendor accepted any alt value silently); GET_STATUS(device)
self-powered bit from the current-speed config's bmAttributes (700: HS 0 / FS 1, like the descriptors say).

## 3. Variants and boards

| | minimal (step 2) | full (step 3) |
|---|---|---|
| EP0 + descriptors + alts (EPxCFG/FIFO regs) | yes | yes |
| EP1 ops | PROBE, ECHO, INFO; the others answer `NOT_BUILT` | all |
| port / OE writes | **none** on the 500/700 (Deluxe: the cold init, §9) | only via PORT_WRITE / LINE (policy) and the FPGA loader |
| IFCONFIG | never written | at start-up (48 MHz), on every alt change and on the IFCLK op |
| I2C | **no I2C code linked at all** | allow-list 0x4A / 0x54 / 0xF0 |

`static_check.py` proves the "none" rows on the compiled code: marvin56-minimal writes exactly one of the
audited registers, CPUCS (clock speed, same value as the vendor). Board switch: `BOARD=marvin56` (default) or
`BOARD=deluxe` (Makefile), i.e. `-DBOARD=0/1`; port maps in `src/board.h` from the two vendor-firmware docs.

## 4. Memory map

One map for both boards (the Deluxe's CY7C68013-100AC has 8 KB main RAM, owner confirmed 2026-12-18):

| Range | Use |
|---|---|
| 0x0000-0x0002 | reset vector `LJMP __sdcc_gsinit_startup` |
| 0x0003-0x005B | other 8051 vectors: `RETI` (none is enabled); **0x0043 `LJMP _usb_isr`** (INT2, no autovectoring: we write INTSETUP = 0 because the vendor left AV2EN set, which would rewrite byte 0x0045 of our jump) |
| 0x0060-0x01AF | descriptor block, vendor addresses (INT6 vector 0x0063 lies inside, never enabled — same as the vendor image) |
| 0x01B0-0x01CF | **host info block** (32 bytes, §8) |
| 0x01D0-0x1BFF | code (sdcc HOME/GSINIT/CSEG/CONST/XINIT; `-Wl-bHOME=0x01D0` keeps relocatable code off the absolute areas — the linker does **not** avoid them by itself, found 2026-12-18) |
| 0x1C00-0x1FFF | xdata variables (`--xram-loc 0x1C00 --xram-size 0x400`; 136 bytes used) |
| 0x2000-0x3FFF | unused (FX2LP only) |
| 0xE000-0xE1FF | unused (scratch RAM; the host loader may use it, we don't) |
| IRAM | registers, data, stack (>= 178 bytes free in full) |

Image sizes (what the host writes, `pinnacle_fx2_download`, 512-byte blocks from 0x0000):

| Image | Bytes | Limit |
|---|---|---|
| marvin56-full | 6377 (0x0000-0x18E8) | 7168 (0x1C00) |
| marvin56-minimal | 3545 | 7168 |
| deluxe-full | 6518 | 7168 |
| deluxe-minimal | 3664 | 7168 |

Headroom for the full build: ~850 bytes before 0x1C00. If it grows past that, the 500/700 build can move
the xdata window up (16 KB part), the Deluxe build cannot (8 KB): shrink or split there.

`mkimage.py` fails the build if the image passes 0x1C00, xdata leaves 0x1C00-0x1FFF (i.e. above the
Deluxe's 8 KB), code overlaps the descriptor or info block, the image does not start with LJMP (the core's
`pinnacle_fx2_validate`), or the stack has < 32 bytes. The image never contains xdata or anything at
0xE000+; xdata is initialised by the sdcc start-up.

**Owner's question (2026-12-18): can the spare RAM (12 KB on the A part, ~1 KB on the Deluxe) buffer
packets when the host stalls? And does the Deluxe have less than 4 KB of endpoint buffer?** The endpoint
buffers are separate silicon: both the FX2 and the FX2LP have the same 4 KB of endpoint RAM (8 x 512) next
to the 8 / 16 KB main RAM, so the Deluxe has the same 4 KB of FIFO. Main RAM as an overflow buffer does not
work for streaming: in AUTOIN slave-FIFO mode the data goes FPGA -> endpoint buffer -> USB without the 8051;
to park a packet in main RAM the 8051 must copy it (MOVX with the two autopointers is ~4-5 instruction
cycles a byte = ~2.5 MB/s at best, and the FIFO must be switched to manual commit), which is below the DV
rate (3.6 MB/s) and far below raw analog. And it would add at most ~9 KB = ~2.5 ms at DV, while the host
transfer queue already covers ~0.5 s (handoff §8.7). The lever stays the host queue depth.

## 5. EP1 protocol (version 1.0) — for the host implementation

Constants: `fx2fw/include/fx2fw_proto.h` (include it in the core). EP1 OUT 0x01 / EP1 IN 0x81, bulk,
64 bytes at both speeds. **One request per packet, exactly one reply per request**, always (unlike the
vendor, which drops unknown ops and busy I2C ops). The firmware does not take the next request until the
previous reply has been read by the host.

```
request: [op] [tag] [args...]            (2..64 bytes)
reply:   [op] [tag] [status] [data...]   (3..64 bytes)
```

`tag`: any byte chosen by the host, echoed. **Use a fresh tag per request and discard replies with another
op/tag**: after the takeover a stale vendor reply may still be armed in EP1 IN (a CPU reset does not unarm
IN endpoints, TRM Table 7-1). A request shorter than 2 bytes gets `[op or 0] [0] [BAD_LEN]`.

Status: `00 OK`, `01 UNKNOWN_OP`, `02 BAD_LEN`, `03 BAD_ARG`, `04 REFUSED` (safety policy, nothing
changed), `05 NACK` (I2C), `06 BUS` (I2C bus error / timeout ~50 ms), `07 STATE`, `08 TIMEOUT` (nSTATUS),
`09 NOT_BUILT` (minimal variant), `0A FPGA_FAIL` (CONF_DONE low). Multi-byte values little-endian.

| op | name | request args | reply data (after status) | variants |
|---|---|---|---|---|
| F8 | PROBE | — | 20 bytes: `'M' 'C' 'F' 'W'`, proto major (1), minor (0), fw major, minor, variant (0 min / 1 full), board (0 marvin56 / 1 deluxe), usb flags (b0 high speed, b1 configured), configuration, alt, alt mask, features (b0 ports, b1 I2C, b2 FPGA, b3 IFCLK), FPGA state, IFCONFIG, I2CTL, CPUCS, REVID — reply length 23 | both |
| 47 | ECHO | 0..61 bytes | the same bytes | both |
| 45 | INFO | — | the 32-byte host info block (§8) | both |
| 40 | PORT_READ | — | 7 bytes: IOA, IOD, OEA, OED, IOE, OEE, IOC (the last three 0 on the 500/700) | full |
| 41 | PORT_WRITE | `n`, then n x (`port` `mask` `value`), n = 1..20, length must be 3 + 3n | as PORT_READ, after the writes | full |
| 42 | LINE | `line` `level` (0 low, 1 high, 2 float = OE off) | as PORT_READ | full |
| 43 | IFCLK | `sel`: b0 48 MHz (else 30), b1 invert (IFCLKPOL), other bits must be 0. Stored (used at every alt change) and applied now: if IFCONFIG changes, FIFOs NAKALL -> IFCONFIG -> FIFORESET (OUT buffers re-armed, FIFO contents lost) | IFCONFIG | full |
| 44 | FIFO_RESET | — | — | full |
| 50 | I2C_WRITE | `addr8` `data[0..61]` (0 data = address probe) | number of data bytes ACKed | full |
| 51 | I2C_READ | `addr8` `nr` (1..61) `w[0..8]` (written first, then repeated START + read) | `nr` bytes | full |
| 52 | I2C_SPEED | 0 = 100 kHz, 1 = 400 kHz | I2CTL | full |
| 60 | FPGA_BEGIN | `len32` `flags` (b0 = also take data from EP2 OUT) `pulse16` (nCONFIG low, µs; < 40 -> 50) — 9-byte request | nSTATUS, CONF_DONE | full |
| 61 | FPGA_DATA | 1..62 data bytes (must not exceed the remaining length) | remaining (u32) | full |
| 62 | FPGA_END | `clocks16` extra DCLK cycles | 12 bytes: state, nSTATUS, CONF_DONE, EP2 overrun, remaining (u32), shifted (u32); status `FPGA_FAIL` if CONF_DONE low, `STATE` if bytes remain | full |
| 63 | FPGA_STATUS | — | same 12 bytes | full |
| 64 | FPGA_ABORT | — | — (stops the loader, never touches nCONFIG) | full |

Opcodes 40-64 deliberately avoid the vendor's (01-09, 0c, 80, 81, e0): a command sent to the vendor
firmware by mistake is ignored by it. **PROBE shares F8 with the vendor's version op**: send `f8 <tag>`;
the vendor replies 2 bytes (`f8 65` 700/500, `f8 6f` Deluxe), ours 23 bytes starting `f8 <tag> 00 'MCFW'`.
That is how the host tells the firmwares apart after a replug.

**Ports and lines (full).** PORT_WRITE checks the whole list first (all-or-nothing) against
`board.h`, then applies the triples in order (write the latch before the OE bit to avoid a glitch). Port ids:
0 IOA, 1 IOD, 2 OEA, 3 OED, 4 IOE, 5 OEE, 6 IOC. Host-writable bits:

| | IOA | IOD | OEA | OED | IOE/OEE/IOC |
|---|---|---|---|---|---|
| 500/510/700/710 | 0x0A (PA1 LED, PA3) | 0x0F (PD0-PD3) | 0x0A | 0x0F | — |
| Deluxe | 0x08 (PA3) | 0xFF (PD4-7 are unknown mode lines there) | 0x08 | — (stays 0xFF) | — |

So on the 500/700 **PD6 = nCONFIG, its OE and PD4/PD5 (DCLK/DATA) can only change through FPGA_BEGIN**,
and the inputs PA0 (CONF_DONE) / PD7 (nSTATUS) can never be made outputs. Lines (LINE op): 0 SAA7113 CE
PD0, 1 0x54 reset PD1, 2 **PRST# PD2** (1 = released), 3 codec reset PD3, 4 FPGA I2C-block reset PA3
(**1 = held**), 5 PA1 (700 LED; absent on the Deluxe -> BAD_ARG). LINE drives latch then OE.

**I2C (full).** 8-bit addresses 0x4A/0x4B, 0x54/0x55, 0xF0/0xF1 only (`I2C_ALLOW_*` build switches); the
range 0xA0-0xAF is refused twice (allow-list and again at the START), a compile-time `#error` stops an
allow-list containing it. There is no EEPROM read or write op at all. Polled, every wait bounded (~50 ms),
so a stuck bus returns `BUS` instead of hanging the firmware (the vendor hangs). Default speed: inherited
(vendor never writes I2CTL = 100 kHz); `I2C_START_400K=1` or I2C_SPEED raises it.

**FPGA load (full).** Either over EP1 (FPGA_DATA, 62 bytes per round trip, any alt, also full speed) or,
with flag b0 in alt 0 at high speed, over **EP2 OUT** (512-byte packets, CPU-drained, the vendor's path):

```
FPGA_BEGIN len flags=1 pulse=50     -> nCONFIG low >= 40 us, high, wait nSTATUS high (<= ~10 ms), wait 60 us
bulk OUT 0x02: the .rbf (any packet sizes; total = len; excess is dropped and flagged "overrun")
FPGA_STATUS until remaining == 0
FPGA_END clocks                      -> extra DCLKs, then CONF_DONE; OK iff CONF_DONE high
```

500/700: PD5 = DATA0, PD4 = DCLK, LSB first, ~7 instruction cycles a bit, ~185 KB/s (~0.4 s for the
78 KB vendor-size `.rbf`; vendor ~115 KB/s). Deluxe: UART1 mode 0 at CLKOUT/4, ~1 MB/s, TI wait bounded.
`clocks` (guess): the Cyclone needs DCLK edges after CONF_DONE only with some init settings — 16-300 is
harmless; measure.

## 6. Register values per alt (and their sources)

All from the vendor's alt handlers (fx2-vendor-firmware.md §5, re-read from the disassembly 2026-12-18:
0x0003, 0x0D4B, 0x0E67, 0x143B, 0x0BD2), applied in the vendor's order; bit meanings TRM §15.5-15.6.

| | alt 0 | alt 1 (refused by default, `ALT_MASK=0x0F` enables) | alt 2 | alt 3 |
|---|---|---|---|---|
| first | all EPxFIFOCFG = 0 | same | same | same |
| IFCONFIG (full only) | **0xE3** (48 MHz, default) or 0xA3 after IFCLK op 0 | same | same | same |
| EP2/4/6/8 CFG | A2 / 00 / 00 / 00 | A2 / E0 / A2 / E0 | A0 / 00 / A0 / 00 | E0 / 00 / E0 / 00 |
| PINFLAGSAB / CD | untouched | D8 / FA | 00 / 80 | 00 / 00 |
| FIFOPINPOLAR | untouched | 3D | 3F | 3F |
| FIFORESET | NAKALL, 2, 4, 6, 8, 0 | same | same | same |
| OUTPKTEND skips (arm OUT) | **2 x 0x82** (ours: arms the loader buffers; vendor: none) | 2 x 0x82, 2 x 0x86 | 4 x 0x82, 4 x 0x86 | — |
| EPxFIFOCFG after | 0 (CPU mode) | 30 / 48 / 30 / 48 | 30 / – / 30 / – | 48 / – / 48 / – |
| AUTOINLEN | – | EP4, EP8 = 0x0200 | – | EP2, EP6 = 0x0200 |
| port pins | **none** (vendor: PA3, PD2, PD3) | none (vendor: PRST# released) | none (vendor: PD2 = 0, PD3 = 1, PA3 = 0) | none (same) |

Global (start-up): CPUCS = (CPUCS & 0xE7) | 0x10 (**48 MHz**: CPUCS bits 4:3 = 10; the vendor doc's
"24 MHz" is wrong, TRM §15.4), REVCTL = 0x03 (DYN_OUT, ENH_PKT), AUTOPTRSETUP = 0x07, EP1OUTCFG =
EP1INCFG = 0xA0, USBIE = SUDAV | SUSP | URES | HSGRANT, INTSETUP = 0. 0x30 = OEP1 | AUTOOUT, 0x48 =
INFM1 | AUTOIN, WORDWIDE = 0. **The host now does what the vendor's alt handlers did to the pins**: after
SET_INTERFACE 2/3, LINE codec-reset high, LINE FPGA-block-reset low, LINE PRST# as wanted (released for
1394). SYNCDELAY = 4 NOPs after every FIFO/IFCLK-domain write (vendor uses 4; enough for IFCLK >= 30 MHz).

## 7. Start-up (takeover without re-enumeration, 500/510/700/710)

1. EA = 0; CPUCS 48 MHz; REVCTL; AUTOPTRSETUP. **IOA/IOB/IOD/OEA/OED/I2CTL/PORTACFG are not
   written** (ports keep their values across the CPU reset, TRM §7.4; PD6 = nCONFIG must not glitch, so the
   FPGA keeps its configuration).
   **IFCONFIG (full only) := 0xE3, 48 MHz from the start** (owner 2026-12-18), if it differs from the
   inherited value (vendor: 0xA3 after `0c 01`, 0xDF before). Sequence: FIFORESET = NAKALL, IFCONFIG,
   SYNCDELAY, then the alt set-up's FIFORESET sequence (step 3) releases NAKALL. The TRM documents no
   glitch-free switch of the internal 30/48 MHz mux (§15.5.2, Figure 15-1; §9.2.3 only says the internal
   clock is 30 or 48 MHz and IFCLKOE drives it on the pin), so a short/runt IFCLK pulse on the pin is
   possible during the switch. The FD bus itself is not driven by the FX2 in slave-FIFO mode unless the
   FPGA asserts SLOE, and NAKALL keeps the USB side out, so the only exposure is FPGA logic clocked from
   IFCLK: **the host loads the firmware with streams stopped, and our FPGA images must treat an IFCLK
   change like a reset** (they are (re)loaded after the takeover anyway — vendor bitstreams are not
   supported). Minimal: IFCONFIG is never written.
2. EP1 set-up; EP1 OUT re-armed, discarding any packet the vendor left.
3. INTSETUP = 0. Configuration := 1, alt := 0, or the values in the info block if its flag is set. Apply
   that alt (endpoint/FIFO registers + FIFORESET); **data toggles are not touched** (only SET_INTERFACE /
   SET_CONFIGURATION / CLEAR_FEATURE reset them, as USB requires).
4. Pending USB interrupts: a SETUP that arrived while the 8051 was held (SUDAV) is **kept** and answered;
   everything else is cleared (EXIF.4, USBIRQ, EPIRQ). Then USBIE, EUSB, EA.
5. Main loop: USB events (ISR only flags them), EP1, FPGA EP2 drain. Suspend is ignored (no low-power mode).

## 8. Load procedure for the host (core)

1. Stop all streaming and outstanding transfers on the device; the core sends nothing else during the load.
2. Read what is needed from the vendor firmware first: probe `f8` (expect `f8 65` / `f8 6f`), the GUID
   (vendor op 80 idx 3 on the 700), current configuration/alt.
3. Take the image (`fx2fw_marvin56_full_image`), copy it, **patch**: 0x006A/0x006B = PID (LE),
   0x0083/0x0084 = HS bmAttributes/bMaxPower of the model (700/710: 80/C8; 500: 80/96; 510: read from
   the live config descriptor — unknown; Deluxe: C0/00). Best: patch from the device's own live descriptors
   and **compare 0x0060-0x01AF with what the device returned for GET_DESCRIPTOR** (device, HS config,
   qualifier, strings): refuse to load on any difference — byte identity is what makes takeover work.
4. Optionally fill the info block at 0x01B0: `"MCIB"`, version 1, flags b0 = 1, configuration, alt, the GUID
   (8 bytes, opaque, returned by INFO so the core still has it after an app restart), PID (LE).
5. 0xA0 write CPUCS (0xE600) = 1; **then** write the image in blocks from 0x0000 (even addresses,
   `pinnacle_fx2_download` already does 1 -> blocks -> 0); 0xA0 write CPUCS = 0. Optional read-back of the
   image with 0xA0 upload while CPUCS = 1, before releasing.
6. Immediately: SET_CONFIGURATION(1), SET_INTERFACE(0, wanted alt) — both reset toggles on both sides.
7. Drain EP1 IN once (short timeout) and send PROBE with a fresh tag; accept only `f8 <tag> 00 'MCFW'`.
   No reply within ~100 ms -> power-cycle/replug brings the vendor firmware back (the EEPROM is untouched).
8. From now on only our protocol. Before streaming (alt 2/3): LINE ops for PD3/PA3/PRST#; IFCLK op only to
   leave 48 MHz (with streams stopped: it resets the FIFOs).

Deluxe: the same image load, but our firmware re-enumerates (DISCON 1.5 s, `RENUM_DISCON_MS`), so the core
re-opens by port path as `pinnacle_ensure_fx2` does today; no info-block state needed (configuration 0 at
start).

## 9. Deluxe build (`BOARD=deluxe`)

From fx2-deluxe-firmware.md §9: cold init like the vendor TD_Init (PA3 = 1, PD0/PD1 = 0 then 1, IFCONFIG
0xA3, PORTACFG 0x80, PORTCCFG 0, PORTECFG 0x18, OEA 0x88, OEB 0, OEC 0, OED 0xFF, IOE = 0 / OEE 0x20 =
**nCONFIG held low until the host loads the FPGA**, SCON1 0x20, first-poll values PD6 = PD5 = 1, PD4 = 0,
PD3 = 1, PD2 = 0); re-enumeration (USBCS DISCON | RENUM, 1.5 s, then connect; no retry loop — vendor
retries if no SETUP arrives, guess: not needed); **PC6 power-sense gate** in the main loop (PC6 low ->
DISCON, polarity guess; build flag `DELUXE_PWR_SENSE`, default 1 = vendor behaviour, owner checking the
board); the vendor's per-alt PD4/PD5/PD6 mode-line pattern (`DELUXE_ALT_LINES=1`, roles
unknown); loader on UART1 (TXD1 DCLK, PE4 DATA0), nCONFIG PE5, nSTATUS PE7 and CONF_DONE PE6 (both role
guesses). Descriptors: PID 0x0206, HS bmAttributes 0xC0, bMaxPower 0. I2C refuses 0xA0/0xA1 (its C0 EEPROM
at 0x50) like everything in 0xA0-0xAF. Fits 8 KB (6.5 KB full). Simulator: start-up (incl. the 1.5 s DISCON
pulse), SET_CONFIGURATION, EP0, alts and EP1 checked; the FPGA path only to the nSTATUS timeout (port E
inputs cannot be driven in the 8052 model).

## 10. Risks

- **Takeover not tested anywhere.** If the open handle does not survive on a platform (macOS, WinUSB,
  Android), fallback is re-enumeration (handoff §8.7 "Fallback"), i.e. a build with `BOARD_RENUMERATE`.
- A SETUP arriving during the load: kept if SUDAV was pending; a control transfer whose data stage the
  vendor had started is lost (host timeout, retry). The core must keep the device quiet during the load.
- Stale EP1 IN reply from the vendor (handled by tags) and a possibly half-received EP1 OUT packet
  (discarded).
- I2C engine mid-transaction at the CPU reset (vendor ISR-driven): our first transaction waits for STOP
  (bounded) and returns `BUS` if the engine is stuck; no automatic bus recovery (no clocking-out of SDA).
- nSTATUS / CONF_DONE pin roles on the Deluxe are guesses; on the 700 they are from the vendor code.
- IFCLK changes (start-up to 48 MHz, IFCLK op): FIFOs are NAKALLed and reset around the write, but a runt
  IFCLK pulse is possible (no documented glitch-free switch); only with streams stopped. Whether our FPGA
  images run their FIFO logic from IFCLK at 48 MHz with timing margin is an FPGA-side check.
- SYNCDELAY sized for internal IFCLK >= 30 MHz; an external/stopped IFCLK would need more.
- Suspend not implemented (bus-powered compliance: the 700 claims 400 mA bus power at HS; suspend
  current limits ignored, as before? The vendor did enter idle on suspend).
- `delay_us` is approximate (~17 % long), nSTATUS timeout ~10-12 ms.

## 11. Mandatory independent review before the first load (checklist)

Reviewer gets the source, this doc and the two vendor-firmware docs — not our conclusions.

- [ ] No code path writes I2C address bytes 0xA0-0xAF (i2c.c `i2c_addr`, policy.c, compile-time guard);
      no EEPROM op exists; minimal links no I2C code (`static_check` output).
- [ ] On the 500/700 nothing but `fpga_begin` writes PD6 or OED bit 6; minimal writes no port/OE register
      at all; start-up writes no port register (`static_check`, `sim_test` "start-up keeps").
- [ ] INTSETUP is cleared before EUSB/EA; vector 0x0043 is a plain LJMP; all other vectors RETI.
- [ ] Descriptor bytes 0x0060-0x01AF identical to the device (`--verify-bin`, plus the host-side compare).
- [ ] Code does not overlap 0x0060-0x01CF; image < 0x1C00; xdata in 0x1C00-0x1FFF (`mkimage.py`).
- [ ] EP0: every request either ACKs (HSNAK cleared) or STALLs; SUDPTR only to even addresses; GET_STATUS
      / feature on unknown endpoints STALL; SET_INTERFACE validates interface 0 and the alt mask.
- [ ] Alt register values match §6 and the vendor disassembly; FIFORESET sequence; OUT arming counts.
- [ ] `__naked` functions save every register they touch; ISR does no calls and only sets flags.
- [ ] Every loop waiting on hardware is bounded except the main loop (I2C, nSTATUS, UART1 TI).
- [ ] PORT_WRITE all-or-nothing; LINE refuses OE changes outside the policy.
- [ ] Load procedure (§8): CPUCS = 1 before any code write; patch + compare before load.

## 12. Decisions / open points for the owner

Decided by the owner 2026-12-18: (1) alt plan accepted; (3) IFCLK 48 MHz from the start (done: start-up
and every alt change, IFCLK op to drop to 30); (5) GUID stash in the info block accepted; (6) a generated C
file with the images is committed by the host side and checked against `fx2fw/` when sdcc is present
(output paths and determinism: §1). Still open:

1. ~~**Alt usage**~~ accepted.
2. **Pins in alts**: our alts don't touch PRST#/PA3/PD3; the host sets them with LINE. OK, or should
   alt 2/3 set PD3 = 1 / PA3 = 0 like the vendor (one build switch away)?
3. ~~**IFCLK default**~~ 48 MHz (decided).
4. **I2C default speed**: inherited 100 kHz, host raises to 400. Or start at 400 (`I2C_START_400K=1`)?
5. ~~**GUID after takeover**~~ info-block stash (decided).
6. ~~**Generated images in git**~~ committed generated C file, host side (decided).
7. **Deluxe** (open, owner checking the board): the vendor's PD4-PD6 per-alt pattern (`DELUXE_ALT_LINES`,
   default 1) and the PC6 DISCON gate (`DELUXE_PWR_SENSE`, default 1) — both build flags, default = vendor.
8. Suspend: implement real suspend (idle) or leave as is?

## 13. Changes needed outside `fx2fw/` (for the lead / core agent)

- Core: an embed of `fx2fw_<board>_<variant>_image` (CMake rule running `make -C fx2fw` or committed
  arrays), the patch + compare + load + probe sequence of §8 (`pinnacle_fx2_download` already does the
  CPUCS sequence), and an EP1 client for §5 including `fx2fw_proto.h`. The core guard
  (`pinnacle_cfg_guard.h`) refuses vendor op 81 / EEPROM-range writes — keep it for the vendor firmware;
  our opcodes need their own allow-list there.
- `pinnacle_device.c` `read_guid_a0` on the Deluxe keeps reading the same bytes (descriptor layout kept).
- `.gitignore`: `fx2fw/build/` is covered by `fx2fw/.gitignore`.
