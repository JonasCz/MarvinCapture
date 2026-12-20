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

/* pin_aplay: the OUT record writer round-tripped through the C model of the FPGA parser (random
 * mixes of line records with audio, raw and pad records, flushes at random points, chunk sizes 1/2/32 and
 * single endpoint, the two endpoints delivered in random interleavings), pads of every remainder,
 * framing errors, the timeline helpers, the pixel bus interlock and the status block decoder. */

#include "pin_aplay.h"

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

static uint32_t g_rng = 24681357;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

/* ------------------------------------------------------------------ chunk capture */

typedef struct {
    int ep;
    size_t len;
    uint8_t *data;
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
    cs->c[cs->n].len = len;
    cs->c[cs->n].data = (uint8_t *)malloc(len);
    memcpy(cs->c[cs->n].data, data, len);
    cs->n++;
}

static void chunks_clear(chunks_t *cs)
{
    size_t i;
    for (i = 0; i < cs->n; i++) free(cs->c[i].data);
    cs->n = 0;
}

static void chunks_free(chunks_t *cs)
{
    chunks_clear(cs);
    free(cs->c);
    memset(cs, 0, sizeof *cs);
}

/* ------------------------------------------------------------------ expected events */

typedef struct {
    uint32_t tl;
    size_t ns, nv;       /* samples, video bytes */
    uint8_t pix[PIN_APLAY_LINE_BYTES];
    int16_t smp[2 * PIN_APLAY_REC_MAX_SAMPLES];
} ev_t;

typedef struct {
    ev_t *ev;
    size_t n, cap, next;   /* expected, and how many the model has delivered */
    int bad;
} evs_t;

static ev_t *ev_add(evs_t *e)
{
    if (e->n == e->cap) {
        e->cap = e->cap ? e->cap * 2 : 64;
        e->ev = (ev_t *)realloc(e->ev, e->cap * sizeof *e->ev);
    }
    memset(&e->ev[e->n], 0, sizeof e->ev[0]);
    return &e->ev[e->n++];
}

static void exp_line(evs_t *e, uint32_t tl, const int16_t *lr, size_t ns, const uint8_t *p, size_t nv)
{
    ev_t *v = ev_add(e);
    size_t i;
    if (nv > PIN_APLAY_LINE_BYTES) nv = PIN_APLAY_LINE_BYTES;
    v->tl = tl;
    v->ns = ns;
    v->nv = nv;
    if (ns) memcpy(v->smp, lr, ns * 4);
    for (i = 0; i < nv; i++) v->pix[i] = p[i] == 0 ? 1 : (p[i] == 0xFF ? 0xFE : p[i]);
}

static void got_line(void *user, uint32_t tl, const int16_t *lr, size_t ns, const uint8_t *pix,
                     size_t nv)
{
    evs_t *e = (evs_t *)user;
    if (e->next >= e->n) { e->bad = 1; e->next++; return; }
    {
        const ev_t *v = &e->ev[e->next++];
        if (v->tl != tl || v->ns != ns || v->nv != nv || memcmp(v->smp, lr, ns * 4) != 0 ||
            memcmp(v->pix, pix, nv) != 0)
            e->bad = 1;
    }
}

/* ------------------------------------------------------------------ delivery */

/* Hands the captured chunks to the model: EP 0x02 and EP 0x06 each in order, the two interleaved
 * at random; sometimes a chunk is cut into several transfers at packet boundaries. */
static void deliver(pin_aplay_model_t *m, const chunks_t *cs)
{
    size_t pos[2] = {0, 0}, idx[2][4096];
    size_t cnt[2] = {0, 0}, i;
    /* per-endpoint index lists (cs->n can exceed 4096 only in huge runs; guard) */
    for (i = 0; i < cs->n && i < 4096 * 2; i++) {
        int e = cs->c[i].ep == PIN_APLAY_EP_B;
        if (cnt[e] < 4096) idx[e][cnt[e]++] = i;
    }
    for (;;) {
        int e;
        const chunk_t *c;
        size_t off = 0;
        if (pos[0] == cnt[0] && pos[1] == cnt[1]) break;
        if (pos[0] == cnt[0]) e = 1;
        else if (pos[1] == cnt[1]) e = 0;
        else e = (int)(rnd() & 1);
        c = &cs->c[idx[e][pos[e]++]];
        while (off < c->len) {
            size_t n = c->len - off;
            if ((rnd() & 3) == 0) n = PIN_APLAY_PACKET * (1 + rnd() % (n / PIN_APLAY_PACKET));
            CHECKEQ(pin_aplay_model_feed(m, c->ep, c->data + off, n), 0, "feed");
            off += n;
        }
    }
}

/* ------------------------------------------------------------------ random round trip */

static void rand_bytes(uint8_t *p, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        uint32_t r = rnd();
        p[i] = (r & 7) == 0 ? 0x00 : ((r & 7) == 1 ? 0xFF : (uint8_t)(r >> 8));
    }
}

