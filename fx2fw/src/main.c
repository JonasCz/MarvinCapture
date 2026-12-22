/*
 * MarvinCapture FX2 firmware - start-up and main loop.
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * RAM-loaded by the host over the core's 0xA0 loader (CPUCS = 1, write,
 * CPUCS = 0). On the 500/510/700/710 it takes over a running, enumerated
 * device without re-enumerating: same descriptors, ports inherited untouched
 * (PD6 = nCONFIG must not glitch, the FPGA keeps its configuration).
 * Entry: _fw_main, called by the sdcc start-up (startup.asm vectors).
 */
#include "fw.h"

#if BOARD_COLD_INIT
/* Deluxe: the FX2 boots blank, nothing is inherited; the vendor TD_Init's
 * port set-up (docs/reference/fx2-firmware.md#deluxe-build), nCONFIG held low until the
 * host loads the FPGA. */
static void board_cold_init(void)
{
    /* nCONFIG (PE5) low first: IFCONFIG is written below only while the FPGA
     * is held unconfigured (a reload over a running image may find it
     * configured); the vendor TD_Init wrote IFCONFIG before. Whole-byte port
     * writes from constants (BOARD_IO*_INIT): the shadows (ports.c) start
     * exact, not from pin reads. */
    IOE = 0;
    OEE = BOARD_OEE;
    IOA = BOARD_IOA_INIT;            /* PA3 = 1 (vendor: PA3 = 1) */
    IOD = BOARD_IOD_PRE;             /* PD0/PD1 low (vendor), PD2 = PRST# low ... */
    OED = BOARD_OED;                 /* ... and driven: held across the IFCONFIG write */
    delay_us(5);                     /* nCONFIG / PRST# settled before IFCLK moves */
    IFCONFIG = BOARD_IFCONFIG_BOOT; SYNCDELAY;
    PORTACFG = BOARD_PORTACFG; SYNCDELAY;
    PORTCCFG = BOARD_PORTCCFG; SYNCDELAY;
    PORTECFG = BOARD_PORTECFG; SYNCDELAY;
    OEA = BOARD_OEA;
    OEB = 0;
    OEC = BOARD_OEC;
    SCON1 = 0x20;
    IOD = BOARD_IOD_INIT;            /* vendor first TD_Poll pass: PD0/1/3/5/6 = 1, PD2/PD4 = 0 */
}
#endif

void fw_main(void)
{
    EA = 0;
    /* 48 MHz CPU clock, as the vendor (CPUCS bits 4:3 = 10; TRM 15.4). */
    CPUCS = (uint8_t)((CPUCS & (uint8_t)~bmCLKSPD) | bmCLKSPD48); SYNCDELAY;
    REVCTL = 0x03; SYNCDELAY; /* DYN_OUT | ENH_PKT, vendor value */
    AUTOPTRSETUP = 0x07;
#if BOARD_HAS_AUDIO
    CKCON &= 0xF8; /* MOVX in 2 cycles (audio.c counts them); the CPU reset leaves 1 wait */
#endif
#if BOARD_COLD_INIT
    board_cold_init();
#endif
#if VARIANT_FULL
    ports_init();  /* latch shadows from the inherited (or cold-init) values */
    FPGA_STAMP_CLEAR(); /* no stamp from RAM contents: a fresh firmware knows no image */
#if BOARD_HAS_PWR_EN
    power_init();  /* the inherited PA1 power state: read, never written */
#endif
#endif
#if VARIANT_FULL && I2C_START_400K
    I2CTL = bm400KHZ;
#endif
    ep1_start();
    usb_start();   /* endpoint set-up, FIFORESET, USB interrupts (+ re-enumeration) */
    EA = 1;

    for (;;) {
        usb_poll();
        ep1_poll();
#if BOARD_HAS_AUDIO
        audio_poll((uint8_t)!rep_pending);
#endif
#if VARIANT_FULL
        fpga_poll();
#endif
#if BOARD_PWR_SENSE
        /* PC6 = VBUS through a divider (owner measured 2026-12-18): no VBUS -> D+ pull-up off (USB 2.0
         * 7.1.5.1: a self-powered device must not drive D+ without VBUS), as the vendor does */
        if (PWR_SENSE())
            USBCS &= (uint8_t)~0x08;
        else
            USBCS |= 0x08;
#endif
    }
}
