# 700-USB board: FPGA (U4, EP1C3T144) nets recovered from photos

Source: the registered high-resolution photos of the 700-USB board (`docs/board-photos-highres/`, private,
50 px/mm, top and mirrored bottom registered to ~0.05 mm). Coordinates below are pixels in `top.png` /
`bottom_mirrored.png`. Pin functions of the other chips are paraphrased from their datasheets (FX2LP
CY7C68013A 56-QFN, SAA7113H, EMP202, ADV7179 LFCSP-40, FW322 07 T100 as the proxy for the FW3226) and from
`fpga-pinout-re.md` section 3 for the EP1C3. Annotated crops for checking are in
`docs/board-photos-highres/traces/` (gitignored); scripts are in `scripts/pcb/` (`chips.py` holds the
pad coordinates of every IC; `annot.py`, `pair.py`, `profile.py`, `tracer.py`).

**Status: partial.** This pass resolved the FX2 data bus and flag side, the 140-144 corner, the ST5/ST13
headers, the SAA7113 series resistors and the FW3226 orientation. Most other nets are only partly visible.
Main reason: the board has 4 layers, and many FPGA pins (all of the left side 10-36, the right side, the
JTAG and config pins) leave their pad **inward under the FPGA body** to vias. The top-layer stub between pad
and via is hidden by the package, and some routes continue on the inner layers. Those nets cannot be
finished from photos alone. A continuity session closes them quickly (estimate at the end).

Confidence: **high** = followed end to end on visible copper; **medium** = strong, but one short segment is
hidden (usually the last 15-25 px under the U4 silkscreen outline, or an under-package stub to a via);
**low** = inferred (pattern, proximity, hypothesis fit).

## 1. Board facts established on the way

| Fact | Evidence | Confidence |
|---|---|---|
| U4 pad rows: left x=1825 (pins 1-36, y 3236.3..4117.0), bottom y=4215 (37-72, x 1940.3..2816.0), right x=2920 (73-108, y 4118.9..3260.8), top y=3165 (109-144, x 2816.3..1938.5); pitch 25.1-25.2 px | periodogram on each lead row + corner counts (`leadfit.py`) | high |
| FX2 orientation as in `align-notes.md` (pin 1 at the top side, right end; 1-14 along the top right to left, 15-28 down the left side, 29-42 along the bottom, 43-56 up the right side) | VCC pin 17 to C140, pin 32 to C149, pin 41 (GND) to a via next to its pad, the PB0-PB6 bundle leaves pins 18-24, crystal Q3 above the top side | high |
| **FW3226 (U3) pin 1 is at the TOP-RIGHT corner** (top side, right end), not bottom-right as `align-notes.md` assumed. Pins 1-25 run along the top right to left, 26-50 down the left side, 51-75 along the bottom, 76-100 up the right side | the 56-ohm 4-resistor pack RN2 (1394 cable termination) sits on the right side at the height of pins 77-86 (TPA/TPB); the FW3226 crystal Q1 is top-right, next to pins 93/94 (XI/XO); the FPGA bus arrives at the top-left, left and bottom-left sides, which is where PCI pins 13-69 then lie. With the bottom-right choice TPA/TPB would face the FPGA and PCI would face the 1394 jack | medium-high |
| SAA7113 VPO[7:4] (pins 12-15) go through **RN5** (4 x 47 ohm), VPO[3:0] (pins 19-22) through **RN6** (4 x 47 ohm), LLC (pin 17) through **R53**; C87 decouples pin 18; pins 16/18 each drop to a via | short top traces between the top row of U6 and the packs | high |
| The other side of RN6 (four pads, top row) goes to four vias at (4800,4915), (4835,4945), (4865,4975), (4895,5005). On the bottom these vias carry a 4-trace bus that runs north (x 4640-4780) with 4 more traces to the ADV7179 area; on the top the same vias have traces running west toward the FPGA bundle | `12_rn6_vias_top_bottom.jpg`, `13_bottom_bus_to_saa_enh.jpg` | medium |
| Top bundle FPGA -> SAA7113 area: 13 traces at x=4700 (y 4712..5008) | profile across the bundle | high (count), order not mapped |
| ST5 is wired as an Altera ByteBlaster-style JTAG header (signals on 1/3/5/9, ground spokes on 2/10) | section 4 | medium |
| EMP202 (U1) bottom-side pins 1-12 (crystal, AC-link, reset) go to a row of series resistors (100 ohm and others) just below the chip before joining the bundle | `16_emp202_pinout.jpg` | high for the resistors, nets beyond not traced |

