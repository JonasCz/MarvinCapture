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

/* marvin_fpkt against a packet generator that follows docs/reference/stream-format.md: record streams
 * cut into 512-byte packets (records spanning packets, headers split across packets, padding,
 * offset 0x3ff), sent over EP 0x82 / 0x86 in arbitrary interleavings, with lost and corrupted
 * packets, sequence wrap, restarts and drop counters. Every record that lies wholly in delivered
 * packets must come out, in order, and no other; every lost packet must be counted. */

#include "marvin_fpkt.h"
#include "marvin_hw_cfg_guard.h"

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

static uint32_t g_rng = 12345;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

static uint8_t content(unsigned rec, unsigned j)
{
    return (uint8_t)(rec * 131u + j * 7u + (j >> 8) + 1u);
}

/* ------------------------------------------------------------------ generator */

typedef struct {
    unsigned type, len;
    size_t start, end;   /* byte range in the stream (header included) */
} grec_t;

typedef struct {
    unsigned stream, design;
    uint8_t *bytes;
    uint8_t *boundary;
    size_t n, cap;
    grec_t *recs;
    unsigned nrec, reccap;
} gen_t;

static void g_put(gen_t *g, uint8_t b, int boundary)
{
    if (g->n == g->cap) {
        g->cap = g->cap ? g->cap * 2 : 4096;
        g->bytes = realloc(g->bytes, g->cap);
        g->boundary = realloc(g->boundary, g->cap);
    }
    g->bytes[g->n] = b;
    g->boundary[g->n] = (uint8_t)boundary;
    g->n++;
}

static void g_record(gen_t *g, unsigned type, unsigned len)
{
    if (g->nrec == g->reccap) {
        g->reccap = g->reccap ? g->reccap * 2 : 256;
        g->recs = realloc(g->recs, g->reccap * sizeof(grec_t));
    }
    grec_t *r = &g->recs[g->nrec];
    r->type = type;
    r->len = len;
    r->start = g->n;
    g_put(g, (uint8_t)(type << 4 | len >> 8), 1);
    g_put(g, (uint8_t)len, 0);
    for (unsigned j = 0; j < len; j++)
        g_put(g, content(g->nrec, j), 0);
    r->end = g->n;
    g->nrec++;
}

static void g_pad_to_packet_end(gen_t *g)
{
    while (g->n % MARVIN_FPKT_PAYLOAD)
        g_put(g, 0, 1);
}

static void g_free(gen_t *g)
{
    free(g->bytes);
    free(g->boundary);
    free(g->recs);
    memset(g, 0, sizeof(*g));
}

/* A random record stream: sizes from tiny to the maximum, padding now and then. */
static void g_random(gen_t *g, unsigned stream, unsigned design, size_t min_bytes)
{
    memset(g, 0, sizeof(*g));
    g->stream = stream;
    g->design = design;
    while (g->n < min_bytes) {
        unsigned k = rnd() % 10, len;
        if (k < 4)
            len = rnd() % 16;
        else if (k < 8)
            len = rnd() % 600;
        else
            len = rnd() % 4096;
        g_record(g, 1 + rnd() % 15, len);
        if (rnd() % 8 == 0)
            g_pad_to_packet_end(g);
    }
    g_pad_to_packet_end(g);
}

typedef struct {
    uint8_t data[MARVIN_FPKT_SIZE];
    unsigned stream;
    uint32_t seq;
    unsigned dropped;
    unsigned ep;
    int lost;          /* never fed */
    int corrupt;       /* fed with a bad CRC */
} gpkt_t;

/* Cuts the stream into packets; seq0 is the first sequence number, start flag on the first. */
static gpkt_t *g_packets(const gen_t *g, uint32_t seq0, int start_flag, unsigned *count)
{
    unsigned np = (unsigned)(g->n / MARVIN_FPKT_PAYLOAD);
    gpkt_t *p = calloc(np, sizeof(*p));
    for (unsigned k = 0; k < np; k++) {
        marvin_fpkt_header_t h;
        memset(&h, 0, sizeof(h));
        h.stream = g->stream;
        h.design = g->design;
        h.version = marvin_fpkt_version_of(g->design);
        h.seq = seq0 + k;
        h.offset = MARVIN_FPKT_NO_BOUNDARY;
        for (unsigned i = 0; i < MARVIN_FPKT_PAYLOAD; i++)
            if (g->boundary[(size_t)k * MARVIN_FPKT_PAYLOAD + i]) {
                h.offset = i;
                break;
            }
        unsigned r = rnd() % 16;
        h.dropped = r < 12 ? 0 : r < 15 ? 1 + rnd() % 62 : 63;
        h.flags = (h.dropped ? MARVIN_FPKT_FLAG_DROPPED : 0) | (k == 0 && start_flag ? MARVIN_FPKT_FLAG_START : 0);
        marvin_fpkt_build(p[k].data, &h, g->bytes + (size_t)k * MARVIN_FPKT_PAYLOAD);
        p[k].stream = g->stream;
        p[k].seq = h.seq;
        p[k].dropped = h.dropped;
    }
    *count = np;
    return p;
}

/* ------------------------------------------------------------------ receiver */

typedef struct {
    unsigned stream, type, len;
    uint8_t *data;
} rrec_t;

typedef struct {
    rrec_t *r;
    unsigned n, cap;
} recv_t;

static void on_record(void *user, unsigned stream, unsigned rtype, const uint8_t *payload, unsigned len)
{
    recv_t *rv = user;
    if (rv->n == rv->cap) {
        rv->cap = rv->cap ? rv->cap * 2 : 1024;
        rv->r = realloc(rv->r, rv->cap * sizeof(rrec_t));
    }
    rrec_t *r = &rv->r[rv->n++];
    r->stream = stream;
    r->type = rtype;
    r->len = len;
    r->data = malloc(len ? len : 1);
    memcpy(r->data, payload, len);
}

static void recv_free(recv_t *rv)
{
    for (unsigned i = 0; i < rv->n; i++)
        free(rv->r[i].data);
    free(rv->r);
    memset(rv, 0, sizeof(*rv));
}

/* The records of g that must come out: those whose bytes lie wholly in delivered packets. Compares
 * them, in order, with what stream `stream` received. */
static void check_records(const char *what, const gen_t *g, const gpkt_t *p, const recv_t *rv,
                          unsigned stream)
{
    unsigned ri = 0, expected = 0, bad = 0;
    unsigned *idx = calloc(rv->n + 1, sizeof(unsigned));
    unsigned nr = 0;
    for (unsigned i = 0; i < rv->n; i++)
        if (rv->r[i].stream == stream)
            idx[nr++] = i;
    for (unsigned k = 0; k < g->nrec; k++) {
        const grec_t *gr = &g->recs[k];
        size_t first = gr->start / MARVIN_FPKT_PAYLOAD, last = (gr->end - 1) / MARVIN_FPKT_PAYLOAD;
        int ok = 1;
        for (size_t q = first; q <= last; q++)
            if (p[q].lost || p[q].corrupt)
                ok = 0;
        if (!ok)
            continue;
        expected++;
        if (ri >= nr) {
            bad++;
            continue;
        }
        const rrec_t *r = &rv->r[idx[ri++]];
        int same = r->type == gr->type && r->len == gr->len;
        for (unsigned j = 0; same && j < gr->len; j++)
            if (r->data[j] != content(k, j))
                same = 0;
        if (!same)
            bad++;
    }
    if (bad || ri != nr) {
        printf("FAIL %s: %u records expected, %u received, %u wrong\n", what, expected, nr, bad);
        g_failures++;
    }
    free(idx);
}

