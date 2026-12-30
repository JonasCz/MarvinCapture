# Our FX2 firmware (fx2fw)

The 8051 firmware we RAM-load into the Cypress FX2 of every unit: `fx2fw/` (plain C, sdcc 4.6, our own
register header, no fx2lib; AGPL-3.0-or-later). The host side is `src/core/marvin_hw_fx2fw.c/.h` (EP1 client,
takeover, power, stamp), `src/core/marvin_hw_fx2ram.c/.h` (0xA0 RAM access), `src/core/marvin_hw_bringup.c`
(what the app does at every open) and `src/cli/marvin_fpga.c` (`fw-*` commands,
[fpga-tool.md](fpga-tool.md)).

**Current version: firmware 0.9, EP1 protocol 1.5** (`fx2fw/src/config.h` `FW_VERSION_*`,
`fx2fw/include/fx2fw_proto.h` `FX2FW_PROTO_*`). App, firmware and FPGA images ship together: no backward
compatibility is kept, except that our firmware can always be reloaded over any build of ours.

Rules that hold everywhere:

- **RAM only. The boot EEPROM is never written** (no EEPROM op exists; a replug or power cycle brings the
  vendor firmware back on the 500/510/700/710).
- 500/510/700/710 (FX2LP CY7C68013A, QFN56): **takeover without re-enumeration** of the running vendor
  firmware; the open USB handle stays valid.
- MovieBox Deluxe (original FX2 CY7C68013-100AC, 100-pin, 8 KB RAM): the app loads ours into the blank FX2
  (no vendor firmware involved); ours **re-enumerates**.
