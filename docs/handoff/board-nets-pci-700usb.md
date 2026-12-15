# 700-USB board: FW3226 (U3) PCI bus to the FPGA (U4) from photos

Source: the registered photos `docs/board-photos-highres/top.png` / `bottom_mirrored.png` (private, 50 px/mm).
Coordinates are pixels in those images. Annotated crops: `docs/board-photos-highres/traces/pci/` (gitignored, numbered
01-22). Machine-readable candidates: `scripts/pcb/netapp/pci_candidates.json`. U3 pin names follow
`fw322-07-pinout.md`, with pin 1 at the top-right corner (confirmed again: the leads end at pin 1 at x 4561).

Confidence: **high** = followed end to end on visible copper; **medium** = the bundle was followed with matching
trace counts at several cross-sections, and both ends were seen, but the last 20-30 px into the U4 pad are under the
U4 outline silkscreen (so the result rests on order inside the bundle); **low** = inferred from bundle order,
proximity or the bitstream, or a via hop onto an inner layer.

**Status.** No pin was followed truly end to end on its own: every route ends under the U4 outline silkscreen. The
upper bundle (11 traces) and the U3 51-69 bundle (14 traces) are solid as bundles. The middle bundle (U3 26-41) and the
pins that hop through vias are not resolved.

## 0. Correction to `scripts/pcb/chips.py` (affects the net tracer)

**The U4 right side (pins 73-108) has the wrong end point.** `chips.py` puts pin 108 at y 3260.8, which gives a
pitch of 24.5 px. The leads actually run from 4118.9 (pin 73, correct) to about 3238 (pin 108), a pitch of 25.15 px,
like the other three sides. See crop `21_u4_right_pitch_check.jpg`, drawn with the corrected value: every marker sits on
a lead, and the top lead is 108. The old markers are off by 0.3 pitch at pin 86, 0.5 at pin 93 and a full pitch
at pin 108. **Fix:** `(73, 108, (2920, 4118.9), (2920, 3238.6), (1, 0))`. Any right-side U4 pin above about 90
that was probed by clicking its marker in the net tracer may be off by one. This needs a re-check. The measured
86/87 (CONF_DONE/nSTATUS) are close enough, and 93 (CLK2) is borderline. All U4 right-side numbers in this file use
the corrected positions.

## 1. Bundle structure

| Bundle | U3 pins | Route (top layer unless noted) | U4 end |
|---|---|---|---|
| **Upper** (11 traces) | 6, 7, 8, 13, 14, 15, 16, 18, 19, 20, 21 | North from the U3 top side. 6/7/8 run between the empty C88 footprint and the R25/R27 resistor box. 13 runs east of C21, and 14/15/16 run west of it. All turn west along y 1866-2060 (11 horizontals at x 3820), then SW in a 45-degree diagonal (11 traces at (3160..3292, 2510..2642)), then split near (2950,2700) | 1 trace → horizontal y 2700 → 124; 5 horizontals y 2830-2902 → 123-119; 5 diagonals → 114, 113, 112, 110, 109. A 6th diagonal from via (3053,2890) slots in between and lands on 111 |
| **Middle** (12-13 traces) | 26?, 28, 29, 30, 31, 34, 35, 36, 37, 39, 40, 41 + via (3602,2850) | West from the U3 left side (horizontals y 2405-2820, around the C37/C31/C186 labels), SW diagonal parallel to the upper bundle, separated from it by a wide copper strip with stitching vias, then south as 13 verticals at x 3177-3432 (y 2905) | 5 → diagonals into 108-104 above C160; 2 → under the C160 label (103, 102?); 36 → via (3195,3278); 37 → via (3204,3416); 39/40/41 → toward the RN1 label/pack, then 96-100; the via-(3602,2850) trace → long diagonal to (3172,3650), near R68 / pins 91-92 |
| **U3 42-50 group** | 42, 44, 45, 46, 47, 48, 49, 50 | SW south of C30, past RN3 (10 k x 4 pack, "103") and down the left side of the mounting hole | 3 verticals (x 3330-3375) → horizontals y 3814/3839/3865 → **85/84/83**; 2 end at vias (3328,3250) and (3331,3405); the rest end at RN3 / R64 / R68 (not resolved) |
| **Lower** (14 traces) | 51, 53, 54, 55, 56, 58, 59, 60, 61, 63, 64, 65, 68, 69 | South from the U3 bottom side (between C10, C25, the empty R73 footprint and C38), SW diagonal (NW group of 8 + SE group of 6), then west | NW group: horizontals (pitch 25, aligned with the pads) → **82, 79, 78, 77, 76, 75, 74, 73**; SE group: 6 lines at y 4245-4380 → U4 bottom side **72-67**. 80 (GND) and 81 (VCCIO) take a copper pour between them |

