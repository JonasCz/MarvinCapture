/*
 * MarvinCapture FX2 firmware - safety policy and request checks (pure logic).
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "policy.h"
#include "fx2fw_proto.h"

/* Compile-time guard: no allow-list entry may fall into 8-bit 0xA0-0xAF. */
#if ((I2C_ALLOW_A & 0xF0) == 0xA0) || ((I2C_ALLOW_B & 0xF0) == 0xA0) || ((I2C_ALLOW_C & 0xF0) == 0xA0)
#error "I2C allow-list contains the EEPROM range 0xA0-0xAF"
#endif

uint8_t pol_i2c_is_eeprom(uint8_t addr8)
{
    return (uint8_t)((addr8 & 0xF0) == 0xA0);
}

uint8_t pol_i2c_allowed(uint8_t addr8)
{
    uint8_t a = (uint8_t)(addr8 & 0xFE);
    if (pol_i2c_is_eeprom(a))
        return 0;
    return (uint8_t)(a == I2C_ALLOW_A || a == I2C_ALLOW_B || a == I2C_ALLOW_C);
}

#if BOARD == BOARD_DELUXE && (!defined(VARIANT_FULL) || VARIANT_FULL) /* i2c.c: full only */
uint8_t pol_i2c_ee_read_ok(uint8_t addr8, uint8_t nw)
{
    return (uint8_t)((addr8 & 0xFE) == POL_EE_ID_ADDR8 && nw == 1);
}
#endif

/* Full-variant logic: not linked into the minimal images (the host test builds it all). */
#if !defined(VARIANT_FULL) || VARIANT_FULL
uint8_t pol_port_writable(uint8_t port)
{
    switch (port) {
    case PORT_IOA: return POLICY_IOA_WR;
    case PORT_IOD: return POLICY_IOD_WR;
    case PORT_OEA: return POLICY_OEA_WR;
    case PORT_OED: return POLICY_OED_WR;
    case PORT_IOE: return POLICY_IOE_WR;
    case PORT_OEE: return POLICY_OEE_WR;
    case PORT_IOC: return POLICY_IOC_WR;
    default: return 0;
    }
}

uint8_t pol_port_write_check(const uint8_t *args, uint8_t n)
{
    uint8_t i;
    for (i = 0; i < n; i++) {
        uint8_t port = args[3 * i];
        uint8_t mask = args[3 * i + 1];
        if (port >= PORT_COUNT)
            return FX2FW_ST_BAD_ARG;
        if (mask & (uint8_t)~pol_port_writable(port))
            return FX2FW_ST_REFUSED;
    }
    return FX2FW_ST_OK;
}

uint8_t pol_port_apply(uint8_t old, uint8_t mask, uint8_t value)
{
    return (uint8_t)((old & (uint8_t)~mask) | (value & mask));
}

static const uint8_t line_map[FX2FW_LINE_COUNT][2] = {
    { LINE_SAA_CE_PORT,    LINE_SAA_CE_BIT },
    { LINE_ENC_RST_PORT,   LINE_ENC_RST_BIT },
    { LINE_PRST_PORT,      LINE_PRST_BIT },
    { LINE_CODEC_RST_PORT, LINE_CODEC_RST_BIT },
    { LINE_FPGA_BLK_PORT,  LINE_FPGA_BLK_BIT },
    { LINE_AUX_PORT,       LINE_AUX_BIT },
};

uint8_t pol_line(uint8_t line, uint8_t *port, uint8_t *bit)
{
    uint8_t p, b;
    if (line >= FX2FW_LINE_COUNT)
        return FX2FW_ST_BAD_ARG;
    p = line_map[line][0];
    b = line_map[line][1];
    if (p >= PORT_COUNT || !b)
        return FX2FW_ST_BAD_ARG; /* line absent on this board */
    /* the latch bit must be host-writable */
    if (!(pol_port_writable(p) & b))
        return FX2FW_ST_REFUSED;
    *port = p;
    *bit = b;
    return FX2FW_ST_OK;
}

#endif

uint8_t pol_alt_allowed(uint8_t alt, uint8_t high_speed, uint8_t alt_mask)
{
    if (!high_speed)
        return (uint8_t)(alt == 0);  /* the full-speed config has alt 0 only */
    if (alt > 3)
        return 0;
    return (uint8_t)((alt_mask >> alt) & 1);
}

/* Full-variant logic: not linked into the minimal images (the host test builds it all). */
#if !defined(VARIANT_FULL) || VARIANT_FULL
uint8_t pol_ifconfig(uint8_t sel, uint8_t *ifconfig)
{
    uint8_t v = 0xA3; /* internal IFCLK, output on, sync slave FIFO (vendor 0xA3) */
    if (sel & (uint8_t)~FX2FW_IFCLK_VALID)
        return FX2FW_ST_BAD_ARG;
    if (sel & FX2FW_IFCLK_48MHZ)
        v |= 0x40; /* 3048MHZ */
    if (sel & FX2FW_IFCLK_INVERT)
        v |= 0x10; /* IFCLKPOL */
    *ifconfig = v;
    return FX2FW_ST_OK;
}

uint8_t pol_ifclk_out(uint8_t ifconfig)
{
    return (uint8_t)((ifconfig & (POL_IFC_SRC | POL_IFC_OE)) == (POL_IFC_SRC | POL_IFC_OE));
}

