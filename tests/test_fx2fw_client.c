/*
 * Pinnacle Studio 500-USB open driver
 * Copyright (C) 2026 Jonas Cz.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License
 * for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

/* ctest for marvin_hw_fx2fw.[ch] and p1394_transport_i2c_fx2fw.c, built once per board
 * (-DBOARD=0 marvin56, -DBOARD=1 Deluxe) together with the firmware's own fx2fw/src/policy.c:
 *
 *  - a fake device that answers EP1 as our firmware does (docs/reference/fx2-firmware.md#ep1-protocol),
 *    its refuse decisions made by the firmware's policy code itself; every request
 *    the firmware would refuse by policy counts as a violation (the host must not send it);
 *  - the vendor firmware (2-byte f8 answer, silence otherwise) and a stale vendor reply in
 *    front of ours;
 *  - the host policy mirror against fx2fw/src/board.h, the guard's opcodes against fx2fw_proto.h;
 *  - the takeover (section 8) against a fake FX2 (0xA0 RAM, CPUCS, descriptors from the real
 *    ee700.bin / ee500.bin, SET_CONFIGURATION/INTERFACE), with the embedded images when built in;
 *  - the 1394 tunnel's I2C binding. */

#include "marvin_hw_device.h"
#include "marvin_hw_fx2fw.h"
#include "marvin_hw_bringup.h"
#include "marvin_hw_bootee.h"
#include "marvin_hw_fx2ram_files.h"
#include "marvin_hw_mode.h"
#include "marvin_hw_cfg_guard.h"
#include "p1394_transport_i2c_fx2fw.h"
#include "fx2fw_proto.h"
#include "policy.h"   /* fx2fw/src: the firmware's own policy, built for BOARD */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef FX2RAM_EEPROM_DIR
#define FX2RAM_EEPROM_DIR "docs/datasheets/fx2-eeprom"
#endif

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

/* ------------------------------------------------------------------ fake firmware (EP1) */

enum { M_SILENT = 0, M_VENDOR, M_OURS };

typedef struct {
    int mode, variant;
    uint8_t q[32][64];
    int qlen[32], qh, qt;
    int outs, violations, ep2_bytes;
    uint8_t port[7];
    uint8_t regs[3][256];   /* 0x4A, 0x54, 0xF0 */
    uint8_t ee[128];        /* Deluxe: the C0 ID EEPROM at 0x50 (read-only exception) */
    int ee_reads;
    uint8_t ptr[3];
    uint8_t ifconfig, i2ctl, config, alt;
    uint8_t info[32];
    int fpga_state;
    uint32_t remaining, shifted;
    uint8_t stamp[16];      /* FPGA_STAMP (fpga.c fpga_stamp_op) */
    int stamp_set;
    int ifclk_ops;
    int begin_flags;        /* flags of the last FPGA_BEGIN, -1 = none */
    int stale_next;         /* push a reply with another tag before the next real one */
    int swallow_next;       /* answer nothing to the next request */
    int nack_next;          /* next I2C op: NACK */
    int power;              /* FX2FW_PWR_* (power.c), NA on the Deluxe */
    int power_ops, power_ups;
    int audio_on;           /* AUDIO op (audio.c): audio packets come between the replies */
    int audio_fill;         /* ... this many in front of each reply */
    unsigned audio_sent;
    int probe_len;          /* != 0: PROBE answers this many bytes (another build of ours, e.g. 0.3: 23) */
    int ops[256];           /* EP1 requests received, by opcode */
} fw_t;

static void push(fw_t *f, const uint8_t *b, int n)
{
    memcpy(f->q[f->qt % 32], b, (size_t)n);
    f->qlen[f->qt % 32] = n;
    f->qt++;
}

static int dev_index(uint8_t a8)
{
    a8 &= 0xfe;
    return a8 == 0x4a ? 0 : a8 == 0x54 ? 1 : a8 == 0xf0 ? 2 : -1;
}

static uint8_t port_get(fw_t *f, uint8_t id) { return id < 7 ? f->port[id] : 0; }

