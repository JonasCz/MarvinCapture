/*
 * MarvinCapture FX2 firmware - host unit test of the pure policy logic (src/policy.c).
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Built with the host cc for each BOARD (make test).
 */
#include <stdio.h>
#include <stdint.h>
#include "policy.h"
#include "fx2fw_proto.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static void test_i2c(void)
{
    int a, n_allowed = 0;
    for (a = 0; a < 256; a++) {
        uint8_t ok = pol_i2c_allowed((uint8_t)a);
        /* the whole EEPROM range, both R/W bits, is never allowed */
        if ((a & 0xF0) == 0xA0)
            CHECK(!ok);
        CHECK(pol_i2c_is_eeprom((uint8_t)a) == ((a & 0xF0) == 0xA0));
        n_allowed += ok;
    }
    CHECK(pol_i2c_allowed(0x4A) && pol_i2c_allowed(0x4B));
    CHECK(pol_i2c_allowed(0x54) && pol_i2c_allowed(0x55));
    CHECK(pol_i2c_allowed(0xF0) && pol_i2c_allowed(0xF1));
    CHECK(!pol_i2c_allowed(0xA2) && !pol_i2c_allowed(0xA3)); /* 700 boot EEPROM 0x51 */
    CHECK(!pol_i2c_allowed(0xA0) && !pol_i2c_allowed(0xA1)); /* Deluxe C0 EEPROM 0x50 */
    CHECK(!pol_i2c_allowed(0x10));                           /* the vendor's port pseudo-device */
    CHECK(!pol_i2c_allowed(0x00));                           /* general call */
    CHECK(n_allowed == 6);
#if BOARD == BOARD_DELUXE
    /* the one read-only EEPROM exception: the ID EEPROM 0x50 (8-bit 0xA0/0xA1), one sub-address
     * byte; no other address, no other write-phase length */
    for (a = 0; a < 256; a++) {
        uint8_t nw;
        for (nw = 0; nw <= 8; nw++)
            CHECK(pol_i2c_ee_read_ok((uint8_t)a, nw) == ((a == 0xA0 || a == 0xA1) && nw == 1));
    }
#endif
}

static void test_ports(void)
{
    uint8_t args[9];
    int port, bit;

    /* every bit outside the writable mask is refused, alone */
    for (port = 0; port < PORT_COUNT; port++) {
        for (bit = 0; bit < 8; bit++) {
            uint8_t m = (uint8_t)(1u << bit);
            args[0] = (uint8_t)port; args[1] = m; args[2] = 0xFF;
            CHECK(pol_port_write_check(args, 1) ==
                  ((pol_port_writable((uint8_t)port) & m) ? FX2FW_ST_OK : FX2FW_ST_REFUSED));
        }
    }
    args[0] = PORT_COUNT; args[1] = 0; args[2] = 0;
    CHECK(pol_port_write_check(args, 1) == FX2FW_ST_BAD_ARG);

    /* all-or-nothing: one bad triple refuses the whole list */
    args[0] = PORT_IOD; args[1] = 0x01; args[2] = 0x01;
    args[3] = PORT_IOD; args[4] = 0x40; args[5] = 0x00;   /* PD6 */
    args[6] = PORT_IOA; args[7] = 0x08; args[8] = 0x08;
#if BOARD == BOARD_MARVIN56
    CHECK(pol_port_write_check(args, 3) == FX2FW_ST_REFUSED);
    /* 500/700: nCONFIG (PD6) and its OE, DCLK/DATA, the inputs: never */
    CHECK(!(pol_port_writable(PORT_IOD) & 0xF0));
    CHECK(!(pol_port_writable(PORT_OED) & 0xF0));
    CHECK(!(pol_port_writable(PORT_OEA) & 0x01));  /* PA0 CONF_DONE input */
    CHECK(pol_port_writable(PORT_IOD) == 0x0F);    /* PD0-PD3 incl. PRST# */
    CHECK(!(pol_port_writable(PORT_IOA) & 0x02));  /* PA1 = power enable: POWER op only */
    CHECK(!(pol_port_writable(PORT_OEA) & 0x02));
    CHECK(PWR_EN_BIT == 0x02 && BOARD_HAS_PWR_EN == 1);
#else
    CHECK(pol_port_write_check(args, 3) == FX2FW_ST_OK); /* Deluxe PD6 is a mode line */
    CHECK(pol_port_writable(PORT_IOE) == 0 && pol_port_writable(PORT_OEE) == 0); /* loader port */
    CHECK(pol_port_writable(PORT_OED) == 0);
#endif
    CHECK(pol_port_writable(PORT_IOC) == 0);

    CHECK(pol_port_apply(0xF0, 0x0F, 0x05) == 0xF5);
    CHECK(pol_port_apply(0xFF, 0x04, 0x00) == 0xFB);
    CHECK(pol_port_apply(0x40, 0x00, 0x00) == 0x40);
}

