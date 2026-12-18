# Our own FX2 firmware (`fx2fw/`): design, EP1 protocol, load procedure, review checklist

Date: 2026-12-18. Status: **built and simulated, never run on hardware.** Firmware 0.3, protocol 1.2
(front-LED engine §5a, PA3 on bus reset / SET_CONFIGURATION §5b, PC6 = VBUS on the Deluxe). Implements handoff-2026-12-17.md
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
| `fx2fw/src/ports.c` | port latch shadows: the only whole-byte IOA/IOD/IOE writer (full only; review fix S1) |
| `fx2fw/src/delay.c` | busy-wait delays |
| `fx2fw/src/led.c` | front LED (700/510/710, full only): Timer 2 PWM ISR on PA1, state priority, EP1 LED op (§5a) |
| `fx2fw/src/led_pat.c/.h` | LED pattern engine, pure logic (step tables, ramps, gamma), host-testable |
| `fx2fw/tests/test_led.c` | host unit test of `led_pat.c` (tables, timing, ramps, repeat, gamma, a C model of the ISR) |
| `fx2fw/tools/led_vector.py` | points the Timer 2 vector 0x002B of the generated `startup.asm` at `_led_isr` (LED builds only) |
| `fx2fw/tests/test_policy.c` | host unit test of `policy.c`, built for both boards |
| `fx2fw/tools/mkimage.py` | .ihx -> flat `.bin` + C array; memory-map and start-up checks, XINIT/XISEG/PSEG empty (fails the build) |
| `fx2fw/tools/static_check.py` | audits the compiled asm: which function writes ports / I2C / IFCONFIG; whole-byte IOx only via the shadow (shadow stored before the port write); no read-modify-write of IOA/IOD/IOE (byte RMW or PAx bit op anywhere; PDx bit ops only the FPGA loader's PD4-PD6, never in an ISR); the LED ISR's IOA write = `sh_ioa` with PA1 replaced; I2C last-byte read right after STOP (fails the build); `--selftest` seeds 8 violations, each must be caught |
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

**Review fixes (2026-12-18, independent review B1, S1-S5, nits; no hardware).** All in `make test`:

| Finding | Fix | Test |
|---|---|---|
| B1 IFCONFIG written at start-up and on every alt (IFCLK = FW3226 PCLK, max 33 MHz; running FPGA built for 30 MHz) | never written at start-up / alt / SET_CONFIGURATION; one writer `usb_ifconfig_write` (usb.c), reached only from the IFCLK op (FPGA unconfigured) and FPGA_BEGIN with `SET_IFCLK` (nCONFIG low); `IFCLK_DEFAULT` removed (`#error` if given); the Deluxe cold init now drives nCONFIG (PE5) low before its IFCONFIG write | sim: IFCONFIG 0xA3 after start, alt 0/2/3, SET_CONFIGURATION; static_check: IFCONFIG writer list |
| owner: 48 MHz only with the FW3226 in reset | policy `pol_prst_ok`: 48 MHz refused unless PD2 latch (shadow) low and OED.2 on; LINE / PORT_WRITE that would release PRST# refused at 48 MHz | test_policy + sim (both boards): 48 with PRST# released -> REFUSED, release at 48 -> REFUSED (LINE high, PORT_WRITE, mixed list; OE-off counts as released in test_policy), 30 MHz -> both OK |
| S1 whole-byte IOx writes re-latch pin reads | latch shadows in `ports.c` (initialised from the inherited values), every IOA/IOD/IOE byte write from the shadow; 500/700 IOD bit 6 (nCONFIG) forced 1; Deluxe IOE (PE5 nCONFIG) shadow bit 5 changed only by the loader | sim: PD6 pin reads low, PORT_WRITE latches 0xCF from the shadow; static_check fails any other IOA/IOD/IOE byte write |
| S2 BERR -> STOP -> endless STOP wait | BERR: no STOP (the engine already floated the bus, TRM 13.5.2.1); next transaction skips the STOP wait when BERR is set and re-STARTs (TRM 13.5.3 step 1 = the recovery attempt); every wait bounded; reply `BUS` | sim: BERR -> BUS with STOP clear; STOP+BERR stuck -> START attempted (I2DAT = address) |
| S3 last read ~13 cycles after STOP | `I2CS |= STOP; last = I2DAT;` — 2 instructions apart | static_check checks the compiled sequence |
| S4 data byte with START still set | `put_byte` returns `BUS` if I2CS.START is set | sim: data byte never reaches I2DAT |
| S5 FPGA_BEGIN in any alt | alt 0 only (`STATE`) | sim: alt 3 -> STATE |
| nits | `USBIRQ = irq` (only the bits read); a pending SUDAV for the core's own 0xA0 request is dropped at start-up; mkimage fails on non-empty XINIT/XISEG/PSEG (sdcc start-up would load `__XPAGE` into SFR 0xA0 = IOC) | sim: USBIRQ, 0xA0 SETUP not STALLed; make test: negative mkimage run |

**Re-review fixes (2026-12-18, independent re-review of 061a906 + dv-image review; no hardware; fw 0.2,
protocol still 1.1).** All in `make test` / the host ctests:

| Finding | Fix | Test |
|---|---|---|
| R1 shadows initialised from pin reads (an OE = 0 bit's shadow is whatever the pin floats at); an OE enable drove the stale vendor latch (PRST# floated: latch 1, pin 0 -> OED.2 = 1 drove PD2 high while the interlock saw 0 and allowed 48 MHz) | `ports.c`: known-bit masks `sh_known_a/d`. 500/700 takeover: shadow from the pins, but **every bit "unknown until written"** (known = 0). Any whole-byte write latches the whole shadow (known = 0xFF). `ports_write(OEA/OED)` writes IOx = shadow **before** any OE bit goes 0 -> 1, so a newly driven pin always drives the shadow. `pol_prst_held` counts PD2 as held only with OED.2 = 1, shadow bit 0 **and known**; PORT_WRITE's dry run tracks known too. Consequence: after a takeover the host must LINE PRST# low once before any IFCLK change (`load_image` does) | test_policy (known/unknown); sim: takeover 48 MHz -> REFUSED until LINE PRST# low; PRST# floated + stale latch: PORT_WRITE OED.2 latches the shadow first (IOD 0xCF -> 0xCB), then 48 MHz OK |
| R2 Deluxe shadows read from the pins right after the cold init (stale 1 -> first mode-line write releases PRST#) | cold init writes whole bytes from constants (`BOARD_IOA_INIT` 0x08, `BOARD_IOD_PRE` 0x00, `BOARD_IOD_INIT` 0x6B = the vendor TD_Init / first TD_Poll values), `ports_init` copies the constants (known = 0xFF), no pin read | sim (Deluxe full): ports 0x6B / 0x08 / OED 0xFF after the cold init; pins forced to 0xFF at `ports_init` -> alt-0 mode lines still write 0x6B (PD2 held) |
| R3 inherited IFCONFIG may be the vendor boot 0xDF (3048MHZ set, IFCLKOE = 0) | "48 MHz" now means IFCLK **driven out** at 48 MHz (`pol_ifclk_out48`: IFCONFIG & 0xE0 == 0xE0); FPGA_BEGIN without `SET_IFCLK` -> `STATE` when IFCLK is not driven out (`pol_ifclk_out`); the host (`load_image`) always sends `SET_IFCLK`; owner direction: **any** IFCONFIG change (30 MHz, inversion, 0xDF -> 0xA3) needs PRST# held (writing the current value needs nothing). Host mirror: `maybe_48` uses 0xE0, `ifclk_change_needs_prst` | test_policy; sim: 0xDF -> PRST# release OK, BEGIN without SET_IFCLK -> STATE (IFCONFIG, nCONFIG untouched), 0xDF -> 0xA3 refused released / OK held; 30 MHz inverted with PRST# released -> REFUSED; client test: load_image BEGIN flags carry SET_IFCLK (also an unknown design), 0xDF fake |
| dv review: alt 0 left FIFOPINPOLAR at its reset value 0 (SLOE active-low: an FPGA image holding SLOE low makes the FX2 drive FD -> contention) | `apply_alt` writes `FIFOPINPOLAR_IDLE` (0x3F, the vendor streaming value, config.h) first in **every** alt incl. alt 0 and so at start-up / takeover; alt 1 then sets 0x3D (SLOE stays active-high). PA3 untouched (alts never move pins). TRM §9.3 / §15.15: polarity is a plain R/W register, only SYNCDELAY required; written with FIFOs in manual mode, before the alt's FIFORESET | sim: FIFOPINPOLAR 0x00 inherited -> 0x3F after start-up and after SET_INTERFACE 0 |
| nit: PORT_WRITE `3 + 3n` wraps in 8 bits (n = 105 -> 62) | `n > 20` -> BAD_LEN before the length check | sim: n = 105, 62 bytes -> BAD_LEN |
| nit: IFCONFIG < 1 µs after nCONFIG low | `delay_us(5)` before the IFCONFIG write (cold init, fpga_begin) | — (timing) |
| nit: "only FPGA_BEGIN moves nCONFIG" | corrected (board.h, ports.c, §5): a takeover inside the vendor's nCONFIG-low window (`0c 01` .. op 05) is ended by the first whole-byte IOD write (PD6 forced 1); harmless, CONF_DONE stays low | — |
| nit: USBIRQ race at start-up | EXIF.USBINT cleared **before** USBIRQ is read, so a request landing after the read re-raises INT2 (was: could be lost). A double handling is not possible: the ISR and the start-up merge into the one `usb_ev` bit before the first `usb_poll` | — (no USB core in the simulator) |
| nit: `pinnacle_fx2ram_release` cleared `held` when CPUCS = 0 failed | `held` stays set on failure (retry possible); the process lock is dropped anyway (a dead unit must not block later sessions) | test_fx2ram: failed release -> still held, retry OK |

Sizes after these fixes: marvin56 full 7280 B (was 7098), minimal 3161 B; Deluxe full 7457 B (was 7286),
minimal 3286 B; all under the 0x1E00 (7680 B) code limit.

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
| IFCONFIG | never written | **never at start-up or on alt changes** (inherited); only the IFCLK op (FPGA unconfigured) and FPGA_BEGIN with `SET_IFCLK` (nCONFIG low); 48 MHz only with PRST# held (§5) |
| I2C | **no I2C code linked at all** | allow-list 0x4A / 0x54 / 0xF0 |
| front LED (PA1) | none (LED op `NOT_BUILT`) | 500/700 build: LED engine, started only for PID 0212 / 0223 / 0224 (§5a); Deluxe: none |
| PA3 on bus reset / SET_CONFIGURATION | not touched | driven high (§5b) |

`static_check.py` proves the "none" rows on the compiled code: marvin56-minimal writes exactly one of the
audited registers, CPUCS (clock speed, same value as the vendor). For full it proves: IFCONFIG only in
`usb_ifconfig_write` (+ the Deluxe cold init), IOA/IOD/IOE whole bytes only in `ports.c` (+ Deluxe cold init). Board switch: `BOARD=marvin56` (default) or
`BOARD=deluxe` (Makefile), i.e. `-DBOARD=0/1`; port maps in `src/board.h` from the two vendor-firmware docs.

## 4. Memory map

One map per board since 0.3 (the Deluxe's CY7C68013-100AC has 8 KB main RAM, owner confirmed 2026-12-18; the
500/700 FX2LP has 16 KB):

| Range | Use |
|---|---|
| 0x0000-0x0002 | reset vector `LJMP __sdcc_gsinit_startup` |
| 0x0003-0x005B | other 8051 vectors: `RETI` (none is enabled); **0x0043 `LJMP _usb_isr`** (INT2, no autovectoring: we write INTSETUP = 0 because the vendor left AV2EN set, which would rewrite byte 0x0045 of our jump); **marvin56-full only: 0x002B `LJMP _led_isr`** (Timer 2, `tools/led_vector.py`) |
| 0x0060-0x01AF | descriptor block, vendor addresses (INT6 vector 0x0063 lies inside, never enabled — same as the vendor image) |
| 0x01B0-0x01CF | **host info block** (32 bytes, §8) |
| 0x01D0-0x1DFF (Deluxe) / 0x01D0-0x3DFF (500/700) | code (sdcc HOME/GSINIT/CSEG/CONST; `-Wl-bHOME=0x01D0` keeps relocatable code off the absolute areas — the linker does **not** avoid them by itself, found 2026-12-18) |
| 0x1E00-0x1FFF (Deluxe) / 0x3E00-0x3FFF (500/700, since 0.3) | xdata variables (`--xram-size 0x200`; Deluxe 136 bytes used, marvin56-full 200) |
| 0xE000-0xE1FF | unused (scratch RAM; the host loader may use it, we don't) |
| IRAM | registers, data, stack (>= 178 bytes free in full) |

Image sizes (what the host writes, `pinnacle_fx2_download`, 512-byte blocks from 0x0000):

| Image | Bytes | Limit |
|---|---|---|
| marvin56-full | 8410 (LED engine ~1.1 KB) | 15872 (0x3E00, FX2LP) |
| marvin56-minimal | 3173 | 15872 |
| deluxe-full | 7499 (181 B left) | 7680 (0x1E00) |
| deluxe-minimal | 3298 | 7680 |

(Firmware 0.3. Before the LED engine: 7280 / 3161 / 7457 / 3286.) **Two maps since 0.3:** the 500/510/700/710
(FX2LP CY7C68013A, 16 KB) build has code up to 0x3DFF and xdata at 0x3E00-0x3FFF (`--ram-top 0x4000`); the
Deluxe (original FX2, 8 KB) keeps code up to 0x1DFF and xdata at 0x1E00-0x1FFF. Moved for the LED engine,
which exists only in the marvin56-full image; the host already loads up to 0x4000 for these units
(`PINNACLE_FX2RAM_CODE_END_LP`). Deluxe full headroom: 181 bytes (`--opt-code-size` did not shrink anything,
checked 2026-12-18); past that: split or drop there.

`mkimage.py` fails the build if the image passes the code limit, xdata leaves its window or the part's RAM
(`--ram-top`: 0x2000 Deluxe, 0x4000 FX2LP), code overlaps the descriptor or info block, the image does not start with LJMP (the core's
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

## 5. EP1 protocol (version 1.2) — for the host implementation

**1.2 vs 1.1 (firmware 0.3; app, firmware and bitstreams ship together, owner: no compatibility kept).**
(a) New op `46 LED` (§5a); PROBE feature bit b5 `FX2FW_FEAT_LED` = the LED engine runs on this unit.
(b) PA1 is no longer host-writable on any board: LINE 5 (`aux`) answers `BAD_ARG`, PORT_WRITE of IOA/OEA
bit 1 `REFUSED` (the LED engine owns PA1 on the 700/510/710; on the 500 it is never driven). (c) PROBE usb
flag b3 renamed `FX2FW_USBF_VBUS` (was `EXT_POWER`, same bit): Deluxe PC6 is the USB 5 V rail through a
divider (owner measured 2026-12-18), not the power brick; informational. (d) PA3 is driven high on a USB bus
reset and on SET_CONFIGURATION (§5b).

**1.1 vs 1.0 (review fixes, backward compatible for a 1.0 host):** request/reply layouts unchanged; no new
status code. (a) FPGA_BEGIN flags gain `SET_IFCLK` (b1) and an IFCLK selector in b3:2 (a 1.0 host sends 0
there); PROBE feature bit b4 `IFCLK_AT_LOAD` and minor = 1 announce it. (b) FPGA_BEGIN now answers `STATE`
outside alt 0 (was: EP1 path in any alt). (c) IFCLK op answers `STATE` while CONF_DONE is high or a load is
active, `REFUSED` for any change with PRST# not held (fw 0.2; 1.1 first release: 48 MHz only); it is no longer "stored for the next alt change".
(d) LINE / PORT_WRITE answer `REFUSED` when the result would release PRST# while IFCLK is driven out at
48 MHz. Firmware 0.2 (same protocol 1.1, stricter): any IFCONFIG change needs PRST# held and written by us
since the takeover; FPGA_BEGIN without `SET_IFCLK` answers `STATE` while IFCLK is not driven out (0xDF).
(e) PROBE usb-flags byte (data[10]) gains `FX2FW_USBF_PWR_SENSE` (b2: the board senses external power —
Deluxe only; 0 on the 500/700 = not applicable) and `FX2FW_USBF_EXT_POWER` (b3: Deluxe PC6 high; 1.2 renames
it `FX2FW_USBF_VBUS`: PC6 is VBUS, not the brick). INFO is unchanged (it returns the host's own block verbatim, 32 bytes).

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
| F8 | PROBE | — | 20 bytes: `'M' 'C' 'F' 'W'`, proto major (1), minor (1), fw major, minor, variant (0 min / 1 full), board (0 marvin56 / 1 deluxe), usb flags (b0 high speed, b1 configured, b2 VBUS sense present (Deluxe), b3 VBUS present (Deluxe PC6 high)), configuration, alt, alt mask, features (b0 ports, b1 I2C, b2 FPGA, b3 IFCLK, b4 IFCLK at FPGA load, b5 LED engine running), FPGA state, IFCONFIG, I2CTL, CPUCS, REVID — reply length 23 | both |
| 47 | ECHO | 0..61 bytes | the same bytes | both |
| 45 | INFO | — | the 32-byte host info block (§8) | both |
| 46 | LED | `kind` `flags` `repeat` [data]: kind 0 AUTO, 1 BUILTIN (data = pattern id 0..7), 2 RAW (data = 1..29 steps of 2 bytes), 3 STATUS; 5..63 bytes (§5a) | 4 bytes (OK only): running pattern, host pattern (ff = none), level, state bits (b0 suspended, b1 I2C bus error, b2 data flowing) | full, 700/510/710 (else `NOT_BUILT`) |
| 40 | PORT_READ | — | 7 bytes: IOA, IOD, OEA, OED, IOE, OEE, IOC (the last three 0 on the 500/700) | full |
| 41 | PORT_WRITE | `n`, then n x (`port` `mask` `value`), n = 1..20, length must be 3 + 3n | as PORT_READ, after the writes | full |
| 42 | LINE | `line` `level` (0 low, 1 high, 2 float = OE off) | as PORT_READ | full |
| 43 | IFCLK | `sel`: b0 48 MHz (else 30), b1 invert (IFCLKPOL), other bits must be 0. Only while the FPGA is unconfigured (CONF_DONE low, no load active), else `STATE`; any change of IFCONFIG only with PRST# held (driven low, written by us since the takeover), else `REFUSED`; the current value is accepted as is. If IFCONFIG changes: NAKALL -> IFCONFIG -> FIFORESET (OUT buffers re-armed, FIFO contents lost). Never re-applied on alt changes | IFCONFIG (also on errors) | full |
| 44 | FIFO_RESET | — | — | full |
| 50 | I2C_WRITE | `addr8` `data[0..61]` (0 data = address probe) | number of data bytes ACKed | full |
| 51 | I2C_READ | `addr8` `nr` (1..61) `w[0..8]` (written first, then repeated START + read) | `nr` bytes | full |
| 52 | I2C_SPEED | 0 = 100 kHz, 1 = 400 kHz | I2CTL | full |
| 60 | FPGA_BEGIN | `len32` `flags` `pulse16` (nCONFIG low, µs; < 40 -> 50) — 9-byte request. flags: b0 also take data from EP2 OUT (high speed); b1 `SET_IFCLK`: switch IFCLK while nCONFIG is low to the selector in b3:2 (IFCLK op `sel` << 2; a selector without b1 = `BAD_ARG`). **Alt 0 only** (`STATE`). An IFCONFIG change with PRST# not held -> `REFUSED` before nCONFIG moves; without `SET_IFCLK` while IFCLK is not driven out (IFCONFIG 0xDF) -> `STATE`. The host always sends `SET_IFCLK` | nSTATUS, CONF_DONE | full |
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
| 500/510/700/710 | 0x08 (PA3; PA1 = LED engine since 1.2) | 0x0F (PD0-PD3) | 0x08 | 0x0F | — |
| Deluxe | 0x08 (PA3) | 0xFF (PD4-7 are unknown mode lines there) | 0x08 | — (stays 0xFF) | — |

So on the 500/700 **PD6 = nCONFIG, its OE and PD4/PD5 (DCLK/DATA) can only change through FPGA_BEGIN**,
and the inputs PA0 (CONF_DONE) / PD7 (nSTATUS) can never be made outputs. Lines (LINE op): 0 SAA7113 CE
PD0, 1 0x54 reset PD1, 2 **PRST# PD2** (1 = released), 3 codec reset PD3, 4 FPGA I2C-block reset PA3
(**1 = held**), 5 PA1 (since 1.2 absent on both boards -> BAD_ARG: the LED engine's). LINE drives latch then OE.

**IFCLK and the FW3226 (full; owner 2026-12-18).** IFCLK is also the FW3226's PCI clock (PCLK, max 33 MHz;
measured: fpga-own-design.md §2.1) and the clock the running FPGA image was built for (vendor 30 MHz,
IFCONFIG 0xA3). So the firmware keeps the inherited IFCONFIG and the **host chooses the IFCLK per FPGA image
at FPGA-load time** (FPGA_BEGIN `SET_IFCLK`, switched while nCONFIG is low, so no FPGA logic sees the switch;
or the IFCLK op while the FPGA is unconfigured). **48 MHz is possible only for FPGA images that don't use
PCI, with the FW3226 held in PRST#**, and the firmware enforces it: **any** IFCONFIG change (also 30 MHz,
inversion; owner, conservative) is refused unless PRST# (PD2, both boards) is driven low (shadow latch
PD2 = 0, written by us since the takeover, and OED.2 = 1), and while IFCLK is driven out at 48 MHz
(IFCONFIG & 0xE0 == 0xE0; the vendor boot value 0xDF has IFCLKOE = 0 and does not count) any LINE /
PORT_WRITE whose result would release PRST# (PD2 high or OE off) is refused (whole request, nothing
changed).

**Ports: latch shadows (review S1).** IOx reads return pin levels (TRM §13.2), so whole-byte port writes are
made from shadow latches (`ports.c`) and never from a read. 500/700: initialised once from the inherited
pin values, every bit **unknown until written** (an OE = 0 bit reads whatever the pin floats at); Deluxe:
the cold-init constants. An OE bit is never set (0 -> 1) without first latching the port from the shadow,
so a newly driven pin drives the shadow value. PORT_WRITE / LINE compute from the shadow; PORT_READ still
reports the pins. On the 500/700 every IOD byte write has bit 6 (nCONFIG) = 1; FPGA_BEGIN drives it low
(single-bit write). If the takeover lands inside the vendor's own nCONFIG-low window (between `0c 01` and
op 05), the first whole-byte IOD write releases nCONFIG (harmless: CONF_DONE stays low). Triples with
mask 0 write nothing.

**I2C (full).** 8-bit addresses 0x4A/0x4B, 0x54/0x55, 0xF0/0xF1 only (`I2C_ALLOW_*` build switches); the
range 0xA0-0xAF is refused twice (allow-list and again at the START), a compile-time `#error` stops an
allow-list containing it. There is no EEPROM read or write op at all. Polled, every wait bounded (~50 ms),
so a stuck bus returns `BUS` instead of hanging the firmware (the vendor hangs). After a bus error (BERR)
no STOP is set (the engine has already released the bus); the next transaction re-STARTs without waiting
for STOP (TRM §13.5.3 step 1) — that is the recovery attempt; `BUS` again means the bus is still held. A
data byte is never written while I2CS.START is still set; the last read byte is taken right after STOP. Default speed: inherited
(vendor never writes I2CTL = 100 kHz); `I2C_START_400K=1` or I2C_SPEED raises it.

**FPGA load (full).** Alt 0 only. Either over EP1 (FPGA_DATA, 62 bytes per round trip, also full speed) or,
with flag b0 at high speed, over **EP2 OUT** (512-byte packets, CPU-drained, the vendor's path):

```
FPGA_BEGIN len flags=1 pulse=50     -> nCONFIG low >= 40 us, high, wait nSTATUS high (<= ~10 ms), wait 60 us
           (flags=0x07: the same at 48 MHz IFCLK, PRST# must be held; 0x03: at 30 MHz)
bulk OUT 0x02: the .rbf (any packet sizes; total = len; excess is dropped and flagged "overrun")
FPGA_STATUS until remaining == 0
FPGA_END clocks                      -> extra DCLKs, then CONF_DONE; OK iff CONF_DONE high
```

500/700: PD5 = DATA0, PD4 = DCLK, LSB first, ~7 instruction cycles a bit, ~185 KB/s (~0.4 s for the
78 KB vendor-size `.rbf`; vendor ~115 KB/s). Deluxe: UART1 mode 0 at CLKOUT/4, ~1 MB/s, TI wait bounded.
`clocks` (guess): the Cyclone needs DCLK edges after CONF_DONE only with some init settings — 16-300 is
harmless; measure.

## 5a. Front LED (protocol 1.2, firmware 0.3; owner 2026-12-18)

The vendor firmware just holds the LED on. Ours shows states with PWM patterns, without touching the USB
path. **Where:** PA1 drives the front LED through a transistor (board-unknowns.md, 700), **active low**
(guess from the vendor states: PA1 = 0 while running = "on solid", 1 at boot / after `0c 00`; confirm on
the 700). Board families (owner): 500; 700; 510 / 710 (**the 510 is a 710 without the video-out parts**).
The 700, 510 and 710 have the LED, the 500 has none; they share one image, so `led_start` starts the
engine only when the RAM descriptor's idProduct (patched by the host per unit, §8) is **0x0212, 0x0223 or
0x0224**; on the 500 (0x0213) Timer 2 is stopped (`led_start` clears ET2 and T2CON on every unit before the
PID check, not relying on reset values) and **PA1 is never changed**: whole-byte IOA writes (LINE fpga-blk,
`pa3_hold`) latch the shadow, whose PA1 bit is deliberately the takeover pin level (an output there, so the
same level the vendor left). The Deluxe's LED hangs on a power rail (owner checked): compiled out there. The minimal image has no
engine either (it writes no port). OEA is never written by the engine (the vendor leaves PA1 an output).

**Two halves, so nothing on the USB path waits for the LED:**

1. **Timer 2 ISR, 10 kHz** (vector 0x002B, `led_isr`, hand-written asm): first-order delta-sigma
   `acc += duty; PA1 = !carry`, plus an 8 ms tick flag (÷80). 15 instructions, only ACC/PSW, its own
   direct bytes and IOA: interrupt entry (LCALL 4 + LJMP 4 cycles) + body 30 cycles = **~38 cycles = 3.2 µs**
   (+5 on tick passes), i.e. **~3.2 % of the 8051** (12 M cycles/s at 48 MHz). Timer 2 set up explicitly:
   T2CON 04 (16-bit auto-reload), CKCON.T2M = 0 (CLKOUT/12, MD bits kept), RCAP2 = 65536 - 400.
   **PA1 is written as a whole IOA byte from the shadow**: `mov a,_sh_ioa; mov acc.1,c; mov _IOA,a`, never
   `mov PA1,c`: IOx reads return the pins (TRM 13.2), so a bit op re-latches PA0/PA2-PA7 from their pins
   10,000 times a second (review of 0.3: PA3 floated between `ports_write`'s `IOA = sh_ioa` and `OEA = v`
   would be latched at its floating level, then driven low while the shadow says high). The ISR only reads
   `sh_ioa`; `ports_write` stores the shadow before the port (`static_check` checks the order), so an ISR
   pass lands either before the store (the main loop's IOA write follows and wins) or after it (it writes
   the new shadow): never a stale shadow over a newer write. The shadow's PA1 bit on the 700/510/710 is
   LED off (`led_start`): a main-loop IOA write shows it until the next ISR pass (<= 100 µs, invisible).
   From the first ISR pass the whole IOA latch equals the shadow (`led_start` marks all IOA bits known). Delta-sigma instead of PWM:
   the pulses are spread (duty d/256 gives d evenly spaced pulses per 25.6 ms), so even dim levels flicker
   at >= 100 Hz from duty 4 up; the dimmest level used (suspend, duty 9) pulses at ~350 Hz.
2. **`led_poll`** from the main loop, once per tick (8 ms): picks the pattern by priority, steps the
   engine (`led_pat.c`), writes one duty byte the ISR reads (atomic byte, no lock). A few hundred cycles
   every 8 ms, no waits, no I2C, no EP0/EP1 access.

**USB safety argument.** The streaming data never passes the CPU (AUTOIN/AUTOOUT slave FIFOs). The USB ISR
(INT2) only sets flags; its latency grows by at most one LED ISR (3.2 µs, same priority, both short), and
the work it flags runs in the main loop on a millisecond scale (EP0 has a 500 ms / 5 s host timeout). The
main loop loses ~3.2 % (FPGA EP2 load ~3.2 % slower; delays in `delay.c` are minimums and stay minimums).
A blocked main loop (an FPGA shift of 512 bytes ~2.8 ms, a 61-byte I2C write ~6 ms) only delays the
pattern; the PWM itself keeps running. Nothing in the engine touches endpoint, FIFO or interface
registers except one **read-and-clear of EPIRQ bits EP2/EP6** (never enabled as interrupts; we use no
EPIRQ bit anywhere else) and one read of USBFRAMEL.

**Firmware states (priority, highest first):**

| State | Detected by | Pattern |
|---|---|---|
| USB suspend | no new SOF (USBFRAMEL unchanged) for 3 ticks (24 ms; USB says > 3 ms idle) | DIM: steady, level 48 (duty 9/256 = 3.5 %) |
| FPGA load failed | `fpga_state == ERROR` (nSTATUS timeout, CONF_DONE low); cleared by the next load | ERR_FPGA: 3 fast blinks (80 ms), 0.8 s pause |
| I2C bus error | last I2C op answered `BUS`; cleared by the next I2C op that gets through (OK / NACK) | ERR_I2C: 2 fast blinks, 0.8 s pause |
| FPGA load running | `fpga_state == ACTIVE` | LOAD: pulse whose rate follows the bytes shifted: slew 3 + bytes/4 KB (max 31) per tick, ~1.2 s per pulse at the start to ~0.13 s at ~110 KB |
| host pattern | LED op BUILTIN / RAW | the host's (until AUTO, a bus reset, or its repeat count) |
| streaming alt (1-3) | `usb_alt != 0` | ON with activity dips |
| no host request for ~10 s (also right after the takeover) | EP1 requests reset a 256 ms counter | BREATHE: 16..255..16, ~4 s |
| otherwise | | ON (as the vendor) |

**Activity dips** (built-in for the streaming alt, flag `FX2FW_LED_F_DIPS` for host patterns): every 32nd
tick on which EPIRQ showed an EP2/EP6 packet, the output drops to a quarter for 3 ticks (24 ms): a calm
~4 Hz flicker while data flows, steady when it stops. **Guess:** that EPIRQ latches in AUTOIN/AUTOOUT mode
with EPIE = 0 (TRM: IRQ bits latch independent of the enables); if not, there are simply no dips.

**Pattern engine** (`led_pat.c`, host-tested): a pattern is a table of 2-byte steps `(level, ctl)`; level is
perceptual 0..255, the duty is `level² / 256` (one 8×8 MUL; at least 1 for a non-zero level). ctl 01-7f:
jump to level, hold ctl ticks; 81-ff: ramp toward level by ctl & 7f per tick from wherever the level is,
show the target one tick, next step; 80: ramp at the dynamic rate (FPGA load); 00: end of table (loops;
`repeat` loops then hands back). No division anywhere. Tables are read through one `__xdata` pointer, the
built-in ones too: the FX2's RAM is one memory seen as code and data (usb.c reads the descriptors the same
way); the simulator copies the image into xram for that. Built-in patterns (ids in `fx2fw_proto.h`): 0 OFF,
1 ON, 2 BREATHE, 3 BLINK (0.5 s), 4 HEARTBEAT (~1 s lub-dub), 5 WARN (on, two quick dark flicks every
~0.76 s), 6 WAVE (fast soft wave 0x50..0xff, ~0.37 s), 7 DIM — the host may set 0..7 — and the firmware's
8 LOAD, 9 ERR_FPGA, 10 ERR_I2C; 11 is kept free (identify: dropped for now, owner 2026-12-18); 15 = the
host's RAW table.

**LED op** (`46`): `[46 tag kind flags repeat data..]`. kind 0 AUTO (drop the host pattern), 1 BUILTIN
(data = id < 8, 6 bytes), 2 RAW (1..29 steps, no ctl 00, the firmware appends the end marker; checked
before raw[] is touched, since it may be running), 3 STATUS. Reply (OK only) 4 bytes: running id (ff right
after a change: it restarts at the next tick, also for the same id), host id (ff = none), level, state bits.
`NOT_BUILT` = no engine on this unit. A host pattern survives until AUTO, a new pattern, its repeat count,
or a USB bus reset (a stale "capturing" after an app crash ends with the next replug / re-open).

**Host side** (`src/core/pinnacle_fx2fw.c/.h`): `pinnacle_fx2fw_led()`, `_led_pattern()`, `_led_raw()`,
`_has_led()` (PROBE `FX2FW_FEAT_LED`), host checks mirroring the firmware (ERR_ARG, nothing sent); the
**app-state policy table** in the core, `pinnacle_fx2fw_led_app_state(c, PINNACLE_LED_APP_*)`, sends nothing
on a unit without the engine:

| App state | LED |
|---|---|
| idle | AUTO (firmware: on while the host talks, breathe after ~10 s quiet, its own load/error/suspend) |
| capture | ON + dips |
| capture with errors | WARN + dips |
| playout | WAVE + dips |
| deck winding / seeking | BLINK |
| notice (e.g. capture finished) | HEARTBEAT × 3, then back |

Not wired into the session engine yet (the app still runs the vendor firmware); `MarvinFpgaTool fw-led
off|on|breathe|blink|heartbeat|warn|wave|dim|auto|status|app STATE|raw LEVEL CTL [..] [dips] [repeat N]`.

**Cost:** marvin56-full +1.1 KB (led.c ~0.6 KB, led_pat.c ~0.3 KB + 85 B of tables, ep1/usb hooks), 19
bytes direct RAM + 1 bit, 64 bytes xdata, stack 133 B left; minimal / Deluxe images: +12 B each (the length rule of
the new op; they answer `NOT_BUILT`). **Tests:** `fx2fw/tests/test_led.c` (every table: starts, ends,
periods, blink counts of the two error patterns, ramps one level a tick, the dynamic rate 3 vs 31, repeat
count, RAW semantics, monotonic gamma, and a C model of the ISR: exactly d lit periods of 256 for every
duty, gaps <= 256/d + 1); `sim_test.py` (s51, real ISR on the real image): vector 0x002B = LJMP
`_led_isr`, Timer 2 running (T2CON 04, ET2), PA1 lit in exactly 254 / 127 / 9 of 256 ISR periods for host
ON / a RAW level 0xB5 / the suspend DIM (no SOF), the other IOA bits never move, the LED op's argument
refusals, ECHO and GET_DESCRIPTOR answered with the timer interrupt running, PID 0213: PA1 untouched,
Timer 2 off (also when T2CON / ET2 start non-zero), `NOT_BUILT`, no `FEAT_LED`; PID 0223 / 0224: engine on;
CKCON.T2M cleared from 1 (MD bits kept); AUTO / STATUS longer than 5 bytes refused (as the host).
**IOA latch vs pins** (review of 0.3): `sim_test.py led_latch_case` holds PA3's pin low outside (s51
port = latch AND outside pins), forces the ISR (TF2) exactly between `pa3_hold`'s `IOA = sh_ioa` and
`OEA = v`: the latch keeps PA3 = 1 while the pin reads 0, then drives it; a stray latch bit (PA5) is put
back to the shadow by the next pass (fails with the old `mov PA1,c`). s51's bit ops read the latch, so
the FX2 pin-read hazard itself is shown by `fx2fw/tests/test_ports_isr.c`, a model with FX2 semantics
(pin = OE ? latch : outside): every interleaving of ISR passes with `pa3_hold` (and a lone LINE write)
leaves PA3 latched and driven high with the shadow ISR; the old bit-op ISR and a port-before-shadow
`ports_write` fail. The sim's CONF_DONE changes now go through the outside pins (the ISR rewrites the
latch). `static_check.py`: no IOA RMW anywhere, IOA written by the ISR only as `sh_ioa` with PA1
replaced, `--selftest`; host client tests (`test_fx2fw_client.c`: op layouts, host refusals, the policy table,
a 500 / minimal / Deluxe unit sends nothing).

