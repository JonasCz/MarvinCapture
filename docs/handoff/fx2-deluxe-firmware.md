# The MovieBox Deluxe ("classic", 2304:0206) FX2 firmware: disassembly facts and the Deluxe board map

Date: 2026-12-18. Source: `firmware/fx2-marvin.bin` (4,944 bytes, MD5 `22f873f4c47d52de4a4423ef19e6e29b`, extracted
from `MarvinAVS64.sys` VA `0x49720`), the image the host RAM-loads into the Deluxe's FX2 on every plug-in
(`pinnacle_ensure_fx2`, `src/core/pinnacle_device.c:640`; `pinnacle_fx2_download`, `src/core/pinnacle_fx2.c`).
Compared with the 500/700 EEPROM firmware ([fx2-vendor-firmware.md](fx2-vendor-firmware.md), `ee700.bin`).
No device was attached; everything here is static analysis. Purpose: the port map and the differences a
**Deluxe build of our own FX2 firmware** (`fx2fw/`, board switch) needs (section 9).

Legend as in fx2-vendor-firmware.md: **[V]** verified from the disassembly (addresses are image offsets = 8051
code addresses), **[Q]** datasheet quote (FX2LP datasheet 38-08032, Table 11, 100-pin TQFP column; Cyclone
EP1C3 handbook `docs/datasheets/EP1C3T144C8N.PDF`), **[I] / (guess)** inference. No vendor code is
reproduced, only addresses and register values.

Tools (repeatable):
- `python3 -I scripts/re/dis8051.py firmware/fx2-marvin.bin 0 33 43 4b 53 0b00 0b04 0b08 0b0c 0b10 0b14 > raw.txt`
  then `python3 -I scripts/re/annotate.py raw.txt` (the existing annotation table already targets this image;
  every comment in it was re-checked for this doc, corrections in section 10).
- `python3 -I scripts/re/fx2_portmap.py firmware/fx2-marvin.bin 0b00 0b04 0b08 0b0c 0b10 0b14` (new): every
  port bit op, port/OE byte write and FX2 register write with its constant value, by address. With `--c2` it
  reads a C2 EEPROM dump (`ee700.bin`, entry `0c00`) the same way, and `--desc-diff` diffs the descriptor areas.
- Cross-checked with radare2 (`r2 -a 8051`) in the OrbStack VM `re` (loader loop 0x0FBC, op 05 0x03CE, 0x12F2).

## 1. The image [V]

- **Raw RAM image, load address 0x0000**, 0x1350 bytes; the host writes it in 512-byte 0xA0 blocks at
  wValue = block x 512 with CPUCS (0xE600) = 1 before and 0 after. No C0/C2 header. Code ends at 0x131B;
  0x131C-0x133C are RETI stubs (`32`), 0x133D-0x1340 `aa` fill, then zeros to 0x134F.
- Reset vector `LJMP 0x0C4C` (Keil C51 startup: clear IRAM 0x00-0x7F, SP = 0x3E, init table at 0x0036,
  then `main` at **0x0800**). It is the **Cypress EZ-USB frameworks** structure (fw.c main loop, TD_Init
  0x08EA, TD_Poll 0x1000, SetupCommand 0x0462, DR_* hooks as `SETB C; RET` stubs 0x1310-0x131A). The 700's
  image is a different build (different addresses throughout); the descriptor block sits at the same
  addresses in both.
- XDATA used: only the 0xE000-0xE014 scratch area (0xE001-0xE008 op 09 data, 0xE009 I2C sub-address,
  0xE00B-0xE012 alt-2 poll buffer, 0xE013/0xE014 EEPROM PID bytes). Code + data fit in **0x0000-0x134F**.
- Vectors: 0x0033 resume -> 0x0046 (clear EICON.RESI); 0x0043 INT2 -> table **0x0B00** (4-byte stride:
  SUDAV 0x1194, SOF 0x1251, SUTOK 0x122C, SUSPEND 0x11BB, USBRESET 0x0EF8, HISPEED 0x0E1F, rest RETI stubs);
  0x004B I2C -> ISR 0x06D8 (standard Cypress interrupt-driven I2C state machine, state in IRAM 0x3B);
  0x0053 INT4 -> same table base (all RETI, no INT4 source enabled).

## 2. Descriptors [V]

Same addresses as in the 700 image: device 0x0060, qualifier 0x0072, HS config 0x007C (wTotalLength 0xA4,
4 alts), FS config 0x0120 (alt 0 only, EP1 64 bytes), strings 0x0140 ("Pinnacle Systems, Inc.",
"Pinnacle High Speed USB Device", LANGID 0x0409). Endpoints/alts **identical** to the 700: alt 0 = 01/81/02,
alt 1 = 01/81/02/84/06/88, alt 2 = 01/81/02/06, alt 3 = 01/81/82/86, all bulk 512 (`parse_desc.py`).
Byte diff of 0x0060-0x01AF against `ee700.bin` (`fx2_portmap.py --desc-diff`) — exactly three bytes:

| Offset | 700 | Deluxe | Meaning |
|---|---|---|---|
| 0x006A | 12 | 06 | idProduct low (and it is **overwritten at boot** from the EEPROM, below) |
| 0x0083 | 80 | **c0** | HS config bmAttributes: Deluxe = **self-powered** |
| 0x0084 | c8 (200 mA) | **00** | HS config bMaxPower 0 mA |