/* ------------------------------------------------------------------ delivery */

typedef struct {
    gpkt_t **q[2];
    unsigned n[2], cap[2];
} epq_t;

static void epq_push(epq_t *e, unsigned ep, gpkt_t *p)
{
    if (e->n[ep] == e->cap[ep]) {
        e->cap[ep] = e->cap[ep] ? e->cap[ep] * 2 : 256;
        e->q[ep] = realloc(e->q[ep], e->cap[ep] * sizeof(gpkt_t *));
    }
    e->q[ep][e->n[ep]++] = p;
}

/* Feeds both endpoint queues as transfers of 1..tmax packets, the endpoints' transfers
 * interleaved at random (skew: chance in 16 of switching endpoint), each endpoint in order. */
static void feed_all(marvin_fpkt_t *f, epq_t *e, unsigned tmax, unsigned skew, uint64_t *now)
{
    unsigned pos[2] = { 0, 0 };
    unsigned cur = rnd() & 1;
    uint8_t *buf = malloc((size_t)tmax * MARVIN_FPKT_SIZE);
    while (pos[0] < e->n[0] || pos[1] < e->n[1]) {
        if (pos[cur] >= e->n[cur] || rnd() % 16 < skew)
            cur ^= 1;
        if (pos[cur] >= e->n[cur])
            continue;
        unsigned t = 1 + rnd() % tmax, k = 0;
        while (k < t && pos[cur] < e->n[cur]) {
            gpkt_t *p = e->q[cur][pos[cur]++];
            if (p->lost)
                continue;
            memcpy(buf + (size_t)k * MARVIN_FPKT_SIZE, p->data, MARVIN_FPKT_SIZE);
            if (p->corrupt)
                buf[(size_t)k * MARVIN_FPKT_SIZE + 100] ^= 0x40;
            k++;
        }
        if (k)
            marvin_fpkt_feed(f, cur, buf, (size_t)k * MARVIN_FPKT_SIZE, now ? *now : 0);
        if (now)
            *now += 1;
    }
    free(buf);
}

static void epq_free(epq_t *e)
{
    free(e->q[0]);
    free(e->q[1]);
    memset(e, 0, sizeof(*e));
}

enum { DIST_ALT, DIST_RANDOM, DIST_ONE, DIST_BURST, DIST_OTHER };

static unsigned pick_ep(int dist, unsigned k, unsigned *burst_ep, unsigned *burst_left)
{
    switch (dist) {
    case DIST_ALT: return k & 1;
    case DIST_RANDOM: return rnd() & 1;
    case DIST_ONE: return 0;
    case DIST_OTHER: return 1;
    default:
        if (*burst_left == 0) {
            *burst_ep ^= 1;
            *burst_left = 1 + rnd() % 12;
        }
        (*burst_left)--;
        return *burst_ep;
    }
}

/* ------------------------------------------------------------------ scenarios */

static uint64_t lost_expected(const gpkt_t *p, unsigned np)
{
    /* every lost / corrupt packet below the last delivered one is detected */
    int last = -1;
    for (unsigned k = 0; k < np; k++)
        if (!p[k].lost && !p[k].corrupt)
            last = (int)k;
    uint64_t n = 0;
    for (int k = 0; k < last; k++)
        if (p[k].lost || p[k].corrupt)
            n++;
    return n;
}

static uint64_t dropped_expected(const gpkt_t *p, unsigned np, uint64_t *sat)
{
    uint64_t n = 0;
    *sat = 0;
    for (unsigned k = 0; k < np; k++)
        if (!p[k].lost && !p[k].corrupt) {
            n += p[k].dropped;
            if (p[k].dropped == 63)
                (*sat)++;
        }
    return n;
}

/* Where marvin_fpkt_flush ends the stream: the first missing packet (lost or corrupt) above the lowest
 * of the endpoints' last delivered packets (a read cut at the stop); np when there is none. From it
 * on nothing is delivered, held or not. */
static unsigned stop_cut_from(const gpkt_t *p, unsigned np, unsigned endpoints)
{
    int last_ep[2] = { -1, -1 };
    for (unsigned k = 0; k < np; k++)
        if (!p[k].lost && !p[k].corrupt && p[k].ep < 2)
            last_ep[p[k].ep] = (int)k;
    int low = -1;
    for (unsigned e = 0; e < endpoints && e < 2; e++)
        if (last_ep[e] >= 0 && (low < 0 || last_ep[e] < low))
            low = last_ep[e];
    if (low < 0)
        return np;
    for (unsigned k = (unsigned)low + 1; k < np; k++)
        if (p[k].lost || p[k].corrupt)
            return k;
    return np;
}

/* One stream, distributed as dist, loss_permille packets lost and corrupt_permille corrupted. */
static void run_one(const char *what, int dist, unsigned loss_pm, unsigned corrupt_pm, uint32_t seq0,
                    unsigned tmax, unsigned skew, unsigned endpoints)
{
    gen_t g;
    g_random(&g, MARVIN_FPKT_ST_VIDEO, 0xE, 400000);
    unsigned np;
    gpkt_t *p = g_packets(&g, seq0, 1, &np);
    epq_t e;
    memset(&e, 0, sizeof(e));
    unsigned bep = 0, bleft = 0;
    for (unsigned k = 0; k < np; k++) {
        p[k].ep = endpoints == 1 ? 0 : pick_ep(dist, k, &bep, &bleft);
        /* the first packet is never lost here: the start flag syncs the stream */
        if (k && rnd() % 1000 < loss_pm)
            p[k].lost = 1;
        else if (k && rnd() % 1000 < corrupt_pm)
            p[k].corrupt = 1;
        epq_push(&e, p[k].ep, &p[k]);
    }
    recv_t rv;
    memset(&rv, 0, sizeof(rv));
    marvin_fpkt_config_t cfg = { 0xE, endpoints, 4096, 1000000, on_record, &rv };
    marvin_fpkt_t *f = marvin_fpkt_new(&cfg);
    feed_all(f, &e, tmax, skew, NULL);
    marvin_fpkt_flush(f);
    const marvin_fpkt_stats_t *st = marvin_fpkt_stats(f);
    const marvin_fpkt_stream_stats_t *ss = &st->stream[MARVIN_FPKT_ST_VIDEO];
    unsigned nlost = 0, ncorrupt = 0;
    for (unsigned k = 0; k < np; k++) {
        nlost += p[k].lost;
        ncorrupt += p[k].corrupt;
    }
    /* the stream ends at a read cut at the stop (marvin_fpkt_flush): the packets that came from there on
     * are not handed on; they and the missing ones between them are lost and cut_at_stop */
    unsigned cut_from = stop_cut_from(p, np, endpoints);
    uint64_t want_lost = lost_expected(p, np), want_cut = 0;
    if (cut_from < np) {
        int last = -1;   /* the last packet that came: the flush counts up to it */
        for (unsigned k = 0; k < np; k++)
            if (!p[k].lost && !p[k].corrupt)
                last = (int)k;
        want_lost = 0;
        for (unsigned k = 0; k < cut_from; k++)
            want_lost += p[k].lost || p[k].corrupt;
        if (last >= (int)cut_from)
            want_cut = (uint64_t)last - cut_from + 1;
        want_lost += want_cut;
        for (unsigned k = cut_from; k < np; k++)
            if (!p[k].lost && !p[k].corrupt) {
                p[k].lost = 1;   /* not delivered */
                nlost++;
            }
    }
    char msg[200];
    snprintf(msg, sizeof(msg), "%s: packets", what);
    CHECKEQ(ss->packets, np - nlost - ncorrupt, msg);
    snprintf(msg, sizeof(msg), "%s: lost", what);
    CHECKEQ(ss->lost, want_lost, msg);
    snprintf(msg, sizeof(msg), "%s: cut at the stop", what);
    CHECKEQ(ss->cut_at_stop, want_cut, msg);
    snprintf(msg, sizeof(msg), "%s: crc errors", what);
    CHECKEQ(st->crc_errors[0] + st->crc_errors[1], ncorrupt, msg);
    uint64_t sat;
    uint64_t dr = dropped_expected(p, np, &sat);
    snprintf(msg, sizeof(msg), "%s: dropped", what);
    CHECKEQ(ss->dropped, dr, msg);
    CHECKEQ(ss->drop_saturated, sat, msg);
    snprintf(msg, sizeof(msg), "%s: framing errors", what);
    CHECKEQ(ss->framing_errors, 0, msg);
    CHECKEQ(ss->duplicates, 0, msg);
    CHECKEQ(ss->held, 0, msg);
    if (!nlost && !ncorrupt) {
        snprintf(msg, sizeof(msg), "%s: records", what);
        CHECKEQ(ss->records, g.nrec, msg);
        CHECKEQ(ss->skipped_bytes, 0, msg);
    }
    check_records(what, &g, p, &rv, MARVIN_FPKT_ST_VIDEO);
    marvin_fpkt_free(f);
    recv_free(&rv);
    epq_free(&e);
    free(p);
    g_free(&g);
}

