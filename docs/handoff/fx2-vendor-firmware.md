# The Pinnacle 500/700-USB FX2 EEPROM firmware: disassembly facts

Date: 2026-12-17. Source: the 8 KB boot EEPROM dumps `ee700.bin` (PID 0x0212) and `ee500.bin`
(PID 0x0213), read out over USB commands; never written. Scope: everything the running vendor
8051 firmware does, plus §11: how the host can replace it in RAM (0xA0 loader, EEPROM
untouched). **Corrected 2026-12-18:** an earlier §11 said it could not be replaced from the host;
the TRM says otherwise.
Legend: **[V]** verified from the disassembly (addresses given), **[Q]** datasheet quote
(FX2LP datasheet 38-08032 in `docs/datasheets/`), **[I]** inference. No vendor code is
reproduced here; only small instruction excerpts with addresses. **[T]** = EZ-USB Technical
Reference Manual 001-13670 Rev. \*G, **[AN]** = AN50963 (FX1/FX2LP boot options), both in
`docs/datasheets/`.

## 1. The image

Cypress **C2 boot format** [V]: 8-byte header `c2 <VID 2304h> <PID 0212/0213h> <DID 0000h> 41` (bytes `c2 04 23 12 02 00 00 41`, little-endian; corrected 2026-12-18)
(config **0x41**: bit0 = 400 kHz boot I2C; **bit6 = DISCON = 1 — the part powers up with the
internal 1.5 kΩ D+ pull-up disconnected**, TRM 3.5; consequence in §12), then records
`[len(b7=last) | addr16 | data]`: five 0x3FF-byte records at 0x0000, 0x03FF, 0x07FE, 0x0BFD,
0x0FFC plus 0x1D2 bytes at 0x13FB = **code 0x0000-0x15CC (5581 bytes)**, and a final 1-byte
record writing **0x00 to 0xE600 (CPUCS)** which releases the 8051 [V]. The C2 loader reads the
EEPROM at 7-bit 0x51 over the shared I2C bus [Q boot spec].

The rest of the 8 KB is 0xFF except the GUID block: 0x1FE8 the unit's 1394 GUID (8 bytes, as `80 03 08`
returns it; 500: `fb 82 ad 03 12 8d 30 00`), 0x1FF0 / 0x1FF8 two more 8-byte words (`80 01` / `80 00`).
The dumps `docs/datasheets/fx2-eeprom/ee500.bin` / `ee700.bin` (git-ignored; copies in
`/Volumes/MediaArchive/shared_dev_temp/fx2-eeprom/`) are recreated read-only with
`MarvinFpgaTool ee-dump FILE` on a freshly replugged unit (op 80 index 2 below, 16 bytes per read; checks
the C2 header, PID, CPUCS record and GUID; docs/reference/fpga-tool.md "ee-dump"). The 510 / 710 are dumped the same
way (none yet). The first dumps (2026-12-17) used op `02 a2 20 02 hi lo` from a throwaway tool; the host
guard refuses that since e3928b9 (at most one write byte to 0xA0-0xAF with op 02).

**700 vs 500 differ in exactly two bytes** [V]: 0x006A (device descriptor PID low byte,
`12`/`13`) and 0x0084 (bMaxPower in the HS config descriptor, `c8` 200 mA / `96` 150 mA).
Everything else is bit-identical; there is no model branch in code.

