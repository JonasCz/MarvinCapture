# Our own FX2 firmware (`fx2fw/`): design, EP1 protocol, load procedure, review checklist

Date: 2026-12-18. Status: fw 0.2 / 0.3 run on the 700 and the 500 (§14, §15); fw 0.4 run on the 700 / 500 (§16) and
**on the MovieBox Deluxe (§18, first run of the Deluxe build: works)**; firmware 0.7 (I2C 400 kHz at start on every board, the Deluxe too since 0.7: §21; alt 3 ZEROLENIN since 0.6; §19, §20), protocol 1.3 (PA1 = FPGA / analog power enable: POWER op §5a, the 0.3 LED engine
removed; RMW-free FPGA loader; PA3 on bus reset / SET_CONFIGURATION §5b plus the host's raise on every
open; PC6 = VBUS on the Deluxe). Implements handoff-2026-12-17.md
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
| `fx2fw/src/power.c` | FPGA / analog power enable (PA1, 500/510/700/710 full only): POWER op = the vendor `0c 01` / `0c 00` (§5a); the only code that moves PA1 (through `ports_pwr`) |
| `fx2fw/tests/test_policy.c` | host unit test of `policy.c`, built for both boards |
| `fx2fw/tools/mkimage.py` | .ihx -> flat `.bin` + C array; memory-map and start-up checks, XINIT/XISEG/PSEG empty (fails the build) |
| `fx2fw/tools/static_check.py` | audits the compiled asm: which function writes ports / I2C / IFCONFIG; whole-byte IOx only from the shadow (shadow stored before the port write; the FPGA loader's IOD values built from `sh_iod`, never a pin read); **no read-modify-write of IOA/IOD/IOE anywhere** (byte RMW, or a bit op on any PAx / PDx pin, the loader included); no port write in any interrupt function; PA1 (power enable): the IOA shadow stored only by `ports_init` / `ports_pwr` / `ports_write` (after `pol_keep_pwr`), `ports_pwr` called only from `power.c`; I2C last-byte read right after STOP (fails the build); `--selftest` seeds 13 violations, each must be caught |
| `fx2fw/tools/sim_test.py` | runs an image in ucsim (`s51`) and checks start-up, EP0, alts, EP1 replies, the POWER_UP / DOWN register sequence (breakpoints at `ports_pwr` / `delay_ms`), PA1 kept by every generic write, PA1 static through an FPGA load |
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
| port / OE writes | **none** on the 500/700 (Deluxe: the cold init, §9) | only via PORT_WRITE / LINE (policy), the FPGA loader and POWER (§5a) |
| IFCONFIG | never written | **never at start-up or on alt changes** (inherited); only the IFCLK op (FPGA unconfigured) and FPGA_BEGIN with `SET_IFCLK` (nCONFIG low); 48 MHz only with PRST# held (§5) |
| I2C | **no I2C code linked at all** | allow-list 0x4A / 0x54 / 0xF0 |
| FPGA / analog power (PA1) | none (POWER `NOT_BUILT`; PROBE reports the inherited state) | 500/510/700/710: POWER op (§5a); Deluxe: none (no PA1 output) |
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
| 0x0003-0x005B | other 8051 vectors: `RETI` (none is enabled); **0x0043 `LJMP _usb_isr`** (INT2, no autovectoring: we write INTSETUP = 0 because the vendor left AV2EN set, which would rewrite byte 0x0045 of our jump); (0.3's Timer 2 LED vector is gone: every image keeps all other vectors RETI) |
| 0x0060-0x01AF | descriptor block, vendor addresses (INT6 vector 0x0063 lies inside, never enabled — same as the vendor image) |
| 0x01B0-0x01CF | **host info block** (32 bytes, §8) |
| 0x01D0-0x1DFF (Deluxe) / 0x01D0-0x3DFF (500/700) | code (sdcc HOME/GSINIT/CSEG/CONST; `-Wl-bHOME=0x01D0` keeps relocatable code off the absolute areas — the linker does **not** avoid them by itself, found 2026-12-18) |
| 0x1E00-0x1FFF (Deluxe) / 0x3E00-0x3FFF (500/700, since 0.3) | xdata variables (`--xram-size 0x200`; 136 bytes used in both full images) |
| 0xE000-0xE1FF | unused (scratch RAM; the host loader may use it, we don't) |
| IRAM | registers, data, stack (>= 178 bytes free in full) |

Image sizes (what the host writes, `pinnacle_fx2_download`, 512-byte blocks from 0x0000):

| Image | Bytes | Limit |
|---|---|---|
| marvin56-full | 7977 (0.6; 0.5 the same) | 15872 (0x3E00, FX2LP) |
| marvin56-minimal | 3213 | 15872 |
| deluxe-full | 7674 (6 B left, firmware 0.6; 0.5: 7680, 0.4: 7652) | 7680 (0x1E00) |
| deluxe-minimal | 3316 | 7680 |

(Firmware 0.4. 0.3 with the LED engine: 8410 / 3173 / 7499 / 3298.) **Two maps since 0.3:** the
500/510/700/710 (FX2LP CY7C68013A, 16 KB) build has code up to 0x3DFF and xdata at 0x3E00-0x3FFF
(`--ram-top 0x4000`); the Deluxe (original FX2, 8 KB) keeps code up to 0x1DFF and xdata at 0x1E00-0x1FFF.
marvin56-full (power op, the two-copy RMW-free shift loop) is still over 0x1E00, so the split stays; the
host loads up to 0x4000 for these units (`PINNACLE_FX2RAM_CODE_END_LP`). Deluxe full headroom: 137 bytes
(`--opt-code-size` did not shrink anything; the lever there stays the host queue depth).

## 5. EP1 protocol (version 1.3) — for the host implementation

**1.3 vs 1.2 (firmware 0.4, 2026-12-18; no compatibility kept).** (a) The LED op 46 and `FX2FW_FEAT_LED`
(b5) are **removed** (op 46 answers `UNKNOWN_OP`, the host guard refuses it): PA1 is the FPGA / analog
power enable, not an LED (§5a; the 0.3 PWM on PA1 browned out the FPGA, §15.1). (b) New op `48 POWER`
(§5a) and feature bit b6 `FX2FW_FEAT_POWER`. (c) PROBE gains data[20] = power state (reply 24 bytes).
(d) While the power is not on, LINE, PORT_WRITE, IFCLK and FPGA_BEGIN answer `STATE`. (e) PA1 and its OE
bit stay out of every generic write (LINE 5 `BAD_ARG`, PORT_WRITE bit 1 `REFUSED`, as in 1.2).

**1.2 vs 1.1 (firmware 0.3; app, firmware and bitstreams ship together, owner: no compatibility kept).**
(a) New op `46 LED` (removed again in 1.3); PROBE feature bit b5 `FX2FW_FEAT_LED`.
(b) PA1 is no longer host-writable on any board: LINE 5 (`aux`) answers `BAD_ARG`, PORT_WRITE of IOA/OEA
bit 1 `REFUSED` (1.3: PA1 is the power enable, moved only by POWER). (c) PROBE usb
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
| F8 | PROBE | — | 21 bytes: `'M' 'C' 'F' 'W'`, proto major (1), minor (1), fw major, minor, variant (0 min / 1 full), board (0 marvin56 / 1 deluxe), usb flags (b0 high speed, b1 configured, b2 VBUS sense present (Deluxe), b3 VBUS present (Deluxe PC6 high)), configuration, alt, alt mask, features (b0 ports, b1 I2C, b2 FPGA, b3 IFCLK, b4 IFCLK at FPGA load, b6 POWER op), FPGA state, IFCONFIG, I2CTL, CPUCS, REVID, power state (1.3: 0 off, 1 on, 2 unknown = PA1 not driven, ff n/a = Deluxe) — reply length 24 | both |
| 47 | ECHO | 0..61 bytes | the same bytes | both |
| 45 | INFO | — | the 32-byte host info block (§8) | both |
| 48 | POWER | `action`: 0 DOWN, 1 UP, 2 STATUS (3-byte request; §5a) | 5 bytes (every status the op reaches): power state, IOA latch, OEA, IOD latch, OED. UP replies after the 250 ms settle; `STATE` outside alt 0 or during a load | full, 500/510/700/710 (else `NOT_BUILT`) |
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
the vendor replies 2 bytes (`f8 65` 700/500, `f8 6f` Deluxe), ours 24 bytes starting `f8 <tag> 00 'MCFW'`.
That is how the host tells the firmwares apart after a replug.

**Ports and lines (full).** PORT_WRITE checks the whole list first (all-or-nothing) against
`board.h`, then applies the triples in order (write the latch before the OE bit to avoid a glitch). Port ids:
0 IOA, 1 IOD, 2 OEA, 3 OED, 4 IOE, 5 OEE, 6 IOC. Host-writable bits:

| | IOA | IOD | OEA | OED | IOE/OEE/IOC |
|---|---|---|---|---|---|
| 500/510/700/710 | 0x08 (PA3; PA1 = power enable: POWER op only) | 0x0F (PD0-PD3) | 0x08 | 0x0F | — |
| Deluxe | 0x08 (PA3) | 0xFF (PD4-7 are unknown mode lines there) | 0x08 | — (stays 0xFF) | — |

So on the 500/700 **PD6 = nCONFIG, its OE and PD4/PD5 (DCLK/DATA) can only change through FPGA_BEGIN**,
and the inputs PA0 (CONF_DONE) / PD7 (nSTATUS) can never be made outputs. Lines (LINE op): 0 SAA7113 CE
PD0, 1 0x54 reset PD1, 2 **PRST# PD2** (1 = released), 3 codec reset PD3, 4 FPGA I2C-block reset PA3
(**1 = held**), 5 PA1 (since 1.2 absent on both boards -> BAD_ARG; 1.3: the power enable). LINE drives latch then OE.
1.3: LINE / PORT_WRITE / IFCLK / FPGA_BEGIN answer `STATE` while the power is not on (`pol_needs_power`).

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
reports the pins. On the 500/700 every `ports_write` IOD byte has bit 6 (nCONFIG) = 1; FPGA_BEGIN and
POWER drive it low through `ports_iod_raw` (a whole byte from the shadow, no bit op: 0.4 has **no bit op
on any port pin**, static_check). If the takeover lands inside the vendor's own nCONFIG-low window
(between `0c 01` and op 05), or after our POWER_UP (which leaves it low, as the vendor), the first
`ports_write` IOD releases nCONFIG (harmless: CONF_DONE stays low). PA1's shadow bit starts as the
inherited level and `ports_write` keeps it and OEA.1 whatever it is given (`pol_keep_pwr`); only
`ports_pwr` (POWER) changes them. Triples with mask 0 write nothing.

**I2C (full).** 8-bit addresses 0x4A/0x4B, 0x54/0x55, 0xF0/0xF1 only (`I2C_ALLOW_*` build switches); the
range 0xA0-0xAF is refused twice (allow-list and again at the START), a compile-time `#error` stops an
allow-list containing it. There is no EEPROM op and no EEPROM write path at all. **One read-only
exception, Deluxe full build only (2026-12-18):** `I2C_READ` of 0xA0 (the Deluxe's C0 ID EEPROM at 7-bit
0x50, which holds the unit's 1394 GUID, fx2-deluxe-firmware.md §2) with **exactly one** sub-address byte
(`pol_i2c_ee_read_ok`, asked in `i2c_read` and again in `i2c_addr`; nw = 1 only sets the 24C01's address
pointer, no data byte is ever sent, so no write cycle can start). `I2C_WRITE` never takes it; 0xA1 as the
request address works the same, 0xA2-0xAF stay refused; the 500/510/700/710 build has no such code (their
images are byte-identical to before; the Deluxe minimal build too). The host side mirrors it
(`pinnacle_fx2fw_ee_read_ok`: board 1 from a PROBE, `51 tag a0 nr<=16 sub` only). Polled, every wait bounded (~50 ms),
so a stuck bus returns `BUS` instead of hanging the firmware (the vendor hangs). After a bus error (BERR)
no STOP is set (the engine has already released the bus); the next transaction re-STARTs without waiting
for STOP (TRM §13.5.3 step 1) — that is the recovery attempt; `BUS` again means the bus is still held. A
data byte is never written while I2CS.START is still set; the last read byte is taken right after STOP. Default speed: inherited
(vendor never writes I2CTL = 100 kHz); since 0.7 `I2C_START_400K` is 1 on every board (400 kHz at start; the Deluxe was at
the inherited 100 kHz in 0.6 until the owner's measurement; §19-§21); I2C_SPEED changes it, and the host sets each model's speed right after the load.

**FPGA load (full).** Alt 0 only. Either over EP1 (FPGA_DATA, 62 bytes per round trip, also full speed) or,
with flag b0 at high speed, over **EP2 OUT** (512-byte packets, CPU-drained, the vendor's path):

```
FPGA_BEGIN len flags=1 pulse=50     -> nCONFIG low >= 40 us, high, wait nSTATUS high (<= ~10 ms), wait 60 us
           (flags=0x07: the same at 48 MHz IFCLK, PRST# must be held; 0x03: at 30 MHz)
bulk OUT 0x02: the .rbf (any packet sizes; total = len; excess is dropped and flagged "overrun")
FPGA_STATUS until remaining == 0
FPGA_END clocks                      -> extra DCLKs, then CONF_DONE; OK iff CONF_DONE high
```

500/700: PD5 = DATA0, PD4 = DCLK, LSB first. **0.4: no bit ops** (a SETB/CLR/MOV on a PDx pin is a
read-modify-write of all of port D from the pins, TRM 13.2: a PD6 misread in switching noise would latch
nCONFIG low mid-stream). Every edge is a whole-byte `mov _IOD, rN` of one of four values built from
`sh_iod` (PD6 forced 1, PD4 / PD5 per edge); two copies of the 8-bit sequence (after a 0 bit / after a
1 bit) so no path pays an extra jump: 8 cycles a bit (0.3: 7), ~73 a byte, **~163 KB/s** (0.3 ~185 KB/s,
vendor ~115 KB/s; ~0.5 s for the 78 KB `.rbf`). DATA0 is set 2 cycles (167 ns) before the DCLK rise and
changes with the next falling edge >= 4 cycles after it (Cyclone tDSU 10 ns, tDH 0 ns). PA1 is not
touched during a load (sim: PA1 static through BEGIN / DATA / END). **PA3 during a load:** the vendor loads
with PA3 = 0 (its `0c 01` releases it), ours may load with PA3 high (raised on SET_CONFIGURATION, bus reset
and by the host on every open). That does not matter: PA3 is an input of the FPGA design (its I2C block
reset), and while nCONFIG is low / the FPGA configures there is no design; the Cyclone's user I/O are
tri-stated with weak pull-ups until CONF_DONE + init, so PA3 high is just a level on an unused pad. Deluxe: UART1 mode 0 at CLKOUT/4, ~1 MB/s, TI wait bounded.
`clocks` (guess): the Cyclone needs DCLK edges after CONF_DONE only with some init settings — 16-300 is
harmless; measure.

## 5a. FPGA / analog power: PA1 and the POWER op (protocol 1.3, firmware 0.4)

**Finding (2026-12-18, 700, A/B in one plug cycle; §15.1):** FX2 **PA1 is the power enable of the FPGA
and the analog section, active low** (PA1 = 0 -> powered). The front LED only shows that rail, so it is
**not separately controllable** on the 700 (510 / 710: unknown, owner to confirm; the 500 has no LED; PA1
is taken as the power enable on all four, one image, a guess outside the 700). The vendor: boot PA1 = 1
(off), `0c 01` (0x11B3) powers up, `0c 00` (0x13EB) powers down. The 0.3 LED engine's PWM on PA1
browned out the FPGA (CONF_DONE dropped, nSTATUS low), so 0.4 removes it (code, op 46, the core's
app-state table, `fw-led`). The Deluxe's LED hangs on a power rail and its PA1 is no output: no POWER op.

**Rules (firmware, `power.c`, `ports.c`, `ep1.c`):** PA1 and OEA.1 change only in `ports_pwr`, called
only from `power.c` (static_check); every other IOA / OEA write keeps them (`pol_keep_pwr`); no ISR writes
any port. The **takeover never moves PA1**: `power_init` reads the state from OEA and the inherited latch
(PROBE data[20]). While the power is not on (OFF, or UNKNOWN = PA1 not driven), LINE, PORT_WRITE, IFCLK
and FPGA_BEGIN answer `STATE` (nothing driven into unpowered chips), and `pa3_hold` (bus reset /
SET_CONFIGURATION) only latches PA3 (vendor boot state: PA3 latch 1, OEA 0x02). UP / DOWN answer `STATE`
outside alt 0 (streaming) or while a load is active; UP when on, DOWN when off: OK, nothing changed.

**POWER_UP** = the vendor `0c 01`. Vendor (disassembly of `ee700.bin` 0x11B3, and the readback in §15.1:
IOD 03, IOA 74, OEA 8a, OED 7f, IFCONFIG a3, 253 ms): IFCONFIG = 0xA3; OEA = 0x8A; OEB = 0; OED = 0x7F;
PD2 = 0, PA3 = 1, PD0 = PD1 = PD3 = 0, **PA1 = 0**, PD4 = PD5 = PD6 = 0; `EZUSB_Delay(250)` (0x10EE with
R6:R7 = 0x00FA; the "~150 ms" in fx2-vendor-firmware.md §6 was wrong); PA3 = 0, PD0 = 1, PD1 = 1. Ours, latch
before driver:

1. IOD latch: PD0-PD6 low (PRST#, SAA CE, encoder and codec resets held, DCLK / DATA0 low, **nCONFIG low**:
   the FPGA stays unconfigured while its rails come up), PD7 as it was
2. PA3 latch high, then OEA.3 on (FPGA I2C block held)
3. OED = 0x7F (the vendor value: PD0-PD6 driven)
4. **PA1 = 0** (latch, then OEA.1)
5. `delay_ms(POWER_SETTLE_MS)` = 250 ms (the vendor's delay; the EP1 reply waits for it, the host waits
   `power_settle_ms` = 250 ms more)
6. PD0 / PD1 released (SAA7113 CE, ADV717x reset), as the vendor

On purpose different: IFCONFIG is not written (FPGA_BEGIN sets the image's IFCLK while nCONFIG is low,
PRST# held: the interlock); PA3 stays high (§5b; `LINE fpga-blk low` releases it); OEA PA7 and OEB
(port B = FD in FIFO mode) are not touched.

**PA7: OEA 0a (ours) vs 8a (vendor) — decided 2026-12-18: keep ours, no pin difference.** The vendor's
TD_Init sets PORTACFG = 0x80 (fx2-vendor-firmware.md §1), i.e. PA7 = **FLAGD**, and never clears it; our
firmware inherits it and never writes PORTACFG on this board (static_check). With an alternate-function
output selected, "the IOx/OEx output buffer is disconnected from the I/O pin, so writes to IOx and OEx have
no effect on the I/O pin" (TRM 13.4, Fig. 13-3b; Table 13-2: FLAGD selected by PORTACFG.7 alone). So the
vendor's OEA.7 = 1 is a dead bit: the vendor writes the whole constant 0x8A, and its own `0c 00` writes 0x02
(OEA.7 off) — it does not care either. The pin is FLAGD under both firmwares (dv: pad 124 follows FLAGD,
182 edges in alt 3; board-unknowns.md §8). The same net is the FW3226 **INTA#** (open drain) and FPGA pad
124 (fpga-own-design.md §2), and the dv-image plan is to free PA7 as an INTA# input (PORTACFG.7 = 0) one
day: then OEA.7 must be 0 or the FX2 would drive IOA.7 into the interrupt line. Ours therefore leaves OEA.7
off (UP does not set it, DOWN clears it as the vendor). Sim (`sim_test` power cases): PORTACFG 0x80 preset,
unchanged after UP and DOWN, OEA.7 = 0 after both. nCONFIG stays low until
FPGA_BEGIN, as the vendor keeps it low until its op 05. Sim: breakpoints at `ports_pwr` and `delay_ms`
show steps 1-3 done before PA1 = 0, the 250 ms argument, PD0 / PD1 only after the delay.

**POWER_DOWN** = the vendor `0c 00` (0x13EB: IFCONFIG = 0xDF; PD2 = 0, PA3 = 1, PD0 = PD1 = PD3 = 0;
OEA = 0x02, OEB = 0, OED = 0; PA1 = 1), outputs safe first: (1) PD0-PD6 latched low (PRST# held, nCONFIG
low = FPGA unconfigured), (2) PA3 latch high, (3) IFCONFIG = 0xDF (IFCLK not driven out: no clock into a
dead FPGA / FW3226; PRST# already held), (4) OED = 0, OEA PA3 / PA7 off (nothing driven into the unpowered
parts), (5) **PA1 = 1**; loader state IDLE.

**POWER cycle = hardware reset without a replug** (owner idea 2026-12-18): DOWN, the rail off for
`off_ms` (default `PINNACLE_FX2FW_POWER_OFF_MS` = 500 ms, a guess: long enough for the rails to
discharge), UP. Resets the FPGA and the analog section (a stuck FPGA after `FPGA_FAIL`, nSTATUS low); the
FPGA is unconfigured afterwards. Host-side sequence (`pinnacle_fx2fw_power_cycle`), no firmware op. The vendor restore
(`fx2-restore-vendor`, §17) calls POWER_DOWN first to cut the rail too.

**Host (core, `pinnacle_fx2fw.c/.h`):** `pinnacle_fx2fw_power(c, action, st)`, `_power_up` (STATUS first:
already on = no UP, no wait; else UP + `power_settle_ms`), `_power_down`, `_power_cycle(c, off_ms, st)`,
`_has_power` (PROBE `FX2FW_FEAT_POWER`), `_power_name`; PROBE `power`. **`pinnacle_fx2fw_load_image`
powers up first** when the unit has the op and the power is not on (a cold unit: the vendor boot leaves
PA1 = 1, loads then time out with nSTATUS low, §15.1). CLI: `MarvinFpgaTool fw-power up|down|status|cycle
[--off-ms N]`; `fw-probe` prints the state.

**Tests:** `test_policy` (PA1 never host-writable, `pol_keep_pwr` keeps it, `pol_pwr_state`, exactly
LINE / PORT_WRITE / IFCLK / FPGA_BEGIN need the power); `sim_test` power cases (cold vendor state: takeover
leaves PA1, ops refused, SET_CONFIGURATION only latches PA3, the UP / DOWN sequences above, a load keeps
PA1 static, DOWN refused in alt 3) and PA1-keep cases (LINE, PORT_WRITE, SET_CONFIGURATION, bus reset keep
the inherited PA1 and OEA.1, powered and undriven); `static_check` (PA1 shadow / `ports_pwr` rule, no port
write in any ISR, no bit op on any port pin); `test_fx2fw_client` (op layout, host refusals, load_image
powers up and waits, cycle timing, DOWN refused while streaming, PA3 raised on open but not when off).

## 5b. PA3 on bus reset and SET_CONFIGURATION (owner 2026-12-18; full images)

PA3 (FPGA I2C-block reset, **high = held**) is driven **high on a USB bus reset and on every
SET_CONFIGURATION** (`usb.c pa3_hold`: latch from the shadow, then OEA.3 on; the OE enable latches IOA
from the shadow first, ports.c), i.e. whenever a host session starts or the host went away. Reason: our
FPGA images clear their outputs (aplay PIXOE and AC-link, the dv layer) while PA3 is high, so a crashed or
re-opened host never leaves an image driving. **Never on SET_INTERFACE** (alts never move pins, the
earlier rule stays) and **not at the takeover itself** (`usb_start`): the running image may be mid-operation
and the takeover must not glitch anything; the host's SET_CONFIGURATION right after the load (§8 step 6)
raises it, and the host lowers it with `LINE fpga-blk low` before streaming. **On macOS the
SET_CONFIGURATION never reaches the firmware** (IOKit answers an unchanged configuration itself, §15.2), so
**the host raises PA3 itself on every open of our firmware** (`pinnacle_fx2fw_open`: drain, PROBE, LINE
fpga-blk high, before anything else; also the takeover's last step) — except while the power is off (then
only the firmware's latch, nothing driven). The firmware's bus-reset raise stays. OEA.3: the vendor leaves it on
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
5. Power state read from OEA / the IOA latch (`power_init`, full 500/700; PA1 never written here); PA3 is
   **not** raised here (§5b).
6. Main loop: USB events (ISR only flags them), EP1, FPGA EP2 drain. Suspend is not entered (no
   low-power mode).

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
8. From now on only our protocol. Every later open: `pinnacle_fx2fw_open` (drain, PROBE, PA3 high, §5b).
   From cold (vendor boot, PA1 = 1) POWER_UP first (`load_image` does it, §5a). Load our FPGA image in alt 0
   and choose its IFCLK there (per image, from its manifest entry): FPGA_BEGIN with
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
owner 2026-12-18; roles unknown; in the full build it goes through the IOD shadow); loader on UART1 (TXD1 DCLK, PE4 DATA0), nCONFIG PE5, nSTATUS PE7 and CONF_DONE PE6 (roles
measured on the device, §18). Descriptors: PID 0x0206, HS bmAttributes 0xC0, bMaxPower 0. I2C refuses 0xA0/0xA1 (its C0 EEPROM
at 0x50) like everything in 0xA0-0xAF, except the one-sub-address-byte read of 0xA0 for the GUID (§5,
2026-12-18). Fits 8 KB (7637 B full after that change: 43 B left under the 0x1E00 code limit). Simulator: start-up (incl. the 1.5 s DISCON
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
- nSTATUS / CONF_DONE pin roles: Deluxe measured (§18); on the 700 they are from the vendor code.
- IFCLK changes: only while the FPGA is unconfigured or held in nCONFIG (no runt pulse can reach running
  logic) and never at takeover; FIFOs NAKALLed and reset around the write. 48 MHz overclocks the FW3226's
  PCI clock (max 33 MHz): allowed only with PRST# held, enforced by the firmware; whether the FW3226 is
  happy being clocked at 48 MHz while in reset is assumed, not measured. Whether our FPGA images meet
  timing at 48 MHz is an FPGA-side check.
- Port shadows: initialised from pin reads at takeover (an output pin reading differently from its latch at
  that moment would be latched as read, once; PA1 too: the power enable keeps that level). 0.4 has no
  single-bit port writes at all.
- SYNCDELAY sized for internal IFCLK >= 30 MHz; an external/stopped IFCLK would need more.
- Suspend not implemented (bus-powered compliance: the 700 claims 400 mA bus power at HS; suspend
  current limits ignored, as before? The vendor did enter idle on suspend).
- `delay_us` is approximate (~17 % long), nSTATUS timeout ~10-12 ms.
- PA1 = power enable is measured on the 700 only; on the 500 / 510 / 710 it is a guess (same image). The
  POWER_UP blocks the main loop for the 250 ms settle (EP0 / EP1 answered after it, as the vendor);
  the 500 ms power-cycle off time is a guess.
- FX2 port bit ops: whether SETB/CLR/MOV bit on IOx reads the pins (as TRM 13.2 says for byte reads) is not
  measured; 0.4 assumes it does and has none left (the loader and the Deluxe minimal alt mode lines write
  whole bytes; `static_check` refuses any).

## 11. Mandatory independent review before the first load (checklist)

Reviewer gets the source, this doc and the two vendor-firmware docs — not our conclusions.

- [ ] No code path writes I2C address bytes 0xA0-0xAF (i2c.c `i2c_addr`, policy.c, compile-time guard);
      no EEPROM op exists; minimal links no I2C code (`static_check` output). **Exception to re-review
      (2026-12-18, Deluxe full build only):** `i2c_read` may address 0xA0/0xA1 when `pol_i2c_ee_read_ok`
      (addr 0xA0/0xA1, nw == 1) holds — one sub-address byte, then the read; `i2c_write` passes ee = 0;
      `sim_test` (Deluxe: passes the policy; nw 0 / 2, 0xA2, writes refused; 500/700: refused) and
      `test_policy` (all addresses x nw 0-8).
- [ ] On the 500/700 nothing but `fpga_begin` and `power.c` (through `ports_iod_raw`) writes PD6 low; minimal writes no port/OE register
      at all; start-up writes no port register (`static_check`, `sim_test` "start-up keeps").
- [ ] INTSETUP is cleared before EUSB/EA; vector 0x0043 is a plain LJMP; all other vectors RETI.
- [ ] PA1 (power enable) and OEA.1 changed only by `ports_pwr` from `power.c` (POWER op), never at takeover;
      no RMW of IOA/IOD/IOE anywhere (`static_check`, sim power / PA1-keep cases); PA3 raised only on bus
      reset / SET_CONFIGURATION (and by the host's LINE on open), never on SET_INTERFACE or at start-up.
- [ ] POWER_UP / DOWN order as §5a; pin-driving ops refused while the power is off.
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
4. ~~**I2C default speed**~~ 400 kHz at start on every board since 0.7 (the Deluxe too, its ID EEPROM read without the
   100 kHz exception: `I2C_EE_100K` 0) after the owner's measurement (§21); fallback `[USB] deluxe_i2c_khz=100`.
5. ~~**GUID after takeover**~~ info-block stash (decided).
6. ~~**Generated images in git**~~ committed generated C file, host side (decided).
7. ~~**Deluxe**~~ decided 2026-12-18: PD4-PD6 per-alt pattern kept as vendor; PC6 = VBUS sense (owner
   measured), vendor DISCON kept (`DELUXE_PWR_SENSE=1`), state reported in PROBE (`FX2FW_USBF_VBUS`).
8. Suspend: implement real suspend (idle) or leave as is?
9. PA1 = power enable on the 510 / 710 (and the 500)? Measured on the 700 only; the LED there just shows
   the rail. Does the 510 / 710 LED hang on PA1 too (then not controllable), or somewhere else?
   Power-cycle off time 500 ms: enough?
10. PA3 in the minimal images: not raised there (they write no port). OK?

## 13. Changes needed outside `fx2fw/` (for the lead / core agent)

- Core: an embed of `fx2fw_<board>_<variant>_image` (CMake rule running `make -C fx2fw` or committed
  arrays), the patch + compare + load + probe sequence of §8 (`pinnacle_fx2_download` already does the
  CPUCS sequence), and an EP1 client for §5 including `fx2fw_proto.h`. The core guard
  (`pinnacle_cfg_guard.h`) refuses vendor op 81 / EEPROM-range writes — keep it for the vendor firmware;
  our opcodes need their own allow-list there.
- `pinnacle_device.c` `read_guid_a0` on the Deluxe keeps reading the same bytes (descriptor layout kept).
- 1.2: `pinnacle_cfg_guard.h` allowed op 46; the host port mirror dropped PA1; LED client + app-state table
  (all removed again in 1.3); PROBE `vbus` (was `ext_power`).
- 1.3 (done in this change): the guard allows op 48 (POWER) and refuses 46; the core power functions,
  `load_image` powers up first, `pinnacle_fx2fw_open` raises PA3; the IFCLK / PRST# policy per image in the
  manifest (`pin_images.h` `ifclk_mhz` / `release_prst`, `scripts/images-manifest.py`,
  `pinnacle_fx2fw_image_clock`: aplay30 is design 3 at 30 MHz); manifest and embedded images regenerated.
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
  **Done in 0.4 / 1.3:** the POWER op (§5a; the vendor wait is `EZUSB_Delay(250)`, not ~150 ms), and
  `pinnacle_fx2fw_load_image` powers up first.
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

## 16. Third hardware run (2026-12-18, fw 0.4 / protocol 1.3; raw output `build/hw-tests-2026-12-18-r3/` 01-14)

- **Reload over 0.3 needs a host shim:** the 1.3 host refuses fw 0.3's 23-byte PROBE reply
  (`FX2FW_PROBE_LEN` is 24 now: "malformed reply"), so `fw-load --reload` cannot read the stashed GUID from
  a running 0.3. Done with a scratch patch (accept 23 bytes, power = n/a; not committed). Not needed from
  the vendor state or over 0.4. `fw-load --full --reload --yes` then OK on both, **GUIDs kept** (700
  36959603128d3000, 500 fb82ad03128d3000), descriptors identical, features 5f, power "on" (inherited).
- **`fw-power` on the 700:** down 0.03 s (IOA 0b OEA 02 IOD 80 OED 00 in the reply; FPGA nSTATUS 0
  CONF_DONE 0; I2C 4a NACK); up **0.58 s** wall (250 ms firmware + 250 ms host; IOD 83 OED 7f, nCONFIG
  held: nSTATUS 0 until the load); then `fw-fpga-load pinmon` cold: OK in 1.3 s, 00/01 = 4d 0d.
  `fw-power cycle` (1.08 s with 500 ms off; also `--off-ms 200`) with pinmon / dv loaded: image gone
  (CONF_DONE 0, f0 NACK), the next `fw-fpga-load` (dv, pinmon) OK. **Replaces the replug for FPGA trouble.**
  After UP OEA is 0a (vendor 8a: PA7 is not re-enabled after a DOWN; FLAGD is an alternate function, no
  effect seen).
- **500: PA1 = power confirmed.** Same as the 700: after DOWN the PA2-PA6 pull-ups collapse (IOA 7e right
  after, 02 within 0.5 s; IOD 70 -> 00), i.e. the rail they hang on goes away; the SAA7113 NACKs while off
  and comes back with its reset values (status 08 c0 33 -> 00 00 00); CONF_DONE/nSTATUS 0; cold
  `fw-fpga-load pinmon` OK (1.06 s), cycle clears it, dv reloads OK.
- **IFCLK per image (700):** aplay30 -> IFCONFIG a3 (30 MHz), PRST# held; aplay -> e3 (48 MHz), PRST#
  held; dv -> a3, PRST# released. All as the manifest says.
- **Host PA3 raise on open works on macOS** (closes 15.2): aplay reg 20 = 10 (AC-link) written with PA3
  low; the next ordinary open drives PA3 high (IOA 01 -> 09) and reg 20 reads 00 afterwards. Side effect:
  multi-process register sequences that need an image bit to survive (aplay 20 b4 for codec commands)
  are cleared between tool calls; they must run in one process (here: a scratch env switch that skips
  the raise).

**Fixed after round 3 (host only, 2026-12-18):** the reload over another build of ours. Owner policy: no
backward compatibility in general, but reloading our firmware over whatever of ours runs is a dev workflow
that must work. `pinnacle_fx2fw_probe` now marks a reply with our magic, status OK and at least
`PINNACLE_FX2FW_PROBE_MIN_LEN` = 11 bytes (header, magic, protocol and firmware versions) but shorter than
`FX2FW_PROBE_LEN` as `ours_other` (versions filled) and still returns `ERR_PROTO`; only the takeover uses it:
with `reload` it goes on as over ours (GUID from INFO: magic `MCIB`, bytes 8..15 — INFO is unchanged since
1.0), without it refuses ("load ours again with --reload"). A reply shorter than 11 bytes is not ours.
Tests: `test_fx2fw_client` (23-byte PROBE: reload OK with the GUID kept, refused without `--reload`,
10 bytes refused, plain probe still `ERR_PROTO`).

## 17. Vendor restore without a replug (`MarvinFpgaTool fx2-restore-vendor`, 2026-12-18; not yet run on hardware)

`pinnacle_fx2fw_restore_vendor` (core) + the CLI command (docs/reference/fpga-tool.md). Order:

1. Image: the unit's own EEPROM C2 dump by PID (`pinnacle_fx2ram_eeprom_name`: 0212 `ee700.bin`, 0213
   `ee500.bin`), parsed with `pinnacle_fx2ram_parse_c2`; its PID must equal the unit's (else nothing is
   sent). **510 (0223) / 710 (0224): refused.** No dump exists; ee500 / ee700 differ only in the PID (C2
   header and device descriptor 0x006A), bMaxPower (0x0084: 96 / C8) and the GUID area after the code,
   so a 510 / 710 image is probably one of them with its own PID / power — but which (the owner: the 510 is
   a 710 without the video-out parts, so likely the 700 build) and its bMaxPower are unmeasured, and a
   wrong PID would make the unit enumerate as another model. Read their EEPROMs out first (then add them
   to `pinnacle_fx2ram_eeprom_name`). Deluxe: no EEPROM firmware (the driver RAM-loads the vendor's).
2. PROBE. Ours (this protocol): **POWER_DOWN** (§5a: outputs safe, IFCLK off, rail off; the FPGA is
   cleared and the analog chips lose power, as in a cold box; `STATE` in a streaming alt or during a load
   -> refused, nothing written) and **I2C_SPEED** to the boot loader's value (C2 config bit 0; 0x41 on both
   dumps = 400 kHz), since the vendor firmware never writes I2CTL. Another build of ours (`ours_other`):
   not spoken to — the vendor's start-up drives PA1 = 1 itself (§9 of fx2-vendor-firmware.md). The vendor:
   just restarted. Nothing answering: refused unless `--force` (a hung / held 8051).
3. `pinnacle_fx2ram_load` with the C2 image: CPUCS = 1, the records, read back (code range and scratch),
   CPUCS = 0 (a failed write or read-back leaves the 8051 held: replug).
4. The vendor's start-up re-enumerates the unit by itself (measured with `fx2-verify`: off USB, back after
   ~3 s at the same port path); the CLI follows it (`fx2_follow_release` / `pinnacle_fx2ram_wait_back_dev`)
   and probes f8 on the new handle (65 expected).

**What it resets vs a replug.** Same as a replug: the vendor code and initialised data (the whole C2
image, byte-identical to the EEPROM: the runtime-patched descriptor type bytes are rewritten too), the
vendor's start-up from 0000 (its TD_Init rewrites every register it owns: CPUCS clock, IFCONFIG,
PORTACFG, EP/FIFO config, port latches and OE: PA1 = 1, port D inputs), a fresh enumeration (its
DISCON / RENUM), the FPGA unconfigured and the FPGA / analog rail off (our POWER_DOWN, then the vendor's
boot state) so the SAA7113 / ADV717x / codec / FW3226 come back from power-on reset at the next `0c 01`.
**Not reset** (a replug would): the FX2 silicon itself (no power-on reset; the EEPROM boot loader does not
run, so I2CTL is set by us instead, and the C2 config byte's DISCON bit is moot because the vendor
re-enumerates anyway); FX2 registers the vendor firmware never writes keep our values (FIFOPINPOLAR 3F in
alt 0 instead of the reset 00, until a vendor alt 1-3 handler writes it; anything else ours wrote that
the vendor leaves alone); RAM the image does not cover (0x15CD-0x3FFF, scratch 0xE000-0xE1FF) keeps our
bytes until the vendor uses it; the USB connection stays up until the vendor's own disconnect. The boot
EEPROM is never touched (RAM only), so a replug still gives the exact cold state.

Tests: `test_fx2fw_client` (`test_restore_vendor`, fake FX2): ours full -> POWER_DOWN (power off, one op),
I2CTL = 400 kHz, `HwrR`, RAM = ee700 byte for byte; the 500 with ee500; PID mismatch -> nothing sent;
alt 3 -> POWER_DOWN `STATE`, nothing written, power still on; minimal (no POWER / I2C op); another build
of ours (23-byte PROBE) -> no op sent, loaded; the vendor -> restarted with only the probe sent; silent ->
refused, `--force` loads; read-back mismatch -> held, "Replug"; a non-C2 image refused. `test_fx2ram`:
0223 / 0224 have no dump.

## 18. First run of the Deluxe build (2026-12-18, fw 0.4 / protocol 1.3, MovieBox Deluxe; raw output `build/hw-tests-2026-12-18-r9/`)

Details and the board facts it settled: [fx2-deluxe-firmware.md](fx2-deluxe-firmware.md) section 12. Summary:

- **Load path (§8 Deluxe):** `fw-load --minimal` / `--full` from the vendor state: descriptor compare
  identical, read-back 0 differ, CPUCS = 0, the unit re-enumerates and is back at the same port path
  after ~2 s; the next process probes `MCFW`, board Deluxe, VBUS (PC6) present, REVID 04, CPUCS 10.
  Descriptors seen by the host equal the vendor's byte for byte (device, qualifier, both configurations,
  strings 0-2); GET_STATUS reports self-powered (vendor: 0) and string 3 STALLs (vendor: 2 junk bytes),
  both as §2 says. The GUID stash (INFO) works with the constant Deluxe GUID.
- **Back to the vendor without a replug:** any normal core bring-up (its `07 00` probe gets no `07 01`
  from ours) RAM-loads the vendor firmware again; done from the minimal and the full image.
- **Cold init:** ports exactly the vendor's TD_Init / first-poll values (IOA 7f read, OEA 88, IOD 6b,
  OED ff, IOE 1f / OEE 20, PRST# held, nCONFIG low). **POWER:** none on the Deluxe, as designed (host
  refuses, firmware `NOT_BUILT`, PA1 an input); the board's FPGA / analog rails are on from plug-in. So
  `fw-power cycle` does not exist there; the FW323's write-once GUID and a wedged analog chip need a
  replug.
- **FPGA loader (UART1 mode 0):** pinmon, dv and aplay load (CONF_DONE 1, 78,422 shifted, 300 extra
  DCLKs); dv over EP2 in 0.57 s for the whole command, pinmon over EP1 1.38 s. nSTATUS = PE7, CONF_DONE
  = PE6 confirmed (FPGA_BEGIN without data: PE7 1, PE6 0). IFCLK per image as on the 500 (aplay 48 MHz
  with PRST# held; dv 30 MHz, PRST# released).
- **I2C at 100 kHz** (inherited, the vendor never writes I2CTL): works (0x4a, 0x54, 0xf0), but the dv
  tunnel's config ROM reads take 2.7 s vs 1.3 s on the 500 (400 kHz). Open point 4 of §12 (start at
  400 kHz) matters for the Deluxe.
- **Mode lines PD5 / PD6** (kept per alt, `DELUXE_ALT_LINES`): forcing the vendor's other patterns with
  PORT_WRITE changed nothing observable on audio / composite while aplay played.

## 19. I2C at 400 kHz (firmware 0.5, protocol 1.3 unchanged; 2026-12-19, offline, not yet run on hardware)

Handoff 2026-12-18 section 3.7: the Deluxe ran I2C at 100 kHz (inherited, the vendor never writes I2CTL), so
the dv tunnel's config ROM reads took 2.7 s against 1.3 s on the 500.

- **Change.** `I2C_START_400K` is 1 by default (`config.h`): `main.c` writes I2CTL = 400 kHz at start-up, both
  boards. On the 500/510/700/710 this changes nothing in practice (the EEPROM boot loader already sets
  400 kHz: C2 config byte 0x41; our takeover inherits it; a 700 probe read I2CTL 01). I2C_SPEED still changes it.
  Build with `EXTRA_CFLAGS=-DI2C_START_400K=0` for the old behaviour.
- **Devices on the Deluxe bus and their limits.** SAA7113 at 0x4a: bit rate up to 400 kbit/s (datasheet, features).
  ADV717x at 0x54: SCLOCK 0..400 kHz, high >= 0.6 us, low >= 1.3 us (datasheet timing tables). FPGA slave at
  0xf0: synchronises SCL/SDA with a 4-sample filter in the IFCLK domain and is proven at 400 kHz on the 500/700
  (same `i2c_slave.v`, no clock stretching). The 500/700 boot EEPROM 24LC64 at 0x51: 400 kHz capable (VCC 2.5-5.5 V,
  FC-class part: 400 kHz at 2.5 V and up); it is never written and not on the Deluxe.
  **The Deluxe ID EEPROM (24C01 at 0x50) is the exception:** its 400 kHz support cannot be established. The part
  is only known from its content (128 bytes, mirrored; fx2-deluxe-firmware.md section 2); the two board photos in
  `docs/board-photos-highres/20261218_*.heic` show only the box labels, no marking; no datasheet of it is in
  `docs/datasheets`. Many 24C01 variants (the original 24C01 / 24C01A) are 100 kHz parts at VCC below 4.5 V. The
  board supply is unmeasured here (guess: 3.3 V FX2 rail, or 5 V; the vendor ran it at 100 kHz either way).
- **Decision (conservative, as the brief said):** the EEPROM read runs at 100 kHz, everything else at 400 kHz.
  `i2c_read` (Deluxe build only) sets I2CTL = 0 after the bus is idle when the transfer is the ID-EEPROM read
  (`pol_i2c_ee_read_ok`); `ep1.c` (the only caller, `I2C_READ`) restores the previous I2CTL after the call. Every exit
  of `i2c_read` has waited for STOP (or BERR: none pending) before that. `i2c_write` never touches I2CTL, and cannot
  address the EEPROM. The refusal of every EEPROM write and of 0xA0-0xAF in either direction is unchanged (no code
  path was touched). When an owner measurement or the part number shows 400 kHz is safe, delete the four lines.
- **Size.** deluxe-full is 7680 bytes: **0 bytes left under the 0x1E00 limit** (0.4: 28 left). Any further Deluxe
  change must first free bytes. The other images: marvin56-full 7977, both minimal 3213 / 3316 (the minimal
  images changed only by the version byte 0.4 -> 0.5).
- **Version.** `FW_VERSION_MINOR` 4 -> 5 (PROBE / INFO report it); protocol 1.3 unchanged (no op, length or
  feature bit changed). No compatibility is kept (app, firmware and bitstreams ship together): the committed C
  arrays (`src/core/fx2fw_images/`) are regenerated with `scripts/fx2fw-embed.sh`; the lead regenerates the hash manifest.
- **Tests (2026-12-19).** `make -C fx2fw test`: policy unit tests both boards OK, static audit selftest 13 / 13,
  ucsim runs of all four images OK. New sim checks: I2CTL after an ID-EEPROM read is back at 01 (Deluxe), other
  I2C stays at 01, the 500/700 has 01 from start-up; `static_check.py` now allows the I2CTL write in
  `i2c._i2c_read` (Deluxe only) besides `ep1` / `main`. `scripts/fx2fw-embed.sh --check` OK; ctest
  `fx2fw_images_current`, `pinnacle_fx2fw_client_b0/b1` pass. The simulator cannot show the bus speed.
- **For the Fable reviewer, before it runs on hardware:** (1) `i2c.c` `i2c_read`: the `if (ee) I2CTL = 0;` sits
  after `bus_ready()`, before the first START; no path returns without STOP having completed (finish / wait_stop);
  (2) `ep1.c`: I2CTL is restored on every status, including REFUSED / BUS (then nothing was changed or the bus is
  stuck: restoring I2CTL while SCL is held is harmless); (3) the minimal and 500/700 builds contain no new I2CTL
  write other than the start-up one (static_check output lists the writers); (4) I2CTL changes while no transfer is
  active (nothing else uses the bus: no interrupt-driven I2C); (5) `bm400KHZ` = bit 0 (TRM I2CTL), no other bit
  (STOPIE) is touched; (6) 400 kHz electrical margin: rise time (pull-ups on the Deluxe are unknown; spec 300 ns);
  (7) the 7680-byte deluxe-full image ends at 0x1DFF, xdata starts at 0x1E00 (mkimage checks it).
- **Hardware check (round 13, `scripts/hw/round13-i2c400.sh`, reads only):** load the full image, `fw-probe` shows I2CTL 01
  (400 kHz) on the Deluxe (0.4: 00); 500 loops of SAA7113 reads (`fw-i2c-rd 4a 1 00`, `... 1f`) and FPGA reads
  (`fw-i2c-rd f0 8 00`) with 0 errors; 50 interleaved GUID reads (`fw-i2c-rd a0 8 74`) and 400 kHz reads, then I2CTL
  still 01 and the GUID (`00308d12:0288dbfe` on the owner's unit) unchanged, 0x74-0x77 == 0x7C-0x7F; dv tunnel
  config ROM read time (was 2.7 s on the Deluxe) should fall to about the 500's 1.3 s. Any error: set `fw-i2c-speed 100`
  and repeat to separate speed from other causes; scope SCL rise time on the bus if 400 kHz errors appear.
- **Pre-hardware review B1 (2026-12-19): the Deluxe stays at 100 kHz until measured.** The ID EEPROM is probably
  a Microchip 24C01C (owner; VCC 4.5-5.5 V, VIH 0.7 VCC, no WP pin; it holds the C0 VID/PID header and the GUID).
  With marginal levels on a 400 kHz bus a 0xF0 transfer could be taken as an EEPROM write (guess: the risk the
  reviewer named; the vendor ran the bus at 100 kHz). The owner measures VCC and the pull-ups first.
  - **Host, done:** `pinnacle_bringup_open` sets the bus speed of the model's policy (`pinnacle_bringup_i2c_khz`:
    Deluxe 100 kHz, the 500/510/700/710 400 kHz) with I2C_SPEED right after our firmware answers (loaded or
    already running) and before any I2C transfer of the open (the GUID read is the first one), checks the I2CTL the
    reply returns, and refuses the open if it differs. Log line `bringup: I2C 100 kHz (I2CTL 00, <model>)`. Once
    the measurement allows 400 kHz on the Deluxe, change that one function (and the ctest line in
    `tests/test_fx2fw_client.c` test_image_id).
  - **Scripts, done:** `scripts/hw/round13-i2c400.sh` sets 100 kHz on the Deluxe right after the load, dumps all
    128 EEPROM bytes at 100 kHz (`fw-i2c-rd a0 10 00` .. `70`), runs the 400 kHz part only with `DELUXE_400K_OK=1`
    (else the loops at 100 kHz as a baseline), and dumps and compares all 128 bytes again at the end.
    `scripts/hw/round13-app.sh` stops when a Deluxe log shows `bringup: I2C 400 kHz` without `DELUXE_400K_OK=1`.
  - **Firmware, DONE in 0.6 (§20); was pending ( `docs/datasheets` is missing today, so `fx2fw/` cannot be rebuilt — its
    Makefile needs `docs/datasheets/fx2-eeprom/ee700.bin` — and `scripts/fx2fw-embed.sh --check` / `make -C fx2fw
    test` cannot run; source and the committed arrays must stay consistent).** The change, once the datasheets are
    back: in `fx2fw/src/config.h` make the default board-dependent,
    ```c
    #ifndef I2C_START_400K
    #if BOARD == BOARD_DELUXE      /* board.h: -DBOARD=1 from the Makefile; config.h must see board.h */
    #define I2C_START_400K 0       /* review B1: ID EEPROM on the bus, 400 kHz not yet measured safe */
    #else
    #define I2C_START_400K 1
    #endif
    #endif
    ```
    (if `config.h` is included before `board.h`, use `BOARD == 1` with a comment; the size does not grow: the `I2CTL = bm400KHZ` in `main.c` drops out
    of deluxe-full, which frees a few bytes of its 0 left), bump `FW_VERSION_MINOR` 5 -> 6, rebuild, regenerate the
    arrays (`scripts/fx2fw-embed.sh`), run `make -C fx2fw test` and `scripts/fx2fw-embed.sh --check`, update the
    sim check "I2CTL 01 at start" to 00 for the Deluxe, and let the lead regenerate the manifest. The host's
    I2C_SPEED at the open stays either way (it also fixes a unit whose firmware was loaded by an older build).
  - **Firmware, PENDING 2, DONE in 0.6 (§20): ZEROLENIN on EP2 / EP6 in alt 3** (dv-image.md section
    15: the dv image ends the host's USB read with a zero-length packet after idle by pulsing PKTEND; the FX2
    sends a ZLP for PKTEND on an empty buffer only with EPxFIFOCFG bit 2 = ZEROLENIN; from memory of the TRM,
    to be re-checked there). Today `usb.c` `apply_alt` case 3 writes `EP2FIFOCFG = 0x48; EP6FIFOCFG = 0x48`
    (INFM1 + AUTOIN, the vendor's value; the reset default 0x05 has ZEROLENIN set, but alt 3 overwrites it).
    The change, source left untouched today:
    ```c
    case 3: ...
        EP2FIFOCFG = 0x4C; SYNCDELAY; EP6FIFOCFG = 0x4C; SYNCDELAY;   /* INFM1 | AUTOIN | ZEROLENIN */
    ```
    and in `fx2fw/tools/sim_test.py` the check `expect('alt 3 FIFOCFG', ..., [0x48, 0x48])` becomes `[0x4C, 0x4C]`.
    Same code size (a constant). Harmless for acap / araw (they never pulse PKTEND). Alt 1/2 unchanged (no
    image uses PKTEND there; alt 1 EP4/EP8 0x48 is the vendor's DV path, not used by our images).
    In the same rebuild the PROBE reply advertises it (review S2): `ep1.c`, full variant,
    `d[14] |= FX2FW_FEAT_ZEROLENIN;` (0x80, already defined in `fx2fw/include/fx2fw_proto.h`; the
    sim_test PROBE check then expects the bit). The host side is done: without the bit `pin_dvlink`
    clamps DV reads to 512 B (`pinnacle_mode_usbq_fw`, a runtime check; the compile-time
    `PINNACLE_DV_ZLP_FW` is gone), with it the table's 4 KiB x 500 ms runs. Nothing else to flip.

## 20. Firmware 0.6: Deluxe starts at 100 kHz, alt 3 ZEROLENIN (protocol 1.3 unchanged; 2026-12-19, offline, not yet run on hardware)

Both pending items of §19, built once `docs/datasheets` was back (handoff-2026-12-18.md §7.4).

- **PENDING 1, done.** `config.h`: `I2C_START_400K` defaults to 0 when `BOARD == 1` (the Deluxe; `config.h` is included
  before `board.h`, so the test is on the `-DBOARD` value), else 1. The Deluxe keeps the inherited 100 kHz
  (I2CTL 00); `main.c` has no I2CTL write in deluxe-full any more (static_check: I2CTL writers `ep1._dispatch`,
  `i2c._i2c_read`). The host's I2C_SPEED at the open is unchanged (`pinnacle_bringup_i2c_khz`: Deluxe 100).
- **The 100 kHz ID-EEPROM read, now a switch.** `I2C_EE_100K` (default 1, `config.h`) guards the `I2CTL = 0` in
  `i2c_read` and the restore in `ep1.c`. Kept at 1 (the safe choice). The part is now known: ST M24C01-W (DS9398),
  400 kHz over 2.5-5.5 V, so the part itself no longer needs the exception. What still needs the owner's measurement
  (handoff §7.4): VCC on pin 8 vs the pull-up rail (VIH 0.7 VCC), the pull-up values (rise time at 400 kHz), and
  the WC pin 7 (tied high = write-protected: the mis-sampled-write risk of review B1 is gone). **Option:** once those
  are fine, build with `I2C_EE_100K 0` (deluxe-full 7652 B, frees 22 more bytes: 28 B left) and, separately, make
  `I2C_START_400K` 1 on the Deluxe and `pinnacle_bringup_i2c_khz` 400 for it (and the `test_image_id` ctest line).
  With the switch at 1 and the host at 100 kHz the exception does nothing at run time; it matters only after a host
  `I2C_SPEED 400`.
- **PENDING 2, done.** `usb.c` alt 3: `EP2FIFOCFG = EP6FIFOCFG = 0x4C` (INFM1 | AUTOIN | ZEROLENIN). TRM checked
  (`docs/datasheets/fx2.txt`, §15.6.4 bit 2 and §9.2.5 PKTEND): with ZEROLENIN = 1, "pulsing the PKTEND pin when a
  FIFO buffer is available commits a zero-length packet". The bit has no other effect: AUTOIN packetising
  (EPxAUTOINLEN, 512 B) is unchanged, it is per endpoint (alt 1 / 2 and EP4 / EP8 keep their values; the reset
  value 0x05 already had it set), OUT endpoints ignore it. The TRM's text for 0 ("Zero length packets are sent on
  PKTEND") reads as a typo against §9.2.5. The TRM note that still applies to the dv image: PKTEND must not be
  asserted unless a buffer is available (FULL flag), even for a ZLP (dv-image.md; not a firmware matter).
  Minimal build: same alt 3 value, bit not advertised.
- **Feature bit.** `ep1.c` PROBE, full variant: `d[14]` includes `FX2FW_FEAT_ZEROLENIN` (0x80). PROBE features:
  500/700 full 0xDF, Deluxe full 0x9F, minimal 0. The host (`pinnacle_fx2fw_has_zerolenin`, `pinnacle_mode_usbq_fw`,
  `pin_dvlink`, `marvin_fpga`) then keeps the 4 KiB x 500 ms DV reads.
- **Version.** `FW_VERSION_MINOR` 5 -> 6. Protocol 1.3 unchanged (the bit was already defined; no op or length change).
  A unit still running 0.5 is reloaded: the bring-up keeps a running firmware only if its INFO block carries this
  build's image id (SHA-256 over every image byte outside the INFO block; any code byte changes it).
- **Sizes.** marvin56-full 7977, marvin56-minimal 3213, deluxe-full **7674 (6 B left under 0x1E00)**, deluxe-minimal 3316.
- **Tests (2026-12-19).** `make -C fx2fw test`: policy both boards OK, static audit selftest 13 / 13, descriptor check OK,
  ucsim all four images OK. sim_test changes: I2CTL preset to 00 before start-up; new checks "I2CTL at start" (500/700
  01, Deluxe 00), "probe reports I2CTL 00" (Deluxe), an I2C_SPEED 400 kHz on the Deluxe before the I2C cases so the
  EEPROM read's switch to 100 kHz and the restore to 01 stay visible; alt 3 FIFOCFG 0x4C / 0x4C; PROBE features with
  0x80. `scripts/fx2fw-embed.sh` regenerated the four arrays, `--check` OK. Full ctest (build/agent-F2): 140 / 142;
  the two failures are `pin_images` and `images_manifest_current` (FX2 hashes not yet in the manifest; the lead
  regenerates it). `pinnacle_fx2fw_client_b0/b1` now check `has_zerolenin` (full: 1, DV queue 4 KiB; minimal: 0,
  512 B x 80).
- **For the Fable reviewer:** (1) `config.h`: `BOARD == 1` test before `board.h` is included; every source gets
  `-DBOARD` from the Makefile, so no file sees the wrong default (the host-side `tests/test_policy.c` does not use it);
  (2) deluxe-full has no start-up I2CTL write (static_check list above), marvin56-full still has `main._fw_main`;
  (3) `I2C_EE_100K` guards both halves (the `I2CTL = 0` in `i2c.c` and the restore in `ep1.c`) with the same
  condition, so neither can be built alone; (4) alt 3 0x4C on EP2 / EP6 only; alts 0 / 1 / 2 untouched; (5) the
  feature bit only in the full variant; (6) the generated arrays in `src/core/fx2fw_images/` match `fx2fw/build`
  (`--check`); (7) the dv image must assert PKTEND only with a buffer free (TRM note above).
- **Hardware check (round 13):** `fw-probe` on the Deluxe right after the load shows fw 0.6, I2CTL 00 and features
  0x9F (500/700: I2CTL 01, 0xDF); a dv capture log shows 4 KiB DV reads (not the 512 B clamp); confirm that an idle
  dv stream ends reads with a ZLP (short reads complete instead of timing out) and, if the owner wants the A/B,
  that 0.5 (0x48) did not. Deluxe 400 kHz: done in 0.7 (§21; the probe then shows fw 0.7, I2CTL 01 on the Deluxe).

## 21. Firmware 0.7: the Deluxe at 400 kHz (protocol 1.3 unchanged; 2026-12-19, offline, not yet run on hardware)

The owner measured the Deluxe's ID EEPROM (2026-12-19): **VCC 3.3 V**, **2.7 kOhm pull-ups** near it (to 3.3 V,
presumably: the FX2 is a 3.3 V part and its data sheet asks for pull-ups to 3.3 V). Part: ST M24C01-W ("ST 24C01W6 /
B406L", DS9398 Rev 8, `docs/datasheets/M24C01-W.pdf`). The owner: "I guess 400 kHz should be safe to try, and worst
case it doesn't work". Checked against the data sheets:

- **Levels.** M24C01-W at VCC >= 2.5 V: VIH = 0.7 VCC = **2.31 V**, VIL = 0.3 VCC = 0.99 V (table 13). A high is the
  pull-up rail, 3.3 V: 0.99 V above VIH. A low from the FX2 is VOL <= 0.4 V (4 mA; CY7C68013A data sheet table 14),
  0.59 V under VIL. The FX2's own inputs: VIH 2 V, VIL 0.8 V. In spec at any speed (the review-B1 worry, a 5 V EEPROM
  with 3.3 V highs, does not apply: the part runs at 3.3 V).
- **Sink current.** 3.3 V / 2.7 kOhm = 1.2 mA per line, well under the FX2's IOL 4 mA and the I2C 3 mA. The I2C
  minimum pull-up at 3.3 V is (3.3 - 0.4) V / 3 mA = 0.97 kOhm; 2.7 kOhm is above it.
- **Rise time.** I2C fast mode: tR (30 % to 70 %) <= 300 ns, tR = 0.8473 x R x C. With R = 2.7 kOhm:
  tR = 2.29 ns per pF, so **tR reaches 300 ns at C = 131 pF**. ST's own rule (figure 11): R x C < 400 ns, i.e.
  C < 148 pF; its AC tables assume Cbus <= 100 pF. Realistic bus capacitance on the Deluxe (guess, sum of pin
  capacitances plus traces): FX2 <= 10 pF, M24C01-W 8 pF (SDA) / 6 pF, SAA7113 and ADV7179 ~10 pF each (guess),
  the FPGA pad ~10 pF (guess), some cm of trace ~1 pF/cm: **~50-70 pF**, so **tR ~115-160 ns**, about half the limit.
  At 100 pF it would be 229 ns, still inside.
- **Timing.** M24C01-W at 400 kHz: tHIGH >= 600 ns, tLOW >= 1300 ns, tSU:DAT >= 100 ns, inputs ignore glitches
  < 100 ns (table 15). The FX2 runs "400 kHz" at about 300 kHz measured (CY7C68013A data sheet, note 1), which only
  adds margin. The SAA7113, the ADV717x and the FPGA slave (proven at 400 kHz on the 500/700) are unchanged.
- **FX2 requirements (TRM 13.5, data sheet "I2C Bus").** SCL / SDA are open-drain with hysteresis inputs, pulled up
  to 3.3 V (the TRM names 2.2 kOhm; 2.7 kOhm is close and gives the rise times above); 400 kHz is I2CTL bit 0 for
  "I2C peripherals that support it", which every device on the Deluxe bus now does. No clock stretching on this bus.
- **Write safety is independent of the speed.** Our firmware refuses every I2C write to 0xA0-0xAF, and its one EEPROM
  read sends exactly one address byte (a random read, never a data byte; the M24C01-W starts a write cycle only on a
  STOP right after a data byte's ACK). The WC pin (7) is still unmeasured; it no longer decides anything.

**Decision: the Deluxe runs at 400 kHz by default, with an easy way back.**

- **Firmware 0.7** (`fx2fw/src/config.h`): `I2C_START_400K` 1 on both boards (main.c writes I2CTL = 400 kHz at start-up,
  the Deluxe too); `I2C_EE_100K` 0 (no 100 kHz exception for the ID EEPROM read; the code stays behind the switch, build
  with `-DI2C_EE_100K=1` to get it back). `FW_VERSION_MINOR` 6 -> 7; protocol 1.3 unchanged (no op, length or feature bit).
  Static check: deluxe-full's I2CTL writers are now `ep1._dispatch` (I2C_SPEED) and `main._fw_main` only (0.6: `ep1`, `i2c._i2c_read`).
- **Sizes:** marvin56-full 7977, marvin56-minimal 3213, **deluxe-full 7658 (22 B left under 0x1E00; 0.6: 6)**,
  deluxe-minimal 3316 (only the version byte changed in the minimal / marvin56 builds).
- **Host:** `pinnacle_bringup_i2c_khz` returns 400 for every model. Fallback: settings **`[USB] deluxe_i2c_khz=100`**
  (`pin_settings_deluxe_i2c_khz`; 100 or 400, anything else ignored) -> `pinnacle_bringup_t.deluxe_i2c_khz`, set by
  `pin_session_bringup_init` for every engine open (capture session, analog playout); `pinnacle_bringup_i2c_khz_opt`
  applies it to a Deluxe only. The bring-up sets and reads back the speed before any I2C transfer, as before; the log line
  reads `bringup: I2C 400 kHz (I2CTL 01, Pinnacle MovieBox Deluxe)` (`, settings override` with the fallback).
  The firmware's own start-up speed matters only until that I2C_SPEED (no I2C transfer runs before it).
- **Scripts:** the `DELUXE_400K_OK` gate is gone (round13-lib.sh, round13-i2c400.sh, round13-app.sh). Every Deluxe run
  is wrapped by the ID-EEPROM guard `scripts/hw/deluxe-ee-guard.sh`: all 128 bytes dumped with `MarvinFpgaTool ee-dump`
  (two reads compared, header + GUID checked) before and after every step and at the script's end, compared byte for byte
  with the first dump of the run (or `DELUXE_EE_REF=docs/datasheets/fx2-eeprom/deluxe-<serial>.bin`); a difference or an
  inconsistent dump stops the script with exit 5 and a banner. `DELUXE_I2C_KHZ=100` is the scripts' fallback.
- **Tests (2026-12-19):** `make -C fx2fw test`: policy both boards OK, static audit selftest 13 / 13, descriptor check
  OK, ucsim all four images OK. sim_test: Deluxe "I2CTL 400 kHz at start" (01), "probe reports I2CTL 01", the EEPROM read
  leaves I2CTL at 01. `scripts/fx2fw-embed.sh` regenerated the four arrays, `--check` OK. ctest: test_pin_settings
  (the setting), pinnacle_fx2fw_client_b0/b1 (`pinnacle_bringup_i2c_khz` 400 everywhere, `_opt` with 100 / 400 / junk,
  Deluxe only), pinnacle_bootee (the Deluxe ee-dump). The FX2 hashes in the manifest are stale until the lead
  regenerates it (`pin_images`, `images_manifest_current` fail meanwhile, as expected).
- **For the Fable reviewer:** (1) config.h: both defaults; no other build switch changed; (2) deluxe-full has no
  I2CTL write in `i2c.c` and no restore in `ep1.c` I2C_READ (both behind `I2C_EE_100K`, same condition; static_check
  list above); (3) the EEPROM policy (`pol_i2c_ee_read_ok`, `pol_i2c_allowed`, the compile-time guard in policy.c) is
  untouched: no write path to 0xA0-0xAF; (4) the host: `pinnacle_bringup_i2c_khz_opt` takes the override only for
  100 / 400 and only on the Deluxe; the bring-up still refuses the open when the read-back I2CTL differs; (5) the electrical
  numbers above (VIH, tR at 131 pF, the capacitance guess); (6) the guard script stops on any byte change, also when the
  dump itself fails or is inconsistent; (7) the new `ee-dump` Deluxe path (docs/reference/fpga-tool.md): PROBE only, no port
  change, one-address-byte reads of 16 bytes, never over an existing file.
- **Hardware check (round 13):** `round13-i2c400.sh` on the Deluxe: `fw-probe` shows fw 0.7 and I2CTL 01 right after the
  load; the EEPROM baseline; 500 loops of SAA7113 / FPGA reads at 400 kHz with 0 errors; the EEPROM equal after them,
  after 50 GUID reads and at the end; the same loops at 100 kHz as the comparison. Then `round13-app.sh open` on the Deluxe:
  `bringup: I2C 400 kHz ... Deluxe`, the dv tunnel's config ROM read faster than the 2.7 s at 100 kHz (about the 500's 1.3 s).
  **If anything fails at 400 kHz:** set `[USB] deluxe_i2c_khz=100` (scripts: `DELUXE_I2C_KHZ=100`), repeat to separate
  speed from other causes, scope SCL / SDA rise time; a changed EEPROM byte stops everything (tell the owner first).