- **PID from the EEPROM** (0x0E6B, called from TD_Init 0x099A): I2C **7-bit 0x50**, one address byte `03`
  (polled write 0x0DC2), then read 2 bytes -> 0xE013/0xE014 -> patched into the RAM descriptor at
  **0x006A/0x006B**. So the board has a small **C0 (VID/PID-only) EEPROM at 0x50 with 1-byte addressing**
  [V for the transaction; I for the part: 24C00/01/02 class] — consistent with the blank FX2 enumerating as
  2304:0206. The 700 reads the C2 EEPROM at 0x51 with 2-byte addresses instead.
- USBRESET (0x0EF8) / HISPEED (0x0E1F) ISRs switch the served config and patch the type byte (0x007D / 0x0121
  := 02 or 07) exactly like the 700.
- **The "GUID" the host reads on the Deluxe is descriptor bytes** [V]: `read_guid_a0` (`pinnacle_device.c:529`)
  reads RAM 0x0078-0x007F with 0xA0 *after* this image runs. Those addresses are the tail of the qualifier and
  the head of the HS config descriptor: `ff 40 01 00 09 02 a4 00` at high speed (0x007D = 02 after the HISPEED
  ISR; 07 at full speed). Every Deluxe therefore reports the same GUID `0xff400100:0x0902a400`. **Consequence
  for our firmware:** a Deluxe build either keeps these 8 bytes at 0x0078 (simplest: keep the vendor
  descriptor layout at 0x0060) or the core switches the Deluxe to a fixed/derived GUID. To compare on the device:
  the GUID the CLI logs for a Deluxe today. **Measured 2026-12-18 (round 8): `ffff0101 0909a4a4`**: the
  even-address bytes of the prediction, each twice (a single-byte 0xA0 read at an odd address returns the
  byte below it); still a constant for every Deluxe ([../hardware.md](../reference/hardware.md), MovieBox Deluxe).