static void put_ports(fw_t *f, uint8_t *rep, int *n)
{
    for (int i = 0; i < 7; i++)
        rep[3 + i] = f->port[i];
    *n = 10;
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void fpga_st(fw_t *f, uint8_t *d)
{
    d[0] = (uint8_t)f->fpga_state; d[1] = 1; d[2] = f->fpga_state == 0; d[3] = 0;
    put_u32(d + 4, f->remaining);
    put_u32(d + 8, f->shifted);
}

/* ep1.c dispatch, with the firmware's policy.c */
static uint8_t dispatch(fw_t *f, const uint8_t *req, int len, uint8_t *rep, int *n)
{
    uint8_t st = pol_req_len(req[0], (uint8_t)len);
    if (st != FX2FW_ST_OK)
        return st;
    switch (req[0]) {
    case FX2FW_OP_PROBE: {
        uint8_t *d = rep + 3;
        memset(d, 0, 20);
        d[0] = 'M'; d[1] = 'C'; d[2] = 'F'; d[3] = 'W';
        d[4] = FX2FW_PROTO_MAJOR; d[5] = FX2FW_PROTO_MINOR; d[6] = 1; d[7] = 0;
        d[8] = (uint8_t)f->variant; d[9] = BOARD; d[10] = (uint8_t)(1 | (f->config ? 2 : 0) | (BOARD == 1 ? 0x0C : 0)); /* Deluxe: VBUS sense, present */
        d[11] = f->config; d[12] = f->alt; d[13] = 0x0D;
        d[14] = f->variant ? 0x1F | FX2FW_FEAT_ZEROLENIN : 0;   /* fw 0.6: alt 3 ZEROLENIN (full) */
        if (f->variant && BOARD == 0)
            d[14] |= FX2FW_FEAT_POWER;
        d[20] = (uint8_t)f->power;
        d[16] = f->ifconfig; d[17] = f->i2ctl; d[18] = 0x12; d[19] = 4;
        *n = f->probe_len ? f->probe_len : FX2FW_PROBE_LEN;
        return 0;
    }
    case FX2FW_OP_ECHO:
        memcpy(rep + 3, req + 2, (size_t)(len - 2));
        *n = len + 1;
        return 0;
    case FX2FW_OP_INFO:
        memcpy(rep + 3, f->info, 32);
        *n = 35;
        return 0;
    }
    if (!f->variant)
        return FX2FW_ST_NOT_BUILT;
    /* ep1.c: pin-driving ops need the power on (policy.c pol_needs_power) */
    if (BOARD == 0 && pol_needs_power(req[0]) && f->power != FX2FW_PWR_ON)
        return FX2FW_ST_STATE;
    switch (req[0]) {
    case FX2FW_OP_PORT_READ:
        put_ports(f, rep, n);
        return 0;
    case FX2FW_OP_PORT_WRITE: {
        uint8_t k = req[2];
        if (k == 0 || len != 3 + 3 * k)
            return FX2FW_ST_BAD_LEN;
        st = pol_port_write_check(req + 3, k);
        if (st)
            return st;
        for (int i = 0; i < k; i++) {
            const uint8_t *t = req + 3 + 3 * i;
            if (((f->ifconfig & 0xE0) == 0xE0) && (((t[0] == 1) && (t[1] & 4) && (t[2] & 4)) ||
                                         ((t[0] == 3) && (t[1] & 4) && !(t[2] & 4))))
                return FX2FW_ST_REFUSED;
        }
        for (int i = 0; i < k; i++) {
            uint8_t id = req[3 + 3 * i];
            f->port[id] = pol_port_apply(f->port[id], req[4 + 3 * i], req[5 + 3 * i]);
        }
        put_ports(f, rep, n);
        return 0;
    }
    case FX2FW_OP_LINE: {
        uint8_t p, b, level = req[3];
        st = pol_line(req[2], &p, &b);
        if (st)
            return st;
        if (level > 2)
            return FX2FW_ST_BAD_ARG;
        uint8_t oe = p == PORT_IOA ? PORT_OEA : PORT_OED;
        if (req[2] == FX2FW_LINE_PRST && level != 0 && (f->ifconfig & 0xE0) == 0xE0)
            return FX2FW_ST_REFUSED;   /* interlock: no PRST# release at 48 MHz */
        if ((level == 2 || !(port_get(f, oe) & b)) && !(pol_port_writable(oe) & b))
            return FX2FW_ST_REFUSED;
        if (level == 2) {
            f->port[oe] &= (uint8_t)~b;
        } else {
            f->port[p] = pol_port_apply(f->port[p], b, level ? b : 0);
            f->port[oe] |= b;
        }
        put_ports(f, rep, n);
        return 0;
    }
    case FX2FW_OP_IFCLK: {
        uint8_t v;
        st = pol_ifconfig(req[2], &v);
        if (st)
            return st;
        if (v != f->ifconfig && !((f->port[3] & 4) && !(f->port[1] & 4)))
            return FX2FW_ST_REFUSED;   /* interlock: any IFCLK change only with PRST# held */
        f->ifconfig = v;
        f->ifclk_ops++;
        rep[3] = v;
        *n = 4;
        return 0;
    }
    case FX2FW_OP_FIFO_RESET:
        return 0;
    case FX2FW_OP_I2C_WRITE: {
        int d = dev_index(req[2]);
        if (!pol_i2c_allowed(req[2]) || d < 0)
            return FX2FW_ST_REFUSED;
        rep[3] = 0;
        *n = 4;
        if (f->nack_next) {
            f->nack_next = 0;
            return FX2FW_ST_NACK;
        }
        if (len > 3) {
            f->ptr[d] = req[3];
            for (int i = 4; i < len; i++)
                f->regs[d][f->ptr[d]++] = req[i];
        }
        rep[3] = (uint8_t)(len - 3);
        return 0;
    }
    case FX2FW_OP_I2C_READ: {
        uint8_t nr = req[3];
        if (nr == 0 || nr > 61)
            return FX2FW_ST_BAD_ARG;
#if BOARD == 1
        /* i2c.c: the Deluxe build's ID EEPROM read (policy.c pol_i2c_ee_read_ok) */
        if (pol_i2c_ee_read_ok(req[2], (uint8_t)(len - 4))) {
            for (int i = 0; i < nr; i++)
                rep[3 + i] = f->ee[(req[4] + i) & 0x7f];
            f->ee_reads++;
            *n = 3 + nr;
            return 0;
        }
#endif
        int d = dev_index(req[2]);
        if (!pol_i2c_allowed(req[2]) || d < 0)
            return FX2FW_ST_REFUSED;
        if (f->nack_next) {
            f->nack_next = 0;
            return FX2FW_ST_NACK;
        }
        if (len > 4)
            f->ptr[d] = req[4];
        for (int i = 0; i < nr; i++)
            rep[3 + i] = f->regs[d][f->ptr[d]++];
        *n = 3 + nr;
        return 0;
    }
    case FX2FW_OP_I2C_SPEED:
        if (req[2] > 1)
            return FX2FW_ST_BAD_ARG;
        f->i2ctl = req[2];
        rep[3] = f->i2ctl;
        *n = 4;
        return 0;
    case FX2FW_OP_FPGA_BEGIN: {
        uint32_t l = (uint32_t)req[2] | (uint32_t)req[3] << 8 | (uint32_t)req[4] << 16 | (uint32_t)req[5] << 24;
        if ((req[6] & (uint8_t)~FX2FW_FPGA_FLAGS_VALID) || !l)
            return FX2FW_ST_BAD_ARG;
        if (req[6] & FX2FW_FPGA_SET_IFCLK) {
            uint8_t v;
            if (pol_ifconfig((uint8_t)(req[6] >> FX2FW_FPGA_IFCLK_SHIFT), &v))
                return FX2FW_ST_BAD_ARG;
            if (v != f->ifconfig && !((f->port[3] & 4) && !(f->port[1] & 4)))
                return FX2FW_ST_REFUSED;
            f->ifconfig = v;
            f->ifclk_ops++;
        } else if ((f->ifconfig & 0xA0) != 0xA0) {
            return FX2FW_ST_STATE;     /* IFCLK not driven out (vendor boot 0xDF) */
        }
        f->begin_flags = req[6];
        f->stamp_set = 0;          /* fpga_begin: the image is about to go */
        f->remaining = l;
        f->shifted = 0;
        f->fpga_state = FX2FW_FPGA_ACTIVE;
        rep[3] = 1; rep[4] = 0;
        *n = 5;
        return 0;
    }
    case FX2FW_OP_FPGA_DATA:
        if (f->fpga_state != FX2FW_FPGA_ACTIVE)
            return FX2FW_ST_STATE;
        if ((uint32_t)(len - 2) > f->remaining)
            return FX2FW_ST_BAD_LEN;
        f->remaining -= (uint32_t)(len - 2);
        f->shifted += (uint32_t)(len - 2);
        put_u32(rep + 3, f->remaining);
        *n = 7;
        return 0;
    case FX2FW_OP_FPGA_END:
        if (f->fpga_state != FX2FW_FPGA_ACTIVE)
            return FX2FW_ST_STATE;
        f->fpga_state = f->remaining ? FX2FW_FPGA_ERROR : FX2FW_FPGA_IDLE;
        fpga_st(f, rep + 3);
        *n = 15;
        return f->remaining ? FX2FW_ST_STATE : 0;
    case FX2FW_OP_FPGA_STATUS:
        fpga_st(f, rep + 3);
        *n = 15;
        return 0;
    case FX2FW_OP_FPGA_ABORT:
        f->fpga_state = FX2FW_FPGA_IDLE;
        return 0;
    case FX2FW_OP_FPGA_STAMP: {                     /* fpga.c fpga_stamp_op (500/700 build only) */
        if (BOARD != 0)
            return FX2FW_ST_NOT_BUILT;
        int ok = f->fpga_state == FX2FW_FPGA_IDLE, args = len - 2;
        st = 0;
        if (args != 0 && args != FX2FW_STAMP_LEN)
            return FX2FW_ST_BAD_LEN;
        if (args && !ok) {
            st = FX2FW_ST_STATE;
        } else if (args) {
            memcpy(f->stamp, req + 2, FX2FW_STAMP_LEN);
            f->stamp_set = 1;
        }
        ok = ok && f->stamp_set;
        rep[3] = (uint8_t)ok;
        for (int i = 0; i < FX2FW_STAMP_LEN; i++)
            rep[4 + i] = ok ? f->stamp[i] : 0;
        *n = FX2FW_STAMP_REPLY_LEN;
        return st;
    }
    case FX2FW_OP_AUDIO:                            /* audio.c audio_op */
        if (BOARD != 0)
            return FX2FW_ST_NOT_BUILT;
        if (req[2] > FX2FW_AUDIO_STATUS)
            return FX2FW_ST_BAD_ARG;
        if (req[2] == FX2FW_AUDIO_ON && f->alt != 3)
            return FX2FW_ST_STATE;
        if (req[2] != FX2FW_AUDIO_STATUS)
            f->audio_on = req[2] == FX2FW_AUDIO_ON;
        rep[3] = (uint8_t)f->audio_on; rep[4] = 2; rep[5] = 9;
        *n = FX2FW_AUDIO_REPLY_LEN;
        return 0;
    case FX2FW_OP_POWER:                            /* power.c power_op */
        if (BOARD != 0)
            return FX2FW_ST_NOT_BUILT;
        f->power_ops++;
        st = 0;
        if (req[2] > FX2FW_PWR_STATUS) {
            st = FX2FW_ST_BAD_ARG;
        } else if (req[2] != FX2FW_PWR_STATUS) {
            if (f->alt != 0 || f->fpga_state == FX2FW_FPGA_ACTIVE) {
                st = FX2FW_ST_STATE;
            } else if (req[2] == FX2FW_PWR_UP && f->power != FX2FW_PWR_ON) {
                f->stamp_set = 0;
                f->power = FX2FW_PWR_ON;
                f->power_ups++;
                f->port[1] = 0x83; f->port[3] = 0x7F; f->port[0] &= (uint8_t)~0x02; f->port[2] |= 0x0A;
            } else if (req[2] == FX2FW_PWR_DOWN && f->power != FX2FW_PWR_OFF) {
                f->stamp_set = 0;
                f->power = FX2FW_PWR_OFF;
                f->port[1] = 0x00; f->port[3] = 0x00; f->port[0] |= 0x0A; f->port[2] = 0x02;
                f->ifconfig = 0xDF;
                f->fpga_state = FX2FW_FPGA_IDLE;
            }
        }
        rep[3] = (uint8_t)f->power; rep[4] = f->port[0]; rep[5] = f->port[2]; rep[6] = f->port[1]; rep[7] = f->port[3];
        *n = FX2FW_POWER_REPLY_LEN;
        return st;
    }
    return FX2FW_ST_NOT_BUILT;
}

static int fw_out(void *user, const uint8_t *buf, int len, unsigned to)
{
    (void)to;
    fw_t *f = user;
    f->outs++;
    if (f->mode == M_VENDOR) {
        if (buf[0] == 0xf8) {
            uint8_t r[2] = { 0xf8, 0x65 };
            push(f, r, 2);
        }
        return 0;
    }
    if (f->mode != M_OURS)
        return 0;
    if (len)
        f->ops[buf[0]]++;
    if (f->swallow_next) {
        f->swallow_next = 0;
        return 0;
    }
    if (f->stale_next) {
        f->stale_next = 0;
        uint8_t r[3] = { buf[0], (uint8_t)(buf[1] ^ 0x5a), 0 };
        push(f, r, 3);
    }
    uint8_t rep[64] = { 0 };
    int n = 3;
    rep[0] = len ? buf[0] : 0;
    rep[1] = len > 1 ? buf[1] : 0;
    if (len < 2) {
        rep[2] = FX2FW_ST_BAD_LEN;
    } else {
        int keep_n = 3;
        rep[2] = dispatch(f, buf, len, rep, &keep_n);
        if (rep[2] == FX2FW_ST_OK || buf[0] == FX2FW_OP_I2C_WRITE || (buf[0] == FX2FW_OP_POWER && keep_n == 8))
            n = keep_n;
        if (rep[2] == FX2FW_ST_REFUSED || rep[2] == FX2FW_ST_BAD_ARG || rep[2] == FX2FW_ST_BAD_LEN ||
            rep[2] == FX2FW_ST_UNKNOWN_OP)
            f->violations++;
    }
    push(f, rep, n);
    return 0;
}

static int fw_in(void *user, uint8_t *buf, int cap, int *got, unsigned to)
{
    (void)to;
    fw_t *f = user;
    if (f->audio_on && f->audio_sent++ % (unsigned)(f->audio_fill + 1) != (unsigned)f->audio_fill) {
        memset(buf, 0, (size_t)cap);
        buf[0] = FX2FW_AUDIO_MARK;
        *got = 64;
        return 0;
    }
    if (f->qh == f->qt)
        return 1;
    int n = f->qlen[f->qh % 32];
    memcpy(buf, f->q[f->qh % 32], (size_t)(n < cap ? n : cap));
    *got = n;
    f->qh++;
    return 0;
}

static int fw_ep2(void *user, const uint8_t *buf, int len, unsigned to)
{
    (void)buf; (void)to;
    fw_t *f = user;
    f->ep2_bytes += len;
    if (f->fpga_state == FX2FW_FPGA_ACTIVE) {
        uint32_t k = (uint32_t)len > f->remaining ? f->remaining : (uint32_t)len;
        f->remaining -= k;
        f->shifted += k;
    }
    return 0;
}

static void fw_new(fw_t *f, int mode, int variant)
{
    memset(f, 0, sizeof(*f));
    f->mode = mode;
    f->variant = variant;
    f->config = 1;
    f->ifconfig = 0xA3;
    f->begin_flags = -1;
    f->power = BOARD == 0 ? FX2FW_PWR_ON : FX2FW_PWR_NA;   /* the vendor after its `0c 01` */
#if BOARD == 0
    f->port[2] = 0x0A; f->port[3] = 0x4F;   /* OEA / OED as the vendor left them (guess) */
#else
    f->port[2] = 0x88; f->port[3] = 0xFF;
#endif
}

static void client(marvin_hw_fx2fw_t *c, fw_t *f)
{
    marvin_hw_fx2fw_io_t io = { fw_out, fw_in, fw_ep2, f };
    marvin_hw_fx2fw_init(c, &io);
}

/* ------------------------------------------------------------------ tests: guard, mirror */

static void test_guard(void)
{
    /* opcode literals in the guard = fx2fw_proto.h */
    const uint8_t ours[] = { FX2FW_OP_PROBE, FX2FW_OP_ECHO, FX2FW_OP_INFO, FX2FW_OP_PORT_READ, FX2FW_OP_PORT_WRITE,
                             FX2FW_OP_LINE, FX2FW_OP_IFCLK, FX2FW_OP_FIFO_RESET, FX2FW_OP_I2C_SPEED,
                             FX2FW_OP_FPGA_BEGIN, FX2FW_OP_FPGA_DATA, FX2FW_OP_FPGA_END, FX2FW_OP_FPGA_STATUS,
                             FX2FW_OP_FPGA_ABORT, FX2FW_OP_POWER, FX2FW_OP_FPGA_STAMP };
    for (unsigned i = 0; i < sizeof(ours); i++) {
        uint8_t r[4] = { ours[i], 0x11, 0, 0 };
        CHECK(!marvin_hw_fx2fw_request_forbidden(r, 4));
    }
    /* AUDIO: its three forms and nothing else */
    for (int a = 0; a < 256; a++) {
        uint8_t r[4] = { FX2FW_OP_AUDIO, 0x11, (uint8_t)a, 0 };
        CHECK(marvin_hw_fx2fw_request_forbidden(r, 3) == (a > FX2FW_AUDIO_STATUS));
        CHECK(marvin_hw_fx2fw_request_forbidden(r, 2) && marvin_hw_fx2fw_request_forbidden(r, 4));
    }
    for (int a = 0; a < 256; a++) {
        uint8_t w[4] = { FX2FW_OP_I2C_WRITE, 0x11, (uint8_t)a, 0 }, rd[4] = { FX2FW_OP_I2C_READ, 0x11, (uint8_t)a, 1 };
        int allowed = (a & 0xfe) == 0x4a || (a & 0xfe) == 0x54 || (a & 0xfe) == 0xf0;
        CHECK(marvin_hw_fx2fw_request_forbidden(w, 4) == !allowed);
        CHECK(marvin_hw_fx2fw_request_forbidden(rd, 4) == !allowed);
        /* and the firmware agrees, address by address */
        CHECK(pol_i2c_allowed((uint8_t)a) == allowed);
    }
    /* vendor ops, unknown ops, lengths */
    const uint8_t bad_ops[] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0c, 0x80, 0x81, 0xe0, 0x46,
                                0x53, 0x66, 0x6f, FX2FW_AUDIO_MARK, 0x72, 0x00, 0xff };   /* 0x65 = FPGA_STAMP since 1.4 */
    for (unsigned i = 0; i < sizeof(bad_ops); i++) {
        uint8_t r[5] = { bad_ops[i], 0x11, 0x4a, 1, 0 };
        CHECK(marvin_hw_fx2fw_request_forbidden(r, 5));
    }
    uint8_t p[65] = { FX2FW_OP_ECHO, 1 };
    CHECK(marvin_hw_fx2fw_request_forbidden(p, 1));
    CHECK(marvin_hw_fx2fw_request_forbidden(p, 65));
    CHECK(marvin_hw_fx2fw_request_forbidden(NULL, 2));
    /* the vendor guard is unchanged */
    const uint8_t v81[2] = { 0x81, 0 }, vw10[5] = { 0x01, 0x10, 2, 0, 0 }, vwa2[5] = { 0x01, 0xa2, 2, 0, 0 },
                  vra2[5] = { 0x02, 0xa2, 1, 3, 0 }, vra2two[5] = { 0x02, 0xa2, 1, 2, 0 }, vra2ok[5] = { 0x02, 0xa2, 1, 1, 0 }, v4a[5] = { 0x01, 0x4a, 2, 0, 0 };
    /* the Deluxe's C0 ID EEPROM (0xA0, 1-byte addressing): one sub-address byte only */
    const uint8_t vra0ok[5] = { 0x02, 0xa0, 8, 1, 0x74 }, vra0bad[6] = { 0x02, 0xa0, 8, 2, 0, 0x74 },
                  vra1bad[6] = { 0x02, 0xa1, 8, 2, 0, 0x74 };
    CHECK(!marvin_hw_cfg_request_forbidden(vra0ok, 5));
    CHECK(marvin_hw_cfg_request_forbidden(vra0bad, 6));
    CHECK(marvin_hw_cfg_request_forbidden(vra1bad, 6));
    /* our firmware: the one read-only exception, Deluxe board only, exactly `51 tag a0 nr sub` */
    const uint8_t ee_ok[5] = { FX2FW_OP_I2C_READ, 0x11, 0xa0, 12, 0x74 };
    const uint8_t ee_a1[5] = { FX2FW_OP_I2C_READ, 0x11, 0xa1, 12, 0x74 };
    const uint8_t ee_nw0[4] = { FX2FW_OP_I2C_READ, 0x11, 0xa0, 12 };
    const uint8_t ee_nw2[6] = { FX2FW_OP_I2C_READ, 0x11, 0xa0, 12, 0x00, 0x74 };
    const uint8_t ee_big[5] = { FX2FW_OP_I2C_READ, 0x11, 0xa0, 17, 0x74 };
    const uint8_t ee_wr[5] = { FX2FW_OP_I2C_WRITE, 0x11, 0xa0, 0x74, 0x55 };
    const uint8_t ee_a2[5] = { FX2FW_OP_I2C_READ, 0x11, 0xa2, 12, 0x74 };
    CHECK(marvin_hw_fx2fw_ee_read_ok(1, ee_ok, 5));
    CHECK(!marvin_hw_fx2fw_ee_read_ok(0, ee_ok, 5));
    CHECK(!marvin_hw_fx2fw_ee_read_ok(-1, ee_ok, 5));
    CHECK(!marvin_hw_fx2fw_ee_read_ok(1, ee_a1, 5));
    CHECK(!marvin_hw_fx2fw_ee_read_ok(1, ee_nw0, 4));
    CHECK(!marvin_hw_fx2fw_ee_read_ok(1, ee_nw2, 6));
    CHECK(!marvin_hw_fx2fw_ee_read_ok(1, ee_big, 5));
    CHECK(!marvin_hw_fx2fw_ee_read_ok(1, ee_wr, 5));
    CHECK(!marvin_hw_fx2fw_ee_read_ok(1, ee_a2, 5));
    CHECK(marvin_hw_fx2fw_request_forbidden(ee_ok, 5));  /* the general guard still refuses it */
#if BOARD == 1
    /* every request the host exception lets through, the firmware's policy allows too */
    CHECK(pol_i2c_ee_read_ok(ee_ok[2], 1));
#endif
    CHECK(marvin_hw_cfg_request_forbidden(v81, 2));
    CHECK(marvin_hw_cfg_request_forbidden(vw10, 5));
    CHECK(marvin_hw_cfg_request_forbidden(vwa2, 5));
    CHECK(marvin_hw_cfg_request_forbidden(vra2, 5));
    CHECK(marvin_hw_cfg_request_forbidden(vra2two, 5)); /* 2 address bytes into the EEPROM block: refused (review 2026-12-18) */
    CHECK(!marvin_hw_cfg_request_forbidden(vra2ok, 5));
    CHECK(!marvin_hw_cfg_request_forbidden(v4a, 5));
}