static void run_roundtrip(const char *name, int chunk_packets, int single_ep, int clip, int nops)
{
    pin_aplay_writer_t w;
    pin_aplay_config_t cfg;
    pin_aplay_model_t m;
    pin_aplay_model_config_t mc;
    chunks_t cs = {0};
    evs_t ev = {0};
    uint8_t buf[PIN_APLAY_MAX_PAYLOAD];
    int16_t smp[2 * PIN_APLAY_REC_MAX_SAMPLES];
    int i;
    size_t k;

    pin_aplay_config_default(&cfg);
    cfg.chunk_packets = chunk_packets;
    cfg.single_ep = single_ep;
    cfg.clip = clip;
    cfg.on_chunk = on_chunk;
    cfg.user = &cs;
    CHECKEQ(pin_aplay_init(&w, &cfg), 0, "writer init");

    for (i = 0; i < nops; i++) {
        unsigned op = rnd() % 100;
        if (op < 50) {
            /* line record: 0..12 samples, 0..1440 video bytes (blanking lines: none) */
            size_t ns = rnd() % 13;
            size_t n = (rnd() % 10 < 3) ? PIN_APLAY_LINE_BYTES : (rnd() % 4 == 0) ? 0 : rnd() % (PIN_APLAY_LINE_BYTES + 1);
            uint32_t tl = rnd();
            size_t j;
            for (j = 0; j < 2 * ns; j++) smp[j] = (int16_t)rnd();
            rand_bytes(buf, n);
            CHECKEQ(pin_aplay_add_line(&w, tl, ns ? smp : NULL, ns, n ? buf : NULL, n), 0, "add_line");
            exp_line(&ev, tl, smp, ns, buf, n);
        } else if (op < 70) {
            /* line records with an unusual sample count, raw bytes (0..255 samples) */
            size_t ns = (rnd() & 1) ? PIN_APLAY_REC_MAX_SAMPLES : rnd() % 256;
            size_t v = rnd() % 3000;
            size_t len = 6 + 4 * ns + v;
            size_t j;
            if (len > PIN_APLAY_MAX_PAYLOAD) len = PIN_APLAY_MAX_PAYLOAD;
            v = len - 6 - 4 * ns;
            rand_bytes(buf, len);
            buf[4] = (uint8_t)ns;
            buf[5] &= (uint8_t)~PIN_APLAY_LINE_CODING_MASK;   /* raw video (coded lines: test_pin_aplay_vcode) */
            CHECKEQ(pin_aplay_add_raw(&w, PIN_APLAY_TAG_LINE, buf, len), 0, "raw line");
            for (j = 0; j < 2 * ns; j++) smp[j] = (int16_t)(uint16_t)(buf[6 + 2 * j] | buf[7 + 2 * j] << 8);
            exp_line(&ev, (uint32_t)buf[0] | (uint32_t)buf[1] << 8 | (uint32_t)buf[2] << 16 |
                              (uint32_t)buf[3] << 24,
                     smp, ns, buf + 6 + 4 * ns, v);
        } else if (op < 80) {
            /* reserved tags (2..15, tag 2 = the old audio record), ignored by the FPGA */
            size_t n = (rnd() & 3) == 0 ? rnd() % 4096 : rnd() % 64;
            rand_bytes(buf, n);
            CHECKEQ(pin_aplay_add_raw(&w, 2 + rnd() % 14, buf, n), 0, "raw reserved");
        } else if (op < 85) {
            /* hand-made pads */
            size_t n = rnd() % 700;
            memset(buf, 0, n);
            CHECKEQ(pin_aplay_add_raw(&w, PIN_APLAY_TAG_PAD, buf, n), 0, "raw pad");
        } else if (op < 95) {
            /* line payloads shorter than 6 bytes: ignored */
            size_t n = rnd() % 6;
            rand_bytes(buf, n);
            CHECKEQ(pin_aplay_add_raw(&w, PIN_APLAY_TAG_LINE, buf, n), 0, "raw short line");
        } else {
            CHECKEQ(pin_aplay_flush(&w), 0, "flush");
        }
    }
    CHECKEQ(pin_aplay_flush(&w), 0, "final flush");

    /* every chunk whole, endpoints alternating from 0x02 */
    for (k = 0; k < cs.n; k++) {
        int want = (single_ep || (k & 1) == 0) ? PIN_APLAY_EP_A : PIN_APLAY_EP_B;
        CHECKEQ(cs.c[k].len, (size_t)chunk_packets * PIN_APLAY_PACKET, "chunk size");
        CHECKEQ(cs.c[k].ep, want, "chunk endpoint");
    }
    CHECKEQ(w.len, 0, "nothing pending after flush");

    memset(&mc, 0, sizeof mc);
    mc.chunk_packets = chunk_packets;
    mc.single_ep = single_ep;
    mc.on_line = got_line;
    mc.user = &ev;
    CHECKEQ(pin_aplay_model_init(&m, &mc), 0, "model init");
    deliver(&m, &cs);

    if (ev.bad) printf("  (%s: event mismatch)\n", name);
    CHECK(!ev.bad, "every line record identical and in order");
    CHECKEQ(ev.next, ev.n, "event count");
    CHECKEQ(m.err, 0, "no framing error");
    CHECKEQ(m.rec_count, w.records, "records parsed = records written");
    CHECKEQ(m.seq_exp, (uint8_t)w.records, "next seq8");
    CHECK(w.records > 256, "seq8 wrapped");
    CHECKEQ(m.bytes_in, cs.n * (size_t)chunk_packets * PIN_APLAY_PACKET, "all bytes consumed");

    pin_aplay_model_free(&m);
    pin_aplay_free(&w);
    chunks_free(&cs);
    free(ev.ev);
}