- **The real per-unit GUID is in the C0 ID EEPROM** (round 10, 2026-12-18, read-only dump with op 02,
  `build/hw-tests-2026-12-18-r10/deluxe-c0-eeprom.txt`): a 24C01 (128 bytes, mirrored at 0x80), C2 header
  `c2 2304 0206` + a small boot stub at 0x00-0x5B, zeros to 0x6F, then

  | EEPROM | bytes | meaning |
  |---|---|---|
  | 0x70-0x73 | `0c 22 17 25` | 203560741 = the box label's first 9 digits (label `203560741542523646`) |
  | 0x74-0x77 | `02 88 db fe` | GUID low word, big-endian = 42523646 = the label's last 8 digits |
  | 0x78-0x7B | `00 30 8d 12` | GUID high word (Pinnacle OUI 00308d + 12, as on the 500/700) |
  | 0x7C-0x7F | `02 88 db fe` | the low word again |

  So this unit's GUID is `00308d12:0288dbfe`. **The core reads it since 2026-12-18**
  (`pinnacle_read_guid` -> `read_guid_deluxe`, `pinnacle_deluxe_guid_parse`): vendor firmware: two
  read-only random reads `02 a0 08 01 74` / `02 a0 08 01 78` (each holds both words; cross-checked, so a
  late reply cannot be mixed in), the core guard allows at most one sub-address byte to 0xA0; our firmware:
  `I2C_READ a0 0c 74` (the Deluxe full build's one read-only EEPROM exception, fx2-own-firmware.md §5),
  else the GUID in its INFO block. Check: 0x74-0x77 == 0x7C-0x7F, no word 0 / ffffffff. On failure (or a
  blank FX2) the old constant above, flagged "(not unique)" in lists. The GUID goes everywhere the core
  uses one: device list / `-d` (`...42523646`), the lock record, the INFO stash of our firmware's load,
  the vendor and tunnel 1394 transports (FW323 PCI config 70/74, config ROM) — two Deluxes on one bus
  now differ. Not verified on hardware yet (no device); one unit only, so uniqueness across units rests on
  the content (GUID low word = label tail, as on the 500/700). **The 10th label digit** (`5` here, `1` on
  the 500 `241000845161702907`) is not stored and is no check digit of Luhn, EAN/GTIN 3-1 (either
  direction), ISBN-style mod 11, Verhoeff, digit sum, or mod 7/9/97 over the head, the tail or both that
  fits both labels; the 500/700 store none of the head. Lists keep showing `...` + the last 8 digits.

## 3. Boot, USB attach, main loop [V]

- TD_Init 0x08EA, in order: **PA3 = 1, PD0 = 0, PD1 = 0** (latch only, OE not yet set); BREAKPT &= ~0x02;
  **CPUCS = (CPUCS & 0xE7) | 0x10 = 48 MHz** (0x08FD); **IFCONFIG = 0xA3** (0x090A: internal 30 MHz IFCLK,
  IFCLK pin output, sync slave FIFO; **never changed afterwards** — the 700 boots at 0xDF and switches to
  0xA3 only in `0c 01`); serial init 0x07E0 (UART230 = 0, CKCON = 0x38, UART0 mode 1 via timer 1 —
  unused, **SCON1 = 0x20 = UART1 mode 0 with SM2 = 1 -> shift clock CLKOUT/4 = 12 MHz**); REVCTL = 0x03;
  WAKEUPCS &= ~0x02 (WU2EN off: PA3 is a plain GPIO); **PORTACFG = 0x80** (PA7 = FLAGD); **PORTCCFG = 0**;
  **OEA = 0x88, OEB = 0, OEC = 0, OED = 0xFF**; **PORTECFG = 0x18** (PE3 = RXD0OUT, PE4 = RXD1OUT);
  **OEE = 0x20, IOE = 0** (PE5 output low); EP1OUTCFG = EP1INCFG = 0xA0, EP1 OUT armed twice; I2C engine idle +
  EI2C; EEPROM PID patch (section 2); alt := 0xFF and the alt-0 routine 0x1074; AUTOPTRSETUP = 0x07; clear the
  poll counter; set the first-pass flag 0x20.4; **PD0 = 1, PD1 = 1** (0x09B5/0x09B7).
- First TD_Poll pass (0x1000, flag 0x20.4): **PD6 = 1, PD5 = 1, PD4 = 0, PD3 = 1 (`ORL IOD,#08`), PD2 = 0**.
- main 0x0800: descriptor pointers (IRAM 0x21-0x2E), EUSB, ERESI, INTSETUP |= 0x09, USBIE |= 0x3D, EA.
  **Re-enumerates** (0x0847-0x088D): if no SETUP yet, sub 0x0003 sets USBCS |= 0x0A (DISCON + RENUM), waits
  **1500 ms** (0x0016: R6:R7 = 0x05DC), clears USBIRQ/EPIRQ, drops DISCON; then spins up to 0x00049240 loop
  passes waiting for SUDAV and repeats the pulse if none arrived. (700: 0.45 s.) Matches the measured 2-3 s
  until the Deluxe answers after the download (docs/reference/hardware.md).
- Main loop 0x089B: SETUP -> SetupCommand; suspend (0x11E2: WAKEUPCS, SUSPEND, PCON.0) with remote wakeup
  via USBCS.0 pulse (0x113D, 20 ms); **PC6 gate (0x08CF): every pass, PC6 = 1 -> USBCS.DISCON = 0
  (connected), PC6 = 0 -> DISCON = 1 (the device leaves the bus)**; then TD_Poll. OEC = 0 so PC6 is an input.
  With the board self-powered (bmAttributes 0xC0) this is almost certainly **external-power sense**: no PSU,
  no USB device (guess, net to be traced).
- TD_Poll 0x1000: 32-bit pass counter (IRAM 0x30-0x33, never read elsewhere), EP1 config channel 0x01B2,
  **alt 0 -> FPGA loader 0x0FBC**, **alt 2 -> FPGA reg-8 poll 0x0A7C**.

## 4. EP0 [V]

SetupCommand 0x0462: bRequest < 0x0C through the table at 0x0473 (GET_STATUS 0x0525, CLEAR_FEATURE 0x05C8,
SET_FEATURE 0x0658, GET_DESCRIPTOR 0x048B, GET_CONFIG 0x0520 -> 0x0AED, SET_CONFIG 0x051B -> 0x12E1,
GET_INTERFACE 0x0511, SET_INTERFACE 0x0516 -> 0x0F7D); 2/4/5/7 and bRequest >= 0x0C -> DR_VendorCmnd stub
(0x131A, C = 1) -> **STALL**. Like the 700, dispatch keys on bRequest only. Unlike the 700, **GET_CONFIG
replies correctly** (0x0AED writes EP0BUF from IRAM 0x34). 0xA0 never reaches the 8051 (core-handled).
SET_CONFIG: stores the value, resets toggles, alt := 0xFF, runs the alt-0 routine. SET_INTERFACE 0x0F7D:
same alt -> toggles only; 0/1/2/3 -> 0x1074 / 0x09BA / 0x0BB8 / 0x0CD8; any other value accepted, nothing
changed, not stored; never STALLs; wIndex ignored.

## 5. Alt settings [V]

FX2 register values are **identical to the 700's** (fx2-vendor-firmware.md §5): only the port lines differ.

| | alt 0 (0x1074) | alt 1 (0x09BA) | alt 2 (0x0BB8) | alt 3 (0x0CD8) |
|---|---|---|---|---|
| EP2/4/6/8 CFG | A2 / 00 / 00 / 00 | A2 / E0 / A2 / E0 | A0 / 00 / A0 / 00 | E0 / 00 / E0 / 00 |
| EP2/4/6/8 FIFOCFG | 0 (manual) | 30 / 48 / 30 / 48 | 30 / – / 30 / – | 48 / – / 48 / – |
| AUTOINLEN | – | EP4, EP8 = 512 | – | EP2, EP6 = 512 |
| PINFLAGSAB / CD | untouched | D8 / FA | 00 / 80 | 00 / 00 |
| FIFOPINPOLAR | untouched | 3D | 3F | 3F |
| FIFORESET, OUTPKTEND | reset (0x1207) | reset, 2 x 0x82, 2 x 0x86 | reset, 4 x 0x82, 4 x 0x86 | reset |
| **PA3** | **1** (0x1074) | 0 (0x0A77) | 0 (0x0C49) | 0 (0x0D5F) |
| **PD2 (PRST#)** | 0 | **0 then 1** (0x0A75, 0x0A79) | 0 (0x0C47) | 0 (0x0D5D) |
| **PD4** | 0 | 0 | 0 | 0 |
| **PD5** | 1 (0x1078) | 1 (0x0A6F) | 0 (0x0C43) | 0 (0x0D59) |
| **PD6** | 1 (0x1076) | **0** (0x0A73) | 1 (0x0C41) | 1 (0x0D57) |
| PD3 | not touched (1 from first poll) | not touched | not touched | not touched |

Differences to the 700 [V both]: the 700's alt handlers set **PD3 = 1** in alts 1-3 (codec reset release) and
never touch PD4-PD6 (those are its FPGA DCLK/DATA0/nCONFIG); the Deluxe sets PD3 once at the first poll and
instead drives **PD5/PD6 per alt** (PD4 is cleared everywhere and **set nowhere** in the image). Pattern
alt 0: PD6 = PD5 = 1; alt 1 (DV): PD6 = 0; alt 2/3 (analog): PD5 = 0 — looks like two active-low mode lines
(an analog/DV select? not the LED, which hangs on a power rail: owner 2026-12-18) (guess; the nets are unknown, section 11).

## 6. EP1 config channel [V]

Polled (0x01B2): if EP1 OUT holds a packet and byte 0 != 0, dispatch: 0xE0 (0x01D6), 0xF8 (0x01DC), 1..9 via
the AJMP table 0x01F5. Every other opcode (0x0A-0xDF, 0xE1-0xF7, 0xF9-0xFF, so also **0c, 80, 81**) is consumed
with **no reply**. EP1 OUT is re-armed only once EP1 IN is no longer busy (0x01C3). Ops 01/02/03 answer
nothing while the I2C engine is busy (IRAM 0x3B != 0) or the alt-2 poll is pending (0x20.5) — retry.

| op | Deluxe handler | Deluxe behaviour | 700 behaviour (fx2-vendor-firmware.md §6) |
|---|---|---|---|
| 01 | 0x0207 | `01 a8 n data[n]` I2C write to `a8>>1` from buf[3]; **a8 = 0x10 -> IOD := buf[4] if n >= 2** (0x0228); reply `01 01 08` / `01 00 st` (3 bytes) | same |
| 02 | 0x0277 | `02 a8 nr nw sub[nw]`: write nw bytes (no STOP), repeated-start read nr -> `02 01 data[nr]` / `02 00 st`; **a8 = 0x10 -> `02 01 <IOD>`** (0x028C) | same I2C part; 0x10 branch not documented for the 700 |
| 03 | 0x030E | 4a -> PD0 = 0, 54 -> PD1 = 0, f0 -> PA3 = 1, f2 -> PD3 = 0; reply `03 <IOD>`; busy-gated | same |
| 04 | 0x034F | 4a -> PD0 = 1, 54 -> PD1 = 1, **f0 -> PA3 = 0 only if alt != 0** (0x0361), f2 -> PD3 = 1; reply `04 <IOD>`; not busy-gated | same pins |
| 05 | 0x03CE | **PE5 (nCONFIG) low**; poll up to 100 x for **PE7 low**; PE5 high; reply `05 01` iff PE7 is **still low** | PD6 pulse ~17 µs, wait for PD7 **high**, `05 01` iff PD7 high |
| 06 | 0x03FE | `06 01` iff **PE6 high** | `06 01` iff PA0 high |
| 07 | 0x0389 | `07 01` iff USBCS.HSM | same |
| 08 | 0x03A7 | FIFORESET (NAKALL, 2, 4, 6, 8, 0; 0x1110); reply `08` | same |
| 09 | 0x0417 | 9 bytes: `09` + XDATA 0xE001-0xE008 | same length; the 700's alt-2 poll fills 12 bytes, the Deluxe's 8 (0x0AAC) |
| e0 | 0x03B8 | echo `e0 <b1>` | same |
| f8 | 0x043D | **`f8 6f`** | `f8 65` |
| 0c | – | **no reply** (no power-up sequence exists) | power-up / power-down |
| 80 / 81 | – | **no reply** (no EEPROM read/write commands) | EEPROM read / **write** |

op 05 semantics: the Deluxe checks that the FPGA *entered* configuration (nSTATUS pulled low), the 700 that it
*left* reset (nSTATUS back high); both answer `05 01` on the normal path, so the host need not care. The
nCONFIG low pulse lasts only until PE7 falls (one or two ~2.3 µs polls) — **shorter than the Cyclone tCFG
minimum of 40 µs** [Q EP1C3 handbook, PS timing table], yet it works on the real unit; our firmware should hold
nCONFIG low >= 40 µs.

## 7. FPGA loader [V]

- Alt 0 only (TD_Poll 0x102C). sub 0x0FBC: while EP2CS.EMPTY (bit 2) is clear: R7:R6 = EP2BCH:EP2BCL,
  AUTOPTR1 = 0xF000 (EP2FIFOBUF), then per byte `MOVX A,@XAUTODAT1; MOV SBUF1,A` (0x0FD9-0x0FDF) — **UART1
  mode 0 shifts the byte out LSB first**: data on **RXD1OUT = PE4**, shift clock on **TXD1** [Q datasheet:
  "RXD1OUT ... Mode 0, this pin provides the output data", "TXD1 ... output clock in sync mode"]. Altera PS
  wants LSB first, data sampled on DCLK rising: matches. Then `OUTPKTEND = 0x82` (skip: buffer back to USB).
- **Speed:** shift clock CLKOUT/4 = 12 MHz (SCON1.SM2 = 1 at 48 MHz). The loop does not poll TI; it relies on
  its own length: 12 instruction cycles x 4 clocks = 48 clocks = **1.0 µs per byte**, longer than the 32
  clocks a mode-0 byte takes. ~1 MB/s, ~80 ms of shifting for the 78,422-byte `.rbf` (700: PD4/PD5 bit-bang,
  ~115 KB/s, ~0.7 s).
- **Quirk:** the byte-count loop (0x0FE1-0x0FEA: `DJNZ R6`, then `DEC R7` and loop while R7 > 0) shifts
  `BCL + 256 x (BCH - 1)` bytes when BCL != 0, i.e. a packet of 257-511 bytes loses 256 bytes. Exact for 512
  and for < 256. The host must send full 512-byte packets with only the final one short (78,422 mod 512 = 86).
- nCONFIG = **PE5** (held low from TD_Init, IOE = 0, until the first op 05; whole-byte IOE writes 0x004F /
  0x130C, only PE5 is an output). Status inputs **PE7** (op 05) and **PE6** (op 06). By analogy with the 700
  (05 checks nSTATUS, 06 CONF_DONE): **PE7 = nSTATUS, PE6 = CONF_DONE** (both inputs, OEE bits 6/7 = 0; **measured
  2026-12-18, section 12**).
- Consequence of the reset-on-boot: every load of this image (each plug-in) wipes the FPGA.

## 8. I2C [V]

Runtime 100 kHz (I2CTL never written). Our firmware 0.7 runs the Deluxe at 400 kHz like every board (`I2C_START_400K` 1, the host sets 400 kHz too; the ID EEPROM read has no 100 kHz exception any more, `I2C_EE_100K` 0): the ID EEPROM is an ST M24C01-W (400 kHz at 2.5-5.5 V) and the owner measured VCC 3.3 V with 2.7 kOhm pull-ups (2026-12-19; numbers in fx2-own-firmware.md section 21). Fallback: settings `[USB] deluxe_i2c_khz=100`. The whole 128-byte ID EEPROM can be read over USB with `MarvinFpgaTool ee-dump` through our firmware (docs/reference/fpga-tool.md; keep it as `docs/datasheets/fx2-eeprom/deluxe-<serial>.bin`). Transactions the firmware starts by itself: **0x50 read** (EEPROM PID,
once at TD_Init) and **0x78 (8-bit 0xF0) sub 8, read 8 bytes** every >= 10 USB frames in alt 2 while PA3 = 0
(0x0A7C). It **never writes an EEPROM by itself**; the dead block at 0x103C (no callers; I2C wait helper) is not
reachable. The host can still write any address through op 01 — including **0xA0 (the 0x50 PID EEPROM)**: the
core's guard (no op 81, no I2C writes to 8-bit 0xA0-0xAF / 0x10, op 02 to 0xA0/0xA1 with at most one
sub-address byte since its 1-byte addressing makes a second one data) covers it, and our firmware refuses
7-bit 0x50-0x57 writes on the Deluxe too (a bad write would change the PID the blank FX2 enumerates with).
Reads of 0x50 are what the core uses for the GUID (section 2): our Deluxe full build allows exactly a
one-sub-address-byte read of 0xA0, nothing else in 0xA0-0xAF.
No access to 0x51 anywhere [V by absence]; the Deluxe likely has no 0x51 device (guess).

## 9. Board map for the firmware BOARD switch

Pin numbers: FX2LP 100-pin TQFP column [Q]; the Deluxe part is a **CY7C68013-100AC** (original FX2, photo),
assumed pin-compatible (guess). 700 values from fx2-vendor-firmware.md §8-9 and the handoff (measured where
marked there).

| Function | 700 / 500 / 510 / 710 (QFN56) | Deluxe (100-pin) | Deluxe pin | Dir | Active | Deluxe vendor behaviour (addr) |
|---|---|---|---|---|---|---|
| FPGA nCONFIG | PD6 | **PE5** | 91 | out (OEE.5) | low | low from boot (0x096B), op 05 pulse (0x004E/0x130C) |
| FPGA DCLK | PD4 (bit-bang) | **TXD1** (UART1 mode-0 clock) | 42 | out | rising edge | SCON1 = 0x20 (0x07FA) |
| FPGA DATA0 | PD5 (bit-bang) | **PE4 = RXD1OUT** | 90 | out (PORTECFG.4) | – | SBUF1 writes (0x0FDD) |
| FPGA nSTATUS | PD7 in | **PE7** in (measured, §12) | 93 | in | low | op 05 (0x12F2) |
| FPGA CONF_DONE | PA0 in | **PE6** in (measured, §12) | 92 | in | high | op 06 (0x12FB) |
| FW32x PRST# | PD2 | PD2 | 82 | out | low | 1 only in alt 1 (0x0A79) |
| SAA7113 CE (I2C 0x4a) | PD0 | PD0 | 80 | out | low = held | 0 at 0x08EC, 1 at 0x09B5; ops 03/04 4a |
| 0x54 chip reset (ADV717x) | PD1 | PD1 | 81 | out | low | 0 at 0x08EE, 1 at 0x09B7; ops 03/04 54 |
| codec reset (`f2`) | PD3 | PD3 | 83 | out | low | 1 at first poll (0x100B); ops 03/04 f2 |
| FPGA I2C-block reset (`f0`) | PA3 | PA3 | 70 | out (OEA.3) | high = held | 1 in alt 0 / SET_CONFIG, 0 in alts 1-3 |
| mode line "PD5" | (DATA0) | PD5 | 96 | out | low? (guess) | 1 in alts 0/1, 0 in alts 2/3 |
| mode line "PD6" | (nCONFIG) | PD6 | 97 | out | low? (guess) | 1 in alts 0/2/3, 0 in alt 1 |
| PD4 | (DCLK) | PD4 | 95 | out | – | always 0 |
| PD7 | (nSTATUS in) | PD7 | 98 | **out**, latch 0 | – | never written (only op 01/0x10) |
| LED | 700: none of its own — PA1 is the FPGA / analog power enable (measured 2026-12-18), the LED shows that rail | **none on PA1**: PA1 not an output (OEA = 0x88) | 68 | in | – | — **the Deluxe LED hangs on a power rail, not controllable (owner checked 2026-12-18)** |
| WAKEUP | – | pin 79 | 79 | in | – | goes somewhere unknown (owner 2026-12-18, open); our firmware never enables WAKEUP-pin wake-up (WAKEUPCS never written, no suspend) |
| VBUS sense (USB 5 V) | – (bus-powered) | **PC6** | 63 | in (OEC = 0) | high = VBUS present (**measured by the owner 2026-12-18**: the USB 5 V rail through a resistor divider; earlier guess "external power brick" was wrong) | low -> USBCS.DISCON = 1 (0x08CF): the standard self-powered VBUS sense (no D+ pull-up without VBUS) |
| FLAGD | PA7 | PA7 | 74 | alt fn | – | PORTACFG = 0x80 |
| UART0 RXD0OUT | – | PE3 (PORTECFG.3) | 89 | alt fn | – | UART0 in mode 1, so idle (unused) |
| Port C other | – | PC0-5, PC7 inputs | – | in | – | never read |
| PE0-2 | – | inputs | – | in | – | never read |
| Boot / ID EEPROM | 24LC64 at 7-bit **0x51**, 2-byte addr, C2 firmware | **C0 VID/PID EEPROM at 0x50**, 1-byte addr | – | I2C | – | PID read @3 (0x0E6B) |

Proposed `#define`s for `fx2fw` (names are suggestions; values verified as above, roles marked guess where so):

```c
#if BOARD == BOARD_DELUXE            /* 2304:0206, CY7C68013-100AC, RAM-loaded, re-enumerates */
#define BOARD_PID_EEPROM_ADDR7  0x50 /* C0 EEPROM, 1-byte address; PID at [3..4] (0x0E6B) */
#define BOARD_PID_EEPROM_ABYTES 1
#define BOARD_SELF_POWERED      1    /* HS cfg bmAttributes 0xC0, bMaxPower 0 (0x0083/0x0084) */
#define BOARD_RENUMERATE        1    /* blank FX2 boots from the C0 EEPROM: our image must DISCON/RENUM */
#define BOARD_RAM_TOP           0x1FFF /* original FX2: 8 KB code/data RAM (confirmed: marking CY7C68013-100AC, owner photo 2026-12-18) */
#define BOARD_PORTACFG          0x80 /* PA7 = FLAGD */
#define BOARD_PORTCCFG          0x00
#define BOARD_PORTECFG          0x18 /* PE4 = RXD1OUT (DATA0); PE3 = RXD0OUT (vendor copy, unused) */
#define BOARD_OEA               0x88 /* PA7, PA3 */
#define BOARD_OEC               0x00 /* PC6 = VBUS sense input */
#define BOARD_OED               0xFF /* from boot; no 0c power-up on this board */
#define BOARD_OEE               0x20 /* PE5 = nCONFIG; PE6/PE7 inputs */
#define BOARD_IFCONFIG_BOOT     0xA3 /* 30 MHz IFCLK out, sync slave FIFO, from TD_Init */
#define FPGA_NCONFIG_LOW()      (IOE &= ~0x20)
#define FPGA_NCONFIG_HIGH()     (IOE |=  0x20)
#define FPGA_NSTATUS()          ((IOE & 0x80) != 0)   /* PE7 (measured, section 12) */
#define FPGA_CONF_DONE()        ((IOE & 0x40) != 0)   /* PE6 (measured, section 12) */
#define FPGA_LOADER_UART1       1    /* SCON1 = 0x20 (mode 0, CLKOUT/4); byte -> SBUF1, LSB first; wait TI or >= 32 CLKOUT */
#define PWR_SENSE()             ((IOC & 0x40) != 0)   /* PC6: 0 -> USBCS |= DISCON */
#define HAS_LED_PA1             0
#define ALT_LINES(alt)          /* PD4 = 0 always; PD5 = (alt <= 1); PD6 = (alt != 1); the alt-0 values also on
                                       SET_CONFIG and at boot (vendor pattern, roles guess) */
#else                                /* 500/510/700/710: QFN56, EEPROM-booted, no re-enumeration */
#define BOARD_PID_EEPROM_ADDR7  0x51 /* C2 EEPROM, 2-byte address; PID at [3..4] */
#define BOARD_PID_EEPROM_ABYTES 2
#define BOARD_SELF_POWERED      0    /* 0x80, 200 mA (700) / 150 mA (500) */
#define BOARD_RENUMERATE        0
#define BOARD_RAM_TOP           0x3FFF
#define FPGA_NCONFIG_LOW()      (PD6 = 0)
#define FPGA_NCONFIG_HIGH()     (PD6 = 1)
#define FPGA_NSTATUS()          (PD7)
#define FPGA_CONF_DONE()        (PA0)
#define FPGA_LOADER_UART1       0    /* PD4 = DCLK, PD5 = DATA0 bit-bang */
#define HAS_LED_PA1             1
#endif
/* common to both: PD0 SAA7113 CE, PD1 0x54 reset, PD2 PRST#, PD3 codec reset (all active low),
 * PA3 FPGA I2C-block reset (active high), PA7 FLAGD, FD = PB, FIFOADR PA4/PA5, SLOE PA2, PKTEND PA6,
 * EPxCFG / FIFOCFG / PINFLAGS / FIFOPINPOLAR per alt identical (section 5). */
```

Other things a Deluxe build must keep: the PC6 disconnect (VBUS sense: no D+ pull-up without USB 5 V);
the GUID bytes at 0x0078 (section 2) unless the core changes; never write I2C 0x50-0x57; a RENUM/DISCON
attach (the host already re-opens by port path, `pinnacle_ensure_fx2`); release PD0/PD1/PD3 once after boot
(there is no `0c 01` on this board and the core never sends one for `cr_config = 0`).

## 10. Corrections to earlier notes

- `scripts/re/annotate.py` 0x03CE says "reply 05 01 iff PE7 still low" — correct; fpga-pinout-re.md §4 lists
  PE7/PE6 as nSTATUS/CONF_DONE [I] — consistent with this doc (measured 2026-12-18, section 12).
- annotate.py calls PD4/PD5/PD6 "control lines" and fpga-pinout-re.md "mode lines to the FPGA [I]": on the
  Deluxe they cannot be the FPGA's dedicated config pins (those are on PE5/TXD1/PE4), and since every model runs
  the same bitstreams they reach either FPGA pads those bitstreams ignore or other parts (LEDs, switches).
  Unknown; do not drive them from an FPGA image.
- handoff §8.7 "the FX2 reaches the FPGA's config pins over UART1 / PE4-PE7": exactly, PE4 (DATA0), PE5
  (nCONFIG), PE6/PE7 (status), plus TXD1 (DCLK, a dedicated pin, not port E).

## 11. Open questions that need the device (or the board)

1. ~~Chip revision~~ **Answered 2026-12-18 (owner, board photo): CY7C68013-100AC, the original FX2, 8 KB main RAM.** Was: Read REVID (0xE60A) with 0xA0 under the vendor
   image, or check the marking. Decides `BOARD_RAM_TOP`.
2. ~~PE7/PE6 roles~~ **answered 2026-12-18 by behaviour (section 12): PE7 = nSTATUS, PE6 = CONF_DONE.** Was: (nSTATUS vs CONF_DONE): continuity FX2 pins 93/92 to FPGA pins 87/86 (nSTATUS 87,
   CONF_DONE 86 per fpga-pinout-re.md §9); TXD1 (42) -> FPGA DCLK (24), PE4 (90) -> DATA0 (13), PE5 (91) -> nCONFIG (14).
3. (Section 12: PD5 / PD6 in the vendor's alt patterns do not affect the audio line-out or the composite
   output while aplay plays.) Where PD4/PD5/PD6/PD7 go (FPGA pads? analog switch? not the LED: it hangs on a power rail, owner
   2026-12-18) and whether anything else hangs on PA0/PA1.
4. ~~PC6~~ answered 2026-12-18 (owner, measured): the USB 5 V (VBUS) rail through a resistor divider,
   high = VBUS present. Reported as PROBE usb flag `FX2FW_USBF_VBUS` (informational).
8. FX2 pin 79 (WAKEUP): goes somewhere unknown (owner 2026-12-18). Our firmware never enables the
   WAKEUP-pin wake-up.
5. ~~The GUID~~ measured (round 8): `ffff0101 0909a4a4` on every Deluxe (section 2).
6. PRST# on PD2 (FX2 pin 82) to the FW323-06's PCI reset; codec reset (PD3) to the STAC9751 RESET#; PD1 to the
   ADV7179 RESET.
7. ~~The C0 EEPROM part and content~~ read (round 10): 24C01, holds the GUID (section 2).

## 12. Hardware: our Deluxe firmware on the device (round 9, 2026-12-18)

First run of `fx2fw` BOARD=deluxe (firmware 0.4, protocol 1.3) on a real MovieBox Deluxe (CY7C68013-100AC,
macOS, behind a hub, `usb:1-1.3`), with the 500 (our firmware 0.4) as the second box: Deluxe analog outs
to the 500's inputs, FireWire between them. Raw output `build/hw-tests-2026-12-18-r9/` (numbers below
are its file prefixes; `descdump.c` / `ep1.c` there are the small libusb helpers used for the raw
descriptor dump and the EP1 role test). See also [fx2-own-firmware.md](fx2-own-firmware.md) section 18.