static void test_mirror(void)
{
    for (uint8_t p = 0; p < 8; p++)
        CHECK(marvin_hw_fx2fw_port_writable(BOARD, p) == pol_port_writable(p));
    for (uint8_t p = 0; p < 7; p++)
        CHECK((marvin_hw_fx2fw_port_writable(MARVIN_HW_FX2FW_BOARD_UNKNOWN, p) & ~pol_port_writable(p)) == 0);
    for (uint8_t l = 0; l < FX2FW_LINE_COUNT + 1; l++) {
        uint8_t hp = 0, hb = 0, fp = 0, fb = 0;
        int h = marvin_hw_fx2fw_line_map(BOARD, l, &hp, &hb);
        uint8_t st = pol_line(l, &fp, &fb);
        CHECK((h == 0) == (st == FX2FW_ST_OK));
        if (h == 0 && st == FX2FW_ST_OK)
            CHECK(hp == fp && hb == fb);
    }
}

/* ------------------------------------------------------------------ tests: client */

static void test_vendor_probe(void)
{
    fw_t f;
    marvin_hw_fx2fw_t c;
    marvin_hw_fx2fw_probe_t p;
    fw_new(&f, M_VENDOR, 0);
    client(&c, &f);
    CHECK(marvin_hw_fx2fw_probe(&c, 10, &p) == MARVIN_HW_FX2FW_ERR_VENDOR);
    CHECK(!p.ours && p.vendor_version == 0x65);
    /* other ops get nothing from the vendor firmware */
    CHECK(marvin_hw_fx2fw_echo(&c, (const uint8_t *)"x", 1, NULL) == MARVIN_HW_FX2FW_ERR_TIMEOUT);
    fw_new(&f, M_SILENT, 0);
    client(&c, &f);
    CHECK(marvin_hw_fx2fw_probe(&c, 10, &p) == MARVIN_HW_FX2FW_ERR_TIMEOUT);
}

/* marvin_hw_fx2fw_guid: marvin_hw_read_guid's firmware check. With our firmware the GUID comes from
 * the INFO block and the vendor op (80 03 08, which our firmware refuses after an ~8 s wait) is
 * never needed; with the vendor firmware nothing but one probe is sent and the answer is cached. */
static void test_guid(void)
{
    fw_t f;
    marvin_hw_fx2fw_t c;
    uint8_t g[8] = { 0 };
    int kind = 0;
    const uint8_t want[8] = { 0x08, 0x00, 0x28, 0x00, 0x01, 0x02, 0x03, 0x04 };

    fw_new(&f, M_OURS, 0);
    memcpy(f.info, "MCIB", 4);
    memcpy(f.info + FX2FW_INFO_OFF_GUID, want, 8);
    client(&c, &f);
    CHECK(marvin_hw_fx2fw_guid(&c, &kind, g) == 1);
    CHECK(kind == 2 && !memcmp(g, want, 8));
    CHECK(f.outs == 2);                       /* PROBE + INFO, nothing else */
    memset(g, 0, 8);
    CHECK(marvin_hw_fx2fw_guid(&c, &kind, g) == 1 && !memcmp(g, want, 8));
    CHECK(f.outs == 3);                       /* cached kind: INFO only, no second probe */
    CHECK(c.timeout_ms != 200);               /* the short timeout was only for the probe */

    memset(f.info + FX2FW_INFO_OFF_GUID, 0, 8);   /* takeover found no GUID */
    CHECK(marvin_hw_fx2fw_guid(&c, &kind, g) < 0);

    fw_new(&f, M_VENDOR, 0);
    client(&c, &f);
    kind = 0;
    CHECK(marvin_hw_fx2fw_guid(&c, &kind, g) == 0 && kind == 1);
    CHECK(f.outs == 1);                       /* one probe; the caller's vendor op follows */
    CHECK(marvin_hw_fx2fw_guid(&c, &kind, g) == 0 && f.outs == 1);  /* cached: nothing sent */

    fw_new(&f, M_SILENT, 0);
    client(&c, &f);
    kind = 0;
    CHECK(marvin_hw_fx2fw_guid(&c, &kind, g) == 0 && kind == 0);    /* unknown: not cached */
}

/* Identifying a unit for a device list / a lookup by serial must not disturb it (hardware, Linux,
 * 2026-12-19: a 700 playing bars from the aplay image stopped when MarvinCaptureCLI --list-devices
 * ran, because the listing's open sent SET_CONFIGURATION and our firmware raises PA3 on it, the
 * image's interlock). The open's configuration steps (marvin_hw_claim_steps) against a fake USB
 * device whose SET_CONFIGURATION does what usb.c does (alt 0, PA3 high), then the GUID read
 * (marvin_hw_fx2fw_guid, as marvin_hw_read_guid): passive = no SET_CONFIGURATION to the configured
 * unit, no SET_INTERFACE, nothing on EP1 but PROBE + INFO, PA3 stays low; the normal open still
 * sends SET_CONFIGURATION (PA3 high) and the bring-up's open raises PA3 again over EP1. */
typedef struct {
    fw_t *f;
    int get_rc;             /* the get_configuration op's return (0 ok) */
    int set_configs, claims;   /* (the open has no SET_INTERFACE step at all) */
} usbfake_t;

static int uf_get(void *user, int *config)
{
    usbfake_t *u = user;
    if (u->get_rc)
        return u->get_rc;
    *config = u->f->config;
    return 0;
}

static int uf_set(void *user, int config)
{
    usbfake_t *u = user;
    u->set_configs++;
    u->f->config = (uint8_t)config;   /* fx2fw/src/usb.c SET_CONFIGURATION: apply_alt(0), pa3_hold() */
    u->f->alt = 0;
    u->f->port[LINE_FPGA_BLK_PORT] |= LINE_FPGA_BLK_BIT;
    return 0;
}

static int uf_claim(void *user, int ifc)
{
    (void)ifc;
    ((usbfake_t *)user)->claims++;   /* a claim sends nothing to the unit */
    return 0;
}

static void running_unit(fw_t *f, usbfake_t *u, const uint8_t guid[8])
{
    fw_new(f, M_OURS, 1);
    memcpy(f->info, "MCIB", 4);
    memcpy(f->info + FX2FW_INFO_OFF_GUID, guid, 8);
    f->config = 1;                                        /* configured by the process that set it up */
    f->port[LINE_FPGA_BLK_PORT] &= (uint8_t)~LINE_FPGA_BLK_BIT;   /* PA3 low: the image runs (aplay bars) */
    f->port[PORT_OEA] |= LINE_FPGA_BLK_BIT;
    memset(u, 0, sizeof(*u));
    u->f = f;
}

static void test_identify_passive(void)
{
    static const marvin_hw_claim_ops_t ops = { uf_get, uf_set, uf_claim };
    const uint8_t want[8] = { 0x00, 0x30, 0x8d, 0x12, 0x01, 0x02, 0x03, 0x04 };
    fw_t f;
    usbfake_t u;
    marvin_hw_fx2fw_t c;
    uint8_t g[8];
    int kind = 0;

    /* the listing: passive open + GUID read of a configured unit whose image runs */
    running_unit(&f, &u, want);
    CHECK(marvin_hw_claim_steps(&ops, &u, 1) == MARVIN_HW_OK);
    CHECK(u.set_configs == 0 && u.claims == 1);
    client(&c, &f);
    CHECK(marvin_hw_fx2fw_guid(&c, &kind, g) == 1 && !memcmp(g, want, 8));
    CHECK(f.ops[FX2FW_OP_PROBE] == 1 && f.ops[FX2FW_OP_INFO] == 1 && f.outs == 2);   /* nothing else */
    CHECK(f.ops[FX2FW_OP_LINE] == 0 && f.ops[FX2FW_OP_PORT_WRITE] == 0 && f.ops[FX2FW_OP_POWER] == 0 &&
          f.ops[FX2FW_OP_IFCLK] == 0 && f.ops[FX2FW_OP_FIFO_RESET] == 0);
    CHECK(!(f.port[LINE_FPGA_BLK_PORT] & LINE_FPGA_BLK_BIT));   /* PA3 still low: the image plays on */
    CHECK(f.violations == 0);

    /* a second listing in the same state: the same, still nothing moves */
    kind = 0;
    CHECK(marvin_hw_claim_steps(&ops, &u, 1) == MARVIN_HW_OK && u.set_configs == 0);
    client(&c, &f);
    CHECK(marvin_hw_fx2fw_guid(&c, &kind, g) == 1);
    CHECK(!(f.port[LINE_FPGA_BLK_PORT] & LINE_FPGA_BLK_BIT));

    /* configuration unreadable: nothing sent either (the claim decides) */
    running_unit(&f, &u, want);
    u.get_rc = -1;
    CHECK(marvin_hw_claim_steps(&ops, &u, 1) == MARVIN_HW_OK && u.set_configs == 0);
    CHECK(!(f.port[LINE_FPGA_BLK_PORT] & LINE_FPGA_BLK_BIT));

    /* unconfigured (a bus reset since, which raised PA3 already): configured */
    running_unit(&f, &u, want);
    f.config = 0;
    CHECK(marvin_hw_claim_steps(&ops, &u, 1) == MARVIN_HW_OK && u.set_configs == 1 && f.config == 1);

    /* the normal open (a session's bring-up) is unchanged: SET_CONFIGURATION every time, and
     * marvin_hw_fx2fw_open raises PA3 over EP1 as well (macOS swallows an unchanged one) */
    running_unit(&f, &u, want);
    CHECK(marvin_hw_claim_steps(&ops, &u, 0) == MARVIN_HW_OK && u.set_configs == 1 && u.claims == 1);
    CHECK(f.port[LINE_FPGA_BLK_PORT] & LINE_FPGA_BLK_BIT);
    running_unit(&f, &u, want);   /* as on macOS: the SET_CONFIGURATION did not reach the unit */
    client(&c, &f);
    marvin_hw_fx2fw_probe_t pr;
    CHECK(marvin_hw_fx2fw_open(&c, 20, &pr) == MARVIN_HW_FX2FW_OK);
    CHECK(f.ops[FX2FW_OP_LINE] == 1 && (f.port[LINE_FPGA_BLK_PORT] & LINE_FPGA_BLK_BIT));
}

/* The Deluxe GUID from its ID EEPROM: the parser on the bytes dumped from the real unit
 * (build/hw-tests-2026-12-18-r10/deluxe-c0-eeprom.txt, 0x70-0x7F; label 203560741542523646),
 * and the read through our firmware (Deluxe build only; refused on the 500/700 before sending). */
