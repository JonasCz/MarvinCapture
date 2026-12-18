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
    CHECK(!(pol_port_writable(PORT_IOA) & 0x02));  /* 1.2: PA1 = LED engine */
    CHECK(!(pol_port_writable(PORT_OEA) & 0x02));
    CHECK(LED_ENGINE == 1);                        /* host build counts as full */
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
    /* 1.2: PA1 belongs to the LED engine (700/710) or is never driven (500/510, Deluxe) */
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
    /* 1.2 LED: kind flags repeat, + 1..29 RAW steps of 2 bytes */
    CHECK(pol_req_len(FX2FW_OP_LED, 4) == FX2FW_ST_BAD_LEN);
    CHECK(pol_req_len(FX2FW_OP_LED, 5) == FX2FW_ST_OK);
    CHECK(pol_req_len(FX2FW_OP_LED, 63) == FX2FW_ST_OK);
    CHECK(pol_req_len(FX2FW_OP_LED, 64) == FX2FW_ST_BAD_LEN);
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
    printf("test_policy (BOARD=%d): %s\n", BOARD, fails ? "FAILED" : "OK");
    return fails ? 1 : 0;
}
