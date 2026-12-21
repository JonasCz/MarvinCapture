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

/*
 * pout_cip against the IEC 61883 text (docs/datasheets/dv-standards/md/iec61883), plus the payload
 * copy and the refusals of malformed frames:
 *
 * - every CIP header decoded bit by bit per 61883-1 6.2.1 Figure 5 (EOH/Form, SID, DBS, FN,
 *   QPC, SPH, rsv, DBC; FMT, FDF, SYT), with the per-format values of 61883-2 5.4/5.5 (DV)
 *   and the module's documented 61883-4 values (HDV; 61883-4 itself is not in the document
 *   set, so its FDF/TSF layout is taken from pout_cip.h);
 * - FMT msb = 0 means a SYT field (DV), msb = 1 means a 24-bit FDF and no SYT (HDV),
 *   61883-1 6.2.1 Table 5 text;
 * - empty packets: 8 bytes, the DBC of the next data packet and all other fields equal to
 *   the data packets of the stream (61883-1 6.2.2);
 * - DBC: the generic rule, + payload / (DBS * 4) per data packet modulo 256 (61883-1 6.2.1),
 *   the low FN bits 0 at a source packet start (Table 4), +1 per packet at 1x (61883-2 5.3);
 * - DV cadence over many frames and across the 13-bit cycle count and 128 s wraps: PAL 300
 *   data + 20 empty in every 320 cycles; NTSC 3750 data packets in 4004 cycles in every
 *   window of 15 frames, 14 frames of 267 cycles and one of 266;
 * - DV SYT: once per frame (61883-2 6), lower 16 bits of CYCLE_TIME (61883-1 Table 6) of
 *   the send cycle + POUT_CIP_DELAY_CYCLES, and the 61883-2 6 transmission timing conditions
 *   for the SYT packet and for every data packet n against the nominal timing
 *   T_M + (T_M+1 - T_M) * n / K, transmission_delay_limit 450 us;
 * - HDV source packet headers (61883-1 Figure 6, Table 3): 7 reserved bits 0, cycle count
 *   0..7999, offset 0..3071, cycle count = send cycle + delay, strictly increasing over the
 *   whole stream, and within a bounded distance of a constant-rate schedule;
 * - payload byte for byte, refusals, NTSC 3000-frame cycle total (test_payload_and_refusals).
 */

#include "pout_cip.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: FAIL %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

#define TICKS_PER_CYCLE 3072u /* 24.576 MHz cycle offset counts per 125 us cycle */

/* One recorded packet. */
typedef struct {
    unsigned len;
    uint8_t hdr[8];
    unsigned nsrc;
    uint32_t sph[POUT_CIP_HDV_MAX_SRC];
} rec_pkt_t;

typedef struct {
    rec_pkt_t *p;
    unsigned n, cap;
} rec_t;

static int rec_cb(void *user, const uint8_t *pkt, unsigned len)
{
    rec_t *r = (rec_t *)user;
    if (r->n == r->cap) {
        unsigned nc = r->cap ? r->cap * 2 : 4096;
        rec_pkt_t *np = (rec_pkt_t *)realloc(r->p, (size_t)nc * sizeof *np);
        if (!np)
            return 1;
        r->p = np;
        r->cap = nc;
    }
    rec_pkt_t *q = &r->p[r->n++];
    memset(q, 0, sizeof *q);
    q->len = len;
    memcpy(q->hdr, pkt, len < 8 ? len : 8);
    if (len > 8 && (pkt[2] & 0x04)) { /* SPH */
        for (unsigned o = 8; o + 4 <= len && q->nsrc < POUT_CIP_HDV_MAX_SRC; o += 192)
            q->sph[q->nsrc++] = ((uint32_t)pkt[o] << 24) | ((uint32_t)pkt[o + 1] << 16) |
                                ((uint32_t)pkt[o + 2] << 8) | pkt[o + 3];
    }
    return 0;
}

/* The CIP header fields of 61883-1 Figure 5, bit 0 = msb of the quadlet. */
typedef struct {
    unsigned eoh0, form0, sid, dbs, fn, qpc, sph, rsv, dbc;
    unsigned eoh1, form1, fmt, fdf, syt; /* fdf: 8 bits with SYT, 24 bits without */
    int has_syt;
} cip_t;