uint8_t pol_ifclk_out48(uint8_t ifconfig)
{
    return (uint8_t)((ifconfig & (POL_IFC_SRC | POL_IFC_48 | POL_IFC_OE)) == (POL_IFC_SRC | POL_IFC_48 | POL_IFC_OE));
}

uint8_t pol_prst_held(uint8_t iod, uint8_t oed, uint8_t known)
{
    return (uint8_t)(!(iod & LINE_PRST_BIT) && (oed & LINE_PRST_BIT) && (known & LINE_PRST_BIT));
}

uint8_t pol_prst_ok(uint8_t ifconfig, uint8_t iod, uint8_t oed, uint8_t known)
{
    if (!pol_ifclk_out48(ifconfig)) /* 30 MHz, or no IFCLK driven out (0xDF) */
        return 1;
    return pol_prst_held(iod, oed, known);
}

uint8_t pol_ifclk_check(uint8_t sel, uint8_t fpga_live, uint8_t cur, uint8_t iod, uint8_t oed, uint8_t known,
                        uint8_t *ifconfig)
{
    uint8_t v;
    if (pol_ifconfig(sel, &v) != FX2FW_ST_OK)
        return FX2FW_ST_BAD_ARG;
    if (fpga_live)
        return FX2FW_ST_STATE;
    if (v != cur && !pol_prst_held(iod, oed, known))
        return FX2FW_ST_REFUSED;
    *ifconfig = v;
    return FX2FW_ST_OK;
}

uint8_t pol_fpga_flags(uint8_t flags, uint8_t *sel)
{
    if (flags & (uint8_t)~FX2FW_FPGA_FLAGS_VALID)
        return FX2FW_ST_BAD_ARG;
    if (flags & FX2FW_FPGA_SET_IFCLK) {
        *sel = (uint8_t)((flags >> FX2FW_FPGA_IFCLK_SHIFT) & FX2FW_IFCLK_VALID);
    } else {
        if (flags & (FX2FW_IFCLK_VALID << FX2FW_FPGA_IFCLK_SHIFT))
            return FX2FW_ST_BAD_ARG; /* a selector without SET_IFCLK: host bug */
        *sel = POL_IFCLK_KEEP;
    }
    return FX2FW_ST_OK;
}

uint8_t pol_iod_latch(uint8_t v)
{
    return (uint8_t)(v | BOARD_IOD_FORCE);
}

#endif


uint8_t pol_pwr_state(uint8_t oea, uint8_t ioa_latch)
{
#if BOARD_HAS_PWR_EN
    if (!(oea & PWR_EN_BIT))
        return FX2FW_PWR_UNKNOWN;
    return (ioa_latch & PWR_EN_BIT) ? FX2FW_PWR_OFF : FX2FW_PWR_ON; /* active low */
#else
    (void)oea;
    (void)ioa_latch;
    return FX2FW_PWR_NA;
#endif
}

#if !defined(VARIANT_FULL) || VARIANT_FULL
uint8_t pol_keep_pwr(uint8_t v, uint8_t cur)
{
    return (uint8_t)((v & (uint8_t)~PWR_EN_BIT) | (cur & PWR_EN_BIT));
}

uint8_t pol_needs_power(uint8_t op)
{
#if BOARD_HAS_PWR_EN
    return (uint8_t)(op == FX2FW_OP_LINE || op == FX2FW_OP_PORT_WRITE || op == FX2FW_OP_IFCLK ||
                     op == FX2FW_OP_FPGA_BEGIN || op == FX2FW_OP_AUDIO);
#else
    (void)op;
    return 0;
#endif
}
#endif

uint8_t pol_req_len(uint8_t op, uint8_t len)
{
    uint8_t lo, hi;
    switch (op) {
    case FX2FW_OP_PROBE:
    case FX2FW_OP_INFO:
    case FX2FW_OP_PORT_READ:
    case FX2FW_OP_FIFO_RESET:
    case FX2FW_OP_FPGA_STATUS:
    case FX2FW_OP_FPGA_ABORT:   lo = 2; hi = 64; break; /* extra bytes ignored */
    case FX2FW_OP_ECHO:         lo = 2; hi = 63; break;
    case FX2FW_OP_PORT_WRITE:   lo = 6; hi = 3 + 3 * 20; break; /* [n] + n triples, checked again in the handler */
    case FX2FW_OP_LINE:         lo = 4; hi = 4; break;
    case FX2FW_OP_IFCLK:        lo = 3; hi = 3; break;
    case FX2FW_OP_I2C_WRITE:    lo = 3; hi = 64; break; /* addr + 0..61 data */
    case FX2FW_OP_I2C_READ:     lo = 4; hi = 12; break; /* addr nr + 0..8 write bytes */
    case FX2FW_OP_I2C_SPEED:    lo = 3; hi = 3; break;
    case FX2FW_OP_FPGA_BEGIN:   lo = 9; hi = 9; break;
    case FX2FW_OP_FPGA_DATA:    lo = 3; hi = 64; break; /* 1..62 data bytes */
    case FX2FW_OP_FPGA_END:     lo = 4; hi = 4; break;
    case FX2FW_OP_POWER:        /* action */
    case FX2FW_OP_AUDIO:        lo = 3; hi = 3; break;
    case FX2FW_OP_FPGA_STAMP:   lo = 2; hi = 2 + FX2FW_STAMP_LEN; break; /* read or set: 2 or 18 (handler) */
    default: return FX2FW_ST_UNKNOWN_OP;
    }
    return (len < lo || len > hi) ? FX2FW_ST_BAD_LEN : FX2FW_ST_OK;
}