/* ------------------------------------------------------------------ pads */

static void check_stream(pin_aplay_writer_t *w, chunks_t *cs, int chunk_packets, int single_ep,
                         const char *what)
{
    pin_aplay_model_t m;
    pin_aplay_model_config_t mc;
    size_t k;
    memset(&mc, 0, sizeof mc);
    mc.chunk_packets = chunk_packets;
    mc.single_ep = single_ep;
    CHECKEQ(pin_aplay_model_init(&m, &mc), 0, "model init");
    for (k = 0; k < cs->n; k++)
        CHECKEQ(cs->c[k].len, (size_t)chunk_packets * PIN_APLAY_PACKET, what);
    deliver(&m, cs);
    CHECKEQ(m.err, 0, what);
    CHECKEQ(m.rec_count, w->records, what);
    CHECKEQ(w->len, 0, what);
    pin_aplay_model_free(&m);
}

static void test_pads(void)
{
    static const int cps[] = {1, 2, 3, 8, 32};
    unsigned ci, L, r;
    uint8_t buf[PIN_APLAY_MAX_PAYLOAD];
    memset(buf, 0x5a, sizeof buf);

    /* a record of every payload length 0..1100 (every remainder mod 512) then a flush */
    for (ci = 0; ci < sizeof cps / sizeof cps[0]; ci++) {
        pin_aplay_writer_t w;
        pin_aplay_config_t cfg;
        chunks_t cs = {0};
        pin_aplay_config_default(&cfg);
        cfg.chunk_packets = cps[ci];
        cfg.on_chunk = on_chunk;
        cfg.user = &cs;
        CHECKEQ(pin_aplay_init(&w, &cfg), 0, "init");
        for (L = 0; L <= 1100; L++) {
            pin_aplay_reset(&w);
            chunks_clear(&cs);
            CHECKEQ(pin_aplay_add_raw(&w, 3, buf, L), 0, "raw");
            CHECKEQ(pin_aplay_flush(&w), 0, "flush");
            check_stream(&w, &cs, cps[ci], 0, "pad after one record");
            /* flush on a boundary adds nothing */
            {
                uint64_t n = w.records;
                CHECKEQ(pin_aplay_flush(&w), 0, "flush again");
                CHECKEQ(w.records, n, "flush on a boundary is a no-op");
            }
        }
        pin_aplay_free(&w);
        chunks_free(&cs);
    }

    /* the stream stops r = 1..11 bytes before a chunk end (r < 5 needs the +512 rule) */
    for (ci = 0; ci < 8; ci++) {
        unsigned c = ci + 1;
        size_t chunk_bytes = (size_t)c * PIN_APLAY_PACKET;
        for (r = 1; r <= 11; r++) {
            pin_aplay_writer_t w;
            pin_aplay_config_t cfg;
            chunks_t cs = {0};
            size_t before = chunk_bytes - r;
            pin_aplay_config_default(&cfg);
            cfg.chunk_packets = (int)c;
            cfg.on_chunk = on_chunk;
            cfg.user = &cs;
            CHECKEQ(pin_aplay_init(&w, &cfg), 0, "init");
            if (before >= 5) {
                CHECKEQ(pin_aplay_add_raw(&w, 3, buf, before - 5), 0, "fill");
                CHECKEQ(w.len, before, "positioned r bytes before the chunk end");
            }
            CHECKEQ(pin_aplay_flush(&w), 0, "flush");
            check_stream(&w, &cs, (int)c, 0, "pad with r bytes left");
            if (r < 5) CHECK(cs.n >= 2, "r < 5 runs into the next chunk");
            pin_aplay_free(&w);
            chunks_free(&cs);
        }
    }

    /* large remainders (several pad records, tails of 1..4 bytes avoided) */
    {
        pin_aplay_writer_t w;
        pin_aplay_config_t cfg;
        chunks_t cs = {0};
        pin_aplay_config_default(&cfg);
        cfg.chunk_packets = 64;   /* 32768 bytes */
        cfg.on_chunk = on_chunk;
        cfg.user = &cs;
        CHECKEQ(pin_aplay_init(&w, &cfg), 0, "init");
        for (r = 4090; r <= 4115; r++) {
            size_t k;
            pin_aplay_reset(&w);
            chunks_clear(&cs);
            /* leave exactly r + 5 * m bytes by pre-filling, then flush */
            k = 64 * 512 - r - 4100;
            CHECKEQ(pin_aplay_add_raw(&w, 3, buf, 4095), 0, "fill1");
            while (w.len + 4100 <= k) CHECKEQ(pin_aplay_add_raw(&w, 3, buf, 4095), 0, "fill");
            CHECKEQ(pin_aplay_flush(&w), 0, "flush");
            check_stream(&w, &cs, 64, 0, "long pads");
        }
        pin_aplay_free(&w);
        chunks_free(&cs);
    }
}

/* ------------------------------------------------------------------ framing errors */

typedef struct { int lines; } cnt_t;
static void cnt_line(void *u, uint32_t tl, const int16_t *lr, size_t ns, const uint8_t *p, size_t n)
{
    (void)tl; (void)lr; (void)ns; (void)p; (void)n;
    ((cnt_t *)u)->lines++;
}

