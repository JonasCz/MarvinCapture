# pciprobe: PCI bring-up image (design id 0xE, tag 'PC')

The first own image that drives the PCI bus to the FW3226: the tunnel master and arbiter of
`fpga/common/pci_core.v`, reachable over the I2C registers at 0xf0 only, a trace of the bus, and
nothing else. For steps 1-3 of [phase1-pci.md](../../docs/handoff/phase1-pci.md) section 9 (first
cycles, IDSEL scan, AD bit-order discovery). No FX2 FIFO, so it does not depend on the alt 1 FIFO
set-up or on the FIFOADR pins; it needs alt 1 only because the FX2 releases PRST# (PD2) only there.

Design id 0xE ("test" in [stream-format.md](../../docs/handoff/stream-format.md)); registers 20/21
read `P` `C` and 22 the HDL revision, so the host can tell it from other test images.

**Revision 2** (2026-12-17) drives PAR on pad 129 (FW3226 pin 46, measured by the owner) as the
master: even parity over AD[31:0] and C/BE#[3:0], one clock behind them: for the address phase
(A to A+1), and on writes for the data (A+1 to D+1); on reads it is released at A+1 (the FW3226 drives
PAR one clock after its data). Register 41 b6 = 1 says so, and the host then turns its parity
workaround off. Revision 1 drove no PAR: the FW3226 target-aborts address phases with wrong parity,
and the host matched each address to the floating PAR (docs/handoff/phase1-pci.md section 12). Also new
in revision 2: the master's fault kill ends a running delay (op 2); fault code 7 = PAR readback; the
trace has PAR (bit 58) and our PAR enable (59), the time stamp is 12 bits (71:60).

**Revision 3** (2026-12-17) adds register 54 for the PERR#/SERR# experiment (board-unknowns.md E8),
test only and 0 after reset: b0 inverts the address-phase PAR, b1 the write data's PAR, of the next
tunnel entry; it clears itself when that entry's reply is in. The readback check compares with the
inverted value, so it raises no fault. Host: `pci ... badpar-a` / `badpar-d` before an op.

## Safety

**Driven pads (the lint allow-list, `pads.sh`), and nothing else:**

| Pads | What | When |
|---|---|---|
| 127 SLRD, 128 SLWR, 130 PKTEND, 131 FIFOADR0, 132 FIFOADR1, 133 SLOE | constant 0 | always: inactive in alt 1/2/3 (FIFOPINPOLAR 0x3D: all four active-high, PKTEND included). Caveat, cold alt 0: FIFOPINPOLAR resets to active-low until the first alt 1/2/3, so 0 counts as asserted there; harmless here (FIFOADR 00 = EP2, the bitstream OUT FIFO, read by the FX2's CPU; no FD driven), and the dv image must not drive FD in alt 0 |
| 143 SDA | open drain | I2C slave 0xf0 |
| AD (32 pads), C/BE# 75 91 94 111, FRAME# 100, IRDY# 99 | PCI master, IOE registers | only during a tunnel cycle, only while the layer is enabled (control b0), after 16 idle bus edges (pci_arb) |
| PAR 129 (revision 2) | PCI master, IOE registers | address phase (A to A+1), write data (A+1 to D+1); released on reads at A+1 |
| GNT# 125 | constant high (never parked: `ALLOW_PARK = 0`) | only while the layer is enabled; weak pull-up otherwise |

**Never driven (inputs):** TRDY# 98, DEVSEL# 97, STOP# 96 (no target: `HAS_TARGET = 0`), 124
(INTA# = FX2 FLAGD), 126 (not PAR; REQ#?), 134 (PA3), 142 (SCL), 92 (the PCI clock branch). FD (144, 1-7) is not used at all (reserved as a tri-stated input).

**Weak pull-ups** (`pullup` list): FRAME#, IRDY#, TRDY#, DEVSEL#, STOP# (as decided in phase 0;
harmless if the board's RN1/RN3 are pull-ups), GNT# (so it reads high while undriven) and PAR (the
board has no pull-up on it, per the owner; the weak one gives a defined level between cycles and is
overdriven by whoever drives PAR). AD and
C/BE# have none (the plan's choice; nobody parks the bus in this image, so they float between cycles,
and the trace / bus registers show whatever they float to).

**The layer is switched off** (pci_core `off`: the master lets go at the next edge, GNT# released,
control b0 cleared; if it was on, the fault is raised with code 6 and register 3b says why) by:

| Source | Register 3b bit |
|---|---|
| FX2 PA3 high (alt 0 and every SET_CONFIGURATION; 2-FF synchronised). Also makes enabling impossible while PA3 is high | b0 |
| Keep-alive: no I2C access to 0xf0 for 2^26 IFCLK (2.2 s) while enabled (a crashed host) | b1 |
| A write to register 3b (host "off", works when the tunnel is stuck) | b2 |
| GNT# reads back other than driven (125 is not GNT#, or something else drives it) | b3 |

