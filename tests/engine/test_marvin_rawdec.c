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

/* marvin_rawdec (the araw decompressor on worker threads) against marvin_acap's own sequential decoder:
 * the same coded araw stream (MED on lane 0 with the FPGA's restart rule, LS4 on lane 1, escape
 * blocks, records dropped by the FPGA, packets lost in transport -> 2-D records without their
 * reference) goes once straight into marvin_acap and once through marvin_rawdec (1 thread, 2, 4, 8;
 * batches of 1, 7, 100, 1024 records) into marvin_acap; marvin_acap's on_raw output (record index,
 * BADCODE, the bytes) must be identical, byte for byte, in the same order. PAL (reference = 2
 * records back) and NTSC (858 pairs: it spans two records). */

#include "marvin_rawdec.h"
#include "acap_inline.h"
#include "anacap_synth.h"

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

/* marvin_acap's raw output, hashed per record */
typedef struct {
    uint64_t n, bad;
    uint64_t *rec;
    uint32_t *hash;
    uint8_t *flag;
    size_t cap;
} out_t;

static uint32_t fnv(const uint8_t *d, unsigned n)
{
    uint32_t h = 2166136261u;
    for (unsigned i = 0; i < n; i++)
        h = (h ^ d[i]) * 16777619u;
    return h;
}

static void on_raw(void *user, uint64_t rec, unsigned flags, const uint8_t *data, unsigned len)
{
    out_t *o = user;
    if (o->n == o->cap) {
        o->cap = o->cap ? 2 * o->cap : 4096;
        o->rec = realloc(o->rec, o->cap * sizeof(*o->rec));
        o->hash = realloc(o->hash, o->cap * sizeof(*o->hash));
        o->flag = realloc(o->flag, o->cap);
    }
    o->rec[o->n] = rec;
    o->hash[o->n] = fnv(data, len);
    o->flag[o->n] = (flags & MARVIN_ACAP_RAW_BADCODE) != 0;
    o->bad += o->flag[o->n];
    o->n++;
}

/* the stream, as records (after marvin_fpkt: lost packets are lost records) */
typedef struct {
    uint8_t *buf;
    size_t n, cap;
} recs_t;

static void keep_record(void *user, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len)
{
    recs_t *r = user;
    (void)stream;
    (void)rtype;
    if (r->n + len + 2 > r->cap) {
        r->cap = (r->n + len + 2) * 2;
        r->buf = realloc(r->buf, r->cap);
    }
    r->buf[r->n] = (uint8_t)len;
    r->buf[r->n + 1] = (uint8_t)(len >> 8);
    memcpy(r->buf + r->n + 2, p, len);
    r->n += len + 2;
}

static void to_fpkt(void *user, unsigned ep, const uint8_t *pkt, unsigned len, uint64_t now_ms)
{
    if (ep != MARVIN_AJOIN_EP_AUDIO)  /* no audio here: the index gaps are filled */
        marvin_fpkt_feed(user, ep, pkt, len, now_ms);
}

static marvin_acap_t *mk_acap(int ntsc, out_t *o)
{
    marvin_acap_config_t c;
    if (ntsc)
        marvin_acap_config_ntsc(&c);
    else
        marvin_acap_config_pal(&c);
    c.raw_pairs = 432;
    c.on_raw = on_raw;
    c.user = o;
    return marvin_acap_new(&c);
}

static void to_acap(void *user, const uint8_t *rec, unsigned len, unsigned flags)
{
    (void)flags;
    acap_inline(user, rec, len);
}