static void test_errors(void)
{
    int mode;
    for (mode = 0; mode < 3; mode++) {
        pin_aplay_writer_t w;
        pin_aplay_config_t cfg;
        pin_aplay_model_t m;
        pin_aplay_model_config_t mc;
        chunks_t cs = {0};
        cnt_t cnt = {0};
        uint8_t px[100];
        int i;
        memset(px, 0x40, sizeof px);
        pin_aplay_config_default(&cfg);
        cfg.chunk_packets = 2;
        cfg.on_chunk = on_chunk;
        cfg.user = &cs;
        CHECKEQ(pin_aplay_init(&w, &cfg), 0, "init");
        for (i = 0; i < 40; i++) {
            if (i == 10 && mode == 1) w.seq += 1;          /* skip one record's number */
            CHECKEQ(pin_aplay_add_line(&w, (uint32_t)i, NULL, 0, px, sizeof px), 0, "line");
        }
        pin_aplay_flush(&w);
        if (mode == 2) {
            /* the first byte of the stream is not the magic */
            cs.c[0].data[0] = 0x5a;
        }
        if (mode == 0) {
            /* corrupt the magic of the 11th record: header 5 + 6 + 100 payload = 111 bytes each */
            size_t off = 111 * 10, ch = (size_t)2 * PIN_APLAY_PACKET;
            cs.c[off / ch].data[off % ch] ^= 0x01;
        }
        memset(&mc, 0, sizeof mc);
        mc.chunk_packets = 2;
        mc.on_line = cnt_line;
        mc.user = &cnt;
        CHECKEQ(pin_aplay_model_init(&m, &mc), 0, "model init");
        deliver(&m, &cs);
        CHECKEQ(m.err, 1, "framing error flagged");
        if (mode == 1) {
            CHECKEQ(m.err_code, 2, "skipped record = sequence error");
            CHECKEQ(cnt.lines, 10, "lines before the gap");
            CHECKEQ(m.rec_count, 10, "records parsed before the gap");
        } else {
            CHECKEQ(m.err_code, 1, "bad magic = code 1");
            CHECKEQ(cnt.lines, mode == 0 ? 10 : 0, "lines before the bad magic");
        }
        /* stays in error: more good data is consumed and discarded */
        {
            size_t before = (size_t)m.bytes_in;
            int lines = cnt.lines;
            chunks_clear(&cs);
            pin_aplay_reset(&w);
            for (i = 0; i < 30; i++) pin_aplay_add_line(&w, 1000 + (uint32_t)i, NULL, 0, px, sizeof px);
            pin_aplay_flush(&w);
            /* the writer restarts at chunk 0 -> EP 0x02, the model continues at its own chunk */
            for (i = 0; i < (int)cs.n; i++)
                pin_aplay_model_feed(&m, cs.c[i].ep, cs.c[i].data, cs.c[i].len);
            CHECKEQ(m.err, 1, "error is sticky");
            CHECKEQ(cnt.lines, lines, "no line after the error");
            CHECK(m.bytes_in > before, "bytes still consumed in error");
        }
        /* a stream reset clears it */
        pin_aplay_model_reset(&m);
        CHECKEQ(m.err, 0, "reset clears the error");
        CHECKEQ(m.seq_exp, 0, "reset: seq8 0");
        chunks_clear(&cs);
        pin_aplay_reset(&w);
        pin_aplay_add_line(&w, 7, NULL, 0, px, sizeof px);
        pin_aplay_flush(&w);
        for (i = 0; i < (int)cs.n; i++) pin_aplay_model_feed(&m, cs.c[i].ep, cs.c[i].data, cs.c[i].len);
        CHECKEQ(m.err, 0, "good stream after reset");
        CHECKEQ(cnt.lines, (mode == 0 ? 10 : mode == 1 ? 10 : 0) + 1, "line after reset");
        pin_aplay_model_free(&m);
        pin_aplay_free(&w);
        chunks_free(&cs);
    }
}

/* ------------------------------------------------------------------ helpers, status, api */