Tools: `scripts/re/dis8051.py` with entry points listed in
`/private/tmp/.../fx2re` scratch (reassembly script kept in this session's scratch dir).

## 2. Boot and init [V unless noted]

- Reset vector 0x0000 → LJMP 0x0DDB: clear IRAM 0x00-0x7F, SP=0x4B, Keil C51 init-data
  interpreter at 0x0E22 over table 0x15A2 (clears IRAM 0x04-0x07, zeroes 0x17-0x1A = a
  32-bit counter), LJMP main at **0x06AE**.
- main (0x06AE) → init 0x0B2E: **CPUCS = (CPUCS&0xE7)|0x10 = 48 MHz clock** (CLKSPD = 10b; corrected 2026-12-18, was "24 MHz"); **IFCONFIG = 0xDF**
  (IFCLK internal, 48 MHz, output enabled, inverted, ASYNC slave-FIFO mode [Q: bit names;
  effect of 0xDF at boot unclear, I]) — replaced by **0xA3** (internal **30 MHz** IFCLK out,
  normal polarity, **synchronous slave FIFO** [Q]) when streaming starts; UART0 19.2k mode 1
  (0x14CB), SCON1=0x20 (UART1 mode 0 set up but **unused**: the QFN56 has no port C/E pins);
  REVCTL=0x03; PORTACFG=0x80 (**PA7 = FLAGD**); PORTECFG=0x18 (vestigial, no port E on QFN56);
  **OEA=0x02, OEB=0, OED=0** and **PA1 driven 1** (FPGA / analog power off, §9); EP1OUTCFG=EP1INCFG=0xA0 (bulk); EP1 OUT
  armed; I2C interrupt engine enabled (EI2C).
- 0x10A6: reads EEPROM[0x0003..0x0004] (the PID low/high bytes of the C2 header, i.e. the
  **model byte**) into XDATA 0xE034/0xE035 and mirrors them to 0xE06A/0xE06B. No reader of
  0xE06A found [I: vestigial or driver-visible somehow].
- 0x0003 (applies the idle endpoint config, see §5): EP2CFG=0xA2 (bulk OUT 512 double),
  EP4/6/8 disabled, all EPxFIFOCFG=0 (CPU-manual), FIFORESET, **PD2=0, PA3=1**; AUTOPTRSETUP=0x07.
- USBIE=0x3D (SUDAV, SUTOK, SUSPEND, USBRESET, HISPEED; SOF IRQ disabled), INTSETUP|=0x09
  (INT2/INT4 autovectoring), then: **if RENUM==0: disconnect with RENUM set** (0x1365:
  USBCS |= 0x0A = RENUM|DISCON, ~0.45 s delay, clear USBIRQ/EPIRQ/EXIF.4, USBCS &= 0xF7).
  **The firmware re-enumerates under 8051 control and RENUM stays 1; no code path ever clears
  RENUM** (grep: USBCS is only ever ORed 0x0A/0x08/0x01, ANDed 0xF7/0xFE) [V]. If no SETUP
  arrives within ~0.75 s (32-bit spin loop 0x0715 against 0x00049240), it disconnects and
  retries [V,I] — on a real host the first enumeration SETUP wins.
- INT2 jump table at 0x0C00 (LJMP + pad, 4-byte stride, indexed by INT2IVEC<<2) [V]:
  SUDAV→0x14E9 (sets flag, main loop handles SETUP), EP0ACK→0x1546 (disabled, USBIE.6=0),
  SOF→0x1530 (RETI), SUSPEND→0x1501 (flag; main loop polls WAKEUPCS and PCON-idles, sends
  SIGRSUME only if remote-wakeup-enabled bit 0x20.0), **USBRESET→0x122E**, **HISPEED→0x11F1**,
  all endpoint/FIFO sources → RETI stubs. INT4 table at 0x0C80+, all RETI. I2C ISR vector
  0x004B → 0x05A6 (state machine, §7). Resume vector 0x0033 → 0x004E (clears EICON.RESI).
- USBRESET/HISPEED ISRs switch the "current config" pointer and patch a descriptor byte so
  the other-speed config is served as type 7: USBRESET sets current=FS config 0x0120 (type byte
  at 0x0121 := 02) and 0x007C+1 := 07; HISPEED (if USBCS.7 HSM) sets current=0x007C (+1 := 02)
  and 0x0121 := 07 [V].

## 3. Descriptors [V]

- Device @0x0060: USB 2.00, class/sub/proto FF, max EP0 packet 64, VID 0x2304, PID 0x0212/0x0213,
  bcdDevice 0, iManufacturer 1, iProduct 2, no serial, 1 config.
- Qualifier @0x0072 (10 bytes).
- HS config @0x007C, total length 0xA4, 1 interface (class FF), bus-powered, bMaxPower
  c8/96; alt 0 = 3 EPs (01 OUT, 81 IN, 02 OUT), alt 1 = 6 EPs (+84, 06, 88), alt 2 = 4 EPs
  (01, 81, 02, 06), alt 3 = 4 EPs (01, 81, **82 IN, 86 IN**) — all bulk 512.
- FS config @0x0120, total 0x20, alt 0 only, EP 01/81 at 64 bytes (total 0x20 = config 9 + interface 9 + two endpoints 14; corrected 2026-12-18, was "01/81/02").
- Strings @0x0140: 0 = 0x0409; 1 = "Pinnacle Systems, Inc."; 2 = "Pinnacle High Speed USB Device".

## 4. EP0: what the firmware answers [V]

`SetupCommand` 0x0800 reads **only SETUPDAT1 (bRequest)** and dispatches through a 3-byte-stride
table at 0x0807 (`[handler_hi, handler_lo, key]`, terminator `[00 00 hi lo]` = default) via the
thunk at 0x0D25. Handled bRequests, **regardless of bmRequestType** (the type byte is checked
only inside handlers): 0x00 GET_STATUS→0x08BD, 0x01 CLEAR_FEATURE→0x0960, 0x03
SET_FEATURE→0x09F0, 0x06 GET_DESCRIPTOR→0x0823, 0x08 GET_CONFIG→0x08B8, 0x09
SET_CONFIG→0x08B3, 0x0A GET_INTERFACE→0x08A9, 0x0B SET_INTERFACE→0x08AE.

**Default handler 0x0A5C = `EP0CS |= 1` (STALL)** — every vendor/class request that *reaches the
firmware* (0xA2, 0xA8, …, both directions) is STALLed. **Vendor-type 0xA0 never reaches it**
(corrected 2026-12-18): with RENUM = 1 the EZ-USB core still answers 0xA0 itself, with no SUDAV
interrupt [T Table 2-2: "0xA0 (Firmware Load) — Upload / Download on-chip RAM", every other
request → SUDAV; T §3.8 note: "always handled by the EZ-USB, regardless of the state of the RENUM
bit"]. So the vendor firmware's dispatcher cannot block it. The observed "0xA0 returns garbage"
(CPUCS read 0xf4 / 0xdf, 0x0000 changing between calls, own-bitstreams-plan.md) is the core
answering while the 8051 *runs*: RAM up/download is only defined while the 8051 is held in reset
[T §2.3.11], and the host never set CPUCS = 1 first. The earlier note here ("the firmware STALLs
it; bytes from the reading software's own buffer") was wrong — a STALL would have failed the
transfer, not returned data. See §11.

- GET_DESCRIPTOR types: 1 device (ptr IRAM 0x0a/0x0b), 2 current config (0x0c/0x0d, switched by
  the reset ISRs), 3 string (walker 0x13C0 over 0x0140), 6 qualifier, 7 other-speed; served via
  SUDPTR. All other types → STALL.
- SET_CONFIG (0x1591): stores wValueL, alt := 0xFF, re-applies the idle endpoint config
  (sub_0003). No value validation. GET_CONFIG (0x155C) arms 4 bytes but **never writes
  EP0BUF[0]** — it re-enters the shared tail at 0x155C and skips the buffer write that lives at
  0x1556 (the disabled EP0ACK ISR entry); a compiler-dedup bug, replies a stale byte [V,I].
- GET_STATUS/feature bits use the EP-number table at 0x0036 to reach the right EPxCS stall bit
  and TOGCTL; CLEAR/SET_FEATURE(ENDPOINT_HALT) also resets data toggles (TOGCTL R) [V].
- SET_INTERFACE: see §5. A vendor OUT with bRequest=0x0B would run the SET_INTERFACE handler
  (dispatch ignores bmRequestType) — harmless, alt is bounded 0..3 [V].

## 5. Alt settings → FX2 configuration [V]

SET_INTERFACE (0x1174): if wValueL == current alt, done; else 0→sub_0003, 1→0x0A70,
2→0x0D4B, 3→0x0E67; other values accepted without STALL but change nothing (flag cleared at
0x11A3, alt not stored). The new alt is stored in IRAM 0x16, then 0x1134 resets data toggles
of EP1OUT/1IN/2/4/6/8. The current alt gates the main-loop poller 0x1300: EP1 config channel
always; **EP2→FPGA loader only in alt 0**; FPGA register-8 poll only in alt 2.

| | alt 0 (0x0003) | alt 1 (0x0A70) | alt 2 (0x0D4B) | alt 3 (0x0E67) |
|---|---|---|---|---|
| EP2CFG | A2 (OUT 512 dbl) | A2 | A0 (OUT 512 **quad**) | E0 (IN 512 quad) |
| EP4CFG | 0 | E0 (IN) | 0 | 0 |
| EP6CFG | 0 | A2 (OUT) | A0 (OUT quad) | E0 (IN quad) |
| EP8CFG | 0 | E0 (IN) | 0 | 0 |
| EP2/6 FIFOCFG | 0 (manual) | 0x30 = AUTOOUT+OEP1 | 0x30 | 0x48 = AUTOIN+INFM1 |
| EP4/8 FIFOCFG | 0 | 0x48 | 0 | 0 |
| EP4/8 AUTOINLEN | – | 512 | – | EP2/6 = 512 |
| PINFLAGSAB | (untouched) | 0xD8 | 0x00 | 0x00 |
| PINFLAGSCD | (untouched) | 0xFA | 0x80 | 0x00 |
| FIFOPINPOLAR | (untouched) | 0x3D | 0x3F | 0x3F |
| FIFORESET + OUTPKTEND skips | reset only | 2×EP2, 2×EP6 | 4×EP2, 4×EP6 | reset only |
| ports at end | PD2=0, PA3=1 | PD2=0→PA3=0→PD3=1→PD2=1 | PD2=0, PD3=1, PA3=0 | PD3=1, PD2=0, PA3=0 |

**Buffer arithmetic is silicon, and the layout cannot be renegotiated** [Q + V]: the endpoint RAM is
a fixed 4 KB = eight 512-byte buffers; **EP4 and EP8 are double-buffered only**, EP2 and EP6 can be
double, triple or quad (datasheet Figure 5, 12 configurations). So alt 1 does use the whole 4 KB —
EP2 OUT 1 KB + EP6 OUT 1 KB + EP4 IN 1 KB + EP8 IN 1 KB — and its IN side can never exceed 2 KB; alts
2/3 move all 4 KB into EP2+EP6 quad (OUT / IN). `EPxCFG` and the FIFO flag registers are written **only**
by these four routines (EP2CFG at 0x0007/0x0A73/0x0D4E/0x0E85; PINFLAGS only in alts 1-3; FIFORESET
0xE604 only by op 08, which changes no size) — no opcode and no other EP0 request reconfigures them.
**Silicon options, corrected 2026-12-18 against [T] Figure 1-17 / §15.6.3** (the earlier text here said
"no single-endpoint 4 KB mode" and "1024 x 2 holds two 512 packets per slot"; both wrong). The 12
configurations: 1 EP2/4/6/8 512x2 · 2 EP2 512x2, EP4 512x2, EP6 512x4 · 3 EP2 512x2, EP4 512x2, EP6
1024x2 · 4 EP2 512x4, EP6 512x2, EP8 512x2 · 5 EP2 512x4, EP6 512x4 (= alts 2/3) · 6 EP2 512x4, EP6
1024x2 · 7 EP2 1024x2, EP6 512x2, EP8 512x2 · 8 EP2 1024x2, EP6 512x4 · 9 EP2 1024x2, EP6 1024x2 ·
10 EP2 512x3, EP6 512x3, EP8 512x2 · 11 EP2 1024x3, EP8 512x2 · **12 EP2 1024x4 — all 4 KB in one
endpoint**. EP4/EP8 are 512 only ("Endpoints 4 and 8 can only be 512 bytes", §15.6.3). `EPxCFG`: b7
VALID, b6 DIR (1 = IN), b5:b4 TYPE (01 iso, 10 bulk, 11 interrupt), **b3 SIZE (0 = 512, 1 = 1024)**,
b2 0, b1:b0 BUF (00 quad, 10 double, 11 triple). The vendor always writes SIZE = 0 (A2/A0/E0/E2).
**But a buffer holds one packet** (quantum FIFOs: data is committed "in USB-size packets"; the SIZE
"must match the wMaxPacketSize value in the endpoint descriptor"; AUTOINLEN makes the endpoint
"appear to be" that packet size — [T] §1.18, §15.6.4 AUTOIN). A high-speed **bulk** packet is at most
512 bytes (USB 2.0), so a 1024-byte buffer used for bulk carries one 512-byte packet and wastes half:
for bulk, usable data = 512 x (number of buffers). Hence **for bulk the 1024 columns are worse, not
equal**: EP2 1024x4 (column 12) holds 4 x 512 = 2 KB of data, the same as EP2 512x4 in half the RAM;
1024x2 holds 1 KB. The bulk maximum stays 8 packets = 4 KB over two quad-512 endpoints (column 5 —
what alts 2/3 already use). The 1024 columns pay off only with 1024-byte packets, i.e. **high-speed
interrupt or isochronous** endpoints (1-1024 bytes, [T] Table 8-1), up to 3 per microframe = 24.6 MB/s):
column 12 as a 1024-byte interrupt IN endpoint would be 4 KB in one endpoint with bus retries kept
(interrupt, unlike iso, retries) [I: host-controller support for high-bandwidth interrupt to be
checked on macOS/Windows/Android]. All of this needs our own FX2 firmware (§11).

**PRST# override — the one thing the host can change by itself** [V]: `SETB PD2` occurs exactly once
in the image, in the alt-1 handler (0x0B2B); every other path clears PD2 (0x0005 idle/SET_CONFIG,
0x0DD4 alt 2, 0x0EE8 alt 3, 0x11D2 `0c 01`, 0x13F5 `0c 00`, 0x1305 boot one-shot), and ops 03/04 never
touch it. But **op 01 with a8=0x10 and n ≥ 2 writes the whole port-D latch from buf[4]** (0x0228-0x022C; checked 2026-12-17: `MOV A,#2; SETB C; SUBB A,R7; JNC skip` jumps past the write for n ≤ 1),
PD2 included, so the host can raise PRST# in any alt — but only *after* switching to it, because every
alt handler re-clears PD2 when it runs (0x0B25 alt 1, 0x0DD4 alt 2, 0x0EE8 alt 3) and so does
SET_CONFIG (0x0005); a SET_INTERFACE to the alt already current is a no-op (0x1174) and keeps it. Once
raised it survives everything that only touches port D bit-wise (ops 03/04/05, the FPGA loader), and
is dropped by the next real alt change, SET_CONFIG or `0c 0x`. Conditions:
OED bit 2 must be set (i.e. after the standard `0c 01`, OED=0x7F; at boot OED=0 and the write only
moves the latch); in alt 2 the reg-8 poll (0x078F) keeps the I2C engine busy, so op 01 may once in a
while answer "no reply" — retry. **The same byte drives PD0 (SAA7113 CE), PD1 (ADV7170 reset), PD3 (codec
reset), PD4/PD5 (DCLK/DATA0) and PD6 (nCONFIG)** — always read-modify-write (ops 03/04 echo IOD in
their reply) and never clear bit 6, or the FPGA is reconfigured mid-stream. This is what makes
"1394 alive in alt 2/3" possible: 4 KB quad OUT (alt 2) or quad IN (alt 3) with the FW3226 running.

**Status of the PRST# override: mechanism verified, mapping measured, effect untested** [V, 2026-12-17]. Verified
in code: the raw IOD write (0x0228-0x022C, taken for `n >= 2`), PD2 = IOD bit 2 (bit address
0xB2), the single whole-byte IOD write in the image, the re-clears (0x0005/0x0B25/0x0DD4/0x0EE8/0x11D2/
0x13F5), OED gating (0x7F after `0c 01`). **Mapping measured** (owner, 2026-12-17, "U3 7 PRSTN measured"): continuity between **FX2 PD2/FD10 =
QFN56 pin 47** (datasheet Figure 10: 44 PD0, 45 PD1, 46 WAKEUP, 47 PD2, 48 PD3, 49 PD4, 50 PD5,
51 PD6, 52 PD7, 53 CLKOUT) and **U3 (FW3226) pin 7 `PCI_PRSTN`** (6 = INTA#, 8 = GNT#, 9 = REQ#,
10 = PME#, 11 = PCLK [fw322-07-pinout.md:31]). A shared net gives two conclusions. (1) The reset is
**not routed through the FPGA**: a pass-through would have been two nets (pad in, pad out) and would
not have rung. A series resistor pack still reads as continuity (U3 pins 1-10 "go north to the
resistor" [board-nets-700usb.md]), and an FPGA pad may still be a *tap* on the same net — E1 with the
pin monitor checks that, and if a tap exists **no image of ours may drive that pad** (contention with
the FX2 output driver). (2) The FX2 is the driver: after `0c 01` it drives PD2 as an output (OED bit
2), and PRST# is released only in alt 1, which would be impossible if the FPGA drove the same net.
The pinout doc's "FPGA drives RST#" describes an FPGA host on a board of its own, not this wiring. **Needs one hardware run:** link up (LPS / linkEnable / self-ID) while the FX2 is
in alt 2/3, the FW3226's fresh PCI/OHCI init in that state, and that a mid-session PRST# release does
not disturb the 1394 bus or the FPGA's FIFO logic (the vendor never does it; our images gate streams on
PA3, not PRST#). Safe recipe: read-modify-write with **op 03 and an id other than 4a/54/f0/f2 — a pure
read that toggles nothing and replies `03 <IOD>` (2 bytes, 0x033D-0x034C)** — then write bits
`IOD | 0x04`, read back, and expect the same value. **Always send the full 5-byte packet** to the
0x10 pseudo-device: the IOD data byte is read from offset 4, and a short packet would pick up an
unintended byte instead (PD6 = 0 wipes the FPGA).

FIFOCFG/FIFO flag decode [Q bit names, V values]: 0x30 = OEP1|AUTOOUT, 0x48 = INFM1|AUTOIN,
WORDWIDE=0 (8-bit FD bus on PB). PINFLAGS nibbles (low = FLAGA, high = FLAGB; 0x80 in
PINFLAGSCD: FLAGD=0x8, FLAGC=0x0): 1000=EP2 EF … 1011=EP8 EF, 1100=EP2 FF … 1111=EP8 FF,
0x0 = default/dynamic. So alt 1 fixed flags: **FLAGA=EP2 EF, FLAGB=EP4 FF, FLAGC=EP6 EF,
FLAGD=EP8 FF** [V table + Q encoding]; alt 2: A/B/C dynamic (PF/FF/EF of the FIFOADR-selected
FIFO), D=EP2 EF; alt 3: all dynamic [V values, I on the default-0 meaning]. FIFOPINPOLAR bits
[Q]: 5=PKTEND, 4=SLOE, 3=SLRD, 2=SLWR, 1=EF, 0=FF (1 = active-high [Q TRM]): alt 1 (0x3D) =
SLRD/SLWR/SLOE/FF/PKTEND active-high, EF active-low (corrected 2026-12-17: bit 5 is set, so PKTEND is
active-high; earlier text said active-low); alt 2/3 = all six active-high. Before the first alt 1/2/3
after a cold start FIFOPINPOLAR has its reset value 0 (all active-low).

**Buffering ceiling** [Q datasheet, V for what the vendor uses]: the FX2LP has 4 KB of
endpoint RAM total (8 × 512) for EP2/4/6/8 — no firmware can buffer more than that. For a
high-speed **bulk** endpoint (packet size capped at 512) the per-endpoint maximum is
**4 packets x 512 = 2 KB of data** (512-quad, or 1024-quad at half efficiency), which is exactly what
the vendor's alt 2/3 give EP2 and EP6. The 1024-byte buffer options only pay off for high-speed
interrupt or isochronous (1024-byte packets, see above). So the "FX2
buffers ~2 KB" note in `fpga-pinout-re.md` is the hard per-stream limit under bulk; 4 KB can
only be had by using **both** EP2 and EP6 for one stream (the FPGA toggles FIFOADR, the host
reads 0x82 and 0x86 and reinterleaves) — possible under the vendor firmware as-is with our own
bitstream, since alt 3 already enables both as quad AUTOIN.

## 6. The EP1 config channel [V]

Polled from the main loop (0x01B2, no EP1 interrupt): if EP1 OUT has a packet whose first byte
is nonzero, dispatch via the thunk 0x0D25 over the table at 0x01D9 (same 3-byte format).
Every reply starts with the opcode; the reply length is armed via EP1INBC. After a command the
opcode byte in EP1OUTBUF is cleared and EP1 OUT is re-armed on a later poll. **Ops 01-03 send
no reply at all (EP1 IN NAKs) if the I2C engine is busy or a lock flag is set** — the host must
retry; **unknown opcodes also get no reply**.

| op | handler | request | reply |
|---|---|---|---|
| 01 | 0x0207 | `01 a8 n sub data…` I2C write, 7-bit `a8>>1`, n bytes from buf[3..] (sub first). **a8=0x10: pseudo-device — writes the whole IOD latch from buf[4] (not an I2C transfer; takes it when `n ≥ 2` (n ≤ 1 skips the write), buf[3] is don't-care; always send the full 5-byte packet)** — see §5 "PRST# override" | I2C: `01 01 08` ok / `01 00 st`; 0x10 branch arms 3 bytes but writes only [0]=01, [1]=01 (byte 2 stale) |
| 02 | 0x0277 | `02 a8 nr nw sub[nw]` I2C: write nw bytes, no STOP, repeated-start read nr bytes | `02 01 <nr bytes>` / `02 00 st` |
| 03 | 0x030E | assert reset: 4a→PD0=0, 54→PD1=0, f0→PA3=1, f2→PD3=0; **any other id toggles nothing — a pure read of the port-D latch** (0x0319-0x033C) | `03 <IOD>` (2 bytes) |
| 04 | 0x034F | release: 4a→PD0=1, 54→PD1=1, f0→PA3=0 (alt 0 only), f2→PD3=1; no busy gate, always replies | `04 <IOD>` |
| 05 | 0x03CE | FPGA config start: PD6 low ~17 µs, high, wait for PD7 high (≤255 polls) | `05 01` iff PD7 high |
| 06 | 0x03FD | FPGA design running check | `06 01` iff PA0 high |
| 07 | 0x0389 | high-speed probe | `07 01` iff USBCS.7 (HSM) |
| 08 | 0x03A7 | FIFORESET all FIFOs (0x0BD2) | `08` (1 byte) |
| 09 | 0x0419 | copy 9 bytes XDATA 0xE000→EP1INBUF via autopointers | `09` + 8 bytes from 0xE001-0xE008 |
| 0c | 0x043F | buf[1]==0 → 0x13EB (in this order): IFCONFIG=0xDF; PD2/PD0/PD1/PD3 low, PA3 **high** (SETB, corrected 2026-12-18); OEA=0x02, OEB=0, **OED=0** (all PD pins hi-Z); PA1=1 (**power off**). buf[1]!=0 → 0x11B3: **IFCONFIG=0xA3, OEA=0x8A, OED=0x7F**, PD2=0, PA3=1, PD0/1/3=0, PA1=0 (**FPGA / analog power on**, §9), PD4/5/6=0, **EZUSB_Delay(250) = 250 ms** (0x10EE, R6:R7 = 0x00FA; corrected 2026-12-18, was "~150 ms"; the op measured 253 ms), then PA3=0, PD0=1, PD1=1 | `0c 01` (2 bytes) |
| 80 | 0x045E | `80 idx 08`: read 8 bytes from the **boot EEPROM** (I2C 7-bit 0x51): idx 0 → word 0x1FF8, idx 1 → 0x1FF0, idx 3 → **0x1FE8 (the 1394 GUID)**, idx 2 → word `buf[2]*256+buf[3]`, count buf[4]; into EP1INBUF+4 (index 2 at 0x04BE; all through 0x1000: START, 0xA2 and the 2 address bytes at 0x0F6A, clocked out whether or not they are ACKed (it tests only BERR, I2CS bit 2, at 0x0F8E / 0x0FB2, never ACK, bit 1; no STOP, returns C = 1; a STOP only on a bus error, after at most A2 + hi + lo, R5 = 2 at 0x1029), then the read: repeated START + 0xA3 at 0x1299 (a NACK of 0xA3: the ISR 0x05A6 sets state 7 with no STOP), data at 0x1460; up to 50 tries, each with a fresh START (0x0056 only clears 0x47 and re-enables interrupts), so a busy or absent EEPROM gives st = 0 and leaves the bus without a STOP; never a data byte, never a write cycle. Corrected 2026-12-19 by the Fable review, which read "no STOP on ACK" here as wrong) | 20 bytes: `80 idx st 00 <data>` (st 1 = I2C status 8; the length is fixed at 0x14, so at most 16 data bytes come back: the host guard allows idx 2 only with count 1..16 inside 0x0000-0x1FFF; `ee-dump` uses it) |
| 81 | 0x04F2 | **EEPROM WRITE** (see §12 hazard): same word-address scheme, data = up to 32 bytes from the packet (idx 2: buf[4] bytes from buf[5..]) staged at 0xE00B+ | `81 idx st` (3 bytes) |
| e0 | 0x03B8 | echo | `e0 <buf[1]>` |
| f8 | 0x0581 | version | `f8 65` |
| other | 0x0591 | — | no reply |

## 7. The I2C engine [V]

Runtime I2C = **100 kHz** (I2CTL never written) [V by absence; the 0x41 boot bit applies only
to the boot loader). Two layers: polled primitives (0x0F6A write, 0x1299 read-start, 0x1460/
0x1484 wait-for-status) and the interrupt-driven state machine (ISR 0x05A6, state in IRAM
0x47) that copies bytes between I2DAT and a generic Keil pointer (space:hi:lo in IRAM
0x43/44/45, index 0x46, count 0x42). 0xE009/0xE00A are the "current sub-address / device"
shadow cells. Bus devices: SAA7113 0x4a, ADV7170 0x54, **FPGA register block 0xF0** (7-bit
0x78), **boot EEPROM 0xA2** (7-bit 0x51), plus the 0x10 pseudo-device.

In alt 2, sub_078F (from the main poller) reads 12 bytes of FPGA register block (sub 8) from
the 0x78 slave into XDATA 0xE02C-0xE037 every ≥10 USB frames (gated on PA3==0 and I2C idle),
then 0x07C2 copies 0xE02B+n → 0xE00+n so that 0xE001-0xE00C mirror FPGA reg 8 bytes 1-12 —
that is the data op 09 returns [V]. Status 6/7 (bus error) resets the engine (0x0056).

## 8. The FPGA loader (alt 0) [V]

The QFN56 has no port E, so unlike the Deluxe (UART1 shift) the 500/700 loader is a **PD4/PD5
bit-bang** in sub_1055, called from the poller whenever alt==0: while EP2CS.2 (busy) is clear,
take EP2BCH/L (up to 512), set AUTOPTR1 = 0xF000 (EP2 FIFO), and shift every byte **LSB-first**
to **PD5 = DATA0**, strobing **PD4 = DCLK** high after each bit (13 machine cycles/bit ≈
**0.9 Mbit/s ≈ 115 KB/s**, ~0.7 s for the 78,422-byte vendor `.rbf` [I]); then
`OUTPKTEND = 0x82` to re-arm the buffer, repeat.

Config pins [V firmware, I net names]: **PD6 = nCONFIG** (op 05 pulse; QFN56 pin 51),
**PD7 = nSTATUS** (op 05 waits for it high), **PA0 = CONF_DONE** (op 06), **PD4 = DCLK,
PD5 = DATA0**. Board-nets traces near FX2 pins 49-52 are consistent [board-nets-700usb.md].
**OED=0 at boot, so none of these are driven until the `0c 01` power-up command sets
OED=0x7F** — that is why skipping the vendor bring-up breaks the bitstream load (§10).

## 9. Port pins and hardware safety [V unless noted]

| Pin | boot (OED=0, latch) | after `0c 01` (0x11B3) | alt 1 | alt 2/3 | opcodes |
|---|---|---|---|---|---|
| PA1 | out, 1 (**power off**) | out, **0** (**power on**) | 0 | 0 | only 0c 00 restores 1 — **the FPGA / analog power enable, active low** (correction below) |
| PA3 | 1 (FPGA I2C-block reset asserted) | 1 → 0 after delay | 0 | 0 | 03 f0 asserts, 04 f0 releases (alt 0 only) |
| PA0 | in (CONF_DONE) | in | in | in | 06 reads |
| PD0 | 0 (hi-Z) | 0 → **1** after delay (SAA7113 CE released [I]) | 1 | 1 | 03/04 4a |
| PD1 | 0 (hi-Z) | 0 → 1 after delay (ADV7170 reset [I]) | 1 | 1 | 03/04 54 |
| PD2 | 0 | 0 (FW3226 PRST# asserted, **mapping measured**: FX2 pin 47 ↔ U3 pin 7) | **1** (released) | 0 | no opcode (op 01 a8=0x10 writes the whole latch, see §5); 0x1305 one-shot clears at boot |
| PD3 | 0 (hi-Z) | 0 → stays 0 (codec reset asserted [I]) | **1** | 1 | 03/04 f2 |
| PD4/PD5 | 0 (hi-Z) | 0 (driven; DCLK/DATA0 idle) | out | out | loader |
| PD6 | 0 (hi-Z) | 0 (nCONFIG asserted) | out | out | 05 pulses |
| PD7 | in (nSTATUS) | in | in | in | 05 polls |

**Correction (2026-12-18, hardware A/B on the 700 in one plug cycle):** PA1 is **not an LED output** (as
board-unknowns.md and our firmware 0.3 had it) but the **power enable of the FPGA and the analog section,
active low**: PA1 = 0 -> powered. The front LED only shows that rail, so it is not separately controllable on
the 700. With PA1 = 1 (vendor boot state) nSTATUS stays low and no load works; a PWM on PA1 (our 0.3 LED
engine) browned out the FPGA (CONF_DONE dropped, nSTATUS low). `0c 01` = power-up (with nCONFIG held low
across the 250 ms settle), `0c 00` = power-down (outputs hi-Z, IFCLK off, then PA1 = 1). Assumed the same
on the 500 / 510 / 710 (unmeasured). Our firmware's POWER op replays both (fx2-own-firmware.md §5a).

Rules to keep for a replacement firmware: after power-up, SAA7113 CE (PD0) and the codec
reset (PD3) must be released (high) once, PD2 high only for DV/OHCI streaming (alt 1),
PA3 high keeps the FPGA capture block in reset. PA1 switches the FPGA / analog power (never PWM it).
PD1/PD2/PD4/PD5/PD6 and the reset/CE pins are FX2 outputs to other chips; **PD7 and PA0 are inputs driven by the FPGA**. `0c 00`
returns all of port D to hi-Z; do that before long idle or the FPGA floats unconfigured [I].

## 10. Explaining the documented oddities [V unless noted]

- **"EP 0x02 accepts 2 writes then NAKs unless the config channel was brought up"** and
  **"05/06 not ready"**: after `SET_CONFIG`, alt stays 0xFF, so the poller never drains EP2 —
  its two double buffers fill and NAK. And with OED=0 (never touched until `0c 01`), PD4-PD6
  are hi-Z: no bitstream reaches the FPGA, nSTATUS stays low, so 05/06 answer "not ready".
  The vendor bring-up's `0c 01` (recorded with a 1249 ms driver wait ≈ the ~150 ms firmware
  delay plus settling) is the actual gate; the SAA7113 writes in the same sequence are
  irrelevant to it [I].
- **09 reply length**: this firmware arms 9 bytes (0x0419-0x043D), not 13; the driver's
  13-byte read (docs/analog) gets a short transfer. The 8 data bytes are FPGA I2C reg 8
  bytes 1-8, refreshed in alt 2 only.
- **`80 idx 08`**: 20-byte reply because EP1INBC is always armed with 0x14; data sits at
  offset 4. idx 3 = EEPROM 0x1FE8 = the 1394 GUID (matches `pinnacle_device.c`, CR family).
- **GET_CONFIG** replies a stale EP0BUF byte (§4 bug).
- EP 0x02 is the OHCI command channel in alt 1 (AUTOOUT to the FIFO, FPGA consumes) and the
  analog command channel in alt 2 [I].

## 11. Replacement FX2 firmware

**Corrected 2026-12-18: it can be loaded from the host, into RAM only, with the boot EEPROM untouched.**
The earlier conclusion ("cannot be loaded from the host") rested on three arguments. Against the TRM
and AN50963, two are wrong and the third does not apply:

1. *"RENUM stays 1 and the firmware STALLs every non-standard request, 0xA0 included."* RENUM = 1 is
   true (§2), but the core answers vendor 0xA0 itself, so the firmware never sees it: [T] Table 2-2
   (RENUM = 1) lists 0xA0 as "Upload / Download on-chip RAM" by the EZ-USB, with no SUDAV interrupt;
   [T] §2.3.11: RAM download/upload "are active whether RENUM=0 or RENUM=1"; [T] §3.8 note: "always
   handled by the EZ-USB, regardless of the state of the RENUM bit"; [AN] §"0xA0 vendor request": "may
   be used even after ReNumeration". The STALL default at 0x0A5C (§4) never runs for it.
2. *"Only serviced while the 8051 is held in reset, and no host-reachable path holds it in reset."*
   The **host** puts the 8051 into reset, using 0xA0 itself: [T] §7.4 "The USB host may reset the CPU
   at any time by downloading the value 0x01 to the CPUCS register"; [T] §3.8 "The CPUCS register (at
   0xE600) is the only EZ-USB register that can be written using the Firmware Download command"
   (only CPUCS.0 = 8051RES, [T] §7.3.1); [AN]: "The USB Host can write to this bit through the 0xA0
   vendor request". The firmware cannot stop this (CPUCS.0 is read-only to it, [T] §7.3).
3. *"DISCON = 1 during the C2 load closes the boot window."* True, but irrelevant: this route is used
   on the enumerated, running device, not in the boot window.

**Procedure** (the standard fxload / CyConsole sequence, [T] §3.8, [AN]): 0xA0 OUT write `01` to
0xE600 (8051 in reset) → 0xA0 OUT the image into 0x0000-0x3FFF (and/or 0xE000-0xE1FF), any length per
transfer, wValue = address → 0xA0 OUT `00` to 0xE600 (8051 runs from 0x0000). It is what the core
already does for the MovieBox Deluxe (`pinnacle_ensure_fx2`, `src/core/pinnacle_fx2.c`), and the Deluxe
GUID read (0xA0 upload, wValue 0x78+i, docs/reference/hardware.md, verified on hardware) is consistent with the
core answering 0xA0 under a running renumerated firmware. Reads (0xC0/0xA0) must start on an even address.

**What survives the CPU reset** ([T] §7.4, Table 7-1): endpoint configuration, function address,
**RENUM (stays 1)**, data toggles and stall bits, and **"the I/O ports retain their configurations and
values"** — so PD6/nCONFIG, OED and the FPGA's configuration stay as they were: an FPGA image loaded
through the vendor firmware keeps running across the swap. USB interrupt enables are cleared, pending
requests stay pending. The new firmware owns EP0 from its first instruction (RENUM = 1). With
byte-identical descriptors it **need not re-enumerate**: the host's handle stays valid and the new code
just answers (the chosen design, handoff-2026-12-17.md §8.7); with other descriptors it must re-enumerate
(DISCON pulse). Either way it must keep the port state without glitching PD6 (§9).

**Nothing is written to the EEPROM:** a power cycle (or the reset button / replug) boots the vendor
image again from the EEPROM. The 8051 code RAM is 16 KB (0x0000-0x3FFF); the vendor image is 5.6 KB.

**Status: tested on hardware 2026-12-18 (below).** First hardware check (read-only, reversible):
CPUCS := 1, upload 0x0000-0x15CC with 0xC0/0xA0 and compare it with `ee700.bin` (the C2 records),
CPUCS := 0 (the vendor firmware resumes from 0x0000 with RAM, SFRs and port latches as they were; if it
misbehaves, replug). A byte-exact match proves the route.

**Measured 2026-12-18 (700 and 500, `MarvinFpgaTool fx2-verify` / `fx2-dump`, raw output in
`build/hw-tests-2026-12-18/02-*`):** the route works on both boxes. 0x0000-0x15CC read back over 0xA0
with the 8051 held: **5581 bytes, exactly one differs on each box: 0x0121 = 07** (image 02; the HISPEED
handler's patch, §2, as expected for a high-speed link); 0x007D equals the image (02). Everything above
0x15CC is unwritten power-up RAM (~10.5 k non-zero bytes, different on the two boxes); nothing else of
the code range is changed at run time. **After CPUCS = 0 the vendor firmware drops off the bus and
re-enumerates** on its own (the open handle gets LIBUSB_ERROR_IO / NO_DEVICE on the next `f8`; within
~3 s the unit is listed again under the same id and answers `f8 65`, no replug needed). Likely cause
(inference): the restarted init finds RENUM = 1, skips the first DISCON, then waits ~0.75 s for a SETUP
that never comes on an already-configured device and takes its "disconnect and retry" path (§2). So
`fx2-verify` exits 4 ("no f8 answer after") although the route is fine; a loaded FPGA image is lost.
Our firmware does not do this: its takeover keeps the handle (fx2-own-firmware.md §14).

**What it would open** (owner, 2026-12-18: try it first, then use it if it works — plan in
handoff-2026-12-17.md §8.7, which keeps the vendor descriptors): PRST# in alt 3 / alt 2, a free endpoint layout if one re-enumerates (any of the 12 configurations in §5; e.g. capture
IN on EP2+EP6 quad with a command OUT elsewhere, PRST# under our control in any layout, no alt-1
2 x 1 KB IN limit), 48 MHz IFCLK (the 30 MB/s IFCLK ceiling goes; USB HS bulk then limits, ~40+ MB/s
[I]), GPIF, interrupt/iso endpoints with 1024-byte packets, a faster FPGA loader. Costs: we write and
maintain 8051 firmware (sdcc / fx2lib), and every session does the RAM load after enumeration.

## 12. Hazards for our software [V]

- **op 81 writes the boot EEPROM** (word address + up to 32 data bytes, via the interrupt I2C
  engine to 7-bit 0x51) — never send `81 xx …`. A page write wraps inside a 32-byte page, but
  any write can brick the boot image.
- **op 01 with a8 = 0xA2** is a raw I2C write to the same EEPROM — equally forbidden. Same for
  op 01 to any address you do not intend (the FPGA block at 0xF0, SAA7113, ADV7170 are fine).
- op 80 (EEPROM read) sends only the 2-byte word address with no data byte, so it cannot start
  a write cycle [I: 24LC64 write requires ≥1 data byte] — safe to use.
- Unknown opcodes and ops 01-03 while the I2C engine is busy produce **no reply** (EP1 IN
  NAKs); the EP1 OUT is re-armed, so retry rather than treat as an error.
- A wedged I2C bus (SDA stuck low, e.g. a mid-transaction FPGA) makes the polled primitives
  (0x0F6A DONE-wait) spin forever — device dead until replug. Acceptable risk; our FPGA
  designs must not hold SDA.
- The firmware re-disconnects (~0.45 s) while waiting for the first SETUP after boot; a
  replug storm is normal during the first second. The device is electrically absent for the
  first ~0.6 s after power-on (DISCON=1 in the EEPROM config byte, see §1).
- **A RAM-loaded FX2 firmware of ours (§11) is an I2C master on the EEPROM's bus**: it must never
  address 7-bit 0x50-0x57 with a write (a read random-address with no data byte is safe, as op 80),
  and must not offer a host I2C path without the same filter. Its RAM load itself is harmless (power
  cycle restores the vendor image); only an EEPROM write can brick. Always CPUCS := 1 before any 0xA0
  RAM write — writing code RAM under a running 8051 is undefined ([T] §2.3.11).
- **Our own FPGA bitstreams must never master the I2C bus** [V board nets]: the FPGA's I2C
  pins (142 = SCL, 143 = SDA) sit on the same open-drain bus as the boot EEPROM (24LC64 at
  0x51, pull-ups RN4). In the vendor bitstream SCL is an *input* because the FX2 is the only
  master. A design that drives pin 142 can clock the bus and address 0x51 — i.e. a bug in one
  of our bitstreams could overwrite the boot EEPROM and brick the device (chip-clip
  recovery). Rule: SCL is input-only, never address 0x51 from the FPGA. Verified in our own tree:
  `fpga/common/i2c_slave.v:3` ("SCL is an input only") and `fpga/common/marvin700_pins.qsf:69`
  pin pad 142 `INPUT ONLY, never drive` (measured: pad 142 = SAA7113 pin 24 + ADV7179 pin 21,
  pad 143 = SDA open-drain) — the one I2C bus the FX2 boot-links to the EEPROM with. The core's
  FX2-side guard (refuses op 81 and host I2C writes to 8-bit 0xA0-0xAF / 0x10) cannot see an
  FPGA-mastered transaction, so the HDL rule is the only protection on that path; no image may
  gain an I2C master or a host-forwarded I2C tunnel without a filter excluding 0xA0-0xAF.