static void test_deluxe_ee_guid(void)
{
    static const uint8_t dump70[16] = { 0x0c, 0x22, 0x17, 0x25, 0x02, 0x88, 0xdb, 0xfe,
                                        0x00, 0x30, 0x8d, 0x12, 0x02, 0x88, 0xdb, 0xfe };
    uint32_t hi = 0, lo = 0;
    CHECK(marvin_hw_deluxe_guid_parse(dump70 + 4, &hi, &lo) == 0);
    CHECK(hi == 0xfedb8802u && lo == 0x128d3000u);     /* stored order, as the 500's fb82ad03:128d3000 */
    /* 0x70-0x73: the label's first 9 digits, 0x74-0x77 its last 8 */
    CHECK(((uint32_t)dump70[0] << 24 | dump70[1] << 16 | dump70[2] << 8 | dump70[3]) == 203560741u);
    CHECK(((uint32_t)dump70[4] << 24 | dump70[5] << 16 | dump70[6] << 8 | dump70[7]) == 42523646u);
    uint8_t bad[12];
    memcpy(bad, dump70 + 4, 12);
    bad[11] ^= 1;                                       /* the two low-word copies differ */
    CHECK(marvin_hw_deluxe_guid_parse(bad, &hi, &lo) < 0);
    memset(bad, 0xff, 12);                              /* blank part */
    CHECK(marvin_hw_deluxe_guid_parse(bad, &hi, &lo) < 0);
    memset(bad, 0, 12);
    CHECK(marvin_hw_deluxe_guid_parse(bad, &hi, &lo) < 0);
    CHECK(marvin_hw_deluxe_guid_parse(NULL, &hi, &lo) < 0);

    fw_t f;
    marvin_hw_fx2fw_t c;
    marvin_hw_fx2fw_probe_t p;
    fw_new(&f, M_OURS, 1);
    memcpy(f.ee + 0x70, dump70, 16);
    client(&c, &f);
    const uint8_t sub = MARVIN_HW_DELUXE_EE_GUID;
    uint8_t ee[MARVIN_HW_DELUXE_EE_LEN] = { 0 };
    /* before a PROBE the board is unknown: the host refuses, nothing is sent */
    CHECK(marvin_hw_fx2fw_i2c_read(&c, MARVIN_HW_DELUXE_EE_ADDR8, &sub, 1, ee, MARVIN_HW_DELUXE_EE_LEN) ==
          MARVIN_HW_FX2FW_ERR_REFUSED);
    CHECK(f.outs == 0);
    CHECK(marvin_hw_fx2fw_probe(&c, 10, &p) == MARVIN_HW_FX2FW_OK && c.board == BOARD);
    int outs = f.outs;
    marvin_hw_fx2fw_err_t e = marvin_hw_fx2fw_i2c_read(&c, MARVIN_HW_DELUXE_EE_ADDR8, &sub, 1, ee, MARVIN_HW_DELUXE_EE_LEN);
#if BOARD == 1
    CHECK(e == MARVIN_HW_FX2FW_OK && f.ee_reads == 1);
    CHECK(!memcmp(ee, dump70 + 4, 12));
    CHECK(marvin_hw_deluxe_guid_parse(ee, &hi, &lo) == 0 && hi == 0xfedb8802u && lo == 0x128d3000u);
#else
    CHECK(e == MARVIN_HW_FX2FW_ERR_REFUSED && f.outs == outs);  /* 500/700: their boot EEPROM's block */
#endif
    /* never: two sub-address bytes, the read address 0xA1, a write */
    const uint8_t sub2[2] = { 0x00, 0x74 }, data[2] = { 0x74, 0x55 };
    outs = f.outs;
    CHECK(marvin_hw_fx2fw_i2c_read(&c, MARVIN_HW_DELUXE_EE_ADDR8, sub2, 2, ee, 8) == MARVIN_HW_FX2FW_ERR_REFUSED);
    CHECK(marvin_hw_fx2fw_i2c_read(&c, 0xa1, &sub, 1, ee, 8) == MARVIN_HW_FX2FW_ERR_REFUSED);
    CHECK(marvin_hw_fx2fw_i2c_write(&c, MARVIN_HW_DELUXE_EE_ADDR8, data, 2, NULL) == MARVIN_HW_FX2FW_ERR_REFUSED);
    CHECK(f.outs == outs && f.violations == 0);

    /* ee-dump on the Deluxe: the whole 128 bytes in 8 one-address-byte reads of 16 (marvin_hw_bootee.h) */
    for (int i = 0; i < 0x70; i++)
        f.ee[i] = (uint8_t)(0x30 + i);
    f.ee[0] = 0xc2; f.ee[1] = 0x04; f.ee[2] = 0x23; f.ee[3] = 0x06; f.ee[4] = 0x02;
    uint8_t whole[MARVIN_HW_DELUXE_EE_SIZE];
    char why[200] = "";
    int reads = f.ee_reads;
    uint8_t ctl = 0xee;
    outs = f.outs;
    int rc = marvin_hw_deluxe_ee_read_fw(&c, whole, &ctl, why, sizeof(why));
#if BOARD == 1
    CHECK(rc == 0 && f.ee_reads == reads + 8 && !memcmp(whole, f.ee, 128) && f.violations == 0);
    CHECK(marvin_hw_deluxe_ee_check(whole, sizeof(whole), 1, 0xfedb8802u, 0x128d3000u, why, sizeof(why)) == 0);
#else
    CHECK(rc != 0 && f.ee_reads == reads && f.violations == 0);   /* the 500/700 build: refused before any read */
    (void)ctl;
#endif
}

