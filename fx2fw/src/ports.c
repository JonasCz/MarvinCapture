/*
 * MarvinCapture FX2 firmware - port latch shadows. Full variant only.
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Reading IOA/IOD/IOE returns the pin levels, not the latch (TRM 13.2), so a
 * whole-byte read-modify-write would re-latch every output bit from what its
 * pin happens to read (a loaded or slow pin, a pin overridden by an alternate
 * function, an input). All whole-byte writes of these ports therefore go
 * through here and are made from a shadow of the latch. static_check.py fails
 * the build on any other whole-byte IOA/IOD/IOE write (except the Deluxe cold
 * init and the FPGA loader's shift loop, which writes IOD from sh_iod), on any
 * read-modify-write of them (orl/anl/xrl/inc/dec, or a bit op on any PAx / PDx
 * pin: none anywhere) and on any port write in an interrupt function.
 *
 * PA1 (500/510/700/710) is the FPGA / analog power enable, active low
 * (board.h). Its shadow bit starts as the takeover pin read (PA1 is a vendor
 * output, so the pin is the latch: the inherited level) and only ports_pwr
 * (called by power.c) changes it or its OE bit; ports_write keeps both
 * (pol_keep_pwr), whatever the caller passes. So LINE, PORT_WRITE, pa3_hold
 * and the OE path re-latch the inherited PA1 level, never another one.
 *
 * What the shadow knows (sh_known_a / sh_known_d, bit = 1: shadow == latch):
 *  - 500/700 takeover: the latch cannot be read. The shadow starts from the
 *    pin reads, which for an OE = 0 bit is whatever the pin floats at, and is
 *    "unknown until written" for EVERY bit (known = 0). The first whole-byte
 *    write of the port latches the whole shadow, after which all bits are known.
 *  - Deluxe cold init: the shadow is the constants the cold init wrote (known).
 * An output enable (OEA/OED bit 0 -> 1) is never set without first writing
 * the port latch from the shadow, so a newly driven pin always drives the
 * shadow value (never a stale vendor latch). The PRST# interlock counts PD2
 * as held only if the bit is known (pol_prst_held).
 *
 * The 500/700's PD6 (nCONFIG) is forced to 1 in every ports_write IOD write
 * (pol_iod_latch); fpga_begin and power.c drive it low through ports_iod_raw.
 * If the takeover lands while the vendor holds nCONFIG low (between its
 * `0c 01` and op 05), or after our POWER_UP (which leaves it low, as the
 * vendor), the first ports_write IOD releases nCONFIG: harmless (the FPGA
 * waits for a configuration, CONF_DONE stays low; FPGA_BEGIN pulses it again).
 */
#include "fw.h"

__data uint8_t sh_ioa;
__data uint8_t sh_iod;
__data uint8_t sh_known_a;
__data uint8_t sh_known_d;
#if BOARD == BOARD_DELUXE
__data uint8_t sh_ioe;
#endif

void ports_init(void)
{
#if BOARD_COLD_INIT
    /* the constants board_cold_init just wrote (no pin read: a pin still
     * settling would put a stale 1 into the shadow, e.g. PD2 = PRST#) */
    sh_ioa = BOARD_IOA_INIT;
    sh_iod = BOARD_IOD_INIT;
    sh_known_a = 0xFF;
    sh_known_d = 0xFF;
#else
    /* takeover: best guess from the pins, nothing known until written
     * (PA1: the inherited power-enable level, see above) */
    sh_ioa = IOA;
    sh_iod = pol_iod_latch(IOD);
    sh_known_a = 0;
    sh_known_d = 0;
#endif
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

/* IOA, IOD, OEA, OED only; other ids are ignored. PA1 and its OE bit are
 * kept as they are (pol_keep_pwr): only ports_pwr moves them. */
void ports_write(uint8_t id, uint8_t v)
{
    switch (id) {
    case PORT_IOA:
        sh_ioa = pol_keep_pwr(v, sh_ioa);   /* shadow first, then the port from it */
        IOA = sh_ioa;
        sh_known_a = 0xFF;
        break;
    case PORT_IOD:
        sh_iod = pol_iod_latch(v);
        IOD = sh_iod;
        sh_known_d = 0xFF;
        break;
    case PORT_OEA:
        v = pol_keep_pwr(v, OEA);
        if (v & (uint8_t)~OEA) { /* a driver turns on: it drives the shadow */
            IOA = sh_ioa;
            sh_known_a = 0xFF;
        }
        OEA = v;
        break;
    case PORT_OED:
        if (v & (uint8_t)~OED) {
            IOD = sh_iod;
            sh_known_d = 0xFF;
        }
        OED = v;
        break;
    default: break;
    }
}

/* IOD exactly as given, PD6 (nCONFIG) included: only the nCONFIG / OE set-up
 * of the FPGA loader (board.h FPGA_*) and power.c call it. */
#if BOARD == BOARD_MARVIN56
void ports_iod_raw(uint8_t v)
{
    sh_iod = v;
    IOD = sh_iod;
    sh_known_d = 0xFF;
}
#endif

#if BOARD_HAS_PWR_EN
/* The power enable (PA1, active low): off = 1 -> PA1 = 1. Latch first, then
 * its driver (never a glitch to the other level). power.c only. */
void ports_pwr(uint8_t off)
{
    if (off)
        sh_ioa |= PWR_EN_BIT;
    else
        sh_ioa &= (uint8_t)~PWR_EN_BIT;
    IOA = sh_ioa;
    sh_known_a = 0xFF;
    OEA |= PWR_EN_BIT;
}
#endif

#if BOARD == BOARD_DELUXE
void ports_ioe(uint8_t v)
{
    sh_ioe = v;
    IOE = v;
}
#endif