static cip_t decode(const uint8_t *h)
{
    uint32_t q0 = ((uint32_t)h[0] << 24) | ((uint32_t)h[1] << 16) | ((uint32_t)h[2] << 8) | h[3];
    uint32_t q1 = ((uint32_t)h[4] << 24) | ((uint32_t)h[5] << 16) | ((uint32_t)h[6] << 8) | h[7];
    cip_t c;
    c.eoh0 = q0 >> 31;
    c.form0 = (q0 >> 30) & 1;
    c.sid = (q0 >> 24) & 0x3F;
    c.dbs = (q0 >> 16) & 0xFF;
    c.fn = (q0 >> 14) & 3;
    c.qpc = (q0 >> 11) & 7;
    c.sph = (q0 >> 10) & 1;
    c.rsv = (q0 >> 8) & 3;
    c.dbc = q0 & 0xFF;
    c.eoh1 = q1 >> 31;
    c.form1 = (q1 >> 30) & 1;
    c.fmt = (q1 >> 24) & 0x3F;
    c.has_syt = (c.fmt & 0x20) == 0;
    if (c.has_syt) {
        c.fdf = (q1 >> 16) & 0xFF;
        c.syt = q1 & 0xFFFF;
    } else {
        c.fdf = q1 & 0xFFFFFF;
        c.syt = 0;
    }
    return c;
}

/*
 * Field checks for every packet of a stream, and the generic DBC rule. start_dbc is the DBC
 * the first data block of the recording must have.
 */
static void check_stream(const rec_t *r, int hdv, int pal, unsigned sid, unsigned start_dbc)
{
    unsigned dbc = start_dbc & 0xFF; /* DBC the next data block must carry */
    for (unsigned i = 0; i < r->n; i++) {
        const rec_pkt_t *p = &r->p[i];
        cip_t c = decode(p->hdr);
        CHECK(p->len >= 8 && p->len % 4 == 0);
        CHECK(c.eoh0 == 0 && c.form0 == 0);
        CHECK(c.eoh1 == 1 && c.form1 == 0);
        CHECK(c.sid == (sid & 0x3F));
        CHECK(c.rsv == 0);
        if (!hdv) {
            /* 61883-2 5.4 / 5.5 */
            CHECK(c.dbs == 0x78 && c.fn == 0 && c.qpc == 0 && c.sph == 0);
            CHECK(c.fmt == 0x00 && c.has_syt);
            CHECK(((c.fdf >> 7) & 1) == (pal ? 1u : 0u)); /* 50/60 */
            CHECK(((c.fdf >> 2) & 0x1F) == 0);             /* STYPE: SD-DVCR */
            CHECK((c.fdf & 3) == 0);                       /* TR: 1x */
            /* SYT value: a time stamp (low 12 bits < 3072) or no-info 0xFFFF (Table 6) */
            CHECK(c.syt == 0xFFFF || (c.syt & 0xFFF) < TICKS_PER_CYCLE);
        } else {
            /* 61883-4 as documented in pout_cip.h: 8 data blocks of 6 quadlets per 192-byte
             * source packet, SPH 1, no padding, FMT 0x20 (msb 1: no SYT field), FDF 0
             * (TSF 0 and the reserved bits) */
            CHECK(c.dbs == 6 && c.fn == 3 && c.qpc == 0 && c.sph == 1);
            CHECK(c.dbs * 4u * (1u << c.fn) == 192u);
            CHECK(c.fmt == 0x20 && !c.has_syt);
            CHECK(c.fdf == 0);
        }
        CHECK(c.dbc == dbc);
        if (p->len == 8)
            continue; /* empty: DBC of the next data packet, checked above */
        unsigned blk_bytes = c.dbs ? c.dbs * 4u : 1024u;
        unsigned payload = p->len - 8;
        CHECK(payload % blk_bytes == 0);
        /* whole source packets only: the source packet sequence bits are 0 (Table 4) */
        CHECK((c.dbc & ((1u << c.fn) - 1)) == 0);
        CHECK(payload % (blk_bytes << c.fn) == 0);
        if (!hdv)
            CHECK(payload == 480); /* 1x: exactly one data block (61883-2 4.2) */
        else
            CHECK(payload / 192 >= 1 && payload / 192 <= POUT_CIP_HDV_MAX_SRC);
        dbc = (dbc + payload / blk_bytes) & 0xFF;
    }
}