/* Records crafted so that a header starts at byte 499 (split across packets), one ends exactly
 * at a packet end, one spans several packets (offset 0x3ff), one is 0 bytes long. */
static void test_crafted(void)
{
    gen_t g;
    memset(&g, 0, sizeof(g));
    g.stream = MARVIN_FPKT_ST_TEST;
    g.design = 0xD;
    g_record(&g, 1, 497);          /* bytes 0..498 */
    g_record(&g, 2, 10);           /* header at 499 and 500 */
    g_record(&g, 3, 0);            /* a bare header */
    g_record(&g, 4, (unsigned)(1000 - g.n - 2));  /* ends exactly at the end of packet 1 */
    g_record(&g, 5, 4095);         /* packet 2 offset 0, then packets with 0x3ff */
    g_record(&g, 15, 3);
    g_pad_to_packet_end(&g);
    unsigned np;
    gpkt_t *p = g_packets(&g, 0, 1, &np);
    marvin_fpkt_header_t h;
    /* packet 1 starts with the second header byte of record 2: its first boundary is record 3 */
    CHECK(marvin_fpkt_parse_header(p[1].data, 0, &h) == MARVIN_FPKT_OK && h.offset == 11, "crafted: split header");
    CHECK(marvin_fpkt_parse_header(p[2].data, 0, &h) == MARVIN_FPKT_OK && h.offset == 0, "crafted: packet end");
    CHECK(marvin_fpkt_parse_header(p[3].data, 0, &h) == MARVIN_FPKT_OK && h.offset == MARVIN_FPKT_NO_BOUNDARY,
          "crafted: 0x3ff");
    recv_t rv;
    memset(&rv, 0, sizeof(rv));
    marvin_fpkt_config_t cfg = { 0, 1, 0, 0, on_record, &rv };
    marvin_fpkt_t *f = marvin_fpkt_new(&cfg);
    for (unsigned k = 0; k < np; k++)
        marvin_fpkt_feed(f, 0, p[k].data, MARVIN_FPKT_SIZE, 0);
    marvin_fpkt_flush(f);
    CHECKEQ(rv.n, 6, "crafted: records");
    check_records("crafted", &g, p, &rv, MARVIN_FPKT_ST_TEST);
    CHECKEQ(marvin_fpkt_stats(f)->stream[MARVIN_FPKT_ST_TEST].pad_bytes, g.n - g.recs[5].end, "crafted: pads");
    marvin_fpkt_free(f);
    recv_free(&rv);

    /* every single packet lost in turn: records outside it survive, resync at the offset */
    for (unsigned lose = 1; lose < np; lose++) {
        memset(&rv, 0, sizeof(rv));
        f = marvin_fpkt_new(&cfg);
        for (unsigned k = 0; k < np; k++) {
            p[k].lost = k == lose;
            if (!p[k].lost)
                marvin_fpkt_feed(f, 0, p[k].data, MARVIN_FPKT_SIZE, 0);
        }
        marvin_fpkt_flush(f);
        char msg[64];
        snprintf(msg, sizeof(msg), "crafted, packet %u lost", lose);
        check_records(msg, &g, p, &rv, MARVIN_FPKT_ST_TEST);
        CHECKEQ(marvin_fpkt_stats(f)->stream[MARVIN_FPKT_ST_TEST].lost, lose < np - 1 ? 1 : 0, msg);
        CHECKEQ(marvin_fpkt_stats(f)->stream[MARVIN_FPKT_ST_TEST].framing_errors, 0, msg);
        marvin_fpkt_free(f);
        recv_free(&rv);
        p[lose].lost = 0;
    }
    free(p);
    g_free(&g);
}

