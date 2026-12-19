/* Pinnacle Studio 500-USB open driver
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

/* pin_itrec: the dvout OUT record writer run through the C model of the FPGA's IT engine (DV PAL / NTSC
 * and HDV streams bit-exact on the wire, forced gaps -> underrun empties with the right DBC, debt repaid by
 * skipping host empties so later data packets go out in the planned cycle, zero-length mode, debt off),
 * chunk alternation and pads, framing errors, the CIP helpers, the status decoder and the drain parser
 * (pads, partial records, pop-count gaps). */

#include "pin_itrec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)
#define CHECKEQ(a, b, msg)                                                                   \
    do {                                                                                     \
        unsigned long long _a = (unsigned long long)(a), _b = (unsigned long long)(b);       \
        if (_a != _b) {                                                                      \
            printf("FAIL %s:%d: %s: %llu != %llu\n", __FILE__, __LINE__, msg, _a, _b);       \
            g_failures++;                                                                    \
        }                                                                                    \
    } while (0)

/* ------------------------------------------------------------------ host packet streams */

enum { FMT_PAL, FMT_NTSC, FMT_HDV };

typedef struct {
    unsigned len;
    uint8_t d[PIN_ITREC_MAX_PACKET];
} pkt_t;

/* Builds n packets of one format as a camcorder sends them (DV: 488-byte data packets spread among
 * 8-byte empty ones with the 61883-2 cadence; HDV: 0..3 source packets per cycle). The payload's first
 * bytes carry the packet index, so the wire check is bit-exact and ordered. */
static pkt_t *make_stream(int fmt, unsigned n, uint8_t dbc0)
{
    pkt_t *p = (pkt_t *)calloc(n, sizeof *p);
    unsigned dbc = dbc0, k;
    for (k = 0; k < n; k++) {
        uint8_t *d = p[k].d;
        int data;
        unsigned src = 0, i;
        if (fmt == FMT_PAL) {
            data = (k % 16u) != 15u;                     /* 300 of 320 */
        } else if (fmt == FMT_NTSC) {
            data = ((unsigned long)k * 3750u) / 4004u != ((unsigned long)(k + 1) * 3750u) / 4004u;
        } else {
            src = (k * 7u + 3u) % 4u;                    /* 0..3 source packets */
            data = src != 0;
        }
        d[0] = 0x05;                                     /* SID */
        if (fmt == FMT_HDV) {
            d[1] = 6; d[2] = 0xc4; d[3] = (uint8_t)dbc;
            d[4] = 0xa0; d[5] = 0; d[6] = 0; d[7] = 0;
            p[k].len = 8u + 192u * src;
            dbc += 8u * src;
        } else {
            d[1] = 0x78; d[2] = 0; d[3] = (uint8_t)dbc;
            d[4] = 0x80; d[5] = fmt == FMT_PAL ? 0x80 : 0x00;
            d[6] = 0xff; d[7] = 0xff;
            if (data && (k % 320u) == 0) { d[6] = (uint8_t)(((k + 3u) & 0xfu) << 4); d[7] = 0; }
            p[k].len = data ? 488u : 8u;
            if (data) dbc++;
        }
        for (i = 8; i < p[k].len; i++) d[i] = (uint8_t)(i * 13u + k);
        if (p[k].len > 8) {
            d[8] = (uint8_t)k; d[9] = (uint8_t)(k >> 8); d[10] = (uint8_t)(k >> 16);
        }
    }
    return p;
}

/* ------------------------------------------------------------------ writer -> model harness */

typedef struct {
    int ep;
    uint8_t *d;
    size_t len;
} chunk_t;

typedef struct {
    chunk_t *c;
    size_t n, cap;
} chunks_t;

static void on_chunk(void *user, int ep, const uint8_t *data, size_t len)
{
    chunks_t *cs = (chunks_t *)user;
    if (cs->n == cs->cap) {
        cs->cap = cs->cap ? cs->cap * 2 : 64;
        cs->c = (chunk_t *)realloc(cs->c, cs->cap * sizeof *cs->c);
    }
    cs->c[cs->n].ep = ep;
    cs->c[cs->n].d = (uint8_t *)malloc(len);
    memcpy(cs->c[cs->n].d, data, len);
    cs->c[cs->n].len = len;
    cs->n++;
}

static void chunks_free(chunks_t *cs)
{
    size_t i;
    for (i = 0; i < cs->n; i++) free(cs->c[i].d);
    free(cs->c);
    memset(cs, 0, sizeof *cs);
}

typedef struct {
    int fmt;
    unsigned n;              /* host packets */
    uint8_t control;         /* reg 60 */
    int chunk_packets;
    long stall_from, stall_to;   /* no OUT transfers delivered in these cycles */
    int fetch_ahead;
    int zero_len;
    uint8_t wb_event;        /* model knobs: the writebacks' event code (0 = ack_complete) */
    int no_status;           /* the FW3226 writes no IT status */
} run_cfg_t;