## 5b. PA3 on bus reset and SET_CONFIGURATION (owner 2026-12-18; full images)

PA3 (FPGA I2C-block reset, **high = held**) is driven **high on a USB bus reset and on every
SET_CONFIGURATION** (`usb.c pa3_hold`: latch from the shadow, then OEA.3 on; the OE enable latches IOA
from the shadow first, ports.c), i.e. whenever a host session starts or the host went away. Reason: our
FPGA images clear their outputs (aplay PIXOE and AC-link, the dv layer) while PA3 is high, so a crashed or
re-opened host never leaves an image driving. **Never on SET_INTERFACE** (alts never move pins, the
earlier rule stays) and **not at the takeover itself** (`usb_start`): the running image may be mid-operation
and the takeover must not glitch anything; the host's SET_CONFIGURATION right after the load (§8 step 6)
raises it, and the host lowers it with `LINE fpga-blk low` before streaming. OEA.3: the vendor leaves it on
after `0c 01` (0x8A) but off at its boot (0x02) — `pa3_hold` turns it on in both cases; the Deluxe cold init
already drives PA3 high (OEA 0x88). The minimal images do not do this (they write no port; Deluxe minimal:
only the cold init). Sim (both full images): PA3 stays as inherited at the takeover (OEA untouched),
unchanged by SET_INTERFACE 3 / 0, high and driven after SET_CONFIGURATION and after a bus reset, low again
with LINE.