**Faults** (pci_core, sticky until control b3): master watchdog (a target claims and never ends the
cycle: 255 edges), readback of any driven pad (AD code 2, C/BE# 3, FRAME#/IRDY# 4). On a fault every
output enable drops at the next edge and PCI ops are refused (reply status 5).

**Per alt setting:** alt 0 (bitstream load): PA3 = 1, layer off and cannot be enabled; FX2 pads 0;
FW3226 in reset. Alt 1: PA3 = 0, PRST# released (Trhfa 1.1 s before the first configuration
access), the host may enable the layer; the alt 1 FIFO flags are ignored. Alt 2/3: PA3 = 0 but PRST#
asserted (the FW3226 is in reset, tri-stated): cycles would master-abort; the host keeps the layer
off outside alt 1, and the PCI state is lost on every alt change.

The FW3226's IntMask is undefined after reset (data sheet): `pci-discover --mem` clears it
(IntMaskClear, read back as 0) before it sets anything in the OHCI registers. Pad 124 cannot show
INTA#: in alt 1 it carries the FX2's FLAGD (EP8 full, active-high, expected 0); the FW3226's pending
interrupt is visible only as configuration Status bit 3 (INT_STATUS), which `pci-discover` prints.

## Registers (image part; 00-1f are the common ones)