- `docs/datasheets/` (git-ignored, never touched) holds the EEPROM dumps `fx2-eeprom/ee700.bin` /
  `ee500.bin` that the build needs ([boot EEPROM dumps](#boot-eeprom-dumps)).

## Files and build

| Path | What |
|---|---|
| `fx2fw/Makefile` | `make` builds 4 images ({marvin56, deluxe} x {full, minimal}) and audits each; `make test` adds the host unit tests, the descriptor checks and the simulator run of all four. Board: `BOARD=marvin56` (default) or `BOARD=deluxe` (`-DBOARD=0/1`) |
| `fx2fw/include/fx2fw_proto.h` | **EP1 protocol constants, shared with the host** (plain C) |
| `fx2fw/include/fx2regs.h` | FX2 SFR / XDATA registers (TRM ch. 15), only what we use |
| `fx2fw/src/board.h` | board switch: port maps, port-write policy masks, FPGA pin macros (host-includable) |
| `fx2fw/src/config.h` | build switches ([build switches](#build-switches)) |
| `fx2fw/src/policy.c/.h` | pure safety logic: I2C allow-list, port-write masks, line map, alt check, IFCONFIG rules, request lengths |
| `fx2fw/src/main.c` | start-up (takeover, or the Deluxe cold init), main loop, Deluxe VBUS gate |
| `fx2fw/src/usb.c` | INT2 ISR, EP0 standard requests, alt set-up, FIFORESET, re-enumeration (Deluxe), PA3 hold |
| `fx2fw/src/ep1.c` | EP1 dispatcher |
| `fx2fw/src/i2c.c` | polled I2C master with bounded waits (full only) |
| `fx2fw/src/fpga.c` | Cyclone passive-serial loader (bit-bang on the 500/700, UART1 mode 0 on the Deluxe) and FPGA_STAMP (full only) |
| `fx2fw/src/ports.c` | port latch shadows: the only whole-byte IOA / IOD / IOE writer (full only) |
| `fx2fw/src/power.c` | PA1 power enable, POWER op (500/510/700/710 full only); the only caller of `ports_pwr` |
| `fx2fw/src/audio.c` | AUDIO op and the audio path of the acap / araw images ([audio path](#audio-path); 500/510/700/710 full only) |
| `fx2fw/src/delay.c` | busy-wait delays (`delay_us` ~17 % long) |
| `fx2fw/tests/test_policy.c` | host unit test of `policy.c`, both boards |
| `fx2fw/tools/mkimage.py` | .ihx -> flat `.bin` + C array; memory-map and start-up checks; fails on non-empty XINIT / XISEG / PSEG (sdcc's start-up would load `__XPAGE` into SFR 0xA0 = IOC) |
| `fx2fw/tools/static_check.py` | audits the compiled asm (see [tests](#tests)); `--selftest` seeds 15 violations, each must be caught |
| `fx2fw/tools/sim_test.py` | runs each image in ucsim (`s51`): start-up, EP0, alts, every EP1 op, the POWER sequences, PA1 / PA3 rules, FPGA_STAMP, AUDIO (handshake and ring; the autopointers and the FPGA are not modelled) |
| `scripts/re/fx2_desc_extract.py` | extracts the descriptors from `ee700.bin` and emits `startup.asm` (vectors, descriptors, info block, the GSFINAL jump, RAM-clear / XINIT hooks, stack); `--check`, `--verify-bin`, `--compare ee500.bin` |
| `scripts/fx2fw-embed.sh` | regenerates the committed C arrays `src/core/fx2fw_images/fx2fw_<board>_<variant>.c/.h`; `--check` compares them with a fresh build (ctest `fx2fw_images_current`) |
| `cmake/fx2fw_images.cmake`, `src/core/marvin_hw_fx2fw_images.c` | the arrays in the core (`marvin_hw_fx2fw_embedded`) |

Outputs per image in `fx2fw/build/<board>-<variant>/` (git-ignored): `fx2fw.ihx`, `fx2fw.bin` (flat RAM image
from 0x0000, what the host writes), `fx2fw.map`, `fx2fw_<board>_<variant>.c/.h`. Needs `sdcc`, `sdas8051`,
`python3`, a host `cc`, `s51` for the simulator, and the EEPROM dumps. On the dev setup the build runs on the
Linux host (`scripts/linux-remote.sh`).

**Embedded images (owner decision 2026-12-18):** the generated C arrays are committed and checked against
`fx2fw/` when sdcc and the dumps are present. **The build is deterministic**: a clean rebuild gives
byte-identical `.ihx`, `.bin`, `.c`, `.h` for the same sdcc version (4.6.0 #16555); another sdcc version may
legitimately produce other code, so a mismatch should be read together with the sdcc version. After a
regeneration the image manifest is regenerated too (its FX2 hashes; [fpga-images.md](fpga-images.md)).

Two sdcc traps the simulator found (both fixed, keep them in mind):

- sdcc keeps caller values in r6 / r7 across calls to `__naked` asm functions, so every `__naked` function
  (`fpga_shift`, `delay_us`, `take64`, `copy64`) saves every register it uses.
- With no C `main()`, sdcc emits no GSFINAL jump and no RAM-clear hooks: `startup.asm` supplies both (IRAM
  must be cleared: after a takeover it holds the vendor's values), and `mkimage.py` checks the jump.

### Build switches

`fx2fw/src/config.h`, all overridable with `EXTRA_CFLAGS=-D...`:

| Switch | Default | Meaning |
|---|---|---|
| `VARIANT_FULL` | per image | 1 full, 0 minimal ([variants](#variants)) |
| `ALT_MASK` | 0x0D | allowed alts (alt 1 refused; 0x0F enables it) |
| `FIFOPINPOLAR_IDLE` | 0x3F | FIFOPINPOLAR written first in every alt ([register values per alt](#register-values-per-alt)) |
| `I2C_START_400K` | 1 | I2CTL = 400 kHz at start-up, both boards (since 0.7) |
| `I2C_EE_100K` | 0 | 1 = drop to 100 kHz for the Deluxe ID-EEPROM read (removed exception, kept behind the switch; deluxe-full ~22 B larger) |
| `I2C_ALLOW_*` | 0x4A, 0x54, 0xF0 | I2C allow-list; a compile-time `#error` stops one containing 0xA0-0xAF |
| `RENUM_DISCON_MS` | 1500 | Deluxe re-enumeration DISCON pulse |
| `DELUXE_PWR_SENSE` | 1 | Deluxe: PC6 low -> DISCON (vendor behaviour) |
| `DELUXE_ALT_LINES` | 1 | Deluxe: the vendor's per-alt PD5 / PD6 pattern |
| `POWER_SETTLE_MS` | 250 | POWER_UP settle (the vendor's delay) |

`IFCLK_DEFAULT` no longer exists (`#error` if given): IFCONFIG is never written at start-up.

## Tests

`make -C fx2fw test` (all must pass; a compiler warning fails the build):

- `test_policy` (both boards): every policy function, incl. the PRST# / IFCLK interlock with known / unknown
  shadow bits, PA1 never host-writable, which ops need the power, the EEPROM read exception for all addresses
  x nw 0-8.
- Descriptor checks: identical to `ee700.bin` 0x0060-0x01AF (Deluxe: exactly the 3 expected bytes);
  `--compare ee500.bin` shows exactly the PID low byte and bMaxPower.
- `static_check.py`: which function writes ports / I2C / IFCONFIG / I2CTL; whole-byte IOA / IOD / IOE only
  from the shadow (shadow stored before the port write; the loader's IOD values built from `sh_iod`, never a
  pin read); **no read-modify-write of IOA / IOD / IOE anywhere** (byte RMW or a bit op on any PAx / PDx pin);
  no port write in any interrupt function; PA1's shadow stored only by `ports_init` / `ports_pwr` /
  `ports_write` (after `pol_keep_pwr`), `ports_pwr` called only from `power.c`; the I2C last-byte read right
  after STOP. The minimal 500/700 image writes exactly one audited register, CPUCS. Audio: PORTACFG is
  written only by `audio_op` / `audio_stop` (and the Deluxe cold init); `take64` writes IOA only from the
  shadow (PA7 set or clear) and its byte loop is exactly 64 x `mov a,_IOB` / `movx @r1,a`; `take64` and
  `copy64` save every register they use; `audio.c` `RING_LO` equals the Makefile's marvin56 `CODE_SIZE`.
- `sim_test.py`: all four images in ucsim. Limits: no USB core in the model (the USBIRQ race is not
  testable), Deluxe port E inputs cannot be driven (its FPGA path only to the nSTATUS timeout), and the
  simulator cannot show the I2C bus speed.

Host ctests: `marvin_hw_fx2fw_client_b0` / `_b1` (`tests/test_fx2fw_client.c`: op layouts, host refusals, the
takeover against a fake FX2 with the real `ee700.bin` / `ee500.bin` descriptors, reload over another build
of ours, power up / cycle timing, PA3 on open, ZEROLENIN, the bring-up's I2C speed), `marvin_hw_fx2ram`
(`test_fx2ram`), `marvin_hw_bootee` (`test_bootee`, ee-dump), `fx2fw_images_current`. Tests that need
`docs/datasheets` skip (return 77) without it.

## Variants

| | minimal | full |
|---|---|---|
| EP0, descriptors, alts (EPxCFG / FIFO registers) | yes | yes |
| EP1 ops | PROBE, ECHO, INFO; the rest answer `NOT_BUILT` | all ([operations](#operations)) |
| port / OE writes | **none** on the 500/700 (Deluxe: only the cold init) | only PORT_WRITE / LINE (policy), the FPGA loader, POWER, the PA3 hold |
| IFCONFIG | never written | never at start-up / alt / SET_CONFIGURATION; only the IFCLK op and FPGA_BEGIN with `SET_IFCLK` |
| I2C | **no I2C code linked** | allow-list 0x4A / 0x54 / 0xF0 (+ the Deluxe ID-EEPROM read) |
| PA1 power | none (POWER `NOT_BUILT`; PROBE reports the inherited state) | POWER op on the 500/510/700/710; Deluxe none |
| PA3 on bus reset / SET_CONFIGURATION | not touched | driven high ([PA3 policy](#pa3-policy)) |
| FPGA_STAMP | `NOT_BUILT` | 500/510/700/710 only (Deluxe: `NOT_BUILT`, no code space) |
| AUDIO (PA7 as a port) | `NOT_BUILT` | 500/510/700/710 only (Deluxe: `NOT_BUILT`, no RAM for the ring) |

The app always loads the full image; the minimal one is a diagnostic (`fw-load --minimal`).

## Boards

| | 500 / 510 / 700 / 710 (`marvin56`, board 0) | MovieBox Deluxe (`deluxe`, board 1) |
|---|---|---|
| Chip | CY7C68013A QFN56 (FX2LP), 16 KB RAM, REVID 01 | CY7C68013-100AC (original FX2, owner photo 2026-12-18), 8 KB RAM, REVID 04 |
| Boot | vendor C2 firmware from the 24LC64 at 7-bit 0x51 | blank FX2, VID/PID 2304:0206 from a C0 EEPROM at 7-bit 0x50 |
| Load | takeover, no re-enumeration | load into the blank FX2, ours re-enumerates (DISCON 1.5 s) |
| Descriptor patches (default) | PID 0x0212, HS bmAttributes 0x80, bMaxPower per model | PID 0x0206, 0xC0 (self-powered), 0 mA |
| FPGA loader | PD4 DCLK / PD5 DATA0 bit-bang, PD6 nCONFIG, PD7 nSTATUS, PA0 CONF_DONE | UART1 mode 0: TXD1 DCLK, PE4 (RXD1OUT) DATA0, PE5 nCONFIG, PE7 nSTATUS, PE6 CONF_DONE |
| Power | PA1 = FPGA / analog power enable, active low (POWER op) | rails on from plug-in, no power op |
| VBUS sense | — (bus-powered) | PC6 |
| PROBE features (full) | 0xDF | 0x9F |

Common to both: PD0 SAA7113 CE, PD1 0x54 (ADV717x) reset, PD2 FW32x PCI PRST#, PD3 codec reset (all active
low), PA3 FPGA I2C-block reset (active **high**), PA7 = FLAGD (the audio request line while AUDIO is on:
[PA7 and FLAGD](#pa7-and-flagd)), FD on port B, FIFOADR PA4 / PA5, SLOE PA2,
PKTEND PA6; EPxCFG / FIFOCFG / PINFLAGS / FIFOPINPOLAR per alt identical. Board pin map:
[../board-schematic.md](../board-schematic.md); the Deluxe map: [Deluxe board map](#deluxe-board-map).

## Memory map

| Range | Use |
|---|---|
| 0x0000-0x0002 | reset vector `LJMP __sdcc_gsinit_startup` |
| 0x0003-0x005B | other 8051 vectors, all `RETI` except **0x0043 `LJMP _usb_isr`** (INT2). No autovectoring: we write INTSETUP = 0, because the vendor leaves AV2EN set, which would rewrite byte 0x0045 of our jump |
| 0x0060-0x01AF | descriptor block at the vendor's addresses ([byte-identical descriptors](#byte-identical-descriptors)); the INT6 vector 0x0063 lies inside, never enabled (as in the vendor image) |
| 0x01B0-0x01CF | host info block, 32 bytes ([info block](#info-block)) |
| 0x01D0-0x22FF (500/700) / 0x01D0-0x1DFF (Deluxe) | code. `-Wl-bHOME=0x01D0` keeps relocatable code off the absolute areas: the linker does **not** avoid them by itself |
| 0x2300-0x3FFF (500/700) | audio ring, 116 packets of 64 bytes ([audio path](#audio-path)) |
| 0x1E00-0x1FFF (Deluxe) | xdata (`--xram-size 0x200`) |
| 0xE000-0xE1FF | 500/700: xdata (the scratch RAM, `--xram-size 0x200`). Deluxe: unused |
| IRAM | registers, data, stack |

Two maps: the Deluxe has 8 KB, everything below 0x2000. On the 500/700 the code must end below the ring
(`Makefile` `CODE_SIZE` = `audio.c` `RING_LO` << 8; move both together, in steps of 0x100 = 1.25 ms of audio),
and the ring leaves no main RAM for xdata. The host loads up to 0x4000 for these units
(`MARVIN_HW_FX2RAM_CODE_END_LP`) and up to 0x2000 for the Deluxe (`MARVIN_HW_FX2RAM_CODE_END_FX2`).

### Image sizes

What the host writes (`src/core/fx2fw_images/*.h`, firmware 0.9):

| Image | Bytes | Limit |
|---|---|---|
| marvin56-full | 8885 | 8960 (0x2300) |
| marvin56-minimal | 3229 | 8960 |
| deluxe-full | 7674 (**6 B left**) | 7680 (0x1E00) |
| deluxe-minimal | 3332 | 7680 |

The Deluxe full image is the tight one: any Deluxe change must first free bytes (that is why FPGA_STAMP,
~180 B, is not built there). `--opt-code-size` saves nothing; `I2C_EE_100K` costs ~22 B. marvin56-full has 75 B
below the ring; growing past that moves the ring up.

### Info block

0x01B0, 32 bytes, filled by the host before the load, returned verbatim by INFO; the firmware reads only
CONFIG / ALT (`fx2fw_proto.h` `FX2FW_INFO_*`):

| Offset | Content |
|---|---|
| 0-3 | `"MCIB"` |
| 4 | version 1 |
| 5 | flags: b0 = CONFIG / ALT valid (start-up uses them) |
| 6, 7 | configuration, alt at load time |
| 8-15 | the unit's 1394 GUID (opaque to the firmware: the host's stash, so it survives an app restart) |
| 16-17 | PID (LE) |
| 24-31 | image id: first 8 bytes of SHA-256 over the image's used bytes (address order, info block excluded, patch points unpatched), `marvin_hw_fx2fw_image_id` |

At every open the bring-up keeps a running firmware only when its INFO block carries this build's image id;
otherwise it loads ours over it (`marvin_hw_bringup_open`).

## Byte-identical descriptors

The descriptor block sits at **the vendor's own RAM addresses**, 0x0060-0x01AF (device 0x0060, qualifier
0x0072, HS config 0x007C, FS config 0x0120, strings 0x0140 / 0x0144 / 0x0172), generated from `ee700.bin`.
Byte identity with what the running vendor firmware serves is what lets the takeover keep the handle.

- **Patch points** (`FX2FW_PATCH_*`): 0x006A / 0x006B idProduct, 0x0083 HS bmAttributes, 0x0084 HS bMaxPower.
  The vendor 700 / 500 images differ in exactly 0x006A and 0x0084. **The host patches from the device's live
  descriptors** before the load and refuses to load on any difference in the compare (500/700; the Deluxe only
  warns: it re-enumerates). We never read an EEPROM for this. Expected values for a warning
  (`marvin_hw_fx2fw_expected_power`): 700 80 / C8, 500 and 510 80 / 96 (the dumps), 710 80 / C8 (a guess: as the 700, no dump), Deluxe C0 / 00.
- The config type bytes are patched in RAM exactly as the vendor's reset / high-speed ISRs do (0x007D / 0x0121
  = 02 for the current speed, 07 for the other). The descriptor compare normalises only that byte.
- Served with SUDPTR auto mode (EP0 max packet 64, all offsets even; length clipped to wLength by the core).

## Differences from the vendor

On purpose, at EP0:

- GET_CONFIGURATION answers correctly (the 700 vendor answers a stale EP0BUF byte: a compiler-dedup bug).
- SET_INTERFACE to the current alt re-applies it and resets the data toggles (USB requires it; the vendor
  skips it). Windows never sends it, though: WinUSB answers a SET_INTERFACE for the current alt with success
  and the unit sees nothing (measured, [host-1394.md](host-1394.md#isochronous-transmit-host-side)). A host that
  wants the reset uses `marvin_hw_reselect_alt` (through the other of alt 2 / 3). Unknown alts, a wrong
  bmRequestType, vendor / class requests, SET_DESCRIPTOR, SYNCH_FRAME and TEST_MODE STALL (the vendor dispatches
  on bRequest only and accepts any alt silently).
- GET_STATUS(device): self-powered bit from the current-speed config's bmAttributes (700: HS 0 / FS 1;
  Deluxe `01 00`, the vendor `00 00`). String index 3 STALLs (the Deluxe vendor returned 2 junk bytes).
- Suspend is never entered (no low-power mode); WAKEUPCS is never written.

## EP1 protocol

Constants: `fx2fw/include/fx2fw_proto.h` (the core includes it). EP1 OUT 0x01 / EP1 IN 0x81, bulk, 64 bytes
at both speeds. **One request per packet, exactly one reply per request**, always (unlike the vendor, which
drops unknown ops and busy I2C ops). The next request is taken only after the previous reply was read.
While AUDIO is on, EP1 IN also carries audio packets, unasked: their first byte is 0x71
(`FX2FW_AUDIO_MARK`), which is never the op of a reply (and must never become one), so a reader sorts by
byte 0 ([audio path](#audio-path)).

```
request: [op] [tag] [args...]            (2..64 bytes)
reply:   [op] [tag] [status] [data...]   (3..64 bytes)
```

`tag`: chosen by the host, echoed. **The host uses a fresh tag per request and discards replies with another
op / tag**: after the takeover a stale vendor reply may still be armed in EP1 IN (a CPU reset does not unarm
IN endpoints, TRM Table 7-1). A request shorter than 2 bytes gets `[op or 0] [0] [BAD_LEN]`. Multi-byte values
are little-endian.

### Status codes

`00 OK`, `01 UNKNOWN_OP`, `02 BAD_LEN`, `03 BAD_ARG`, `04 REFUSED` (safety policy, nothing changed), `05 NACK`
(I2C), `06 BUS` (I2C bus error / timeout ~50 ms), `07 STATE` (wrong state), `08 TIMEOUT` (nSTATUS), `09
NOT_BUILT` (not in this variant / board), `0A FPGA_FAIL` (CONF_DONE low).

### Operations

| op | name | request args | reply data (after status) | built in |
|---|---|---|---|---|
| F8 | PROBE | — | 21 bytes ([PROBE reply](#probe-reply)); reply length 24 | both |
| 47 | ECHO | 0..61 bytes | the same bytes | both |
| 45 | INFO | — | the 32-byte info block | both |
| 48 | POWER | `action`: 0 DOWN, 1 UP, 2 STATUS | 5 bytes: power state, IOA latch, OEA, IOD latch, OED. UP replies after the 250 ms settle; `STATE` outside alt 0 or during a load | full, 500/510/700/710 |
| 40 | PORT_READ | — | 7 bytes: IOA, IOD, OEA, OED, IOE, OEE, IOC (the last three 0 on the 500/700) | full |
| 41 | PORT_WRITE | `n`, then n x (`port` `mask` `value`), n = 1..20 (n > 20 -> BAD_LEN before the 3 + 3n length check, which would wrap in 8 bits) | as PORT_READ, after the writes | full |
| 42 | LINE | `line` `level` (0 low, 1 high, 2 float = OE off) | as PORT_READ | full |
| 43 | IFCLK | `sel`: b0 48 MHz (else 30), b1 invert; other bits 0. Only while the FPGA is unconfigured and no load runs (`STATE`); any IFCONFIG change only with PRST# held (`REFUSED`); the current value is accepted as is. On a change: NAKALL -> IFCONFIG -> FIFORESET | IFCONFIG (also on errors) | full |
| 44 | FIFO_RESET | — | — | full |
| 50 | I2C_WRITE | `addr8` `data[0..61]` (0 data = address probe) | number of data bytes ACKed | full |
| 51 | I2C_READ | `addr8` `nr` (1..61) `w[0..8]` (written first, then repeated START + read) | `nr` bytes | full |
| 52 | I2C_SPEED | 0 = 100 kHz, 1 = 400 kHz | I2CTL | full |
| 60 | FPGA_BEGIN | `len32` `flags` `pulse16` (9-byte request; nCONFIG low µs, < 40 -> 50). flags b0: also take data from EP2 OUT (high speed); b1 `SET_IFCLK`: switch IFCLK to the selector in b3:2 while nCONFIG is low (a selector without b1 = `BAD_ARG`). **Alt 0 only** (`STATE`); an IFCONFIG change with PRST# not held -> `REFUSED` before nCONFIG moves; without `SET_IFCLK` while IFCLK is not driven out (0xDF) -> `STATE`. Clears the FPGA stamp | nSTATUS, CONF_DONE | full |
| 61 | FPGA_DATA | 1..62 bytes (not more than remain) | remaining (u32) | full |
| 62 | FPGA_END | `clocks16` extra DCLK cycles | 12 bytes: state, nSTATUS, CONF_DONE, EP2 overrun, remaining (u32), shifted (u32); `FPGA_FAIL` if CONF_DONE low, `STATE` if bytes remain | full |
| 63 | FPGA_STATUS | — | the same 12 bytes | full |
| 64 | FPGA_ABORT | — | — (stops the loader, never touches nCONFIG) | full |
| 65 | FPGA_STAMP | — (read) or 16 bytes (set) | 17 bytes: [0] valid, [1..16] stamp ([FPGA stamp](#fpga-stamp)); reply length 20, also with BAD_LEN / STATE | full, 500/510/700/710 (Deluxe `NOT_BUILT`) |
| 70 | AUDIO | `arg`: 0 OFF, 1 ON, 2 STATUS (3-byte request). ON: alt 3 only (`STATE`); it empties the ring and makes PA7 the request line. OFF, every SET_INTERFACE / SET_CONFIGURATION and a bus reset end it | 3 bytes (only with OK): on, packets in the ring now, the most since the last AUDIO op; reply length 6 | full, 500/510/700/710 (Deluxe `NOT_BUILT`) |

While the power is not on (OFF, or UNKNOWN = PA1 not driven), LINE, PORT_WRITE, IFCLK, FPGA_BEGIN and AUDIO
answer `STATE` (`pol_needs_power`). The op 46 (the 1.2 LED op) answers `UNKNOWN_OP` and is refused by the host.

### PROBE reply

Data bytes after the 3-byte header:

| Byte | Content |
|---|---|
| 0-3 | `'M' 'C' 'F' 'W'` |
| 4, 5 | protocol major, minor (1, 5) |
| 6, 7 | firmware major, minor (0, 9) |
| 8 | variant (0 minimal, 1 full) |
| 9 | board (0 marvin56, 1 deluxe) |
| 10 | usb flags: b0 high speed, b1 configured, b2 VBUS sense present (Deluxe), b3 VBUS present (Deluxe PC6 high; informational) |
| 11, 12, 13 | configuration, alt, alt mask |
| 14 | features: b0 ports, b1 I2C, b2 FPGA, b3 IFCLK, b4 IFCLK at FPGA load, (b5 the removed LED, never reused), b6 POWER, b7 ZEROLENIN |
| 15 | FPGA loader state (0 idle, 1 active, 2 error) |
| 16, 17, 18, 19 | IFCONFIG, I2CTL, CPUCS, REVID |
| 20 | power state: 0 off, 1 on, 2 unknown (PA1 not driven), FF n/a (Deluxe) |

FPGA_STAMP and AUDIO have no feature bit (b0-b7 are taken or retired): they exist from protocol 1.4 and 1.5 on
(full 500/700 build).

### Telling the firmwares apart

Opcodes 40-70 avoid the vendor's (01-09, 0c, 80, 81, e0), so a command sent to the vendor firmware by mistake
is ignored. **PROBE shares F8 with the vendor's version op**: send `f8 <tag>`; the vendor replies 2 bytes
(`f8 65` 500/700, `f8 6f` Deluxe), ours 24 bytes `f8 <tag> 00 'MCFW' ...`. `marvin_hw_fx2fw_probe`:

- our full reply -> OK; another build of ours (our magic, status OK, at least
  `MARVIN_HW_FX2FW_PROBE_MIN_LEN` = 11 bytes but shorter than 24) -> `ours_other`, versions filled, `ERR_PROTO`.
  Only a reload goes on over it (GUID from its INFO block: magic `MCIB`, bytes 8..15, unchanged since 1.0);
  shorter than 11 bytes is not ours.
- a 2-byte f8 answer -> the vendor (reading goes on for `vendor_wait_ms`: our tagged reply may follow a stale
  vendor one).

The host guard `marvin_hw_fx2fw_request_forbidden` (`src/core/marvin_hw_cfg_guard.h`) allows only our opcodes,
mirrors the firmware's I2C allow-list and keeps every vendor refusal ([hazards](#hazards)).

### Protocol history

| Protocol | Firmware | Change |
|---|---|---|
| 1.1 | 0.1-0.2 | FPGA_BEGIN `SET_IFCLK` + selector, feature b4; FPGA_BEGIN only in alt 0; IFCLK op only with the FPGA unconfigured and PRST# held; PRST# release refused at 48 MHz; PROBE usb flags b2 / b3 |
| 1.2 | 0.3 | LED op 46 (removed again); PA1 no longer host-writable (LINE 5 `BAD_ARG`, PORT_WRITE IOA / OEA bit 1 `REFUSED`); PA3 raised on bus reset / SET_CONFIGURATION |
| 1.3 | 0.4-0.7 | LED op removed (PA1 is the power enable); POWER op, feature b6; PROBE byte 20 (24 bytes); pin-driving ops need the power. 0.5-0.7 kept 1.3: I2C 400 kHz at start (0.5, Deluxe 0.7), alt 3 ZEROLENIN + feature b7 (0.6) |
| 1.4 | 0.8 | FPGA_STAMP op 65 (500/510/700/710 full) |
| 1.5 | 0.9 | AUDIO op 70 (500/510/700/710 full); 0x71 audio packets on EP1 IN |

## Ports and lines

PORT_WRITE checks the whole list first (all-or-nothing) against `board.h`, then applies the triples in order
(latch before the OE bit, so no glitch). Port ids: 0 IOA, 1 IOD, 2 OEA, 3 OED, 4 IOE, 5 OEE, 6 IOC. Triples with
mask 0 write nothing. Host-writable bits:

| | IOA | IOD | OEA | OED | IOE / OEE / IOC |
|---|---|---|---|---|---|
| 500/510/700/710 | 0x08 (PA3) | 0x0F (PD0-PD3) | 0x08 | 0x0F | — |
| Deluxe | 0x08 (PA3) | 0xFF (PD4-7 are unknown mode lines there) | 0x08 | — (stays 0xFF) | — |

So on the 500/700 **PD6 (nCONFIG), its OE and PD4 / PD5 (DCLK / DATA0) change only through FPGA_BEGIN and
POWER**; the inputs PA0 (CONF_DONE) and PD7 (nSTATUS) can never become outputs; PA1 and OEA.1 only through POWER.

LINE ids (`FX2FW_LINE_*`; LINE drives latch, then OE):

| Line | Pin | Meaning |
|---|---|---|
| 0 `saa-ce` | PD0 | SAA7113 CE, low = held |
| 1 `enc-rst` | PD1 | 0x54 (ADV717x) reset, low = held |
| 2 `prst` | PD2 | FW32x PCI PRST#, low = held, 1 = released |
| 3 `codec-rst` | PD3 | AC'97 codec reset, low = held |
| 4 `fpga-blk` | PA3 | FPGA I2C-block reset, **high = held** |
| 5 | PA1 | absent on both boards (`BAD_ARG`): the power enable, POWER only |

### Port latch shadows

IOx reads return **pin levels** (TRM 13.2), and an FX2 bit op on IOx (SETB / CLR / MOV bit) is a
read-modify-write of the whole port from the pins: a PD6 misread in switching noise would latch nCONFIG low
mid-stream. So whole-byte port writes are made only from shadow latches (`ports.c`), never from a read, and
**the firmware has no bit op on any port pin** (`static_check`; whether a bit op really reads the pins is not
measured, the firmware assumes it does).

- 500/700: the shadows are read once from the inherited pins at the takeover, every bit **unknown until
  written** (an OE = 0 bit reads whatever the pin floats at). Any whole-byte write makes the shadow known.
  An OE bit is never set 0 -> 1 without first latching the port from the shadow, so a newly driven pin drives
  the shadow value (found by review: an OE enable once drove a stale vendor latch onto PRST#).
- Deluxe: the cold-init constants (known from the start, no pin read).
- PORT_WRITE / LINE compute from the shadow; PORT_READ reports the pins.
- 500/700: every `ports_write` IOD byte has bit 6 (nCONFIG) = 1; FPGA_BEGIN and POWER drive it low through
  `ports_iod_raw` (a whole byte from the shadow). A takeover inside the vendor's nCONFIG-low window (between
  `0c 01` and its op 05), or after our POWER_UP, is ended by the first `ports_write` IOD (harmless: CONF_DONE
  stays low).
- PA1's shadow starts as the inherited level; `ports_write` keeps PA1 and OEA.1 whatever it is given
  (`pol_keep_pwr`); only `ports_pwr` changes them.

## IFCLK and the FW3226

IFCLK is also the FW3226's PCI clock (PCLK, max 33 MHz; measured: [../board-schematic.md](../board-schematic.md))
and the clock the running FPGA image was built for. So:

- **IFCONFIG is never written at start-up, on alt changes or on SET_CONFIGURATION**; the inherited value stays
  (vendor 0xA3 = internal 30 MHz out, sync slave FIFO, after its `0c 01`; 0xDF at its boot). One writer,
  `usb_ifconfig_write`, reached only from the IFCLK op (FPGA unconfigured) and FPGA_BEGIN with `SET_IFCLK`
  (nCONFIG low). Reason: the TRM documents no glitch-free switch of the internal 30 / 48 MHz mux (§15.5.2),
  so IFCLK changes only while no FPGA logic runs. `delay_us(5)` separates nCONFIG low and the IFCONFIG write.
- **The host chooses IFCLK per FPGA image at load time** (manifest `ifclk_mhz` / `release_prst`,
  `marvin_hw_fx2fw_image_clock`; the host always sends `SET_IFCLK`).
- **48 MHz only for images that don't use PCI, with the FW3226 held in PRST#**, enforced by the firmware:
  **any** IFCONFIG change (also 30 MHz, inversion; owner, conservative) is refused unless PRST# is held (PD2
  shadow 0, **known**, OED.2 = 1), and while IFCLK is driven out at 48 MHz (IFCONFIG & 0xE0 == 0xE0; 0xDF has
  IFCLKOE = 0 and does not count) any LINE / PORT_WRITE whose result would release PRST# (PD2 high or OE off) is
  refused. Consequence: after a takeover the host drives PRST# low once before any IFCLK change (the loader
  does). Whether the FW3226 is happy clocked at 48 MHz while in reset is assumed, not measured.
- SYNCDELAY after every FIFO / IFCLK-domain write is **one NOP** (sdas takes `;` as a comment, so the macro's
  `nop; nop; nop; nop` is one instruction); the DPTR load and the MOVX of the next register access supply the
  rest of the TRM's delay (§15.14; 4 instruction cycles at IFCLK 30 MHz and a 48 MHz CPU).

## I2C

Full images only. Polled master, every wait bounded (~50 ms), so a stuck bus returns `BUS` instead of hanging
the firmware (the vendor hangs).

- **Allow-list:** 8-bit 0x4A/0x4B (SAA7113), 0x54/0x55 (ADV717x), 0xF0/0xF1 (FPGA slave). **0xA0-0xAF is
  refused twice** (allow-list, and again at the START); a compile-time `#error` stops an allow-list containing
  it. No EEPROM op, no EEPROM write path. The one exception: [Deluxe ID-EEPROM read](#deluxe-id-eeprom-read).
- After a bus error (BERR) no STOP is set (the engine has already floated the bus, TRM 13.5.2.1); the next
  transaction skips the STOP wait and re-STARTs (TRM 13.5.3 step 1): that is the recovery attempt, `BUS` again
  means the bus is still held. No clocking-out of a stuck SDA.
- A data byte is never written while I2CS.START is still set (`put_byte` returns `BUS`); the last read byte is
  taken right after STOP (`I2CS |= STOP; last = I2DAT;`, 2 instructions apart, checked in the compiled code).
- A transaction the vendor's interrupt-driven engine left half done at the CPU reset: our first transaction
  waits (bounded) for STOP and returns `BUS` if the engine is stuck.

### I2C speed

**400 kHz on every board** since firmware 0.7: `I2C_START_400K` = 1 writes I2CTL at start-up; on the 500/700
this changes nothing (the EEPROM boot loader already sets 400 kHz: C2 config byte 0x41, inherited; the vendor
firmware itself never writes I2CTL). The host also sets each model's speed with I2C_SPEED right after the load
and before any I2C transfer of the open, reads it back and refuses the open on a mismatch
(`marvin_hw_bringup_i2c_khz`: 400 for every model; log `bringup: I2C 400 kHz (I2CTL 01, <model>)`).
**Fallback for the Deluxe:** setting `[USB] deluxe_i2c_khz=100` (`marvin_settings_deluxe_i2c_khz`, 100 or 400,
anything else ignored; `marvin_hw_bringup_i2c_khz_opt` applies it to a Deluxe only; scripts:
`DELUXE_I2C_KHZ=100`).

Why the Deluxe bus is safe at 400 kHz (owner measured 2026-12-19: ID EEPROM VCC 3.3 V, 2.7 kOhm pull-ups;
part ST M24C01-W, "ST 24C01W6", DS9398 Rev 8, 400 kHz at 2.5-5.5 V; `docs/datasheets/M24C01-W.pdf`):

| Check | Numbers |
|---|---|
| Levels | M24C01-W at VCC >= 2.5 V: VIH 0.7 VCC = 2.31 V, VIL 0.99 V. High = 3.3 V pull-up rail (0.99 V margin); FX2 low VOL <= 0.4 V at 4 mA (0.59 V margin). FX2 inputs VIH 2 V, VIL 0.8 V |
| Sink current | 3.3 V / 2.7 kOhm = 1.2 mA per line (FX2 IOL 4 mA, I2C 3 mA); minimum pull-up at 3.3 V 0.97 kOhm |
| Rise time | fast mode tR <= 300 ns, tR = 0.8473 R C = 2.29 ns/pF: **300 ns at 131 pF** (ST: R C < 400 ns, C < 148 pF). Estimated bus ~50-70 pF (guess: pin capacitances + traces) -> tR ~115-160 ns |
| Timing | M24C01-W tHIGH >= 600 ns, tLOW >= 1300 ns, tSU:DAT >= 100 ns, glitch filter 100 ns; the FX2's "400 kHz" runs at ~300 kHz (CY7C68013A data sheet note 1) |
| Other devices | SAA7113 up to 400 kbit/s; ADV717x SCLOCK 0..400 kHz (high >= 0.6 µs, low >= 1.3 µs); FPGA slave 4-sample filter in the IFCLK domain, no clock stretching, proven at 400 kHz on the 500/700; 24LC64 boot EEPROM 400 kHz capable |
| Write safety | independent of speed: no write to 0xA0-0xAF exists, and the one EEPROM read sends exactly one address byte (the M24C01-W starts a write cycle only on a STOP after a data byte's ACK). WC pin 7 unmeasured; it no longer decides anything |

The Deluxe at 400 kHz is **not yet run on hardware** (at 100 kHz the dv tunnel's config ROM reads took 2.7 s
against 1.3 s on the 500 at 400 kHz; the tunnel is I2C bound). If anything fails there: the fallback setting,
repeat to separate speed from other causes, scope the SCL / SDA rise time; a changed EEPROM byte stops
everything (`deluxe-ee-guard.sh`, in the git history, dumps and compares all 128 bytes around every Deluxe script step).

### Deluxe ID-EEPROM read

Deluxe full build only: `I2C_READ` of 0xA0 (or 0xA1) with **exactly one** sub-address byte
(`pol_i2c_ee_read_ok`, asked in `i2c_read` and again in `i2c_addr`). With the 24C01's 1-byte addressing one
byte only sets the address pointer; no data byte is ever sent, so no write cycle can start. `I2C_WRITE` never
takes it; 0xA2-0xAF stay refused; the 500/510/700/710 build has no such code. The host mirrors it
(`marvin_hw_fx2fw_ee_read_ok`: board 1 from a PROBE, exactly `51 tag a0 nr sub`, nr 1..16). Used for the GUID
([Deluxe ID EEPROM and GUID](#deluxe-id-eeprom-and-guid)) and the Deluxe `ee-dump` ([fpga-tool.md](fpga-tool.md)).

## FPGA loader

Full images, alt 0 only. Data either over EP1 (FPGA_DATA, 62 bytes per round trip, also at full speed) or, with
flag b0 at high speed, over **EP2 OUT** (512-byte packets, CPU-drained, the vendor's path).

```
FPGA_BEGIN len flags pulse=50   -> stamp cleared, nCONFIG low >= 40 us (and IFCLK switched if SET_IFCLK),
                                   high, wait nSTATUS high (<= ~10-12 ms), wait 60 us
   flags 0x07: EP2 + SET_IFCLK 48 MHz (PRST# must be held); 0x03: EP2 + 30 MHz
bulk OUT 0x02: the .rbf (any packet sizes; total = len; excess dropped and flagged "overrun")
FPGA_STATUS until remaining == 0
FPGA_END clocks                 -> extra DCLKs, then CONF_DONE; OK iff CONF_DONE high
```

- **500/700, bit-bang, no bit ops:** PD5 = DATA0, PD4 = DCLK, LSB first. Every edge is a whole-byte
  `mov _IOD, rN` of one of four values built from `sh_iod` (PD6 forced 1); two copies of the 8-bit sequence
  (after a 0 bit / after a 1 bit) so no path pays an extra jump: 8 cycles a bit, ~73 a byte, **~163 KB/s**
  (vendor ~115 KB/s). DATA0 is set 2 cycles (167 ns) before the DCLK rise and changes >= 4 cycles after it
  (Cyclone tDSU 10 ns, tDH 0 ns).
- **Deluxe, UART1 mode 0** at CLKOUT/4 (12 MHz shift clock, SCON1 0x20), ~1 MB/s, TI wait bounded.
- nCONFIG is held low >= 40 µs (Cyclone tCFG minimum; the Deluxe vendor's pulse lasts only until nSTATUS falls,
  a few µs, and worked anyway).
- PA1 is never touched during a load. **PA3 may be high during a load** (the vendor loads with PA3 low):
  harmless, PA3 is an input of our designs, and while the FPGA configures its user I/O are tri-stated with weak
  pull-ups.
- `clocks`: the Cyclone needs extra DCLK edges after CONF_DONE only with some init settings; 16-300 is harmless (the measured loads used 300).
- Measured: the 78,422-byte `.rbf` loads in ~1.0-1.4 s for the whole command over EP1 (EP1 round trips
  dominate), 0.57 s over EP2 on the Deluxe.

## FPGA stamp

Protocol 1.4, 500/510/700/710 full build. A host-owned 16-byte stamp of the image the FPGA runs, so a later
session can keep the image instead of loading it again (owner 2026-12-20).

- The host writes the first 16 bytes of the image's manifest SHA-256 after every verified load
  (`marvin_hw_fx2fw_fpga_stamp`).
- The firmware clears it whenever the FPGA may be reconfigured or unpowered: FPGA_BEGIN (before nCONFIG goes
  low), POWER UP / DOWN, and its own start (RAM contents never count).
- Set is accepted only while no load runs and CONF_DONE is high (else `STATE`, nothing changed); the reply's
  valid byte is 1 only with a stamp set, CONF_DONE high and no load active.
- A fresh bring-up keeps the image when the stamp matches the mode's image, registers 00-03 answer with its
  design, IFCLK is the image's and (dv / dvout) our GUID is held; it then soft-resets the image (register
  09 = A5, proven by its uptime counter) and pulses PRST# as a load does (`marvin_hw_bringup_ensure` /
  `marvin_hw_bringup_keep_stamped`). On the Deluxe (`NOT_BUILT`) the image is always loaded.
- **Not yet run on hardware** (2026-12-20; the simulator checks set, read, bad length, clear by FPGA_BEGIN).

## FPGA and analog power: PA1

**Measured 2026-12-18 on the 700 (A/B in one plug cycle) and confirmed on the 500:** FX2 **PA1 is the power
enable of the FPGA and the analog section, active low** (PA1 = 0 -> powered). The front LED only shows that
rail; it is not separately controllable. 510: the same (our firmware and images run on it). 710: untested, but the 510's PCB with video out populated. With PA1 = 1 (the
vendor's boot state) nSTATUS stays low and every load times out. A PWM on PA1 (firmware 0.3's LED engine)
browned out the FPGA: **never PWM PA1**. The Deluxe has no PA1 output (its rails are on from plug-in, its LED
hangs on a power rail): no POWER op there.

Rules: PA1 and OEA.1 change only in `ports_pwr`, called only from `power.c`; every other IOA / OEA write keeps
them; no ISR writes any port. **The takeover never moves PA1**: `power_init` reads the state from OEA and the
inherited latch. UP / DOWN answer `STATE` outside alt 0 or during a load; UP when on / DOWN when off: OK,
nothing changed.

### Power up

POWER_UP = the vendor `0c 01` (ee700.bin 0x11B3; measured 253 ms: IOD 03, IOA 74, OEA 8a, OED 7f, IFCONFIG a3).
Ours, latch before driver:

1. IOD latch: PD0-PD6 low (PRST#, SAA CE, encoder and codec resets held, DCLK / DATA0 low, **nCONFIG low**: the
   FPGA stays unconfigured while its rails come up), PD7 as it was
2. PA3 latch high, then OEA.3 on (FPGA I2C block held)
3. OED = 0x7F (PD0-PD6 driven)
4. **PA1 = 0** (latch, then OEA.1)
5. `delay_ms(250)` (the vendor's `EZUSB_Delay(250)`); the EP1 reply comes after it, the host waits
   `power_settle_ms` = 250 ms more
6. PD0 / PD1 released (SAA7113 CE, ADV717x reset), as the vendor

Different on purpose: IFCONFIG is not written (FPGA_BEGIN sets the image's IFCLK, PRST# held); PA3 stays high
([PA3 policy](#pa3-policy)); OEA.7 and OEB are not touched. nCONFIG stays low until FPGA_BEGIN, as the vendor
keeps it low until its op 05.

### Power down

POWER_DOWN = the vendor `0c 00` (0x13EB), outputs safe first: (1) PD0-PD6 latched low (PRST# held, nCONFIG low),
(2) PA3 latch high, (3) IFCONFIG = 0xDF (IFCLK not driven out: no clock into a dead FPGA / FW3226), (4) OED = 0,
OEA PA3 / PA7 off, (5) **PA1 = 1**; loader idle, stamp cleared. Measured on the 500: after DOWN the PA2-PA6
pull-ups collapse within 0.5 s and the SAA7113 NACKs, coming back with its reset values after UP.

### Power cycle

DOWN, the rail off for `off_ms` (default `MARVIN_HW_FX2FW_POWER_OFF_MS` = 500 ms, a guess: long enough for the
rails to discharge), UP: a hardware reset of the FPGA and the analog section without a replug (a stuck FPGA
after `FPGA_FAIL`, a wedged codec, the FW3226's write-once PCI config 70/74). The FPGA is unconfigured
afterwards. Host only (`marvin_hw_fx2fw_power_cycle`; CLI `fw-power up|down|status|cycle [--off-ms N]`).
**`marvin_hw_fx2fw_load_image` powers up first** when the unit has the op and the power is not on (a cold unit).
Measured on the 700: down 0.03 s, up 0.58 s wall, cycle 1.08 s; the next load OK. Not available on the Deluxe
(a replug is the only reset there).

### PA7 and FLAGD

After UP OEA is 0x0A (ours) vs 0x8A (vendor): no pin difference. The vendor's TD_Init sets PORTACFG = 0x80,
i.e. PA7 = FLAGD; our firmware inherits it. With an alternate-function output selected "the IOx/OEx output
buffer is disconnected from the I/O pin" (TRM 13.4, Fig. 13-3b), so OEA.7 is then a dead bit (the vendor's own
`0c 00` clears it too). The net goes to FPGA pad 124 only, an input in our images
([../board-schematic.md](../board-schematic.md)); the FW3226 INTA# goes to pad 126.

The one user of PA7 as a port is the [audio path](#audio-path), in alt 3 on the 500/510/700/710: AUDIO ON latches
PA7 low, sets OEA.7 and clears PORTACFG.7; `audio_stop` (AUDIO OFF, every alt change, bus reset,
SET_CONFIGURATION, start-up) puts PORTACFG.7 and OEA.7 back. PA7 changes only as a whole IOA byte from the
shadow (PA1 and PA3 share the port). Register 06 b3 of an image (FLAGD) reads PA7 while AUDIO is on. Seen on a
510 (hardware, 2026-12-22): PA7 as an output reaches pad 124.

## Audio path

500/510/700/710 full image, firmware 0.9 (`src/audio.c`). The acap / araw images send their audio beside the
video in finished 64-byte packets ([fpga-acap.md](fpga-acap.md#audio-packets)). The CPU copies them off the
slave FIFO's data bus into a ring in program RAM and from there to EP1 IN, and never looks inside (it only
checks that byte 0 is 0x71). Reading a port register returns the pins whatever drives them (TRM 13.4), so port B
(IOB) reads what the FPGA puts on FD; nothing enters a FIFO, because SLWR stays low. No endpoint RAM, no
descriptor change. The Deluxe has no RAM for the ring and uses the images' direct route instead
([stream-format.md](stream-format.md#audio-routes)).

**Handshake**, on two existing wires (SLRD = pad 127 = RDY0, read as `GPIFREADYSTAT` 0xE6F4 b0; PA7 = pad
124):

| Step | Signal | Meaning |
|---|---|---|
| 1 | SLRD high | the FPGA has a whole packet |
| 2 | PA7 high | the CPU has room in the ring and wants it |
| 3 | SLRD low | the FPGA is between two video packets: the bus is the CPU's, byte 0 is on FD |
| 4 | PA7 low | start: byte n is there from 16 n clocks after this edge on, for 16 clocks |

- **Timing:** IFCLK and the CPU clock are the same 48 MHz. From the PA7 edge the CPU reads with an unrolled
  loop of 4 instruction cycles (16 clocks) per byte (`mov a,_IOB` / `movx @r1,a`), 21 us per packet. Three
  NOPs before the first read put the reads ~9 clocks after a byte's start and ~6 before its end. Measured by
  delaying the FPGA's data clock by clock (hardware, 510, 2026-12-22, probe image): with three NOPs the reads are
  right for a delay of 0-9 clocks and wrong from 10; with one NOP, right for 0-1 and wrong from 2.
- **Interrupts are off** (EA = 0) from before PA7 goes high, so over the last SLRD poll, until the last byte.
  The FPGA waits 10 us for PA7 low after pulling SLRD low; then it takes the bus back and keeps the packet for
  the next request, and PA7 must have been low before a request counts again. The CPU polls SLRD 60 times
  (~40 us) and gives up.
- `CKCON` MOVX stretch is set to 0 at start-up (the CPU reset leaves 1 wait state; the vendor sets 0 too). The
  two autopointers are used only here.

**Ring and EP1:** `audio_poll` runs in the main loop and in every I2C wait loop (a long I2C read takes
milliseconds); each call takes at most one packet FPGA -> ring and sends at most one ring -> EP1 IN. The ring
holds 116 packets (0x2300-0x3FFF) = 1,740 samples = 36.25 ms at 48 kHz; the FPGA's audio FIFO adds 8 packets
(2.5 ms). A reply goes first: while one waits, no audio packet is armed, so it waits at most for the one already
in EP1 IN.

**Host order.** Start: SET_INTERFACE 3, AUDIO ON, the image's registers, PA3 low, reads queued on EP 0x81, 0x82
and 0x86, then streams on (register 04 b0). Stop: **AUDIO OFF first**, then streams off, then alt 0: with the
stream switched off while the CPU reads, the last packet ends in garbage (hardware, probe image: 6 of 45 stops;
AUDIO OFF first: 0 of 45).

**Measured** (hardware, 510, 2026-12-22, a probe image with test records and counting audio samples): 3,200
packets/s with 0 wrong bytes next to video at 29 MB/s and at the maximum of 43.7 MB/s (45.0 MB/s without
audio); SLRD toggling does not disturb the IN FIFOs (0 CRC errors). Host stalls of 5 / 20 / 30 / 34 ms with one
read queued per endpoint: no sample lost, ring high-water 15 / 63 / 95 / 108 packets; 40 ms: 339 samples lost
over 7 stalls; 60 ms: 7,067; every gap equal to the jump of the sample index. ~590 I2C commands/s during
streaming: no audio gap, no command error.

## PA3 policy

PA3 (FPGA I2C-block reset, **high = held**) is driven high (full images; `usb.c pa3_hold`: latch from the
shadow, then OEA.3 on):

- **on a USB bus reset and on every SET_CONFIGURATION**, i.e. whenever a host session starts or the host went
  away. Reason: our FPGA images clear their outputs (aplay PIXOE and AC-link, the dv layer) while PA3 is high,
  so a crashed or re-opened host never leaves an image driving.
- **by the host on every open of our firmware** (`marvin_hw_fx2fw_open`: drain, PROBE, AUDIO OFF where the firmware has
  it, LINE fpga-blk high, before anything else; also the takeover's last step), because **macOS never passes an unchanged
  SET_CONFIGURATION to the device** (IOKit answers it itself; measured 2026-12-18 with libusb 1.0.30).

Never on SET_INTERFACE (alts never move pins) and **not at the takeover itself** (`usb_start`: the running image
may be mid-operation). While the power is off only the latch is set (nothing driven into unpowered chips). The
host lowers PA3 with `LINE fpga-blk low` before streaming. Side effect: a register bit that must survive between
tool processes (aplay register 20 b4) is cleared by the next open; such sequences run in one process
(`fw-script`). The minimal images do not do this (they write no port).

### Audio path: what was rejected

- **Compressing the audio on the FX2** (measured on our captures: first difference, 16-value blocks,
  lossless): 1.16-1.87x with 4-bit steps and 1.15-2.12x with exact bit widths, the low end on a DVD at -12 dBFS
  and nothing (0.98x) in its worst 40 ms windows, so no buffer time could be promised. It would cost the 8051
  (no barrel shifter) ~44 % (4-bit steps) to ~90 % of the CPU (calculated, not run) on top of the ~23 % for
  copying, slow every EP1 command and end the "CPU only copies" design. The ring's ~36 ms is already ~40 times
  what video survives; lossy coding is out for an archive tool.
- **Other wires for the handshake or the data:** FLAGA-C are FX2 outputs only, nCONFIG low erases the FPGA,
  DATA0 and DCLK are FPGA inputs for loading, CONF_DONE and nSTATUS are configuration status; a 9-bit bus does
  not exist (8 or 16, and port D is wired to other chips); I2C manages ~33 KB/s of the 192 needed.
- **Through EP8** (the fallback had the bus read failed, not built in firmware): the FPGA writes the packets
  into an EP8 buffer the host never sees and the CPU copies and discards them; EP8's 2 x 512 B would take one
  buffer each from EP2 and EP6 (3 x 512 B, TRM Figure 1-17 layout 10).

## Register values per alt

From the vendor's alt handlers (re-read from the `ee700.bin` disassembly: 0x0003, 0x0A70, 0x0D4B, 0x0E67,
FIFORESET 0x0BD2), applied in the vendor's order; bit meanings TRM §15.5-15.6. Our `usb.c` `apply_alt`:

| | alt 0 | alt 1 (refused by default) | alt 2 | alt 3 |
|---|---|---|---|---|
| first | all EPxFIFOCFG = 0 | same | same | same |
| FIFOPINPOLAR | **3F** | 3F, then 3D | 3F | 3F |
| IFCONFIG | not written | not written | not written | not written |
| EP2 / 4 / 6 / 8 CFG | A2 / 00 / 00 / 00 | A2 / E0 / A2 / E0 | A0 / 00 / A0 / 00 | E0 / 00 / E0 / 00 |
| PINFLAGSAB / CD | untouched | D8 / FA | 00 / 80 | 00 / 00 |
| FIFORESET | NAKALL, 2, 4, 6, 8, 0 | same | same | same |
| OUTPKTEND skips (arm OUT) | **2 x 0x82** (ours: the loader's buffers; vendor none) | 2 x 0x82, 2 x 0x86 | 4 x 0x82, 4 x 0x86 | — |
| EPxFIFOCFG after | 0 (CPU mode) | 30 / 48 / 30 / 48 | 30 / – / 30 / – | **4C / – / 4C / –** (vendor 48) |
| AUTOINLEN | – | EP4, EP8 = 0x0200 | – | EP2, EP6 = 0x0200 |
| port pins | none | none | none | none |

- **FIFOPINPOLAR 0x3F in every alt, alt 0 too** (so also at start-up / takeover): its reset value 0 makes SLOE
  active-low, and an FPGA image holding SLOE low would make the FX2 drive FD against it. Written with the FIFOs
  in manual mode, before FIFORESET. Alt 1 then sets 0x3D (EF active-low, the rest active-high).
- **Alt 3 ZEROLENIN (firmware 0.6):** EP2FIFOCFG = EP6FIFOCFG = 0x4C (INFM1 | AUTOIN | ZEROLENIN). TRM §15.6.4
  bit 2 and §9.2.5: with ZEROLENIN = 1, pulsing PKTEND on an empty buffer commits a zero-length packet. The dv
  image ends the host's read with a ZLP after idle that way; without it a DV read larger than 512 B loses data
  at idle. Nothing else changes (AUTOIN packetising unchanged; OUT endpoints ignore it). PKTEND must still not be
  asserted without a free buffer, even for a ZLP (an FPGA matter). PROBE feature b7 advertises it (full only);
  the host reads DV in 4 KiB transfers only with the bit, else 512 B (`marvin_hw_fx2fw_has_zerolenin`,
  `marvin_hw_mode_usbq_fw`). Not yet confirmed on hardware.
- **Alts never move pins.** The vendor's handlers set PA3, PD2 and PD3 per alt; ours do not. The host does it
  with LINE after SET_INTERFACE 2 / 3: codec reset released, FPGA block released (PA3 low), PRST# as the image
  wants (released for 1394). Exception: the Deluxe's PD5 / PD6 mode lines ([Deluxe build](#deluxe-build)).
- FIFOCFG decode: 0x30 = OEP1 | AUTOOUT, 0x48 = INFM1 | AUTOIN, WORDWIDE = 0 (8-bit FD on port B).

Every alt change, bus reset and SET_CONFIGURATION first ends the audio path (`audio_stop`).

Global at start-up: CKCON MOVX stretch 0 (full 500/700), CPUCS = (CPUCS & 0xE7) | 0x10 (**48 MHz** CPU clock: CLKSPD bits 4:3 = 10, TRM §15.4; the
same value as the vendor), REVCTL = 0x03 (DYN_OUT, ENH_PKT), AUTOPTRSETUP = 0x07, EP1OUTCFG = EP1INCFG = 0xA0,
USBIE = SUDAV | SUSP | URES | HSGRANT, INTSETUP = 0.

## Start-up and takeover

500/510/700/710 (`main.c`, takeover without re-enumeration):

1. EA = 0; CPUCS 48 MHz; REVCTL; AUTOPTRSETUP. **IOA / IOB / IOD / OEA / OED / I2CTL / PORTACFG / IFCONFIG
   are not written** (ports keep their values across the CPU reset, TRM §7.4; PD6 = nCONFIG must not glitch, so
   a loaded FPGA keeps running). Latch shadows read once (full), all bits unknown. Then I2CTL = 400 kHz.
2. EP1 set-up; EP1 OUT re-armed, discarding any packet the vendor left.
3. INTSETUP = 0. Configuration := 1, alt := 0, or the info block's values if its flag is set. That alt is
   applied (endpoint / FIFO registers + FIFORESET); **data toggles are not touched**.
4. Pending USB interrupts: a SETUP that arrived while the 8051 was held (SUDAV) is **kept** and answered
   (unless it is the core's own 0xA0 request: dropped). EXIF.USBINT is cleared **before** USBIRQ is read, and
   USBIRQ is written back with only the bits read, so a request landing meanwhile re-raises INT2. EPIRQ cleared.
   Then USBIE, EUSB, EA.
5. Power state read (`power_init`; PA1 never written); FPGA stamp cleared; PA3 **not** raised here.
6. Main loop: USB events (the ISR only sets flags), EP1, the audio path, the FPGA EP2 drain.

Deluxe: the [cold init](#deluxe-build), then the same, plus the re-enumeration and the VBUS gate.

## Load procedure

The core's takeover (`marvin_hw_fx2fw_takeover`, called by `marvin_hw_bringup_open`; CLI `fw-load`):

1. Nothing else talks to the device during the load (no streams, no outstanding transfers).
2. PROBE `f8`: ours already running (this build's image id in INFO -> kept, nothing loaded); another build of
   ours -> reload; the vendor (`f8 65`); nothing (Deluxe: the blank FX2, `no_vendor_ok`).
3. The GUID into the info block: with the vendor firmware its op `80 03 08` (500/700); on a reload the running
   firmware's INFO block (refused if that holds none: a reload must not lose it); the Deluxe reads its ID EEPROM
   after the load instead. **No GUID -> no load / no open** (`require_guid`; owner 2026-12-19: a fallback GUID
   would be the same on every unit, and two units on one FireWire bus would clash). An all-zero GUID is never
   stashed.
4. Patch PID / HS bmAttributes / bMaxPower from the device's live descriptors; fill the info block and the image
   id; **compare 0x0060-0x01AF with what GET_DESCRIPTOR returns** (device, qualifier, both configurations,
   strings): any difference -> no load (500/700).
5. RAM load (`marvin_hw_fx2ram_load`): 0xA0 write CPUCS (0xE600) = 1, **then** the image in 512-byte blocks from
   0x0000, read back, CPUCS = 0. A failed write or read-back leaves the 8051 held: replug.
6. 500/700: at once SET_CONFIGURATION(1), SET_INTERFACE(0, wanted alt) (both reset toggles on both sides).
   Deluxe: it re-enumerates (~1.5-2 s); the host follows it by its port path (`marvin_hw_fx2ram_wait_back_dev`).
   A borrowed file descriptor (Android) cannot follow that (`MARVIN_HW_ERR_FD_REENUMERATE`).
7. Drain EP1 IN, PROBE with a fresh tag (retried); accept only `f8 <tag> 00 'MCFW'`. No answer -> replug
   brings the vendor firmware back.
8. Every later open: `marvin_hw_fx2fw_open` (drain, PROBE, AUDIO OFF, PA3 high); I2C speed set and read back; the GUID.
   From cold, POWER_UP before the first FPGA load. FPGA images: alt 0, FPGA_BEGIN with `SET_IFCLK` (30 MHz for
   images that use PCI; 48 MHz only with PRST# held); before streaming, the LINE ops for PD3 / PA3 / PRST#.

## Deluxe build

`BOARD=deluxe`. Facts from the Deluxe vendor image (`fx2-marvin.bin`, Cypress EZ-USB frameworks build,
static analysis 2026-12-18) and our hardware run:

- **Cold init like the vendor's TD_Init**, port latches as whole bytes from constants: IOA 0x08, IOD 0x00 and
  OED 0xFF **before** the IFCONFIG write (so PRST# is held across it), IOD 0x6B after (the vendor's first-poll
  values: PD6 = PD5 = 1, PD4 = 0, PD3 = 1, PD2 = 0, PD0 = PD1 = 1); IFCONFIG 0xA3 (the vendor's, never changed
  there), PORTACFG 0x80, PORTCCFG 0, PORTECFG 0x18 (PE4 = RXD1OUT, PE3 = RXD0OUT unused), OEA 0x88, OEB 0, OEC 0,
  OED 0xFF, IOE 0 / OEE 0x20 = **nCONFIG (PE5) held low until the host loads the FPGA**, SCON1 0x20. nCONFIG is
  driven low before the IFCONFIG write. The shadows start from these constants (no pin read). Measured on the
  unit: IOA 7f (read), OEA 88, IOD 6b, OED ff, IOE 1f / OEE 20, IOC ff: nothing driven that the vendor does
  not drive. The cold init clears a loaded FPGA (as the vendor's boot does).
- **Re-enumeration:** USBCS DISCON | RENUM, 1.5 s, then connect; no retry loop (the vendor retries when no SETUP
  arrives; not needed).
- **VBUS gate:** every main-loop pass PC6 low -> DISCON, high -> connected (`DELUXE_PWR_SENSE`). PC6 (pin 63) is
  the USB 5 V rail through a resistor divider (owner measured 2026-12-18): the standard VBUS sense of a
  self-powered device (USB 2.0 7.1.5.1: no D+ pull-up without VBUS). Reported in PROBE usb flags b2 / b3.
- **Mode lines PD5 / PD6** per alt as the vendor (`DELUXE_ALT_LINES`, through the IOD shadow): alt 0 PD6 = PD5 =
  1; alt 1 PD6 = 0; alt 2 / 3 PD5 = 0; PD4 always 0. Roles unknown (not the LED, not the FPGA config pins);
  forcing the other patterns while aplay played changed nothing on audio or composite. Do not drive them from an
  FPGA image.
- **No POWER op, no FPGA_STAMP** (`NOT_BUILT`); PA1 is an input. A stuck FPGA is cleared by the next load's
  nCONFIG pulse; a wedged analog chip or the FW323's write-once PCI config needs a replug.
- The WAKEUP pin (79) goes somewhere unknown; the firmware never enables a WAKEUP-pin wake-up.
- No AUDIO (`NOT_BUILT`): no RAM for the ring; the analog images send audio on EP6.
- Fits 8 KB with 6 B to spare ([image sizes](#image-sizes)).

### Deluxe board map

Pin numbers: 100-pin TQFP column of the FX2LP data sheet (38-08032 Table 11), the CY7C68013-100AC assumed
pin-compatible.

| Function | 500/510/700/710 (QFN56) | Deluxe | Deluxe pin | Dir | Active |
|---|---|---|---|---|---|
| FPGA nCONFIG | PD6 | **PE5** | 91 | out (OEE.5) | low |
| FPGA DCLK | PD4 (bit-bang) | **TXD1** (UART1 mode-0 clock) | 42 | out | rising edge |
| FPGA DATA0 | PD5 (bit-bang) | **PE4 = RXD1OUT** | 90 | out | – |
| FPGA nSTATUS | PD7 in | **PE7** in (measured) | 93 | in | low |
| FPGA CONF_DONE | PA0 in | **PE6** in (measured) | 92 | in | high |
| FW32x PRST# | PD2 | PD2 | 82 | out | low |
| SAA7113 CE | PD0 | PD0 | 80 | out | low = held |
| ADV717x reset (0x54) | PD1 | PD1 | 81 | out | low |
| codec reset | PD3 | PD3 | 83 | out | low |
| FPGA I2C-block reset | PA3 | PA3 | 70 | out | high = held |
| mode line | (DATA0) | PD5 | 96 | out | ? |
| mode line | (nCONFIG) | PD6 | 97 | out | ? |
| PD4 | (DCLK) | PD4 | 95 | out | always 0 |
| PD7 | (nSTATUS) | PD7 | 98 | out, latch 0 | – |
| power enable | PA1 | none (PA1 input) | 68 | in | – |
| VBUS sense | – | **PC6** | 63 | in | high = VBUS |
| FLAGD | PA7 | PA7 | 74 | alt fn | – |
| ID / boot EEPROM | 24LC64 at 7-bit 0x51, 2-byte address, C2 firmware | M24C01-W at 7-bit 0x50, 1-byte address | – | I2C | – |

PE6 / PE7 roles measured 2026-12-18: FPGA_BEGIN with no data read IOE bf (PE7 = 1, nSTATUS back high; PE6 = 0,
CONF_DONE low). Other port C / E pins are unused inputs. The Deluxe's FW323 is a 3-port PHY.

### Deluxe ID EEPROM and GUID

The C0 ID EEPROM at 7-bit 0x50 (ST M24C01-W, 128 bytes, mirrored at 0x80; read-only dump 2026-12-18): C2
header `c2 2304 0206` + a small boot stub at 0x00-0x5B, zeros to 0x6F, then:

| EEPROM | Example (owner's unit) | Meaning |
|---|---|---|
| 0x70-0x73 | `0c 22 17 25` | 203560741 = the box label's first 9 digits |
| 0x74-0x77 | `02 88 db fe` | GUID low word, big-endian = the label's last 8 digits |
| 0x78-0x7B | `00 30 8d 12` | GUID high word (Pinnacle OUI 00308d + 12, as on the 500/700) |
| 0x7C-0x7F | `02 88 db fe` | the low word again |

So that unit's GUID is `00308d12:0288dbfe`. The core reads it through our firmware's [one EEPROM
read](#deluxe-id-eeprom-read) after the I2C speed is set (`marvin_hw_read_guid`, `marvin_hw_deluxe_guid_parse`):
check 0x74-0x77 == 0x7C-0x7F and no word 0 / ffffffff; on failure the open is refused (no fallback). The 10th
label digit is not stored and is no known check digit. The Deluxe vendor image also reads PID bytes 3-4 of this
EEPROM into its RAM descriptor at boot.

The Deluxe vendor image differs from `ee700.bin` in the descriptor block in exactly three bytes: 0x006A (PID
low, 06), 0x0083 (C0: self-powered), 0x0084 (00 mA); endpoints and alts are identical to the 700's. The old
"GUID" read with 0xA0 from RAM 0x0078-0x007F was descriptor bytes (`ff 40 01 00 09 02 a4 00`, measured as
`ffff0101 0909a4a4` because a 1-byte 0xA0 read at an odd address returns the byte below): the same constant on
every Deluxe, no longer used.

## Vendor firmware facts

What our code and firmware still rely on about the 500/700 vendor EEPROM firmware (disassembly of
`ee700.bin`, 2026-12-17/18; addresses are 8051 code addresses). The app never runs the vendor firmware for
anything but the GUID read before the takeover and `ee-dump`.

### Boot EEPROM dumps

- Format: Cypress **C2 boot image**: header `c2 04 23 12 02 00 00 41` (VID 2304, PID 0212 / 0213, DID 0000,
  config **0x41**: bit 0 = 400 kHz boot I2C, bit 6 = DISCON, the part powers up with the D+ pull-up
  disconnected, so the device is electrically absent for the first ~0.6 s), then records `[len16 (bit 15 = last) |
  addr16 | data]`: code 0x0000-0x15CC (5581 bytes), and a final 1-byte record writing 0x00 to CPUCS (0xE600),
  which starts the 8051. Parsed by `marvin_hw_fx2ram_parse_c2`.
- The rest of the 8 KB is 0xFF except the GUID block: **0x1FE8 the unit's 1394 GUID** (8 bytes, as `80 03 08`
  returns it), 0x1FF0 / 0x1FF8 two more words.
- **700 vs 500 differ in exactly two code bytes**: 0x006A (PID low, 12 / 13) and 0x0084 (bMaxPower c8 200 mA /
  96 150 mA); no model branch in code. **510 (0223): `ee510.bin` (2026-12-19) holds the 500's code**; it
  differs from ee500 only in the PID byte (0x03), the GUID (0x1FE8-0x1FEB) and 0x1FF8-0x1FFD. 710 (0224):
  no dump yet (`marvin_hw_fx2ram_eeprom_name` names `ee710.bin`; make it with `ee-dump`).
- `docs/datasheets/fx2-eeprom/ee700.bin` / `ee500.bin` (git-ignored, read-only) are what the fx2fw build, the
  embed check and several tests need. Recreate them read-only with `MarvinFpgaTool ee-dump FILE` on a freshly
  replugged unit ([fpga-tool.md](fpga-tool.md)).

### Vendor boot state

What our takeover inherits (vendor init 0x0B2E): CPUCS 48 MHz (CLKSPD 10b), **IFCONFIG 0xDF** (internal 48 MHz,
IFCLK output disabled, inverted, async; replaced by **0xA3** = internal 30 MHz out, sync slave FIFO, in `0c
01`), REVCTL 0x03, **PORTACFG 0x80 (PA7 = FLAGD)**, OEA 0x02, OEB 0, **OED 0 (port D undriven: nCONFIG floats)**,
**PA1 = 1 (power off)**, PA3 latch 1, EP1 bulk, interrupt-driven I2C (EI2C), INTSETUP |= 0x09 (autovectoring:
why we write INTSETUP = 0), I2CTL never written (the boot loader's 400 kHz stays). It re-enumerates under 8051
control (RENUM = 1, never cleared; a DISCON pulse ~0.45 s; if no SETUP comes within ~0.75 s it disconnects and
retries).

The USBRESET / HISPEED ISRs patch the descriptor type bytes 0x007D / 0x0121 (02 / 07): a dump of a running
unit differs from the EEPROM exactly there (`marvin_hw_fx2ram_vendor_volatile`; measured: 0x0121 = 07 at high
speed, nothing else of 0x0000-0x15CC changes at run time).

### Vendor descriptors

Device @0x0060 (USB 2.00, class FF, EP0 64, VID 2304, no serial, 1 config), qualifier @0x0072, HS config @0x007C
(total 0xA4, 1 interface, bus-powered; alt 0 = 01 OUT, 81 IN, 02 OUT; alt 1 = + 84, 06, 88; alt 2 = 01, 81, 02,
06; alt 3 = 01, 81, **82 IN, 86 IN**; all bulk 512), FS config @0x0120 (total 0x20, alt 0 only, EP 01 / 81 at 64
bytes), strings @0x0140 (0x0409, "Pinnacle Systems, Inc.", "Pinnacle High Speed USB Device"). Our block is
generated from these bytes.

### Vendor EP1 ops

Polled config channel; every reply starts with the opcode; **unknown opcodes, and ops 01-03 while its I2C engine
is busy, get no reply** (EP1 IN NAKs; retry).

| op | request | reply | Our use |
|---|---|---|---|
| f8 | version | `f8 65` (Deluxe `f8 6f`) | tells it from ours |
| 80 | `80 idx 08`: boot-EEPROM read (7-bit 0x51): idx 3 = 0x1FE8 (GUID), idx 2 = word `buf[2]:buf[3]`, count buf[4] | 20 bytes `80 idx st 00 <data>` (data at offset 4, at most 16 bytes) | GUID before the takeover; `ee-dump` (idx 2, 16 bytes per read) |
| 0c | `0c 01` power up / `0c 00` power down | `0c 01` | replayed by our POWER op ([power up](#power-up)) |
| 81 | **boot-EEPROM write** | | **never sent** |
| 01 | I2C write `01 a8 n sub data..`; **a8 = 0x10: a pseudo-device writing the whole port-D latch** (n >= 2) | | refused by the guard |
| 02 | I2C read `02 a8 nr nw sub[nw]` (write nw, repeated START, read nr) | | guard limits |
| 03 / 04 / 05 / 06 / 07 / 08 / 09 / e0 | resets assert / release, FPGA config start / done, HS probe, FIFORESET, reg-8 poll data, echo | | not used |

Op 80's EEPROM read sends START, 0xA2 and the two address bytes and then a repeated START + 0xA3: never a data
byte, so it cannot start a write cycle (a busy or absent EEPROM gives st = 0 and may leave the bus without a STOP).

### Vendor 500/700 port pins

| Pin | Vendor boot | after `0c 01` | Role |
|---|---|---|---|
| PA0 | in | in | CONF_DONE |
| PA1 | out, **1** | out, **0** | FPGA / analog power enable, active low |
| PA3 | 1 | 1, then 0 after the delay | FPGA I2C-block reset, high = held |
| PD0 | 0 (hi-Z) | 0, then 1 | SAA7113 CE |
| PD1 | 0 (hi-Z) | 0, then 1 | ADV717x reset |
| PD2 | 0 | 0 | FW3226 PCI PRST# (measured: FX2 QFN56 pin 47 to U3 pin 7 `PCI_PRSTN`, a direct net, not through the FPGA) |
| PD3 | 0 (hi-Z) | 0 | codec reset |
| PD4 / PD5 | hi-Z | 0 | DCLK / DATA0 |
| PD6 | hi-Z | 0 (held until op 05) | nCONFIG (QFN56 pin 51) |
| PD7 | in | in | nSTATUS |

**OED = 0 at boot, so none of these is driven until `0c 01`**: a cold unit has no FPGA power and no driven
config pins. The vendor's alt handlers re-clear PD2 on every alt change except alt 1 (the only `SETB PD2`).

### RAM load over 0xA0

The EZ-USB core answers vendor request **0xA0 itself**, whatever the running firmware does and whatever RENUM is
(TRM Table 2-2, §2.3.11, §3.8; AN50963): no SUDAV, the firmware cannot block it. The host holds the 8051 with
0xA0 writing `01` to CPUCS (0xE600, the only register 0xA0 may write; CPUCS.0 is read-only to the firmware), writes
0x0000-0x3FFF (and / or 0xE000-0xE1FF), and writes `00` to release it. Up / download is only defined while the
8051 is held (garbage otherwise); reads start on an even address.

**What survives the CPU reset** (TRM §7.4, Table 7-1): endpoint configuration, function address, **RENUM (stays
1)**, data toggles and stall bits, and the **I/O ports' configuration and values**, so nCONFIG, OED and the FPGA's
configuration stay: an FPGA image keeps running across the swap. USB interrupt enables are cleared, pending
requests stay pending, armed EP1 IN data stays. With byte-identical descriptors the new firmware need not
re-enumerate (our takeover); the vendor firmware restarted from 0x0000 does re-enumerate (off USB, back after
~3 s at the same port path, the FPGA image lost; measured 2026-12-18 on the 700 and 500).

### Hazards

- **Never send op 81** (boot-EEPROM write) or **op 01 to 8-bit 0xA0-0xAF** (a raw EEPROM write): either can brick
  the boot image (chip-clip recovery). `marvin_hw_cfg_request_forbidden` refuses them, op 01 to the 0x10
  pseudo-device (writes port D behind the firmware's back: PD6 = 0 wipes the FPGA), op 02 to 0xA0-0xAF with more
  than one address byte (a second byte would be data on the Deluxe's 1-byte-address EEPROM), and op 80 idx 2
  outside 1..16 bytes inside 0x0000-0x1FFF.
- **Any FX2 firmware of ours is an I2C master on the EEPROM's bus**: it must never write 7-bit 0x50-0x57 and must
  not offer a host I2C path without the same filter. Its RAM load is harmless (a power cycle restores the vendor
  image). Always CPUCS = 1 before any 0xA0 RAM write.
- **Our FPGA images must never master the I2C bus**: the FPGA's I2C pins (pad 142 SCL, 143 SDA) share the
  open-drain bus with the boot EEPROM (24LC64 at 0x51). SCL is input-only (`fpga/common/i2c_slave.v`,
  `marvin700_pins.qsf` pad 142 "INPUT ONLY"); the FX2-side guard cannot see an FPGA-mastered transaction, so the
  HDL rule is the only protection there.
- The vendor's polled I2C primitives spin forever on a wedged bus (SDA held low): our FPGA designs must not hold
  SDA.

## FX2 buffer limits

Silicon facts that bound any endpoint layout (TRM Figure 1-17, §15.6.3): 4 KB of endpoint RAM = eight
512-byte buffers for EP2 / 4 / 6 / 8; EP4 and EP8 are 512-byte double-buffered only; EP2 / EP6 can be double,
triple or quad (12 fixed configurations, up to EP2 1024 x 4). A buffer holds **one packet**, and a high-speed
bulk packet is at most 512 bytes, so for bulk the 1024-byte buffers waste half: the bulk maximum is 8 packets =
4 KB over two quad-512 endpoints (EP2 + EP6, what alts 2 / 3 use), 2 KB per endpoint. 1024-byte buffers pay off
only for high-speed interrupt / isochronous endpoints. `EPxCFG`: b7 VALID, b6 DIR (1 = IN), b5:4 TYPE (10 bulk),
b3 SIZE (0 = 512), b1:0 BUF (00 quad, 10 double, 11 triple).

## Hardware results

| Date, unit, firmware | Result |
|---|---|
| 2026-12-18, 700 + 500, macOS, 0.2 | Takeover works: descriptors identical (336 bytes), read-back 0 differ, **no re-enumeration, the handle stays valid**, 0 stale EP1 replies; a loaded FPGA image survived two takeovers (no nCONFIG glitch). PROBE: IFCONFIG a3 inherited, I2CTL 01, CPUCS 12, REVID 01 |
| same | Every tool open sends SET_CONFIGURATION, so the next process is in alt 0 again; LINE levels persist between processes |
| 2026-12-18, 700, 0.3 | PA1 = power enable found (cold vendor state: PA1 = 1, loads time out; the LED engine's PWM browned the FPGA out) |
| 2026-12-18, 700 + 500, 0.4 | Reload over ours keeps the GUIDs; POWER down / up / cycle as above; **500: PA1 = power confirmed**; IFCLK per image (aplay30 a3, aplay e3 with PRST# held, dv a3 released); host PA3 raise on open works on macOS |
| 2026-12-18, Deluxe, 0.4 | Load + re-enumeration ~2 s, descriptors identical byte for byte (GET_STATUS and string 3 differ as designed), cold-init ports as the vendor, PE6 / PE7 roles, UART1 loader (dv over EP2 0.57 s), I2C at 100 kHz works, no POWER op |
| 0.5-0.8 (400 kHz start, ZEROLENIN, Deluxe 400 kHz, FPGA_STAMP) | simulator and host tests only; **not yet run on hardware** |
| 2026-12-22, 510, probe image with the audio path | audio beside video, the sampling window, the stop order ([audio path](#audio-path)); port B reads FD with IFCFG = 11 and the FIFOs running, GPIFREADYSTAT b0 follows SLRD in slave FIFO mode, PA7 reaches pad 124 |

## Risks and limits

- The takeover was measured on macOS (the 2026-12-18 runs). If a platform's handle does not survive it, the fallback is a
  re-enumerating build (as the Deluxe's).
- A SETUP arriving during the load is kept if SUDAV was pending; a control transfer whose data stage the vendor
  had started is lost (host timeout, retry): the core keeps the device quiet during the load.
- 500/700 nSTATUS / CONF_DONE roles come from the vendor code and the continuity check; the Deluxe's are measured.
- Port shadows are read from the pins once at the takeover (an output pin reading differently from its latch is
  latched as read, once; PA1 keeps that level).
- SYNCDELAY with the next register access is sized for IFCLK >= 30 MHz; an external or stopped IFCLK would need
  more.
- No suspend (the 700 claims 400 mA bus power at high speed; suspend current limits are ignored, the vendor idled).
- `delay_us` ~17 % long; the nSTATUS timeout is ~10-12 ms.
- POWER_UP blocks the main loop for the 250 ms settle (EP0 / EP1 answered after it, as the vendor).

## Decisions

Owner decisions with their reasons:

| Decision | Reason |
|---|---|
| Our own RAM-loaded firmware, EEPROM never written | the vendor firmware cannot run host code; a replug always restores the factory state |
| Takeover with the vendor's descriptor block at its addresses | the handle stays valid on every host, no re-enumeration |
| IFCONFIG inherited; IFCLK per FPGA image at load time; 48 MHz only with PRST# held (firmware interlock) | IFCLK is the FW3226's 33 MHz PCI clock and the running image's clock |
| GUID stashed in the info block | survives app restarts without the vendor firmware |
| Generated C arrays committed, checked against `fx2fw/` | builds without sdcc; drift is caught |
| Deluxe: vendor PD5 / PD6 pattern kept, VBUS DISCON kept | unknown nets; the vendor's behaviour is the safe default |
| Alts never move pins; the host sets PRST# / PA3 / PD3 with LINE | one place decides per image |
| PA3 raised on bus reset / SET_CONFIGURATION and by the host on open, not in the minimal images | a crashed host never leaves an image driving; the minimal image writes no port |
| I2C 400 kHz on every board, Deluxe fallback setting | measured EEPROM supply and pull-ups allow it; halves the dv tunnel's ROM read time |
| FPGA_STAMP on the 500/700 only | no code space on the Deluxe |
| Analog audio copied by the CPU to EP1 IN, ring in program RAM (500/700); Deluxe: EP6 direct | ~36 ms of audio buffer at no endpoint RAM; EP1 IN exists in alt 3, so no re-enumeration; the Deluxe has no RAM for a ring |

Still open: suspend (implement real idle or leave); our firmware on the 710 (the 510's PCB); the 500 ms power-cycle
off time; the Deluxe PD4-PD7 nets (on the other models they are the FPGA loader pins) and the Deluxe WAKEUP pin.