## 2. FPGA pin table (what is known)

### 2.1 FX2 interface (priority 1)

| FPGA pin | Net / other end | Path notes | Confidence |
|---|---|---|---|
| 1 | FX2 pin 24 = PB6 = **FD6** | 7-trace top-layer bundle: FX2 pins 18-24 exit west, run south at x 1369-1480, turn south-east and reach U4 pins 1-7. The bundle has no crossings, so order is preserved: FX2 24 is the rightmost vertical (x 1480) and the topmost diagonal. The tracer follows x=1480 to the pin-1 pad | medium-high |
| 2 | FX2 23 = **FD5** | same bundle | medium-high |
| 3 | FX2 22 = **FD4** | same bundle | medium-high |
| 4 | FX2 21 = **FD3** | same bundle | medium-high |
| 5 | FX2 20 = **FD2** | same bundle | medium-high |
| 6 | FX2 19 = **FD1** | same bundle | medium-high |
| 7 | FX2 18 = **FD0** | same bundle (the last ~20 px of each trace into pads 1-7 are under the U4 outline silkscreen) | medium-high |
| 144 | FX2 25 = PB7 = **FD7** | FX2 25 -> via (1654,2302), just inside the FX2 pad row: the stub under the QFN is inferred. Bottom trace x~1650 runs south to via1 (1715,2875); a top diagonal runs from via1 to pad 144 (traced). FX2 25 also has a top stub to a tented via at (1555,2307) | medium |
| 141 | FX2 29 = CTL0 = **FLAGA** | FX2 29 runs south at x 1650, then a top diagonal to pad 141 (both ends seen, last 15 px under silk) | medium-high |
| 140 | FX2 30 = CTL1 = **FLAGB** | FX2 30 runs south at x 1670 in the same family to pad 140 | medium-high |
| 139 (138?) | FX2 31 = **FLAGC** and FX2 33 = PA0 (probably) | both traces run under the C149 silkscreen box, emerge at (1688,2630) and (1754,2700) and join the same diagonal family east of the 140/141 traces. They pass under the C162 box before the U4 pads | low |
| 142, 143 | **not FX2 flags**: two bottom-layer traces from the north (y~1600, toward the ADV7179 / I2C area) drop at via3 (1800,2872) -> 142 and via2 (1757,2847) -> 143 | via2/via3 -> pads traced on top; bottom traces traced north to y~1650, then lost toward the top edge | medium for the routing, low for "I2C SCL=142 / SDA=143" (fits the bitstream: 143 bidir, 142 input) |
| 128-133 (6 pads; 127 possible) | FX2 strobes: FX2 35 = PA2/**SLOE**, 37 = PA4/**FIFOADR0**, 39 = PA6/**PKTEND**, a trace that comes up from the bottom layer at via (1847,2497) (FX2 36 = PA3 or 38 = PA5/FIFOADR1 through a via under the QFN), and one or two more | the traces leave FX2 35/37/39 south, turn east at y 2690-2790 under the C105/C143/C162/C189 labels, then run south between C189 and C159 as **6 parallel traces at x 2236, 2255, 2273, 2293, 2312, 2336** and fan out under the U4 outline onto six adjacent pads. The fan fits 128-133 slightly better than {127,128,130-133}; the outline silkscreen hides the last 20 px | medium (group), low (per-pin order) |
| ? | FX2 40 = PA7/**FLAGD** | top trace east along y~2690 to via (2374,2744), then lost (inner/bottom) | low |
| ? | FX2 34 = PA1 | top: south, then east to via (2032,2930); bottom: south to vias at about (2040,3380-3450) under the U4 body near its top-left corner, so it probably ends on a pin among 1-8 / 140-144 inner ends. Not resolved | low |
| ? | FX2 42 = RESET# | wide trace south toward C105 (RC reset network) | n/a |
| 16 (CLK0) | FX2 13 = **IFCLK**? | **not traced**: FX2 top-side pins 1-14 are hidden by parts/silkscreen and leave on inner/bottom layers; U4 pins 10-36 have no visible top-layer exit | unknown |
| 13, 14, 24, 86, 87 (DATA0, nCONFIG, DCLK, CONF_DONE, nSTATUS) | FX2 port A/D GPIOs | bottom layer, partly: (a) via (1966,2220) under the FX2 near pins 50-51 (PD5/PD6) -> bottom trace x~1912 -> via (1940,3818) under U4 next to pins 23-24 (MSEL1/DCLK); (b) **two bottom traces from the FX2 area run diagonally under U4 to vias at about (2814,3776), next to pins 86/87 (CONF_DONE/nSTATUS)**; (c) via (2066,2252) (FX2 right side, near 48-49) -> x~1931 -> via (1952,3380) near U4 6/7 | low |
| ? | FX2 SLRD (1) / SLWR (2) | not traced (top side of FX2, hidden) | unknown |

FX2 side notes: SCL/SDA (FX2 15/16) leave north-west on top to RN4 (a resistor pack: the I2C pull-ups, likely)
and on toward the ST13 area. FX2 17 -> C140, 32 -> C149 (decoupling).

### 2.2 SAA7113 (priority 2)

| FPGA pin | Net | Notes | Confidence |
|---|---|---|---|
| (47-55 group) | VPO[7:0] **after the 47-ohm packs** (RN5 = VPO7-4, RN6 = VPO3-0) | The FPGA-side node of RN6 also connects, through vias and the bottom layer, to the bus going north to the **ADV7179**. So the VPO bus, the FPGA pads and probably the ADV7179 P[7:0] form one shared bus, with the 47-ohm packs between the decoder and everything else. This matches the bitstream note that the render image drives 47-55 (playout into the ADV7179 over the same wires): the SAA7113 VPO outputs must be tri-stated (I2C OEYC/OEHV bits) before the FPGA drives them | medium for the topology |
| 48 | goes south, diagonal, then east along y~4805 (the lowest trace of the bundle toward U6/U1) | traced on top to x~2950 | medium (route), net not tied to a VPO bit |
| 49 | via (2290,4510) -> bottom diagonal south-east -> vias (2712,4842)/(2775,4855) | traced | medium (route) |
| 47 (DPCLK7) | probably via (2243,4554) | exit hidden by the C187 box | low |
| 50, 51, 52 | south from the pads (traces at x 2266, 2292, 2318), into the area under the C177 label/box | not followed | low |
| 134 (DPCLK) | LLC via R53? | not traced | unknown |
| RTS0/RTS1/RTCO (U6 25-27) | four bottom traces from the north end at vias under the U6 body near its top-left corner, (4925,5435), (4965,5395), (5005,5365), probably the left-side pins 23-27 (SDA, SCL, RTCO, RTS0, RTS1). Their FPGA end is not found | low |
| U6 CE (40) | probably the long bottom trace from FX2 via (1932,2320) (FX2 PD0 or PD1): it runs down the left edge of U4, diagonally past ST5 and along y~5700 to via (5126,5710) under U6. The firmware uses PD0 for the SAA7113 reset | low-medium |

### 2.3 EMP202 (priority 3)

Not resolved. Pins 2/3 (crystal), 5 (SDATA_OUT), 6 (BIT_CLK), 8 (SDATA_IN), 10 (SYNC) and 11 (RESET#) sit on the
bottom side of U1 and go through a row of small series resistors (several marked 100 ohm) before joining the
east-west bundle at y 4600-4800. Their FPGA ends (hypotheses 93, 57, 59, 61) were not reached.

### 2.4 ADV7179 (priority 4)

Pinout as placed: pin 1 at the bottom side, left end; bottom 1-10 (1 CLOCK, 3-5 P5-P7), right side
11-20 bottom to top (13 HSYNC, 14 FIELD/VSYNC, 15 BLANK, 20 RESET), top 21-30 right to left (21 SCLOCK,
22 SDATA), left 31-40 top to bottom (32 SCRESET/RTC, 35-39 P0-P4). The pads leave through vias right next to
the package, into a bottom-layer bus (horizontals at y 1600-1800 under the chip). That bus runs east, then
south (x 4300-4800) to the SAA7113/RN6 area (section 1). The FPGA ends of CLOCK/HSYNC/VSYNC/BLANK are not
traced.

### 2.5 FW3226 PCI (priority 5)

- Orientation corrected (section 1). With pin 1 top-right, PCI AD31-AD23 (pins 13-25) are on the top side's
  left half and receive the long bundle that loops from the FPGA's top-right over y 1880-2050. Pins 26-50
  (AD22..CBE1, FRAME#..STOP#, PERR#, SERR#, PAR) are on the left side, facing the FPGA's diagonal bundle.
  Pins 51-69 (AD12..AD0, CBE0) are on the bottom-left. This matches the geometry the section-12 order
  guess assumes, so it is **compatible with "FPGA 125..67 run along FW 13..69 in reverse"**. No individual
  pin pair was checked.
- **PCLK (FW pin 11)**: the top pads around pins 10/11 meet a small copper area with a via at about
  (4300,2262), under capacitor C48, so the clock arrives on another layer (or through C48 as a termination).
  Source not found. FW pins 1-10 (ROM_CLK/ROM_AD, INTA#, PRST#, GNT#, REQ#, PME#) go north to the resistor
  group R25/R80/R69/R27 (pull-ups).

### 2.6 JTAG and headers (priority 6)

See section 4. The four ST5 signal traces come from four vias under the lower-right corner of U4:
(2785,3975) -> ST5 1, (2725,3960) -> ST5 3, (2760,4046) -> ST5 5, (2730,4010) -> ST5 9. All four traced on
the bottom. The hop from these vias to U4 pins 88/89/90/95 is hidden (under the body or inner layer).

## 3. Agreement with the bitstream hypotheses (`fpga-pinout-re.md` section 12)

| Hypothesis | Verdict | Note |
|---|---|---|
| FX2 FD[7:0] = FPGA 1-7 + 144 | **confirmed** (medium-high) | bit order: **144 = FD7, 1 = FD6, 2 = FD5, 3 = FD4, 4 = FD3, 5 = FD2, 6 = FD1, 7 = FD0**: one run around the corner, MSB at 144 |
| FX2 strobes on 127, 128, 130-133 | **consistent, not proven** | 6 traces from the FX2 strobe/FIFOADR pins land on 6 adjacent pads in 127..133. Whether 129 or 127 is the one skipped is hidden under the U4 outline. Measure 129 first |
| PCI to the FW3226 on 67-79, 82-85, 91, 94, 96-100, 103-114, 119-123, 125 | **consistent** (geometry), unchecked per pin | the FW3226 pin-1 correction puts PCI on the sides that face these FPGA pins |
| 124/126 REQ#/INTA#, 129 GNT#/RST# | unknown | see the strobes row for a possible conflict on 129 |
| SAA7113 VPO = 47-53, 55 | **partly supported** | pins 47-52 leave toward the SAA7113 bundle or vias; VPO passes 47-ohm packs; the FPGA-side node is shared with the ADV7179 bus (explains the render-mode drive of the same pads) |
| LLC on 134 | unknown | LLC goes through R53; FPGA end not traced |
| IFCLK on CLK0 (16) | unknown | inner/bottom routing |
| BIT_CLK on CLK2 (93) | unknown | |
| AC'97 out on 57/61, SDATA_IN on 59 | unknown | |
| 143 = I2C SDA | **supported** (medium-low) | 142 and 143 arrive together through vias from a two-trace bottom pair coming from the north (the I2C side of the board). 142 is probably SCL |
| 139-142 = FX2 flags | **partly refuted** | flags are on **141 (FLAGA), 140 (FLAGB)** and probably 139 (FLAGC). 142 is not a flag (it is the I2C partner of 143). FLAGD (FX2 40) leaves through a via, FPGA end unknown |

## 4. Header pinouts

**ST5 (2x5, 2.54 mm, pin 1 = square pad, top-left in the top view at (3036,4990); odd pins in the left
column, top to bottom 1,3,5,7,9; even pins in the right column 2,4,6,8,10):**

| ST5 pin | Connection seen | Likely function (ByteBlaster pattern) |
|---|---|---|
| 1 | bottom trace from via (2785,3975) under U4 | TCK (U4 88) |
| 2 | thermal spokes into the bottom pour | GND |
| 3 | bottom trace from via (2725,3960) | TDO (U4 90) |
| 4 | no visible trace (probably an inner power plane) | VCC (3.3 V), unverified |
| 5 | bottom trace from via (2760,4046) | TMS (U4 89) |
| 6 | none visible | NC |
| 7 | none visible | NC |
| 8 | none visible | NC |
| 9 | bottom trace from via (2730,4010) | TDI (U4 95) |
| 10 | thermal spokes into the bottom pour | GND |

Confidence: the trace-to-header-pin mapping is high (bottom layer, followed end to end). The function names
and the U4 pin numbers are low-medium: pattern match only, the U4 end is hidden.

**ST13 (1x4, 2.54 mm, at y~2800, x 360 / 485 / 610 / 735; square pad = the right-most, x 735):**
the silkscreen under the pins reads S, G, 3, S from left to right, i.e. SCL, GND, 3V3, SDA as printed (left =
SCL per `align-notes.md`). The two outer pins have traces north: the left one on the bottom layer toward a via at
(520,2045) and a track east along y~2030, the right one on top. Both head toward the FX2 I2C / RN4 area. The 3V3
pin has a top trace north. Not followed to the end: medium for the pin order, low for the routing.

## 5. Surprises

1. **FW3226 pin 1 is top-right**, so `align-notes.md` and anything derived from its FW3226 pin positions
   are rotated by 90 degrees.
2. **The decoder bus is shared with the encoder.** VPO leaves the SAA7113 through 47-ohm packs. The FPGA
   side of those packs also runs, on the bottom layer, to the ADV7179 corner of the board. Playout (render)
   therefore drives the same wires the SAA7113 drives in capture: keep VPO tri-stated in the SAA7113
   during playout and never enable both.
3. **FD bit order is reversed** relative to pin order (FD7 on 144, FD0 on 7).
4. **142/143 are not flags** but a pair from the I2C side of the board.
5. **Most FPGA left-side and right-side pins route inward**, under the package, to vias. Several long
   bottom-layer traces run under the FPGA (FX2 area to vias near pins 23/24 and 86/87, and to the SAA7113),
   so the FX2 GPIO -> config/reset wiring is on the bottom/inner layers.
6. ST5 is a JTAG header but its traces come from vias at the FPGA's lower-right corner, about 5 mm from the
   JTAG pads 88-95: the last hop is on an inner layer or under the package.

## 6. Open items and effort

Photos alone cannot finish: anything that leaves through a via under the U4 or FX2 package (U4 pins 8-36,
73-108 except the PCI fan-out, FX2 pins 1-14 and 43-56), and nets that change to the inner layers.

| Item | By photo | By continuity (board unpowered, meter in beep mode, the pad list in `scripts/pcb/chips.py`) |
|---|---|---|
| Per-pin order of the 6 strobes (127-133), FLAGC/FLAGD/PA0/PA1 ends | 2-3 h, may stay ambiguous | 15 min |
| IFCLK, SLRD/SLWR, config lines (13/14/24/86/87), FX2 PD lines | not feasible | 30 min |
| SAA7113 VPO[7:0] + LLC + RTS0/RTS1/RTCO to U4 | 3-4 h (13-trace bundle, two layers) | 20 min (beep from each RN5/RN6/R53 outer pad and U6 25-27) |
| EMP202 AC-link (5 nets) | 2 h | 10 min |
| ADV7179 P[7:0], CLOCK, sync, RESET | 3-4 h (bottom-layer bus) | 20 min |
| FW3226 PCI (46 nets + PCLK) | 5-8 h | 45-60 min (3-4 spot checks validate the order guess in 5 min) |
| JTAG U4 88/89/90/95 <-> ST5, ST5 pin 4 | not feasible | 5 min |
| **Total** | **~15-20 h, with gaps left** | **~2.5-3 h for the full table** |

Recommended next step: a continuity session in this order: U4 129 and 127 against the six FX2 strobe pads;
U4 16 against FX2 13; U4 13/14/24/86/87 against FX2 PA/PD pads; RN5/RN6/R53 outer pads against U4 47-55
and 134; U1 6/10/5/8/11 against U4 93/57/61/59; FW3226 11, 13, 37, 46, 69 against the guessed U4 pins.