static void test_client_full(void)
{
    fw_t f;
    marvin_hw_fx2fw_t c;
    marvin_hw_fx2fw_probe_t p;
    fw_new(&f, M_OURS, 1);
    client(&c, &f);
    /* a stale vendor reply in EP1 IN in front of ours (after a takeover) */
    uint8_t stale[2] = { 0xf8, 0x65 };
    push(&f, stale, 2);
    CHECK(c.board == MARVIN_HW_FX2FW_BOARD_UNKNOWN);
    CHECK(marvin_hw_fx2fw_probe(&c, 10, &p) == MARVIN_HW_FX2FW_OK);
    CHECK(p.ours && p.board == BOARD && p.variant == 1 && p.proto_major == 1 && p.config == 1);
    CHECK(p.vbus == (BOARD == 1 ? 1 : -1));   /* Deluxe PC6 VBUS sense; none on the 500/700 */
    CHECK(c.board == BOARD && c.variant == 1);
    /* fw 0.6 advertises ZEROLENIN: the DV queue keeps the table's 4 KiB reads (marvin_dvlink's rule) */
    CHECK(marvin_hw_fx2fw_has_zerolenin(&c));
    {
        unsigned tb = 4096, tn = 10;
        CHECK(marvin_hw_mode_usbq_fw(MARVIN_HW_MODE_DV, marvin_hw_fx2fw_has_zerolenin(&c), &tb, &tn) == 0 &&
              tb == 4096 && tn == 10);
    }

    /* fresh, non-zero tags; a stale reply with another tag is read past */
    uint8_t t0 = c.tag;
    uint8_t e[5] = { 1, 2, 3, 4, 5 }, eo[5];
    f.stale_next = 1;
    unsigned st0 = c.stale_seen;
    CHECK(marvin_hw_fx2fw_echo(&c, e, 5, eo) == MARVIN_HW_FX2FW_OK && !memcmp(e, eo, 5));
    CHECK(c.tag != t0 && c.tag != 0 && c.stale_seen == st0 + 1);
    CHECK(marvin_hw_fx2fw_echo(&c, e, 0, NULL) == MARVIN_HW_FX2FW_OK);
    CHECK(marvin_hw_fx2fw_echo(&c, e, 62, NULL) == MARVIN_HW_FX2FW_ERR_ARG);
    c.tag = 0xff;
    CHECK(marvin_hw_fx2fw_echo(&c, e, 1, NULL) == MARVIN_HW_FX2FW_OK && c.tag == 1);

    /* a lost reply: timeout, and the next exchange still works */
    f.swallow_next = 1;
    CHECK(marvin_hw_fx2fw_fifo_reset(&c) == MARVIN_HW_FX2FW_ERR_TIMEOUT);
    CHECK(marvin_hw_fx2fw_fifo_reset(&c) == MARVIN_HW_FX2FW_OK);

    uint8_t info[32];
    memcpy(f.info, "MCIB\x01\x01\x01\x00", 8);
    CHECK(marvin_hw_fx2fw_info(&c, info) == MARVIN_HW_FX2FW_OK && !memcmp(info, "MCIB", 4));

    /* ports: allowed, refused on the host (nothing sent), bad args */
    uint8_t ports[7];
    CHECK(marvin_hw_fx2fw_port_read(&c, ports) == MARVIN_HW_FX2FW_OK);
    int outs = f.outs;
    uint8_t ok1[3] = { 1, 0x04, 0x04 };            /* IOD PD2 */
    CHECK(marvin_hw_fx2fw_port_write(&c, ok1, 1, ports) == MARVIN_HW_FX2FW_OK && (ports[1] & 0x04));
    uint8_t nconfig[3] = { 1, 0x40, 0x00 };        /* PD6 = nCONFIG (marvin56) / a mode line (Deluxe) */
    marvin_hw_fx2fw_err_t ne = marvin_hw_fx2fw_port_write(&c, nconfig, 1, ports);
    CHECK(BOARD == 0 ? ne == MARVIN_HW_FX2FW_ERR_REFUSED : ne == MARVIN_HW_FX2FW_OK);
    uint8_t oe_in[3] = { 2, 0x01, 0x01 };          /* OEA bit 0: CONF_DONE input */
    outs = f.outs;
    CHECK(marvin_hw_fx2fw_port_write(&c, oe_in, 1, ports) == MARVIN_HW_FX2FW_ERR_REFUSED && f.outs == outs);
    uint8_t badport[3] = { 7, 0x01, 0x01 };
    CHECK(marvin_hw_fx2fw_port_write(&c, badport, 1, ports) == MARVIN_HW_FX2FW_ERR_ARG && f.outs == outs);
    CHECK(marvin_hw_fx2fw_port_write(&c, ok1, 0, ports) == MARVIN_HW_FX2FW_ERR_ARG);
    CHECK(marvin_hw_fx2fw_port_write(&c, ok1, 21, ports) == MARVIN_HW_FX2FW_ERR_ARG);

    /* lines */
    CHECK(marvin_hw_fx2fw_line(&c, FX2FW_LINE_PRST, FX2FW_LEVEL_HIGH, ports) == MARVIN_HW_FX2FW_OK);
    CHECK((ports[1] & 0x04) && (ports[3] & 0x04));
    CHECK(marvin_hw_fx2fw_line(&c, FX2FW_LINE_CODEC_RST, 3, ports) == MARVIN_HW_FX2FW_ERR_ARG);
    CHECK(marvin_hw_fx2fw_line(&c, FX2FW_LINE_COUNT, 0, ports) == MARVIN_HW_FX2FW_ERR_ARG);
    outs = f.outs;
    /* PA1 is the power enable (500/510/700/710; POWER op only) or not an output (Deluxe): no line */
    marvin_hw_fx2fw_err_t le = marvin_hw_fx2fw_line(&c, FX2FW_LINE_AUX, FX2FW_LEVEL_HIGH, ports);
    CHECK(le == MARVIN_HW_FX2FW_ERR_ARG && f.outs == outs);
    uint8_t pa1[3] = { 0, 0x02, 0x02 }, oea1[3] = { 2, 0x02, 0x02 };
    CHECK(marvin_hw_fx2fw_port_write(&c, pa1, 1, ports) == MARVIN_HW_FX2FW_ERR_REFUSED && f.outs == outs);
    CHECK(marvin_hw_fx2fw_port_write(&c, oea1, 1, ports) == MARVIN_HW_FX2FW_ERR_REFUSED && f.outs == outs);
    le = marvin_hw_fx2fw_line(&c, FX2FW_LINE_SAA_CE, FX2FW_LEVEL_FLOAT, ports);
    CHECK(BOARD == 0 ? le == MARVIN_HW_FX2FW_OK : le == MARVIN_HW_FX2FW_ERR_REFUSED);

    /* IFCLK and the PRST# interlock: PRST# is released here (from the line test) */
    uint8_t ifc = 0;
    outs = f.outs;
    CHECK(marvin_hw_fx2fw_ifclk(&c, FX2FW_IFCLK_48MHZ, &ifc) == MARVIN_HW_FX2FW_ERR_REFUSED && f.outs == outs);
    CHECK(marvin_hw_fx2fw_line(&c, FX2FW_LINE_PRST, FX2FW_LEVEL_LOW, ports) == MARVIN_HW_FX2FW_OK);
    CHECK(marvin_hw_fx2fw_prst_held(&c));
    CHECK(marvin_hw_fx2fw_ifclk(&c, FX2FW_IFCLK_48MHZ, &ifc) == MARVIN_HW_FX2FW_OK && ifc == 0xE3);
    outs = f.outs;
    CHECK(marvin_hw_fx2fw_line(&c, FX2FW_LINE_PRST, FX2FW_LEVEL_HIGH, ports) == MARVIN_HW_FX2FW_ERR_REFUSED);
    CHECK(marvin_hw_fx2fw_line(&c, FX2FW_LINE_PRST, FX2FW_LEVEL_FLOAT, ports) == MARVIN_HW_FX2FW_ERR_REFUSED);
    uint8_t rel1[3] = { 1, 0x04, 0x04 }, rel2[3] = { 3, 0x04, 0x00 };
    CHECK(marvin_hw_fx2fw_port_write(&c, rel1, 1, ports) == MARVIN_HW_FX2FW_ERR_REFUSED);
    CHECK(marvin_hw_fx2fw_port_write(&c, rel2, 1, ports) == MARVIN_HW_FX2FW_ERR_REFUSED);
    CHECK(f.outs == outs);
    CHECK(marvin_hw_fx2fw_ifclk(&c, 0, &ifc) == MARVIN_HW_FX2FW_OK && ifc == 0xA3);
    CHECK(marvin_hw_fx2fw_line(&c, FX2FW_LINE_PRST, FX2FW_LEVEL_HIGH, ports) == MARVIN_HW_FX2FW_OK);
    CHECK(marvin_hw_fx2fw_ifclk(&c, 0x04, &ifc) == MARVIN_HW_FX2FW_ERR_ARG);
    /* unknown ports: the client reads them before a 48 MHz request */
    {
        fw_t f2;
        marvin_hw_fx2fw_t c2;
        fw_new(&f2, M_OURS, 1);
        f2.port[3] |= 0x04;   /* PD2 driven low */
        client(&c2, &f2);
        CHECK(marvin_hw_fx2fw_ifclk(&c2, FX2FW_IFCLK_48MHZ, NULL) == MARVIN_HW_FX2FW_OK && c2.ports_known);
        /* IFCONFIG unknown: the client probes before releasing PRST# */
        marvin_hw_fx2fw_t c3;
        client(&c3, &f2);
        CHECK(marvin_hw_fx2fw_line(&c3, FX2FW_LINE_PRST, FX2FW_LEVEL_HIGH, NULL) == MARVIN_HW_FX2FW_ERR_REFUSED &&
              c3.ifc_known);
        CHECK(f2.violations == 0);
    }
    CHECK(marvin_hw_fx2fw_i2c_speed(&c, 1, NULL) == MARVIN_HW_FX2FW_OK && f.i2ctl == 1);
    CHECK(marvin_hw_fx2fw_i2c_speed(&c, 2, NULL) == MARVIN_HW_FX2FW_ERR_ARG);

    /* I2C */
    int acked = -1;
    uint8_t wr[3] = { 0x10, 0xaa, 0xbb }, rd[2];
    CHECK(marvin_hw_fx2fw_i2c_write(&c, 0x4a, wr, 3, &acked) == MARVIN_HW_FX2FW_OK && acked == 3);
    uint8_t sub = 0x10;
    CHECK(marvin_hw_fx2fw_i2c_read(&c, 0x4a, &sub, 1, rd, 2) == MARVIN_HW_FX2FW_OK && rd[0] == 0xaa && rd[1] == 0xbb);
    CHECK(marvin_hw_fx2fw_i2c_write(&c, 0x54, NULL, 0, &acked) == MARVIN_HW_FX2FW_OK && acked == 0);
    outs = f.outs;
    CHECK(marvin_hw_fx2fw_i2c_write(&c, 0xa2, wr, 3, &acked) == MARVIN_HW_FX2FW_ERR_REFUSED);
    CHECK(marvin_hw_fx2fw_i2c_write(&c, 0xa0, NULL, 0, &acked) == MARVIN_HW_FX2FW_ERR_REFUSED);
    CHECK(marvin_hw_fx2fw_i2c_read(&c, 0xa3, &sub, 1, rd, 1) == MARVIN_HW_FX2FW_ERR_REFUSED);
    CHECK(marvin_hw_fx2fw_i2c_write(&c, 0x10, wr, 3, &acked) == MARVIN_HW_FX2FW_ERR_REFUSED);
    CHECK(marvin_hw_fx2fw_i2c_read(&c, 0x4a, &sub, 1, rd, 0) == MARVIN_HW_FX2FW_ERR_ARG);
    CHECK(marvin_hw_fx2fw_i2c_read(&c, 0x4a, &sub, 1, rd, 62) == MARVIN_HW_FX2FW_ERR_ARG);
    CHECK(marvin_hw_fx2fw_i2c_read(&c, 0x4a, wr, 9, rd, 1) == MARVIN_HW_FX2FW_ERR_ARG);
    CHECK(f.outs == outs);
    f.nack_next = 1;
    CHECK(marvin_hw_fx2fw_i2c_write(&c, 0x4a, wr, 3, &acked) == MARVIN_HW_FX2FW_ERR_STATUS &&
          c.last_status == FX2FW_ST_NACK && acked == 0);

    /* FPGA over EP1 and EP2 */
    static uint8_t rbf[1000];
    for (int i = 0; i < 1000; i++)
        rbf[i] = (uint8_t)i;
    marvin_hw_fx2fw_fpga_t fs;
    int ifclk_before = f.ifclk_ops;
    /* image identity (marvin_images.h): bytes not in the manifest are refused before anything is sent,
     * unless loaded as a development image (MarvinFpgaTool --dev-image; these test bytes) */
    outs = f.outs;
    CHECK(marvin_hw_fx2fw_load_image(&c, 2, 0, rbf, 1000, 0, 50, 300, NULL, NULL, &fs) == MARVIN_HW_FX2FW_ERR_IMAGE);
    CHECK(marvin_hw_fx2fw_load_image(&c, 0, 0, rbf, 1000, 0, 50, 300, NULL, NULL, &fs) == MARVIN_HW_FX2FW_ERR_IMAGE);
    CHECK(f.outs == outs);
    /* acap (design 2): PRST# asserted, 48 MHz, PRST# stays held */
    CHECK(marvin_hw_fx2fw_load_image(&c, 2, 1, rbf, 1000, 0, 50, 300, NULL, NULL, &fs) == MARVIN_HW_FX2FW_OK);
    CHECK(fs.state == FX2FW_FPGA_IDLE && fs.remaining == 0 && fs.shifted == 1000 && fs.conf_done == 1);
    CHECK(f.ifclk_ops == ifclk_before + 1 && f.ifconfig == 0xE3);
    CHECK((f.port[3] & 4) && !(f.port[1] & 4));
    /* dv (design 1): 30 MHz, PRST# released after the load */
    CHECK(marvin_hw_fx2fw_load_image(&c, 1, 1, rbf, 1000, 0, 50, 300, NULL, NULL, &fs) == MARVIN_HW_FX2FW_OK);
    CHECK(f.ifconfig == 0xA3 && (f.port[1] & 4));
    /* FPGA_STAMP (1.4): none after a load until the host sets it; set, read back; the next BEGIN clears it.
     * The Deluxe build has no room for it: NOT_BUILT, never valid */
#if BOARD != 0
    {
        int valid = -1;
        CHECK(marvin_hw_fx2fw_fpga_stamp(&c, NULL, &valid, NULL) == MARVIN_HW_FX2FW_ERR_STATUS && valid == 0 &&
              c.last_status == FX2FW_ST_NOT_BUILT);
    }
#else
    {
        uint8_t stw[MARVIN_HW_FX2FW_STAMP_LEN], str[MARVIN_HW_FX2FW_STAMP_LEN];
        int valid = -1;
        for (int i = 0; i < MARVIN_HW_FX2FW_STAMP_LEN; i++)
            stw[i] = (uint8_t)(0x40 + i);
        CHECK(marvin_hw_fx2fw_fpga_stamp(&c, NULL, &valid, str) == MARVIN_HW_FX2FW_OK && valid == 0 && str[0] == 0);
        CHECK(marvin_hw_fx2fw_fpga_stamp(&c, stw, &valid, NULL) == MARVIN_HW_FX2FW_OK && valid == 1);
        CHECK(marvin_hw_fx2fw_fpga_stamp(&c, NULL, &valid, str) == MARVIN_HW_FX2FW_OK && valid == 1 &&
              !memcmp(str, stw, sizeof(stw)));
        CHECK(marvin_hw_fx2fw_load_image(&c, 1, 1, rbf, 1000, 0, 50, 300, NULL, NULL, &fs) == MARVIN_HW_FX2FW_OK);
        CHECK(marvin_hw_fx2fw_fpga_stamp(&c, NULL, &valid, str) == MARVIN_HW_FX2FW_OK && valid == 0);
    }
#endif
    CHECK(marvin_hw_fx2fw_release_prst_for_design(1) && !marvin_hw_fx2fw_release_prst_for_design(2) &&
          !marvin_hw_fx2fw_release_prst_for_design(3) && !marvin_hw_fx2fw_release_prst_for_design(0xE));
    /* a 48 MHz load refused when PRST# cannot be held is not possible via load_image (it asserts);
     * the BEGIN flag itself is checked: */
    CHECK(marvin_hw_fx2fw_line(&c, FX2FW_LINE_PRST, FX2FW_LEVEL_HIGH, NULL) == MARVIN_HW_FX2FW_OK);
    outs = f.outs;
    CHECK(marvin_hw_fx2fw_fpga_begin(&c, 10, FX2FW_FPGA_SET_IFCLK | (FX2FW_IFCLK_48MHZ << FX2FW_FPGA_IFCLK_SHIFT), 50,
                                     NULL, NULL) == MARVIN_HW_FX2FW_ERR_REFUSED && f.outs == outs);
    /* re-review 3: load_image always sends SET_IFCLK (also for a design not in the table) */
    CHECK(marvin_hw_fx2fw_load_image(&c, 9, 1, rbf, 100, 0, 50, 300, NULL, NULL, &fs) == MARVIN_HW_FX2FW_OK);
    CHECK(f.begin_flags >= 0 && (f.begin_flags & FX2FW_FPGA_SET_IFCLK) && f.ifconfig == 0xA3);
    CHECK(marvin_hw_fx2fw_load_image(&c, 1, 1, rbf, 100, 0, 50, 300, NULL, NULL, &fs) == MARVIN_HW_FX2FW_OK);
    CHECK((f.begin_flags & FX2FW_FPGA_SET_IFCLK) && !(f.begin_flags & (FX2FW_IFCLK_VALID << FX2FW_FPGA_IFCLK_SHIFT)));
    /* inherited vendor boot IFCONFIG 0xDF (48 MHz select, IFCLK output off): not "48 MHz" for the
     * PRST# interlock; a BEGIN without SET_IFCLK is refused; load_image switches it while held */
    {
        fw_t f3;
        marvin_hw_fx2fw_t c3;
        fw_new(&f3, M_OURS, 1);
        f3.ifconfig = 0xDF;
        client(&c3, &f3);
        CHECK(marvin_hw_fx2fw_line(&c3, FX2FW_LINE_PRST, FX2FW_LEVEL_HIGH, NULL) == MARVIN_HW_FX2FW_OK);
        CHECK(marvin_hw_fx2fw_fpga_begin(&c3, 10, 0, 50, NULL, NULL) == MARVIN_HW_FX2FW_ERR_STATUS &&
              c3.last_status == FX2FW_ST_STATE);
        int outs3 = f3.outs;
        /* a 30 MHz switch with PRST# released: refused by the client before anything is sent */
        CHECK(marvin_hw_fx2fw_ifclk(&c3, 0, NULL) == MARVIN_HW_FX2FW_ERR_REFUSED && f3.outs == outs3);
        CHECK(marvin_hw_fx2fw_load_image(&c3, 1, 1, rbf, 100, 0, 50, 300, NULL, NULL, &fs) == MARVIN_HW_FX2FW_OK);
        CHECK(f3.ifconfig == 0xA3 && (f3.begin_flags & FX2FW_FPGA_SET_IFCLK) && (f3.port[1] & 4));
        CHECK(f3.violations == 0);
    }
    ifclk_before = f.ifclk_ops;
    CHECK(marvin_hw_fx2fw_fpga_load(&c, rbf, 1000, 1, -1, 50, 300, NULL, NULL, &fs) == MARVIN_HW_FX2FW_OK);
    CHECK(f.ep2_bytes == 1000 && fs.shifted == 1000 && f.ifclk_ops == ifclk_before);
    CHECK(marvin_hw_fx2fw_fpga_data(&c, rbf, 10, NULL) == MARVIN_HW_FX2FW_ERR_STATUS &&
          c.last_status == FX2FW_ST_STATE);
    CHECK(marvin_hw_fx2fw_fpga_begin(&c, 0, 0, 50, NULL, NULL) == MARVIN_HW_FX2FW_ERR_ARG);
    CHECK(marvin_hw_fx2fw_fpga_begin(&c, 10, 0x80, 50, NULL, NULL) == MARVIN_HW_FX2FW_ERR_ARG);
    CHECK(marvin_hw_fx2fw_fpga_data(&c, rbf, 63, NULL) == MARVIN_HW_FX2FW_ERR_ARG);
    CHECK(marvin_hw_fx2fw_fpga_abort(&c) == MARVIN_HW_FX2FW_OK);

    CHECK(marvin_hw_fx2fw_ifclk_for_design(1) == 0 && marvin_hw_fx2fw_ifclk_for_design(0xE) == 0);
    CHECK(marvin_hw_fx2fw_ifclk_for_design(2) == FX2FW_IFCLK_48MHZ && marvin_hw_fx2fw_ifclk_for_design(3) == FX2FW_IFCLK_48MHZ);
    CHECK(marvin_hw_fx2fw_ifclk_for_design(9) == 0);
    CHECK(marvin_hw_fx2fw_ifclk_for_design(4) == FX2FW_IFCLK_48MHZ && !marvin_hw_fx2fw_release_prst_for_design(4));

    CHECK(f.violations == 0);
}

static void test_client_minimal(void)
{
    fw_t f;
    marvin_hw_fx2fw_t c;
    marvin_hw_fx2fw_probe_t p;
    fw_new(&f, M_OURS, 0);
    client(&c, &f);
    CHECK(marvin_hw_fx2fw_probe(&c, 10, &p) == MARVIN_HW_FX2FW_OK && p.variant == 0 && p.features == 0);
    {   /* no ZEROLENIN bit (minimal, or a firmware before 0.6): DV reads clamped to 512 B */
        unsigned tb = 4096, tn = 10;
        CHECK(!marvin_hw_fx2fw_has_zerolenin(&c));
        CHECK(marvin_hw_mode_usbq_fw(MARVIN_HW_MODE_DV, marvin_hw_fx2fw_has_zerolenin(&c), &tb, &tn) == 1 &&
              tb == 512 && tn == 80);
    }
    uint8_t ports[7];
    CHECK(marvin_hw_fx2fw_port_read(&c, ports) == MARVIN_HW_FX2FW_ERR_STATUS && c.last_status == FX2FW_ST_NOT_BUILT);
    CHECK(marvin_hw_fx2fw_echo(&c, (const uint8_t *)"abc", 3, NULL) == MARVIN_HW_FX2FW_OK);
    /* no POWER op in the minimal image; the probe still reports the state */
    CHECK(!marvin_hw_fx2fw_has_power(&c) && p.power == (BOARD == 0 ? FX2FW_PWR_ON : FX2FW_PWR_NA));
    CHECK(marvin_hw_fx2fw_power(&c, FX2FW_PWR_STATUS, NULL) == MARVIN_HW_FX2FW_ERR_STATUS &&
          c.last_status == FX2FW_ST_NOT_BUILT);
    CHECK(f.violations == 0);
}

/* ------------------------------------------------------------------ power (protocol 1.3) */

static unsigned slept_ms;
static void fake_sleep(unsigned ms) { slept_ms += ms; }