typedef struct {
    pin_itrec_wire_t *w;
    long n;
    pin_itrec_status_t st;
    long host_last_cycle;    /* cycle (relative) the last host packet went out in */
    long underruns_total;
} run_res_t;

/* Writes template + packets + flush, then runs cycles; the OUT transfers are delivered while the model
 * holds less than 8 KB queued (FX2 4 KB + one transfer), except inside the stall window. */
static void run_stream(const run_cfg_t *rc, const pkt_t *p, run_res_t *res)
{
    pin_itrec_config_t wc;
    pin_itrec_writer_t w;
    pin_itrec_model_config_t mc;
    pin_itrec_model_t *m;
    chunks_t cs = { 0 };
    uint8_t tpl[8], regs[PIN_ITREC_STATUS_BYTES];
    size_t next = 0;
    long cyc, maxc;
    unsigned k;

    pin_itrec_config_default(&wc);
    wc.chunk_packets = rc->chunk_packets;
    wc.single_ep = (rc->control & PIN_ITREC_CTRL_EP2_ONLY) != 0;
    wc.on_chunk = on_chunk;
    wc.user = &cs;
    CHECK(pin_itrec_init(&w, &wc) == 0, "writer init");
    CHECK(pin_itrec_cip_template(p[0].d, p[0].len, tpl) == 0, "template");
    CHECK(pin_itrec_add_template(&w, tpl) == 0, "add template");
    for (k = 0; k < rc->n; k++) CHECK(pin_itrec_add_packet(&w, p[k].d, p[k].len) == 0, "add packet");
    CHECK(pin_itrec_flush(&w) == 0, "flush");
    CHECKEQ(pin_itrec_pending(&w), 0, "flushed");
    pin_itrec_free(&w);

    memset(&mc, 0, sizeof mc);
    mc.chunk_packets = rc->chunk_packets;
    mc.fetch_ahead = rc->fetch_ahead;
    mc.control = rc->control;
    mc.start_cycle = 1000;
    mc.wb_event = rc->wb_event;
    mc.no_status = rc->no_status;
    m = pin_itrec_model_new(&mc);
    CHECK(m != NULL, "model");

    maxc = (long)rc->n * 2 + 4000;
    res->w = (pin_itrec_wire_t *)calloc((size_t)maxc, sizeof *res->w);
    res->n = 0;
    res->host_last_cycle = -1;
    res->underruns_total = 0;
    for (cyc = 0; cyc < maxc; cyc++) {
        int stalled = cyc >= rc->stall_from && cyc < rc->stall_to;
        while (!stalled && next < cs.n && pin_itrec_model_queued(m) < 8192) {
            CHECK(pin_itrec_model_feed(m, cs.c[next].ep, cs.c[next].d, cs.c[next].len) == 0, "feed");
            next++;
        }
        pin_itrec_model_cycle(m, &res->w[res->n]);
        if (res->w[res->n].host_index == (long)rc->n - 1) res->host_last_cycle = cyc;
        res->n++;
        if (res->host_last_cycle >= 0 && cyc > res->host_last_cycle + 50) break;
    }
    pin_itrec_model_regs(m, regs);
    CHECK(pin_itrec_status_decode(&res->st, regs, sizeof regs) == 0, "decode");
    pin_itrec_model_free(m);
    chunks_free(&cs);
}

/* DBC continuity over the whole wire stream (61883-1: each packet's DBC = previous + its data blocks;
 * an empty packet carries the next DBC), and every host data packet out exactly once, in order. */
static void check_wire(const char *name, const run_cfg_t *rc, const pkt_t *p, const run_res_t *r)
{
    long i, expect_host = 0;
    int have = 0;
    uint8_t next = 0;
    char msg[160];
    for (i = 0; i < r->n; i++) {
        const pin_itrec_wire_t *x = &r->w[i];
        if (x->host_index >= 0) {
            /* skipped host packets must be empty ones */
            while (expect_host < x->host_index) {
                snprintf(msg, sizeof msg, "%s: host packet %ld skipped but not empty", name, expect_host);
                CHECK(p[expect_host].len == 8, msg);
                expect_host++;
            }
            snprintf(msg, sizeof msg, "%s: wire %ld = host %ld bit-exact", name, i, x->host_index);
            CHECK(x->len == p[x->host_index].len && memcmp(x->data, p[x->host_index].d, x->len) == 0, msg);
            expect_host = x->host_index + 1;
        }
        if (x->len >= 8) {
            uint8_t nd;
            if (have) {
                snprintf(msg, sizeof msg, "%s: DBC continuity at wire %ld", name, i);
                CHECKEQ(x->data[3], next, msg);
            }
            CHECK(pin_itrec_cip_next_dbc(x->data, x->len, &nd) == 0, "next dbc");
            next = nd;
            have = 1;
        } else {
            snprintf(msg, sizeof msg, "%s: zero-length only as an underrun in zero-length mode", name);
            CHECK(x->underrun && rc->zero_len, msg);
        }
    }
    snprintf(msg, sizeof msg, "%s: all host packets went out", name);
    CHECKEQ(expect_host, rc->n, msg);
}