static void test_lines(void)
{
    uint8_t p, b;
    CHECK(pol_line(FX2FW_LINE_PRST, &p, &b) == FX2FW_ST_OK && p == PORT_IOD && b == 0x04);
    CHECK(pol_line(FX2FW_LINE_SAA_CE, &p, &b) == FX2FW_ST_OK && p == PORT_IOD && b == 0x01);
    CHECK(pol_line(FX2FW_LINE_ENC_RST, &p, &b) == FX2FW_ST_OK && b == 0x02);
    CHECK(pol_line(FX2FW_LINE_CODEC_RST, &p, &b) == FX2FW_ST_OK && b == 0x08);
    CHECK(pol_line(FX2FW_LINE_FPGA_BLK, &p, &b) == FX2FW_ST_OK && p == PORT_IOA && b == 0x08);
    /* PA1 (power enable on the 500/510/700/710; not an output on the Deluxe): no line */
    CHECK(pol_line(FX2FW_LINE_AUX, &p, &b) == FX2FW_ST_BAD_ARG);
    CHECK(pol_line(FX2FW_LINE_COUNT, &p, &b) == FX2FW_ST_BAD_ARG);
    CHECK(pol_line(0xFF, &p, &b) == FX2FW_ST_BAD_ARG);
}

static void test_alts(void)
{
    CHECK(pol_alt_allowed(0, 0, 0x0D));
    CHECK(!pol_alt_allowed(2, 0, 0x0F)); /* full speed: alt 0 only */
    CHECK(!pol_alt_allowed(3, 0, 0x0F));
    CHECK(pol_alt_allowed(0, 1, 0x0D));
    CHECK(!pol_alt_allowed(1, 1, 0x0D));
    CHECK(pol_alt_allowed(2, 1, 0x0D));
    CHECK(pol_alt_allowed(3, 1, 0x0D));
    CHECK(pol_alt_allowed(1, 1, 0x0F));
    CHECK(!pol_alt_allowed(4, 1, 0xFF));
    CHECK(!pol_alt_allowed(0xFF, 1, 0xFF));
}

static void test_ifclk(void)
{
    uint8_t v = 0;
    CHECK(pol_ifconfig(0, &v) == FX2FW_ST_OK && v == 0xA3);  /* vendor streaming value */
    CHECK(pol_ifconfig(FX2FW_IFCLK_48MHZ, &v) == FX2FW_ST_OK && v == 0xE3);
    CHECK(pol_ifconfig(FX2FW_IFCLK_48MHZ | FX2FW_IFCLK_INVERT, &v) == FX2FW_ST_OK && v == 0xF3);
    CHECK(pol_ifconfig(0x04, &v) == FX2FW_ST_BAD_ARG);
    CHECK(pol_ifconfig(0x80, &v) == FX2FW_ST_BAD_ARG);
}

/* B1 + owner 2026-12-18: IFCLK only while the FPGA is unconfigured; any
 * IFCONFIG change only while PRST# (PD2) is driven low by us (known shadow
 * bit); releasing PRST# refused while IFCLK is driven out at 48 MHz. */