Bundles on one layer cannot cross, so order is preserved in each one. The mapping below follows from that. A
bundle heading west turns SW with its north member on the NW side; turning south, the NW member becomes the westmost.

## 2. Pin table

| U3 pin | Signal | → U4 (best; alt) | Path notes | Conf. |
|---|---|---|---|---|
| 3 | ROM_CLK | resistor row R25 / (R80 empty) / R27 | goes north to the lower resistor row (two populated "103" = 10 k, middle footprint empty). No EEPROM package was found near U3 on either side, so the GUID probably comes from defaults or the driver | low |
| 4 | ROM_AD | same | same | low |
| 5 | TEST0 | GND via (4458,2290) | via right above the pad | medium |
| **6** | **INTA#** | **124** | outermost trace of the upper bundle (y 1866 → y 2700 → vertical x 2446). **124 is measured to FX2 PA7/FLAGD**, so INTA# probably goes to both the FX2 and the FPGA; the bitstream has 124 as an input in ohci | medium |
| **7** | **PRST#** | **123** | 2nd trace of the upper bundle → horizontal y 2830 → vertical x 2469 | medium |
| **8** | **GNT#** | **122** | 3rd; runs up along the right edge of the C88 box → horizontal y 2848 → vertical x 2491 | medium |
| 9 | REQ# | 126; 125 / 111 | no top trace. Probably an inward stub under the package to via (4390,2440) (or (4348,2440)), then bottom north to a via at one end of the **empty footprint C88** ((4337,2050) / (4345,2215)), then an inner layer | low |
| 10 | PME# | none seen | no top trace; may share one of the under-U3 vias, or be unconnected / pulled up | low |
| **11** | **PCLK** | 125; 16 (IFCLK net); 92 | no top trace; one of the vias (4348,2440)/(4390,2440). The bottom trace goes to via (4345,2215), right below the empty C88 footprint (C88 looks like a clock-termination cap site; its other end sits on via (4337,2050)). The source is on an inner layer. Not resolved | low |
| 13 | AD31 | **121**; 125 | 4th of the upper bundle → y 2866 → vertical x 2516 | medium |
| 14 | AD30 | **120** | 5th → y 2884 → x 2541; the exit from the pad near C21 is unclear | medium |
| 15 | AD29 | **119** | 6th → y 2902 → hidden under the left edge of the C172 box into 119 | medium |
| 16 | AD28 | **114** | 7th → first of the diagonals right of C158 | medium |
| 18 | AD27 | **113** | 8th | medium |
| 19 | AD26 | **112** | 9th | medium |
| 20 | AD25 | **110** | 10th (via-(3053,2890) trace in between → 111) | medium |
| 21 | AD24 | **109** | 11th, innermost | medium |
| 23 | C/BE3# | 111; 125; 112 | pad → via V1 (3972,2205) → bottom trace east → joins the bottom-layer bundle that runs under U3 | low |
| 24 | IDSEL | 125; 111 | pad → via V2 (3927,2274); no bottom trace, so it continues on an inner layer (direct FPGA pin or a resistor to an AD line, not visible) | low |
| 25 | AD23 | 111; 125 | pad → west at pad level → NW → long top trace west along y≈2255 → via (2548,2245) → bottom → toward via (2190,2230) (FX2 side?). Doubtful, check | low |
| 26 | AD22 | 108; 111 | pad → NW to the top of the C37 box → horizontal y 2405 west; at (3525,2405) it seems to merge into the wide strip between the bundles, so membership of the middle bundle is uncertain | low |
| 28 | AD21 | 107; 108 | middle bundle (y 2490) | low |
| 29 | AD20 | 106; 107 | y 2513 | low |
| 30 | AD19 | 105; 106 | y 2537 | low |
| 31 | AD18 | 104; 105 | y 2560 (under the top edge of the C31 box) | low |
| 34 | AD17 | 103; 104 | y 2640 | low |
| 35 | AD16 | 103; 100 | y 2660; one of the two traces that pass under the C160 label. The second would land on 102 = VCCIO, which is impossible, so the middle-bundle map is uncertain by one position | low |
| 36 | C/BE2# | 103 / 100 / 111 | y 2680 → vertical x 3200 → via (3195,3278) → bottom/inner | low |
| 37 | FRAME# | 100; 99 | y 2700 → vertical x 3225 → via (3204,3416) | low |
| 39 | IRDY# | 99; 98 | y 2785 → x 3245 → toward the RN1 label (RN1 = 4 x 10 k pack, "103"; probably pull-ups) | low |
| 40 | TRDY# | 98; 97 | y 2800 → x 3265 → RN1 side | low |
| 41 | DEVSEL# | 97; 96 | y 2820 → x 3285 → RN1 side | low |
| 42 | STOP# | 96; 94 | along the top of the C30 box, then lost | low |
| 44 | PERR# | pull-up only?; 94 | around C30 / RN3 | low |
| 45 | SERR# | pull-up only?; 91 | around C30 / RN3 | low |
| 46 | PAR | 94; 91 | 42-50 group, not resolved (two of 42/44-47 go to vias (3328,3250) and (3331,3405)) | low |
| 47 | C/BE1# | 91; 94 | same | low |
| 48 | AD15 | **85**; 86 | westmost of the 3 verticals → y 3814 | low |
| 49 | AD14 | **84** | y 3839 | low |
| 50 | AD13 | **83** | y 3865 | low |
| 51 | AD12 | **82** | NW-most of the lower bundle → y 3890 | low |
| 53 | AD11 | **79** | y 3968 | medium |
| 54 | AD10 | **78** | y 3993 | medium |
| 55 | AD9 | **77** | y 4018 | medium |
| 56 | AD8 | **76** | y 4043 | medium |
| 58 | C/BE0# | **75** | y 4069 | medium |
| 59 | AD7 | **74** | y 4094 | medium |
| 60 | AD6 | **73** | y 4119 | medium |
| 61 | AD5 | **72**; 73 | SE group → y≈4245 → up into 72 | low |
| 63 | AD4 | **71** | y≈4265 | low |
| 64 | AD3 | **70** | diagonal up into 70 under the outline | low |
| 65 | AD2 | **69** | | low |
| 68 | AD1 | **68** | | low |
| 69 | AD0 | **67** | | low |
| 95 | RESETN | RC network east of U3 (C53 / C36 / C27 group) | not toward the FPGA | low |