/* nblank empty packets (the DBC of the first data packet), then a stream of n: what fw-dv-out sends
 * for a deck that is stopped before PLAY, so the ring pre-fills with empties only (review B1: 341 of
 * them fit, more than an 8-bit counter holds). */
static pkt_t *make_stream_blank(int fmt, unsigned nblank, unsigned n, uint8_t dbc0)
{
    pkt_t *d = make_stream(fmt, n, dbc0);
    pkt_t *p = (pkt_t *)calloc(nblank + n, sizeof *p);
    unsigned k;
    for (k = 0; k < nblank; k++) {
        memcpy(p[k].d, d[0].d, 8);
        p[k].d[6] = p[k].d[7] = fmt == FMT_HDV ? 0x00 : 0xff;
        p[k].len = 8;
    }
    memcpy(p + nblank, d, n * sizeof *p);
    free(d);
    return p;
}

static void roundtrip_p(const char *name, int fmt, pkt_t *p, unsigned n, int chunk, int fa, uint8_t ctl);

static void test_roundtrip(const char *name, int fmt, unsigned n, int chunk, int fa, uint8_t ctl)
{
    roundtrip_p(name, fmt, make_stream(fmt, n, 0xf0), n, chunk, fa, ctl);
}

static void roundtrip_p(const char *name, int fmt, pkt_t *p, unsigned n, int chunk, int fa, uint8_t ctl)
{
    run_cfg_t rc = { fmt, n, ctl, chunk, -1, -1, fa, 0, 0, 0 };
    run_res_t r;
    long i;
    unsigned data = 0, empt = 0, k;
    char msg[160];
    run_stream(&rc, p, &r);
    check_wire(name, &rc, p, &r);
    for (k = 0; k < n; k++) {
        if (p[k].len > 8) data++; else empt++;
    }
    /* no underrun: wire packet i is host packet i, in the cycle the host planned */
    for (i = 0; i < (long)n && i < r.n; i++) {
        snprintf(msg, sizeof msg, "%s: cycle %ld carries host packet %ld", name, i, i);
        CHECKEQ(r.w[i].host_index, i, msg);
        CHECKEQ(r.w[i].cycle, 1000u + (unsigned)i, "cycle number");
    }
    CHECKEQ(r.st.underruns, r.n - (long)n + fa, "underruns only after the end (+ the blocks assigned ahead)");
    CHECKEQ(r.st.data_packets, data, "data packets");
    (void)empt;                        /* 6a-6b read 0 in the image */
    CHECKEQ(r.st.skipped, 0, "nothing skipped");
    CHECK(r.st.on && r.st.playing && r.st.template_ok && !r.st.framing_error, "status flags");
    CHECKEQ(r.st.ring_free_quadlets, 1024, "ring empty at the end");
    CHECK(pin_itrec_wb_is_cycle(r.st.first_wb, 1000), "the first host packet's writeback (76-78) = the start cycle");
    CHECKEQ(r.st.wb_errors, 0, "no writeback with a bad event code");
    CHECK(r.st.in_flight <= (unsigned)fa + 1, "blocks in flight (81) at most the fetch depth + 1");
    /* the underrun empties after the end continue the DBC (check_wire) and use the template */
    if (r.n > (long)n) {
        const pin_itrec_wire_t *u = &r.w[n];
        uint8_t tpl[8];
        pin_itrec_cip_template(p[0].d, p[0].len, tpl);
        CHECK(u->underrun && u->len == 8, "underrun after the end");
        CHECK(memcmp(u->data, tpl, 3) == 0 && memcmp(u->data + 4, tpl + 4, 4) == 0, "template bytes");
    }
    free(r.w);
    free(p);
}

