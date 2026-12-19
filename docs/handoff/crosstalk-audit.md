# Crosstalk / drive-strength audit of our FPGA images

Date: 2026-12-18. Read-only analysis (no device, no HDL change). Trigger: hardware round 11
(handoff-2026-12-17.md): on the 500, SDATA_OUT (pad 57) at 24 mA coupled onto the LLC clock and glitched
it; minimum current (4 mA) on pads 57 / 61 fixed it. Question: where else could an output's drive or
switching disturb a clock or another sensitive input?

**Owner constraint:** board layout differs between the models (Deluxe, 500, 700, 510/710). The round-11
coupling showed on the 500 and never on the 700 with the same image. So the recommendations below rest
on what is the same on every board: the **EP1C3T144 package** (pad order, banks, VCCIO/GND pads), the
**chips' own pinouts** (which pins of the SAA7113 / EMP202 / ADV7179 sit next to each other: every board
has to route those pins out side by side) and **signal speed / load**. Board trace data (700 photos,
`docs/board-photos-highres/netapp`) is used only as an example and marked "per-model".

Sources: the fit reports `fpga/*/out/*.fit.rpt` (Output / Bidir / Input / All Package Pins tables),
`fpga/*/*.sdc` and `.sta.rpt`, `fpga/common/marvin700_pins.qsf`, Cyclone Device Handbook
(`docs/datasheets/EP1C3T144C8N.PDF`: Table 2-11, 8-5, 4-42..4-45, Table 2-12 note 1),
board-unknowns.md, board-nets-700usb.md, acap-image.md 12.

## 1. Clock inputs and fast outputs per image