static void test_ifclk_interlocks(void)
{
    uint8_t v = 0x55;
    const uint8_t held_iod = 0xCB, held_oed = 0x7F;   /* PD2 latch 0, OE on (vendor state) */
    const uint8_t rel_iod = 0xCF;                     /* PD2 latch 1 */
    const uint8_t K = 0xFF, U = 0x00;                 /* shadow known / unknown (takeover) */
    CHECK(pol_prst_held(held_iod, held_oed, K));
    CHECK(!pol_prst_held(rel_iod, held_oed, K));
    CHECK(!pol_prst_held(held_iod, 0x7B, K));          /* OE off: floating, not held */
    CHECK(!pol_prst_held(held_iod, held_oed, U));      /* re-review 1: a pin read is not "held" */
    CHECK(!pol_prst_held(held_iod, held_oed, 0xFB));   /* only the PD2 known bit counts */
    CHECK(pol_prst_held(held_iod, held_oed, 0x04));
    /* re-review 3: what counts as "48 MHz": IFCLK actually driven out */
    CHECK(pol_ifclk_out48(0xE3) && pol_ifclk_out48(0xF3));
    CHECK(!pol_ifclk_out48(0xDF));                    /* vendor boot value: IFCLKOE = 0 */
    CHECK(!pol_ifclk_out48(0x63));                    /* external IFCLK source */
    CHECK(!pol_ifclk_out48(0xA3));
    CHECK(pol_ifclk_out(0xA3) && pol_ifclk_out(0xE3) && !pol_ifclk_out(0xDF) && !pol_ifclk_out(0x23));
    /* 30 MHz (or no IFCLK out): PRST# state irrelevant */
    CHECK(pol_prst_ok(0xA3, rel_iod, held_oed, K));
    CHECK(pol_prst_ok(0xA3, held_iod, 0x00, U));
    CHECK(pol_prst_ok(0xDF, rel_iod, held_oed, U));
    /* 48 MHz: only with PRST# held and known */
    CHECK(pol_prst_ok(0xE3, held_iod, held_oed, K));
    CHECK(!pol_prst_ok(0xE3, rel_iod, held_oed, K));
    CHECK(!pol_prst_ok(0xE3, held_iod, 0x7B, K));
    CHECK(!pol_prst_ok(0xE3, held_iod, held_oed, U));
    /* the IFCLK op / FPGA_BEGIN check: any change needs PRST# held */
    CHECK(pol_ifclk_check(FX2FW_IFCLK_48MHZ, 0, 0xA3, held_iod, held_oed, K, &v) == FX2FW_ST_OK && v == 0xE3);
    v = 0x55;
    CHECK(pol_ifclk_check(FX2FW_IFCLK_48MHZ, 0, 0xA3, rel_iod, held_oed, K, &v) == FX2FW_ST_REFUSED && v == 0x55);
    CHECK(pol_ifclk_check(FX2FW_IFCLK_48MHZ, 0, 0xA3, held_iod, held_oed, U, &v) == FX2FW_ST_REFUSED);
    CHECK(pol_ifclk_check(0, 0, 0xA3, rel_iod, held_oed, K, &v) == FX2FW_ST_OK && v == 0xA3); /* no change */
    v = 0x55;
    CHECK(pol_ifclk_check(FX2FW_IFCLK_INVERT, 0, 0xA3, rel_iod, held_oed, K, &v) == FX2FW_ST_REFUSED && v == 0x55);
    CHECK(pol_ifclk_check(0, 0, 0xDF, rel_iod, held_oed, K, &v) == FX2FW_ST_REFUSED);  /* 0xDF -> 0xA3 */
    CHECK(pol_ifclk_check(0, 0, 0xDF, held_iod, held_oed, K, &v) == FX2FW_ST_OK && v == 0xA3);
    CHECK(pol_ifclk_check(0, 0, 0xE3, held_iod, held_oed, K, &v) == FX2FW_ST_OK && v == 0xA3);
    v = 0x55;
    CHECK(pol_ifclk_check(0, 1, 0xE3, held_iod, held_oed, K, &v) == FX2FW_ST_STATE && v == 0x55);   /* FPGA live */
    CHECK(pol_ifclk_check(FX2FW_IFCLK_48MHZ, 1, 0xA3, held_iod, held_oed, K, &v) == FX2FW_ST_STATE);
    CHECK(pol_ifclk_check(0x04, 0, 0xA3, held_iod, held_oed, K, &v) == FX2FW_ST_BAD_ARG);
    /* FPGA_BEGIN flags */
    {
        uint8_t sel = 0;
        CHECK(pol_fpga_flags(0, &sel) == FX2FW_ST_OK && sel == POL_IFCLK_KEEP);
        CHECK(pol_fpga_flags(FX2FW_FPGA_SRC_EP2, &sel) == FX2FW_ST_OK && sel == POL_IFCLK_KEEP);
        CHECK(pol_fpga_flags(FX2FW_FPGA_SET_IFCLK, &sel) == FX2FW_ST_OK && sel == 0);
        CHECK(pol_fpga_flags(FX2FW_FPGA_SET_IFCLK | (FX2FW_IFCLK_48MHZ << FX2FW_FPGA_IFCLK_SHIFT), &sel)
              == FX2FW_ST_OK && sel == FX2FW_IFCLK_48MHZ);
        CHECK(pol_fpga_flags(0x0F, &sel) == FX2FW_ST_OK && sel == FX2FW_IFCLK_VALID);
        CHECK(pol_fpga_flags(FX2FW_IFCLK_48MHZ << FX2FW_FPGA_IFCLK_SHIFT, &sel) == FX2FW_ST_BAD_ARG);
        CHECK(pol_fpga_flags(0x10, &sel) == FX2FW_ST_BAD_ARG);
        CHECK(pol_fpga_flags(0x80, &sel) == FX2FW_ST_BAD_ARG);
    }
}