static void test_crc_and_headers(void)
{
    CHECKEQ(marvin_fpkt_crc32(0, "123456789", 9), 0xCBF43926u, "crc32 check value");
    CHECKEQ(marvin_fpkt_crc32(marvin_fpkt_crc32(0, "1234", 4), "56789", 5), 0xCBF43926u, "crc32 continued");

    uint8_t pay[MARVIN_FPKT_PAYLOAD], pkt[MARVIN_FPKT_SIZE];
    memset(pay, 0, sizeof(pay));
    marvin_fpkt_header_t h = { 7, 3, 0xE, 1, 0x12345678u, 0x3ff, 63 }, o;
    marvin_fpkt_build(pkt, &h, pay);
    CHECK(marvin_fpkt_parse_header(pkt, 0, &o) == MARVIN_FPKT_OK, "header ok");
    CHECK(o.stream == 7 && o.flags == 3 && o.design == 0xE && o.version == 1 && o.seq == 0x12345678u &&
          o.offset == 0x3ff && o.dropped == 63, "header fields");
    CHECK(pkt[2] == 0x78 && pkt[5] == 0x12 && pkt[6] == 0xff && pkt[7] == 0xff, "header byte layout");
    CHECK(marvin_fpkt_parse_header(pkt, MARVIN_FPKT_DESIGN_DV, &o) == MARVIN_FPKT_BAD_DESIGN, "design mismatch");
    pkt[300] ^= 1;
    CHECK(marvin_fpkt_parse_header(pkt, 0, &o) == MARVIN_FPKT_BAD_CRC, "crc error");
    h.version = 2;
    marvin_fpkt_build(pkt, &h, pay);
    CHECK(marvin_fpkt_parse_header(pkt, 0, &o) == MARVIN_FPKT_BAD_VERSION, "version");
    /* acap / araw: format version 2 */
    static const unsigned an[2] = { MARVIN_FPKT_DESIGN_ACAP, MARVIN_FPKT_DESIGN_ARAW };
    for (unsigned i = 0; i < 2; i++) {
        h.design = an[i];
        h.version = 2;
        marvin_fpkt_build(pkt, &h, pay);
        CHECK(marvin_fpkt_parse_header(pkt, 0, &o) == MARVIN_FPKT_OK, "acap / araw: version 2");
        h.version = 1;
        marvin_fpkt_build(pkt, &h, pay);
        CHECK(marvin_fpkt_parse_header(pkt, 0, &o) == MARVIN_FPKT_BAD_VERSION, "acap / araw: another");
    }
    h.version = 1;
    h.design = 0;
    marvin_fpkt_build(pkt, &h, pay);
    CHECK(marvin_fpkt_parse_header(pkt, 0, &o) == MARVIN_FPKT_BAD_DESIGN, "design 0");
    h.design = 0xF;
    marvin_fpkt_build(pkt, &h, pay);
    CHECK(marvin_fpkt_parse_header(pkt, 0, &o) == MARVIN_FPKT_BAD_DESIGN, "design F");
    h.design = 1;
    h.offset = 500;
    marvin_fpkt_build(pkt, &h, pay);
    CHECK(marvin_fpkt_parse_header(pkt, 0, &o) == MARVIN_FPKT_BAD_OFFSET, "offset 500");
    h.offset = 0;
    h.stream = 9;
    marvin_fpkt_build(pkt, &h, pay);
    CHECK(marvin_fpkt_parse_header(pkt, 0, &o) == MARVIN_FPKT_BAD_STREAM, "stream 9");

    /* counted in the stats, and a transfer that is not whole packets */
    marvin_fpkt_t *f = marvin_fpkt_new(NULL);
    uint8_t two[MARVIN_FPKT_SIZE * 2 + 100];
    memset(two, 0, sizeof(two));
    memcpy(two, pkt, MARVIN_FPKT_SIZE);     /* stream 9: bad header */
    h.stream = 0;
    marvin_fpkt_build(two + MARVIN_FPKT_SIZE, &h, pay);
    two[MARVIN_FPKT_SIZE + 10] ^= 0xff;    /* crc */
    marvin_fpkt_feed(f, 1, two, sizeof(two), 0);
    const marvin_fpkt_stats_t *st = marvin_fpkt_stats(f);
    CHECKEQ(st->bad_headers, 1, "bad header counted");
    CHECKEQ(st->crc_errors[1], 1, "crc counted on EP 0x86");
    CHECKEQ(st->short_bytes, 100, "short bytes");
    CHECKEQ(st->packets[1], 2, "packets per endpoint");
    marvin_fpkt_free(f);
}

/* Header byte 0 b3:2: the FPGA FIFO's fill quartile (docs/reference/device-buffers.md), counted per
 * stream; the records are unaffected. */
static void test_fill_quartiles(void)
{
    gen_t g;
    memset(&g, 0, sizeof(g));
    g.stream = MARVIN_FPKT_ST_ISO;
    g.design = MARVIN_FPKT_DESIGN_DV;
    for (int r = 0; r < 12; r++)
        g_record(&g, 1, 480);
    g_pad_to_packet_end(&g);
    unsigned np;
    gpkt_t *p = g_packets(&g, 0, 1, &np);
    unsigned want[4] = { 0, 0, 0, 0 };
    for (unsigned k = 0; k < np; k++) {
        marvin_fpkt_header_t h;
        CHECK(marvin_fpkt_parse_header(p[k].data, 0, &h) == MARVIN_FPKT_OK, "quartiles: header");
        unsigned q = (k * 7u) % 4u;
        h.flags |= q << 2;
        want[q]++;
        marvin_fpkt_build(p[k].data, &h, g.bytes + (size_t)k * MARVIN_FPKT_PAYLOAD);
        CHECK(marvin_fpkt_parse_header(p[k].data, 0, &h) == MARVIN_FPKT_OK && MARVIN_FPKT_FLAG_FILLQ(h.flags) == q,
              "quartiles: parsed back");
    }
    recv_t rv;
    memset(&rv, 0, sizeof(rv));
    marvin_fpkt_config_t cfg = { 0, 2, 0, 0, on_record, &rv };
    marvin_fpkt_t *f = marvin_fpkt_new(&cfg);
    for (unsigned k = 0; k < np; k++)
        marvin_fpkt_feed(f, k & 1, p[k].data, MARVIN_FPKT_SIZE, 0);
    const marvin_fpkt_stream_stats_t *ss = &marvin_fpkt_stats(f)->stream[MARVIN_FPKT_ST_ISO];
    for (unsigned q = 0; q < 4; q++)
        CHECKEQ(ss->fillq[q], want[q], "quartiles counted");
    CHECKEQ(ss->records, 12, "quartiles: the records unaffected");
    CHECKEQ(ss->framing_errors, 0, "quartiles: no framing error");
    marvin_fpkt_free(f);
    recv_free(&rv);
    free(p);
    g_free(&g);
}

/* A packet whose offset disagrees with the record stream (good CRC): framing error, resync. */
static void test_framing_error(void)
{
    gen_t g;
    memset(&g, 0, sizeof(g));
    g.stream = MARVIN_FPKT_ST_STATUS;
    g.design = MARVIN_FPKT_DESIGN_DV;
    g_record(&g, 1, 600);        /* 0..601: packet 1 offset 102 */
    g_record(&g, 2, 50);         /* 602..653 */
    g_record(&g, 3, 900);
    g_record(&g, 4, 5);
    g_pad_to_packet_end(&g);
    unsigned np;
    gpkt_t *p = g_packets(&g, 0, 1, &np);
    /* rebuild packet 1 with a wrong offset */
    marvin_fpkt_header_t h;
    CHECK(marvin_fpkt_parse_header(p[1].data, 0, &h) == MARVIN_FPKT_OK && h.offset == 102, "framing: offset");
    h.offset = 154;   /* the start of record 3, as if record 1 had ended later */
    marvin_fpkt_build(p[1].data, &h, g.bytes + MARVIN_FPKT_PAYLOAD);
    recv_t rv;
    memset(&rv, 0, sizeof(rv));
    marvin_fpkt_config_t cfg = { 0, 2, 0, 0, on_record, &rv };
    marvin_fpkt_t *f = marvin_fpkt_new(&cfg);
    for (unsigned k = 0; k < np; k++)
        marvin_fpkt_feed(f, k & 1, p[k].data, MARVIN_FPKT_SIZE, 0);
    marvin_fpkt_flush(f);
    const marvin_fpkt_stream_stats_t *ss = &marvin_fpkt_stats(f)->stream[0];
    CHECKEQ(ss->framing_errors, 1, "framing: counted");
    CHECKEQ(ss->broken_records, 1, "framing: record 1 thrown away");
    /* record 3 (resync at 152) and record 4 come out */
    CHECKEQ(rv.n, 2, "framing: records after resync");
    CHECK(rv.n == 2 && rv.r[0].type == 3 && rv.r[0].len == 900 && rv.r[1].type == 4, "framing: which records");
    marvin_fpkt_free(f);
    recv_free(&rv);
    free(p);
    g_free(&g);
}