static void test_timeline(void)
{
    pin_aplay_window_t pal = pin_aplay_default_window(0), ntsc = pin_aplay_default_window(1);
    uint32_t tl;
    CHECKEQ(pin_aplay_tl(0, 0, 1), 0, "TL 0");
    CHECKEQ(pin_aplay_tl(0, 1, 23), 647, "PAL frame 1 line 23");
    CHECKEQ(pin_aplay_tl(1, 2, 285), 1334, "NTSC frame 2 line 285");
    CHECKEQ(pin_aplay_tl(0, 3, 625), 3 * 625 + 624, "PAL last line");
    CHECKEQ(pin_aplay_lpf(0), 625, "lpf pal");
    CHECKEQ(pin_aplay_lpf(1), 525, "lpf ntsc");
    CHECKEQ(pal.first[0], 23, "pal f1 first");
    CHECKEQ(pal.last[0], 310, "pal f1 last");
    CHECKEQ(pal.first[1], 336, "pal f2 first");
    CHECKEQ(pal.last[1], 623, "pal f2 last");
    CHECKEQ(ntsc.first[0], 23, "ntsc f1 first");
    CHECKEQ(ntsc.last[0], 262, "ntsc f1 last");
    CHECKEQ(ntsc.first[1], 285, "ntsc f2 first");
    CHECKEQ(ntsc.last[1], 524, "ntsc f2 last");
    CHECKEQ(pin_aplay_window_lines(&pal, 0), 288, "pal lines");
    CHECKEQ(pin_aplay_window_lines(&pal, 1), 288, "pal lines f2");
    CHECKEQ(pin_aplay_window_lines(&ntsc, 0), 240, "ntsc lines");
    CHECKEQ(pin_aplay_window_lines(&ntsc, 1), 240, "ntsc lines f2");
    CHECKEQ(pin_aplay_content_tl(0, &pal, 1, 0, 0, &tl), 0, "content tl");
    CHECKEQ(tl, 647, "PAL f1 idx0");
    CHECKEQ(pin_aplay_content_tl(0, &pal, 1, 1, 287, &tl), 0, "content tl last");
    CHECKEQ(tl, 625 + 622, "PAL f2 last");
    CHECKEQ(pin_aplay_content_tl(1, &ntsc, 2, 1, 0, &tl), 0, "content tl ntsc");
    CHECKEQ(tl, 1334, "NTSC f2 idx0");
    CHECKEQ(pin_aplay_content_tl(1, &ntsc, 0, 0, 240, &tl), -1, "past the window");
    CHECKEQ(pin_aplay_content_tl(1, &ntsc, 0, 2, 0, &tl), -1, "bad field");

    /* samples per line: A(tl) = floor(tl * HT2 / 1125) */
    CHECKEQ(pin_aplay_sample_index(0, 0), 0, "pal A(0)");
    CHECKEQ(pin_aplay_sample_index(0, 1), 3, "pal A(1)");
    CHECKEQ(pin_aplay_sample_index(0, 2), 6, "pal A(2)");
    CHECKEQ(pin_aplay_sample_index(0, 125), 384, "pal A(125)");
    CHECKEQ(pin_aplay_sample_index(0, 625), 1920, "pal A(625)");
    CHECKEQ(pin_aplay_sample_index(1, 375), 1144, "ntsc A(375)");
    CHECKEQ(pin_aplay_sample_index(1, 525), 1601, "ntsc A(525)");
    CHECKEQ(pin_aplay_sample_index(1, 1), 3, "ntsc A(1)");
    CHECKEQ(pin_aplay_sample_index(0, 1ull << 40), (1ull << 40) * 3456 / 1125, "pal 64-bit");
    {
        int ntsc;
        for (ntsc = 0; ntsc < 2; ntsc++) {
            uint64_t t, sum = 0;
            unsigned n3 = 0, n4 = 0;
            for (t = 0; t < 125; t++) {
                unsigned ns = pin_aplay_line_samples(ntsc, t);
                CHECK(ns == 3 || ns == 4, "3 or 4 samples per line");
                CHECKEQ(pin_aplay_sample_index(ntsc, t) + ns, pin_aplay_sample_index(ntsc, t + 1), "contiguous");
                sum += ns;
                if (ns == 3) n3++; else n4++;
            }
            CHECKEQ(sum, ntsc ? 3432u * 125 / 1125 : 384, "125 lines");
            CHECK(n3 + n4 == 125, "count");
        }
        CHECKEQ(pin_aplay_line_samples(0, 0), 3, "pal line 0");
    }
    CHECKEQ(pin_aplay_audio_index(0, 0), 0, "pal audio 0");
    CHECKEQ(pin_aplay_audio_index(0, 3), 5760, "pal audio 3");
    CHECKEQ(pin_aplay_audio_index(1, 0), 0, "ntsc audio 0");
    CHECKEQ(pin_aplay_audio_index(1, 1), 1601, "ntsc audio 1");
    CHECKEQ(pin_aplay_audio_index(1, 2), 3203, "ntsc audio 2");
    CHECKEQ(pin_aplay_audio_index(1, 5), 8008, "ntsc audio 5");
    CHECKEQ(pin_aplay_audio_index(1, 30000), 48048000u, "ntsc audio 30000");
    CHECKEQ(pin_aplay_audio_index(1, 4000000), 6406400000ull & 0xffffffffull, "ntsc audio wide");
}

