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

/* Host side of our own FX2 firmware: EP1 client, takeover, device glue. See pinnacle_fx2fw.h. */

#include "pinnacle_fx2fw.h"
#include "pinnacle_cfg_guard.h"
#include "pin_images.h"
#include "pin_log.h"
#include "pin_sha256.h"
#include "fx2fw_proto.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

const char *pinnacle_fx2fw_strerror(pinnacle_fx2fw_err_t e)
{
    switch (e) {
    case PINNACLE_FX2FW_OK: return "OK";
    case PINNACLE_FX2FW_ERR_ARG: return "bad argument (refused on the host, nothing sent)";
    case PINNACLE_FX2FW_ERR_REFUSED: return "refused by the safety policy on the host (nothing sent)";
    case PINNACLE_FX2FW_ERR_IO: return "USB transfer failed";
    case PINNACLE_FX2FW_ERR_TIMEOUT: return "no reply";
    case PINNACLE_FX2FW_ERR_PROTO: return "malformed reply";
    case PINNACLE_FX2FW_ERR_STATUS: return "the firmware refused the request";
    case PINNACLE_FX2FW_ERR_VENDOR: return "the vendor firmware is running";
    case PINNACLE_FX2FW_ERR_DESC: return "descriptors differ from the device's";
    case PINNACLE_FX2FW_ERR_MODEL: return "wrong image or unit";
    case PINNACLE_FX2FW_ERR_LOAD: return "RAM load failed";
    case PINNACLE_FX2FW_ERR_NO_IMAGE: return "image not built into this program";
    case PINNACLE_FX2FW_ERR_IMAGE: return "not a bitstream this build ships";
    }
    return "?";
}

const char *pinnacle_fx2fw_status_name(uint8_t s)
{
    static const char *names[] = { "OK", "UNKNOWN_OP", "BAD_LEN", "BAD_ARG", "REFUSED", "NACK", "BUS",
                                   "STATE", "TIMEOUT", "NOT_BUILT", "FPGA_FAIL" };
    static char buf[16];
    if (s < sizeof(names) / sizeof(names[0]))
        return names[s];
    snprintf(buf, sizeof(buf), "status %02x", s);
    return buf;
}