/* Empty and data packets of one stream share every field but DBC (and SYT) (61883-1 6.2.2). */
static void check_empty_matches(const rec_t *r, int dv)
{
    int have_data = 0, have_empty = 0;
    uint8_t d[8] = { 0 }, e[8] = { 0 };
    for (unsigned i = 0; i < r->n; i++) {
        if (r->p[i].len == 8 && !have_empty) {
            memcpy(e, r->p[i].hdr, 8);
            have_empty = 1;
        } else if (r->p[i].len > 8 && !have_data) {
            memcpy(d, r->p[i].hdr, 8);
            have_data = 1;
        }
    }
    CHECK(have_data && have_empty);
    CHECK(memcmp(d, e, 3) == 0);                 /* SID, DBS, FN, QPC, SPH, rsv */
    CHECK(memcmp(d + 4, e + 4, dv ? 2 : 4) == 0); /* FMT, FDF (and HDV's whole quadlet 1) */
    if (dv)
        CHECK(e[6] == 0xFF && e[7] == 0xFF);
}

static uint8_t *make_dv(size_t len)
{
    uint8_t *f = (uint8_t *)malloc(len);
    for (size_t i = 0; f && i < len; i++)
        f[i] = (uint8_t)(i * 11 + (i >> 9));
    return f;
}

/*
 * DV: header fields, cadence, SYT and the 61883-2 clause 6 timing, over `frames` frames
 * starting at bus cycle `start` (with one more frame recorded for T_M+1).
 */