static void test_status(void)
{
    uint8_t b[48];
    pin_aplay_status_t s;
    int i;
    memset(b, 0, sizeof b);
    b[0] = 1;
    b[1] = 0x01 | 0x02 | (2 << 2) | 0x10 | 0x20 | 0x40 | 0x80;
    b[2] = 0x37;
    b[3] = 0x10 | 2;
    for (i = 0; i < 10; i++) {
        uint32_t v = 0x01020304u * (uint32_t)(i + 1);
        b[4 + 4 * i] = (uint8_t)v;
        b[5 + 4 * i] = (uint8_t)(v >> 8);
        b[6 + 4 * i] = (uint8_t)(v >> 16);
        b[7 + 4 * i] = (uint8_t)(v >> 24);
    }
    b[44] = 0x34;
    b[45] = 0x01;
    CHECKEQ(pin_aplay_status_decode(&s, b, 48), 0, "decode");
    CHECKEQ(s.version, 1, "version");
    CHECK(s.playing && s.framing_error && s.ntsc && s.codec_ready && s.pixoe && s.field, "flags");
    CHECKEQ(s.err_code, 2, "err code");
    CHECKEQ(s.seq_next, 0x37, "seq");
    CHECKEQ(s.lines_queued, 2, "queued");
    CHECK(s.line_on_screen, "on screen");
    CHECKEQ(s.tl, 0x01020304u, "tl");
    CHECKEQ(s.s, 0x02040608u, "s");
    CHECKEQ(s.lines_played, 0x0306090Cu, "played");
    CHECKEQ(s.lines_underrun, 0x04080C10u, "underrun");
    CHECKEQ(s.lines_early, 0x050A0F14u, "early");
    CHECKEQ(s.lines_late, 0x060C1218u, "late");
    CHECKEQ(s.audio_empty, 0x070E151Cu, "audio empty");
    CHECKEQ(s.audio_filled, 0x08101820u, "audio filled");
    CHECKEQ(s.records, 0x09121B24u, "records");
    CHECKEQ(s.out_packets, 0x0A141E28u, "out packets");
    CHECKEQ(s.audio_fifo, 0x0134, "fifo");
    b[0] = 2;
    CHECKEQ(pin_aplay_status_decode(&s, b, 48), -2, "version 2 refused");
    b[0] = 1;
    CHECKEQ(pin_aplay_status_decode(&s, b, 47), -1, "short block refused");
    CHECKEQ(pin_aplay_status_decode(NULL, b, 48), -1, "NULL refused");
    b[1] = 0;
    CHECKEQ(pin_aplay_status_decode(&s, b, 48), 0, "decode idle");
    CHECK(!s.playing && !s.framing_error && !s.ntsc, "idle flags");
}

static void test_interlock(void)
{
    unsigned v, c;
    CHECKEQ(pin_aplay_pixoe_allowed(0x00), 1, "reg11 = 0: allowed");
    CHECKEQ(pin_aplay_pixoe_allowed(0x08), 0, "reg11 bit 3: refused");
    CHECKEQ(pin_aplay_pixoe_allowed(0x0c), 0, "vendor 0x0c: refused");
    CHECKEQ(pin_aplay_pixoe_allowed(0xf7), 1, "all but bit 3: allowed");
    CHECKEQ(pin_aplay_check_ctrl_write(0x03, 0x0c), -1, "PIXOE on while VPO on");
    CHECKEQ(pin_aplay_check_ctrl_write(0x02, 0x08), -1, "PIXOE alone while VPO on");
    CHECKEQ(pin_aplay_check_ctrl_write(0x01, 0x0c), 0, "PIXOE off while VPO on");
    CHECKEQ(pin_aplay_check_ctrl_write(0x00, 0x0c), 0, "ctrl 0 while VPO on");
    CHECKEQ(pin_aplay_check_ctrl_write(0x03, 0x04), 0, "PIXOE on, VPO off");
    CHECKEQ(pin_aplay_check_ctrl_write(0x02, 0x00), 0, "PIXOE on, reg11 = 0");
    CHECKEQ(pin_aplay_check_saa_write(0x11, 0x0c, 0x03), -1, "VPO on while PIXOE on");
    CHECKEQ(pin_aplay_check_saa_write(0x11, 0x08, 0x02), -1, "bit 3 only while PIXOE on");
    CHECKEQ(pin_aplay_check_saa_write(0x11, 0x04, 0x03), 0, "VPO stays off");
    CHECKEQ(pin_aplay_check_saa_write(0x11, 0x0c, 0x01), 0, "VPO on, PIXOE off");
    CHECKEQ(pin_aplay_check_saa_write(0x11, 0x0c, 0x00), 0, "VPO on, ctrl 0");
    CHECKEQ(pin_aplay_check_saa_write(0x10, 0xff, 0xff), 0, "other register never refused");
    CHECKEQ(pin_aplay_check_saa_write(0x12, 0x08, 0x02), 0, "reg 0x12 not refused");
    /* exhaustive: both checks refuse exactly the PIXOE + bit 3 combination */
    for (v = 0; v < 256; v++)
        for (c = 0; c < 256; c++) {
            int bad = (v & 8) && (c & 2);
            CHECKEQ(pin_aplay_check_ctrl_write((uint8_t)c, (uint8_t)v), bad ? -1 : 0, "ctrl check");
            CHECKEQ(pin_aplay_check_saa_write(0x11, (uint8_t)v, (uint8_t)c), bad ? -1 : 0, "saa check");
        }
}

/* The guard layer (pin_aplay_guard_*): what the tool calls around `fw-i2c-wr f0 20`, `fw-i2c-wr 4a 11`
 * and the codec reset line; reads back only when the write needs it, refuses on a failed readback. */
typedef struct {
    int saa_ok, ctrl_ok;
    uint8_t saa, ctrl;
    int saa_reads, ctrl_reads;
} gfake_t;

static int g_rd_saa(void *u, uint8_t *v)
{
    gfake_t *f = u;
    f->saa_reads++;
    *v = f->saa;
    return f->saa_ok ? 0 : -1;
}

static int g_rd_ctrl(void *u, uint8_t *v)
{
    gfake_t *f = u;
    f->ctrl_reads++;
    *v = f->ctrl;
    return f->ctrl_ok ? 0 : -1;
}

