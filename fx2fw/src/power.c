/*
 * MarvinCapture FX2 firmware - FPGA / analog power enable (PA1). Full variant,
 * 500/510/700/710 only (board.h BOARD_HAS_PWR_EN).
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * PA1 = 0 powers the FPGA and the analog section (700, hardware A/B finding
 * 2026-12-18; the front LED only shows the rail). The vendor firmware: boot
 * PA1 = 1, `0c 01` (0x11B3) powers up, `0c 00` (0x13EB) powers down
 * (docs/reference/fx2-firmware.md#vendor-ep1-ops, #vendor-500700-port-pins, disassembly of
 * ee700.bin). This is the only code that changes PA1 or its OE bit (through
 * ports_pwr; static_check.py refuses any other caller). The takeover never
 * moves it: power_init only reads the inherited state.
 *
 * POWER_UP (vendor `0c 01`: IFCONFIG = 0xA3; OEA = 0x8A, OEB = 0, OED = 0x7F;
 * PD2 = 0, PA3 = 1, PD0 = PD1 = PD3 = 0, PA1 = 0, PD4 = PD5 = PD6 = 0;
 * EZUSB_Delay(250); PA3 = 0, PD0 = 1, PD1 = 1), here latch before driver:
 *   1. IOD latch: PD0-PD6 low (PRST#, SAA CE, encoder / codec resets held,
 *      DCLK / DATA0 low, nCONFIG low: the FPGA stays unconfigured while its
 *      rails come up), PD7 (nSTATUS input) as it was
 *   2. PA3 latch high, then driven (FPGA I2C block held)
 *   3. OED = 0x7F (the vendor value: PD0-PD6 driven)
 *   4. PA1 = 0: power on
 *   5. POWER_SETTLE_MS (250 ms, the vendor's delay; the reply waits for it)
 *   6. PD0 / PD1 released (SAA7113 CE, ADV717x reset), as the vendor
 * Differences, on purpose: IFCONFIG is not written (FPGA_BEGIN sets the
 * image's IFCLK while nCONFIG is low, with PRST# held: the interlock);
 * PA3 stays high (the owner's rule: the host lowers it with LINE fpga-blk
 * to stream); OEA PA7 and OEB (port B = FD in FIFO mode) are not touched.
 * PA7: the vendor's OEA 0x8A sets OEA.7, ours leaves it 0 (OEA 0x0A). The pin
 * is the same: PORTACFG.7 = 1 (vendor TD_Init, inherited, never written here)
 * makes PA7 FLAGD, and then IOA.7 / OEA.7 do not reach the pin (TRM 13.4,
 * Fig. 13-3b). The net is also the FW3226 INTA# (open drain) and FPGA pad
 * 124, so OEA.7 = 0 keeps PA7 an input should PORTACFG.7 ever be cleared
 * (docs/reference/fx2-firmware.md#fpga-and-analog-power-pa1; sim_test checks it).
 *
 * POWER_DOWN (vendor `0c 00`: IFCONFIG = 0xDF; PD2 = 0, PA3 = 1, PD0 = PD1 =
 * PD3 = 0; OEA = 0x02, OEB = 0, OED = 0; PA1 = 1), outputs safe first:
 *   1. IOD latch: PD0-PD6 low (PRST# held, nCONFIG low: FPGA unconfigured)
 *   2. PA3 latch high
 *   3. IFCONFIG = 0xDF (IFCLK not driven out: no clock into the dead FPGA /
 *      FW3226; PRST# is held from step 1)
 *   4. OED = 0, OEA PA3 / PA7 off (nothing driven into the unpowered parts)
 *   5. PA1 = 1: power off
 * POWER_DOWN then POWER_UP is a full hardware reset of the FPGA and the
 * analog section without a replug (the host's power cycle waits between).
 */
#include "fw.h"

#if BOARD_HAS_PWR_EN

__data uint8_t pwr_state;

void power_init(void)
{
    /* inherited: never written here (the vendor drives PA1 from its boot on) */
    pwr_state = pol_pwr_state(OEA, sh_ioa);
}

static void put_state(__xdata uint8_t *out)
{
    out[0] = pwr_state;
    out[1] = sh_ioa;
    out[2] = OEA;
    out[3] = sh_iod;
    out[4] = OED;
}

static void power_up(void)
{
    FPGA_STAMP_CLEAR();                                         /* nCONFIG goes low below */
    ports_iod_raw((uint8_t)(sh_iod & 0x80));                    /* 1 */
    ports_write(PORT_IOA, (uint8_t)(sh_ioa | LINE_FPGA_BLK_BIT)); /* 2 */
    ports_write(PORT_OEA, (uint8_t)(OEA | LINE_FPGA_BLK_BIT));
    ports_write(PORT_OED, 0x7F);                                /* 3 */
    ports_pwr(0);                                               /* 4 */
    pwr_state = FX2FW_PWR_ON;
    delay_ms(POWER_SETTLE_MS);                                  /* 5 */
    ports_iod_raw((uint8_t)(sh_iod | (LINE_SAA_CE_BIT | LINE_ENC_RST_BIT))); /* 6 */
}

static void power_down(void)
{
    FPGA_STAMP_CLEAR();
    ports_iod_raw((uint8_t)(sh_iod & 0x80));                    /* 1 */
    ports_write(PORT_IOA, (uint8_t)(sh_ioa | LINE_FPGA_BLK_BIT)); /* 2 */
    if (IFCONFIG != POWER_DOWN_IFCONFIG)                        /* 3 */
        usb_ifconfig_write(POWER_DOWN_IFCONFIG);
    ports_write(PORT_OED, 0x00);                                /* 4 */
    ports_write(PORT_OEA, (uint8_t)(OEA & (uint8_t)~0x88));
    ports_pwr(1);                                               /* 5 */
    pwr_state = FX2FW_PWR_OFF;
    fpga_state = FX2FW_FPGA_IDLE;
}

/* action FX2FW_PWR_DOWN / UP / STATUS; out = 5 bytes of state (always). */
uint8_t power_op(uint8_t action, __xdata uint8_t *out)
{
    uint8_t st = FX2FW_ST_OK;
    if (action > FX2FW_PWR_STATUS) {
        st = FX2FW_ST_BAD_ARG;
    } else if (action != FX2FW_PWR_STATUS) {
        if (usb_alt != 0 || fpga_state == FX2FW_FPGA_ACTIVE)
            st = FX2FW_ST_STATE;    /* streaming / a load running: change nothing */
        else if (action == FX2FW_PWR_UP && pwr_state != FX2FW_PWR_ON)
            power_up();
        else if (action == FX2FW_PWR_DOWN && pwr_state != FX2FW_PWR_OFF)
            power_down();
    }
    put_state(out);
    return st;
}

#endif
