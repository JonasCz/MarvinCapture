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
#if BOARD == BOARD_MARVIN56
    CHECK(pol_line(FX2FW_LINE_AUX, &p, &b) == FX2FW_ST_OK && p == PORT_IOA && b == 0x02);
#else
    CHECK(pol_line(FX2FW_LINE_AUX, &p, &b) == FX2FW_ST_BAD_ARG);
#endif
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
    test_lengths();
    printf("test_policy (BOARD=%d): %s\n", BOARD, fails ? "FAILED" : "OK");
    return fails ? 1 : 0;
}