static void sleep_real(unsigned ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* ------------------------------------------------------------------ host policy mirror */

/* fx2fw/src/board.h POLICY_*_WR, in port id order IOA IOD OEA OED IOE OEE IOC. */
static const uint8_t pol_wr[2][PINNACLE_FX2FW_NPORTS] = {
    { 0x08, 0x0F, 0x08, 0x0F, 0x00, 0x00, 0x00 },   /* marvin56 (PA1 = power enable: POWER op only) */
    { 0x08, 0xFF, 0x08, 0x00, 0x00, 0x00, 0x00 },   /* Deluxe */
};
/* fx2fw/src/board.h LINE_*: port id, bit (bit 0 = absent) */
static const uint8_t pol_line[2][FX2FW_LINE_COUNT][2] = {
    { { 1, 0x01 }, { 1, 0x02 }, { 1, 0x04 }, { 1, 0x08 }, { 0, 0x08 }, { 0xFF, 0x00 } },
    { { 1, 0x01 }, { 1, 0x02 }, { 1, 0x04 }, { 1, 0x08 }, { 0, 0x08 }, { 0xFF, 0x00 } },
};

uint8_t pinnacle_fx2fw_port_writable(int board, uint8_t port)
{
    if (port >= PINNACLE_FX2FW_NPORTS)
        return 0;
    if (board == 0 || board == 1)
        return pol_wr[board][port];
    return (uint8_t)(pol_wr[0][port] & pol_wr[1][port]);
}

static int line_map_one(int board, uint8_t line, uint8_t *port, uint8_t *bit)
{
    uint8_t p = pol_line[board][line][0], b = pol_line[board][line][1];
    if (p >= PINNACLE_FX2FW_NPORTS || !b || !(pol_wr[board][p] & b))
        return -1;
    *port = p;
    *bit = b;
    return 0;
}

int pinnacle_fx2fw_line_map(int board, uint8_t line, uint8_t *port, uint8_t *bit)
{
    if (line >= FX2FW_LINE_COUNT || !port || !bit)
        return -1;
    if (board == 0 || board == 1)
        return line_map_one(board, line, port, bit);
    uint8_t p0, b0, p1, b1;
    if (line_map_one(0, line, &p0, &b0) || line_map_one(1, line, &p1, &b1) || p0 != p1 || b0 != b1)
        return -1;
    *port = p0;
    *bit = b0;
    return 0;
}

/* FPGA_BEGIN flag bits the host may send (a later protocol adds the IFCLK choice there) */
#ifdef FX2FW_FPGA_FLAGS_VALID
#define BEGIN_FLAGS_VALID FX2FW_FPGA_FLAGS_VALID
#else
#define BEGIN_FLAGS_VALID FX2FW_FPGA_SRC_EP2
#endif

/* Length / argument rules of fx2fw/src/policy.c pol_req_len and ep1.c, so a request the
 * firmware would answer BAD_LEN / BAD_ARG / REFUSED is not sent at all. */
static pinnacle_fx2fw_err_t host_check(const pinnacle_fx2fw_t *c, const uint8_t *r, int len)
{
    if (!pinnacle_fx2fw_ee_read_ok(c->board, r, len) && pinnacle_fx2fw_request_forbidden(r, len))
        return PINNACLE_FX2FW_ERR_REFUSED;
    int lo = 2, hi = 64;
    switch (r[0]) {
    case FX2FW_OP_ECHO: hi = 63; break;
    case FX2FW_OP_PORT_WRITE: {
        if (len < 6)
            return PINNACLE_FX2FW_ERR_ARG;
        int n = r[2];
        if (n < 1 || n > 20 || len != 3 + 3 * n)
            return PINNACLE_FX2FW_ERR_ARG;
        for (int i = 0; i < n; i++) {
            uint8_t port = r[3 + 3 * i], mask = r[4 + 3 * i];
            if (port >= PINNACLE_FX2FW_NPORTS)
                return PINNACLE_FX2FW_ERR_ARG;
            if (mask & (uint8_t)~pinnacle_fx2fw_port_writable(c->board, port))
                return PINNACLE_FX2FW_ERR_REFUSED;
        }
        return PINNACLE_FX2FW_OK;
    }
    case FX2FW_OP_LINE: {
        uint8_t p, b;
        if (len != 4 || r[3] > FX2FW_LEVEL_FLOAT)
            return PINNACLE_FX2FW_ERR_ARG;
        if (r[2] >= FX2FW_LINE_COUNT)
            return PINNACLE_FX2FW_ERR_ARG;
        if (pinnacle_fx2fw_line_map(c->board, r[2], &p, &b))
            return r[2] == FX2FW_LINE_AUX ? PINNACLE_FX2FW_ERR_ARG : PINNACLE_FX2FW_ERR_REFUSED;
        /* floating a line needs the OE bit in the policy (the firmware also checks the OE
         * state at run time for driving; that part stays with it) */
        uint8_t oe = p == 0 ? 2 : 3;
        if (r[3] == FX2FW_LEVEL_FLOAT && !(pinnacle_fx2fw_port_writable(c->board, oe) & b))
            return PINNACLE_FX2FW_ERR_REFUSED;
        return PINNACLE_FX2FW_OK;
    }
    case FX2FW_OP_IFCLK:
        if (len != 3 || (r[2] & (uint8_t)~FX2FW_IFCLK_VALID))
            return PINNACLE_FX2FW_ERR_ARG;
        return PINNACLE_FX2FW_OK;
    case FX2FW_OP_I2C_WRITE: lo = 3; break;
    case FX2FW_OP_I2C_READ:
        if (len < 4 || len > 12 || r[3] < 1 || r[3] > FX2FW_MAX_PKT - 3)
            return PINNACLE_FX2FW_ERR_ARG;
        return PINNACLE_FX2FW_OK;
    case FX2FW_OP_I2C_SPEED:
        if (len != 3 || r[2] > 1)
            return PINNACLE_FX2FW_ERR_ARG;
        return PINNACLE_FX2FW_OK;
    case FX2FW_OP_FPGA_BEGIN:
        if (len != 9 || (r[6] & (uint8_t)~BEGIN_FLAGS_VALID) || !(r[2] | r[3] | r[4] | r[5]))
            return PINNACLE_FX2FW_ERR_ARG;
        return PINNACLE_FX2FW_OK;
    case FX2FW_OP_FPGA_DATA: lo = 3; break;
    case FX2FW_OP_FPGA_END: lo = hi = 4; break;
    case FX2FW_OP_POWER:                                /* power.c power_op */
        return len == 3 && r[2] <= FX2FW_PWR_STATUS ? PINNACLE_FX2FW_OK : PINNACLE_FX2FW_ERR_ARG;
    default: break;
    }
    return len < lo || len > hi ? PINNACLE_FX2FW_ERR_ARG : PINNACLE_FX2FW_OK;
}

/* ------------------------------------------------------------------ EP1 client */

void pinnacle_fx2fw_init(pinnacle_fx2fw_t *c, const pinnacle_fx2fw_io_t *io)
{
    memset(c, 0, sizeof(*c));
    if (io)
        c->io = *io;
    c->timeout_ms = 1000;
    c->max_stale = 8;
    c->board = PINNACLE_FX2FW_BOARD_UNKNOWN;
    c->variant = -1;
    c->features = -1;
    c->power = -1;
    c->power_settle_ms = 250;
    c->last_status = 0xff;
    /* start the tags somewhere that is not the vendor's f8 answers (65 / 6f), so a reply
     * dump is easy to read; correctness does not depend on it */
    c->tag = 0x10;
}

static uint8_t next_tag(pinnacle_fx2fw_t *c)
{
    c->tag++;
    if (c->tag == 0)
        c->tag = 1;
    return c->tag;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_xfer(pinnacle_fx2fw_t *c, uint8_t *req, int len,
                                         uint8_t *data, int cap, int *ndata, uint8_t *status)
{
    if (ndata)
        *ndata = 0;
    if (status)
        *status = 0xff;
    if (!c || !c->io.out || !c->io.in || !req)
        return PINNACLE_FX2FW_ERR_ARG;
    pinnacle_fx2fw_err_t e = host_check(c, req, len);
    if (e) {
        pin_logf(PIN_LOG_ERROR, "fx2fw: request %02x (%d bytes) not sent: %s\n", req[0], len,
                 pinnacle_fx2fw_strerror(e));
        return e;
    }
    req[1] = next_tag(c);
    if (c->io.out(c->io.user, req, len, c->timeout_ms) != 0) {
        pin_logf(PIN_LOG_ERROR, "fx2fw: EP1 OUT %02x failed\n", req[0]);
        return PINNACLE_FX2FW_ERR_IO;
    }
    uint8_t rep[FX2FW_MAX_PKT];
    for (unsigned k = 0; k <= c->max_stale; k++) {
        int got = 0;
        int rc = c->io.in(c->io.user, rep, sizeof(rep), &got, c->timeout_ms);
        if (rc > 0) {
            pin_logf(PIN_LOG_ERROR, "fx2fw: no reply to %02x (tag %02x)\n", req[0], req[1]);
            return PINNACLE_FX2FW_ERR_TIMEOUT;
        }
        if (rc < 0) {
            pin_logf(PIN_LOG_ERROR, "fx2fw: EP1 IN after %02x failed\n", req[0]);
            return PINNACLE_FX2FW_ERR_IO;
        }
        if (got >= 3 && rep[0] == req[0] && rep[1] == req[1]) {
            c->last_status = rep[2];
            if (status)
                *status = rep[2];
            int n = got - 3;
            if (data) {
                if (n > cap)
                    n = cap;
                memcpy(data, rep + 3, (size_t)(n > 0 ? n : 0));
            }
            if (ndata)
                *ndata = got - 3;
            if (rep[2] != FX2FW_ST_OK) {
                pin_logf(PIN_LOG_DEBUG, "fx2fw: %02x answered %s\n", req[0], pinnacle_fx2fw_status_name(rep[2]));
                return PINNACLE_FX2FW_ERR_STATUS;
            }
            return PINNACLE_FX2FW_OK;
        }
        c->stale_seen++;
        pin_logf(PIN_LOG_DEBUG, "fx2fw: read past a reply %02x %02x (%d bytes) waiting for %02x %02x\n",
                 got > 0 ? rep[0] : 0, got > 1 ? rep[1] : 0, got, req[0], req[1]);
    }
    pin_logf(PIN_LOG_ERROR, "fx2fw: no matching reply to %02x\n", req[0]);
    return PINNACLE_FX2FW_ERR_TIMEOUT;
}

unsigned pinnacle_fx2fw_drain(pinnacle_fx2fw_t *c, unsigned timeout_ms, unsigned max)
{
    unsigned n = 0;
    uint8_t rep[FX2FW_MAX_PKT];
    while (c && c->io.in && n < max) {
        int got = 0;
        if (c->io.in(c->io.user, rep, sizeof(rep), &got, timeout_ms) != 0)
            break;
        pin_logf(PIN_LOG_DEBUG, "fx2fw: drained %02x %02x (%d bytes)\n", got > 0 ? rep[0] : 0,
                 got > 1 ? rep[1] : 0, got);
        n++;
    }
    return n;
}

static void parse_probe(const uint8_t *d, pinnacle_fx2fw_probe_t *p)
{
    p->ours = 1;
    p->proto_major = d[4];
    p->proto_minor = d[5];
    p->fw_major = d[6];
    p->fw_minor = d[7];
    p->variant = d[8];
    p->board = d[9];
    p->usb_flags = d[10];
    p->config = d[11];
    p->alt = d[12];
    p->alt_mask = d[13];
    p->features = d[14];
    p->fpga_state = d[15];
    p->ifconfig = d[16];
    p->i2ctl = d[17];
    p->cpucs = d[18];
    p->revid = d[19];
    p->power = d[20];
    /* Deluxe PC6 = USB 5 V through a divider (owner measured 2026-12-18): informational only */
    p->vbus = -1;
    if (p->usb_flags & FX2FW_USBF_PWR_SENSE)
        p->vbus = (p->usb_flags & FX2FW_USBF_VBUS) != 0;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_probe(pinnacle_fx2fw_t *c, unsigned vendor_wait_ms,
                                          pinnacle_fx2fw_probe_t *p)
{
    pinnacle_fx2fw_probe_t dummy;
    if (!p)
        p = &dummy;
    memset(p, 0, sizeof(*p));
    p->vbus = -1;
    if (!c || !c->io.out || !c->io.in)
        return PINNACLE_FX2FW_ERR_ARG;
    uint8_t req[2] = { FX2FW_OP_PROBE, next_tag(c) };
    if (c->io.out(c->io.user, req, 2, c->timeout_ms) != 0)
        return PINNACLE_FX2FW_ERR_IO;
    int vendor = 0;
    uint8_t rep[FX2FW_MAX_PKT];
    for (unsigned k = 0; k <= c->max_stale; k++) {
        int got = 0;
        int rc = c->io.in(c->io.user, rep, sizeof(rep), &got, vendor ? vendor_wait_ms : c->timeout_ms);
        if (rc < 0)
            return PINNACLE_FX2FW_ERR_IO;
        if (rc > 0)
            break;
        if (got == 2 && rep[0] == FX2FW_OP_PROBE) {
            /* the vendor's version answer; maybe a stale one in front of ours: read on briefly */
            vendor = 1;
            p->vendor_version = rep[1];
            continue;
        }
        if (got >= 7 && rep[0] == FX2FW_OP_PROBE && rep[1] == req[1] && rep[3] == FX2FW_PROBE_MAGIC0 &&
            rep[4] == FX2FW_PROBE_MAGIC1 && rep[5] == FX2FW_PROBE_MAGIC2 && rep[6] == FX2FW_PROBE_MAGIC3) {
            c->last_status = rep[2];
            p->reply_len = got;
            if (rep[2] == FX2FW_ST_OK && got < FX2FW_PROBE_LEN && got >= PINNACLE_FX2FW_PROBE_MIN_LEN) {
                /* another build of ours (e.g. fw 0.3, 23 bytes): identified, versions only, for the
                 * reload case (pinnacle_fx2fw_takeover); everything else treats it as malformed */
                p->ours_other = 1;
                p->proto_major = rep[7];
                p->proto_minor = rep[8];
                p->fw_major = rep[9];
                p->fw_minor = rep[10];
                pin_logf(PIN_LOG_DEBUG, "fx2fw: PROBE: our firmware %u.%u (protocol %u.%u), %d-byte reply: "
                         "not this host's protocol\n", p->fw_major, p->fw_minor, p->proto_major,
                         p->proto_minor, got);
            }
            if (rep[2] != FX2FW_ST_OK || got < FX2FW_PROBE_LEN)
                return PINNACLE_FX2FW_ERR_PROTO;
            parse_probe(rep + 3, p);
            c->ifc = p->ifconfig;
            c->ifc_known = 1;
            c->features = p->features;
            c->power = p->power;
            c->board = p->board <= 1 ? (int)p->board : PINNACLE_FX2FW_BOARD_UNKNOWN;
            c->variant = p->variant <= 1 ? (int)p->variant : -1;
            return PINNACLE_FX2FW_OK;
        }
        c->stale_seen++;
    }
    if (vendor) {
        p->ours = 0;
        return PINNACLE_FX2FW_ERR_VENDOR;
    }
    return PINNACLE_FX2FW_ERR_TIMEOUT;
}

/* Sends op with args, expects exactly want data bytes (-1 = any, then *n). */
static pinnacle_fx2fw_err_t simple(pinnacle_fx2fw_t *c, uint8_t op, const uint8_t *args, int nargs,
                                   uint8_t *data, int cap, int want, int *n)
{
    uint8_t req[FX2FW_MAX_PKT];
    if (nargs < 0 || nargs > FX2FW_MAX_PKT - 2)
        return PINNACLE_FX2FW_ERR_ARG;
    req[0] = op;
    req[1] = 0;
    if (nargs)
        memcpy(req + 2, args, (size_t)nargs);
    int got = 0;
    uint8_t st;
    uint8_t tmp[FX2FW_MAX_PKT];
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_xfer(c, req, 2 + nargs, tmp, sizeof(tmp), &got, &st);
    if (n)
        *n = got;
    if (data && cap > 0)
        memcpy(data, tmp, (size_t)(got < cap ? (got > 0 ? got : 0) : cap));
    if (e)
        return e;
    if (want >= 0 && got != want) {
        pin_logf(PIN_LOG_ERROR, "fx2fw: %02x answered %d data bytes, expected %d\n", op, got, want);
        return PINNACLE_FX2FW_ERR_PROTO;
    }
    return PINNACLE_FX2FW_OK;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_echo(pinnacle_fx2fw_t *c, const uint8_t *in, int n, uint8_t *out)
{
    if (n < 0 || n > 61 || (n && !in))
        return PINNACLE_FX2FW_ERR_ARG;
    uint8_t got[FX2FW_MAX_PKT];
    pinnacle_fx2fw_err_t e = simple(c, FX2FW_OP_ECHO, in, n, got, sizeof(got), n, NULL);
    if (!e && n && memcmp(got, in, (size_t)n) != 0)
        e = PINNACLE_FX2FW_ERR_PROTO;
    if (!e && out && n)
        memcpy(out, got, (size_t)n);
    return e;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_info(pinnacle_fx2fw_t *c, uint8_t info[32])
{
    return simple(c, FX2FW_OP_INFO, NULL, 0, info, FX2FW_INFO_LEN, FX2FW_INFO_LEN, NULL);
}

int pinnacle_fx2fw_guid(pinnacle_fx2fw_t *c, int *kind, uint8_t guid[8])
{
    if (*kind == 1)
        return 0;
    if (*kind == 0) {
        unsigned saved = c->timeout_ms;
        c->timeout_ms = 200;
        pinnacle_fx2fw_probe_t p;
        pinnacle_fx2fw_err_t e = pinnacle_fx2fw_probe(c, 20, &p);
        c->timeout_ms = saved;
        if (e == PINNACLE_FX2FW_ERR_VENDOR) {
            *kind = 1;
            return 0;
        }
        if (e != PINNACLE_FX2FW_OK)
            return 0;               /* unknown: not cached, the caller's vendor path decides */
        *kind = 2;
    }
    uint8_t info[FX2FW_INFO_LEN];
    if (pinnacle_fx2fw_info(c, info) != PINNACLE_FX2FW_OK || memcmp(info, FX2FW_INFO_MAGIC, 4) != 0)
        return -1;
    static const uint8_t zero[8];
    if (memcmp(info + FX2FW_INFO_OFF_GUID, zero, 8) == 0)
        return -1;                  /* the takeover found none (no_guid, or the read failed) */
    memcpy(guid, info + FX2FW_INFO_OFF_GUID, 8);
    return 1;
}

#define PRST_BIT 0x04          /* PD2 = FX2FW_LINE_PRST on both boards */
#define IFC_OUT48 0xE0         /* IFCONFIG IFCLKSRC | 3048MHZ | IFCLKOE: 48 MHz actually driven out */

int pinnacle_fx2fw_prst_held(const pinnacle_fx2fw_t *c)
{
    return c && c->ports_known && (c->ports[3] & PRST_BIT) && !(c->ports[1] & PRST_BIT);
}

static void note_ports(pinnacle_fx2fw_t *c, const uint8_t *p, pinnacle_fx2fw_err_t e)
{
    if (e == PINNACLE_FX2FW_OK) {
        memcpy(c->ports, p, PINNACLE_FX2FW_NPORTS);
        c->ports_known = 1;
    }
}

/* knows IFCONFIG, probing once if needed; 1 = IFCLK driven out at 48 MHz, or unknown.
 * The vendor boot value 0xDF (48 MHz select, IFCLKOE = 0) is not 48 MHz on the pin. */
static int maybe_48(pinnacle_fx2fw_t *c)
{
    if (!c->ifc_known)
        pinnacle_fx2fw_probe(c, 50, NULL);
    return !c->ifc_known || (c->ifc & IFC_OUT48) == IFC_OUT48;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_port_read(pinnacle_fx2fw_t *c, uint8_t ports[7])
{
    uint8_t p[PINNACLE_FX2FW_NPORTS];
    pinnacle_fx2fw_err_t e = simple(c, FX2FW_OP_PORT_READ, NULL, 0, p, PINNACLE_FX2FW_NPORTS,
                                    PINNACLE_FX2FW_NPORTS, NULL);
    note_ports(c, p, e);
    if (ports && !e)
        memcpy(ports, p, PINNACLE_FX2FW_NPORTS);
    return e;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_port_write(pinnacle_fx2fw_t *c, const uint8_t *triples, int n,
                                               uint8_t ports[7])
{
    if (!c || !triples || n < 1 || n > 20)
        return PINNACLE_FX2FW_ERR_ARG;
    /* would it release PRST# (PD2 high, or its driver off)? */
    int releases = 0;
    for (int i = 0; i < n; i++) {
        const uint8_t *t = triples + 3 * i;
        if ((t[0] == 1 && (t[1] & PRST_BIT) && (t[2] & PRST_BIT)) ||
            (t[0] == 3 && (t[1] & PRST_BIT) && !(t[2] & PRST_BIT)))
            releases = 1;
    }
    if (releases && maybe_48(c)) {
        pin_logf(PIN_LOG_ERROR, "fx2fw: PRST# not released: IFCLK is 48 MHz (or unknown)\n");
        return PINNACLE_FX2FW_ERR_REFUSED;
    }
    uint8_t args[61], p[PINNACLE_FX2FW_NPORTS];
    args[0] = (uint8_t)n;
    memcpy(args + 1, triples, (size_t)(3 * n));
    pinnacle_fx2fw_err_t e = simple(c, FX2FW_OP_PORT_WRITE, args, 1 + 3 * n, p, PINNACLE_FX2FW_NPORTS,
                                    PINNACLE_FX2FW_NPORTS, NULL);
    note_ports(c, p, e);
    if (ports && !e)
        memcpy(ports, p, PINNACLE_FX2FW_NPORTS);
    return e;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_line(pinnacle_fx2fw_t *c, uint8_t line, uint8_t level, uint8_t ports[7])
{
    if (!c)
        return PINNACLE_FX2FW_ERR_ARG;
    if (line == FX2FW_LINE_PRST && level != FX2FW_LEVEL_LOW && level <= FX2FW_LEVEL_FLOAT && maybe_48(c)) {
        pin_logf(PIN_LOG_ERROR, "fx2fw: PRST# not released: IFCLK is 48 MHz (or unknown)\n");
        return PINNACLE_FX2FW_ERR_REFUSED;
    }
    uint8_t args[2] = { line, level }, p[PINNACLE_FX2FW_NPORTS];
    pinnacle_fx2fw_err_t e = simple(c, FX2FW_OP_LINE, args, 2, p, PINNACLE_FX2FW_NPORTS, PINNACLE_FX2FW_NPORTS,
                                    NULL);
    note_ports(c, p, e);
    if (ports && !e)
        memcpy(ports, p, PINNACLE_FX2FW_NPORTS);
    return e;
}

/* The firmware's interlock, checked here first: ANY IFCONFIG change (not only to 48 MHz)
 * needs PRST# held (a 30 MHz switch or inversion is a runt PCLK edge for a live FW3226).
 * 1 = the change would be refused. The firmware also wants PD2 written by us since the
 * takeover (its shadow), which the host cannot see: it may still answer REFUSED. */
static int ifclk_change_needs_prst(pinnacle_fx2fw_t *c, uint8_t sel)
{
    uint8_t v = (uint8_t)(0xA3 | ((sel & FX2FW_IFCLK_48MHZ) ? 0x40 : 0) | ((sel & FX2FW_IFCLK_INVERT) ? 0x10 : 0));
    if (c->ifc_known && c->ifc == v)
        return 0;
    if (!c->ports_known)
        pinnacle_fx2fw_port_read(c, NULL);
    return !pinnacle_fx2fw_prst_held(c);
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_ifclk(pinnacle_fx2fw_t *c, uint8_t sel, uint8_t *ifconfig)
{
    if (!c)
        return PINNACLE_FX2FW_ERR_ARG;
    if (!(sel & (uint8_t)~FX2FW_IFCLK_VALID) && ifclk_change_needs_prst(c, sel)) {
        pin_logf(PIN_LOG_ERROR, "fx2fw: IFCLK change refused: PRST# (PD2) is not known to be held low\n");
        return PINNACLE_FX2FW_ERR_REFUSED;
    }
    uint8_t v = 0;
    pinnacle_fx2fw_err_t e = simple(c, FX2FW_OP_IFCLK, &sel, 1, &v, 1, 1, NULL);
    if (!e) {
        c->ifc = v;
        c->ifc_known = 1;
        if (ifconfig)
            *ifconfig = v;
    }
    return e;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_fifo_reset(pinnacle_fx2fw_t *c)
{
    return simple(c, FX2FW_OP_FIFO_RESET, NULL, 0, NULL, 0, 0, NULL);
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_i2c_write(pinnacle_fx2fw_t *c, uint8_t addr8, const uint8_t *data, int n,
                                              int *acked)
{
    if (acked)
        *acked = 0;
    if (n < 0 || n > 61 || (n && !data))
        return PINNACLE_FX2FW_ERR_ARG;
    uint8_t args[62];
    args[0] = addr8;
    if (n)
        memcpy(args + 1, data, (size_t)n);
    uint8_t a = 0;
    int got = 0;
    pinnacle_fx2fw_err_t e = simple(c, FX2FW_OP_I2C_WRITE, args, 1 + n, &a, 1, -1, &got);
    if (acked && got >= 1)
        *acked = a;
    if (!e && got != 1)
        e = PINNACLE_FX2FW_ERR_PROTO;
    return e;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_i2c_read(pinnacle_fx2fw_t *c, uint8_t addr8, const uint8_t *w, int nw,
                                             uint8_t *buf, int nr)
{
    if (nw < 0 || nw > 8 || (nw && !w) || nr < 1 || nr > 61 || !buf)
        return PINNACLE_FX2FW_ERR_ARG;
    uint8_t args[10];
    args[0] = addr8;
    args[1] = (uint8_t)nr;
    if (nw)
        memcpy(args + 2, w, (size_t)nw);
    return simple(c, FX2FW_OP_I2C_READ, args, 2 + nw, buf, nr, nr, NULL);
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_i2c_speed(pinnacle_fx2fw_t *c, int fast, uint8_t *i2ctl)
{
    if (fast != 0 && fast != 1)
        return PINNACLE_FX2FW_ERR_ARG;
    uint8_t a = (uint8_t)fast;
    return simple(c, FX2FW_OP_I2C_SPEED, &a, 1, i2ctl, i2ctl ? 1 : 0, 1, NULL);
}

/* ------------------------------------------------------------------ open */

int pinnacle_fx2fw_raise_pa3(pinnacle_fx2fw_t *c)
{
    if (!c || c->variant != PINNACLE_FX2FW_FULL)
        return 0;
    if (pinnacle_fx2fw_has_power(c) && c->power != FX2FW_PWR_ON)
        return 0;              /* nothing is driven into the unpowered FPGA; the firmware latched PA3 */
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_line(c, FX2FW_LINE_FPGA_BLK, FX2FW_LEVEL_HIGH, NULL);
    if (e)
        pin_logf(PIN_LOG_WARN, "fx2fw: PA3 not raised after the open: %s\n", pinnacle_fx2fw_strerror(e));
    return e ? -1 : 1;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_open(pinnacle_fx2fw_t *c, unsigned vendor_wait_ms, pinnacle_fx2fw_probe_t *p)
{
    if (!c)
        return PINNACLE_FX2FW_ERR_ARG;
    pinnacle_fx2fw_drain(c, 20, 8);
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_probe(c, vendor_wait_ms, p);
    if (e == PINNACLE_FX2FW_OK)
        pinnacle_fx2fw_raise_pa3(c);
    return e;
}

/* ------------------------------------------------------------------ power (protocol 1.3) */

int pinnacle_fx2fw_has_power(const pinnacle_fx2fw_t *c)
{
    return c && c->features >= 0 && (c->features & FX2FW_FEAT_POWER) != 0;
}

int pinnacle_fx2fw_has_zerolenin(const pinnacle_fx2fw_t *c)
{
    return c && c->features >= 0 && (c->features & FX2FW_FEAT_ZEROLENIN) != 0;
}

const char *pinnacle_fx2fw_power_name(uint8_t state)
{
    switch (state) {
    case FX2FW_PWR_OFF: return "off";
    case FX2FW_PWR_ON: return "on";
    case FX2FW_PWR_UNKNOWN: return "unknown";
    case FX2FW_PWR_NA: return "n/a";
    default: return "?";
    }
}

static void host_sleep(pinnacle_fx2fw_t *c, unsigned ms)
{
    if (!ms)
        return;
    if (c->sleep_ms)
        c->sleep_ms(ms);
    else
        sleep_real(ms);
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_power(pinnacle_fx2fw_t *c, uint8_t action, pinnacle_fx2fw_power_t *st)
{
    if (!c || action > FX2FW_PWR_STATUS)
        return PINNACLE_FX2FW_ERR_ARG;
    uint8_t d[5] = { 0 };
    int got = 0;
    /* UP: the reply comes after the firmware's 250 ms settle */
    unsigned saved = c->timeout_ms;
    if (action == FX2FW_PWR_UP && c->timeout_ms < 2000)
        c->timeout_ms = 2000;
    pinnacle_fx2fw_err_t e = simple(c, FX2FW_OP_POWER, &action, 1, d, sizeof(d), -1, &got);
    c->timeout_ms = saved;
    if (got == 5) {
        c->power = d[0];
        if (st) {
            st->state = d[0];
            st->ioa = d[1];
            st->oea = d[2];
            st->iod = d[3];
            st->oed = d[4];
        }
    }
    if (action != FX2FW_PWR_STATUS) {
        /* the ports moved (UP / DOWN), DOWN also stopped IFCLK (IFCONFIG 0xDF): read again */
        c->ports_known = 0;
        if (action == FX2FW_PWR_DOWN)
            c->ifc_known = 0;
    }
    if (!e && got != 5)
        e = PINNACLE_FX2FW_ERR_PROTO;
    return e;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_power_up(pinnacle_fx2fw_t *c, pinnacle_fx2fw_power_t *st)
{
    pinnacle_fx2fw_power_t tmp;
    if (!st)
        st = &tmp;
    /* the state first (a cached one may be stale): already on = no change, no wait */
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_power(c, FX2FW_PWR_STATUS, st);
    if (e || st->state == FX2FW_PWR_ON)
        return e;
    e = pinnacle_fx2fw_power(c, FX2FW_PWR_UP, st);
    if (!e) {
        if (st->state != FX2FW_PWR_ON)
            return PINNACLE_FX2FW_ERR_PROTO;
        host_sleep(c, c->power_settle_ms);
        pin_logf(PIN_LOG_INFO, "fx2fw: FPGA / analog power on (PA1 = 0)\n");
    }
    return e;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_power_down(pinnacle_fx2fw_t *c, pinnacle_fx2fw_power_t *st)
{
    pinnacle_fx2fw_power_t tmp;
    if (!st)
        st = &tmp;
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_power(c, FX2FW_PWR_DOWN, st);
    if (!e && st->state != FX2FW_PWR_OFF)
        return PINNACLE_FX2FW_ERR_PROTO;
    if (!e)
        pin_logf(PIN_LOG_INFO, "fx2fw: FPGA / analog power off (PA1 = 1)\n");
    return e;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_power_cycle(pinnacle_fx2fw_t *c, unsigned off_ms, pinnacle_fx2fw_power_t *st)
{
    if (!c)
        return PINNACLE_FX2FW_ERR_ARG;
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_power_down(c, st);
    if (e)
        return e;
    host_sleep(c, off_ms ? off_ms : PINNACLE_FX2FW_POWER_OFF_MS);
    return pinnacle_fx2fw_power_up(c, st);
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_fpga_begin(pinnacle_fx2fw_t *c, uint32_t len, uint8_t flags,
                                               uint16_t pulse_us, uint8_t *nstatus, uint8_t *conf_done)
{
    uint8_t args[7] = { (uint8_t)len, (uint8_t)(len >> 8), (uint8_t)(len >> 16), (uint8_t)(len >> 24), flags,
                        (uint8_t)pulse_us, (uint8_t)(pulse_us >> 8) };
    uint8_t d[2] = { 0, 0 };
    int got = 0;
    if (!c)
        return PINNACLE_FX2FW_ERR_ARG;
#ifdef FX2FW_FPGA_SET_IFCLK
    int set_ifc = (flags & FX2FW_FPGA_SET_IFCLK) != 0;
    uint8_t sel = (uint8_t)((flags >> FX2FW_FPGA_IFCLK_SHIFT) & FX2FW_IFCLK_VALID);
    if (set_ifc && ifclk_change_needs_prst(c, sel)) {
        /* the interlock: an IFCLK change only with PRST# held */
        pin_logf(PIN_LOG_ERROR, "fx2fw: FPGA load with an IFCLK change refused: PRST# (PD2) is not known to be held low\n");
        return PINNACLE_FX2FW_ERR_REFUSED;
    }
#endif
    pinnacle_fx2fw_err_t e = simple(c, FX2FW_OP_FPGA_BEGIN, args, 7, d, 2, -1, &got);
#ifdef FX2FW_FPGA_SET_IFCLK
    if (set_ifc && (e == PINNACLE_FX2FW_OK || c->last_status == FX2FW_ST_TIMEOUT)) {
        /* switched while nCONFIG was low (also when nSTATUS then timed out) */
        c->ifc = (uint8_t)(0xA3 | ((sel & FX2FW_IFCLK_48MHZ) ? 0x40 : 0) | ((sel & FX2FW_IFCLK_INVERT) ? 0x10 : 0));
        c->ifc_known = 1;
    }
#endif
    if (got >= 2) {
        if (nstatus)
            *nstatus = d[0];
        if (conf_done)
            *conf_done = d[1];
    }
    if (!e && got != 2)
        e = PINNACLE_FX2FW_ERR_PROTO;
    return e;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_fpga_data(pinnacle_fx2fw_t *c, const uint8_t *d, int n, uint32_t *remaining)
{
    if (!d || n < 1 || n > 62)
        return PINNACLE_FX2FW_ERR_ARG;
    uint8_t r[4];
    pinnacle_fx2fw_err_t e = simple(c, FX2FW_OP_FPGA_DATA, d, n, r, 4, 4, NULL);
    if (!e && remaining)
        *remaining = get_u32(r);
    return e;
}

static void parse_fpga(const uint8_t *d, int got, pinnacle_fx2fw_fpga_t *st)
{
    if (!st || got < 12)
        return;
    st->state = d[0];
    st->nstatus = d[1];
    st->conf_done = d[2];
    st->overrun = d[3];
    st->remaining = get_u32(d + 4);
    st->shifted = get_u32(d + 8);
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_fpga_end(pinnacle_fx2fw_t *c, uint16_t clocks, pinnacle_fx2fw_fpga_t *st)
{
    uint8_t args[2] = { (uint8_t)clocks, (uint8_t)(clocks >> 8) }, d[12];
    int got = 0;
    if (st)
        memset(st, 0, sizeof(*st));
    pinnacle_fx2fw_err_t e = simple(c, FX2FW_OP_FPGA_END, args, 2, d, 12, -1, &got);
    parse_fpga(d, got, st);
    if (!e && got != 12)
        e = PINNACLE_FX2FW_ERR_PROTO;
    return e;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_fpga_status(pinnacle_fx2fw_t *c, pinnacle_fx2fw_fpga_t *st)
{
    uint8_t d[12];
    int got = 0;
    if (st)
        memset(st, 0, sizeof(*st));
    pinnacle_fx2fw_err_t e = simple(c, FX2FW_OP_FPGA_STATUS, NULL, 0, d, 12, -1, &got);
    parse_fpga(d, got, st);
    if (!e && got != 12)
        e = PINNACLE_FX2FW_ERR_PROTO;
    return e;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_fpga_abort(pinnacle_fx2fw_t *c)
{
    return simple(c, FX2FW_OP_FPGA_ABORT, NULL, 0, NULL, 0, 0, NULL);
}

/* Per image (owner, 2026-12-18): IFCLK and what happens to PRST# after the load. */
static const struct { unsigned design; int sel; int release_prst; } image_table[] = {
    { 0x1, 0, 1 },                    /* dv: PCI (FW3226 PCLK = IFCLK), 30 MHz, FW3226 released */
    { 0x2, FX2FW_IFCLK_48MHZ, 0 },    /* acap: 48 MHz, FW3226 held */
    { 0x3, FX2FW_IFCLK_48MHZ, 0 },    /* aplay: 48 MHz, FW3226 held */
    { 0x4, FX2FW_IFCLK_48MHZ, 0 },    /* araw: 48 MHz (its coder needs it), FW3226 held; araw30 by its
                                       * manifest entry, an unlisted *30 build by its name / .lint */
    { 0xD, 0, 0 },                    /* pinmon */
    { 0xE, 0, 0 },                    /* pciprobe: its PCI sessions drive PRST# themselves */
};

int pinnacle_fx2fw_ifclk_for_design(unsigned design)
{
    for (unsigned i = 0; i < sizeof(image_table) / sizeof(image_table[0]); i++)
        if (image_table[i].design == design)
            return image_table[i].sel;
    return 0;
}

int pinnacle_fx2fw_release_prst_for_design(unsigned design)
{
    for (unsigned i = 0; i < sizeof(image_table) / sizeof(image_table[0]); i++)
        if (image_table[i].design == design)
            return image_table[i].release_prst && !(image_table[i].sel & FX2FW_IFCLK_48MHZ);
    return 0;
}

/* dev_sel >= 0: an unlisted development image's IFCLK selector (dev_rel its PRST# release) */
static pinnacle_fx2fw_err_t load_image_sel(pinnacle_fx2fw_t *c, unsigned design, int dev_image, int dev_sel,
                                           int dev_rel, const uint8_t *data, uint32_t len, int use_ep2,
                                           uint16_t pulse_us, uint16_t clocks,
                                           void (*progress)(void *user, uint32_t done, uint32_t total),
                                           void *progress_user, pinnacle_fx2fw_fpga_t *st)
{
    if (!c || !data)
        return PINNACLE_FX2FW_ERR_ARG;
    /* identity: one of the bitstreams this build ships (no revisions; pin_images.h) */
    const pin_image_entry_t *listed = NULL;
    char why[600];
    if (pin_image_verify("bitstream", design, data, len, &listed, why, sizeof(why)) == PIN_IMAGE_OK) {
        design = listed->design;
    } else if (!dev_image) {
        pin_logf(PIN_LOG_ERROR, "fx2fw: %s\n", why);
        return PINNACLE_FX2FW_ERR_IMAGE;
    } else {
        pin_logf(PIN_LOG_WARN, "fx2fw: an unlisted bitstream, loaded as a development image (design %x)\n", design);
    }
    /* always an explicit IFCLK (>= 0): BEGIN carries SET_IFCLK on every load, so an inherited
     * IFCONFIG with IFCLK not driven out (vendor boot 0xDF) never leaves the image without a clock.
     * The IFCLK and the PRST# release come from the IMAGE's manifest entry (aplay30 is design 3 at
     * 30 MHz); an unlisted development image falls back to its design's row. */
    int release = 0;
    int sel = pinnacle_fx2fw_image_clock(listed, design, &release);
    if (!listed && dev_sel >= 0) {
        sel = dev_sel;
        release = dev_rel && !(sel & FX2FW_IFCLK_48MHZ);
    }
    /* 0: power. From cold the vendor boot leaves PA1 = 1 (FPGA and analog section unpowered:
     * the firmware refuses the load). Board with a power enable: on first, settle included. */
    pinnacle_fx2fw_err_t e;
    if (c->features < 0 || c->power < 0) {
        e = pinnacle_fx2fw_probe(c, 50, NULL);
        if (e)
            return e;
    }
    if (pinnacle_fx2fw_has_power(c) && c->power != FX2FW_PWR_ON) {
        e = pinnacle_fx2fw_power_up(c, NULL);
        if (e)
            return e;
    }
    /* 1: the FW3226 into reset (allowed at any IFCLK) */
    e = pinnacle_fx2fw_line(c, FX2FW_LINE_PRST, FX2FW_LEVEL_LOW, NULL);
    if (e)
        return e;
    /* 2: the load, IFCLK switched for this image while nCONFIG is low */
    e = pinnacle_fx2fw_fpga_load(c, data, len, use_ep2, sel, pulse_us, clocks, progress, progress_user, st);
    if (e)
        return e;
    /* 3: release only for an image that needs the FW3226 and runs at 30 MHz */
    if (release)
        e = pinnacle_fx2fw_line(c, FX2FW_LINE_PRST, FX2FW_LEVEL_HIGH, NULL);
    return e;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_load_image(pinnacle_fx2fw_t *c, unsigned design, int dev_image,
                                               const uint8_t *data,
                                               uint32_t len, int use_ep2, uint16_t pulse_us, uint16_t clocks,
                                               void (*progress)(void *user, uint32_t done, uint32_t total),
                                               void *progress_user, pinnacle_fx2fw_fpga_t *st)
{
    return load_image_sel(c, design, dev_image, -1, 0, data, len, use_ep2, pulse_us, clocks, progress,
                          progress_user, st);
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_load_dev_image(pinnacle_fx2fw_t *c, unsigned design, const char *name,
                                                   const char *lint_drive, const uint8_t *data, uint32_t len,
                                                   int use_ep2, uint16_t pulse_us, uint16_t clocks,
                                                   void (*progress)(void *user, uint32_t done, uint32_t total),
                                                   void *progress_user, pinnacle_fx2fw_fpga_t *st)
{
    int rel = 0, sel = pinnacle_fx2fw_dev_image_clock(name, lint_drive, design, &rel);
    return load_image_sel(c, design, 1, sel, rel, data, len, use_ep2, pulse_us, clocks, progress, progress_user, st);
}

/* 1 if one name part (split at '_', '-', '.') ends in "30" not preceded by another digit (acap30,
 * acap_diag30, araw30_cvbs, aplay30), or is "30mhz" / ends in it */
static int name_says_30(const char *s)
{
    if (!s)
        return 0;
    const char *b = s;
    for (const char *q = s; *q; q++)
        if (*q == '/' || *q == '\\')
            b = q + 1;
    while (*b) {
        const char *e = b;
        while (*e && *e != '_' && *e != '-' && *e != '.')
            e++;
        size_t n = (size_t)(e - b);
        char t[64];
        if (n && n < sizeof t) {
            for (size_t i = 0; i < n; i++)
                t[i] = (char)((b[i] >= 'A' && b[i] <= 'Z') ? b[i] + 32 : b[i]);
            t[n] = 0;
            if (n >= 5 && !strcmp(t + n - 5, "30mhz"))
                n -= 3;
            if (n >= 2 && t[n - 2] == '3' && t[n - 1] == '0' && (n == 2 || t[n - 3] < '0' || t[n - 3] > '9'))
                return 1;
        }
        b = *e ? e + 1 : e;
    }
    return 0;
}

int pinnacle_fx2fw_dev_image_clock(const char *name, const char *lint_drive, unsigned design, int *release_prst)
{
    if (name_says_30(name) || name_says_30(lint_drive)) {
        if (release_prst)
            *release_prst = 0;   /* a development build at 30 MHz: PRST# held (as before by its name) */
        return 0;
    }
    return pinnacle_fx2fw_image_clock(NULL, design, release_prst);
}

int pinnacle_fx2fw_image_clock(const pin_image_entry_t *listed, unsigned design, int *release_prst)
{
    int sel, rel;
    if (listed && listed->kind == PIN_IMAGE_FPGA) {
        sel = listed->ifclk_mhz == 48 ? FX2FW_IFCLK_48MHZ : 0;   /* 0 (not set) = 30 MHz, the safe value */
        rel = listed->release_prst != 0;
    } else {
        sel = pinnacle_fx2fw_ifclk_for_design(listed ? listed->design : design);
        rel = pinnacle_fx2fw_release_prst_for_design(listed ? listed->design : design);
    }
    if (sel & FX2FW_IFCLK_48MHZ)
        rel = 0;               /* the FW3226 is never released at 48 MHz */
    if (release_prst)
        *release_prst = rel;
    return sel;
}

/* How the IFCLK choice reaches the firmware for one load: FPGA_BEGIN carries it
 * (FX2FW_FPGA_SET_IFCLK | selector << FX2FW_FPGA_IFCLK_SHIFT, switched while nCONFIG is low). The
 * firmware is always the one built with this host (no protocol revisions are tracked). Returns the
 * extra BEGIN flag bits. */
static pinnacle_fx2fw_err_t fx2fw_begin_ifclk(int ifclk_sel, uint8_t *flags)
{
    *flags = 0;
    if (ifclk_sel < 0)
        return PINNACLE_FX2FW_OK;
    if (ifclk_sel & ~FX2FW_IFCLK_VALID)
        return PINNACLE_FX2FW_ERR_ARG;
    *flags = (uint8_t)(FX2FW_FPGA_SET_IFCLK | (ifclk_sel << FX2FW_FPGA_IFCLK_SHIFT));
    return PINNACLE_FX2FW_OK;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_fpga_load(pinnacle_fx2fw_t *c, const uint8_t *data, uint32_t len,
                                              int use_ep2, int ifclk_sel, uint16_t pulse_us, uint16_t clocks,
                                              void (*progress)(void *user, uint32_t done, uint32_t total),
                                              void *progress_user, pinnacle_fx2fw_fpga_t *st)
{
    pinnacle_fx2fw_fpga_t dummy;
    if (!st)
        st = &dummy;
    memset(st, 0, sizeof(*st));
    if (!c || !data || !len || (use_ep2 && !c->io.ep2_out))
        return PINNACLE_FX2FW_ERR_ARG;
    uint8_t ns = 0, cd = 0, fl = 0;
    pinnacle_fx2fw_err_t e = fx2fw_begin_ifclk(ifclk_sel, &fl);
    if (e)
        return e;
    fl |= use_ep2 ? FX2FW_FPGA_SRC_EP2 : 0;
    e = pinnacle_fx2fw_fpga_begin(c, len, fl, pulse_us, &ns, &cd);
    st->nstatus = ns;
    st->conf_done = cd;
    if (e)
        return e;
    uint32_t done = 0, remaining = len;
    if (!use_ep2) {
        while (!e && done < len) {
            int n = len - done > 62 ? 62 : (int)(len - done);
            e = pinnacle_fx2fw_fpga_data(c, data + done, n, &remaining);
            if (!e) {
                done += (uint32_t)n;
                if (remaining != len - done)
                    e = PINNACLE_FX2FW_ERR_PROTO;
                if (progress)
                    progress(progress_user, done, len);
            }
        }
    } else {
        /* 512-byte packets (the firmware drains one per poll); 16 KB per bulk call */
        while (!e && done < len) {
            uint32_t n = len - done > 16384 ? 16384 : len - done;
            if (c->io.ep2_out(c->io.user, data + done, (int)n, 5000) != 0)
                e = PINNACLE_FX2FW_ERR_IO;
            else {
                done += n;
                if (progress)
                    progress(progress_user, done, len);
            }
        }
        for (int k = 0; !e && k < 200; k++) {
            e = pinnacle_fx2fw_fpga_status(c, st);
            if (e || st->remaining == 0)
                break;
            sleep_real(5);
        }
        if (!e && st->remaining)
            e = PINNACLE_FX2FW_ERR_TIMEOUT;
    }
    if (e) {
        pinnacle_fx2fw_fpga_abort(c);
        return e;
    }
    return pinnacle_fx2fw_fpga_end(c, clocks, st);
}

/* ------------------------------------------------------------------ images */

int pinnacle_fx2fw_board_for_model(const pinnacle_model_t *m)
{
    if (!m)
        return PINNACLE_FX2FW_BOARD_UNKNOWN;
    return m->fx2_board == PINNACLE_MODEL_FX2_DELUXE ? PINNACLE_FX2FW_BOARD_DELUXE : PINNACLE_FX2FW_BOARD_MARVIN56;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_image_from_blob(const pinnacle_fx2fw_blob_t *b, uint16_t code_end,
                                                    pinnacle_fx2ram_image_t *img)
{
    if (!b || !img || !b->data || !b->len || b->len > code_end || b->data[0] != 0x02)
        return PINNACLE_FX2FW_ERR_ARG;
    pinnacle_fx2ram_image_clear(img);
    memcpy(img->mem, b->data, b->len);
    memset(img->used, 1, b->len);
    img->nrecords = 1;
    return PINNACLE_FX2FW_OK;
}

int pinnacle_fx2fw_desc_walk(const pinnacle_fx2ram_image_t *img, pinnacle_fx2fw_desc_t *out, int max)
{
    if (!img)
        return -1;
    uint32_t a = FX2FW_DESC_ADDR;
    int n = 0, nconf = 0, nstr = 0;
    while (a < FX2FW_DESC_END) {
        if (!img->used[a] || !img->used[a + 1])
            return -1;
        uint8_t blen = img->mem[a], type = img->mem[a + 1];
        uint32_t len = blen;
        if (type == 2 || type == 7) {
            if (!img->used[a + 3])
                return -1;
            len = (uint32_t)img->mem[a + 2] | (uint32_t)img->mem[a + 3] << 8;
        }
        if (blen < 2 || len < blen || a + len > FX2FW_DESC_END)
            return -1;
        for (uint32_t k = a; k < a + len; k++)
            if (!img->used[k])
                return -1;
        if (n == 0 && (type != 1 || len != 18))
            return -1;
        uint8_t index = 0;
        if (type == 2 || type == 7)
            index = (uint8_t)nconf++;
        else if (type == 3)
            index = (uint8_t)nstr++;
        else if (type != 1 && type != 6)
            return -1;
        if (out && n < max)
            out[n] = (pinnacle_fx2fw_desc_t){ (uint16_t)a, (uint16_t)len, type, index };
        n++;
        a += len;
    }
    return a == FX2FW_DESC_END ? n : -1;
}

void pinnacle_fx2fw_patch(pinnacle_fx2ram_image_t *img, uint16_t pid, uint8_t hs_attr, uint8_t hs_power)
{
    img->mem[FX2FW_PATCH_PID_L] = (uint8_t)pid;
    img->mem[FX2FW_PATCH_PID_H] = (uint8_t)(pid >> 8);
    img->mem[FX2FW_PATCH_HS_ATTR] = hs_attr;
    img->mem[FX2FW_PATCH_HS_POWER] = hs_power;
    img->used[FX2FW_PATCH_PID_L] = img->used[FX2FW_PATCH_PID_H] = 1;
    img->used[FX2FW_PATCH_HS_ATTR] = img->used[FX2FW_PATCH_HS_POWER] = 1;
}

void pinnacle_fx2fw_fill_info(pinnacle_fx2ram_image_t *img, uint8_t config, uint8_t alt,
                              const uint8_t guid[8], uint16_t pid)
{
    uint8_t *b = img->mem + FX2FW_INFO_ADDR;
    memset(b, 0, FX2FW_INFO_LEN);
    memcpy(b, FX2FW_INFO_MAGIC, 4);
    b[FX2FW_INFO_OFF_VERSION] = 1;
    b[FX2FW_INFO_OFF_FLAGS] = FX2FW_INFO_FLAG_STATE;
    b[FX2FW_INFO_OFF_CONFIG] = config;
    b[FX2FW_INFO_OFF_ALT] = alt;
    if (guid)
        memcpy(b + FX2FW_INFO_OFF_GUID, guid, 8);
    b[FX2FW_INFO_OFF_PID] = (uint8_t)pid;
    b[FX2FW_INFO_OFF_PID + 1] = (uint8_t)(pid >> 8);
    memset(img->used + FX2FW_INFO_ADDR, 1, FX2FW_INFO_LEN);
}

void pinnacle_fx2fw_image_id(const pinnacle_fx2ram_image_t *img, uint8_t id[8])
{
    pin_sha256_t h;
    pin_sha256_init(&h);
    for (uint32_t a = 0; a < 0x10000u; a++) {
        if (!img->used[a] || (a >= FX2FW_INFO_ADDR && a < FX2FW_INFO_ADDR + FX2FW_INFO_LEN))
            continue;
        uint8_t t[3] = { (uint8_t)(a >> 8), (uint8_t)a, img->mem[a] };
        pin_sha256_update(&h, t, 3);
    }
    uint8_t d[32];
    pin_sha256_final(&h, d);
    memcpy(id, d, PINNACLE_FX2FW_IMAGE_ID_LEN);
}

void pinnacle_fx2fw_info_set_image_id(pinnacle_fx2ram_image_t *img, const uint8_t id[8])
{
    memcpy(img->mem + FX2FW_INFO_ADDR + PINNACLE_FX2FW_INFO_OFF_IMAGE_ID, id, PINNACLE_FX2FW_IMAGE_ID_LEN);
    memset(img->used + FX2FW_INFO_ADDR + PINNACLE_FX2FW_INFO_OFF_IMAGE_ID, 1, PINNACLE_FX2FW_IMAGE_ID_LEN);
}

int pinnacle_fx2fw_info_has_image_id(const uint8_t info[32], const uint8_t id[8])
{
    return !memcmp(info, FX2FW_INFO_MAGIC, 4) &&
           !memcmp(info + PINNACLE_FX2FW_INFO_OFF_IMAGE_ID, id, PINNACLE_FX2FW_IMAGE_ID_LEN);
}

static void set_why(char *why, size_t whylen, const char *fmt, ...)
{
    if (!why || !whylen)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, whylen, fmt, ap);
    va_end(ap);
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_desc_compare(const pinnacle_fx2ram_image_t *img,
                                                 pinnacle_fx2fw_getdesc_fn get, void *user, int high_speed,
                                                 unsigned *compared, char *why, size_t whylen)
{
    pinnacle_fx2fw_desc_t d[24];
    unsigned total = 0;
    if (compared)
        *compared = 0;
    set_why(why, whylen, "%s", "");
    int n = pinnacle_fx2fw_desc_walk(img, d, 24);
    if (n < 0 || n > 24 || !get) {
        set_why(why, whylen, "the image has no clean descriptor block at %04x-%04x", FX2FW_DESC_ADDR,
                FX2FW_DESC_END - 1);
        return PINNACLE_FX2FW_ERR_ARG;
    }
    uint16_t langid = 0;
    for (int i = 0; i < n; i++)
        if (d[i].type == 3 && d[i].index == 0 && d[i].len >= 4)
            langid = (uint16_t)(img->mem[d[i].addr + 2] | img->mem[d[i].addr + 3] << 8);
    for (int i = 0; i < n; i++) {
        uint8_t rtype = d[i].type, rindex = 0, want_type = d[i].type;
        uint16_t lang = 0;
        const char *what = "device";
        if (d[i].type == 6) {
            what = "qualifier";
        } else if (d[i].type == 2 || d[i].type == 7) {
            /* the first is the high-speed configuration, the second the full-speed one */
            int current = (d[i].index == 0) == (high_speed != 0);
            rtype = want_type = current ? 2 : 7;
            what = d[i].index == 0 ? "high-speed configuration" : "full-speed configuration";
        } else if (d[i].type == 3) {
            rindex = d[i].index;
            lang = rindex ? langid : 0;
            what = "string";
        }
        uint8_t buf[512];
        int got = get(user, rtype, rindex, lang, buf, d[i].len);
        if (got < 0) {
            set_why(why, whylen, "GET_DESCRIPTOR %s (type %u index %u) failed", what, rtype, rindex);
            return PINNACLE_FX2FW_ERR_IO;
        }
        if (got != d[i].len) {
            set_why(why, whylen, "%s %u: the device returned %d bytes, the image has %u", what, rindex, got,
                    d[i].len);
            return PINNACLE_FX2FW_ERR_DESC;
        }
        for (int k = 0; k < got; k++) {
            uint8_t want = img->mem[d[i].addr + k];
            if ((d[i].type == 2 || d[i].type == 7) && k == 1)
                want = want_type;
            if (buf[k] != want) {
                set_why(why, whylen, "%s %u byte %d (image %04x): device %02x, image %02x", what, rindex, k,
                        d[i].addr + k, buf[k], want);
                return PINNACLE_FX2FW_ERR_DESC;
            }
        }
        total += (unsigned)got;
    }
    if (compared)
        *compared = total;
    return PINNACLE_FX2FW_OK;
}

int pinnacle_fx2fw_expected_power(uint16_t pid, uint8_t *hs_attr, uint8_t *hs_power)
{
    uint8_t a, p;
    switch (pid) {
    case 0x0212: a = 0x80; p = 0xC8; break;   /* 700-USB (ee700.bin) */
    case 0x0213: a = 0x80; p = 0x96; break;   /* 500-USB (ee500.bin) */
    case 0x0224: a = 0x80; p = 0xC8; break;   /* 710-USB (guess: as the 700) */
    case 0x0206: a = 0xC0; p = 0x00; break;   /* MovieBox Deluxe (fx2-deluxe-firmware.md) */
    default: return -1;                       /* 510-USB 0223: unknown */
    }
    if (hs_attr)
        *hs_attr = a;
    if (hs_power)
        *hs_power = p;
    return 0;
}

/* ------------------------------------------------------------------ takeover */

void pinnacle_fx2fw_takeover_defaults(pinnacle_fx2fw_takeover_opts_t *o)
{
    memset(o, 0, sizeof(*o));
    o->board = PINNACLE_FX2FW_BOARD_UNKNOWN;
    o->image_board = PINNACLE_FX2FW_BOARD_UNKNOWN;
    o->read_guid = 1;
    o->load_config = 1;
    o->load_alt = 0;
    o->want_alt = 0;
    o->vendor_wait_ms = 150;
    o->probe_tries = 5;
    o->probe_gap_ms = 100;
    o->stamp_image_id = 1;
}

static void hsleep(const pinnacle_fx2fw_host_io_t *h, unsigned ms)
{
    if (h->sleep_ms)
        h->sleep_ms(h->user, ms);
    else
        sleep_real(ms);
}

#define REPLUG " Replug the unit (or power-cycle it) to restore the vendor firmware: the EEPROM was not touched."

static pinnacle_fx2fw_err_t fail(pinnacle_fx2fw_takeover_report_t *r, pinnacle_fx2fw_err_t e, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->msg, sizeof(r->msg), fmt, ap);
    va_end(ap);
    if (r->vendor_gone) {
        size_t l = strlen(r->msg);
        snprintf(r->msg + l, sizeof(r->msg) - l, "%s", REPLUG);
    }
    pin_logf(PIN_LOG_ERROR, "fx2fw: takeover: %s\n", r->msg);
    return e;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_takeover(pinnacle_fx2fw_t *c, pinnacle_fx2ram_t *ram,
                                             const pinnacle_fx2fw_host_io_t *hio,
                                             const pinnacle_fx2ram_image_t *img,
                                             const pinnacle_fx2fw_takeover_opts_t *o,
                                             pinnacle_fx2fw_takeover_report_t *rep)
{
    pinnacle_fx2fw_takeover_report_t dummy;
    pinnacle_fx2fw_takeover_opts_t defaults;
    if (!rep)
        rep = &dummy;
    memset(rep, 0, sizeof(*rep));
    if (!o) {
        pinnacle_fx2fw_takeover_defaults(&defaults);
        o = &defaults;
    }
    if (!c || !ram || !hio || !hio->get_descriptor || !img)
        return fail(rep, PINNACLE_FX2FW_ERR_ARG, "missing argument");
    if (o->board != 0 && o->board != 1)
        return fail(rep, PINNACLE_FX2FW_ERR_MODEL, "unknown board for this unit");
    if (o->image_board != PINNACLE_FX2FW_BOARD_UNKNOWN && o->image_board != o->board)
        return fail(rep, PINNACLE_FX2FW_ERR_MODEL, "the image is for the %s, this unit is a %s",
                    o->image_board ? "Deluxe" : "500/510/700/710", o->board ? "Deluxe" : "500/510/700/710");
    if (!img->used[0] || img->mem[0] != 0x02)
        return fail(rep, PINNACLE_FX2FW_ERR_ARG, "the image has no LJMP at 0000");
    if (pinnacle_fx2fw_desc_walk(img, NULL, 0) < 0)
        return fail(rep, PINNACLE_FX2FW_ERR_ARG, "the image has no descriptor block at 0060-01af");
    int renum = o->board == PINNACLE_FX2FW_BOARD_DELUXE;

    /* 1-2: who runs now */
    rep->stage = PINNACLE_FX2FW_STAGE_PROBE_BEFORE;
    pinnacle_fx2fw_drain(c, 20, 8);
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_probe(c, o->vendor_wait_ms, &rep->probe);
    if (e == PINNACLE_FX2FW_OK) {
        rep->ours_before = 1;
        if (!o->reload && !o->compare_only) {
            rep->probe_ok = 1;
            rep->stage = PINNACLE_FX2FW_STAGE_DONE;
            snprintf(rep->msg, sizeof(rep->msg), "our firmware already runs (nothing loaded)");
            return PINNACLE_FX2FW_OK;
        }
    } else if (e == PINNACLE_FX2FW_ERR_PROTO && rep->probe.ours_other) {
        /* another build of ours (its PROBE is not this host's protocol, e.g. fw 0.3's 23 bytes):
         * reloading ours over whatever of ours runs is a dev workflow that must work, so a reload
         * goes on (the GUID from its INFO block, unchanged since protocol 1.0); nothing else talks to it */
        rep->ours_before = rep->ours_other = 1;
        rep->other_fw_major = rep->probe.fw_major;
        rep->other_fw_minor = rep->probe.fw_minor;
        rep->other_proto_major = rep->probe.proto_major;
        rep->other_proto_minor = rep->probe.proto_minor;
        if (!o->reload && !o->compare_only)
            return fail(rep, PINNACLE_FX2FW_ERR_PROTO, "another build of our firmware runs (firmware %u.%u, protocol "
                        "%u.%u, %d-byte PROBE): this host does not speak it; load ours again with --reload",
                        rep->probe.fw_major, rep->probe.fw_minor, rep->probe.proto_major, rep->probe.proto_minor,
                        rep->probe.reply_len);
        pin_logf(PIN_LOG_WARN, "fx2fw: takeover: reloading over our firmware %u.%u (protocol %u.%u)\n",
                 rep->probe.fw_major, rep->probe.fw_minor, rep->probe.proto_major, rep->probe.proto_minor);
    } else if (e == PINNACLE_FX2FW_ERR_VENDOR) {
        rep->vendor_before = 1;
        rep->vendor_version = rep->probe.vendor_version;
    } else if (!(o->no_vendor_ok || renum)) {
        return fail(rep, e == PINNACLE_FX2FW_ERR_TIMEOUT ? PINNACLE_FX2FW_ERR_TIMEOUT : e,
                    "no firmware answers the f8 probe before the load (%s); not loading",
                    pinnacle_fx2fw_strerror(e));
    }
    memset(&rep->probe, 0, sizeof(rep->probe));
    rep->probe.vendor_version = rep->vendor_version;

    /* 2: the GUID (section 12 item 5): with the vendor firmware pinnacle_read_guid (op 80 03 08;
     * the Deluxe: its ID EEPROM through op 02); on a reload over
     * ours the GUID the running firmware's INFO block holds (no vendor firmware to ask). An all-zero
     * GUID is "none" (pinnacle_fx2fw_guid) and never stashed: a reload whose INFO has none is
     * refused unless the caller asked for no GUID, so a reload cannot silently lose it. */
    rep->stage = PINNACLE_FX2FW_STAGE_GUID;
    static const uint8_t zero8[8] = { 0 };
    if (o->read_guid && rep->ours_before) {
        uint8_t info[FX2FW_INFO_LEN];
        if (pinnacle_fx2fw_info(c, info) == PINNACLE_FX2FW_OK && !memcmp(info, FX2FW_INFO_MAGIC, 4) &&
            memcmp(info + FX2FW_INFO_OFF_GUID, zero8, 8) != 0) {
            memcpy(rep->guid, info + FX2FW_INFO_OFF_GUID, 8);
            rep->guid_ok = 1;
            rep->guid_src = PINNACLE_FX2FW_GUID_FROM_INFO;
        } else if (!o->compare_only) {
            return fail(rep, PINNACLE_FX2FW_ERR_REFUSED, "reload: the running firmware's info block holds no GUID "
                        "(it was loaded without one), and a reload cannot read it from the vendor firmware; not "
                        "loading. Replug (the vendor firmware comes back) and load again, or load with no GUID");
        }
    } else if (o->read_guid && rep->vendor_before && hio->read_guid) {
        if (hio->read_guid(hio->user, rep->guid) == 0 && memcmp(rep->guid, zero8, 8) != 0) {
            rep->guid_ok = 1;
            rep->guid_src = PINNACLE_FX2FW_GUID_FROM_VENDOR;
        } else {
            memset(rep->guid, 0, 8);
            if (o->require_guid && !o->compare_only)
                return fail(rep, PINNACLE_FX2FW_ERR_REFUSED, "the vendor firmware did not give the unit's GUID; not "
                            "loading (without it the FireWire side would publish a fallback GUID, which two "
                            "units on one bus would share). Replug the unit and try again");
            pin_logf(PIN_LOG_WARN, "fx2fw: takeover: the vendor firmware did not give a GUID; the info "
                     "block gets none\n");
        }
    }

    /* 3: patch from the live descriptors, compare */
    rep->stage = PINNACLE_FX2FW_STAGE_DESCRIPTORS;
    rep->high_speed = hio->high_speed ? hio->high_speed(hio->user) : -1;
    if (rep->high_speed < 0)
        rep->high_speed = 1;
    uint8_t dev[18], cfg[9];
    if (hio->get_descriptor(hio->user, 1, 0, 0, dev, 18) != 18)
        return fail(rep, PINNACLE_FX2FW_ERR_IO, "GET_DESCRIPTOR device failed; not loading");
    rep->live_pid = (uint16_t)(dev[10] | dev[11] << 8);
    if (rep->live_pid != o->pid)
        return fail(rep, PINNACLE_FX2FW_ERR_MODEL, "the device says PID %04x, the unit was opened as %04x",
                    rep->live_pid, o->pid);
    /* the high-speed configuration: current at high speed, the other-speed one at full speed */
    if (hio->get_descriptor(hio->user, rep->high_speed ? 2 : 7, 0, 0, cfg, 9) != 9)
        return fail(rep, PINNACLE_FX2FW_ERR_IO, "GET_DESCRIPTOR configuration failed; not loading");
    rep->hs_attr = cfg[7];
    rep->hs_power = cfg[8];
    uint8_t ea, ep;
    if (pinnacle_fx2fw_expected_power(o->pid, &ea, &ep) == 0 && (ea != rep->hs_attr || ep != rep->hs_power)) {
        rep->power_unexpected = 1;
        pin_logf(PIN_LOG_WARN, "fx2fw: takeover: HS bmAttributes/bMaxPower %02x/%02x, expected %02x/%02x for "
                 "%04x (the live values are used)\n", rep->hs_attr, rep->hs_power, ea, ep, o->pid);
    }
    pinnacle_fx2ram_image_t *work = pinnacle_fx2ram_image_new();
    if (!work)
        return fail(rep, PINNACLE_FX2FW_ERR_ARG, "out of memory");
    memcpy(work, img, sizeof(*work));
    pinnacle_fx2fw_patch(work, o->pid, rep->hs_attr, rep->hs_power);
    pinnacle_fx2fw_fill_info(work, (uint8_t)o->load_config, (uint8_t)o->load_alt, rep->guid_ok ? rep->guid : NULL,
                             o->pid);
    if (o->stamp_image_id) {
        uint8_t iid[PINNACLE_FX2FW_IMAGE_ID_LEN];
        pinnacle_fx2fw_image_id(img, iid);
        pinnacle_fx2fw_info_set_image_id(work, iid);
    }
    char why[200];
    e = pinnacle_fx2fw_desc_compare(work, hio->get_descriptor, hio->user, rep->high_speed, &rep->desc_bytes, why,
                                    sizeof(why));
    rep->desc_ok = e == PINNACLE_FX2FW_OK;
    if (e && !renum) {
        free(work);
        return fail(rep, e, "%s; not loading", why);
    }
    if (e)
        pin_logf(PIN_LOG_WARN, "fx2fw: takeover: %s (Deluxe: it re-enumerates, going on)\n", why);
    if (o->compare_only) {
        free(work);
        rep->stage = PINNACLE_FX2FW_STAGE_DONE;
        return e;
    }

    /* 4-5: hold, write, read back, release (the f8 check of pinnacle_fx2ram is ours below) */
    rep->stage = PINNACLE_FX2FW_STAGE_LOAD;
    int (*saved_version)(void *, uint8_t *) = ram->io.version;
    ram->io.version = NULL;
    pinnacle_fx2ram_err_t le = pinnacle_fx2ram_load(ram, work, -1, &rep->load);
    ram->io.version = saved_version;
    free(work);
    if (le != PINNACLE_FX2RAM_OK) {
        /* these fail before CPUCS is touched; anything else may have held / restarted the 8051 */
        rep->vendor_gone = !(le == PINNACLE_FX2RAM_ERR_BUSY || le == PINNACLE_FX2RAM_ERR_ARG ||
                             le == PINNACLE_FX2RAM_ERR_RANGE || le == PINNACLE_FX2RAM_ERR_PARSE);
        return fail(rep, PINNACLE_FX2FW_ERR_LOAD, "RAM load failed (%s)%s.", pinnacle_fx2ram_strerror(le),
                    ram->held ? ", the 8051 stays held in reset" : "");
    }
    rep->vendor_gone = 1;
    if (renum) {
        rep->reenumerating = 1;
        rep->stage = PINNACLE_FX2FW_STAGE_DONE;
        snprintf(rep->msg, sizeof(rep->msg), "loaded; the Deluxe firmware re-enumerates (~1.5 s): open the unit "
                 "again and probe");
        return PINNACLE_FX2FW_OK;
    }

    /* 6: known state on both sides, toggles reset */
    rep->stage = PINNACLE_FX2FW_STAGE_RESET_STATE;
    if (!o->skip_reset_state && hio->reset_state) {
        rep->reset_state_ok = hio->reset_state(hio->user, 1, o->want_alt) == 0;
        if (!rep->reset_state_ok)
            pin_logf(PIN_LOG_WARN, "fx2fw: takeover: SET_CONFIGURATION / SET_INTERFACE %d failed, probing "
                     "anyway\n", o->want_alt);
    }

    /* 7: drain the stale vendor reply, probe ours */
    rep->stage = PINNACLE_FX2FW_STAGE_PROBE_AFTER;
    rep->drained = pinnacle_fx2fw_drain(c, 50, 8);
    unsigned saved_to = c->timeout_ms;
    c->timeout_ms = 100;
    e = PINNACLE_FX2FW_ERR_TIMEOUT;
    for (unsigned t = 0; t < (o->probe_tries ? o->probe_tries : 1); t++) {
        if (t)
            hsleep(hio, o->probe_gap_ms);
        e = pinnacle_fx2fw_probe(c, 50, &rep->probe);
        if (e == PINNACLE_FX2FW_OK)
            break;
    }
    c->timeout_ms = saved_to;
    if (e != PINNACLE_FX2FW_OK)
        return fail(rep, e == PINNACLE_FX2FW_ERR_VENDOR ? PINNACLE_FX2FW_ERR_VENDOR : PINNACLE_FX2FW_ERR_TIMEOUT,
                    "loaded, but our firmware does not answer the probe (%s).", pinnacle_fx2fw_strerror(e));
    rep->probe_ok = 1;
    if (rep->probe.board != o->board) {
        rep->stage = PINNACLE_FX2FW_STAGE_DONE;
        return fail(rep, PINNACLE_FX2FW_ERR_MODEL, "our firmware answers as board %u, expected %d.",
                    rep->probe.board, o->board);
    }
    if (!o->skip_reset_state && hio->reset_state && rep->reset_state_ok && rep->probe.alt != o->want_alt)
        pin_logf(PIN_LOG_WARN, "fx2fw: takeover: the firmware reports alt %u, %d was set\n", rep->probe.alt,
                 o->want_alt);
    /* 8: PA3 high (the image's outputs off): the SET_CONFIGURATION above may never reach the
     * firmware (macOS answers it itself, fx2-own-firmware.md 15.2) */
    pinnacle_fx2fw_raise_pa3(c);
    rep->stage = PINNACLE_FX2FW_STAGE_DONE;
    return PINNACLE_FX2FW_OK;
}

/* ------------------------------------------------------------------ vendor restore */

void pinnacle_fx2fw_restore_defaults(pinnacle_fx2fw_restore_opts_t *o)
{
    memset(o, 0, sizeof(*o));
    o->vendor_wait_ms = 150;
}

static pinnacle_fx2fw_err_t rfail(pinnacle_fx2fw_restore_report_t *r, pinnacle_fx2fw_err_t e, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->msg, sizeof(r->msg), fmt, ap);
    va_end(ap);
    pin_logf(PIN_LOG_ERROR, "fx2fw: restore-vendor: %s\n", r->msg);
    return e;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_restore_vendor(pinnacle_fx2fw_t *c, pinnacle_fx2ram_t *ram,
                                                   const pinnacle_fx2ram_image_t *vendor,
                                                   const pinnacle_fx2fw_restore_opts_t *o,
                                                   pinnacle_fx2fw_restore_report_t *rep)
{
    pinnacle_fx2fw_restore_report_t dummy;
    pinnacle_fx2fw_restore_opts_t defaults;
    if (!rep)
        rep = &dummy;
    memset(rep, 0, sizeof(*rep));
    if (!o) {
        pinnacle_fx2fw_restore_defaults(&defaults);
        o = &defaults;
    }
    if (!c || !ram || !vendor)
        return rfail(rep, PINNACLE_FX2FW_ERR_ARG, "missing argument");
    /* the image: a vendor C2 EEPROM image for exactly this unit's PID (its descriptors carry the
     * PID; a 500 image on a 510 would enumerate as a 500): checked before anything is sent */
    if (!vendor->is_c2 || !vendor->has_cpucs || !vendor->used[0] || vendor->mem[0] != 0x02)
        return rfail(rep, PINNACLE_FX2FW_ERR_IMAGE, "not a C2 EEPROM image with code at 0000; nothing sent");
    if (vendor->pid != o->pid)
        return rfail(rep, PINNACLE_FX2FW_ERR_MODEL, "the image is for PID %04x, the unit is %04x; nothing sent",
                     vendor->pid, o->pid);

    /* 1: who runs now */
    pinnacle_fx2fw_drain(c, 20, 8);
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_probe(c, o->vendor_wait_ms, &rep->probe);
    if (e == PINNACLE_FX2FW_OK) {
        rep->ours_before = 1;
    } else if (e == PINNACLE_FX2FW_ERR_PROTO && rep->probe.ours_other) {
        rep->ours_before = rep->ours_other = 1;   /* another build of ours: not spoken to */
        pin_logf(PIN_LOG_WARN, "fx2fw: restore-vendor: another build of our firmware runs (%u.%u): no POWER_DOWN "
                 "first (the vendor's start-up switches the power off itself)\n", rep->probe.fw_major,
                 rep->probe.fw_minor);
    } else if (e == PINNACLE_FX2FW_ERR_VENDOR) {
        rep->vendor_before = 1;
    } else if (!o->force) {
        return rfail(rep, e == PINNACLE_FX2FW_ERR_PROTO ? e : PINNACLE_FX2FW_ERR_TIMEOUT,
                     "no firmware answers the f8 probe (%s); nothing done (force to write the vendor image anyway)",
                     pinnacle_fx2fw_strerror(e));
    }

    /* 2: ours: the board's state as from cold before the CPU stops. POWER_DOWN = the vendor
     * `0c 00` (outputs safe, IFCLK off, the rail off: FPGA cleared, analog chips unpowered);
     * I2CTL as the EEPROM boot loader leaves it (C2 config bit 0 = 400 kHz), because the vendor
     * firmware never writes it. */
    if (rep->ours_before && !rep->ours_other) {
        if (pinnacle_fx2fw_has_power(c)) {
            e = pinnacle_fx2fw_power_down(c, &rep->power);
            if (e) {
                if (e == PINNACLE_FX2FW_ERR_STATUS && c->last_status == FX2FW_ST_STATE)
                    return rfail(rep, e, "our firmware refused POWER_DOWN (a streaming alt or an FPGA load is "
                                 "active): select alt 0 / abort the load first; nothing written");
                return rfail(rep, e, "POWER_DOWN failed (%s); nothing written", pinnacle_fx2fw_strerror(e));
            }
            rep->powered_down = 1;
        }
        if (c->features >= 0 && (c->features & FX2FW_FEAT_I2C)) {
            uint8_t i2ctl = 0;
            if (pinnacle_fx2fw_i2c_speed(c, vendor->config & 0x01, &i2ctl) == PINNACLE_FX2FW_OK)
                rep->i2ctl_set = 1;
            else
                pin_logf(PIN_LOG_WARN, "fx2fw: restore-vendor: I2C speed not set (I2CTL stays as ours left it)\n");
        }
    }

    /* 3: hold, the vendor's C2 records, read back, release (pinnacle_fx2ram_load: a failed write or
     * read-back leaves the 8051 held). The caller follows the re-enumeration (the vendor's start-up
     * re-enumerates by itself) and probes f8 on the new handle. */
    pinnacle_fx2ram_err_t le = pinnacle_fx2ram_load(ram, vendor, -1, &rep->load);
    if (le != PINNACLE_FX2RAM_OK) {
        if (ram->held)
            return rfail(rep, PINNACLE_FX2FW_ERR_LOAD, "writing the vendor image failed (%s): the 8051 stays held. "
                         "Replug the unit (the vendor firmware boots from its EEPROM).", pinnacle_fx2ram_strerror(le));
        if (!rep->load.released)
            return rfail(rep, PINNACLE_FX2FW_ERR_LOAD, "the CPU could not be held (%s); nothing written%s",
                         pinnacle_fx2ram_strerror(le), rep->powered_down ? " (the power is off: fw-power up)" : "");
        return rfail(rep, PINNACLE_FX2FW_ERR_LOAD, "the vendor image was released, but %s", pinnacle_fx2ram_strerror(le));
    }
    c->board = PINNACLE_FX2FW_BOARD_UNKNOWN;
    c->variant = -1;
    c->features = -1;
    c->power = -1;
    c->ifc_known = c->ports_known = 0;
    return PINNACLE_FX2FW_OK;
}

/* ------------------------------------------------------------------ device glue */

#define EP1_OUT 0x01
#define EP1_IN  0x81
#define EP2_OUT 0x02

static int dev_out(void *user, const uint8_t *buf, int len, unsigned timeout_ms)
{
    pinnacle_device_t *dev = user;
    int n = 0;
    int rc = libusb_bulk_transfer(dev->handle, EP1_OUT, (uint8_t *)buf, len, &n, timeout_ms);
    return rc == 0 && n == len ? 0 : -1;
}

static int dev_in(void *user, uint8_t *buf, int cap, int *got, unsigned timeout_ms)
{
    pinnacle_device_t *dev = user;
    int n = 0;
    int rc = libusb_bulk_transfer(dev->handle, EP1_IN, buf, cap, &n, timeout_ms);
    *got = n;
    if (rc == LIBUSB_ERROR_TIMEOUT && n == 0)
        return 1;
    return rc == 0 ? 0 : -1;
}

static int dev_ep2(void *user, const uint8_t *buf, int len, unsigned timeout_ms)
{
    pinnacle_device_t *dev = user;
    int n = 0;
    int rc = libusb_bulk_transfer(dev->handle, EP2_OUT, (uint8_t *)buf, len, &n, timeout_ms);
    return rc == 0 && n == len ? 0 : -1;
}

void pinnacle_fx2fw_attach(pinnacle_fx2fw_t *c, pinnacle_device_t *dev)
{
    pinnacle_fx2fw_io_t io = { dev_out, dev_in, dev_ep2, dev };
    pinnacle_fx2fw_init(c, &io);
}

static int dev_getdesc(void *user, uint8_t type, uint8_t index, uint16_t langid, uint8_t *buf, int cap)
{
    pinnacle_device_t *dev = user;
    int rc = libusb_control_transfer(dev->handle, LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_STANDARD |
                                     LIBUSB_RECIPIENT_DEVICE, LIBUSB_REQUEST_GET_DESCRIPTOR,
                                     (uint16_t)(type << 8 | index), langid, buf, (uint16_t)cap, 1000);
    if (rc < 0)
        pin_logf(PIN_LOG_DEBUG, "fx2fw: GET_DESCRIPTOR %u/%u: %s\n", type, index, libusb_error_name(rc));
    return rc;
}

static int dev_high_speed(void *user)
{
    pinnacle_device_t *dev = user;
    int s = libusb_get_device_speed(libusb_get_device(dev->handle));
    if (s == LIBUSB_SPEED_UNKNOWN)
        return -1;
    return s >= LIBUSB_SPEED_HIGH;
}

static int dev_guid(void *user, uint8_t guid[8])
{
    pinnacle_device_t *dev = user;
    uint32_t hi = 0, lo = 0;
    if (pinnacle_read_guid(dev, &hi, &lo) != PINNACLE_OK)
        return -1;
    for (int i = 0; i < 4; i++) {
        guid[i] = (uint8_t)(hi >> (24 - 8 * i));
        guid[4 + i] = (uint8_t)(lo >> (24 - 8 * i));
    }
    return 0;
}

static int dev_reset_state(void *user, int config, int alt)
{
    pinnacle_device_t *dev = user;
    dev->fw_kind = 0; /* the firmware may have just been replaced */
    /* Linux refuses SET_CONFIGURATION while an interface is claimed (EBUSY), so release first */
    if (dev->interface_claimed) {
        libusb_release_interface(dev->handle, PINNACLE_INTERFACE_NUM);
        dev->interface_claimed = 0;
    }
    int rc = libusb_set_configuration(dev->handle, config);
    if (rc != 0)
        pin_logf(PIN_LOG_WARN, "fx2fw: SET_CONFIGURATION %d: %s\n", config, libusb_error_name(rc));
    int rc2 = libusb_claim_interface(dev->handle, PINNACLE_INTERFACE_NUM);
    if (rc2 != 0) {
        pin_logf(PIN_LOG_ERROR, "fx2fw: claiming the interface again: %s\n", libusb_error_name(rc2));
        return -1;
    }
    dev->interface_claimed = 1;
    int rc3 = libusb_set_interface_alt_setting(dev->handle, PINNACLE_INTERFACE_NUM, alt);
    if (rc3 != 0)
        pin_logf(PIN_LOG_WARN, "fx2fw: SET_INTERFACE %d: %s\n", alt, libusb_error_name(rc3));
    return rc == 0 && rc3 == 0 ? 0 : -1;
}

void pinnacle_fx2fw_host_io(pinnacle_fx2fw_host_io_t *hio, pinnacle_device_t *dev)
{
    memset(hio, 0, sizeof(*hio));
    hio->get_descriptor = dev_getdesc;
    hio->high_speed = dev_high_speed;
    hio->read_guid = dev_guid;
    hio->reset_state = dev_reset_state;
    hio->user = dev;
}