Every output in every current image is 3.3-V LVTTL, fast slew, 24 mA, except pads 57 / 61 (4 mA) in
acap / acap30 / acap_pll / araw / araw_pll / aplay / aplay30 / aplay_ps*. No image uses slow slew, no
image drives a PLL_OUT pad (aplay's PLL1 runs from IFCLK internally, only for the SLRD launch clock).

| Image | Clock inputs (pad, global) | Fast outputs (pads, domain, worst toggle rate) |
|---|---|---|
| acap, acap30, araw (+ _pll) | 16 IFCLK 48/30 MHz, 17 LLC 27 MHz, 93 BIT_CLK 12.288 MHz | FD 1-7,144 (IFCLK, up to 24 MHz data), SLWR 128, FIFOADR 131/132, PKTEND 130, SLRD 127, SLOE 133 (static 0); SDATA_OUT 57 / SYNC 61 (BIT_CLK, 4 mA); SDA 143 open drain (I2C) |
| aplay (+30, ps*) | 16, 17, 93 | SLRD 127 (PLL copy of IFCLK), FIFOADR, SLWR/PKTEND/SLOE; **VPO 47-53,55 driven (LLC domain, 27 MHz launch, 8 lines, 24 mA)**; 57/61 at 4 mA; SDA 143. FD 1-7,144 are inputs |
| dv (rev 2/3, dv_48) | 16 IFCLK = PCI clock (30 MHz; 48 in dv_48). 92 (PCI clock net) and 93 unused ("GND+") | FD + FX2 controls as above; **PCI: AD 67-79, 82-85, 103-114, 119-123, C/BE# 75/91/94/111, FRAME# 100, IRDY# 99, TRDY#/DEVSEL#/STOP# 96-98, GNT# 125, PAR 129, all 24 mA, IFCLK domain**; SDA 143 |
| pciprobe | 16 | as dv (TRDY#/DEVSEL#/STOP# inputs) |
| pinmon (+_pu) | 16, 17, 92, 93 (all inputs; it measures them) | FD (IFCLK), FX2 controls, SDA |
| rawcap (obsolete) | 16 | old pin map (130-132 wrong), **57 / 61 at 24 mA**: do not load again without a rebuild |

## 2. Package map (identical on every model)

```
left  (bank 1, row I/O):  1-7 FD | 8 VCCIO1 | 9 GND | 10-12 unused | 13 DATA0 | 14 nCONFIG | 15 VCCA_PLL1 |
                          16 IFCLK (CLK0) | 17 LLC (CLK1) | 18 GNDA_PLL1 | 19 GNDG_PLL1 | 20-24 config | 25-28 unused
bottom (bank 4, column):  44 VCCIO4 45 GND 46 VCCINT | 47-53,55 VPO | 54,56 unused | 57 SDATA_OUT | 58 | 59 SDATA_IN |
                          60 | 61 SYNC | 62 | 63 GND 64 VCCINT 65 GND 66 VCCIO4 | 67-72 PCI AD0-5
right  (bank 3, row I/O): 73-79 AD/CBE3 | 80 GND 81 VCCIO3 | 82-85 AD | 86-90 config/JTAG | 91 C/BE2# |
                          92 PCI clock net (CLK3) | 93 BIT_CLK (CLK2) | 94 C/BE1# | 95 TDI | 96-100 STOP#..FRAME# | 101 GND 102 VCCIO3 | 103-108 AD
top    (bank 2, column):  109-114 AD/CBE0 | 115 VCCIO2 116 GND 117 VCCINT 118 GND | 119-123 AD | 124 FLAGD/INTA# |
                          125 GNT# | 126 | 127 SLRD 128 SLWR 129 PAR 130 PKTEND 131/132 FIFOADR 133 SLOE |
                          134 PA3 | 135 VCCINT 136 GND 137 VCCIO2 138 GND | 139-141 FLAGC..A | 142 SCL | 143 SDA | 144 FD7
```

Two facts follow:

- **LLC (17) has no output anywhere near it on the package**: its neighbours are IFCLK (16, an input)
  and PLL supply pads. The round-11 coupling therefore did not happen at the FPGA pins; it happened on
  the board, and the only place every board shares is the **EMP202 pinout**: pin 2 XTL_IN (= LLC, the
  codec runs from LLC), 5 SDATA_OUT, 6 BIT_CLK, 8 SDATA_IN, 10 SYNC all leave one corner of the codec,
  and on the 700 through one row of 100-ohm resistors. That is why it is board-dependent (500 yes, 700
  no) and why the drive-strength fix is the robust one.
- **Two clock pairs sit next to each other in the package: 16/17 (IFCLK / LLC) and 92/93 (PCI clock =
  IFCLK net / BIT_CLK).** Both members of each pair are driven by other chips (FX2, SAA7113, EMP202),
  so our drive settings cannot change that; it is the vendor's pin choice too.

## 3. Risk ranking

Ranking by: aggressor drive and edge rate, number of simultaneous edges, package distance (pads, power
pads between), whether the victim is a clock (one glitch = a false edge) or a sampled data input (only
hurts near the sampling edge), and whether the chips' own pinouts force the nets side by side on every
board.

| # | Aggressor (ours) | Victim | Why | Images | Status / evidence |
|---|---|---|---|---|---|
| 1 | **VPO 47-55, 8 lines, 24 mA, LLC domain** | **LLC** at the SAA7113 (pin 17 sits between VPO7-4 on 12-15 and VPO3-0 on 19-22; R53 between RN5 and RN6 on the 700) and at the ADV7179 (CLOCK pin 1; its P bus is the same 8 nets) | The closest analogue of round 11, but 8 simultaneous edges instead of one, on every board (the SAA7113 pinout forces LLC between the VPO pins). Edges land ~tCO after the LLC rise, inside LLC's high phase: a dip there is a false rising edge at the ADV7179 / FPGA | aplay | Not seen on the 700 (252 bar frames, 0 errors, aplay-image.md 9). **Not tested on the 500 / Deluxe.** Needs an A/B, per model |
| 2 | PCI AD / C/BE# / controls, up to 39 lines, 24 mA, IFCLK domain | **PCLK of the FW3226** (the IFCLK net reaches FPGA pad 92 as a stub: C/BE2# 91 and C/BE1# 94 are its package neighbours) and the FPGA's own IFCLK (16, far away on the package) | Many simultaneous edges at max drive; PCI clock is shared with the FX2 FIFO clock. 24 mA is above Altera's own PCI recommendation for EP1C3 (**LVTTL 16 mA**, Handbook Table 2-12 note 1) | dv, pciprobe | 700 and 500: 0 faults, 0 target aborts in ~15,000 tunnel + DMA cycles (dv-image.md 11, 13). A/B recommended before calling it robust |
| 3 | Codec BIT_CLK (12.288 MHz, the codec drives it) | PCI clock net at pad 92 (its package neighbour) | Not our drive; in dv the codec keeps running if the SAA7113 clocks | dv | Mitigation without HDL: hold the codec (FX2 PD3 RESET#) or the SAA7113 (`03 4a`, stops LLC and BIT_CLK) in reset while dv runs. Optional A/B |
| 4 | FD 1-7,144, 8 lines, 24 mA, IFCLK | IFCLK pad 16 (9 pads away, VCCIO1 8 + GND 9 between); SCL 142 / SDA 143 (pad 144 FD7 is next to SDA) | 8 simultaneous edges at 48 MHz; but on the package well separated from 16 | acap, araw, dv, pinmon | Measured clean: CRC-checked streams at 29.5 MB/s, 0 CRC errors on both boxes. Must stay fast (4 mA broke it) |
| 5 | SDA 143 open drain, 24 mA sink | SCL 142 (next pad), FD7 144 | Fast falling edge on a slow pulled-up bus; I2C needs only 3 mA sink | all | The FPGA's own I2C input has a 4-sample filter (`i2c_slave.v`); FX2 / SAA7113 / ADV7179 see the edge unfiltered. No failures seen. Low risk, easy fix |
| 6 | VPO 47-55 driven (aplay) | SDATA_IN 59 (sampled on BIT_CLK falling) | 2-4 pads apart, same bank 4 | aplay | Codec reads / slot tags would show it. Low risk; covered by the aplay A/B |
| 7 | SDATA_OUT 57 / SYNC 61 | LLC (codec XTL_IN), BIT_CLK (codec pin 6, next to pin 5 SDATA_OUT), VPO 55 / SDATA_IN 59 | Round 11 | acap, araw, aplay | **Fixed** (4 mA), lint-enforced. rawcap still has 24 mA (obsolete) |
| 8 | IFCLK (FX2) | LLC (package neighbours 16/17) | clock-to-clock, not ours | acap, araw, aplay | acap clean after round 11 (1 LONG line / 60 s / 20 resets on the 500); nothing to change |
| 9 | FIFOADR / SLRD / SLWR / PKTEND / SLOE 127-133 | FLAG inputs 139-141, PA3 134 | 24 mA next to FLAG inputs (sampled on IFCLK); SLOE/PKTEND static | all | Clean so far (FIFO works at 48 MHz). Keep |

SAA7113 VPO sampled on LLC (acap/araw): the SAA drives it, we only receive; the only FPGA outputs in
bank 4 there are 57 / 61, now at 4 mA. Nothing else to do. PCI AD vs PCLK in dv: AD/C/BE#/PAR are
launched on IFCLK and sampled by the FW3226 one clock later: a coupled glitch on AD only matters near
the sampling edge, a glitch on PCLK always matters, hence row 2 targets PCLK.

## 4. What the Cyclone I offers (Handbook Table 2-11 / 8-5 and 4-42..4-45)

- **Current strength, 3.3-V LVTTL: 4, 8, 12, 16, 24 mA** (24 = default). 3.3-V LVCMOS: 2, 4, 8, 12 mA.
  Quartus "MINIMUM CURRENT" = 4 mA for LVTTL; numeric values via `CURRENT_STRENGTH_NEW "12MA"` etc.
- **Slew-rate control: yes**, per pin (`SLOW_SLEW_RATE ON`; the fit reports already have a "Slow Slew
  Rate" column, "no" everywhere). Quartus 11 may call it "Slow Slew Rate" in the assignment editor.
- **Timing cost (speed grade -8, 10 pF timing-model load, relative to LVTTL 24 mA fast):**

| Setting | tCO adder | vs 24 mA fast |
|---|---|---|
| 24 mA fast | -1,291 ps | 0 |
| 16 mA fast | -1,065 | +0.23 ns |
| 12 mA fast | -1,116 | +0.18 ns |
| 8 mA fast | -452 | +0.84 ns |
| 4 mA fast | 0 | +1.29 ns |
| 24 mA slow slew | +1,089 | +2.38 ns |
| 4 mA slow slew | +2,380 | +3.67 ns |

  The model uses 10 pF; real board loads are larger and the real slowdown at 4 mA is bigger (that is
  what broke FD / FIFOADR at 48 MHz: the edge, not the +1.3 ns, ran out of margin). **12 mA is almost as
  fast as 24 mA in the model (+0.18 ns) with half the current**, so it is the obvious middle setting.
- **Slack today:** acap ifclk +1.95 ns (48 MHz), araw +2.09, aplay ifclk +0.19 (FD input path, not
  outputs) and llc +6.1, dv ifclk +8.0 ns at 30 MHz. So at 48 MHz FD/FIFOADR/SLWR could take 12 mA
  on paper but not 4 or 8 mA; dv's PCI at 30 MHz has room for 8-16 mA; aplay's VPO (LLC, 37 ns period,
  output delay -max 3.5) has room for 4-8 mA.
- **PCI 2.2 (3.3 V):** the spec gives V/I curves and a slew window (1-4 V/ns into its test load), not a
  mA figure; a point-to-point bus to one FW3226 on a few cm of trace does not need reflected-wave
  switching. Altera states EP1C3 meets PCI with **LVTTL 16 mA** (+ an external clamp diode for full
  compliance). 24 mA fast is the setting most likely to exceed 4 V/ns. 30 MHz PCI timing: Tval 2-11 ns,
  Tsu 7 ns: met with 8 ns of slack.

## 5. Recommendations

Per pad (robust on every board, by package adjacency and speed; board-specific items marked):

| Pads | Images | Now | Recommend | Hardware A/B needed? |
|---|---|---|---|---|
| 57 SDATA_OUT, 61 SYNC | acap, araw, aplay | 4 mA | keep 4 mA | done (round 11) |
| 47-53,55 VPO (driven) | aplay | 24 mA | **4 mA** (or 8 mA) | **yes, on every model** (row 1) |
| 143 SDA (open drain) | all | 24 mA | 4 mA (4 mA guarantees VOL 0.45 V at 4 mA; I2C needs 3 mA) | short check |
| PCI AD/CBE/PAR/controls/GNT# | dv, pciprobe | 24 mA | **16 mA** (Altera's EP1C3 PCI setting); try 12 / 8 mA | yes (row 2) |
| FD 1-7,144, SLWR 128, FIFOADR 131/132 | all | 24 mA | keep 24 mA; 12 mA only after an A/B | optional |
| SLRD 127 | aplay, others | 24 mA | keep 24 mA (aplay launches it with a tuned PLL phase) | no |
| SLOE 133, PKTEND 130 (static or rare) | all | 24 mA | 4 mA is harmless (static 0 / a few edges) but gains little; keep for simplicity | no |
| rawcap | - | 57/61 at 24 mA, old pin map | retire (remove from the manifest if still listed) | - |

**Rule change proposal:** "minimum current unless a pad is proven to need more", with the explicit
exceptions FD 1-7/144, SLWR, SLRD, FIFOADR (48 MHz FIFO bus: 24 mA, measured) and, until the A/B, PCI.
Today the lint enforces the opposite (24 mA everywhere except 57/61). Implementing it means
`lint_rbf.py` takes a per-image drive table (pad -> expected current) instead of `--lowdrive 57,61`,
plus the .qsf assignments. Do it per image after the A/B below, not as one sweep: the lesson of phase 0
is that a pad at too low a drive fails silently until hardware runs.

Per-model check needed: rows 1 and 2 (and anything that passes on one box) must be run on each model we
support (Deluxe, 500, 700; 510/710 when available), because the coupling is in the board traces.

## 6. Concrete A/B tests (each: same image built twice, only the drive changes)

1. **aplay VPO (row 1).** Build `aplay` and `aplay_vpo4` (VPO pads 4 mA). On each box: colour bars and
   the test ramp for 60 s into the other box's composite input, 10 codec starts. Count: framing errors,
   capture errors / dropped frames on the capturing box, visible horizontal tears (a false LLC edge at
   the ADV7179 shifts a line), codec ready / slot tags (aplay status). Also run acap on the same box
   while aplay is NOT loaded as a baseline. Pass: 4 mA no worse than 24 mA, and no errors.
2. **dv PCI (row 2).** Build `dv` at 24 / 16 / 8 mA on the PCI pads. Two-box FireWire run as round 4
   (25-35 s, bus resets, config ROM reads, then a DV capture from the other box's playout). Count:
   target aborts (the FW3226 target-aborts on any address parity mismatch: a free bit-error detector),
   FW3226 PCI Status bits 15 (detected parity error) / 11 (signalled target abort) read at the end,
   tunnel entry failures, grant timeouts, DV frame errors (dv_error stats). Also `dv_48` (48 MHz IFCLK)
   with 16 mA to see the margin. Pass: 0 everywhere at the lower setting.
3. **SDA (row 5).** `acap` with SDA 4 mA: 10,000 register write/read-back loops over I2C (FX2 tool),
   plus SAA7113 / ADV7179 reads in the same loop. Pass: 0 mismatches / NAKs.
4. **FD at 12 mA (optional).** `acap_fd12`: 10 min stream at 48 MHz, CRC errors and lost records = 0;
   then the same at 30 MHz. Only if we want the "minimum unless needed" rule to cover FD.
5. **Codec / SAA in reset during dv (row 3, optional).** dv run with the codec held in reset vs
   running: compare target aborts and DV errors.

Every A/B goes through the normal safety review and lint (the lint needs the per-image drive table or a
temporary `--lowdrive` extension first).

## 7. What the vendor bitstreams use (decoded 2026-12-18)

The drive strength and slew rate are visible in the bitstream: per pad 7 drive bits + 1 slew bit in the
4 replicated frames. Bit map from a 66-design Quartus 11.0 sweep (every user pad at 4/8/12/16/24 mA,
minimum current, slow slew; `gen_coded_designs.py --modes UIOWDEKGHLM`, `solve_coded.py solve`,
`scripts/re/rbf_drive.py build`), stored in `fpga-re-data/drive-bits.json`. Checked against the fit
reports of 6 held-out sweep designs and all 19 own images in `fpga/*/out` (incl. 57/61 at 4 mA in
acap/aplay): 0 mismatches. Each drive setting has its own pattern; MINIMUM CURRENT = 4 mA. Every vendor
output pad decodes to an exact sweep pattern. Full table: `fpga-re-data/vendor-drive.txt`
(`rbf_drive.py decode`); `rbf_drive.py verify IMAGE.rbf FIT.rpt` checks an own image.

| Bus (pads) | ohci (DV/PCI) | capture | render (playout) | ours today |
|---|---|---|---|---|
| FD 1-7, 144 | 24 mA fast (bidir, IOE OE reg) | **24 mA slow** | input | 24 mA fast (acap/araw/dv), input (aplay) |
| SLRD/SLWR/PKTEND/FIFOADR/SLOE 127, 128, 130-133 | 24 mA fast | **24 mA slow** | **4 mA slow** | 24 mA fast |
| PCI AD/C/BE#/controls (42 pads), PAR 129, GNT# 125 | **24 mA fast** | - | - | 24 mA fast (dv) |
| VPO 47-53, 55 | input | input | **4 mA slow** | 24 mA fast (aplay) |
| AC-link SDATA_OUT 57 / SYNC 61 | - | **24 mA slow** | **4 mA slow** | 4 mA fast |
| I2C SDA 143 (open drain) | unused | 24 mA slow | 24 mA fast | 24 mA fast |

Caveats: the vendor's IFCLK is 30 MHz (ours 48 MHz in acap/araw/aplay). The slew bit means nothing on
inputs (the vendor tool writes 0 on every pad of capture; Quartus 11 writes 1 on inputs). Capture 76/78
and render 67-74/76/78 (PCI pads, unused by those modes) have a configured buffer with a registered OE,
probably never enabled. The vendor never uses 8, 12 or 16 mA: only maximum and minimum current.

What it means for the "medium current on all boards" proposal:

- **The vendor does not use a medium current; it uses slew rate.** Its knob against coupling is slow
  slew (capture: everything slow at 24 mA; render: minimum current and slow), and fast only where PCI
  timing needs it. That fits section 4: 12 mA fast is almost as fast an edge as 24 mA (+0.18 ns in the
  model), so "medium" changes the edge, i.e. the coupling, little; slow slew changes it most (+2.4 ns).
- **The vendor's AC-link at 24 mA slow works on the 500** (the vendor driver captures fine there), so
  round 11's culprit was the fast edge as much as the current. Ours (4 mA fast) is fine; 4 mA slow (as
  render) costs nothing at 12.288 MHz.
- **PCI: the vendor uses 24 mA fast** on every board, like our dv. So 24 mA there is vendor-proven; the
  16 mA (Altera's figure) A/B in section 6 is optional, not a fix.
- **VPO: the vendor drives it at 4 mA slow.** That backs the aplay recommendation (section 5) and adds
  slow slew: tCO +3.67 ns against +6.1 ns llc slack, so it fits on paper.
- **FD / FIFO strobes at 48 MHz must stay fast** (slow slew +2.38 ns > acap's +1.95 ns slack; phase 0
  broke at 4 mA). The vendor's 24 mA slow / 4 mA slow there is at 30 MHz. Our 30 MHz images (acap30,
  aplay30) could copy it.
- **SDA:** the vendor keeps 24 mA (slow in capture); our 4 mA proposal is not vendor-backed but harmless
  (I2C needs 3 mA). Slow slew there is free.
- **Board independence:** one vendor image per mode runs on every model, so "the same per-bus setting
  on every board" is what is vendor-proven, not "one setting for all buses". Suggested per bus: PCI 24 mA
  fast; FD/strobes 24 mA fast at 48 MHz (24 mA slow at 30 MHz); VPO, AC-link 4 mA slow; SDA slow (4 or
  24 mA). Implementation: drive + slew columns in the lint's per-image table (the fit report already
  has "Slow Slew Rate"; `rbf_drive.py` can check the bitstream side), then the section 6 A/Bs with
  "slow" variants.

## 8. Implemented (2026-12-19, offline; owner's decision: the vendor-backed per-bus table everywhere)

### 8.1 The table, the .qsf and the lint

- **One table, data only:** `scripts/re/drive-table.txt`. `bus NAME PADS PORTS` lines (FD 1-7,144; FIFO
  127,128,130-133; PCI 43 pads; VPO 47-53,55; ACLINK 57,61; SDA 143) and `image NAME [: PARENT]
  BUS=DRIVE/SLEW` lines; a variant inherits its parent and overrides buses. Parser and CLI:
  `scripts/re/drive_table.py` (`show`, `qsf`, `list`, `descends`).
- **.qsf:** the drive / slew assignments are no longer written by hand. Every `fpga/*/build.sh` (and
  `seed_search.sh`) appends `drive_table.py qsf IMAGE` to the image's .qsf (copy kept as
  `out/<image>.drive.qsf`). The hand-written `MINIMUM CURRENT` lines in acap.qsf / aplay.qsf are gone.
- **A/B variants:** `DRIVE=<variant> fpga/<dir>/build.sh [args]` builds `out/<variant>.rbf`; build.sh
  refuses a variant that does not descend from the image the arguments select (e.g. `DRIVE=acap_fdslow
  fpga/acap/build.sh 30` fails: acap_fdslow is not a child of acap30). `TAG=_x` (all build.sh now) gives
  a separate image name for parallel builds / seed searches; the drive entry stays the image's.
- **Lint (`lint_rbf.py --drive NAME`, replaces `--lowdrive 57,61`; `--drive` is required):**
  - fit report: every output / bidir pad has exactly the table's "Current Strength" and "Slow Slew Rate";
    a driven pad that the image's table does not list fails (since the review of 2026-12-19, 8.7; before
    that it had to be at the Quartus default, 24 mA fast);
  - bitstream: new third check, `rbf_drive.decode_image` with `fpga-re-data/drive-bits.json` decodes drive
    + slew of every pad with an output buffer and compares with the table (same rule). Pads with
    no output buffer (inputs, unused) are not checked here (the classifier gate covers them). Since 8.7
    the decoded driver set must equal the fit report's Output + Bidir pads and lie within allow + od.
  - All other rules unchanged (allow / od / pullup / tristate, classifier gate, 78,422 bytes). The .lint
    file format got two lines in 8.7 (`drive=`, `drive_table=`; the host ignores unknown keys).
  - Checked: the old acap.rbf (57 / 61 4 mA fast, SDA 24 mA fast) fails both drive checks against the new
    table, as it must.
  - Hard floors and the .lint's new lines: 8.7.

Per-image table (drive / slew; "-" = not driven by the image):

| Image | FD 1-7,144 | FIFO 127,128,130-133 | PCI (43) | VPO 47-55 | AC-link 57,61 | SDA 143 |
|---|---|---|---|---|---|---|
| acap, araw, acap_pll, araw_pll (48 MHz), acap_diag | 24 fast | 24 fast | - | - (input) | 4 slow | 4 slow |
| acap30, araw30 (+ _pll), acap_diag30 (30 MHz) | 24 slow | 24 slow | - | - | 4 slow | 4 slow |
| aplay (48 MHz) | - (input) | 24 fast | - | 4 slow | 4 slow | 4 slow |
| aplay_si (48 MHz) | 24 fast | 24 fast | - | 4 slow | 4 slow | 4 slow |
| aplay30 | - | 24 slow | - | 4 slow | 4 slow | 4 slow |
| dv, dv_dbg, **dvout** (30 MHz) | 24 slow | 24 slow | 24 fast | - | - | 4 slow |
| dv_48 (timing check only) | 24 fast | 24 fast | 24 fast | - | - | 4 slow |
| pciprobe (30 MHz) | - | 24 slow | 24 fast | - | - | 4 slow |
| pinmon, pinmon_pu (30 MHz) | 24 slow | 24 slow | - | - | - | 4 slow |
| **A/B:** acap_fdslow | 24 slow | 24 slow | | | 4 slow | 4 slow |
| **A/B:** acap_fd16 | 16 fast | 16 fast | | | 4 slow | 4 slow |
| **A/B:** acap_diag_fdslow / acap_diag_fd16 | as acap_fdslow / acap_fd16 | | | | 4 slow | 4 slow |
| **A/B:** acap_sda24 | 24 fast | 24 fast | | | 4 slow | **24 fast** (old setting) |
| **A/B:** aplay_vpo24 | - | 24 fast | | **24 fast** (old) | 4 slow | 4 slow |
| **A/B:** dv_pci16 | 24 slow | 24 slow | **16 fast** | | | 4 slow |

AC-link: 4 mA slow (the vendor's render setting) instead of round 11's 4 mA fast. SDA: the vendor keeps
24 mA; 4 mA slow is ours (I2C needs 3 mA sink; VOL 0.45 V at 4 mA), hence the `acap_sda24` A/B.
`acap_sda24` uses 24 mA **fast** (our proven pre-2026-12-19 setting) so the A/B isolates "new vs old".

### 8.2 FD / FIFO strobes at 48 MHz: slow slew and 16 mA (the owner's extra ask)

What the FX2 needs (CY7C68013A datasheet, slave FIFO synchronous write, IFCLK sourced by the FX2,
Table 23): tSFD (FD to IFCLK setup) 9.2 ns, tFDH 0 ns; tSWR (SLWR setup) 10.4 ns, tWRH 0 ns; tSPE (PKTEND)
14.6 ns; tSFA (FIFOADR setup) **25 ns**, tFAH 10 ns. At 48 MHz (20.83 ns) FIFOADR cannot meet a one-clock
setup anyway: `pkt_in` changes it one IFCLK after the last SLWR and waits SETTLE clocks before the next
SLWR, so FIFOADR is a multicycle path in practice; the .sdc still checks it as one clock (10.4 ns,
conservative). SLRD / SLOE / PKTEND are static 0 in acap / araw. The edges that matter are SLWR and FD
at the rising IFCLK edge after launch. Hold (0 ns) only gets easier with a slower output.

Where the old +1.95 ns came from: **not** the FD data path but the FD output-enable path (`on` -> fd OE,
from a core register through 3.4 ns of routing). acap.qsf now sets `FAST_OUTPUT_ENABLE_REGISTER ON -to fd`
(the OE register is duplicated into each FD IOE; logic unchanged). The worst ifclk path is now the FD /
SLWR output path itself.

TimeQuest (slow model, -8, 10 pF unless noted), worst setup slack per output port, acap at 48 MHz:

| Setting (FD + FIFO strobes) | FD 1-7,144 | SLWR 128 | FIFOADR1 132 | at 25 pF (FD / SLWR) |
|---|---|---|---|---|
| 24 mA fast (acap, default) | +5.19 | +5.08 | +4.03 | +4.89 / +4.78 |
| 16 mA fast (acap_fd16) | +4.97 | +4.85 | +4.85 | +4.52 / +4.40 |
| 24 mA slow (acap_fdslow) | +2.81 | +2.70 | +2.70 | +2.51 / +2.40 |

(FIFOADR1 is a core register, so its column moves with placement: +1.96..+4.85 across the rebuilt
images, 8.3. 25 pF: `OUTPUT_PIN_LOAD 25` on fd / slwr / fifoadr in an analysis copy; the FX2 pin is ~10 pF plus the
trace.) Slow slew costs 2.38 ns as the handbook says; at 48 MHz there are still ~2.4-2.8 ns in the model.
Not in the model: the IFCLK trace from the FX2 to FPGA pad 16 (delays our launch) and the FD trace back
(both a few hundred ps on a few cm, guess), IFCLK jitter 0.3 ns p-p (FX2). Margin left with slow slew:
roughly 1.5-2 ns (guess). **So acap_fdslow is viable on paper but has the least margin of all our
images; acap_fd16 changes the edge little (12-16 mA is nearly as fast as 24 mA) and keeps ~4.5 ns.**
Phase 0's failure at 4 mA (FD read 0x00, FIFOADR wrong) was a DC/edge failure on the board, not a
setup-time miss in the model (4 mA fast is only +1.29 ns in the model), so the model alone cannot clear
a weaker setting: the hardware A/B decides (8.5).

If slow slew at 48 MHz helps against LONG lines but runs short of margin, the clean way to buy margin is
a **PLL-compensated IFCLK for the output registers**: the IFCLK clock-network delay is 2.78 ns
(TimeQuest), and PLL1 in normal (zero-delay) mode removes it; a few hundred ps of negative phase shift
buys more. PLL1 is free in the direct-LLC images (acap, araw) but used by the _pll images and by aplay
(SLRD). That is an acap.v change (package B owns acap.v today), not done here.

### 8.3 Rebuilt images (Quartus 11.0, lint PASS: classifier + bitstream drive + fit report)

Worst setup / hold slack per clock (TimeQuest slow model; ns). "FD / SLWR" = worst setup slack on those
output ports. Every image's .rbf decodes (rbf_drive.py) to exactly its table entry.

| Image | Seed | LEs | Setup slack | FD / SLWR | Hold (ifclk) | .lint crc |
|---|---|---|---|---|---|---|
| acap (48 MHz) | 1 | 2,358 (81 %) | ifclk +3.15 (was +1.95; FIFOADR1, not an IOE register), llc +7.51, bitclk +32.8 | +5.19 / +5.08 | +0.86 | a5a7f9b8 |
| acap30 | 9 | 2,359 (81 %) | ifclk +13.34, llc +7.51 | +14.59 / +14.48 (slow) | +0.86 | 6599ea07 |
| araw (48) | 1 | 2,802 (96 %) | ifclk +3.18, llc +7.51 | +5.19 / +5.08 | +0.82 | 3b22a555 |
| araw30 | 9 | 2,803 (96 %) | ifclk +12.15, llc +7.51 | +14.59 / +14.48 (slow) | +0.82 | b0d93d9f |
| acap_pll (48) | 5 | 2,349 (81 %) | ifclk +2.93, pll +5.21 | +5.19 / +5.08 | +0.84 | 9b5989a4 |
| araw_pll (48) | 1 | 2,796 (96 %) | ifclk +3.02, pll +5.21 | +5.19 / +5.08 | +0.82 | 406c0042 |
| acap_diag (48, package B; review fixes 8.7) | 2 | 2,673 (92 %) | ifclk +2.32 | +5.19 / +5.08 | +0.86 | 66164a01 |
| acap_diag30 | 2 | 2,678 (92 %) | ifclk +11.70 | +14.59 / +14.48 (slow) | +0.85 | 9afcbf1c |
| aplay (48) | 1 | 2,737 (94 %) | ifclk +0.19 (SLRD, unchanged), **llc +3.07** (VPO 4 mA slow; was +6.08) | VPO +3.07..3.83 | +0.86 | d3e972a7 |
| aplay30 | 1 | 2,730 (94 %) | llc +2.63 (VPO), ifclk +6.90 (SLRD slow) | VPO +2.63 | +0.86 | 989b3894 |
| dv (30) | 3 | 2,876 (99 %) | ifclk +9.92 | +14.59 / +14.48 (slow); PCI outputs >= +12.9 | +0.82 | a9cdec17 |
| dvout (30, package C; drive table since 8.7) | 3 | 2,866 (98 %) | ifclk +6.90 | FIFO strobes 24 mA slow; FD input; PCI 24 mA fast | +0.82 | 0c8b952f |
| pciprobe (30) | 2 | 2,026 (70 %) | ifclk +11.05 | PCI >= +20.3 | +0.82 | 60845d9c |
| pinmon (30) | 6 | 2,858 (98 %) | ifclk +7.99 | FD >= +13.1 (slow) | +0.85 | e765c888 |
| pinmon_pu (30) | 6 | 2,858 (98 %) | ifclk +7.99 | as pinmon | +0.85 | b32c38a3 |
| **acap_fdslow** (A/B) | 2 | 2,357 | ifclk +2.70 | **+2.81 / +2.70** | +0.86 | 6692281d |
| **acap_fd16** (A/B) | 2 | 2,357 | ifclk +4.85 | +4.97 / +4.85 | +0.86 | cda6b8ba |
| **acap_sda24** (A/B) | 1 | 2,358 | as acap | as acap | +0.86 | 0937b4aa |
| **acap_diag_fdslow** (A/B) | 3 | 2,673 | ifclk +2.70 | +2.81 / +2.70 | +0.86 | beef6116 |
| **acap_diag_fd16** (A/B) | 3 | 2,673 | ifclk +3.93 | +4.97 / +4.85 | +0.86 | 15dbf1b1 |
| **aplay_vpo24** (A/B) | 1 | 2,737 | llc +6.08 (VPO 24 mA fast) | VPO +6.08 | +0.85 | 5cb66fa8 |
| **dv_pci16** (A/B) | 5 | 2,876 | ifclk +6.93 | PCI >= +6.9 (other placement; AD has no IOE output register) | +0.82 | 28cceb87 |

All 30 MHz images take FD / FIFO strobes at 24 mA slow with >= 13 ns of slack: none had to stay fast.
aplay's VPO at 4 mA slow keeps +3.07 ns at 27 MHz (output delay -max 3.5, i.e. the ADV7179's setup);
the fast-model hold of aplay stays positive (ifclk +0.14, llc +0.34; VPO hold has ~20 ns, min output
delay -4.0). The seeds changed for most images: the lint's classifier gate is seed-sensitive (pads 50,
109, 126 classify "1 off" in some placements); the per-image seeds are in build.sh / the .qsf.
The acap-family rows are from the HDL with package B's DIAG hooks (896678b, DIAG = 0 except acap_diag*);
the seeds were searched again on it. The worst ifclk path of the 48 MHz acap images is FIFOADR1 (a core
register, placement-dependent, +1.96..+4.85; a multicycle path in practice, 8.2) or an internal pkt_in
path, never the FD / SLWR pads.