/* Two streams interleaved on the endpoints (the X-on-EP2 / Y-on-EP6 pattern included), losses. */
static void test_two_streams(int pattern)
{
    gen_t ga, gb;
    g_random(&ga, MARVIN_FPKT_ST_AUDIO, MARVIN_FPKT_DESIGN_ACAP, 150000);
    g_random(&gb, MARVIN_FPKT_ST_RAW, MARVIN_FPKT_DESIGN_ACAP, 300000);
    unsigned na, nb;
    gpkt_t *pa = g_packets(&ga, 100, 1, &na);
    gpkt_t *pb = g_packets(&gb, 0xfffffff0u, 1, &nb);   /* wraps */
    epq_t e;
    memset(&e, 0, sizeof(e));
    unsigned ia = 0, ib = 0, k = 0;
    while (ia < na || ib < nb) {
        gpkt_t *p;
        int take_a = ia < na && (ib >= nb || (pattern ? (k & 1) == 0 : (rnd() % 3) == 0));
        p = take_a ? &pa[ia++] : &pb[ib++];
        p->ep = pattern ? (k & 1) : rnd() & 1;   /* pattern: A always on EP2, B always on EP6 */
        if (k > 2 && rnd() % 200 == 0)
            p->lost = 1;
        epq_push(&e, p->ep, p);
        k++;
    }
    recv_t rv;
    memset(&rv, 0, sizeof(rv));
    marvin_fpkt_config_t cfg = { MARVIN_FPKT_DESIGN_ACAP, 2, 4096, 50, on_record, &rv };
    marvin_fpkt_t *f = marvin_fpkt_new(&cfg);
    uint64_t now = 0;
    feed_all(f, &e, 32, 4, &now);
    marvin_fpkt_flush(f);
    const marvin_fpkt_stats_t *st = marvin_fpkt_stats(f);
    const char *what = pattern ? "two streams, fixed endpoints" : "two streams, random";
    CHECKEQ(st->stream[MARVIN_FPKT_ST_AUDIO].lost, lost_expected(pa, na), what);
    CHECKEQ(st->stream[MARVIN_FPKT_ST_RAW].lost, lost_expected(pb, nb), what);
    check_records(what, &ga, pa, &rv, MARVIN_FPKT_ST_AUDIO);
    check_records(what, &gb, pb, &rv, MARVIN_FPKT_ST_RAW);
    marvin_fpkt_free(f);
    recv_free(&rv);
    epq_free(&e);
    free(pa);
    free(pb);
    g_free(&ga);
    g_free(&gb);
}

/* A loss on a stream that only ever uses EP2: the other endpoint never moves past it, so only the
 * timeout settles it (marvin_fpkt_poll). Until then the packets after it are held. */
static void test_timeout(void)
{
    gen_t g;
    g_random(&g, MARVIN_FPKT_ST_MONITOR, 0xD, 20000);
    unsigned np;
    gpkt_t *p = g_packets(&g, 0, 1, &np);
    recv_t rv;
    memset(&rv, 0, sizeof(rv));
    marvin_fpkt_config_t cfg = { 0, 2, 0, 200, on_record, &rv };
    marvin_fpkt_t *f = marvin_fpkt_new(&cfg);
    p[5].lost = 1;
    for (unsigned k = 0; k < np; k++)
        if (!p[k].lost)
            marvin_fpkt_feed(f, 0, p[k].data, MARVIN_FPKT_SIZE, 1000 + k);
    const marvin_fpkt_stream_stats_t *ss = &marvin_fpkt_stats(f)->stream[MARVIN_FPKT_ST_MONITOR];
    CHECKEQ(ss->packets, 5, "timeout: delivered before the gap");
    CHECKEQ(ss->held, np - 6, "timeout: held after the gap");
    marvin_fpkt_poll(f, 1000 + 6 + 150);
    CHECKEQ(ss->lost, 0, "timeout: not yet");
    marvin_fpkt_poll(f, 1000 + 6 + 200);
    CHECKEQ(ss->lost, 1, "timeout: given up");
    CHECKEQ(ss->lost_by_timeout, 1, "timeout: counted as such");
    CHECKEQ(ss->packets, np - 1, "timeout: the rest delivered");
    CHECKEQ(ss->held, 0, "timeout: nothing held");
    check_records("timeout", &g, p, &rv, MARVIN_FPKT_ST_MONITOR);
    marvin_fpkt_free(f);
    recv_free(&rv);

    /* the same with the other endpoint active: settled at once by the two-endpoint rule */
    memset(&rv, 0, sizeof(rv));
    f = marvin_fpkt_new(&cfg);
    for (unsigned k = 0; k < np; k++)
        if (!p[k].lost)
            marvin_fpkt_feed(f, k & 1, p[k].data, MARVIN_FPKT_SIZE, 1000);
    ss = &marvin_fpkt_stats(f)->stream[MARVIN_FPKT_ST_MONITOR];
    CHECKEQ(ss->lost, 1, "two-endpoint rule");
    CHECKEQ(ss->lost_by_timeout, 0, "two-endpoint rule, no timeout");
    CHECKEQ(ss->held, 0, "two-endpoint rule: nothing held");
    marvin_fpkt_free(f);
    recv_free(&rv);
    free(p);
    g_free(&g);
}

/* The round-13 stop artefact (docs/reference/fpga-acap.md#usb-loss-findings): at the stop, one endpoint's last read was cancelled
 * and its data not delivered, while the other endpoint delivered packets past it. The flush ends the
 * stream at the first of those gaps: they and the packets past them are lost and cut_at_stop, none of
 * them delivered (records with holes, araw audio filled for each); a loss in mid-stream (decided by
 * the two-endpoint rule while streaming) is not cut_at_stop. */