static void test_guard(void)
{
    gfake_t f = { 1, 1, 0x0c, 0x00, 0, 0 };
    pin_aplay_guard_io_t io = { g_rd_saa, g_rd_ctrl, &f };
    char why[300];
    uint8_t b[4];

    /* wr 20 02 with VPO on: refused, after one SAA read */
    b[0] = 0x02;
    CHECKEQ(pin_aplay_guard_fpga_write(0x20, b, 1, &io, why, sizeof(why)), PIN_APLAY_GUARD_REFUSED, "wr 20 02, VPO on");
    CHECK(f.saa_reads == 1 && strstr(why, "PIXOE") != NULL, "SAA read back, message");
    /* VPO off: allowed */
    f.saa = 0x04;
    CHECKEQ(pin_aplay_guard_fpga_write(0x20, b, 1, &io, why, sizeof(why)), PIN_APLAY_GUARD_OK, "wr 20 02, VPO off");
    CHECK(why[0] == 0, "no message when allowed");
    /* PIXOE off: no read at all */
    f.saa = 0x0c;
    f.saa_reads = 0;
    b[0] = 0x11;
    CHECKEQ(pin_aplay_guard_fpga_write(0x20, b, 1, &io, why, sizeof(why)), PIN_APLAY_GUARD_OK, "wr 20 11");
    CHECKEQ(f.saa_reads, 0, "no readback without PIXOE");
    /* a run that covers 0x20 from below: wr 1f 00 02 */
    b[0] = 0x00; b[1] = 0x02;
    CHECKEQ(pin_aplay_guard_fpga_write(0x1f, b, 2, &io, why, sizeof(why)), PIN_APLAY_GUARD_REFUSED, "wr 1f 00 02");
    /* runs that end before or start after 0x20 */
    CHECKEQ(pin_aplay_guard_fpga_write(0x1e, b, 2, &io, why, sizeof(why)), PIN_APLAY_GUARD_OK, "wr 1e 00 02");
    CHECKEQ(pin_aplay_guard_fpga_write(0x21, b, 2, &io, why, sizeof(why)), PIN_APLAY_GUARD_OK, "wr 21 00 02");
    /* a failed SAA read refuses */
    f.saa_ok = 0;
    b[0] = 0x02;
    CHECKEQ(pin_aplay_guard_fpga_write(0x20, b, 1, &io, why, sizeof(why)), PIN_APLAY_GUARD_NO_READ, "SAA unreadable");
    CHECK(strstr(why, "could not be read") != NULL, "readback message");
    f.saa_ok = 1;
    CHECKEQ(pin_aplay_guard_fpga_write(0x20, b, 1, NULL, why, sizeof(why)), PIN_APLAY_GUARD_NO_READ, "no io");

    /* i2c-wr 4a 11 0c with PIXOE on: refused after one reg 20 read */
    f.ctrl = 0x03;
    b[0] = 0x0c;
    CHECKEQ(pin_aplay_guard_saa_write(0x11, b, 1, &io, why, sizeof(why)), PIN_APLAY_GUARD_REFUSED, "4a 11 0c, PIXOE on");
    CHECK(f.ctrl_reads == 1 && strstr(why, "VPO") != NULL, "reg 20 read back, message");
    f.ctrl = 0x01;
    CHECKEQ(pin_aplay_guard_saa_write(0x11, b, 1, &io, why, sizeof(why)), PIN_APLAY_GUARD_OK, "4a 11 0c, PIXOE off");
    /* bit 3 clear: no read */
    f.ctrl = 0x03;
    f.ctrl_reads = 0;
    b[0] = 0x04;
    CHECKEQ(pin_aplay_guard_saa_write(0x11, b, 1, &io, why, sizeof(why)), PIN_APLAY_GUARD_OK, "4a 11 04");
    CHECKEQ(f.ctrl_reads, 0, "no readback with VPO off");
    /* a block write from 0x10 covering 0x11 */
    b[0] = 0x00; b[1] = 0x0c; b[2] = 0x00;
    CHECKEQ(pin_aplay_guard_saa_write(0x10, b, 3, &io, why, sizeof(why)), PIN_APLAY_GUARD_REFUSED, "4a 10 00 0c 00");
    CHECKEQ(pin_aplay_guard_saa_write(0x12, b, 3, &io, why, sizeof(why)), PIN_APLAY_GUARD_OK, "4a 12 ..");
    CHECKEQ(pin_aplay_guard_saa_write(0x0f, b, 2, &io, why, sizeof(why)), PIN_APLAY_GUARD_OK, "4a 0f 00 0c");
    f.ctrl_ok = 0;
    CHECKEQ(pin_aplay_guard_saa_write(0x11, b + 1, 1, &io, why, sizeof(why)), PIN_APLAY_GUARD_NO_READ, "reg 20 unreadable");

    /* codec reset: only with b4 = 0 */
    f.ctrl_ok = 1;
    f.ctrl = 0x10;
    CHECKEQ(pin_aplay_guard_codec_reset(&io, why, sizeof(why)), PIN_APLAY_GUARD_REFUSED, "codec reset, AC-link on");
    CHECK(strstr(why, "b4") != NULL, "codec message");
    f.ctrl = 0xef;
    CHECKEQ(pin_aplay_guard_codec_reset(&io, why, sizeof(why)), PIN_APLAY_GUARD_OK, "codec reset, b4 = 0");
    f.ctrl_ok = 0;
    CHECKEQ(pin_aplay_guard_codec_reset(&io, why, sizeof(why)), PIN_APLAY_GUARD_NO_READ, "codec reset, unreadable");
    CHECKEQ(pin_aplay_guard_codec_reset(&io, NULL, 0), PIN_APLAY_GUARD_NO_READ, "why may be NULL");
}