An extra trace at y 4142 enters the U4 bottom-right corner below pin 73. It is not part of the 14 and its
destination is unknown.

## 3. Via-routed nets (where the routes leave the visible copper)

| FPGA side | Route | U3 side (candidates) |
|---|---|---|
| U4 **125** | top trace y 2665 from via **V4 (2908,2665)**; V4 bottom → SE → east along y≈2875 → around (3540-3600, 2850-2880) | U3 11 / 23 / 24 / 25 / 9 |
| U4 **111** | top diagonal from via **(3053,2890)**; bottom → east along y≈2895 → SE → via (4160,3065) under U3, or up-right to via (4220,2405) under U3 (the two bottom lines are hard to tell apart near x 3540-3600) | U3 23 / 24 / 25 |
| middle-bundle 13th trace (top, from via (3602,2850)) | → vertical x 3305 → long diagonal to (3172,3650), toward pins 91/92 near R68 | possibly joins V4 on the bottom. If so, U4 125 and U4 92 (CLK3) share a net: **the FPGA driving PCLK on 125 and feeding it back into CLK3 (92)** would fit, and the bitstream shows CLK3 as a global clock in ohci |
| bottom via (2833,2630) | bottom → SE → y 2860 → via (3540,2875), with a bottom vertical from via (3540,2045) | unknown |
| U3 side | vias under the U3 body: (4348,2440), (4390,2440) (REQ#/PCLK/PME# side), (4220,2405), (4160,3065); V1 (3972,2205) = C/BE3#, V2 (3927,2274) = IDSEL | |

## 4. Comparison with the order-preserving guess (`fpga-pinout-re.md` §12)

| Group | Guess | Photos | Verdict |
|---|---|---|---|
| AD15-8, C/BE0#, AD7-0 | 85-82, 79-76; 75; 74-67 | identical (48→85 ... 51→82, 53→79 ... 56→76, 58→75, 59→74 ... 69→67) | **agrees** (bundle order) |
| AD31-24 | 125, 123-119, 114, 113 | 121, 120, 119, 114, 113, 112, 110, 109 | **differs**: the upper bundle also carries INTA#/PRST#/GNT# |
| INTA# / REQ# / GNT# / RST# | 124/126 in, 129 | **INTA# 124** (agrees), **PRST# 123, GNT# 122** (not 129; 129 is measured to FX2 PKTEND), REQ# not visible (126 still possible) | partly |
| C/BE3#, AD23 | 112, 111 | 111 and 125 are via-routed nets; C/BE3#, IDSEL, AD23 (and PCLK) leave U3 through vias | open |
| AD22-16, C/BE2# | 110-104, 103 | 108-103 (shift of 2) via bundle order, ±1 | open |
| FRAME#..STOP#, PAR, C/BE1# | 100-96, 94, 91 | 37 → via, 39/40/41 toward RN1 and 96-100, 42/46/47 not resolved | consistent, unchecked |

**Contradictions with the bitstream:**
- PRST#/GNT# take 123/122, so two of the 42 "PCI" pads are reset/arbiter outputs. Two of the AD/CBE/PAR/handshake
  signals must then sit elsewhere (126, 92, or via-routed).
- In the photo order, one trace lands on 102 (VCCIO). The middle-bundle map is therefore off by one somewhere.

## 5. Other findings

- **PCLK** does not come visibly from either the FX2 IFCLK net or a nearby FPGA pin. It leaves U3 inward to a
  via under the package. The site has an **empty footprint C88** (a clock-termination cap site). The candidate
  source is U4 125 (output, via-routed), with a possible feedback to CLK3 (92). Measure U3 11 against U4 125, 92, 16
  and FX2 13.
- **ROM_CLK/ROM_AD:** no EEPROM chip found, only 10 k resistors (R25/R27, the middle one empty).
- **1394 side:** RN2 (4 x 56 Ω, "560") is at pins 82-86, so **port 0 (TPA0/TPB0, pins 82-85) is used**. The pairs drop
  through vias beside RN2 and run on the bottom as two pairs (y≈2680 and y≈2830), plus a third track (y≈2470, past a
  bottom-side part at (5800,2500)), east to ST3. Pins 77-81 (port 1) have no termination pack, so port 1 is
  probably unused. Crystal Q1 24.576 MHz is at the top-right as expected. U2 (SO-8, "472"?) sits between U3 and
  ST3, probably for cable power. Not traced.
- **Pull-ups:** RN3 (10 k x 4) sits on the 42-50 group (STOP#/PERR#/SERR#/PAR area) and RN1 (10 k x 4) on the
  IRDY#/TRDY#/DEVSEL# side. R64/R68 ("103") are near U4 86-90 (R64 is CONF_DONE per the probe notes).

## 6. Crucial continuity checks (board unpowered)

Use the corrected U4 right-side pad positions (section 0). In order:

1. **Upper bundle, both ends plus the arbiter:** U3 6 ↔ U4 124 (and FX2 40), U3 8 ↔ U4 122, U3 13 ↔ U4 121,
   U3 16 ↔ U4 114, U3 20 ↔ U4 110, U3 21 ↔ U4 109. If all hit, the whole bundle (7, 14, 15, 18, 19 too) is confirmed.
2. **Via nets:** U4 125 and U4 111, each against U3 11, 9, 23, 24, 25. U4 126 against U3 9. U4 92 against U4 125
   (PCLK feedback?) and U3 11.
3. **Lower bundle ends:** U3 48 ↔ U4 85, U3 50 ↔ U4 83, U3 51 ↔ U4 82, U3 53 ↔ U4 79, U3 60 ↔ U4 73, U3 61 ↔ U4 72,
   U3 69 ↔ U4 67.
4. **Middle bundle (uncertain by ±1):** U3 26, 31, 34, 35 against U4 108..102.
5. **Handshake sweep:** U3 36, 37, 39, 40, 41, 42, 44, 45, 46, 47, each against U4 91-100 (10 x 10, about 5 min
   with a sweep), plus each against the RN1/RN3 pads to identify the pull-ups.

About 25 measurements settle the whole PCI map. Items 1 and 3 alone confirm 25 of the 46 signals.

## 7. Tools

Crops were made with `scripts/pcb/annot.py` / `pair.py` and two helpers kept with the crops:
- `traces/pci/layers.py`: full-size enhanced layers.
- A segmentation viewer: red-channel CLAHE, white top-hat, threshold, and one colour per connected copper region.
  This separated the bundle traces well (crops `*_seg.png`).

Full-size layers for the net tracer were also written next to its images: `docs/board-photos-highres/netapp/
{top,bottom_mirrored}_enh.jpg` (contrast-enhanced red channel) and `_seg.jpg` (segmentation colours blended over
the photo). `index.html` does not load them yet.