static void test_cut_at_stop(void)
{
    gen_t g;
    g_random(&g, MARVIN_FPKT_ST_VIDEO, MARVIN_FPKT_DESIGN_ACAP, 60000);
    unsigned np;
    gpkt_t *p = g_packets(&g, 100, 1, &np);
    CHECK(np > 40, "cut: enough packets");
    recv_t rv;
    memset(&rv, 0, sizeof(rv));
    marvin_fpkt_config_t cfg = { 0, 2, 0, 1000, on_record, &rv };
    marvin_fpkt_t *f = marvin_fpkt_new(&cfg);
    p[7].lost = 1;                       /* a real loss in mid-stream */
    unsigned cut = 0;
    for (unsigned k = np - 20; k < np; k++)
        if (k & 1) {                     /* EP 0x86's last read: cancelled, not delivered */
            p[k].lost = 1;
            cut++;
        }
    for (unsigned k = 0; k < np; k++)
        if (!p[k].lost)
            marvin_fpkt_feed(f, k & 1, p[k].data, MARVIN_FPKT_SIZE, 1000);
    const marvin_fpkt_stream_stats_t *ss = &marvin_fpkt_stats(f)->stream[MARVIN_FPKT_ST_VIDEO];
    CHECKEQ(ss->lost, 1, "cut: only the mid-stream loss while streaming (the per-second 'lost')");
    CHECKEQ(ss->cut_at_stop, 0, "cut: nothing cut before the flush");
    marvin_fpkt_flush(f);
    /* the stream ends at the first cut packet (EP 0x86's first one past its last delivered): it, the
     * other cut ones and the packets EP 0x82 sent past it (held, not delivered) are cut_at_stop */
    unsigned first_cut = np, last_fed = 0;
    for (unsigned k = 0; k < np; k++) {
        if (p[k].lost && k != 7 && first_cut == np)
            first_cut = k;
        if (!p[k].lost)
            last_fed = k;
    }
    unsigned tail = last_fed - first_cut + 1;
    CHECK(tail >= cut && tail < cut + 12, "cut: the cut ones and the few EP 0x82 sent past them");
    CHECKEQ(ss->lost, 1 + tail, "cut: the flush ends the stream at the first gap above EP 0x86's last packet");
    CHECKEQ(ss->cut_at_stop, tail, "cut: from there everything counts as cut at the stop");
    CHECKEQ(ss->lost - ss->cut_at_stop, 1, "cut: the real loss stays apart");
    CHECKEQ(ss->packets, first_cut - 1, "cut: delivered up to the first cut packet (less the mid-stream loss)");
    marvin_fpkt_free(f);
    recv_free(&rv);

    /* the same stop with the cancelled read's data delivered (marvin_hw_fpkt_read_loop now does): nothing
     * cut, only the real loss */
    memset(&rv, 0, sizeof(rv));
    f = marvin_fpkt_new(&cfg);
    for (unsigned k = 0; k < np; k++)
        if (k != 7)
            marvin_fpkt_feed(f, k & 1, p[k].data, MARVIN_FPKT_SIZE, 1000);
    marvin_fpkt_flush(f);
    ss = &marvin_fpkt_stats(f)->stream[MARVIN_FPKT_ST_VIDEO];
    CHECKEQ(ss->lost, 1, "cut: with the partial reads delivered, only the real loss");
    CHECKEQ(ss->cut_at_stop, 0, "cut: none");
    marvin_fpkt_free(f);
    recv_free(&rv);
    free(p);
    g_free(&g);
}

/* A hold limit smaller than the skew between the endpoints: losses are forced (counted), records
 * stay consistent (no wrong record comes out). */
static void test_small_window(void)
{
    gen_t g;
    g_random(&g, MARVIN_FPKT_ST_ISO, MARVIN_FPKT_DESIGN_DV, 200000);
    unsigned np;
    gpkt_t *p = g_packets(&g, 0, 1, &np);
    epq_t e;
    memset(&e, 0, sizeof(e));
    for (unsigned k = 0; k < np; k++)
        epq_push(&e, k & 1, &p[k]);
    recv_t rv;
    memset(&rv, 0, sizeof(rv));
    marvin_fpkt_config_t cfg = { 0, 2, 16, 1000000, on_record, &rv };
    marvin_fpkt_t *f = marvin_fpkt_new(&cfg);
    /* all of EP2 first, then all of EP6 */
    uint8_t *buf = malloc(MARVIN_FPKT_SIZE);
    for (unsigned ep = 0; ep < 2; ep++)
        for (unsigned i = 0; i < e.n[ep]; i++) {
            memcpy(buf, e.q[ep][i]->data, MARVIN_FPKT_SIZE);
            marvin_fpkt_feed(f, ep, buf, MARVIN_FPKT_SIZE, 0);
        }
    marvin_fpkt_flush(f);
    const marvin_fpkt_stream_stats_t *ss = &marvin_fpkt_stats(f)->stream[MARVIN_FPKT_ST_ISO];
    CHECK(ss->lost > 0, "small window: forced losses");
    CHECKEQ(ss->lost, ss->lost_by_timeout, "small window: all forced");
    CHECKEQ(ss->packets + ss->lost - (ss->duplicates ? 0 : 0), np, "small window: every seq accounted for");
    CHECKEQ(ss->duplicates, np - ss->packets, "small window: late ones counted as duplicates");
    /* whatever came out is right: each received record matches a generated one, in order */
    unsigned k = 0, bad = 0;
    for (unsigned i = 0; i < rv.n; i++) {
        while (k < g.nrec && !(g.recs[k].type == rv.r[i].type && g.recs[k].len == rv.r[i].len &&
                               (!rv.r[i].len || rv.r[i].data[0] == content(k, 0))))
            k++;
        if (k == g.nrec)
            bad++;
        else
            k++;
    }
    CHECKEQ(bad, 0, "small window: no wrong record");
    free(buf);
    marvin_fpkt_free(f);
    recv_free(&rv);
    epq_free(&e);
    free(p);
    g_free(&g);
}

/* A stream that is restarted (start flag, seq 0 again) in the same context, and one that is joined
 * in the middle (no start flag). */
