# fx2fw — MarvinCapture's own FX2 firmware

RAM-loaded 8051 firmware for the Cypress EZ-USB FX2 in the Pinnacle MovieBox USB boxes. It keeps the
vendor's USB descriptors byte for byte (so on the 500/510/700/710 it takes over the running device without
re-enumerating) and speaks our own EP1 protocol behind them. It is never written to the EEPROM: a power
cycle brings the vendor firmware back.

**Status: built and simulated only; not yet run on hardware. An independent review is mandatory before the
first load** (checklist in the design doc).

Design, memory map, EP1 protocol (byte layouts), register values, load procedure, risks:
[docs/handoff/fx2-own-firmware.md](../docs/handoff/fx2-own-firmware.md).

```sh
make            # 4 images: build/{marvin56,deluxe}-{full,minimal}/
make test       # host unit tests, descriptor + memory checks, static write audit, ucsim run of all four images
make BOARD=deluxe VARIANT=minimal one
make EXTRA_CFLAGS="-DI2C_START_400K=0"   # build switches: src/config.h (I2C starts at 400 kHz by default)
```

Requirements: sdcc 4.x (`sdcc`, `sdas8051`), python3, a host C compiler, `s51` (ucsim) for the simulator.

- `minimal`: descriptors, EP0, EP1 PROBE/ECHO/INFO. Writes no port, OE, IFCONFIG or I2C register on the
  500/700 (the Deluxe still needs its cold port set-up).
- `full`: + port/line control under a safety policy, I2C to 0x4A/0x54/0xF0 only (never 0xA0-0xAF), FPGA
  passive-serial loader, IFCLK 30/48 MHz (never at start-up or on alt changes: only by the host while the
  FPGA is unconfigured, 48 MHz only with the FW3226 held in PRST#); PA3 driven high on bus reset /
  SET_CONFIGURATION; on the 500/510/700/710 the FPGA / analog power enable (PA1, active low) under the
  EP1 POWER op (the vendor `0c 01` / `0c 00`; never PWM it: the LED only shows the rail). No bit op on any
  port pin (the loader writes whole IOD bytes from the shadow).

The descriptors come from `docs/datasheets/fx2-eeprom/ee700.bin` via `scripts/re/fx2_desc_extract.py`,
which also verifies them in every built image. Licence: AGPL-3.0-or-later.