static void test_gap(const char *name, int fmt, uint8_t ctl, int zero_len)
{
    unsigned n = 6000;
    run_cfg_t rc = { fmt, n, ctl, 32, 1500, fmt == FMT_HDV ? 1700 : 1620, 2, zero_len, 0, 0 };
    pkt_t *p = make_stream(fmt, n, 0x10);
    run_res_t r;
    long i, under = 0, first_under = -1, last_under = -1, late = 0, settle = -1;
    char msg[160];
    run_stream(&rc, p, &r);
    check_wire(name, &rc, p, &r);
    for (i = 0; i < r.n && r.w[i].host_index != (long)n - 1; i++) {
        if (r.w[i].underrun) {
            under++;
            if (first_under < 0) first_under = i;
            last_under = i;
            if (zero_len) CHECKEQ(r.w[i].len, 0, "zero-length underrun");
            else CHECKEQ(r.w[i].len, 8, "template underrun");
        }
    }
    snprintf(msg, sizeof msg, "%s: the stall made underruns (%ld, first at %ld)", name, under, first_under);
    CHECK(under > 0 && first_under > 1500, msg);
    for (; i < r.n && r.w[i].underrun; i++) {}
    /* after the gap: with repay on, the debt is repaid by skipping host empties; every data packet after
     * that goes out in the cycle the host planned (host index), with repay off it stays late */
    for (i = last_under + 1; i < r.n; i++) {
        const pin_itrec_wire_t *x = &r.w[i];
        if (x->host_index < 0 || x->len <= 8) continue;
        if ((long)x->cycle - 1000 != x->host_index) {
            late++;
            settle = i;
        }
    }
    printf("%s: %ld underruns (cycles %ld-%ld), skipped %u, data packets late %ld, last late at wire %ld\n", name,
           under, first_under, last_under, (unsigned)r.st.skipped, late, settle);
    if (ctl & PIN_ITREC_CTRL_REPAY) {
        long rest = 0;
        snprintf(msg, sizeof msg, "%s: debt repaid (skipped = underruns during the stream)", name);
        CHECKEQ(r.st.skipped, under, msg);
        /* one empty is skipped per host empty at the head: the repay takes about (cycles per empty) x
         * underruns (PAL 16, NTSC ~16, HDV fewer); after that every data packet is on its planned cycle */
        for (i = last_under + 1; i < r.n; i++)
            if (r.w[i].host_index >= 0 && r.w[i].len > 8 && (long)r.w[i].cycle - 1000 != r.w[i].host_index &&
                i > last_under + 20 * under + 100)
                rest++;
        snprintf(msg, sizeof msg, "%s: data packets on their planned cycle after repay (underruns %ld, late %ld, "
                 "last late at %ld, gap end %ld)", name, under, late, settle, last_under);
        CHECKEQ(rest, 0, msg);
        CHECK(settle < 0 || settle < r.n - 1000, msg);
    } else {
        CHECKEQ(r.st.skipped, 0, "no repay: nothing skipped");
        snprintf(msg, sizeof msg, "%s: no repay: data packets stay late", name);
        CHECK(late > 0, msg);
        for (i = last_under + 1; i < r.n; i++)
            if (r.w[i].host_index >= 0) {
                CHECKEQ((long)r.w[i].cycle - 1000 - r.w[i].host_index, under, "late by the underruns");
                break;
            }
    }
    free(r.w);
    free(p);
}

/* ------------------------------------------------------------------ CIP helpers, writer details */

static void test_cip(void)
{
    uint8_t dv[488] = { 0x05, 0x78, 0x00, 0xfe, 0x80, 0x80, 0x30, 0x00 };
    uint8_t hdv[8 + 576] = { 0x05, 0x06, 0xc4, 0xf8, 0xa0, 0x00, 0x00, 0x00 };
    uint8_t e[8] = { 0x05, 0x78, 0x00, 0x12, 0x80, 0x80, 0xff, 0xff };
    uint8_t big[8 + 1016] = { 0x05, 0x00, 0x00, 0x07, 0x80, 0x00, 0xff, 0xff };
    uint8_t nd = 0, t[8];
    CHECK(pin_itrec_cip_next_dbc(dv, 488, &nd) == 0 && nd == 0xff, "DV next DBC +1");
    CHECK(pin_itrec_cip_next_dbc(hdv, 8 + 576, &nd) == 0 && nd == (uint8_t)(0xf8 + 24), "HDV next DBC +24, wraps");
    CHECK(pin_itrec_cip_next_dbc(hdv, 8 + 192, &nd) == 0 && nd == 0x00, "HDV +8");
    CHECK(pin_itrec_cip_next_dbc(e, 8, &nd) == 0 && nd == 0x12, "empty: own DBC");
    CHECK(pin_itrec_cip_next_dbc(big, sizeof big, &nd) == 0 && nd == 0x07, "DBS 0 = 256 quadlets: 1016 bytes is 0 blocks");
    CHECK(pin_itrec_cip_next_dbc(dv, 6, &nd) == -1, "short");
    CHECK(pin_itrec_cip_next_dbc(dv, 490, &nd) == -1, "not a multiple of 4");
    CHECK(pin_itrec_cip_template(dv, 488, t) == 0 && t[3] == 0xff && t[6] == 0xff && t[7] == 0xff && t[1] == 0x78 &&
          t[5] == 0x80, "DV template: next DBC, SYT ffff, FDF kept");
    CHECK(pin_itrec_cip_template(hdv, 8 + 192, t) == 0 && t[3] == 0x00 && t[4] == 0xa0 && t[6] == 0 && t[7] == 0,
          "HDV template keeps quadlet 1");
}

