/*
 * MarvinCapture FX2 firmware - port latch shadows. Full variant only.
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Reading IOA/IOD/IOE returns the pin levels, not the latch (TRM 13.2), so a
 * whole-byte read-modify-write would re-latch every output bit from what its
 * pin happens to read (a loaded or slow pin, a pin overridden by an alternate
 * function, an input). All whole-byte writes of these ports therefore go
 * through here and are made from a shadow of the latch, initialised once from
 * the inherited values at start-up. static_check.py fails the build on any
 * other whole-byte IOA/IOD/IOE write (except the Deluxe cold init).
 * The 500/700's PD6 (nCONFIG) is forced to 1 in every IOD write
 * (pol_iod_latch); only fpga_begin drives it low, with a single-bit write.
 */
#include "fw.h"

__data uint8_t sh_ioa;
__data uint8_t sh_iod;
#if BOARD == BOARD_DELUXE
__data uint8_t sh_ioe;
#endif

void ports_init(void)
{
    /* Inherited: output bits read back their latch (pin = latch for a driven
     * pin); input bits read whatever the pin is, harmless while OE is off. */
    sh_ioa = IOA;
    sh_iod = pol_iod_latch(IOD);
#if BOARD == BOARD_DELUXE
    sh_ioe = 0; /* the cold init wrote IOE = 0: nCONFIG (PE5) held low */
#endif
}

uint8_t ports_latch(uint8_t id)
{
    switch (id) {
    case PORT_IOA: return sh_ioa;
    case PORT_IOD: return sh_iod;
    case PORT_OEA: return OEA; /* OE registers read back what was written */
    case PORT_OED: return OED;
    default: return 0;
    }
}

/* IOA, IOD, OEA, OED only; other ids are ignored. */
void ports_write(uint8_t id, uint8_t v)
{
    switch (id) {
    case PORT_IOA:
        sh_ioa = v;
        IOA = v;
        break;
    case PORT_IOD:
        sh_iod = pol_iod_latch(v);
        IOD = sh_iod;
        break;
    case PORT_OEA: OEA = v; break;
    case PORT_OED: OED = v; break;
    default: break;
    }
}

#if BOARD == BOARD_DELUXE
void ports_ioe(uint8_t v)
{
    sh_ioe = v;
    IOE = v;
}
#endif
