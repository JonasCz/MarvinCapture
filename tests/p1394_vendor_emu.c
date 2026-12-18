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

#include "p1394_vendor_emu.h"

#include <string.h>

#define CAMERA 0xffc0u

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put32be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static uint32_t get32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void out(p1394_vendor_emu_t *e, const uint8_t *p, size_t n)
{
    if (e->in_len + n <= sizeof(e->in)) {
        memcpy(e->in + e->in_len, p, n);
        e->in_len += n;
    }
}

static void out2(p1394_vendor_emu_t *e, uint32_t h, uint32_t v)
{
    uint8_t b[8];
    put32(b, h);
    put32(b + 4, v);
    out(e, b, 8);
}

/* type 9: a DMA write of n bytes at ram */
static void out9(p1394_vendor_emu_t *e, uint16_t ram, const uint8_t *d, unsigned n)
{
    uint8_t h[4];
    put32(h, (9u << 28) | (n << 16) | ram);
    out(e, h, 4);
    out(e, d, n);
}

/* the camera's CSR space */
static uint32_t csr[0x400];   /* 0xf0000400 + 4 i ... only the few used */
static uint32_t camera_read(uint32_t off)
{
    static const uint32_t rom[] = {
        0x04040000, 0x31333934, 0xf000a002, 0x00008500, 0x12345678,  /* bus info block */
        0x00030000, 0x03000085, 0x81000003, 0x17000123,              /* root dir: vendor, leaf, model */
        0x00000000,                                                  /* (unused) */
        0x00040000, 0x00000000, 0x00000000, 0x43616e6f, 0x6e000000,  /* leaf "Canon" */
    };
    if (off >= 0xf0000400u && off < 0xf0000400u + sizeof(rom))
        return rom[(off - 0xf0000400u) / 4];
    if (off >= 0xf0000900u && off < 0xf0000a00u)
        return csr[(off - 0xf0000900u) / 4];
    return 0;
}

static void ar_response(p1394_vendor_emu_t *e, unsigned tl, unsigned tcode, uint16_t src, const uint32_t *hdr,
                        const uint8_t *data, unsigned dlen)
{
    uint8_t d[64];
    unsigned n = 0;
    put32(d, (tl << 10) | (tcode << 4)); n += 4;
    put32(d + n, (uint32_t)src << 16); n += 4;
    put32(d + n, 0); n += 4;
    if (hdr) {
        put32(d + n, hdr[3]);
        n += 4;
    }
    memcpy(d + n, data, dlen);
    n += dlen;
    put32(d + n, 0x11u << 16);
    n += 4;
    out9(e, 0x5000, d, n);
}

static void fcp_response(p1394_vendor_emu_t *e, const uint8_t *cmd, unsigned len)
{
    static unsigned tl = 10;
    uint8_t d[16 + 128 + 4];
    put32(d, (tl << 10) | (1u << 4));
    tl = tl >= 60 ? 10 : tl + 1;
    put32(d + 4, (CAMERA << 16) | 0xffffu);
    put32(d + 8, 0xf0000d00u);
    put32(d + 12, len << 16);
    memcpy(d + 16, cmd, len);
    d[16] = cmd[0] == 0x00 ? 0x09 : 0x0c;       /* ACCEPTED / STABLE */
    unsigned padded = (len + 3) & ~3u;
    memset(d + 16 + len, 0, padded - len);
    put32(d + 16 + padded, 0x12u << 16);         /* our link acked it pending: a response is owed */
    out9(e, 0x3000, d, 16 + padded + 4);
}

static void at_run(p1394_vendor_emu_t *e)
{
    uint32_t cmdptr = e->regs[0x18c / 4];
    unsigned z = cmdptr & 0xf;
    uint16_t slot = (uint16_t)(cmdptr & 0xfff0u);
    if (slot + 0x40 > sizeof(e->ram))
        return;
    const uint8_t *b = e->ram + slot;
    uint32_t hdr[4] = { get32(b + 16), get32(b + 20), get32(b + 24), get32(b + 28) };
    const uint8_t *pay = e->ram + slot + 0x30;
    unsigned tcode = (hdr[0] >> 4) & 0xf, tl = (hdr[0] >> 10) & 0x3f;
    uint16_t dest = (uint16_t)(hdr[1] >> 16);
    unsigned evt = 0x11;
    e->at_packets++;

    if (tcode == 4) {
        evt = 0x12;
    } else if (tcode == 9) {
        evt = 0x12;
    }
    uint8_t st[4];
    put32(st, (0x8400u | evt) << 16);
    out9(e, (uint16_t)(slot + (z == 2 ? 0x0c : 0x2c)), st, 4);

    if (dest != CAMERA)
        return;
    if (tcode == 4) {
        uint8_t v[4];
        put32be(v, camera_read(hdr[2]));
        ar_response(e, tl, 6, dest, NULL, v, 4);
    } else if (tcode == 9 && hdr[2] >= 0xf0000900u && hdr[2] < 0xf0000a00u) {
        uint32_t *reg = &csr[(hdr[2] - 0xf0000900u) / 4];
        uint32_t arg = get32be(pay), data = get32be(pay + 4), old = *reg;
        if (old == arg)
            *reg = data;
        uint8_t v[4];
        put32be(v, old);
        uint32_t rh[4] = { 0, 0, 0, (4u << 16) | 2u };
        ar_response(e, tl, 0xb, dest, rh, v, 4);
    } else if ((tcode == 0 || tcode == 1) && hdr[2] == 0xf0000b00u) {
        uint8_t q[4];
        if (tcode == 0) {
            put32(q, hdr[3]);
            fcp_response(e, q, 4);
        } else {
            fcp_response(e, pay, hdr[3] >> 16);
        }
    }
}