## 6. Register values per alt (and their sources)

All from the vendor's alt handlers (fx2-vendor-firmware.md §5, re-read from the disassembly 2026-12-18:
0x0003, 0x0D4B, 0x0E67, 0x143B, 0x0BD2), applied in the vendor's order; bit meanings TRM §15.5-15.6.

| | alt 0 | alt 1 (refused by default, `ALT_MASK=0x0F` enables) | alt 2 | alt 3 |
|---|---|---|---|---|
| first | all EPxFIFOCFG = 0 | same | same | same |
| IFCONFIG | **not written** (inherited, vendor 0xA3) | same | same | same |
| EP2/4/6/8 CFG | A2 / 00 / 00 / 00 | A2 / E0 / A2 / E0 | A0 / 00 / A0 / 00 | E0 / 00 / E0 / 00 |
| PINFLAGSAB / CD | untouched | D8 / FA | 00 / 80 | 00 / 00 |
| FIFOPINPOLAR | **3F** (vendor: untouched, reset value 0 after a cold start; ours: SLOE active-high, dv review) | 3F then 3D | 3F | 3F |
| FIFORESET | NAKALL, 2, 4, 6, 8, 0 | same | same | same |
| OUTPKTEND skips (arm OUT) | **2 x 0x82** (ours: arms the loader buffers; vendor: none) | 2 x 0x82, 2 x 0x86 | 4 x 0x82, 4 x 0x86 | — |
| EPxFIFOCFG after | 0 (CPU mode) | 30 / 48 / 30 / 48 | 30 / – / 30 / – | 48 / – / 48 / – |
| AUTOINLEN | – | EP4, EP8 = 0x0200 | – | EP2, EP6 = 0x0200 |
| port pins | **none** (vendor: PA3, PD2, PD3) | none (vendor: PRST# released) | none (vendor: PD2 = 0, PD3 = 1, PA3 = 0) | none (same) |
| PA3 (full) | driven high on SET_CONFIGURATION / bus reset (§5b), never by SET_INTERFACE | — | — | — |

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
   **IFCONFIG is not written either** (review B1, replacing the earlier "48 MHz from the start"): IFCLK
   is the FW3226's PCI clock (max 33 MHz) and the clock of the FPGA image running at takeover (built for
   30 MHz), so the inherited value stays (vendor: 0xA3 after `0c 01`). The TRM documents no glitch-free
   switch of the internal 30/48 MHz mux (§15.5.2), so IFCLK changes only while the FPGA is unconfigured
   (§5). Latch shadows for IOA/IOD are read here once (`ports_init`, full only), all bits "unknown until
   written" (§5).
