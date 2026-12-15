# Agere/LSI FW322 07 T100 (L-FW322 07 T100) pin-out for FPGA host wiring

Source: Agere "FW322 07 T100 1394a PCI PHY/Link Open Host Controller", Data Sheet Rev. 1, Oct 2006
(Fig. 6 p.15, Table 1 pp.16-20, EEPROM pp.78-80, ratings pp.81-84). Descriptions below are paraphrased.

## 1. Summary

The FW322 07 T100 is a single-chip IEEE 1394a-2000 OHCI 1.1 host controller (link layer plus a 2-port PHY
core in one die, 100-pin TQFP, 14x14 mm body, 0.5 mm pitch). Its host bus is a **32-bit, 33 MHz PCI 2.3
interface** (bus master plus target, so the FPGA must emulate a PCI host: clock, reset, arbiter, config
space access, and memory target for DMA). It also supports PCI power management 1.1 (PME#). The datasheet
states it does NOT support CLKRUN#, CardBus, mini PCI or D3cold wakeup (those need the 120-pin FW322 06).
Core supply is 3.3 V (VDD 3.0-3.6 V); inputs are 5 V tolerant, and PCI_VIOS (pin 70) is tied to 3.3 V
for 3.3 V signalling or 5 V for 5 V signalling (or to the VI/O pin on a universal card).
Clocks: PCI_PCLK (pin 11) 33 MHz input; separate 24.576 MHz crystal on XI/XO (pins 93/94) for the PHY (not
from the FPGA). Optional I2C serial ROM (ROM_CLK/ROM_AD) holds the GUID and config; chip can work without
EEPROM if BIOS/driver programs the contents. Only one INT line (INTA#); no LOCK#, no REQ64#, no M66EN.

## 2. Pin table (TQFP-100)

Type: I input, O output, I/O bidirectional, P power/ground, A analog. Active-low names end in N.

| Pin | Name | Type | Description |
|----|------|------|-------------|
| 1 | TEST2 | I | Mfg test. Tie HIGH (3.3 V) for normal operation; do not ground. |
| 2 | TEST1 | I | Mfg test. Tie to Vss. |
| 3 | ROM_CLK | I/O | Serial EEPROM clock (chip drives, I2C SCL, max 100 kHz). |
| 4 | ROM_AD | I/O | Serial EEPROM data (I2C SDA, bidirectional). |
| 5 | TEST0 | I | Mfg test. Tie to Vss. |
| 6 | PCI_INTAN | O | PCI interrupt INTA#. |
| 7 | PCI_PRSTN | I | PCI reset RST# (active low). |
| 8 | PCI_GNTN | I | PCI bus grant GNT# (from arbiter). |
| 9 | PCI_REQN | O | PCI bus request REQ#. |
| 10 | PCI_PMEN | O | PCI power-management event PME# (active low). |
| 11 | PCI_PCLK | I | PCI clock input, 33 MHz. |
| 12 | Vss | P | Digital ground. |
| 13 | PCI_AD[31] | I/O | PCI address/data bit 31. |
| 14 | PCI_AD[30] | I/O | AD30. |
| 15 | PCI_AD[29] | I/O | AD29. |
| 16 | PCI_AD[28] | I/O | AD28. |
| 17 | VDD | P | Digital power 3.3 V. |
| 18 | PCI_AD[27] | I/O | AD27. |
| 19 | PCI_AD[26] | I/O | AD26. |
| 20 | PCI_AD[25] | I/O | AD25. |
| 21 | PCI_AD[24] | I/O | AD24. |
| 22 | Vss | P | Digital ground. |
| 23 | PCI_CBEN[3] | I/O | Command/byte-enable C/BE3#. |
| 24 | PCI_IDSEL | I | PCI config-cycle chip select (ID select). |
| 25 | PCI_AD[23] | I/O | AD23. |
| 26 | PCI_AD[22] | I/O | AD22. |
| 27 | VDD | P | Digital power. |
| 28 | PCI_AD[21] | I/O | AD21. |
| 29 | PCI_AD[20] | I/O | AD20. |
| 30 | PCI_AD[19] | I/O | AD19. |
| 31 | PCI_AD[18] | I/O | AD18. |
| 32 | VDD | P | Digital power. |
| 33 | Vss | P | Digital ground. |
| 34 | PCI_AD[17] | I/O | AD17. |
| 35 | PCI_AD[16] | I/O | AD16. |
| 36 | PCI_CBEN[2] | I/O | C/BE2#. |
| 37 | PCI_FRAMEN | I/O | FRAME# (start/duration of a bus transaction). |
| 38 | Vss | P | Digital ground (datasheet table mislabels this "Digital Power"; Fig. 6 shows Vss). |
| 39 | PCI_IRDYN | I/O | IRDY# initiator ready. |
| 40 | PCI_TRDYN | I/O | TRDY# target ready. |
| 41 | PCI_DEVSELN | I/O | DEVSEL# device select. |
| 42 | PCI_STOPN | I/O | STOP# target requests stop. |
| 43 | VDD | P | Digital power. |
| 44 | PCI_PERRN | I/O | PERR# parity error. |
| 45 | PCI_SERRN | I/O | SERR# system error (open drain on PCI). |
| 46 | PCI_PAR | I/O | PAR parity (even parity over AD[31:0] and C/BE[3:0]#). |
| 47 | PCI_CBEN[1] | I/O | C/BE1#. |
| 48 | PCI_AD[15] | I/O | AD15. |
| 49 | PCI_AD[14] | I/O | AD14. |
| 50 | PCI_AD[13] | I/O | AD13. |
| 51 | PCI_AD[12] | I/O | AD12. |
| 52 | Vss | P | Digital ground. |
| 53 | PCI_AD[11] | I/O | AD11. |
| 54 | PCI_AD[10] | I/O | AD10. |
| 55 | PCI_AD[9] | I/O | AD9. |
| 56 | PCI_AD[8] | I/O | AD8. |
| 57 | VDD | P | Digital power. |
| 58 | PCI_CBEN[0] | I/O | C/BE0#. |
| 59 | PCI_AD[7] | I/O | AD7. |
| 60 | PCI_AD[6] | I/O | AD6. |
| 61 | PCI_AD[5] | I/O | AD5. |
| 62 | Vss | P | Digital ground. |
| 63 | PCI_AD[4] | I/O | AD4. |
| 64 | PCI_AD[3] | I/O | AD3. |
| 65 | PCI_AD[2] | I/O | AD2. |
| 66 | Vss | P | Digital ground. |
| 67 | VDD | P | Digital power. |
| 68 | PCI_AD[1] | I/O | AD1. |
| 69 | PCI_AD[0] | I/O | AD0. |
| 70 | PCI_VIOS | P (strap) | PCI signalling-voltage indicator: 3.3 V for 3.3 V PCI, 5 V for 5 V PCI, or the VI/O rail on universal cards. |
| 71 | PC2 | I | Power-class bit 0 for the self-ID packet; sampled at reset; tie to VDD or Vss per product power needs. |
| 72 | VDD | P | Digital power. |
| 73 | CPS | I | Cable power status: sense of bus power via ~400 kohm resistor. May be left open if VP not used (grounded -> PWR_FAIL set). |
| 74 | VSSA | P | Analog ground. |
| 75 | VDDA | P | Analog power 3.3 V. |
| 76 | VSSA | P | Analog ground. |
| 77 | TPB1- | A | Port 1 twisted pair B, negative. |
| 78 | TPB1+ | A | Port 1 pair B, positive. |
| 79 | TPA1- | A | Port 1 pair A, negative. |
| 80 | TPA1+ | A | Port 1 pair A, positive. |
| 81 | TPBIAS1 | A | Port 1 1.86 V cable bias (filter cap ~0.33 uF). |
| 82 | TPB0- | A | Port 0 pair B, negative. |
| 83 | TPB0+ | A | Port 0 pair B, positive. |
| 84 | TPA0- | A | Port 0 pair A, negative. |
| 85 | TPA0+ | A | Port 0 pair A, positive. |
| 86 | TPBIAS0 | A | Port 0 cable bias. |
| 87 | VSSA | P | Analog ground. |
| 88 | VDDA | P | Analog power. |
| 89 | R0 | I | Driver current-setting resistor (2.49 kohm 1 % between R0 and R1). |
| 90 | R1 | I | Other end of the current-setting resistor. |
| 91 | PLLVDD | P | PLL power. |
| 92 | PLLVSS | P | PLL ground. |
| 93 | XI | A | 24.576 MHz crystal in (or external clock source). |
| 94 | XO | A | Crystal out (~400 ohm series resistor). |
| 95 | RESETN | I | PHY power-up reset (active low, internal pull-up; external 0.1 uF + 510 kohm network; hold low >= 2 ms). Do not leave open. Also used by EEPROM load logic. |
| 96 | PTEST | I | Mfg test; tie to Vss. |
| 97 | SM | I | Mfg test mode; tie to Vss. |
| 98 | SE | I | Mfg test mode; tie to Vss. |
| 99 | VDD | P | Digital power. |
| 100 | Vss | P | Digital ground. |

## 3. Nets an FPGA host must connect

Minimum functional set (48 FPGA IOs):

| Group | Pins | FPGA role / notes |
|-------|------|-------------------|
| PCI clock | PCI_PCLK 11 | FPGA drives 33 MHz (<= 33.33 MHz). Chip is input only. Route as a clock, point to point. |
| PCI reset | PCI_PRSTN 7 | FPGA drives RST# (also gates EEPROM load; the first PCI reset after power-up triggers an EEPROM read). |
| AD[31:0] | 13-16, 18-21, 25-26, 28-31, 34-35, 48-51, 53-56, 59-61, 63-65, 68-69 | Bidirectional, 32 IOs. External pull-ups not needed on a short point-to-point link, but PCI says pull-ups on control lines. |
| C/BE#[3:0] | 23 (3), 36 (2), 47 (1), 58 (0) | Bidirectional. |
| PAR | 46 | Bidirectional; the FPGA must compute/check parity, but can ignore the check. |
| FRAME# | 37 | Bidirectional (FPGA is initiator on config/MMIO, chip is initiator when mastering). |
| IRDY# | 39 | Bidirectional. |
| TRDY# | 40 | Bidirectional. |
| DEVSEL# | 41 | Bidirectional. |
| STOP# | 42 | Bidirectional. |
| IDSEL | 24 | FPGA drives; normally one AD line (AD16-AD31) wired via resistor. In an FPGA host a plain GPIO high during config cycles is enough. |
| REQ# | 9 | Chip output: bus-master request. FPGA arbiter input. Needed for DMA (descriptors, packet data). |
| GNT# | 8 | FPGA arbiter output: grants the bus. Needed for DMA. Could be tied low (always granted) in a single-master design, but then the FPGA must never start its own cycle while the chip masters. |
| INTA# | 6 | Chip output (open-drain style on a real PCI bus); FPGA input, needs pull-up if not driven push-pull. |

Optional or tie-off-able:

| Pin | Net | Can be tied off? |
|-----|-----|------------------|
| 44 | PERR# | Can be left to a pull-up; monitor only. If FPGA ignores parity, leave connected to an input or just pull up. |
| 45 | SERR# | Pull-up only, optional. |
| 10 | PME# | Pull-up only; useful only for wake events. |
| 3, 4 | ROM_CLK / ROM_AD | Only to an EEPROM (I2C, pull-up on ROM_AD needed). Can be NC if no ROM and the host writes needed state; without ROM the GUID reads default. Could also go to FPGA GPIOs if the FPGA emulates the EEPROM. |
| 70 | PCI_VIOS | Strap to 3.3 V (Cyclone EP1C3 drives 3.3 V PCI-compatible I/O). Not an FPGA signal. |

Not present on this chip (so nothing to connect): LOCK#, REQ64#/ACK64#, AD[63:32], C/BE[7:4]#, M66EN,
CLKRUN#, INTB-INTD#, PRSNT, TRST/TCK/TDI/TDO (no JTAG), CardBus pins.

Counts: strictly required signal pins = 48 (AD32 + CBE4 + PAR + FRAME + IRDY + TRDY + DEVSEL + STOP +
IDSEL + PCLK + PRST + REQ + GNT + INTA); with PERR/SERR/PME it is 51; with ROM_CLK/ROM_AD it is 53.
The datasheet implies a custom PCI host on the FPGA must be the arbiter: it must only give GNT# when idle.

## 4. Straps and config pins

| Pin | Name | Required level / use |
|-----|------|-----------------------|
| 1 | TEST2 | HIGH (3.3 V). Not ground. |
| 2 | TEST1 | Ground. |
| 5 | TEST0 | Ground. |
| 96 | PTEST | Ground. |
| 97 | SM | Ground. |
| 98 | SE | Ground. |
| 70 | PCI_VIOS | 3.3 V for 3.3 V signalling. |
| 71 | PC2 | Power class bit; tie high or low (1394 power class 001 if high, 000 if low). |
| 73 | CPS | Cable power sense, via ~400 kohm to cable VP; NC if no bus power use. |
| 95 | RESETN | RC network (0.1 uF + 510 kohm to ground); could also be driven by an FPGA open-drain GPIO. Don't leave open. |
| 3, 4 | ROM_CLK/ROM_AD | I2C serial ROM (GUID plus OHCI/PCI config; 100 kHz max). Read once at first PCI reset after power-up. Soft reset and D3-D0 do not reload it. No "mode" strap; config comes from EEPROM image. No CardBus/PCI mode pin exists on this part. |
| 93, 94 | XI/XO | 24.576 MHz +-100 ppm crystal (50 ppm osc preferred), external load caps, ~400 ohm series R on XO. |
| 89, 90 | R0/R1 | 2.49 kohm 1 % resistor between them. |
| 77-86 | TPxx | Cable ports: 56 ohm pairs terminations; unused port may be left open. |

Absent: no OHCI 1.0/1.1 strap pin (selected via EEPROM), no separate power-class pins except PC2.

## 5. Pin order around the package

Pin 1 is top-left (marked dot); numbering runs counter-clockwise when viewed from above:

| Pins | Side | Direction | Contents |
|------|------|-----------|----------|
| 1-25 | Left | top to bottom | TEST/ROM (1-5), INTA/RST/GNT/REQ/PME/PCLK (6-11), AD31..AD23 with C/BE3, IDSEL |
| 26-50 | Bottom | left to right | AD22..AD16, C/BE2, FRAME, IRDY, TRDY, DEVSEL, STOP, PERR, SERR, PAR, C/BE1, AD15..AD13 |
| 51-75 | Right | bottom to top | AD12..AD0, C/BE0, PCI_VIOS (70), PC2 (71), VDD, CPS, VSSA, VDDA (75) |
| 76-100 | Top | right to left | analog 1394 ports (77-86), R0/R1, PLL, XI/XO, RESETN, test pins, power |

Routing implication: all PCI signals live on the left, bottom and right sides (pins 6-69); the top side
(76-100) is the 1394 cable side, so the FPGA must sit toward the left/bottom/right with the cable connectors
at the top. Pins 6-11 (control group) and 36-47 (bus-protocol group) are mid-side and likely run as
a bundle. AD bus is split by sides: AD31-AD23 left, AD22-AD13 bottom, AD12-AD0 right.

## Electrical summary

- VDD 3.0-3.6 V (typ 3.3 V); supply current typ 78 mA (no ports active) to 112 mA (2 ports).
- Inputs 0.7 VDD high / 0.2 VDD low; outputs VOH >= VDD-0.4 V, VOL <= 0.4 V.
- RESETN pull-up 11-32 uA. Abs max VI -0.5 to VDD+0.5 V.
- Crystal: 24.5735-24.5785 MHz. Internal PLL gives 50 MHz link clock.
- Package: 100-pin TQFP, 14x14 mm body, 16 mm overall, 0.5 mm pitch. Order codes L-FW322 07 T100-DB / -DT.