static void test_power(void)
{
    fw_t f;
    marvin_hw_fx2fw_t c;
    marvin_hw_fx2fw_probe_t p;
    marvin_hw_fx2fw_power_t ps;
    fw_new(&f, M_OURS, 1);
    client(&c, &f);
    c.sleep_ms = fake_sleep;
    CHECK(marvin_hw_fx2fw_probe(&c, 10, &p) == MARVIN_HW_FX2FW_OK);
    CHECK(marvin_hw_fx2fw_has_power(&c) == (BOARD == 0));
    CHECK(!strcmp(marvin_hw_fx2fw_power_name(FX2FW_PWR_OFF), "off") && !strcmp(marvin_hw_fx2fw_power_name(FX2FW_PWR_NA), "n/a"));
    /* host checks: bad action, nothing sent */
    int outs = f.outs;
    CHECK(marvin_hw_fx2fw_power(&c, 3, NULL) == MARVIN_HW_FX2FW_ERR_ARG && f.outs == outs);
    uint8_t led[5] = { 0x46, 0, 3, 0, 0 };
    CHECK(marvin_hw_fx2fw_xfer(&c, led, 5, NULL, 0, NULL, NULL) == MARVIN_HW_FX2FW_ERR_REFUSED && f.outs == outs);
    if (BOARD != 0) {
        CHECK(p.power == FX2FW_PWR_NA);
        CHECK(marvin_hw_fx2fw_power(&c, FX2FW_PWR_STATUS, &ps) == MARVIN_HW_FX2FW_ERR_STATUS &&
              c.last_status == FX2FW_ST_NOT_BUILT);
        return;
    }
    CHECK(p.power == FX2FW_PWR_ON && c.power == FX2FW_PWR_ON);
    /* already on: power_up sends STATUS only, no UP, no wait */
    slept_ms = 0;
    CHECK(marvin_hw_fx2fw_power_up(&c, &ps) == MARVIN_HW_FX2FW_OK && ps.state == FX2FW_PWR_ON && f.power_ups == 0 &&
          slept_ms == 0);
    /* down: the firmware refuses the load (STATE) and every pin-driving op */
    CHECK(marvin_hw_fx2fw_power_down(&c, &ps) == MARVIN_HW_FX2FW_OK && ps.state == FX2FW_PWR_OFF && c.power == FX2FW_PWR_OFF);
    CHECK(!c.ports_known && !c.ifc_known);
    static const uint8_t rbf[100];
    CHECK(marvin_hw_fx2fw_fpga_begin(&c, 100, 0, 50, NULL, NULL) == MARVIN_HW_FX2FW_ERR_STATUS &&
          c.last_status == FX2FW_ST_STATE);
    CHECK(marvin_hw_fx2fw_line(&c, FX2FW_LINE_PRST, FX2FW_LEVEL_LOW, NULL) == MARVIN_HW_FX2FW_ERR_STATUS &&
          c.last_status == FX2FW_ST_STATE);
    f.violations = 0;
    /* load_image powers up first (cold: the vendor boot leaves PA1 = 1), waits, then loads */
    slept_ms = 0;
    marvin_hw_fx2fw_fpga_t fs;
    CHECK(marvin_hw_fx2fw_load_image(&c, 1, 1, rbf, 100, 0, 50, 300, NULL, NULL, &fs) == MARVIN_HW_FX2FW_OK);
    CHECK(f.power == FX2FW_PWR_ON && f.power_ups == 1 && slept_ms == 250 && f.fpga_state == FX2FW_FPGA_IDLE);
    CHECK(f.ifconfig == 0xA3 && (f.port[1] & 4));   /* dv: 30 MHz, PRST# released after the load */
    /* streaming alt: DOWN refused, nothing changes */
    f.alt = 3;
    CHECK(marvin_hw_fx2fw_power_down(&c, &ps) == MARVIN_HW_FX2FW_ERR_STATUS && c.last_status == FX2FW_ST_STATE &&
          f.power == FX2FW_PWR_ON);
    f.alt = 0;
    /* cycle: down, off_ms (default 500 when 0), up + the settle */
    slept_ms = 0;
    CHECK(marvin_hw_fx2fw_power_cycle(&c, 0, &ps) == MARVIN_HW_FX2FW_OK && ps.state == FX2FW_PWR_ON &&
          f.power_ups == 2 && slept_ms == MARVIN_HW_FX2FW_POWER_OFF_MS + 250);
    slept_ms = 0;
    c.power_settle_ms = 0;
    CHECK(marvin_hw_fx2fw_power_cycle(&c, 1200, &ps) == MARVIN_HW_FX2FW_OK && slept_ms == 1200 && f.power_ups == 3);
    CHECK(f.violations == 0);

    /* every open raises PA3 first (macOS never passes SET_CONFIGURATION on, 15.2) ... */
    f.port[0] &= (uint8_t)~0x08;
    f.port[2] &= (uint8_t)~0x08;
    marvin_hw_fx2fw_t c2;
    client(&c2, &f);
    CHECK(marvin_hw_fx2fw_open(&c2, 10, &p) == MARVIN_HW_FX2FW_OK && (f.port[0] & 0x08) && (f.port[2] & 0x08));
    /* ... but not into an unpowered FPGA */
    CHECK(marvin_hw_fx2fw_power_down(&c2, NULL) == MARVIN_HW_FX2FW_OK);
    f.port[0] &= (uint8_t)~0x08;
    client(&c2, &f);
    outs = f.outs;
    CHECK(marvin_hw_fx2fw_open(&c2, 10, &p) == MARVIN_HW_FX2FW_OK && !(f.port[0] & 0x08) && f.outs == outs + 1);
    CHECK(f.violations == 0);
}

/* IFCLK / PRST# per IMAGE (manifest), not per design id */
/* the AUDIO op, and audio packets a crashed program's stream left behind: read past, never a stale reply,
 * AUDIO off at the open */
static void test_audio(void)
{
    fw_t f;
    marvin_hw_fx2fw_t c;
    marvin_hw_fx2fw_audio_t a;
    fw_new(&f, M_OURS, 1);
    client(&c, &f);
    c.sleep_ms = fake_sleep;
    CHECK(!marvin_hw_fx2fw_has_audio(&c));    /* not known before a PROBE */
    marvin_hw_fx2fw_probe_t p;
    f.alt = 3;
    CHECK(marvin_hw_fx2fw_open(&c, 20, &p) == MARVIN_HW_FX2FW_OK);
    CHECK(marvin_hw_fx2fw_has_audio(&c) == (BOARD == 0));
    if (BOARD != 0) {
        CHECK(f.ops[FX2FW_OP_AUDIO] == 0);    /* never sent to a Deluxe */
        CHECK(marvin_hw_fx2fw_audio(&c, FX2FW_AUDIO_ON, &a) != MARVIN_HW_FX2FW_OK);
        return;
    }
    CHECK(f.ops[FX2FW_OP_AUDIO] == 1 && !f.audio_on);
    CHECK(marvin_hw_fx2fw_audio(&c, 3, &a) == MARVIN_HW_FX2FW_ERR_REFUSED && f.ops[FX2FW_OP_AUDIO] == 1);
    f.alt = 0;
    CHECK(marvin_hw_fx2fw_audio(&c, FX2FW_AUDIO_ON, &a) == MARVIN_HW_FX2FW_ERR_STATUS && c.last_status == FX2FW_ST_STATE);
    f.alt = 3;
    f.audio_fill = 60;
    CHECK(marvin_hw_fx2fw_audio(&c, FX2FW_AUDIO_ON, &a) == MARVIN_HW_FX2FW_OK && a.on == 1 && a.used == 2 && a.max == 9);
    uint8_t ports[7];
    unsigned stale = c.stale_seen;
    for (int i = 0; i < 20; i++)
        CHECK(marvin_hw_fx2fw_port_read(&c, ports) == MARVIN_HW_FX2FW_OK);
    CHECK(c.stale_seen == stale && c.audio_seen >= 20 * 59);
    /* a real stale reply between them still counts */
    f.stale_next = 1;
    CHECK(marvin_hw_fx2fw_port_read(&c, ports) == MARVIN_HW_FX2FW_OK && c.stale_seen == stale + 1);
    /* the next program: opens in the middle of it */
    marvin_hw_fx2fw_t c2;
    marvin_hw_fx2fw_io_t io = c.io;
    marvin_hw_fx2fw_init(&c2, &io);
    c2.power_settle_ms = 0;
    int offs = f.ops[FX2FW_OP_AUDIO];
    CHECK(marvin_hw_fx2fw_open(&c2, 20, &p) == MARVIN_HW_FX2FW_OK && !f.audio_on);
    CHECK(f.ops[FX2FW_OP_AUDIO] == offs + 1 && c2.stale_seen == 0 && c2.audio_seen > 0);
    CHECK(f.violations == 0);
    /* a firmware that sends nothing but audio: an end, not a hang */
    f.audio_on = 1;
    f.audio_fill = 1 << 30;
    CHECK(marvin_hw_fx2fw_port_read(&c2, ports) != MARVIN_HW_FX2FW_OK);
}

static void test_image_clock(void)
{
    int rel = -1;
    const marvin_image_entry_t *e;
    /* a listed 30 MHz entry of a 48 MHz design */
    marvin_image_entry_t slow = { "x", MARVIN_IMAGE_FPGA, 3, "x", 1, "", 30, 0 };
    CHECK(marvin_hw_fx2fw_image_clock(&slow, 3, &rel) == 0 && rel == 0);
    if ((e = marvin_image_find(MARVIN_IMAGE_FPGA, "aplay")) != NULL)
        CHECK(marvin_hw_fx2fw_image_clock(e, 3, &rel) == FX2FW_IFCLK_48MHZ && rel == 0);
    if ((e = marvin_image_find(MARVIN_IMAGE_FPGA, "dv")) != NULL)
        CHECK(marvin_hw_fx2fw_image_clock(e, 1, &rel) == 0 && rel == 1);
    /* every listed bitstream has its clock set, 30 or 48 */
    for (unsigned i = 0; i < marvin_images_manifest_count; i++)
        if (marvin_images_manifest[i].kind == MARVIN_IMAGE_FPGA)
            CHECK(marvin_images_manifest[i].ifclk_mhz == 30 || marvin_images_manifest[i].ifclk_mhz == 48);
    /* a release at 48 MHz never comes out, even from a wrong entry */
    marvin_image_entry_t bad = { "x", MARVIN_IMAGE_FPGA, 1, "x", 1, "", 48, 1 };
    CHECK(marvin_hw_fx2fw_image_clock(&bad, 1, &rel) == FX2FW_IFCLK_48MHZ && rel == 0);
    /* unlisted development image: its design's row */
    CHECK(marvin_hw_fx2fw_image_clock(NULL, 3, &rel) == FX2FW_IFCLK_48MHZ && rel == 0);
    CHECK(marvin_hw_fx2fw_image_clock(NULL, 1, &rel) == 0 && rel == 1);
    /* unlisted development image (--dev-image): 30 MHz, PRST# held, when its name or its .lint's
     * drive= says 30; a "30" before a suffix counts (round-13 review: araw30_cvbs.rbf loaded at 48) */
    static const char *const at30[] = { "fpga/acap/out/araw30_cvbs.rbf", "araw30.rbf", "acap_diag30.rbf",
                                        "/x/y/ARAW30_CVBS.RBF", "aplay30", "araw_cvbs-30.rbf", "araw_30mhz_x.rbf",
                                        "C:\\out\\acap30_t.rbf" };
    for (unsigned i = 0; i < sizeof at30 / sizeof at30[0]; i++) {
        rel = -1;
        CHECK(marvin_hw_fx2fw_dev_image_clock(at30[i], NULL, 4, &rel) == 0 && rel == 0);
    }
    static const char *const at48[] = { "fpga/acap/out/araw_cvbs.rbf", "araw_pll_cvbs.rbf", "acap.rbf",
                                        "acap130.rbf", "a30b.rbf", "out30/araw.rbf", "x" };
    for (unsigned i = 0; i < sizeof at48 / sizeof at48[0]; i++)
        CHECK(marvin_hw_fx2fw_dev_image_clock(at48[i], NULL, 4, &rel) == FX2FW_IFCLK_48MHZ && rel == 0);
    /* the .lint's drive entry: renamed to a name without the token, still 30 MHz */
    CHECK(marvin_hw_fx2fw_dev_image_clock("test.rbf", "araw30", 4, &rel) == 0 && rel == 0);
    CHECK(marvin_hw_fx2fw_dev_image_clock("araw_cvbs.rbf", "araw", 4, &rel) == FX2FW_IFCLK_48MHZ);
    CHECK(marvin_hw_fx2fw_dev_image_clock(NULL, NULL, 4, &rel) == FX2FW_IFCLK_48MHZ);
    /* no token: the design's row (dv: 30 MHz and released) */
    CHECK(marvin_hw_fx2fw_dev_image_clock("dv_dbg.rbf", "dv_dbg", 1, &rel) == 0 && rel == 1);
}

/* ------------------------------------------------------------------ tunnel I2C binding */

static void test_tunnel_i2c(void)
{
    fw_t f;
    marvin_hw_fx2fw_t c;
    p1394_tunnel_i2c_t bus;
    fw_new(&f, M_OURS, 1);
    client(&c, &f);
    p1394_tunnel_i2c_fx2fw(&bus, &c);
    uint8_t entry[12] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 }, back[12];
    CHECK(bus.write(bus.user, P1394_I2C_R_PORT, entry, 12) == 0);
    CHECK(!memcmp(f.regs[2] + P1394_I2C_R_PORT, entry, 12));
    CHECK(bus.read(bus.user, P1394_I2C_R_PORT, back, 12) == 0 && !memcmp(back, entry, 12));
    static uint8_t big[61];
    CHECK(bus.write(bus.user, 0, big, 60) == 0);
    CHECK(bus.write(bus.user, 0, big, 61) == -1);
    CHECK(bus.read(bus.user, 0, big, 61) == -1);
    /* a NACK is retried */
    f.nack_next = 1;
    CHECK(bus.read(bus.user, P1394_I2C_R_PORT, back, 4) == 0);
    CHECK(f.violations == 0);
}