/* S1: whole-byte IOD writes latch from the shadow; on the 500/700 PD6 (nCONFIG) is always 1. */
static void test_iod_latch(void)
{
    int v;
    for (v = 0; v < 256; v++) {
#if BOARD == BOARD_MARVIN56
        CHECK(pol_iod_latch((uint8_t)v) == (uint8_t)(v | 0x40));
#else
        CHECK(pol_iod_latch((uint8_t)v) == (uint8_t)v);   /* Deluxe nCONFIG is PE5 (IOE shadow) */
#endif
    }
}

static void test_lengths(void)
{
    int op;
    CHECK(pol_req_len(FX2FW_OP_PROBE, 2) == FX2FW_ST_OK);
    CHECK(pol_req_len(FX2FW_OP_PROBE, 1) == FX2FW_ST_BAD_LEN);
    CHECK(pol_req_len(FX2FW_OP_ECHO, 63) == FX2FW_ST_OK);
    CHECK(pol_req_len(FX2FW_OP_ECHO, 64) == FX2FW_ST_BAD_LEN);   /* reply would exceed 64 */
    CHECK(pol_req_len(FX2FW_OP_LINE, 4) == FX2FW_ST_OK);
    CHECK(pol_req_len(FX2FW_OP_LINE, 5) == FX2FW_ST_BAD_LEN);
    CHECK(pol_req_len(FX2FW_OP_I2C_WRITE, 64) == FX2FW_ST_OK);
    CHECK(pol_req_len(FX2FW_OP_I2C_READ, 13) == FX2FW_ST_BAD_LEN);
    CHECK(pol_req_len(FX2FW_OP_FPGA_BEGIN, 9) == FX2FW_ST_OK);
    CHECK(pol_req_len(FX2FW_OP_FPGA_BEGIN, 8) == FX2FW_ST_BAD_LEN);
    CHECK(pol_req_len(FX2FW_OP_FPGA_DATA, 64) == FX2FW_ST_OK);
    CHECK(pol_req_len(FX2FW_OP_PORT_WRITE, 6) == FX2FW_ST_OK);
    /* 1.3: the LED op is gone (UNKNOWN_OP); POWER takes one action byte */
    CHECK(pol_req_len(0x46, 5) == FX2FW_ST_UNKNOWN_OP);
    CHECK(pol_req_len(FX2FW_OP_POWER, 3) == FX2FW_ST_OK);
    CHECK(pol_req_len(FX2FW_OP_POWER, 2) == FX2FW_ST_BAD_LEN);
    CHECK(pol_req_len(FX2FW_OP_POWER, 4) == FX2FW_ST_BAD_LEN);
    /* 1.4: FPGA_STAMP read (2) or set (18); the handler refuses the lengths between */
    CHECK(pol_req_len(FX2FW_OP_FPGA_STAMP, 2) == FX2FW_ST_OK);
    CHECK(pol_req_len(FX2FW_OP_FPGA_STAMP, 2 + FX2FW_STAMP_LEN) == FX2FW_ST_OK);
    CHECK(pol_req_len(FX2FW_OP_FPGA_STAMP, 3 + FX2FW_STAMP_LEN) == FX2FW_ST_BAD_LEN);
    CHECK(!pol_needs_power(FX2FW_OP_FPGA_STAMP));
    /* none of the vendor opcodes is ours: a vendor command sent to us is answered UNKNOWN */
    {
        static const uint8_t vendor_ops[] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09,
                                              0x0c, 0x80, 0x81, 0xe0 };
        unsigned i;
        for (i = 0; i < sizeof(vendor_ops); i++)
            CHECK(pol_req_len(vendor_ops[i], 8) == FX2FW_ST_UNKNOWN_OP);
    }
    for (op = 0; op < 256; op++) {
        uint8_t st = pol_req_len((uint8_t)op, 64);
        CHECK(st == FX2FW_ST_OK || st == FX2FW_ST_BAD_LEN || st == FX2FW_ST_UNKNOWN_OP);
    }
}