2. EP1 set-up; EP1 OUT re-armed, discarding any packet the vendor left.
3. INTSETUP = 0. Configuration := 1, alt := 0, or the values in the info block if its flag is set. Apply
   that alt (endpoint/FIFO registers + FIFORESET); **data toggles are not touched** (only SET_INTERFACE /
   SET_CONFIGURATION / CLEAR_FEATURE reset them, as USB requires).
4. Pending USB interrupts: a SETUP that arrived while the 8051 was held (SUDAV) is **kept** and answered
   (unless it is the core's own 0xA0 request: dropped); everything read is cleared (EXIF.4, USBIRQ =
   the value read, so a request arriving meanwhile stays pending; EPIRQ). Then USBIE, EUSB, EA.
5. LED engine (marvin56-full): Timer 2 started only for PID 0212 / 0223 / 0224 (§5a); PA3 is **not**
   raised here (§5b).
6. Main loop: USB events (ISR only flags them), EP1, FPGA EP2 drain, LED tick. Suspend is not entered (no
   low-power mode; the LED shows it dim).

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
8. From now on only our protocol. Load our FPGA image in alt 0 and choose its IFCLK there: FPGA_BEGIN with
   `SET_IFCLK` (30 MHz for images that use PCI / the FW3226; 48 MHz only for images that don't, with
   PRST# held low first — the firmware refuses otherwise). Before streaming (alt 2/3): LINE ops for
   PD3/PA3/PRST# (PRST# release is refused at 48 MHz).

Deluxe: the same image load, but our firmware re-enumerates (DISCON 1.5 s, `RENUM_DISCON_MS`), so the core
re-opens by port path as `pinnacle_ensure_fx2` does today; no info-block state needed (configuration 0 at
start).

## 9. Deluxe build (`BOARD=deluxe`)

From fx2-deluxe-firmware.md §9: cold init like the vendor TD_Init, port latches as whole bytes from
constants (IOA 0x08, IOD 0x00 and OED 0xFF before the IFCONFIG write so PRST# is held across it, IOD 0x6B
after; the shadows start from these constants), IFCONFIG
0xA3, PORTACFG 0x80, PORTCCFG 0, PORTECFG 0x18, OEA 0x88, OEB 0, OEC 0, OED 0xFF, IOE = 0 / OEE 0x20 =
**nCONFIG held low until the host loads the FPGA**, SCON1 0x20, first-poll values PD6 = PD5 = 1, PD4 = 0,
PD3 = 1, PD2 = 0); re-enumeration (USBCS DISCON | RENUM, 1.5 s, then connect; no retry loop — vendor
retries if no SETUP arrives, guess: not needed); **PC6 VBUS-sense gate** in the main loop (PC6 low ->
DISCON, as the vendor; build flag `DELUXE_PWR_SENSE`, default 1 = vendor behaviour). **Owner measured
2026-12-18: PC6 (pin 63) is the USB 5 V rail through a resistor divider** (not the power brick, as guessed
before), so this is the standard VBUS sense of a self-powered device (USB 2.0 7.1.5.1: no D+ pull-up
without VBUS); its state is reported in PROBE usb flags b2/b3 (`FX2FW_USBF_VBUS`, also with
`DELUXE_PWR_SENSE=0`), informational only. **LED: hangs on a power rail, not controllable** (owner checked
2026-12-18): no LED engine on the Deluxe. **FX2 pin 79 (WAKEUP)** goes somewhere unknown (open): the
firmware never writes WAKEUPCS and never suspends the CPU, so no WAKEUP-pin wake-up is enabled. The vendor's per-alt PD4/PD5/PD6 mode-line pattern is kept (`DELUXE_ALT_LINES=1`,
owner 2026-12-18; roles unknown; in the full build it goes through the IOD shadow); loader on UART1 (TXD1 DCLK, PE4 DATA0), nCONFIG PE5, nSTATUS PE7 and CONF_DONE PE6 (both role
guesses). Descriptors: PID 0x0206, HS bmAttributes 0xC0, bMaxPower 0. I2C refuses 0xA0/0xA1 (its C0 EEPROM
at 0x50) like everything in 0xA0-0xAF. Fits 8 KB (7.3 KB full, code limit 0x1E00). Simulator: start-up (incl. the 1.5 s DISCON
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
- IFCLK changes: only while the FPGA is unconfigured or held in nCONFIG (no runt pulse can reach running
  logic) and never at takeover; FIFOs NAKALLed and reset around the write. 48 MHz overclocks the FW3226's
  PCI clock (max 33 MHz): allowed only with PRST# held, enforced by the firmware; whether the FW3226 is
  happy being clocked at 48 MHz while in reset is assumed, not measured. Whether our FPGA images meet
  timing at 48 MHz is an FPGA-side check.
- Port shadows: initialised from pin reads at takeover (an output pin reading differently from its latch at
  that moment would be latched as read, once). Single-bit port writes (PD4/PD5/PD6 in the loader, SETB/CLR)
  are taken to write only that bit's latch (TRM §13.2 / IOD register text); not verified on silicon.
- SYNCDELAY sized for internal IFCLK >= 30 MHz; an external/stopped IFCLK would need more.
- Suspend not implemented (bus-powered compliance: the 700 claims 400 mA bus power at HS; suspend
  current limits ignored, as before? The vendor did enter idle on suspend).
- `delay_us` is approximate (~17 % long), nSTATUS timeout ~10-12 ms; the LED ISR adds ~3.2 % on top.
- LED: polarity (active low) is a guess from the vendor's PA1 states; the activity dips rely on EPIRQ
  latching EP2/EP6 packets with EPIE = 0 in auto mode (unverified; worst case no dips); USBFRAMEL as the
  suspend detector assumes the frame counter stops without SOFs (TRM). The 500's PA1 net is unknown: never
  changed by us (PID gate): a whole-byte IOA write (LINE fpga-blk, `pa3_hold`) latches the shadow, whose
  PA1 bit is deliberately the pin level at takeover (an output there, so the same level).
- FX2 port bit ops: whether the FX2 core's SETB/CLR/MOV bit on IOx reads the pins (as TRM 13.2 says for
  byte reads) is not measured; we assume it does. The FPGA loader's PD4-PD6 bit-bang (main loop only, no
  ISR writes IOD; every OED enable re-latches IOD from the shadow first) and the Deluxe minimal image's
  alt mode lines (OED = 0xFF, pin = latch) are the only port bit ops left (`static_check`).