- **Load / re-enumeration (01-07):** `fw-desc-check` identical (336 bytes) for both images; `fw-load
  --minimal` and later `--full` from the vendor state: 0 of 3316 / 7543 bytes differ on read-back, the unit
  leaves USB and is back at the same port after ~2 s. PROBE: `MCFW` 1.3 / 0.4, board Deluxe, high speed,
  configuration 1, alt 0, alt mask 0d, IFCONFIG a3, I2CTL 00 (100 kHz), **CPUCS 10** (48 MHz, CLKOUT off,
  inherited; the 500 reads 12), **REVID 04**, **VBUS (PC6) present**; features 00 (minimal) / 1f (full).
  INFO holds the GUID `ffff01010909a4a4` read from the vendor firmware before the load; ECHO identical;
  minimal PORT_READ `NOT_BUILT` as designed.
- **Descriptors as the host sees them (01 vs 04, libusb GET_DESCRIPTOR):** device, qualifier, HS
  configuration (164 bytes), other-speed (32) and strings 0-2 byte-identical to the vendor's. Two
  differences, both documented behaviour of ours (fx2-own-firmware.md section 2): GET_STATUS(device)
  `01 00` (self-powered, as bmAttributes C0 says; the vendor answers `00 00`), and string index 3 (not
  referenced: iSerialNumber = 0) STALLs (the vendor returns 2 junk bytes `02 0c`). GET_CONFIGURATION 1
  in both.