static void run(int ntsc, int deci)
{
    printf("rawdec: %s%s\n", ntsc ? "NTSC" : "PAL", deci ? ", composite (decimated, one lane)" : "");
    asyn_t s;
    asyn_init(&s, ntsc, 1);
    s.coded = 1;
    if (deci) {   /* one lane: the araw coder on composite (docs/reference/fpga-acap.md#composite-coding) */
        s.decimated = 1;
        s.code.pred1 = MARVIN_ACAP_LANE_NONE;
    }
    s.med = 1;
    s.raw_c_first = 1;
    s.noise_from = 900;
    s.noise_to = 960;
    s.rd[s.nrd++] = 3000;     /* FPGA drops: the coder restarts 1-D after the gap */
    s.rd[s.nrd++] = 3001;
    for (uint64_t p = deci ? 600 : 2000; p < (deci ? 630u : 2030u); p += 7)   /* deci: ~1,600 packets in all */
        s.lose_pkt[s.nlose++] = p;   /* transport losses: 2-D records lose their reference */
    recs_t rs;
    memset(&rs, 0, sizeof(rs));
    marvin_fpkt_config_t fc;
    memset(&fc, 0, sizeof(fc));
    fc.timeout_ms = 0xffffffffu;
    fc.on_record = keep_record;
    fc.user = &rs;
    marvin_fpkt_t *fp = marvin_fpkt_new(&fc);
    s.on_packet = to_fpkt;
    s.user = fp;
    asyn_start(&s);
    asyn_run(&s, (int64_t)(2.2 * s.lpf * s.ppl));
    asyn_pad(&s);
    marvin_fpkt_flush(fp);
    marvin_fpkt_free(fp);

    /* reference: marvin_acap alone */
    out_t ref;
    memset(&ref, 0, sizeof(ref));
    marvin_acap_t *a = mk_acap(ntsc, &ref);
    for (size_t o = 0; o + 2 <= rs.n;) {
        unsigned len = rs.buf[o] | rs.buf[o + 1] << 8;
        acap_inline(a, rs.buf + o + 2, len);
        o += 2 + len;
    }
    const marvin_acap_stats_t *as = marvin_acap_stats(a);
    CHECK(as->raw_coded_2d > 1000, "most records 2-D");
    CHECK(as->raw_noref > 0, "some 2-D records without their reference (lost packets)");
    printf("  reference: %llu records, 2-D %llu, no reference %llu, badcode %llu\n",
           (unsigned long long)ref.n, (unsigned long long)as->raw_coded_2d, (unsigned long long)as->raw_noref,
           (unsigned long long)ref.bad);
    marvin_acap_free(a);

    static const int threads[] = { 1, 2, 4, 8 };
    static const unsigned batches[] = { 1, 7, 100, 1024 };
    for (unsigned t = 0; t < 4; t++)
        for (unsigned b = 0; b < 4; b++) {
            out_t got;
            memset(&got, 0, sizeof(got));
            marvin_acap_t *a2 = mk_acap(ntsc, &got);
            marvin_rawdec_config_t rc;
            marvin_rawdec_config_default(&rc);
            rc.threads = threads[t];
            rc.batch = batches[b];
            rc.min_segment = b == 0 ? 1 : 4;
            rc.line_pairs = ntsc ? 858 : 864;
            rc.on_record = to_acap;
            rc.user = a2;
            marvin_rawdec_t *d = marvin_rawdec_new(&rc);
            for (size_t o = 0; o + 2 <= rs.n;) {
                unsigned len = rs.buf[o] | rs.buf[o + 1] << 8;
                marvin_rawdec_push(d, rs.buf + o + 2, len);
                o += 2 + len;
            }
            marvin_rawdec_flush(d);
            const marvin_rawdec_stats_t *st = marvin_rawdec_stats(d);
            int same = got.n == ref.n && got.bad == ref.bad;
            for (uint64_t i = 0; same && i < ref.n; i++)
                same = got.rec[i] == ref.rec[i] && got.hash[i] == ref.hash[i] && got.flag[i] == ref.flag[i];
            char msg[160];
            snprintf(msg, sizeof msg, "threads %d batch %u: identical to marvin_acap (records %llu / %llu, bad %llu / %llu)",
                     threads[t], batches[b], (unsigned long long)got.n, (unsigned long long)ref.n,
                     (unsigned long long)got.bad, (unsigned long long)ref.bad);
            CHECK(same, msg);
            CHECK(st->decoded + st->bad == st->coded, "every coded record decoded or passed on");
            CHECK(st->bad == ref.bad, "bad = marvin_acap's badcode");
            if (batches[b] >= 100)
                CHECK(st->segments > st->batches, "batches cut into several segments");
            if (t == 3 && b == 3)
                printf("  threads %u (workers), batch 1024: %llu batches, %llu segments, decoded %llu (2-D %llu), passed on "
                       "still coded %llu\n", st->threads, (unsigned long long)st->batches,
                       (unsigned long long)st->segments, (unsigned long long)st->decoded,
                       (unsigned long long)st->decoded_2d, (unsigned long long)st->bad);
            marvin_rawdec_free(d);
            marvin_acap_free(a2);
            free(got.rec);
            free(got.hash);
            free(got.flag);
        }
    free(ref.rec);
    free(ref.hash);
    free(ref.flag);
    free(rs.buf);
}

int main(void)
{
    run(0, 0);
    run(1, 0);
    run(0, 1);
    run(1, 1);
    if (g_failures) {
        printf("test_marvin_rawdec: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_marvin_rawdec: all passed\n");
    return 0;
}