/* ------------------------------------------------------------------ takeover */

typedef struct {
    fw_t fw;
    uint8_t ram[0x10000];
    marvin_hw_fx2ram_image_t *live;  /* the descriptors the device returns */
    int cpucs, ram_violations, releases, reset_calls, reset_cfg, reset_alt, desc_calls;
    int answer_after_release;        /* 0: our firmware stays silent */
    int corrupt_readback;
    char order[64];
    int norder;
} fakedev_t;

static void note(fakedev_t *d, char ch)
{
    if (d->norder < 63 && (d->norder == 0 || d->order[d->norder - 1] != ch))
        d->order[d->norder++] = ch;
}

static int d_ctrl_out(void *user, uint16_t addr, const uint8_t *data, uint16_t len)
{
    fakedev_t *d = user;
    if (addr == 0xE600) {
        if (len != 1 || data[0] > 1)
            d->ram_violations++;
        d->cpucs = data[0];
        note(d, data[0] ? 'H' : 'R');
        if (!data[0]) {
            d->releases++;
            if (!memcmp(d->ram + FX2FW_INFO_ADDR, "MCIB", 4) && d->answer_after_release) {
                d->fw.mode = M_OURS;
                d->fw.probe_len = 0;          /* the image just loaded speaks this protocol */
                memcpy(d->fw.info, d->ram + FX2FW_INFO_ADDR, 32);
                uint8_t stale[2] = { 0xf8, 0x65 };
                push(&d->fw, stale, 2);
            } else if (!d->answer_after_release) {
                d->fw.mode = M_SILENT;
            }
        }
        return 0;
    }
    if (!d->cpucs)
        d->ram_violations++;
    memcpy(d->ram + addr, data, len);
    note(d, 'w');
    return 0;
}

static int d_ctrl_in(void *user, uint16_t addr, uint8_t *data, uint16_t len)
{
    fakedev_t *d = user;
    if (!d->cpucs)
        d->ram_violations++;
    memcpy(data, d->ram + addr, len);
    if (d->corrupt_readback && addr <= 0x0300 && addr + len > 0x0300)
        data[0x0300 - addr] ^= 1;
    note(d, 'r');
    return 0;
}

static int d_getdesc(void *user, uint8_t type, uint8_t index, uint16_t langid, uint8_t *buf, int cap)
{
    fakedev_t *d = user;
    d->desc_calls++;
    const uint8_t *m = d->live->mem;
    /* the vendor layout, hard-coded here on purpose (not the walker under test) */
    uint16_t a = 0, n = 0;
    uint8_t t = type;
    switch (type) {
    case 1: a = 0x60; n = 18; break;
    case 6: a = 0x72; n = 10; break;
    case 2: a = 0x7C; break;            /* high speed: current = HS */
    case 7: a = 0x120; break;
    case 3: {
        static const uint16_t s[3] = { 0x140, 0x144, 0x172 };
        if (index > 2 || (index && langid != 0x0409))
            return -1;
        a = s[index];
        n = m[a];
        break;
    }
    default: return -1;
    }
    if (type == 2 || type == 7)
        n = (uint16_t)(m[a + 2] | m[a + 3] << 8);
    if (n > cap)
        n = (uint16_t)cap;
    memcpy(buf, m + a, n);
    if ((type == 2 || type == 7) && n > 1)
        buf[1] = t;
    return n;
}

static int d_hs(void *user) { (void)user; return 1; }

static int g_vendor_guid_zero;     /* the vendor op answers, but with an all-zero GUID */
__attribute__((unused)) static int g_vendor_guid_calls; /* read by board 0's tests only */

static int d_guid(void *user, uint8_t g[8])
{
    (void)user;
    static const uint8_t v[8] = { 0x00, 0x11, 0x06, 0x00, 0xde, 0xad, 0xbe, 0xef };
    g_vendor_guid_calls++;
    if (g_vendor_guid_zero)
        memset(g, 0, 8);
    else
        memcpy(g, v, 8);
    return 0;
}

static int d_reset(void *user, int cfg, int alt)
{
    fakedev_t *d = user;
    d->reset_calls++;
    d->reset_cfg = cfg;
    d->reset_alt = alt;
    d->fw.config = (uint8_t)cfg;
    d->fw.alt = (uint8_t)alt;
    note(d, 'S');
    return 0;
}

/* docs/datasheets/ is git-ignored (vendor material, not redistributable): without the EEPROM dumps
 * the test skips (ctest SKIP_RETURN_CODE 77) instead of failing. */
static int eeprom_dumps_missing(void)
{
    static const char *const names[] = {"ee500.bin", "ee700.bin"};
    for (unsigned i = 0; i < 2; i++) {
        char p[1024];
        snprintf(p, sizeof(p), "%s/%s", FX2RAM_EEPROM_DIR, names[i]);
        FILE *f = fopen(p, "rb");
        if (!f) {
            printf("SKIP: %s not found (docs/datasheets is not in git: vendor EEPROM dumps)\n", p);
            return 1;
        }
        fclose(f);
    }
    return 0;
}

static void d_sleep(void *user, unsigned ms) { (void)user; (void)ms; }

static marvin_hw_fx2ram_image_t *load_c2(const char *name)
{
    static uint8_t buf[0x10000];
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", FX2RAM_EEPROM_DIR, name);
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        printf("FAIL: cannot open %s\n", path);
        failures++;
        return NULL;
    }
    size_t n = fread(buf, 1, sizeof(buf), fp);
    fclose(fp);
    marvin_hw_fx2ram_image_t *img = marvin_hw_fx2ram_image_new();
    char why[200];
    if (marvin_hw_fx2ram_parse_c2(buf, n, 0x4000, img, why, sizeof(why)) != MARVIN_HW_FX2RAM_OK) {
        printf("FAIL: %s: %s\n", name, why);
        failures++;
        free(img);
        return NULL;
    }
    return img;
}

typedef struct {
    fakedev_t *d;
    marvin_hw_fx2fw_t c;
    marvin_hw_fx2ram_t ram;
    marvin_hw_fx2fw_host_io_t hio;
} rig_t;

static void rig(rig_t *r, fakedev_t *d, marvin_hw_fx2ram_image_t *live, int fw_mode)
{
    memset(d, 0, sizeof(*d));
    fw_new(&d->fw, fw_mode, 0);
    d->live = live;
    d->answer_after_release = 1;
    memcpy(d->ram, live->mem, 0x4000);   /* the vendor firmware runs from RAM */
    r->d = d;
    marvin_hw_fx2fw_io_t io = { fw_out, fw_in, fw_ep2, &d->fw };
    marvin_hw_fx2fw_init(&r->c, &io);
    marvin_hw_fx2ram_io_t rio = { d_ctrl_out, d_ctrl_in, NULL, NULL, d };
    marvin_hw_fx2ram_init(&r->ram, &rio, 0x4000);
    r->ram.settle_ms = 0;
    marvin_hw_fx2fw_host_io_t h = { d_getdesc, d_hs, d_guid, d_reset, d_sleep, d };
    r->hio = h;
}

static void test_desc_walk(const marvin_hw_fx2ram_image_t *img)
{
    marvin_hw_fx2fw_desc_t ds[16];
    int n = marvin_hw_fx2fw_desc_walk(img, ds, 16);
    CHECK(n == 7);
    if (n == 7) {
        CHECK(ds[0].type == 1 && ds[0].addr == 0x60 && ds[0].len == 18);
        CHECK(ds[1].type == 6 && ds[1].addr == 0x72);
        CHECK(ds[2].addr == 0x7C && ds[2].len == 0xA4 && ds[2].index == 0);
        CHECK(ds[3].addr == 0x120 && ds[3].len == 0x20 && ds[3].index == 1);
        CHECK(ds[4].type == 3 && ds[4].index == 0 && ds[6].addr == 0x172 && ds[6].index == 2);
    }
}