## 11. Mandatory independent review before the first load (checklist)

Reviewer gets the source, this doc and the two vendor-firmware docs — not our conclusions.

- [ ] No code path writes I2C address bytes 0xA0-0xAF (i2c.c `i2c_addr`, policy.c, compile-time guard);
      no EEPROM op exists; minimal links no I2C code (`static_check` output).
- [ ] On the 500/700 nothing but `fpga_begin` writes PD6 or OED bit 6; minimal writes no port/OE register
      at all; start-up writes no port register (`static_check`, `sim_test` "start-up keeps").
- [ ] INTSETUP is cleared before EUSB/EA; vector 0x0043 is a plain LJMP; all other vectors RETI except
      0x002B = LJMP `_led_isr` in marvin56-full (Timer 2; ISR saves ACC/PSW only, touches IOA and its bytes).
- [ ] PA1 changed only by `led_isr`, as a whole IOA byte from `sh_ioa` (no RMW of IOA/IOD/IOE anywhere but the
      loader's PD4-PD6), and only after `led_start` saw PID 0212 / 0223 / 0224 (`static_check`,
      sim PID 0213 case, `test_ports_isr`); PA3 raised only on bus reset / SET_CONFIGURATION, never on SET_INTERFACE or at start-up.
- [ ] Descriptor bytes 0x0060-0x01AF identical to the device (`--verify-bin`, plus the host-side compare).
- [ ] Code does not overlap 0x0060-0x01CF; image < 0x1E00; xdata in 0x1E00-0x1FFF (`mkimage.py`).
- [ ] EP0: every request either ACKs (HSNAK cleared) or STALLs; SUDPTR only to even addresses; GET_STATUS
      / feature on unknown endpoints STALL; SET_INTERFACE validates interface 0 and the alt mask.