static void test_restart_and_join(void)
{
    gen_t g1, g2;
    g_random(&g1, MARVIN_FPKT_ST_TEST, 0xE, 50000);
    g_random(&g2, MARVIN_FPKT_ST_TEST, 0xE, 50000);
    unsigned n1, n2;
    gpkt_t *p1 = g_packets(&g1, 0, 1, &n1);
    gpkt_t *p2 = g_packets(&g2, 0, 1, &n2);
    recv_t rv;
    memset(&rv, 0, sizeof(rv));
    marvin_fpkt_config_t cfg = { 0, 2, 0, 0, on_record, &rv };
    marvin_fpkt_t *f = marvin_fpkt_new(&cfg);
    for (unsigned k = 0; k < n1; k++)
        marvin_fpkt_feed(f, k & 1, p1[k].data, MARVIN_FPKT_SIZE, 0);
    unsigned r1 = rv.n;
    /* second run, start packet first */
    marvin_fpkt_feed(f, 0, p2[0].data, MARVIN_FPKT_SIZE, 0);
    for (unsigned k = 1; k < n2; k++)
        marvin_fpkt_feed(f, k & 1, p2[k].data, MARVIN_FPKT_SIZE, 0);
    marvin_fpkt_flush(f);
    const marvin_fpkt_stream_stats_t *ss = &marvin_fpkt_stats(f)->stream[MARVIN_FPKT_ST_TEST];
    CHECKEQ(ss->restarts, 2, "restart: counted");
    CHECKEQ(ss->lost, 0, "restart: nothing lost");
    CHECKEQ(ss->duplicates, 0, "restart: no duplicates");
    CHECKEQ(rv.n, g1.nrec + g2.nrec, "restart: all records of both runs");
    CHECKEQ(r1, g1.nrec, "restart: first run complete before the second");
    marvin_fpkt_free(f);
    recv_free(&rv);

    /* start flag arriving after a later packet of the same run (fresh context) */
    memset(&rv, 0, sizeof(rv));
    f = marvin_fpkt_new(&cfg);
    marvin_fpkt_feed(f, 1, p2[1].data, MARVIN_FPKT_SIZE, 0);
    marvin_fpkt_feed(f, 1, p2[3].data, MARVIN_FPKT_SIZE, 0);
    marvin_fpkt_feed(f, 0, p2[0].data, MARVIN_FPKT_SIZE, 0);
    marvin_fpkt_feed(f, 0, p2[2].data, MARVIN_FPKT_SIZE, 0);
    for (unsigned k = 4; k < n2; k++)
        marvin_fpkt_feed(f, k & 1, p2[k].data, MARVIN_FPKT_SIZE, 0);
    marvin_fpkt_flush(f);
    ss = &marvin_fpkt_stats(f)->stream[MARVIN_FPKT_ST_TEST];
    CHECKEQ(ss->lost, 0, "late start flag: nothing lost");
    CHECKEQ(rv.n, g2.nrec, "late start flag: all records");
    check_records("late start flag", &g2, p2, &rv, MARVIN_FPKT_ST_TEST);
    marvin_fpkt_free(f);
    recv_free(&rv);

    /* joined in the middle: no start flag; packet 41 arrives on EP6 before 40 on EP2 */
    memset(&rv, 0, sizeof(rv));
    f = marvin_fpkt_new(&cfg);
    marvin_fpkt_feed(f, 1, p2[41].data, MARVIN_FPKT_SIZE, 0);
    marvin_fpkt_feed(f, 1, p2[43].data, MARVIN_FPKT_SIZE, 0);
    marvin_fpkt_feed(f, 0, p2[40].data, MARVIN_FPKT_SIZE, 0);
    for (unsigned k = 42; k < n2; k++)
        if (k != 43)
            marvin_fpkt_feed(f, k & 1, p2[k].data, MARVIN_FPKT_SIZE, 0);
    marvin_fpkt_flush(f);
    ss = &marvin_fpkt_stats(f)->stream[MARVIN_FPKT_ST_TEST];
    CHECKEQ(ss->lost, 0, "join: nothing lost");
    CHECKEQ(ss->packets, n2 - 40, "join: from packet 40");
    for (unsigned k = 0; k < 40; k++)
        p2[k].lost = 1;
    check_records("join", &g2, p2, &rv, MARVIN_FPKT_ST_TEST);
    marvin_fpkt_free(f);
    recv_free(&rv);

    /* joined, EP2 first: 40 and 42 held, then 41 on EP6 settles the start at the lowest (40) */
    memset(&rv, 0, sizeof(rv));
    f = marvin_fpkt_new(&cfg);
    marvin_fpkt_feed(f, 0, p2[40].data, MARVIN_FPKT_SIZE, 0);
    marvin_fpkt_feed(f, 0, p2[42].data, MARVIN_FPKT_SIZE, 0);
    ss = &marvin_fpkt_stats(f)->stream[MARVIN_FPKT_ST_TEST];
    CHECKEQ(ss->packets, 0, "join 2: held until both endpoints spoke");
    marvin_fpkt_feed(f, 1, p2[41].data, MARVIN_FPKT_SIZE, 0);
    CHECKEQ(ss->packets, 3, "join 2: 40, 41, 42 delivered");
    for (unsigned k = 43; k < n2; k++)
        marvin_fpkt_feed(f, k & 1, p2[k].data, MARVIN_FPKT_SIZE, 0);
    marvin_fpkt_flush(f);
    CHECKEQ(ss->lost, 0, "join 2: nothing lost");
    CHECKEQ(ss->packets, n2 - 40, "join 2: from packet 40");
    check_records("join 2", &g2, p2, &rv, MARVIN_FPKT_ST_TEST);
    marvin_fpkt_free(f);
    recv_free(&rv);

    /* joined, only one endpoint ever speaks: started by the timeout at the lowest held */
    memset(&rv, 0, sizeof(rv));
    marvin_fpkt_config_t cfg_t = cfg;
    cfg_t.timeout_ms = 100;
    f = marvin_fpkt_new(&cfg_t);
    marvin_fpkt_feed(f, 0, p2[41].data, MARVIN_FPKT_SIZE, 10);
    marvin_fpkt_feed(f, 0, p2[40].data, MARVIN_FPKT_SIZE, 20);  /* (not in order on one endpoint: still the lowest) */
    marvin_fpkt_feed(f, 0, p2[42].data, MARVIN_FPKT_SIZE, 50);
    ss = &marvin_fpkt_stats(f)->stream[MARVIN_FPKT_ST_TEST];
    CHECKEQ(ss->packets, 0, "join 3: held");
    marvin_fpkt_poll(f, 110);
    CHECKEQ(ss->packets, 3, "join 3: started by the timeout");
    CHECKEQ(ss->next_seq, 43, "join 3: next");
    marvin_fpkt_free(f);
    recv_free(&rv);
    free(p1);
    free(p2);
    g_free(&g1);
    g_free(&g2);
}

static void test_lint(void)
{
    const char *img = "test_marvin_fpkt_image.rbf", *lint = "test_marvin_fpkt_image.rbf.lint";
    remove(lint);
    FILE *fp = fopen(img, "wb");
    CHECK(fp != NULL, "lint: create image");
    if (!fp)
        return;
    for (int i = 0; i < 78422; i++)
        fputc((i * 37) & 0xff, fp);
    fclose(fp);
    uint32_t crc = 0;
    CHECK(marvin_fpkt_lint_check(img, &crc) == MARVIN_FPKT_LINT_MISSING, "lint: missing");
    char hex[16];
    snprintf(hex, sizeof(hex), "%08x\n", crc);
    fp = fopen(lint, "w");
    fputs(hex, fp);
    fclose(fp);
    CHECK(marvin_fpkt_lint_check(img, NULL) == MARVIN_FPKT_LINT_OK, "lint: ok");
    fp = fopen(lint, "w");
    fprintf(fp, "%08x\n", crc ^ 1);
    fclose(fp);
    CHECK(marvin_fpkt_lint_check(img, NULL) == MARVIN_FPKT_LINT_MISMATCH, "lint: mismatch");
    fp = fopen(lint, "w");
    fputs("PASS\n", fp);
    fclose(fp);
    CHECK(marvin_fpkt_lint_check(img, NULL) == MARVIN_FPKT_LINT_MISMATCH, "lint: garbage");
    CHECK(marvin_fpkt_lint_check("no_such_image.rbf", NULL) == MARVIN_FPKT_LINT_NO_IMAGE, "lint: no image");

    /* the four-line format */
    marvin_fpkt_lint_t l;
    fp = fopen(lint, "w");
    fprintf(fp, "%08x\nallow=1,2,3,4,5,6,7,144,127,128,130,131,132\nod=143\npullup=\n", crc);
    fclose(fp);
    CHECK(marvin_fpkt_lint_read(img, &l) == MARVIN_FPKT_LINT_OK, "lint4: ok");
    CHECK(l.has_lists && l.nallow == 13 && l.allow[7] == 144 && l.nod == 1 && l.od[0] == 143 && l.npullup == 0,
          "lint4: lists");
    CHECK(marvin_fpkt_lint_check(img, NULL) == MARVIN_FPKT_LINT_OK, "lint4: check accepts it");
    remove(lint);
    remove(img);

    /* text parser */
    CHECK(marvin_fpkt_lint_parse("0000abcd\r\nallow=1, 2,144\r\nod=\r\npullup=7\r\n", 0xabcd, &l) == MARVIN_FPKT_LINT_OK &&
          l.nallow == 3 && l.allow[2] == 144 && l.nod == 0 && l.npullup == 1, "lint parse: CRLF, spaces");
    CHECK(marvin_fpkt_lint_parse("0000abcd\nallow=1,2,54\nod=143\n", 0xabcd, &l) == MARVIN_FPKT_LINT_OK &&
          l.nallow == 3 && l.allow[2] == 54 && l.nod == 1, "lint parse: no pullup= line");
    CHECK(marvin_fpkt_lint_parse("0000abcd\nallow=1,2\nod=143,142\n", 0xabcd, &l) == MARVIN_FPKT_LINT_OK &&
          l.nod == 2 && l.od[1] == 142, "lint parse: two open-drain pads");
    CHECK(marvin_fpkt_lint_parse("0000abcd\n", 0xabcd, &l) == MARVIN_FPKT_LINT_OK && !l.has_lists,
          "lint parse: old format, no lists");
    CHECK(marvin_fpkt_lint_parse("0000abcd\nallow=1,x\n", 0xabcd, &l) == MARVIN_FPKT_LINT_MISMATCH, "lint parse: bad list");
    CHECK(marvin_fpkt_lint_parse("0000abcd\nallow=1\nod=143\npullup=\ndrive= araw_pll \ndrive_table=dd64fbb499bc4915\n", 0xabcd,
                                 &l) == MARVIN_FPKT_LINT_OK && !strcmp(l.drive, "araw_pll"), "lint parse: drive=");
    CHECK(marvin_fpkt_lint_parse("0000abcd\nallow=1\n", 0xabcd, &l) == MARVIN_FPKT_LINT_OK && l.drive[0] == 0,
          "lint parse: no drive=");
    CHECK(marvin_fpkt_lint_parse("0000abcd\nallow=1,,2\n", 0xabcd, &l) == MARVIN_FPKT_LINT_MISMATCH, "lint parse: empty item");
    CHECK(marvin_fpkt_lint_parse("0000abcd\nnonsense\n", 0xabcd, &l) == MARVIN_FPKT_LINT_MISMATCH, "lint parse: no key");
    CHECK(marvin_fpkt_lint_parse("0000abcd\nallow=\nfuture=1\n", 0xabcd, &l) == MARVIN_FPKT_LINT_OK && l.has_lists &&
          l.nallow == 0, "lint parse: empty allow, unknown key");
    /* lint_rbf.py since 2026-12-19: drive= and drive_table= after the lists (ignored here) */
    CHECK(marvin_fpkt_lint_parse("0000abcd\nallow=1,2,57\nod=143\npullup=\ndrive=acap_diag\ndrive_table=dd64fbb499bc4915\n",
                                 0xabcd, &l) == MARVIN_FPKT_LINT_OK && l.has_lists && l.nallow == 3 && l.nod == 1,
          "lint parse: drive + table hash lines");
    CHECK(marvin_fpkt_lint_parse("0000abce\nallow=1\n", 0xabcd, &l) == MARVIN_FPKT_LINT_MISMATCH, "lint parse: crc");
    CHECK(marvin_fpkt_lint_parse("", 0xabcd, &l) == MARVIN_FPKT_LINT_MISMATCH, "lint parse: empty");
}