**acap_diag and the FD variants.** In the diag builds FD, FD's enable, SLWR and FIFOADR pass through one
extra IFCLK register (the injector stage). That adds a cycle of latency, not pad timing: with
`FAST_OUTPUT_ENABLE_REGISTER ON -to fd` (acap.qsf) Quartus duplicates that stage's OE register into
the FD IOEs too (fit report: Output Register yes, Output Enable Register yes on all 8 FD pads), so FD /
SLWR pad slack is identical to acap's at every drive setting (+5.19 / +2.81 / +4.97). Hence the FD A/B
is also built as diag images (`acap_diag_fdslow`, `acap_diag_fd16`): the hardware round can read the
step detector's counts under each drive setting directly (`DIAG=1 scripts/hw/round13-drive.sh lines`).

### 8.4 A/B images for round 13 (not in the manifest: load with `--dev-image`; each .lint passes)

| Image | Differs from | Question | Build |
|---|---|---|---|
| `acap_fdslow` | acap: FD + FIFO strobes 24 mA **slow** | Do the 48 MHz FD / strobe edges cause the residual LONG lines (handoff 3.2 (b))? Slow slew is the vendor's knob | `DRIVE=acap_fdslow fpga/acap/build.sh` |
| `acap_fd16` | acap: FD + FIFO strobes 16 mA fast | Less current, almost the same edge (+0.23 ns); a weaker effect than slow slew | `DRIVE=acap_fd16 fpga/acap/build.sh` |
| `acap_sda24` | acap: SDA 24 mA fast (pre-2026-12-19) | Is I2C as clean at 4 mA slow (the new default)? | `DRIVE=acap_sda24 fpga/acap/build.sh` |
| `aplay_vpo24` | aplay: VPO 24 mA fast (pre-2026-12-19) | Does VPO 4 mA slow (new default) remove or add picture errors, per model (row 1)? | `DRIVE=aplay_vpo24 fpga/aplay/build.sh` |
| `dv_pci16` | dv: PCI 16 mA fast | Altera's EP1C3 PCI setting vs the vendor's 24 mA (row 2) | `DRIVE=dv_pci16 fpga/dv/build.sh` |
| `acap_diag_fdslow`, `acap_diag_fd16` | acap_diag: as acap_fdslow / acap_fd16 | the same FD question, with package B's stray-edge counters | `DRIVE=acap_diag_fdslow fpga/acap/build.sh diag` (`_fd16` likewise) |