- [ ] Alt register values match §6 and the vendor disassembly; FIFORESET sequence; OUT arming counts.
- [ ] `__naked` functions save every register they touch; ISR does no calls and only sets flags.
- [ ] Every loop waiting on hardware is bounded except the main loop (I2C, nSTATUS, UART1 TI).
- [ ] IFCONFIG never written at start-up / alt / config; only via the IFCLK op (FPGA unconfigured) or
      FPGA_BEGIN (nCONFIG low); 48 MHz only with PRST# held; PRST# release refused at 48 MHz.
- [ ] Whole-byte IOA/IOD/IOE writes only from the shadows (`ports.c`); 500/700 IOD bit 6 always 1 there.
- [ ] I2C: no STOP after BERR, bounded waits, START checked before data bytes, last read right after STOP.
- [ ] PORT_WRITE all-or-nothing; LINE refuses OE changes outside the policy.
- [ ] Load procedure (§8): CPUCS = 1 before any code write; patch + compare before load.

## 12. Decisions / open points for the owner

Decided by the owner 2026-12-18: (1) alt plan accepted; (3) IFCLK: ~~48 MHz from the start~~ superseded
after the review (B1) and the PCLK measurement: IFCONFIG inherited; the host picks 30/48 MHz per FPGA image
at FPGA-load time; 48 MHz only for images that don't use PCI, with the FW3226 held in PRST# (firmware
interlock, owner-confirmed); (5) GUID stash in the info block accepted; (6) a generated C
file with the images is committed by the host side and checked against `fx2fw/` when sdcc is present
(output paths and determinism: §1). Still open:

1. ~~**Alt usage**~~ accepted.
2. **Pins in alts**: our alts don't touch PRST#/PA3/PD3; the host sets them with LINE. OK, or should
   alt 2/3 set PD3 = 1 / PA3 = 0 like the vendor (one build switch away)?
3. ~~**IFCLK default**~~ inherited; per image at FPGA load, 48 MHz only with PRST# held (decided).
4. **I2C default speed**: inherited 100 kHz, host raises to 400. Or start at 400 (`I2C_START_400K=1`)?
5. ~~**GUID after takeover**~~ info-block stash (decided).
6. ~~**Generated images in git**~~ committed generated C file, host side (decided).
7. ~~**Deluxe**~~ decided 2026-12-18: PD4-PD6 per-alt pattern kept as vendor; PC6 = VBUS sense (owner
   measured), vendor DISCON kept (`DELUXE_PWR_SENSE=1`), state reported in PROBE (`FX2FW_USBF_VBUS`).
8. Suspend: implement real suspend (idle) or leave as is? (The LED shows suspend dim; ~0.3 mA of LED.)
9. LED: confirm active-low on the 700 (fw-led on / off); the 510 / 710 LED on PA1 like the 700 (assumed
   from the shared board family); patterns and the app-state table are a first proposal.
10. PA3 in the minimal images: not raised there (they write no port). OK?

## 13. Changes needed outside `fx2fw/` (for the lead / core agent)

- Core: an embed of `fx2fw_<board>_<variant>_image` (CMake rule running `make -C fx2fw` or committed
  arrays), the patch + compare + load + probe sequence of §8 (`pinnacle_fx2_download` already does the
  CPUCS sequence), and an EP1 client for §5 including `fx2fw_proto.h`. The core guard
  (`pinnacle_cfg_guard.h`) refuses vendor op 81 / EEPROM-range writes — keep it for the vendor firmware;
  our opcodes need their own allow-list there.