#if BOARD == 0
static void test_takeover_marvin56(marvin_hw_fx2ram_image_t *ee700, marvin_hw_fx2ram_image_t *ee500,
                                   const marvin_hw_fx2ram_image_t *ours, const char *label)
{
    printf("takeover with %s\n", label);
    fakedev_t *d = calloc(1, sizeof(fakedev_t));
    rig_t r;
    marvin_hw_fx2fw_takeover_opts_t o;
    marvin_hw_fx2fw_takeover_report_t rep;

    /* the 700: vendor first, GUID, compare, load, reset state, stale reply drained, probe */
    rig(&r, d, ee700, M_VENDOR);
    marvin_hw_fx2fw_takeover_defaults(&o);
    o.board = 0;
    o.image_board = 0;
    o.pid = 0x0212;
    o.want_alt = 3;
    marvin_hw_fx2fw_err_t e = marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep);
    if (e)
        printf("  %s\n", rep.msg);
    CHECK(e == MARVIN_HW_FX2FW_OK);
    CHECK(rep.vendor_before && rep.vendor_version == 0x65 && rep.guid_ok && rep.desc_ok && rep.desc_bytes > 300);
    CHECK(rep.guid_src == MARVIN_HW_FX2FW_GUID_FROM_VENDOR);
    CHECK(rep.load.released && rep.reset_state_ok && rep.probe_ok && rep.probe.board == 0);
    CHECK(rep.drained >= 1);
    CHECK(d->reset_calls == 1 && d->reset_cfg == 1 && d->reset_alt == 3 && rep.probe.alt == 3);
    CHECK(d->ram_violations == 0);
    CHECK(!strcmp(d->order, "HwrRS"));
    CHECK(d->ram[0x6A] == 0x12 && d->ram[0x6B] == 0x02 && d->ram[0x83] == 0x80 && d->ram[0x84] == 0xC8);
    CHECK(!memcmp(d->ram + FX2FW_INFO_ADDR, "MCIB", 4) && d->ram[FX2FW_INFO_ADDR + FX2FW_INFO_OFF_FLAGS] == 1);
    CHECK(d->ram[FX2FW_INFO_ADDR + FX2FW_INFO_OFF_GUID + 4] == 0xde);
    CHECK(d->ram[FX2FW_INFO_ADDR + FX2FW_INFO_OFF_PID] == 0x12);
    CHECK(!memcmp(d->fw.info + FX2FW_INFO_OFF_GUID, "\x00\x11\x06\x00\xde\xad\xbe\xef", 8));
    CHECK(rep.msg[0] == 0 && !rep.power_unexpected);
    {   /* review S3: the image id of the unpatched image in the INFO block (default on) */
        uint8_t iid[8];
        marvin_hw_fx2fw_image_id(ours, iid);
        CHECK(!memcmp(d->ram + FX2FW_INFO_ADDR + MARVIN_HW_FX2FW_INFO_OFF_IMAGE_ID, iid, 8));
        CHECK(marvin_hw_fx2fw_info_has_image_id(d->ram + FX2FW_INFO_ADDR, iid));
    }

    /* the 500: PID and power come from its live descriptors */
    rig(&r, d, ee500, M_VENDOR);
    o.pid = 0x0213;
    o.want_alt = 0;
    e = marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep);
    CHECK(e == MARVIN_HW_FX2FW_OK);
    CHECK(d->ram[0x6A] == 0x13 && d->ram[0x84] == 0x96 && rep.hs_power == 0x96 && !rep.power_unexpected);

    /* compare only: nothing written */
    rig(&r, d, ee700, M_VENDOR);
    o.pid = 0x0212;
    o.compare_only = 1;
    e = marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep);
    CHECK(e == MARVIN_HW_FX2FW_OK && rep.desc_ok && d->norder == 0 && d->desc_calls > 0);
    o.compare_only = 0;

    /* a descriptor that differs: refused, CPUCS never written */
    marvin_hw_fx2ram_image_t *bad = marvin_hw_fx2ram_image_new();
    memcpy(bad, ee700, sizeof(*bad));
    bad->mem[0x150] ^= 0x01;   /* a character of the manufacturer string */
    rig(&r, d, bad, M_VENDOR);
    e = marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep);
    CHECK(e == MARVIN_HW_FX2FW_ERR_DESC && d->norder == 0 && strstr(rep.msg, "not loading") && !rep.vendor_gone);
    free(bad);

    /* PID mismatch (the unit was opened as another model) */
    rig(&r, d, ee700, M_VENDOR);
    o.pid = 0x0213;
    e = marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep);
    CHECK(e == MARVIN_HW_FX2FW_ERR_MODEL && d->norder == 0);
    o.pid = 0x0212;

    /* image for the other board */
    rig(&r, d, ee700, M_VENDOR);
    o.image_board = 1;
    CHECK(marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep) == MARVIN_HW_FX2FW_ERR_MODEL);
    o.image_board = 0;

    /* nothing answers before: not loaded */
    rig(&r, d, ee700, M_SILENT);
    CHECK(marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep) == MARVIN_HW_FX2FW_ERR_TIMEOUT &&
          d->norder == 0);

    /* our firmware already runs: nothing loaded unless reload */
    rig(&r, d, ee700, M_OURS);
    CHECK(marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep) == MARVIN_HW_FX2FW_OK && rep.ours_before &&
          d->norder == 0);

    /* reload over ours: the GUID comes from the running firmware's INFO block (no vendor op: the
     * vendor firmware is not there to ask), and the new info block keeps it */
    static const uint8_t old_guid[8] = { 0x08, 0x00, 0x28, 0x00, 0x12, 0x34, 0x56, 0x78 };
    rig(&r, d, ee700, M_OURS);
    memcpy(d->fw.info, FX2FW_INFO_MAGIC, 4);
    memcpy(d->fw.info + FX2FW_INFO_OFF_GUID, old_guid, 8);
    o.reload = 1;
    g_vendor_guid_calls = 0;
    e = marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep);
    if (e)
        printf("  %s\n", rep.msg);
    CHECK(e == MARVIN_HW_FX2FW_OK && rep.ours_before && rep.guid_ok && rep.guid_src == MARVIN_HW_FX2FW_GUID_FROM_INFO);
    CHECK(!memcmp(rep.guid, old_guid, 8) && g_vendor_guid_calls == 0);
    CHECK(!memcmp(d->ram + FX2FW_INFO_ADDR + FX2FW_INFO_OFF_GUID, old_guid, 8));
    CHECK(!memcmp(d->fw.info + FX2FW_INFO_OFF_GUID, old_guid, 8));
    CHECK(!strcmp(d->order, "HwrRS"));

    /* reload over ours whose INFO holds no GUID: refused before the CPU is touched (never an
     * all-zero GUID stashed) */
    rig(&r, d, ee700, M_OURS);
    memcpy(d->fw.info, FX2FW_INFO_MAGIC, 4);
    e = marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep);
    CHECK(e == MARVIN_HW_FX2FW_ERR_REFUSED && d->norder == 0 && !rep.vendor_gone && strstr(rep.msg, "no GUID"));
    /* ... unless no GUID was asked for */
    rig(&r, d, ee700, M_OURS);
    o.read_guid = 0;
    e = marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep);
    CHECK(e == MARVIN_HW_FX2FW_OK && !rep.guid_ok && rep.guid_src == MARVIN_HW_FX2FW_GUID_FROM_NONE);
    o.read_guid = 1;
    o.reload = 0;

    /* reload over another build of ours whose PROBE is shorter (fw 0.3: 23 bytes; hardware round 3):
     * identified by its magic, the GUID from its INFO block, loaded */
    rig(&r, d, ee700, M_OURS);
    d->fw.probe_len = 23;
    memcpy(d->fw.info, FX2FW_INFO_MAGIC, 4);
    memcpy(d->fw.info + FX2FW_INFO_OFF_GUID, old_guid, 8);
    o.reload = 1;
    e = marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep);
    if (e)
        printf("  %s\n", rep.msg);
    CHECK(e == MARVIN_HW_FX2FW_OK && rep.ours_before && rep.ours_other && rep.other_fw_major == 1);
    CHECK(rep.guid_ok && rep.guid_src == MARVIN_HW_FX2FW_GUID_FROM_INFO && !memcmp(rep.guid, old_guid, 8));
    CHECK(!memcmp(d->ram + FX2FW_INFO_ADDR + FX2FW_INFO_OFF_GUID, old_guid, 8));
    CHECK(!strcmp(d->order, "HwrRS") && rep.probe_ok);
    /* ... without --reload: refused, nothing touched */
    rig(&r, d, ee700, M_OURS);
    d->fw.probe_len = 23;
    memcpy(d->fw.info, FX2FW_INFO_MAGIC, 4);
    memcpy(d->fw.info + FX2FW_INFO_OFF_GUID, old_guid, 8);
    o.reload = 0;
    e = marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep);
    CHECK(e == MARVIN_HW_FX2FW_ERR_PROTO && d->norder == 0 && rep.ours_other && strstr(rep.msg, "--reload"));
    /* ... and a reply too short to carry the versions is not "ours", reload or not */
    rig(&r, d, ee700, M_OURS);
    d->fw.probe_len = MARVIN_HW_FX2FW_PROBE_MIN_LEN - 1;
    o.reload = 1;
    e = marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep);
    CHECK(e == MARVIN_HW_FX2FW_ERR_PROTO && d->norder == 0 && !rep.ours_before);
    o.reload = 0;
    /* the short reply is only for the reload: the ordinary probe still refuses it */
    rig(&r, d, ee700, M_OURS);
    d->fw.probe_len = 23;
    marvin_hw_fx2fw_probe_t pp;
    CHECK(marvin_hw_fx2fw_probe(&r.c, 20, &pp) == MARVIN_HW_FX2FW_ERR_PROTO && pp.ours_other && !pp.ours &&
          pp.reply_len == 23 && r.c.board == MARVIN_HW_FX2FW_BOARD_UNKNOWN);

    /* the vendor op answers with an all-zero GUID: not taken as one */
    rig(&r, d, ee700, M_VENDOR);
    g_vendor_guid_zero = 1;
    e = marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep);
    g_vendor_guid_zero = 0;
    CHECK(e == MARVIN_HW_FX2FW_OK && !rep.guid_ok && rep.guid_src == MARVIN_HW_FX2FW_GUID_FROM_NONE);

    /* the same with require_guid (the app's bring-up): refused before anything is written */
    rig(&r, d, ee700, M_VENDOR);
    g_vendor_guid_zero = 1;
    o.require_guid = 1;
    e = marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep);
    o.require_guid = 0;
    g_vendor_guid_zero = 0;
    CHECK(e == MARVIN_HW_FX2FW_ERR_REFUSED && !rep.vendor_gone && !rep.load.released && strstr(rep.msg, "GUID"));

    /* read-back mismatch: held, replug message */
    rig(&r, d, ee700, M_VENDOR);
    d->corrupt_readback = 1;
    e = marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep);
    CHECK(e == MARVIN_HW_FX2FW_ERR_LOAD && r.ram.held && rep.vendor_gone && strstr(rep.msg, "Replug"));
    CHECK(d->releases == 0 && d->reset_calls == 0);
    marvin_hw_fx2ram_release(&r.ram);  /* drop the process-wide guard for the next case */

    /* no answer after the release */
    rig(&r, d, ee700, M_VENDOR);
    d->answer_after_release = 0;
    e = marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep);
    CHECK(e == MARVIN_HW_FX2FW_ERR_TIMEOUT && rep.load.released && strstr(rep.msg, "Replug"));

    /* without the GUID option */
    rig(&r, d, ee700, M_VENDOR);
    o.read_guid = 0;
    CHECK(marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep) == MARVIN_HW_FX2FW_OK && !rep.guid_ok);
    CHECK(d->ram[FX2FW_INFO_ADDR + FX2FW_INFO_OFF_GUID + 4] == 0);
    free(d);
}

#endif

#if BOARD == 1
static void test_takeover_deluxe(const marvin_hw_fx2ram_image_t *ours)
{
    printf("takeover (Deluxe, re-enumerates)\n");
    fakedev_t *d = calloc(1, sizeof(fakedev_t));
    rig_t r;
    marvin_hw_fx2fw_takeover_opts_t o;
    marvin_hw_fx2fw_takeover_report_t rep;
    marvin_hw_fx2ram_image_t *live = marvin_hw_fx2ram_image_new();
    memcpy(live, ours, sizeof(*live));   /* the vendor's Deluxe descriptors = ours (doc section 9) */
    rig(&r, d, live, M_VENDOR);
    marvin_hw_fx2fw_takeover_defaults(&o);
    o.board = 1;
    o.image_board = 1;
    o.pid = 0x0206;
    marvin_hw_fx2fw_err_t e = marvin_hw_fx2fw_takeover(&r.c, &r.ram, &r.hio, ours, &o, &rep);
    if (e)
        printf("  %s\n", rep.msg);
    CHECK(e == MARVIN_HW_FX2FW_OK && rep.reenumerating && rep.desc_ok && d->reset_calls == 0);
    CHECK(d->ram[0x6A] == 0x06 && d->ram[0x84] == 0x00);
    free(live);
    free(d);
}

#endif

/* review S3: the image id (no EEPROM dumps needed: synthetic images) */
static void test_image_id(void)
{
    marvin_hw_fx2ram_image_t *a = marvin_hw_fx2ram_image_new(), *b = marvin_hw_fx2ram_image_new();
    uint8_t ia[8], ib[8], info[32];
    for (unsigned i = 0; i < 0x1000; i++) {
        a->mem[i] = (uint8_t)(i * 7);
        a->used[i] = 1;
    }
    memcpy(b, a, sizeof(*a));
    marvin_hw_fx2fw_image_id(a, ia);
    /* the INFO block (GUID, PID, the id itself) does not change it */
    marvin_hw_fx2fw_fill_info(b, 1, 0, (const uint8_t *)"\x01\x02\x03\x04\x05\x06\x07\x08", 0x0212);
    marvin_hw_fx2fw_info_set_image_id(b, ia);
    marvin_hw_fx2fw_image_id(b, ib);
    CHECK(!memcmp(ia, ib, 8));
    memcpy(info, b->mem + FX2FW_INFO_ADDR, 32);
    CHECK(marvin_hw_fx2fw_info_has_image_id(info, ia));
    CHECK(!memcmp(info + FX2FW_INFO_OFF_GUID, "\x01\x02\x03\x04\x05\x06\x07\x08", 8));
    /* one code byte, or one more used byte, changes it */
    b->mem[0x123] ^= 1;
    marvin_hw_fx2fw_image_id(b, ib);
    CHECK(memcmp(ia, ib, 8) != 0);
    b->mem[0x123] ^= 1;
    b->used[0x1000] = 1;
    marvin_hw_fx2fw_image_id(b, ib);
    CHECK(memcmp(ia, ib, 8) != 0);
    /* an INFO block without it (a load that did not stamp one, or not ours) */
    memset(info + MARVIN_HW_FX2FW_INFO_OFF_IMAGE_ID, 0, 8);
    CHECK(!marvin_hw_fx2fw_info_has_image_id(info, ia));
    memcpy(info + MARVIN_HW_FX2FW_INFO_OFF_IMAGE_ID, ia, 8);
    info[0] = 'X';
    CHECK(!marvin_hw_fx2fw_info_has_image_id(info, ia));
    free(a);
    free(b);
    /* the bring-up's I2C speed per model: 400 kHz everywhere since fw 0.7 (the Deluxe's ST M24C01-W at
     * 3.3 V with 2.7 kOhm pull-ups, owner 2026-12-19); [USB] deluxe_i2c_khz=100 is the Deluxe's fallback */
    CHECK(marvin_hw_bringup_i2c_khz(marvin_hw_model_lookup(0x0206)) == 400);
    CHECK(marvin_hw_bringup_i2c_khz_opt(marvin_hw_model_lookup(0x0206), 0) == 400);
    CHECK(marvin_hw_bringup_i2c_khz_opt(marvin_hw_model_lookup(0x0206), 100) == 100);
    CHECK(marvin_hw_bringup_i2c_khz_opt(marvin_hw_model_lookup(0x0206), 400) == 400);
    CHECK(marvin_hw_bringup_i2c_khz_opt(marvin_hw_model_lookup(0x0206), 250) == 400);
    CHECK(marvin_hw_bringup_i2c_khz_opt(marvin_hw_model_lookup(0x0213), 100) == 400);  /* Deluxe only */
    CHECK(marvin_hw_bringup_i2c_khz_opt(NULL, 100) == 400);
    CHECK(marvin_hw_bringup_i2c_khz(marvin_hw_model_lookup(0x0213)) == 400);
    CHECK(marvin_hw_bringup_i2c_khz(marvin_hw_model_lookup(0x0223)) == 400);
    CHECK(marvin_hw_bringup_i2c_khz(marvin_hw_model_lookup(0x0212)) == 400);
    CHECK(marvin_hw_bringup_i2c_khz(marvin_hw_model_lookup(0x0224)) == 400);
}

int main(void)
{
    test_image_id();
    test_identify_passive();
    test_audio();
    if (eeprom_dumps_missing())
        return failures ? 1 : 77;
    printf("board %d\n", BOARD);
    test_guard();
    test_mirror();
    test_vendor_probe();
    test_guid();
    test_deluxe_ee_guid();
    test_client_full();
    test_client_minimal();
    test_power();
    test_image_clock();
    test_tunnel_i2c();

    marvin_hw_fx2ram_image_t *ee700 = load_c2("ee700.bin"), *ee500 = load_c2("ee500.bin");
    if (ee700 && ee500) {
        test_desc_walk(ee700);
#if BOARD == 0
        /* the vendor image itself stands in for ours (identical descriptor block) */
        test_takeover_marvin56(ee700, ee500, ee700, "ee700.bin as the image");
#endif
    }
    printf("embedded images: %d\n", marvin_hw_fx2fw_embedded_count());
    marvin_hw_fx2ram_image_t *img = marvin_hw_fx2ram_image_new();
    for (int v = 0; v <= 1; v++) {
        const marvin_hw_fx2fw_blob_t *b = marvin_hw_fx2fw_embedded(BOARD, v);
        if (!b)
            continue;
        /* code end of the unit's RAM: the 500/700 build uses the FX2LP's 16 KB */
        CHECK(marvin_hw_fx2fw_image_from_blob(b, BOARD == 0 ? 0x4000 : 0x2000, img) == MARVIN_HW_FX2FW_OK);
        test_desc_walk(img);
        CHECK(!memcmp(img->mem + FX2FW_INFO_ADDR, "MCIB", 4));
#if BOARD == 0
        if (ee700 && ee500)
            test_takeover_marvin56(ee700, ee500, img, b->name);
#else
        test_takeover_deluxe(img);
#endif
    }
    if (marvin_hw_fx2fw_embedded_count()) {
        CHECK(marvin_hw_fx2fw_embedded_count() == 4);
        CHECK(marvin_hw_fx2fw_embedded(0, 0) && marvin_hw_fx2fw_embedded(1, 1));
    }
    free(img);
    free(ee700);
    free(ee500);
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("OK\n");
    return 0;
}
