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
 * init and the LED ISR, which writes IOA from sh_ioa) and on any read-modify-
 * write of them (orl/anl/xrl/inc/dec, or a bit op on PAx: none anywhere; on PDx
 * only the FPGA loader's PD4-PD6 in the main loop, never in an interrupt).
 *
 * Interrupt rule (LED ISR, led.c): an ISR may write IOA only as `sh_ioa` with
 * its own bit (PA1) replaced, and it never writes sh_ioa. ports_write stores
 * the shadow before it writes the port (static_check.py checks the order), so
 * an ISR pass between the two writes the new shadow, one before them is
 * overwritten by the main loop's write: never a stale shadow over a newer write.
 *
 * PA1 in sh_ioa: 700/510/710: LED off (led_start), the ISR replaces it on every
 * pass. 500 (no LED): the takeover pin read, deliberately: PA1 is an output
 * there (vendor), so the pin is the latch and whole-byte IOA writes (LINE
 * fpga-blk, pa3_hold) re-latch the same level: PA1 is never changed.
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
 * The 500/700's PD6 (nCONFIG) is forced to 1 in every whole-byte IOD write
 * (pol_iod_latch); fpga_begin drives it low with a single-bit write. If the
 * takeover lands while the vendor holds nCONFIG low (between its `0c 01` and
 * op 05), the first whole-byte IOD write releases nCONFIG: harmless (the FPGA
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
     * (PA1 keeps this takeover level on the 500, see above) */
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

/* IOA, IOD, OEA, OED only; other ids are ignored. */
void ports_write(uint8_t id, uint8_t v)
{
    switch (id) {
    case PORT_IOA:
        sh_ioa = v;   /* shadow first: the LED ISR writes IOA from it (see above) */
        IOA = v;
        sh_known_a = 0xFF;
        break;
    case PORT_IOD:
        sh_iod = pol_iod_latch(v);
        IOD = sh_iod;
        sh_known_d = 0xFF;
        break;
    case PORT_OEA:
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

#if BOARD == BOARD_DELUXE
void ports_ioe(uint8_t v)
{
    sh_ioe = v;
    IOE = v;
}
#endif