- `pinnacle_device.c` `read_guid_a0` on the Deluxe keeps reading the same bytes (descriptor layout kept).
- 1.2 (done in this change): `pinnacle_cfg_guard.h` allows op 46; the host port mirror drops PA1; the LED
  client + app-state table; PROBE `vbus` (was `ext_power`). **Pending for the lead:** regenerate the image
  manifest (`python3 -I scripts/images-manifest.py`, the FX2 hashes changed; ctests `pin_images` and
  `images_manifest_current` fail until then) and wire `pinnacle_fx2fw_led_app_state` into the session
  engine once the app runs our firmware.
- `.gitignore`: `fx2fw/build/` is covered by `fx2fw/.gitignore`.

## 14. First hardware run (2026-12-18, 700-USB usb:1-1.3 behind a hub, macOS, firmware 0.2)

Raw output: `build/hw-tests-2026-12-18/07-*` .. `14-*` (not in git).

- `fw-desc-check --minimal` and `--full` on the 700 **and** the 500: descriptors identical (336 bytes), OK.
- `fw-load --minimal --yes`: compare 3161 bytes 0 differ, CPUCS = 0, SET_CONFIGURATION 1 + SET_INTERFACE 0
  OK, 0 stale EP1 replies, PROBE answers `MCFW` 1.1 / 0.2 minimal. **No re-enumeration, the handle stayed
  valid.** Reported: high speed, configuration 1, alt 0, alt mask 0d, IFCONFIG **a3** (30 MHz, inherited
  from the vendor), I2CTL **01** (400 kHz), CPUCS **12**, REVID 01.
- From new processes: `fw-probe` ours, `fw-info` MCIB with the GUID read before the load
  (36959603128d3000, PID 0212), `fw-echo` identical, `fw-ports` NOT_BUILT (minimal, as designed).
- `fw-load --full --reload --yes` over the minimal image: OK, features 1f. `fw-ports`: IOA 29 IOD cb OEA 8a
  OED 7f, PRST# held; `fw-fpga-status`: CONF_DONE 1 (the pin monitor loaded under the vendor firmware
  survived both takeovers: no nCONFIG glitch). **`--reload` loses the GUID**: the info block then holds
  0000000000000000 (no vendor firmware to read it from), and `MarvinCaptureCLI` lists the 700 with
  serial `-` — keep the GUID from the first load (copy the old info block) or always reload from the
  vendor state.
- `fw-fpga-load fpga/dv/out/dv.rbf`: 78,422 bytes over EP1 in ~1.0 s wall time for the whole command
  (~80+ KB/s, below the 185 KB/s estimate), IFCLK 30 MHz, PRST# released after the load, CONF_DONE 1,
  dv answers (4d 01 01 02). Ports after: IOA 09 IOD cf.
- `fw-alt 3`, `fw-line fpga-blk low` (IOA 01, PA3 low), then the dv image over `fw-i2c-rd/-wr f0`: works
  (dv-image.md section 8). **Every tool open sends SET_CONFIGURATION, so the next process is in alt 0
  again** (`fw-probe` shows alt 0); PA3 / PRST# set by the line op stay as set. The dv tests therefore
  ran in alt 0 with PA3 low, streams off.
- End state: our full firmware running, dv loaded at control 0, PRST# held (`fw-line prst low`). **A replug
  brings the vendor firmware back** (not done yet: needs the owner).

## 15. Second hardware run (2026-12-18, fw 0.3; raw output `build/hw-tests-2026-12-18-r2/` 03-09)

### 15.1 Cold power-up gap

- **What the vendor power-up changes** (`0c 01`, read with the vendor ops and right after a takeover):
  before (cold boot) IOD 00 (port D undriven, OED 0; nCONFIG floats, so the FPGA's nSTATUS / PD5-PD7
  read 0 or 1 at random), CONF_DONE 0, IFCONFIG df (IFCLK not driven out), OEA 02, **PA1 = 1**. The op
  takes 253 ms; afterwards IOD 03 (PD0 SAA CE and PD1 ADV reset released, PD2 PRST# low, PD3 codec reset
  low, **PD4-PD6 low: nCONFIG held low until the first load**), IOA 74 (**PA1 = 0**, PA3 = 0), OEA 8a,
  OED 7f, IFCONFIG a3 (30 MHz out), CPUCS 12; IOD stays 03 for the next 1.5 s (polled every 250 ms).
- **PA1 is the FPGA/analog power enable, active low** (board-unknowns.md 8): with PA1 = 1 nSTATUS stays
  low and FPGA_BEGIN times out (6 tries, nCONFIG pulses 50 µs to 60 ms, all PD lines driven as `0c 01`).
  So our firmware, taking over a cold unit, has no FPGA power. Needed: a power-up op (PA1 = 0, OED 7f,
  the `0c 01` levels and its ~150 ms wait) before the first load, and a power-down (`0c 00`). Until then
  the host runs the vendor `0c 01` before the takeover (or a load under the vendor firmware).
- **The LED engine (0.3) must go:** its PWM on PA1 browned out the FPGA (CONF_DONE dropped at the takeover,
  every later load failed with nSTATUS low; a load in that state shifted all 78,422 bytes and ended
  FPGA_FAIL). Same image built without the engine (`make NOLED=1 EXTRA_CFLAGS=-DLED_ENGINE=0`, Makefile
  patched in a scratch copy) loaded pinmon, aplay (48 MHz), aplay30, dv (30 MHz) and acap without a
  failure. The "3 flashes, pause" the owner saw was ERR_FPGA, i.e. the engine reporting the failure it
  caused. On the 500 the engine never started (PID 0213), and acap loaded there with the embedded 0.3.
- A/B in one plug cycle: vendor `load pinmon` → fw 0.2 (`--ihx`, built from ed60f59) load OK → 0.3 without
  LED (`--reload --ihx`) load OK → embedded 0.3 (LED) → FPGA unconfigured at once, load FPGA_FAIL → 0.2
  again: TIMEOUT (PA1 still 1) → raw LINE aux low (PA1 = 0): nSTATUS high, load OK.

### 15.2 SET_CONFIGURATION never reaches the firmware on macOS

Section 5b's "PA3 raised on SET_CONFIGURATION" does not happen on this Mac: after `fw-line fpga-blk low`,
every later process still finds PA3 low (IOA bit 3 = 0). A test program (libusb 1.0.30): SET_INTERFACE 3,
then a raw SET_CONFIGURATION(1) control transfer → GET_INTERFACE still 3 (the firmware's handler resets
to alt 0, so the request never arrived: IOKit answers it itself when the configuration is already 1);
`libusb_set_configuration(1)` → alt 0, but PA3 still low (the alt 0 comes from the darwin backend's
interface release/claim, not from the device). So on macOS PA3 is raised only by a USB bus reset (not
tested). Consequence: the "crashed host leaves no image driving" rule needs the host to raise PA3 itself
on open (or a firmware watchdog), at least on macOS. Every tool run here relied on `--pa3-low`, and the
state carried over between processes.

### 15.3 Other results

- Takeover of the 700 from the vendor state: GUID kept (36959603128d3000), protocol 1.2 / 0.3; `fw-led
  status` before the failure: "running on", then breathe after ~10 s quiet (as designed). PA3 can be
  driven high and low by LINE (IOA 7e / 74).
- FPGA loads over EP1, 78,422 bytes: ~1 s per load, every load OK once PA1 = 0 (pinmon, aplay x2, the
  three SLRD sweep images, aplay30, dv on the 700; acap on the 500).