static void test_writer_chunks(void)
{
    pin_itrec_config_t wc;
    pin_itrec_writer_t w;
    chunks_t cs = { 0 };
    uint8_t pkt[488] = { 0x05, 0x78, 0x00, 0x41, 0x80, 0x80, 0xff, 0xff };
    size_t i;
    int r;
    pin_itrec_config_default(&wc);
    wc.chunk_packets = 2;
    wc.on_chunk = on_chunk;
    wc.user = &cs;
    CHECK(pin_itrec_init(&w, &wc) == 0, "init");
    for (i = 0; i < 20; i++) pin_itrec_add_packet(&w, pkt, sizeof pkt);
    CHECKEQ(cs.n, (20 * 493) / 1024, "whole chunks only");
    for (i = 0; i < cs.n; i++) CHECKEQ(cs.c[i].ep, (i & 1) ? 0x06 : 0x02, "alternation");
    for (i = 0; i < cs.n; i++) CHECKEQ(cs.c[i].len, 1024, "chunk length");
    /* the first record's header */
    CHECK(cs.c[0].d[0] == 0xA5 && cs.c[0].d[1] == 0x42 && cs.c[0].d[2] == 0 && cs.c[0].d[3] == (488 & 0xff) &&
          cs.c[0].d[4] == (0x10 | (488 >> 8)), "record header: magic, flags = next DBC, seq, len/tag");
    CHECKEQ(cs.c[0].d[5 + 488 + 2], 1, "seq8 of the second record");
    pin_itrec_flush(&w);
    CHECKEQ(pin_itrec_pending(&w), 0, "flush to the boundary");
    /* every remainder of a chunk pads out (r < 5 runs into the next packet) */
    for (r = 1; r <= 1019; r += 1) {
        pin_itrec_reset(&w);
        chunks_free(&cs);
        pin_itrec_add_raw(&w, 0, 0, NULL, (size_t)(1024 - r - 5));
        CHECKEQ(pin_itrec_pending(&w), 1024 - r, "remainder");
        CHECK(pin_itrec_flush(&w) == 0 && pin_itrec_pending(&w) == 0, "pad any remainder");
    }
    /* zero-length packet: flags = the previous next DBC */
    pin_itrec_reset(&w);
    chunks_free(&cs);
    pin_itrec_add_packet(&w, pkt, sizeof pkt);
    CHECK(pin_itrec_add_packet(&w, NULL, 0) == 0, "zero-length packet");
    CHECKEQ(w.buf[493 + 1], 0x42, "zero-length flags = previous next DBC");
    CHECK(pin_itrec_add_packet(&w, pkt, 6) == -1, "bad length refused");
    CHECK(pin_itrec_add_packet(&w, pkt, 1028) == -1, "too long refused");
    /* single EP */
    pin_itrec_free(&w);
    chunks_free(&cs);
    wc.single_ep = 1;
    pin_itrec_init(&w, &wc);
    for (i = 0; i < 20; i++) pin_itrec_add_packet(&w, pkt, sizeof pkt);
    pin_itrec_flush(&w);
    for (i = 0; i < cs.n; i++) CHECKEQ(cs.c[i].ep, 0x02, "single EP");
    pin_itrec_free(&w);
    chunks_free(&cs);
}

static void framing_case(const char *name, int code, void (*make)(pin_itrec_writer_t *))
{
    pin_itrec_config_t wc;
    pin_itrec_writer_t w;
    pin_itrec_model_config_t mc;
    pin_itrec_model_t *m;
    chunks_t cs = { 0 };
    uint8_t regs[PIN_ITREC_STATUS_BYTES];
    pin_itrec_status_t st;
    size_t i;
    char msg[120];
    pin_itrec_config_default(&wc);
    wc.on_chunk = on_chunk;
    wc.user = &cs;
    pin_itrec_init(&w, &wc);
    make(&w);
    pin_itrec_flush(&w);
    memset(&mc, 0, sizeof mc);
    mc.control = PIN_ITREC_CTRL_ON;
    m = pin_itrec_model_new(&mc);
    for (i = 0; i < cs.n; i++) pin_itrec_model_feed(m, cs.c[i].ep, cs.c[i].d, cs.c[i].len);
    pin_itrec_model_regs(m, regs);
    pin_itrec_status_decode(&st, regs, sizeof regs);
    snprintf(msg, sizeof msg, "%s: framing error code", name);
    CHECK(st.framing_error, msg);
    CHECKEQ(st.err_code, code, msg);
    pin_itrec_model_free(m);
    pin_itrec_free(&w);
    chunks_free(&cs);
}

static const uint8_t g_pkt[8] = { 0x05, 0x78, 0x00, 0x00, 0x80, 0x80, 0xff, 0xff };
static void mk_seq(pin_itrec_writer_t *w) { pin_itrec_add_packet(w, g_pkt, 8); w->seq++; pin_itrec_add_packet(w, g_pkt, 8); }
static void mk_len(pin_itrec_writer_t *w) { uint8_t b[6] = { 0 }; pin_itrec_add_raw(w, 1, 0, b, 6); }
static void mk_len2(pin_itrec_writer_t *w) { static uint8_t b[1028]; pin_itrec_add_raw(w, 1, 0, b, 1028); }
static void mk_magic(pin_itrec_writer_t *w)
{
    pin_itrec_add_packet(w, g_pkt, 8);
    w->buf[w->len] = 0x5a;            /* the next record's magic byte */
    w->buf[w->len + 1] = 0;
    w->len += 1;
}