Viability: all five meet timing with margin in the model; acap_fdslow has the least (+2.70 ns at
10 pF, +2.40 ns at 25 pF, before board skew; 8.2). Not built: a 48 MHz FD at 4 or 8 mA (phase 0 broke at
4 mA; 8 mA fast is +0.84 ns but its real edge into the FX2 load is the 4 mA problem again, guess), and SDA
variants of the other images (the bus and the pad are the same in every image; acap is enough).
A/B confound: acap_fdslow / acap_fd16 use seed 2, acap and acap_sda24 seed 1 (no seed passed the lint
for all of them);
the FD / SLWR pads sit in IOE registers in all of them, so the pad timing is placement-independent.

### 8.5 Hardware test plan (round 13): `scripts/hw/round13-drive.sh`

1. **`lines`** (500, the main test; stable source with the codec running): interleaved rounds of
   `acap`, `acap_fdslow`, `acap_fd16`, `acap30` (default 6 rounds x 300 s each = 30 min per image; with
   `DIAG=1` the same four as acap_diag builds, so the step detector counts stray LLC edges too), each
   after `fw-power cycle` + `fw-fpga-load`; LONG / SHORT lines per hour from the `fw-acap-capture`
   summary. Pass: every run RESULT OK; goal 0 LONG / h on the default. Decision: if `acap_fdslow` (or
   `acap30`) is clearly lower than `acap`, the FD edges (or the 48 MHz IFCLK) are the cause: make that
   setting the default (the table is one line) or move acap to the PLL-compensated output clock (8.2)
   for margin; if all are equal, FD drive is ruled out (then acap_diag, package B).