static void test_dv(int pal, uint32_t start, unsigned frames, unsigned sid)
{
    size_t len = pal ? POUT_CIP_DV_FRAME_PAL : POUT_CIP_DV_FRAME_NTSC;
    unsigned K = pal ? 300 : 250;
    uint8_t *frame = make_dv(len);
    pout_cip_t c;
    pout_cip_init(&c, POUT_CIP_DV, pal, sid);
    pout_cip_set_cycle(&c, start);
    rec_t r = { 0 };
    unsigned *fstart = (unsigned *)calloc(frames + 2, sizeof *fstart);
    for (unsigned f = 0; f <= frames; f++) {
        fstart[f] = r.n;
        int n = pout_cip_frame(&c, frame, len, rec_cb, &r);
        CHECK(n == (int)(r.n - fstart[f]));
    }
    fstart[frames + 1] = r.n;
    check_stream(&r, 0, pal, sid, 0);
    check_empty_matches(&r, 1);

    /* cadence */
    unsigned n266 = 0;
    for (unsigned f = 0; f <= frames; f++) {
        unsigned n = fstart[f + 1] - fstart[f], data = 0;
        for (unsigned i = fstart[f]; i < fstart[f + 1]; i++) {
            CHECK(r.p[i].len == 8 || r.p[i].len == 488);
            data += r.p[i].len == 488;
        }
        CHECK(data == K);
        if (pal)
            CHECK(n == 320);
        else
            CHECK(n == 266 || n == 267);
        n266 += n == 266;
        if (!pal && f + 15 <= frames + 1) {
            unsigned cyc = fstart[f + 15] - fstart[f], d15 = 0;
            for (unsigned i = fstart[f]; i < fstart[f + 15]; i++)
                d15 += r.p[i].len == 488;
            CHECK(cyc == 4004 && d15 == 3750);
        }
    }
    if (pal) {
        CHECK(r.n == 320u * (frames + 1));
    } else {
        /* one frame of 266 in every 15 (4004 = 14 * 267 + 266) */
        CHECK(n266 >= (frames + 1) / 15 && n266 <= (frames + 1) / 15 + 1);
    }

    /* SYT: one per frame, in the frame's first data packet; unwrapped time stamps T_M in ticks */
    int64_t *tm = (int64_t *)calloc(frames + 2, sizeof *tm);
    for (unsigned f = 0; f <= frames; f++) {
        unsigned syts = 0;
        for (unsigned i = fstart[f]; i < fstart[f + 1]; i++) {
            cip_t h = decode(r.p[i].hdr);
            if (h.syt == 0xFFFF)
                continue;
            syts++;
            CHECK(r.p[i].len == 488);
            CHECK(i == fstart[f]); /* holds DIF sequence 0's header block */
            uint64_t send = (uint64_t)start + i; /* unwrapped bus cycle; 8000 and 128*8000 are multiples of 16 */
            uint64_t u = send;
            while ((u & 0xF) != (h.syt >> 12))
                u++;
            unsigned dly = pal ? POUT_CIP_DELAY_CYCLES : POUT_CIP_DV_NTSC_DELAY_CYCLES;
            CHECK(u - send == dly);
            /* offset: the frame's exact start after its first cycle (f * 4004 / 15 cycles from the
             * stream start; PAL 0) in ticks, rounded down */
            unsigned frac = pal ? 0 : (unsigned)(((uint64_t)f * 4004u) % 15u);
            CHECK((h.syt & 0xFFF) == frac * TICKS_PER_CYCLE / 15u);
            /* the module's formula, against the wrapped 13-bit cycle count */
            uint32_t cyc13 = (uint32_t)((start + i) % POUT_CIP_CYCLES_WRAP) % 8000u;
            CHECK((h.syt & 0xF000) == ((((cyc13 + dly) % 8000u) & 0xF) << 12));
            tm[f] = (int64_t)u * TICKS_PER_CYCLE + (h.syt & 0xFFF);
        }
        CHECK(syts == 1);
    }

    /*
     * 61883-2 clause 6, worst case arrival: first bit at the start of the send cycle, last bit
     * at its end. For the SYT packet: arrival_L <= T_M and T_M - 450 us <= arrival_F. For
     * data packet n: the same against T_M + (T_M+1 - T_M) * n / K. 450 us = 11059.2 ticks,
     * so everything is scaled by 5 * K to stay in integers.
     */
    const int64_t lim5 = 55296; /* 450 us in ticks, times 5 */
    unsigned bad_timing = 0;
    for (unsigned f = 0; f < frames; f++) {
        unsigned nd = 0;
        /* SYTs exactly one frame period apart: T_M(f) - T_M(0) = floor(f * period) in ticks */
        if (pal)
            CHECK(tm[f + 1] - tm[f] == (int64_t)(fstart[f + 1] - fstart[f]) * TICKS_PER_CYCLE);
        else
            CHECK(tm[f + 1] - tm[0] == (int64_t)(((uint64_t)(f + 1) * 4004u * TICKS_PER_CYCLE) / 15u));
        for (unsigned i = fstart[f]; i < fstart[f + 1]; i++) {
            if (r.p[i].len != 488)
                continue;
            int64_t s = ((int64_t)start + i) * TICKS_PER_CYCLE;
            int64_t nom5k = 5 * (tm[f] * K + (tm[f + 1] - tm[f]) * nd);
            int64_t first5k = 5 * s * K, last5k = 5 * (s + TICKS_PER_CYCLE) * K;
            if (!(last5k <= nom5k && nom5k - lim5 * K <= first5k))
                bad_timing++;
            nd++;
        }
        CHECK(nd == K);
    }
    CHECK(bad_timing == 0);
    free(tm);
    free(fstart);
    free(r.p);
    free(frame);
}

/* A blank period keeps the cadence (NTSC accumulator) and the DBC of the next data packet. */
static void test_dv_blank_between(int pal)
{
    size_t len = pal ? POUT_CIP_DV_FRAME_PAL : POUT_CIP_DV_FRAME_NTSC;
    uint8_t *frame = make_dv(len);
    pout_cip_t c;
    pout_cip_init(&c, POUT_CIP_DV, pal, 3);
    pout_cip_set_cycle(&c, 7000);
    rec_t r = { 0 };
    for (unsigned f = 0; f < 30; f++) {
        int n = (f % 4 == 2) ? pout_cip_blank(&c, rec_cb, &r) : pout_cip_frame(&c, frame, len, rec_cb, &r);
        CHECK(n > 0);
    }
    check_stream(&r, 0, pal, 3, 0);
    /* 30 periods: PAL 9600 cycles, NTSC 2 * 4004 = 8008 cycles */
    CHECK(r.n == (pal ? 9600u : 8008u));
    free(r.p);
    free(frame);
}