static void test_framing(void)
{
    framing_case("seq", PIN_ITREC_ERR_SEQ, mk_seq);
    framing_case("length 6", PIN_ITREC_ERR_LEN, mk_len);
    framing_case("length 1028", PIN_ITREC_ERR_LEN, mk_len2);
    framing_case("magic", PIN_ITREC_ERR_MAGIC, mk_magic);
}

static void test_status_decode(void)
{
    uint8_t r[PIN_ITREC_STATUS_BYTES];
    pin_itrec_status_t st;
    char line[400];
    unsigned i;
    for (i = 0; i < sizeof r; i++) r[i] = (uint8_t)(0x10 + i);
    r[0x02] = 0x45;                    /* tag 1, channel 5 */
    r[0x03] = 0x32;                    /* sy 3, S400 */
    r[0x04] = 0xde;                    /* framing (code 3), playing, template, overrun */
    r[0x05] = 0x93;
    CHECK(pin_itrec_status_decode(&st, r, sizeof r) == 0, "decode");
    CHECK(st.channel == 5 && st.tag == 1 && st.speed == 2 && st.sy == 3, "62/63");
    CHECK(!st.on && st.framing_error && st.err_code == 3 && st.playing && !st.pending && st.template_ok &&
          st.block_overrun, "64");
    CHECK(st.next_assign == 3 && st.next_free == 9, "65");
    CHECKEQ(st.ring_free_quadlets, 0x1716, "66-67");
    CHECKEQ(st.data_packets, 0x1918, "68-69");
    CHECKEQ(st.host_empties, 0x1b1a, "6a (reads 0 in the image)");
    CHECKEQ(st.underruns, 0x1d1c, "6c");
    CHECKEQ(st.skipped, 0x1e, "6e (u8 in the image)");
    CHECKEQ(st.debt, 0x20, "70");
    CHECKEQ(st.wb_errors, 0x21, "71");
    CHECKEQ(st.last_wb, 0x25242322u, "72-75");
    CHECKEQ(st.first_wb, 0x29282726u, "76-79");
    CHECKEQ(st.records, 0x2b2a, "7a");
    CHECKEQ(st.out_packets, 0x2d2c, "7c");
    CHECKEQ(st.odd_fetches, 0x2e, "7e");
    CHECKEQ(st.writebacks, 0x2f, "7f");
    CHECKEQ(st.seq_expected, 0x30, "80");
    CHECKEQ(st.in_flight, 0x31, "81");
    CHECK(pin_itrec_status_decode(&st, r, 0x21) == -1, "short block");
    pin_itrec_status_line(&st, line, sizeof line);
    CHECK(strstr(line, "FRAMING(length)") != NULL, "status line");
    /* writeback fields: xferStatus 0x8411 (event 0x11), timeStamp sec 5 cycle 1234 */
    CHECKEQ(pin_itrec_wb_event(0x8411u << 16 | (5u << 13 | 1234u)), 0x11, "event");
    CHECK(pin_itrec_wb_is_cycle(0x8411u << 16 | (5u << 13 | 1234u), 13u * 8000u + 1234u), "cycle 13 s (low 3 bits 5)");
    CHECK(!pin_itrec_wb_is_cycle(0x8411u << 16 | (5u << 13 | 1234u), 12u * 8000u + 1234u), "other second");
    CHECKEQ(pin_itrec_extend16(0x1fff0, 0x0005), 0x20005, "extend16 wrap");
    CHECKEQ(pin_itrec_extend16(0x10010, 0x0020), 0x10020, "extend16");
}

/* ------------------------------------------------------------------ drain parser */

typedef struct {
    uint8_t fifo[8192];
    unsigned committed, popped;
} fake_fifo_t;

static void fifo_commit(fake_fifo_t *f, unsigned type, const uint8_t *pl, unsigned len)
{
    f->fifo[f->committed++] = (uint8_t)((type << 4) | (len >> 8));
    f->fifo[f->committed++] = (uint8_t)len;
    memcpy(f->fifo + f->committed, pl, len);
    f->committed += len;
}

/* one I2C read of 3 + n bytes from 9d */
static size_t fifo_read(fake_fifo_t *f, uint8_t *out, unsigned n)
{
    unsigned w = f->committed - f->popped, i;
    out[0] = (uint8_t)(w > 255 ? 255 : w);
    out[1] = (uint8_t)f->popped;
    out[2] = (uint8_t)(f->popped >> 8);
    for (i = 0; i < n; i++) out[3 + i] = f->popped < f->committed ? f->fifo[f->popped++] : 0x00;
    return 3 + n;
}

typedef struct {
    unsigned n;
    unsigned type[64], len[64];
    uint8_t first[64];
} got_t;