- **Back to the vendor without a replug (05, 23):** the core's normal bring-up (`MarvinCaptureCLI -i
  composite`, `MarvinPlayoutAnalog`) sends `07 00`; ours answers it with tag 00 (no `07 01`), so
  `pinnacle_ensure_fx2` RAM-loads `fx2-marvin.bin` and the unit comes back on the vendor firmware
  (`f8 6f`), from the minimal and from the full image. **No replug is ever needed on the Deluxe.**
- **Ports after the full image's cold init (07):** IOA 7f (PA3 latch high, OEA 88), IOD 6b, OED ff, IOE 1f /
  OEE 20 (PE5 nCONFIG low, PE6 / PE7 low), IOC ff — the vendor's TD_Init + first-poll values (section 3),
  so the cold init drives nothing the vendor does not. The vendor-loaded FPGA image is cleared by it
  (nCONFIG low from boot, as the vendor's own boot does).
- **POWER on the Deluxe (08, 12):** no power op: the host refuses `fw-power` before sending (feature b6
  clear: "no power enable op on this unit"), the firmware answers a raw `48 tag 02` with `NOT_BUILT`; PA1
  stays an input (OEA 88). The FPGA and the analog parts are powered from plug-in: nSTATUS rises as soon
  as nCONFIG is released, the SAA7113 / ADV717x / codec answer without any power-up. Consequence: no
  `fw-power cycle` on this board (a stuck FPGA is cleared by the next FPGA load's nCONFIG pulse; a stuck
  analog chip or the FW323's write-once GUID needs a replug).
- **FPGA load over UART1 (09, 12, 13): works; PE7 = nSTATUS, PE6 = CONF_DONE (measured).** pinmon over EP1:
  1.38 s for the whole command (500, same command: 1.23 s; EP1 round trips dominate); dv over EP2
  (`--ep2`, the CPU-drained UART1 path): **0.57 s for the whole command** (78,422 bytes, open included).
  Both: CONF_DONE 1, shifted 78,422, 300 extra DCLKs. Role test with raw EP1 (12): pinmon running ->
  IOE ff; FPGA_BEGIN with no data (nCONFIG pulsed and released) -> **IOE bf: PE7 = 1 (nSTATUS back high
  after the reset), PE6 = 0 (CONF_DONE low, unconfigured)**, BEGIN's reply nSTATUS 1 / CONF_DONE 0; the
  successful loads (BEGIN waits for PE7 high before any data, END checks PE6) say the same. FPGA_ABORT
  left it so; the next load OK.
- **FPGA side = the 500's (10, 11):** pinmon on both boxes, the same `fw-stream --alt 3 --pa3-low` 3 s run:
  EP 0x82 and 0x86 1152 packets each, 0 CRC errors, 0 lost (FD bus, SLWR / FIFOADR / PKTEND / flags all
  work); register 00-07 `4d 0d 01 01 ...`. The 86-pad table is identical level for level, including FLAGA
  (~50 %) / FLAGC / FLAGD edge rates, PA3 (134) low, the PCI pads all high, SCL / SDA high; LLC 27.0 MHz
  on both. Only differences: **BIT_CLK 12.287 MHz on the Deluxe** (0 on the 500, whose codec reset our
  firmware holds) and AC SDATA_IN (59) 0 on the Deluxe vs 1 on the 500 — both just the codec running
  (the Deluxe's PD3 is released from boot). The owner's premise (same FPGA wiring on all models) holds as
  far as the pin monitor sees.
- **I2C (16):** **0x54 answers on the Deluxe** (ADV717x: registers 00-07 `00 58 00 00 10 00 00 00` at
  power-up; the 500 NACKs 0x54); SAA7113 at 0x4a (register 00 = 11, 1f = d0).
- **FireWire, both boxes on dv (14, 15):** `fw-1394` both ways: link-up ~0.7 s on the Deluxe (500:
  0.36 s), 2 nodes, config ROM reads 38/38 quadlets equal to our ROM both ways, FCP write delivered and
  answered (no AV/C target yet, timeout as on the 500/700), bus resets handled, 0 AR errors. **The FW323
  is a 3-port PHY**: its self-ID shows three port fields (`ports off off off` alone, `child off off` /
  `parent off off` with the 500), the 500's FW3226 two. The Deluxe's ROM reads take ~2.7 s vs 1.3 s on
  the 500: I2CTL is 100 kHz there (inherited from the vendor) vs 400 kHz on the 500 — the tunnel is I2C
  bound; 400 kHz should close the gap, and firmware 0.7 runs the Deluxe at 400 kHz (fx2-own-firmware.md section 21; not yet measured on hardware). **GUID:** the FW323 keeps
  `0101ffff a4a40909` (the vendor-swapped constant Deluxe GUID, written by the vendor OHCI path in round
  8) — write-once until power loss, and the Deluxe has no power op, so only a replug frees it; ours
  would publish `a4a40909 0101ffff`. Both are the same bogus constant for every Deluxe (section 2):
  a unique Deluxe GUID needs an owner decision.
- **aplay on the Deluxe (18-23):** aplay (48 MHz IFCLK, PRST# held) loads; VPO off, encoder set up as on
  the 700 (registers read back `01 10 00 08 00 00 00 08 00`), AC'97 ready (29 = 0a), codec 2a / 18 / 02 / 04
  written and read back. Image generator (21 = 11, 20 = 12): the 500 (vendor path) captures clean **75 %
  bars** (`19-frame.png`) and the 1 kHz tone on **both channels**, -20.9 / -20.8 dBFS, no 10 ms dropout
  (21). Host line stream (`fw-aplay-out --fill lines --ctrl 12`, scratch build with L 1 kHz / R 2 kHz,
  `hw9-tool-patch.diff`): 989,152 packets, FPGA read all, 0 framing errors, 0 underrun while sending;
  500 L = 2 kHz, R = 1 kHz at -24 dBFS, 68-74 dB separation, correlation 0.001 (22). **The vendor
  playout of a L 1 kHz / R 2 kHz file gives the same mapping** (500 L 2 kHz, R 1 kHz, 23), so the L/R
  cross is in the cabling (left from the round-4 cable swap), not in aplay. Mode lines (20): forcing PD5 =
  0 or PD6 = 0 (the vendor's alt 2/3 and alt 1 patterns) for 10 s each changed nothing on audio (1 kHz on
  both, constant level). One oddity: the very first capture (19), right after `fx2-restore-vendor` on the
  500, had video but **silent audio** on both channels; the identical repeat (21) and every later run
  were fine — not reproduced, cause unknown (500 analog first bring-up after a restore, or the Deluxe
  codec's first AC-link start).
- **End state:** Deluxe on the vendor firmware (RAM-loaded by `MarvinPlayoutAnalog`), the 500 on our
  firmware 0.4 with dv loaded (GUID kept).