/* SID: the transmitter's node id, 6 bits; changing it changes every following packet. */
static void test_sid(void)
{
    uint8_t *frame = make_dv(POUT_CIP_DV_FRAME_PAL);
    pout_cip_t c;
    pout_cip_init(&c, POUT_CIP_DV, 1, 0xFF);
    rec_t r = { 0 };
    CHECK(pout_cip_frame(&c, frame, POUT_CIP_DV_FRAME_PAL, rec_cb, &r) == 320);
    check_stream(&r, 0, 1, 0x3F, 0);
    r.n = 0;
    pout_cip_set_sid(&c, 0x41); /* masked to 0x01 */
    CHECK(pout_cip_frame(&c, frame, POUT_CIP_DV_FRAME_PAL, rec_cb, &r) == 320);
    check_stream(&r, 0, 1, 0x01, 300);
    r.n = 0;
    pout_cip_init(&c, POUT_CIP_HDV, 0, 0x7E);
    CHECK(pout_cip_blank(&c, rec_cb, &r) > 0);
    check_stream(&r, 1, 0, 0x3E, 0);
    free(r.p);
    free(frame);
}

/* Payload and refusals (what the byte-value test of the earlier test_pout_cip.c checked): the data
 * packets carry the frame / TS packets byte for byte, in order, behind the SPH of each source packet;
 * lengths that fit no packetisation are refused; a failing callback ends the frame; and the NTSC
 * cadence adds up exactly over a long run (3000 frames = 800800 cycles). */
typedef struct {
    uint8_t *buf;
    size_t n;
    int hdv;
} pay_t;

static int pay_cb(void *user, const uint8_t *pkt, unsigned len)
{
    pay_t *a = (pay_t *)user;
    if (len <= 8)
        return 0;
    if (!a->hdv) {
        memcpy(a->buf + a->n, pkt + 8, len - 8);
        a->n += len - 8;
    } else {
        for (unsigned o = 8; o + 192 <= len; o += 192) {
            memcpy(a->buf + a->n, pkt + o + 4, 188); /* behind the 4-byte source packet header */
            a->n += 188;
        }
    }
    return 0;
}

static int fail_cb(void *u, const uint8_t *p, unsigned l)
{
    (void)u; (void)p; (void)l;
    return 1;
}

static int null_cb(void *u, const uint8_t *p, unsigned l)
{
    (void)u; (void)p; (void)l;
    return 0;
}

static void test_payload_and_refusals(void)
{
    for (int pal = 0; pal <= 1; pal++) {
        size_t len = pal ? POUT_CIP_DV_FRAME_PAL : POUT_CIP_DV_FRAME_NTSC;
        uint8_t *frame = make_dv(len), *out = (uint8_t *)malloc(len);
        pout_cip_t c;
        pout_cip_init(&c, POUT_CIP_DV, pal, 0x2A);
        pay_t a = { out, 0, 0 };
        CHECK(pout_cip_frame(&c, frame, len, pay_cb, &a) > 0);
        CHECK(a.n == len && memcmp(out, frame, len) == 0); /* DV: the frame, byte for byte */
        CHECK(pout_cip_frame(&c, frame, len - 480, null_cb, NULL) < 0);                          /* short frame */
        CHECK(pout_cip_frame(&c, frame, pal ? POUT_CIP_DV_FRAME_NTSC : POUT_CIP_DV_FRAME_PAL, null_cb, NULL) < 0);
        CHECK(pout_cip_frame(&c, frame, len, fail_cb, NULL) < 0);                                /* callback fails */
        free(frame);
        free(out);
    }

    static uint8_t ts[960 * 188], out[960 * 188];
    for (unsigned i = 0; i < sizeof ts; i++)
        ts[i] = (i % 188) ? (uint8_t)(i * 13 + i / 188) : 0x47;
    pout_cip_t h;
    pout_cip_init(&h, POUT_CIP_HDV, 1, 5);
    const unsigned counts[] = { 0, 1, 100, 400, 700 };
    for (unsigned t = 0; t < sizeof counts / sizeof *counts; t++) {
        pay_t a = { out, 0, 1 };
        CHECK(pout_cip_frame(&h, ts, (size_t)counts[t] * 188, pay_cb, &a) > 0);
        CHECK(a.n == (size_t)counts[t] * 188 && memcmp(out, ts, a.n) == 0);
    }
    CHECK(pout_cip_frame(&h, ts, 100, null_cb, NULL) < 0);                          /* not a multiple of 188 */
    CHECK(pout_cip_frame(&h, ts, (size_t)961 * 188, null_cb, NULL) < 0);            /* > 3 per cycle */
    CHECK(pout_cip_max_packet() == 584);

    static uint8_t nt[POUT_CIP_DV_FRAME_NTSC];
    pout_cip_t n;
    pout_cip_init(&n, POUT_CIP_DV, 0, 1);
    unsigned long cycles = 0;
    for (int fr = 0; fr < 3000; fr++) {
        int k = pout_cip_frame(&n, nt, sizeof nt, null_cb, NULL);
        CHECK(k == 266 || k == 267);
        cycles += (unsigned long)k;
    }
    CHECK(cycles == 800800); /* 3000 frames * 8000 * 1001 / 30000 */
}