2. **`sda`**: `acap` vs `acap_sda24`, 2,000 loops of SAA7113 write / read-back (register 0a, restored),
   ADV7179 and FPGA register reads. Pass: 0 errors, 0 mismatches at 4 mA slow.
3. **`aplay`** (two boxes: player -p = 700 or Deluxe, capture -c = 500): `aplay` vs `aplay_vpo24`, 60 s of
   generated lines + tone while the 500 captures with acap, then 10 codec starts. Pass: player RESULT OK,
   0 SHORT / LONG on the capture box, the picture as sent (no tears), all starts OK. Per model as player.
4. **`dv`**: `dv` vs `dv_pci16`, 3 interleaved rounds: `fw-dv-capture` 60 s from the other box's DV
   playout + a config-ROM / bus-reset script. Pass: both RESULT OK, 0 DBC breaks / USB loss, no fault
   notice. Then pick 24 or 16 mA for PCI (and the same for dvout).
5. Regression of the new defaults (handoff 4.2 runs anyway): acap 40 codec resets, araw coder run, aplay
   10 starts, dv rev 4 recheck, all with the rebuilt images.

### 8.6 For the other packages

- **dvout (package C):** table entry `dvout : dv` already in drive-table.txt (PCI 24 mA fast, FD + FIFO
  24 mA slow at 30 MHz, SDA 4 mA slow). Its build.sh must append `drive_table.py qsf dvout` to the .qsf
  (as fpga/dv/build.sh) and lint with `--drive dvout`; if dv_pci16 wins, change the dv line only (dvout
  inherits).