| Reg | R/W | Meaning |
|---|---|---|
| 20-22 | R | `P` (0x50), `C` (0x43), HDL revision (1) |
| 24-2f | RW | the tunnel entry (12 bytes, phase1-pci.md section 2: op, be/cmd, tag, flags, addr LE, data LE) |
| 30 | W | any value: start the entry (ignored while busy; then 32 b1). R: entries started (8 bit) |
| 31 | R | entries completed (8 bit) |
| 32 | R | b0 busy, b1 a start was ignored (cleared by the next accepted start) |
| 33-3a | R | the last reply: tag, status, retries, lat, data LE |
| 3b | W/R | W any: switch the layer off. R: why it was switched off since the last enable (table above) |
| 3c-3f | R | status word LE (latched when 3c is read): b3:0 fault code, b4 fault, b6:5 arbiter, then target counters (0) |
| 40 | R | control register (b0 enabled; b1/b2 always 0 here; b4 readback check off) |
| 41 | R | b0 PA3, b1 fault, b2 GNT# driven, b3 pad 124 (INTA# / FX2 FLAGD; in alt 1 FLAGD = EP8 full, expected 0), b4 pad 126, b5 keep-alive expired, b6 the image drives PAR (1 from revision 2) |
| 42 | R | b0 FRAME# b1 IRDY# b2 TRDY# b3 DEVSEL# b4 STOP# b5 GNT# (pin levels; reading 42 latches 43-47) |
| 43 | R | C/BE# pads (b3:0) |
| 44-47 | R | AD pads LE (pad order) |
| 48 | W | b0 arm the trace, b1 force the trigger (armed) / stop (post-trigger), b2 change-only mode. R: b0 armed, b1 post-trigger, b2 done, b3 change-only |
| 49 | RW | trigger mask: b0 tunnel cycle start (FRAME# enable rises), b1 FRAME# falls on the pin (any master), b2 fault rises, b3 the layer is switched off. Default 0101 |
| 4a-4b | RW | samples after the trigger (1..512, default 384) |
| 4c-4d | R | address after the last sample |
| 4e-4f | R | samples written since the arm (saturates at 512) |
| 50-51 | RW | window base (sample address) |
| 52-53 | R | address of the trigger sample |
| 54 | RW | revision 3, test only: b0 invert the address PAR, b1 the write-data PAR, of the next entry (self-clearing) |
| 58-8d | R | window: 6 samples x 9 bytes from the base |

Control (op 3 data): b0 enable, b3 clear the fault, b4 readback check off (debug only; b1/b2 are
ignored). Reset: 0.

**AD pad order** (`pciprobe.qsf`; the host's copy is `pin_pci_ad_pin` in `src/engine/pin_pci.c`):
the six measured anchors at their bits (AD0 67, AD1 68, AD15 85, AD22 109, AD23 110, AD24 112), the
other 26 AD pads in ascending pin order on the remaining bits: 2..14 = 69-74, 76-79, 82-84; 16..21 =
103-108; 25..31 = 113, 114, 119-123. Every address and data value on the tunnel is in this pad order.

## Trace

512 samples x 72 bits (8 M4K), one per IFCLK (or, in change-only mode, only when one of bits 57:0
changes, plus one whenever the time stamp wraps). Arm, trigger, then the given number of samples
after it; the samples before it are the pre-trigger history (up to 511). Sample bits:

| Bits | |
|---|---|
| 31:0 | AD pads (pad order) |
| 35:32 | C/BE# pads |
| 36-43 | FRAME#, IRDY#, TRDY#, DEVSEL#, STOP#, GNT#, pad 124 (FX2 FLAGD in alt 1), pad 126 (levels) |
| 44-48 | we drive: AD, C/BE#, FRAME#, IRDY#, GNT# |
| 49-51 | fault, layer enabled, PA3 |
| 53:52 | arbiter state (0 off, 1 FW3226 granted, 2 revoking, 3 tunnel master) |
| 57:54 | master state (0 idle, 1 wait for the bus, 2 address stepping, 3 address, 4 data, 5 end, 6 retry gap, 7 reply, ...) |
| 58, 59 | revision 2: PAR (129) level, we drive PAR |
| 71:60 | time stamp, IFCLK (12 bits; revision 1: 71:58, 14 bits, no PAR) |

`MarvinFpgaTool pci-trace` (and `--trace FILE` on the session commands) reads it as text or VCD.

## Build and lint

```
fpga/pciprobe/build.sh            # Quartus II 11.0 on the Linux build host, then the lint
fpga/pciprobe/seed_search.sh 1 2 3 ...
```

The lint (`pads.sh` holds the lists):

```
python3 scripts/re/lint_rbf.py fpga/pciprobe/out/pciprobe.rbf \
  --allow 127,128,129,130,131,132,133,67,68,69,70,71,72,73,74,75,76,77,78,79,82,83,84,85,91,94,99,100,103,104,105,106,107,108,109,110,111,112,113,114,119,120,121,122,123,125 \
  --od 143 --drive pciprobe --pullup 96,97,98,99,100,125,129 \
  --tristate 67,68,69,70,71,72,73,74,75,76,77,78,79,82,83,84,85,91,94,99,100,103,104,105,106,107,108,109,110,111,112,113,114,119,120,121,122,123,125,129
```

`--tristate` (fit-report check): every PCI pad the image may drive has an output enable (Output Enable
Register = yes or an Output Enable Source), so none of them can be a constant driver.

Result (HDL revision 3, seed 3, crc 4e0b4bf8; seeds 3, 6, 8, 10 of 1-12 clean). Revision 2 (seed 1): `PASS: pciprobe.rbf (100 pads classified, fit report checked; ... tristate ...,125,129)`,
crc d5b536b6. Revision 2: seeds 1, 4, 5, 6, 9 of 1-12 clean, the others fail the bitstream gate on pad 50
(unused, 1 bit off) and/or 126 (input, 2 bits off). Revision 1 (crc 6cdaf023) used seed 2. Any change to the design can move routes: re-run the seed
search if build.sh fails, do not loosen the lint. MarvinFpgaTool loads an image as pciprobe (`--design
e` or a name `pciprobe*.rbf`) only with a passing `.lint` whose lists are within the ones above,
`--force` or not.

## Resources and timing (revision 2, seed 1)

| | |
|---|---|
| Logic elements | 2,025 / 2,910 (70 %) (revision 1: 1,999) |
| M4K | 8 / 13 (the trace) |
| Global clocks | 1 (IFCLK, pin 16) |
| Timing (TimeQuest, slow model) | setup slack 12.7 ns, hold 0.82 ns at 30 MHz, PCI I/O (PAR included) constrained, no unconstrained ports |

I/O constraints (`pciprobe.sdc`): the FW322 data sheets have no PCI AC table, so PCI 2.2 33 MHz values:
inputs valid 2..11 ns after the clock (Tval), outputs need 7 ns setup and 0 hold at the FW3226 (Tsu,
Th). The clock skew between the FX2's two IFCLK branches (FPGA 16, FW3226 PCLK) is not modelled. Every
PCI output and output enable is an IOE register (fit report: Output Register / Output Enable Register
= yes); the inputs are not, because the layer decides at the edge that samples a pin (an IOE input
register would add a clock and change the protocol).

## Simulation

`fpga/sim/run.sh` (tb_pciprobe): the whole image over I2C against `fw3226_model` with the AD pads
scrambled and `pci_check` on every edge. Covered: identity registers, FX2 pads constant 0, no PCI pad
driven while the layer is off (GNT# only while enabled), enabling impossible while PA3 is high,
refusal while off, control b1/b2 masked, IDSEL scan + unscrambled IDs, class code, BAR0 sizing, the
trace (every clock and change-only, read back over I2C, a whole read cycle checked phase by phase),
switch-off by PA3 in the middle of a hung cycle (every pad released 3 clocks after PA3 rises),
keep-alive, host off and GNT# readback (each: fault code 6, the reason bit, recovery), watchdog fault.
Revision 2: the model checks address and write-data parity (and target-aborts an address parity error,
as the real chip), drives PAR for its read data, and `pci_check` checks PAR (one clock behind AD/C/BE#,
contention and turnaround); 0 parity errors. `tb_pci` also forces a PAR readback fault (code 7).