/*
 * HDV at a constant TS packet rate (bits per second); the caller hands in the TS packets
 * that fall in each frame period from an exact accumulator, as a CBR source would.
 */
static void test_hdv(int pal, unsigned long bitrate, uint32_t start, unsigned frames)
{
    /* TS packets per cycle = bitrate / (188 * 8 * 8000) */
    const unsigned long long den = 188ull * 8 * 8000;
    /* the longest period (625/50: 320 cycles) at the most packets per cycle: the full-rate case
     * hands in 960 packets (267 cycles here read 30 KB past the array: a crash on Windows) */
    static uint8_t ts[POUT_CIP_HDV_MAX_SRC * 320 * 188];
    for (unsigned i = 0; i < sizeof ts; i++)
        ts[i] = (i % 188) ? (uint8_t)i : 0x47;
    pout_cip_t c;
    pout_cip_init(&c, POUT_CIP_HDV, pal, 9);
    pout_cip_set_cycle(&c, start);
    rec_t r = { 0 };
    unsigned long long acc = 0; /* TS packets * den handed in, minus whole packets */
    unsigned long long cycles_done = 0, ts_done = 0;
    unsigned *fstart = (unsigned *)calloc(frames + 1, sizeof *fstart);
    unsigned *fts = (unsigned *)calloc(frames + 1, sizeof *fts);
    for (unsigned f = 0; f < frames; f++) {
        unsigned period = pout_cip_next_period(&c);
        acc += (unsigned long long)period * bitrate;
        unsigned k = (unsigned)(acc / den);
        acc %= den;
        fstart[f] = r.n;
        fts[f] = k;
        CHECK((size_t)k * 188 <= sizeof ts);
        if ((size_t)k * 188 > sizeof ts) {
            free(fts);
            free(fstart);
            free(r.p);
            return;
        }
        int n = pout_cip_frame(&c, ts, (size_t)k * 188, rec_cb, &r);
        CHECK(n == (int)period);
        cycles_done += period;
        ts_done += k;
    }
    fstart[frames] = r.n;
    CHECK(r.n == cycles_done);
    /* at these rates every cycle carries data: a blank period adds empty packets to compare */
    CHECK(pout_cip_blank(&c, rec_cb, &r) > 0);
    check_stream(&r, 1, pal, 9, 0);
    check_empty_matches(&r, 0);

    /*
     * Source packet headers. Unwrapped time stamp in ticks: the 13-bit cycle count wraps at
     * 8000, so it is unwrapped against the send cycle.
     */
    int64_t prev = -1;
    unsigned long long src = 0;
    int64_t max_early = 0, max_late = 0; /* against the constant-rate schedule, ticks */
    unsigned bad = 0;
    for (unsigned f = 0; f < frames; f++) {
        unsigned n = fstart[f + 1] - fstart[f], k = fts[f], j = 0;
        for (unsigned i = fstart[f]; i < fstart[f + 1]; i++) {
            const rec_pkt_t *p = &r.p[i];
            CHECK(p->nsrc == (p->len - 8) / 192);
            uint64_t send = (uint64_t)start + i;
            for (unsigned q = 0; q < p->nsrc; q++, j++, src++) {
                uint32_t sph = p->sph[q];
                unsigned cc = (sph >> 12) & 0x1FFF, off = sph & 0xFFF;
                if ((sph >> 25) != 0 || cc > 7999 || off >= TICKS_PER_CYCLE)
                    bad++;
                if (cc != (unsigned)(((send % POUT_CIP_CYCLES_WRAP) + POUT_CIP_DELAY_CYCLES) % 8000))
                    bad++;
                /* unwrap: the first cycle u >= send with u % 8000 == cc */
                uint64_t u = send - send % 8000 + cc;
                if (u < send)
                    u += 8000;
                int64_t t = (int64_t)u * TICKS_PER_CYCLE + off;
                /* the time stamp lies POUT_CIP_DELAY_CYCLES to that + 1 cycle after the send cycle start */
                int64_t lead = t - (int64_t)send * TICKS_PER_CYCLE;
                if (lead < (int64_t)POUT_CIP_DELAY_CYCLES * TICKS_PER_CYCLE ||
                    lead >= (int64_t)(POUT_CIP_DELAY_CYCLES + 1) * TICKS_PER_CYCLE)
                    bad++;
                if (t <= prev)
                    bad++; /* strictly increasing over the whole stream */
                prev = t;
                /* constant-rate schedule of this frame: k packets evenly over n cycles */
                int64_t ideal = ((int64_t)start + fstart[f] + POUT_CIP_DELAY_CYCLES) * TICKS_PER_CYCLE +
                                (int64_t)j * n * TICKS_PER_CYCLE / (k ? k : 1);
                int64_t d = t - ideal;
                if (-d > max_early) max_early = -d;
                if (d > max_late) max_late = d;
            }
        }
        CHECK(j == k);
    }
    CHECK(bad == 0);
    CHECK(src == ts_done);
    /* the per-cycle spreading keeps every time stamp within 2 cycles (250 us) of the ideal one */
    CHECK(max_early < 2 * (int64_t)TICKS_PER_CYCLE && max_late < 2 * (int64_t)TICKS_PER_CYCLE);
    printf("hdv %s %lu bit/s: %llu TS packets in %llu cycles, time stamp vs constant rate %+.1f/%+.1f us\n",
           pal ? "50" : "60", bitrate, ts_done, cycles_done,
           -(double)max_early * 125.0 / TICKS_PER_CYCLE, (double)max_late * 125.0 / TICKS_PER_CYCLE);
    free(fts);
    free(fstart);
    free(r.p);
}

int main(void)
{
    /* DV: from cycle 0, across the 13-bit cycle count wrap and across the 128 s wrap */
    test_dv(1, 0, 60, 0x2A);
    test_dv(1, 7900, 60, 0x01);
    test_dv(1, POUT_CIP_CYCLES_WRAP - 1000, 60, 0x3F);
    test_dv(0, 0, 150, 0x2A);
    test_dv(0, 7950, 150, 0x10);
    test_dv(0, POUT_CIP_CYCLES_WRAP - 2000, 150, 0x00);
    test_dv_blank_between(1);
    test_dv_blank_between(0);
    test_sid();
    test_payload_and_refusals();
    /* HDV: HDV1 720p ~19.7 Mbit/s, HDV2 1080i 25 Mbit/s TS, and 3 per cycle (the maximum) */
    test_hdv(1, 19700000ul, 7900, 60);
    test_hdv(0, 19700000ul, 0, 60);
    test_hdv(1, 25000000ul, POUT_CIP_CYCLES_WRAP - 3000, 60);
    test_hdv(0, 25000000ul, 7990, 60);
    test_hdv(1, 3ul * 188 * 8 * 8000, 100, 10);
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("test_pout_cip_std: ok\n");
    return 0;
}