- **acap_diag (package B):** `fpga/acap/build.sh diag` / `diag30` use the table entries
  `acap_diag : acap` and `acap_diag30 : acap30`; the FD variants descend from acap_diag.
- **Docs naming `--lowdrive`:** updated 2026-12-19 (acap-image 12 / "Lint", aplay-image 2, board-unknowns, own-bitstreams-plan phase-0 row, pinmon / pciprobe READMEs).

### 8.7 Pre-hardware review fixes (2026-12-19)

**Lint (`scripts/re/lint_rbf.py`).**
- **Hard floors, independent of the table** (pad lists copied into the lint on purpose, so a table edit
  cannot relax them), checked on both the fit report and the decoded bitstream: AC-link 57 / 61, when
  driven, at most 4 mA; FD 1-7, 144 and the FIFO strobes / address 127, 128, 130-133 at least 16 mA; PCI
  pads at least 16 mA (`dv_pci16` passes); VPO 47-53, 55 driven only if the image's table lists it.
- **No silent default:** a driven pad that the image's table does not list fails (it used to be accepted at
  24 mA fast). Every shipped image lists all its driven pads, so nothing changed for them.
- **Bitstream gate cannot pass empty:** the decoded driver set must be non-empty, equal to the fit
  report's Output + Bidir pads, and within --allow + --od.