static void reg_write(p1394_vendor_emu_t *e, uint16_t off, uint32_t v)
{
    if (off < sizeof(e->regs) / 4 * 4)
        e->regs[off / 4] = v;
    if (off == 0x0ec) {
        unsigned reg = (v >> 8) & 0xf;
        if (v & 0x4000u) {
            e->phy[reg] = (uint8_t)v;
            if (reg == 1 && (v & 0x40)) {
                e->gen = (e->gen + 1) & 0xff;
                e->int_bus_reset = 1;
                if (v & 0x80)
                    e->root = 1;
            }
        }
    } else if (off == 0x084 && (v & 0x20000u)) {
        e->int_bus_reset = 0;
    } else if (off == 0x180 && (v & 0x8000u)) {
        at_run(e);
    }
}

static uint32_t reg_read(p1394_vendor_emu_t *e, uint16_t off)
{
    e->reg_reads++;
    switch (off) {
    case 0x0e8: return 0x80000000u | (e->root ? 0x40000000u : 0) | 1u;
    case 0x068: return (e->gen << 16) | (5u << 2);
    case 0x0ec: {
        unsigned reg = (e->regs[0x0ec / 4] >> 8) & 0xf;
        return 0x80000000u | (reg << 24) | ((uint32_t)e->phy[reg] << 16);
    }
    case 0x080: return e->int_bus_reset ? 0x20000u : 0;
    }
    return off < sizeof(e->regs) / 4 * 4 ? e->regs[off / 4] : 0;
}

void emu_init(p1394_vendor_emu_t *e)
{
    memset(e, 0, sizeof(*e));
    memset(csr, 0, sizeof(csr));
    csr[0] = 0x80ff003fu;                         /* oMPR */
    csr[1] = 0x803f0000u | (63u << 16);           /* oPCR[0]: online, channel 63 */
    e->phy[1] = 0x3f;
    e->phy[4] = 0x80;
    e->hash = 0xcbf29ce484222325ull;
}

void emu_write(p1394_vendor_emu_t *e, const uint8_t *msg, size_t len)
{
    e->writes++;
    e->bytes += len;
    for (size_t i = 0; i < len; i++) {
        e->hash ^= msg[i];
        e->hash *= 0x100000001b3ull;
    }
    size_t o = 0;
    while (o + 8 <= len) {
        uint32_t h = get32(msg + o), v = get32(msg + o + 4);
        unsigned type = h >> 28;
        if (type == 8) {
            unsigned n = (h >> 16) & 0x7ff;
            uint16_t addr = (uint16_t)h;
            if ((size_t)addr + n <= sizeof(e->ram) && o + 4 + n <= len)
                memcpy(e->ram + addr, msg + o + 4, n);
            o += 4 + n;
            continue;
        }
        if (type == 2)
            reg_write(e, (uint16_t)(h & 0xffff), v);
        else if (type == 3)
            out2(e, (3u << 28) | (h & 0xfffff), reg_read(e, (uint16_t)(h & 0xffff)));
        else if (type == 5)
            out2(e, (5u << 28) | (h & 0xff), 0x81);
        o += 8;
    }
}

size_t emu_read(p1394_vendor_emu_t *e, uint8_t *buf, size_t cap)
{
    /* whole messages only: p1394_pump() does not keep a cut-off tail */
    size_t o = 0;
    while (o + 4 <= e->in_len) {
        uint32_t h = get32(e->in + o);
        size_t n = (h >> 28) == 9 ? 4 + ((h >> 16) & 0x7ff) : 8;
        if (o + n > cap)
            break;
        o += n;
    }
    memcpy(buf, e->in, o);
    memmove(e->in, e->in + o, e->in_len - o);
    e->in_len -= o;
    return o;
}