static void on_rec(void *user, unsigned type, const uint8_t *pl, unsigned len)
{
    got_t *g = (got_t *)user;
    if (g->n < 64) {
        g->type[g->n] = type;
        g->len[g->n] = len;
        g->first[g->n] = len ? pl[0] : 0;
    }
    g->n++;
}

static void test_drain(void)
{
    fake_fifo_t f;
    pin_itrec_drain_t d;
    got_t g;
    uint8_t rd[64], pl[16];
    unsigned i;
    int rc;
    memset(&f, 0, sizeof f);
    memset(&g, 0, sizeof g);
    pin_itrec_drain_init(&d, on_rec, &g);
    for (i = 0; i < 10; i++) {
        memset(pl, (int)(0x40 + i), sizeof pl);
        fifo_commit(&f, i % 3 == 0 ? 2 : (i % 3 == 1 ? 3 : 4), pl, i % 3 == 0 ? 9 : (i % 3 == 1 ? 4 : 6));
    }
    /* small reads split records; reads past the end return pads */
    for (i = 0; i < 30; i++) {
        size_t n = fifo_read(&f, rd, 5);
        rc = pin_itrec_drain_feed(&d, rd, n);
        CHECK(rc >= 0, "no gap");
    }
    CHECKEQ(g.n, 10, "all records");
    for (i = 0; i < 10 && i < g.n; i++) {
        CHECKEQ(g.type[i], i % 3 == 0 ? 2 : (i % 3 == 1 ? 3 : 4), "type");
        CHECKEQ(g.first[i], 0x40 + i, "payload");
    }
    CHECK(d.pads > 0, "pads skipped");
    CHECKEQ(d.gaps, 0, "no gaps");
    /* a read that pops bytes and is then lost (USB failure): gap, partial record dropped, resync at the
     * boundary, then the next records come through */
    g.n = 0;
    for (i = 0; i < 6; i++) {
        memset(pl, (int)(0x60 + i), sizeof pl);
        fifo_commit(&f, 2, pl, 9);
    }
    fifo_read(&f, rd, 4);                          /* consumed by the device, never reaches the host */
    rc = pin_itrec_drain_feed(&d, rd, fifo_read(&f, rd, 7));
    CHECKEQ(rc, -2, "gap reported");
    CHECKEQ(d.gaps, 1, "gap counted");
    for (i = 0; i < 20; i++) pin_itrec_drain_feed(&d, rd, fifo_read(&f, rd, 13));
    CHECKEQ(g.n, 0, "records committed before the resync point are lost (whole), none garbled");
    for (i = 0; i < 3; i++) {
        memset(pl, (int)(0x70 + i), sizeof pl);
        fifo_commit(&f, 4, pl, 6);
    }
    for (i = 0; i < 20; i++) pin_itrec_drain_feed(&d, rd, fifo_read(&f, rd, 4));
    CHECKEQ(g.n, 3, "records after the resync");
    CHECK(g.n >= 3 && g.first[0] == 0x70 && g.first[2] == 0x72 && g.type[1] == 4, "resynced records intact");
    /* a gap in the middle of a read stream with records spanning reads: the boundary from 9e + 9d */
    g.n = 0;
    for (i = 0; i < 8; i++) {
        memset(pl, (int)(0x80 + i), sizeof pl);
        fifo_commit(&f, 2, pl, 9);
    }
    pin_itrec_drain_feed(&d, rd, fifo_read(&f, rd, 7));   /* record 0 partly */
    fifo_read(&f, rd, 10);                                /* lost */
    for (i = 0; i < 20; i++) pin_itrec_drain_feed(&d, rd, fifo_read(&f, rd, 11));
    CHECKEQ(d.gaps, 2, "second gap");
    CHECKEQ(g.n, 0, "nothing garbled delivered");
    fifo_commit(&f, 1, pl, 8);
    for (i = 0; i < 4; i++) pin_itrec_drain_feed(&d, rd, fifo_read(&f, rd, 58));
    CHECKEQ(g.n, 1, "a reply record after resync");
    CHECK(pin_itrec_drain_feed(&d, rd, 2) == -1, "short read refused");
    /* first read with a nonzero pop count: syncs at popped + waiting */
    memset(&g, 0, sizeof g);
    pin_itrec_drain_reset(&d);
    pin_itrec_drain_feed(&d, rd, fifo_read(&f, rd, 3));
    fifo_commit(&f, 2, pl, 9);
    for (i = 0; i < 4; i++) pin_itrec_drain_feed(&d, rd, fifo_read(&f, rd, 6));
    CHECKEQ(g.n, 1, "first-read sync");
}

/* The ring holds 4096 bytes and a block's packet is freed only when it was transmitted: with DV
 * (492 ring bytes per packet) at most 8 packets fit, so a FW3226 that fetches 7 or more blocks ahead
 * underruns all the time. Documented here as a limit the hardware round must check (reg 65: asg - free). */