/* PA1 = the FPGA / analog power enable (active low): no generic write can move
 * it (LINE, PORT_WRITE: policy masks; ports_write / pa3_hold: pol_keep_pwr),
 * and the ops that drive pins into the powered section need it on. */
static void test_power(void)
{
    int v, cur, op;
    uint8_t args[3], p, b, l;
    /* ports_write keeps the PA1 bit of the current shadow / OEA, whatever it is given */
    for (v = 0; v < 256; v++)
        for (cur = 0; cur < 256; cur += 0x55) {
            uint8_t r = pol_keep_pwr((uint8_t)v, (uint8_t)cur);
            CHECK((r & PWR_EN_BIT) == (cur & PWR_EN_BIT));
            CHECK((r & (uint8_t)~PWR_EN_BIT) == (v & (uint8_t)~PWR_EN_BIT));
        }
    /* pa3_hold (IOA | PA3) and LINE fpga-blk keep PA1 at the inherited level */
    CHECK(pol_keep_pwr(0x08, 0x00) == 0x08);                             /* PA1 stays 0 (on) */
    CHECK(pol_keep_pwr(0x08, 0x02) == (uint8_t)(0x08 | PWR_EN_BIT));    /* PA1 stays 1 (off) */
    CHECK(pol_keep_pwr(pol_port_apply(0x0A, 0x08, 0x00), 0x0A) == 0x02); /* LINE fpga-blk low */
    /* PORT_WRITE / LINE: no host write of PA1 or its OE, on any board */
    for (op = PORT_IOA; op <= PORT_OEA; op += PORT_OEA - PORT_IOA) {
        args[0] = (uint8_t)op; args[1] = 0x02; args[2] = 0x00;
        CHECK(pol_port_write_check(args, 1) == FX2FW_ST_REFUSED);
    }
    for (l = 0; l < FX2FW_LINE_COUNT; l++)
        if (pol_line(l, &p, &b) == FX2FW_ST_OK)
            CHECK(!((p == PORT_IOA || p == PORT_OEA) && (b & 0x02)));
#if BOARD_HAS_PWR_EN
    CHECK(pol_pwr_state(0x8A, 0x01) == FX2FW_PWR_ON);       /* vendor after `0c 01` */
    CHECK(pol_pwr_state(0x02, 0x0B) == FX2FW_PWR_OFF);      /* vendor boot: PA1 = 1, driven */
    CHECK(pol_pwr_state(0x88, 0x00) == FX2FW_PWR_UNKNOWN);  /* PA1 not driven */
    /* FPGA load (and every pin-driving op) refused while the power is not on */
    for (op = 0; op < 256; op++) {
        int need = op == FX2FW_OP_LINE || op == FX2FW_OP_PORT_WRITE || op == FX2FW_OP_IFCLK ||
                   op == FX2FW_OP_FPGA_BEGIN || op == FX2FW_OP_AUDIO;
        CHECK(pol_needs_power((uint8_t)op) == need);
    }
    CHECK(!pol_needs_power(FX2FW_OP_POWER) && !pol_needs_power(FX2FW_OP_PROBE) &&
          !pol_needs_power(FX2FW_OP_I2C_READ) && !pol_needs_power(FX2FW_OP_FPGA_STATUS));
#else
    CHECK(pol_pwr_state(0x88, 0x00) == FX2FW_PWR_NA && pol_pwr_state(0xFF, 0xFF) == FX2FW_PWR_NA);
    for (op = 0; op < 256; op++)
        CHECK(!pol_needs_power((uint8_t)op));
    CHECK(pol_keep_pwr(0x5A, 0xA5) == 0x5A);                /* no power bit: a plain write */
#endif
}

int main(void)
{
    test_i2c();
    test_ports();
    test_lines();
    test_alts();
    test_ifclk();
    test_ifclk_interlocks();
    test_iod_latch();
    test_lengths();
    test_power();
    printf("test_policy (BOARD=%d): %s\n", BOARD, fails ? "FAILED" : "OK");
    return fails ? 1 : 0;
}