static void test_cfg_guard(void)
{
    const uint8_t w81[] = { 0x81, 0x02, 0x00, 0x00, 0x01 };
    const uint8_t wee[] = { 0x01, 0xa2, 0x03, 0x00, 0x00, 0x55 };
    const uint8_t wa0[] = { 0x01, 0xa0, 0x02, 0x00, 0x00 };
    /* the EEPROM block: at most one address byte in a read's write phase (review 2026-12-18): the
     * Deluxe's 1-byte-address ID EEPROM read is allowed, the 500/700's 2-byte random read is not */
    const uint8_t rd_ok[] = { 0x02, 0xa0, 0x08, 0x01, 0x74 };
    const uint8_t rd_2addr[] = { 0x02, 0xa2, 0x20, 0x02, 0x1f, 0xe8 };
    const uint8_t rd_bad[] = { 0x02, 0xa2, 0x20, 0x03, 0x1f, 0xe8, 0x00 };
    const uint8_t fpga_w[] = { 0x01, 0xf0, 0x02, 0x04, 0x01 };
    const uint8_t saa_w[] = { 0x01, 0x4a, 0x02, 0x08, 0x88 };
    const uint8_t ee_rd80[] = { 0x80, 0x03, 0x08 };
    CHECK(marvin_hw_cfg_request_forbidden(w81, sizeof(w81)), "guard: 81");
    CHECK(marvin_hw_cfg_request_forbidden(wee, sizeof(wee)), "guard: 01 a2");
    CHECK(marvin_hw_cfg_request_forbidden(wa0, sizeof(wa0)), "guard: 01 a0");
    CHECK(!marvin_hw_cfg_request_forbidden(rd_ok, sizeof(rd_ok)), "guard: one-address-byte read allowed");
    CHECK(marvin_hw_cfg_request_forbidden(rd_2addr, sizeof(rd_2addr)), "guard: two-address-byte read refused");
    CHECK(marvin_hw_cfg_request_forbidden(rd_bad, sizeof(rd_bad)), "guard: read with a data byte");
    CHECK(!marvin_hw_cfg_request_forbidden(fpga_w, sizeof(fpga_w)), "guard: FPGA write allowed");
    CHECK(!marvin_hw_cfg_request_forbidden(saa_w, sizeof(saa_w)), "guard: SAA7113 write allowed");
    CHECK(!marvin_hw_cfg_request_forbidden(ee_rd80, sizeof(ee_rd80)), "guard: 80 read allowed");
    const uint8_t portd[] = { 0x01, 0x10, 0x03, 0x00, 0x00, 0x40 };
    const uint8_t rd10[] = { 0x02, 0x10, 0x01, 0x01, 0x00 };
    CHECK(marvin_hw_cfg_request_forbidden(portd, sizeof(portd)), "guard: 01 10 (FX2 port D)");
    CHECK(marvin_hw_cfg_request_forbidden(portd, 2), "guard: 01 10, short");
    CHECK(!marvin_hw_cfg_request_forbidden(rd10, sizeof(rd10)), "guard: 02 10 is not a write");
}

int main(void)
{
    test_crc_and_headers();
    test_fill_quartiles();
    test_crafted();
    test_framing_error();
    test_lint();
    test_cfg_guard();

    run_one("random, clean", DIST_RANDOM, 0, 0, 0, 64, 8, 2);
    run_one("bursts, transfers of 1", DIST_BURST, 0, 0, 0, 1, 8, 2);
    run_one("alternating, big skew", DIST_ALT, 0, 0, 0, 256, 1, 2);
    run_one("sequence wrap", DIST_RANDOM, 0, 0, 0xffffff00u, 32, 8, 2);
    run_one("losses, random", DIST_RANDOM, 30, 10, 0, 32, 6, 2);
    run_one("losses, bursts, wrap", DIST_BURST, 30, 10, 0xfffffe00u, 64, 3, 2);
    run_one("crc errors", DIST_RANDOM, 0, 40, 0, 64, 8, 2);
    run_one("heavy loss", DIST_RANDOM, 300, 50, 7, 16, 8, 2);
    run_one("single endpoint mode", DIST_ONE, 20, 5, 0, 64, 8, 1);
    for (int i = 0; i < 10; i++) {
        char name[64];
        snprintf(name, sizeof(name), "random mix %d", i);
        run_one(name, (int)(rnd() % 5), rnd() % 3 ? rnd() % 40 : 0, rnd() % 2 ? rnd() % 20 : 0, rnd(),
                1 + rnd() % 128, rnd() % 16, 2);
    }
    test_two_streams(0);
    test_two_streams(1);
    test_timeout();
    test_cut_at_stop();
    test_small_window();
    test_restart_and_join();

    if (g_failures) {
        printf("test_marvin_fpkt: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_marvin_fpkt: all passed\n");
    return 0;
}