static void test_fetch_depth_limit(void)
{
    run_cfg_t rc = { FMT_PAL, 640, PIN_ITREC_CTRL_ON | PIN_ITREC_CTRL_REPAY, 32, -1, -1, 8, 0, 0, 0 };
    pkt_t *p = make_stream(FMT_PAL, 640, 0);
    run_res_t r;
    run_stream(&rc, p, &r);
    CHECK(r.st.underruns > 50 + 8, "DV with 8 blocks fetched ahead underruns in steady state");
    printf("fetch depth 8, DV: %u underruns in %ld cycles (ring too small for that depth)\n", (unsigned)r.st.underruns, r.n);
    free(r.w);
    free(p);
}

/* Review S3 / S6: writebacks with another event code free nothing (counted in 71); no writebacks at
 * all: the ring fills, every block after it is an underrun, 81 saturates at 31, overrun is flagged,
 * no first writeback, the free pointer stays: the picture fw-dv-out reports as phase3 open question 3. */
static void test_bad_status(void)
{
    pkt_t *p = make_stream(FMT_PAL, 1000, 0);
    run_cfg_t rc = { FMT_PAL, 1000, PIN_ITREC_CTRL_ON | PIN_ITREC_CTRL_REPAY, 32, -1, -1, 2, 0, 0, 1 };
    run_res_t r;
    run_stream(&rc, p, &r);
    CHECK(r.st.data_packets > 0 && r.st.data_packets < 20, "no status: a few data blocks, then nothing frees");
    CHECK(r.st.ring_free_quadlets < 492 / 4, "no status: ring full");
    CHECK(r.st.underruns > 1000, "no status: every later block an underrun");
    CHECK(r.st.first_wb == 0 && r.st.next_free == 0 && r.st.in_flight == 31 && r.st.block_overrun,
          "no status: no first writeback, free pointer 0, 81 saturated, overrun");
    free(r.w);
    rc.no_status = 0;
    rc.wb_event = 0x1b;               /* evt_* other than ack_complete */
    run_stream(&rc, p, &r);
    CHECK(r.st.wb_errors == 0xff && r.st.first_wb == 0 && r.st.next_free == 0 && r.st.ring_free_quadlets < 492 / 4,
          "bad event code: counted (71 saturates), nothing freed");
    free(r.w);
    free(p);
}

int main(void)
{
    test_fetch_depth_limit();
    test_cip();
    test_writer_chunks();
    test_framing();
    test_status_decode();
    test_drain();
    test_roundtrip("PAL", FMT_PAL, 3200, 32, 2, PIN_ITREC_CTRL_ON | PIN_ITREC_CTRL_REPAY);
    test_roundtrip("PAL fetch 1, chunk 1", FMT_PAL, 1000, 1, 1, PIN_ITREC_CTRL_ON | PIN_ITREC_CTRL_REPAY);
    test_roundtrip("PAL fetch 5, EP2 only", FMT_PAL, 1000, 4, 5,
                   PIN_ITREC_CTRL_ON | PIN_ITREC_CTRL_REPAY | PIN_ITREC_CTRL_EP2_ONLY);
    test_roundtrip("NTSC 15 frames", FMT_NTSC, 4004, 32, 2, PIN_ITREC_CTRL_ON | PIN_ITREC_CTRL_REPAY);
    test_roundtrip("HDV", FMT_HDV, 4000, 32, 2, PIN_ITREC_CTRL_ON | PIN_ITREC_CTRL_REPAY);
    roundtrip_p("PAL after 450 empties (B1)", FMT_PAL, make_stream_blank(FMT_PAL, 450, 1280, 0x20), 450 + 1280, 32, 2,
                PIN_ITREC_CTRL_ON | PIN_ITREC_CTRL_REPAY);
    roundtrip_p("HDV after 1000 empties (B1)", FMT_HDV, make_stream_blank(FMT_HDV, 1000, 2000, 0x40), 3000, 8, 3,
                PIN_ITREC_CTRL_ON | PIN_ITREC_CTRL_REPAY);
    test_bad_status();
    test_gap("PAL gap, repay", FMT_PAL, PIN_ITREC_CTRL_ON | PIN_ITREC_CTRL_REPAY, 0);
    test_gap("NTSC gap, repay", FMT_NTSC, PIN_ITREC_CTRL_ON | PIN_ITREC_CTRL_REPAY, 0);
    test_gap("HDV gap, repay", FMT_HDV, PIN_ITREC_CTRL_ON | PIN_ITREC_CTRL_REPAY, 0);
    test_gap("PAL gap, zero-length", FMT_PAL, PIN_ITREC_CTRL_ON | PIN_ITREC_CTRL_REPAY | PIN_ITREC_CTRL_ZERO_LEN, 1);
    test_gap("PAL gap, no repay", FMT_PAL, PIN_ITREC_CTRL_ON, 0);
    if (g_failures) {
        printf("test_pin_itrec: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_pin_itrec: all passed\n");
    return 0;
}