static void test_api(void)
{
    pin_aplay_writer_t w;
    pin_aplay_config_t cfg;
    chunks_t cs = {0};
    uint8_t px[8] = {0x00, 0xFF, 0x10, 0, 0, 0, 0, 0xFF};
    uint8_t big[1441] = {0};
    int16_t smp[2 * 256] = {1, -2, 0x1234, -0x1234};
    pin_aplay_config_default(&cfg);
    CHECKEQ(pin_aplay_init(&w, &cfg), -1, "callback required");
    cfg.on_chunk = on_chunk;
    cfg.user = &cs;
    cfg.chunk_packets = 4;
    cfg.clip = 1;
    CHECKEQ(pin_aplay_init(&w, &cfg), 0, "init");
    CHECKEQ(pin_aplay_add_line(&w, 0x11223344, NULL, 0, big, 1441), -1, "line too long");
    CHECKEQ(pin_aplay_add_line(&w, 0, smp, 256, NULL, 0), -1, "too many samples");
    CHECKEQ(pin_aplay_add_line(&w, 0, NULL, 1, NULL, 0), -1, "samples NULL");
    CHECKEQ(pin_aplay_add_line(&w, 0, NULL, 0, NULL, 5), -1, "pixels NULL");
    CHECKEQ(pin_aplay_add_raw(&w, 16, px, 1), -1, "bad tag");
    CHECKEQ(pin_aplay_add_raw(&w, 1, px, 4096), -1, "payload too long");
    CHECKEQ(w.len, 0, "refused calls write nothing");
    CHECKEQ(pin_aplay_add_line(&w, 0x11223344, smp, 2, px, sizeof px), 0, "line");
    CHECKEQ(pin_aplay_add_line(&w, 0x00556677, smp, 255, NULL, 0), 0, "255 samples");
    CHECKEQ(pin_aplay_add_line(&w, 0x01020304, NULL, 0, NULL, 0), 0, "empty line");
    /* exact bytes of the first records */
    {
        static const uint8_t l[] = {0xA5, 0, 0, 6 + 8 + 8, 0x10, 0x44, 0x33, 0x22, 0x11, 2, 0,
                                    1, 0, 0xFE, 0xFF, 0x34, 0x12, 0xCC, 0xED,
                                    0x01, 0xFE, 0x10, 1, 1, 1, 1, 0xFE};
        static const uint8_t e[] = {0xA5, 0, 2, 6, 0x10, 0x04, 0x03, 0x02, 0x01, 0, 0};
        CHECKEQ(w.len, sizeof l + (5 + 6 + 4 * 255) + sizeof e, "pending bytes");
        CHECK(memcmp(w.buf + w.len - sizeof e, e, sizeof e) == 0, "empty line record bytes");
        CHECK(memcmp(w.buf, l, sizeof l) == 0, "line record bytes (video clipped by the host)");
        CHECKEQ(w.buf[sizeof l + 3], (6 + 4 * 255) & 0xff, "255-sample record length lo");
        CHECKEQ(w.buf[sizeof l + 4], 0x10 | ((6 + 4 * 255) >> 8), "length hi");
        CHECKEQ(w.buf[sizeof l + 9], 255, "255-sample record n");
    }
    pin_aplay_flush(&w);
    CHECKEQ(cs.n, 1, "one chunk");
    CHECKEQ(cs.c[0].ep, 0x02, "first chunk on EP 2");
    pin_aplay_add_raw(&w, 3, NULL, 0);
    pin_aplay_flush(&w);
    CHECKEQ(cs.c[1].ep, 0x06, "second chunk on EP 6");
    pin_aplay_reset(&w);
    chunks_clear(&cs);
    pin_aplay_add_raw(&w, 3, NULL, 0);
    pin_aplay_flush(&w);
    CHECKEQ(cs.c[0].ep, 0x02, "reset: back on EP 2");
    CHECKEQ(cs.c[0].data[2], 0, "reset: seq8 0");
    pin_aplay_free(&w);
    chunks_free(&cs);
}

int main(void)
{
    test_timeline();
    test_status();
    test_interlock();
    test_guard();
    test_api();
    test_pads();
    test_errors();

    run_roundtrip("1 packet", 1, 0, 0, 1500);
    run_roundtrip("2 packets", 2, 0, 1, 1500);
    run_roundtrip("32 packets", 32, 0, 0, 1500);
    run_roundtrip("32 packets, clip", 32, 0, 1, 1500);
    run_roundtrip("single EP, 32", 32, 1, 0, 1000);
    run_roundtrip("single EP, 2", 2, 1, 1, 1000);
    run_roundtrip("3 packets", 3, 0, 0, 1200);

    if (g_failures) {
        printf("test_pin_aplay: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_pin_aplay: all passed\n");
    return 0;
}