- **--table FILE** (not the default table): the gates run, but no `.lint` is written or removed.
- **.lint**: two lines after `pullup=`: `drive=NAME` (the table entry checked) and `drive_table=` (first 16
  hex of the table file's SHA-256). The host parser (`pin_fpkt_lint_parse`) ignores keys it does not know;
  a test case with the new lines is in `tests/engine/test_pin_fpkt.c`. No host change.
- Checked: `acap_all.rbf` (AC-link 24 mA fast) fails the floor on both gates; a table copy without SDA
  fails "does not list it"; an identical table copy passes without writing a `.lint`.
- **Re-linted (lint only, no Quartus; CRCs unchanged):** acap, acap30, acap_fd16, acap_fdslow, acap_pll,
  acap_sda24, araw, araw30, araw_pll, aplay, aplay30, aplay_vpo24, dv, dv_pci16, pciprobe, pinmon,
  pinmon_pu: all PASS, `.lint` now with `drive=` / `drive_table=dd64fbb499bc4915`. The four acap_diag images
  were rebuilt (acap-image.md 14.9).
- **dvout** (package C, merged 2026-12-19): `fpga/dvout/build.sh` now appends `drive_table.py qsf dvout`
  (the hand-written SLOW_SLEW lines in dvout.qsf removed), lints with `--drive dvout`, and takes `DRIVE=` /
  `TAG=` like the others. SDA is now 4 mA slow (it stayed at 24 mA in the worktree). Rebuilt: seed 3
  (dvout.qsf), 2,866 LEs (98 %), ifclk setup +6.90 ns at 30 MHz, hold +0.82 ns, lint PASS, crc 0c8b952f.
- **Stale images:** the `.lint` of images built before the drive table was renamed to `.lint.stale` (the
  `.rbf` kept; `--dev-image` now refuses them): `acap/out/acap_all` (AC-link 24 mA fast, the known LLC
  aggressor), `aplay/out/aplay_ps18600`, `aplay_ps18980`, `aplay_ps19350` (SLRD phase sweep), `dv/out/dv_48`
  (revision 1, timing check only), `dv_rev2`, `dv_rev3`. None is meant to be loaded again; rebuild through
  build.sh if one is needed.

**aplay VPO at 4 mA slow, 25 pF** (analysis copy of aplay, seed 1, `OUTPUT_PIN_LOAD 25 -to vpo`, slow model):
VPO data path (IOE register `pr` -> vpo) setup **+4.53 ns**; the worst VPO path is the output enable
(`oer`, a core register, changes only when the pixel bus is switched on) at **+2.59 ns** (10 pF: +3.07);
hold +25.0 ns (slow) / +19.07 ns (fast model). So 4 mA slow keeps >= 2.5 ns at 25 pF against the
ADV7179's setup (output delay -max 3.5 ns).

**FX2 SLWR setup (tSWR): re-check when the datasheets are back.** 8.2 uses tSWR = 10.4 ns (slave FIFO
synchronous write, IFCLK sourced by the FX2). The review notes a possible **18.1 ns** for internally
sourced IFCLK in another table of the datasheet. Our SLWR setup slack under both (the .sdc has
`set_output_delay -max 10.4` on slwr; 18.1 takes 7.7 ns more):

| Image (SLWR 128) | tSWR 10.4: 10 pF / 25 pF | tSWR 18.1: 10 pF / 25 pF |
|---|---|---|
| acap (24 mA fast) | +5.08 / +4.78 | -2.62 / -2.92 |
| acap_fd16 | +4.85 / +4.40 | -2.85 / -3.30 |
| **acap_fdslow** (24 mA slow) | **+2.70 / +2.40** | **-5.00 / -5.30** |
| 30 MHz images (24 mA slow) | +14.48 | +6.78 |

If 18.1 ns applied, every 48 MHz image would miss SLWR setup on paper, yet acap at 48 MHz has captured
for hours without a packet error, so 10.4 ns is very likely the right row (guess, until the datasheet is
read again). acap_fdslow has the least margin under either figure. Same check for tSFD (FD setup, 9.2 ns).
