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

/* marvin_ajoin: records and audio packets joined by sample index, whatever comes late, early or not at all.
 * The model: record k starts at sample index idx(k); sample i is (i mod 2^15, ~i); every delivered sample
 * must carry its index's value, lie in its record's range and come in order. */

#include "marvin_ajoin.h"
#include "marvin_acap.h"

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

static uint32_t g_rng = 99;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

/* ------------------------------------------------------------------ receiver */

typedef struct {
    uint64_t nrec, nsmp;
    uint64_t rec_no, rec_index;    /* the last record: its number (payload), its index */
    uint64_t next;                 /* first sample allowed now */
    uint64_t hole_max;             /* the largest step between samples */
    unsigned bad_order, bad_value, bad_index, bad_range;
    uint64_t base;                 /* added to the wire's 0-based indexes (a stream from the middle) */
    uint64_t max_ahead;            /* newest record given minus the one delivered (records held) */
    uint64_t given;
} rx_t;

/* samples per record: 3 or 4, 3.072 on average (PAL lines) */
static uint64_t idx(uint64_t k)
{
    return k * 3072 / 1000;
}

static void on_rec(void *user, const uint8_t *rec, unsigned len, uint64_t index)
{
    rx_t *r = user;
    uint64_t no = rec[7] | rec[8] << 8 | (uint64_t)rec[9] << 16;
    if (len != 10 + no % 50)
        r->bad_order++;
    if (r->nrec && no <= r->rec_no)
        r->bad_order++;
    if (index != idx(no) + r->base)
        r->bad_index++;
    if (index < r->next)
        r->bad_range++;            /* samples of this record went out before it */
    r->rec_no = no;
    r->rec_index = index;
    r->nrec++;
    if (r->given - no > r->max_ahead)
        r->max_ahead = r->given - no;
}

static void on_aud(void *user, uint64_t first, const int16_t *pcm, unsigned n)
{
    rx_t *r = user;
    if (!r->nrec || first < r->rec_index || first < r->next)
        r->bad_range++;
    if (r->next && first - r->next > r->hole_max)
        r->hole_max = first - r->next;
    for (unsigned i = 0; i < n; i++) {
        uint64_t s = first + i - r->base;
        if (pcm[2 * i] != (int16_t)(uint16_t)s || pcm[2 * i + 1] != (int16_t)(uint16_t)~(s >> 3))
            r->bad_value++;
    }
    r->next = first + n;
    r->nsmp += n;
}

/* ------------------------------------------------------------------ transmitter */

static void put_rec(marvin_ajoin_t *j, rx_t *r, uint64_t k)
{
    uint8_t b[64] = { 0 };
    uint64_t i = idx(k) + r->base;
    b[3] = (uint8_t)i;
    b[4] = (uint8_t)(i >> 8);
    b[7] = (uint8_t)k;
    b[8] = (uint8_t)(k >> 8);
    b[9] = (uint8_t)(k >> 16);
    r->given = k;
    marvin_ajoin_record(j, b, 10 + (unsigned)(k % 50));
}

static void mk_aud(uint8_t p[64], uint64_t first, uint64_t base, unsigned flags)
{
    p[0] = MARVIN_AJOIN_MARK;
    p[1] = (uint8_t)flags;
    p[2] = (uint8_t)(first + base);
    p[3] = (uint8_t)((first + base) >> 8);
    for (unsigned i = 0; i < 15; i++) {
        uint16_t l = (uint16_t)(first + i), x = (uint16_t)~((first + i) >> 3);
        p[4 + 4 * i] = (uint8_t)l;
        p[5 + 4 * i] = (uint8_t)(l >> 8);
        p[6 + 4 * i] = (uint8_t)x;
        p[7 + 4 * i] = (uint8_t)(x >> 8);
    }
}

static void put_aud(marvin_ajoin_t *j, const rx_t *r, uint64_t first)
{
    uint8_t p[64];
    mk_aud(p, first, r->base, 0);
    marvin_ajoin_audio(j, p, 64);
}

typedef struct {
    const char *name;
    uint64_t nrec;                 /* records in the stream */
    int64_t late;                  /* audio comes this many samples later than it could (< 0: earlier than its records) */
    uint64_t rl_from, rl_to;       /* records lost */
    uint64_t al_from, al_to;       /* audio packets (by first sample) lost */
    uint64_t base;
    unsigned jitter;               /* audio delivered in bursts of up to this many packets */
    /* expected */
    uint64_t lost;                 /* samples lost (of delivered records) */
    uint64_t lost_runs;
    int given_up;                  /* records given up on: 1 some, 0 none */
} case_t;

static void run_case(const case_t *c)
{
    rx_t r;
    memset(&r, 0, sizeof(r));
    r.base = c->base;
    marvin_ajoin_config_t cfg = { 0, 0, 0, on_rec, on_aud, &r };
    marvin_ajoin_t *j = marvin_ajoin_new(&cfg);
    uint64_t a = 0;
    unsigned burst = 0;
    int64_t end = (int64_t)idx(c->nrec);
    for (uint64_t k = 0; k < c->nrec; k++) {
        /* the audio that is there when record k is complete (its end = record k + 1's start) */
        if (c->late < 0)
            for (; (int64_t)a + 15 <= (int64_t)idx(k) - c->late && (int64_t)a + 15 <= end; a += 15)
                if (a < c->al_from || a >= c->al_to)
                    put_aud(j, &r, a);
        if (k < c->rl_from || k >= c->rl_to)
            put_rec(j, &r, k);
        if (c->late >= 0 && burst-- == 0) {
            for (; (int64_t)a + 15 + c->late <= (int64_t)idx(k); a += 15)
                if (a < c->al_from || a >= c->al_to)
                    put_aud(j, &r, a);
            burst = c->jitter ? rnd() % c->jitter : 0;
        }
    }
    for (; (int64_t)a + 15 <= end; a += 15)
        if (a < c->al_from || a >= c->al_to)
            put_aud(j, &r, a);
    marvin_ajoin_flush(j);
    const marvin_ajoin_stats_t *s = marvin_ajoin_stats(j);
    printf("  %s: records %llu, samples %llu, lost %llu in %llu run(s), given up %llu, late %llu, held at most %u\n",
           c->name, (unsigned long long)r.nrec, (unsigned long long)r.nsmp, (unsigned long long)s->lost_samples,
           (unsigned long long)s->lost_runs, (unsigned long long)s->given_up, (unsigned long long)s->late_samples,
           s->held_max);
    CHECKEQ(r.bad_order + r.bad_index + r.bad_range + r.bad_value, 0, "every sample with its record, exact indexes");
    CHECKEQ(r.nrec, c->nrec - (c->rl_to - c->rl_from), "every record that came");
    CHECKEQ(s->lost_samples, c->lost, "samples lost");
    CHECKEQ(s->lost_runs, c->lost_runs, "loss runs");
    CHECKEQ(s->given_up != 0, c->given_up, "given up");
    CHECK(r.nsmp + c->lost <= (uint64_t)end && r.nsmp + c->lost + 15 + 4 >= (uint64_t)end, "every sample but the end");
    CHECKEQ(s->malformed + s->stray + s->overflow_samples + s->tail_records, 0, "nothing else");
    CHECKEQ(marvin_ajoin_held(j), 0, "nothing held after the flush");
    marvin_ajoin_free(j);
}

static void test_cases(void)
{
    static const case_t c[] = {
        { "audio on time", 100000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },      /* 307 k samples: the index wraps 4 times */
        { "audio in bursts", 60000, 0, 0, 0, 0, 0, 0, 300, 0, 0, 0 },
        { "audio 40 ms late", 60000, 1920, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { "audio 190 ms late", 60000, 9120, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { "audio 300 ms early", 60000, -14400, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { "one audio packet lost", 20000, 0, 0, 0, 30000, 30015, 0, 0, 15, 1, 0 },
        { "0.1 s of audio lost, late", 20000, 1000, 0, 0, 30000, 34800, 0, 0, 4800, 1, 0 },
        { "0.5 s of audio lost", 20000, 0, 0, 0, 15000, 39000, 0, 0, 24000, 1, 1 },
        { "3 s of audio lost (wraps)", 80000, 0, 0, 0, 30000, 174000, 0, 0, 144000, 1, 1 },
        { "10 records lost", 20000, 0, 5000, 5010, 0, 0, 0, 0, 0, 0, 0 },
        { "0.5 s of records lost", 30000, 0, 5000, 12800, 0, 0, 0, 0, 0, 0, 0 },
        { "2.5 s of records lost (wraps)", 80000, 0, 5000, 44000, 0, 0, 0, 0, 0, 0, 0 },
        { "0.5 s of records lost, audio 100 ms late", 30000, 4800, 5000, 12800, 0, 0, 0, 0, 0, 0, 0 },
        { "0.9 s of both lost", 40000, 0, 5000, 19000, 15360, 58365, 0, 0, 43005, 1, 0 },
        { "0.95 s of both lost", 40000, 0, 5000, 19844, 15360, 60960, 0, 0, 45600, 1, 0 },
        { "0.95 s of both lost, audio first after it", 40000, -200, 5000, 19844, 15360, 60960, 0, 0, 45600, 1, 0 },
        { "1.25 s of both lost", 50000, 0, 5000, 24532, 15360, 75360, 0, 0, 60000, 1, 0 },
        { "1.25 s of both lost, audio first after it", 50000, -200, 5000, 24532, 15360, 75360, 0, 0, 60000, 1, 0 },
        { "1.25 s of both lost, audio 40 ms late", 50000, 1920, 5000, 24532, 15360, 75360, 0, 0, 60000, 1, 0 },
        { "both lost, audio a little longer", 40000, 0, 5000, 5100, 15360, 15975, 0, 0, 615, 1, 0 },
        { "both lost, records longer", 40000, 0, 5000, 5100, 15450, 15540, 0, 0, 90, 1, 0 },
        { "first index 60000", 30000, 0, 0, 0, 0, 0, 60000, 0, 0, 0, 0 },
    };
    for (unsigned i = 0; i < sizeof(c) / sizeof(c[0]); i++)
        run_case(&c[i]);
}

/* the codec stops in the middle of a packet: the counter stands still, the samples of the part packet
 * never come. The picture goes on (after one wait), at once from then on; the codec comes back */
static void test_codec_stop(void)
{
    rx_t r;
    memset(&r, 0, sizeof(r));
    marvin_ajoin_config_t cfg = { 0, 1000, 0, NULL, NULL, NULL };
    marvin_ajoin_t *j = marvin_ajoin_new(&cfg);
    uint8_t rec[7] = { 0 };
    uint64_t i = 0, a = 0;
    unsigned worst = 0;
    for (unsigned k = 0; k < 20000; k++) {
        if (k < 5002 || k >= 15000)
            i += 3;                            /* 15006 samples at the stop: 6 in a part packet */
        rec[3] = (uint8_t)i;
        rec[4] = (uint8_t)(i >> 8);
        marvin_ajoin_record(j, rec, 7);
        for (; a + 15 <= i; a += 15)
            put_aud(j, &r, a);
        if (k == 6100)
            CHECK(marvin_ajoin_held(j) <= 1, "codec stopped: nothing waits any more");
        if (k > 6100 && k < 15000 && marvin_ajoin_held(j) > worst)
            worst = marvin_ajoin_held(j);
    }
    CHECK(worst <= 1, "codec stopped: each record goes out when the next one comes");
    marvin_ajoin_flush(j);
    const marvin_ajoin_stats_t *s = marvin_ajoin_stats(j);
    CHECK(s->held_max >= 1000 && s->held_max <= 1002, "bounded by max_records");
    CHECK(s->given_up > 0 && s->given_up <= 1001, "given up once");
    CHECKEQ(s->lost_samples, 6, "the part packet's samples, given up");
    CHECKEQ(s->late_samples, 6 + 3, "... which came with the codec again (3: before the first record)");
    CHECKEQ(s->stray, 0, "no stray packet");
    marvin_ajoin_free(j);
}

/* no audio at all: the records come 200 ms late, never held longer; max_bytes bounds the memory */
static void test_no_audio(void)
{
    rx_t r;
    memset(&r, 0, sizeof(r));
    marvin_ajoin_config_t cfg = { 0, 0, 0, on_rec, on_aud, &r };
    marvin_ajoin_t *j = marvin_ajoin_new(&cfg);
    for (uint64_t k = 0; k < 10000; k++)
        put_rec(j, &r, k);
    CHECK(r.max_ahead <= 9600 / 3 + 1 && r.nrec > 6800, "no audio: records 200 ms late");
    marvin_ajoin_flush(j);
    CHECKEQ(r.nsmp, 0, "no samples");
    CHECKEQ(r.bad_order + r.bad_index, 0, "in order");
    CHECKEQ(r.nrec + marvin_ajoin_stats(j)->tail_records, 10000, "the end is where the audio ends");
    CHECKEQ(marvin_ajoin_stats(j)->lost_runs, 1, "one loss");
    marvin_ajoin_free(j);
    memset(&r, 0, sizeof(r));
    cfg.max_bytes = 20000;
    j = marvin_ajoin_new(&cfg);
    for (uint64_t k = 0; k < 10000; k++)
        put_rec(j, &r, k);
    CHECK(marvin_ajoin_stats(j)->held_bytes_max <= 20000 + 60, "max_bytes");
    CHECKEQ(r.bad_order + r.bad_index, 0, "in order");
    marvin_ajoin_free(j);
}

/* packets of an earlier stream in front (a crashed app's), one leap in the middle; garbage */
static void test_stray(void)
{
    rx_t r;
    memset(&r, 0, sizeof(r));
    marvin_ajoin_config_t cfg = { 0, 0, 0, on_rec, on_aud, &r };
    marvin_ajoin_t *j = marvin_ajoin_new(&cfg);
    uint8_t p[64];
    mk_aud(p, 50000, 0, 0);
    marvin_ajoin_audio(j, p, 64);
    mk_aud(p, 41000, 0, 0);
    marvin_ajoin_audio(j, p, 64);
    memset(p, 0x70, 64);
    marvin_ajoin_audio(j, p, 64);
    mk_aud(p, 0, 0, 0x08);
    marvin_ajoin_audio(j, p, 64);
    marvin_ajoin_audio(j, p, 63);
    uint64_t a = 0;
    for (uint64_t k = 0; k < 20000; k++) {
        put_rec(j, &r, k);
        for (; a + 15 <= idx(k); a += 15) {
            if (a == 30000) {
                mk_aud(p, a + 40000, 0, MARVIN_AJOIN_F_NOT_READY);
                marvin_ajoin_audio(j, p, 64);
            }
            mk_aud(p, a, 0, a == 15000 ? MARVIN_AJOIN_F_INVALID | MARVIN_AJOIN_F_LOST : a < 45 ? MARVIN_AJOIN_F_NOT_READY : 0);
            marvin_ajoin_audio(j, p, 64);
        }
    }
    marvin_ajoin_flush(j);
    const marvin_ajoin_stats_t *s = marvin_ajoin_stats(j);
    CHECKEQ(r.bad_order + r.bad_index + r.bad_range + r.bad_value, 0, "stray: the stream as if alone");
    CHECKEQ(s->stray, 3, "stray: three packets of no stream");
    CHECKEQ(s->malformed, 3, "stray: mark, reserved bit, length");
    CHECKEQ(s->lost_samples, 0, "stray: nothing lost");
    CHECKEQ(s->not_ready, 3, "flags: not ready");
    CHECKEQ(s->invalid, 1, "flags: invalid slot");
    CHECKEQ(s->lost_flag, 1, "flags: lost");
    marvin_ajoin_free(j);
}

/* the CPU route's stop: the audio ends some ms before the video */
static void test_stop(void)
{
    for (unsigned ahead = 0; ahead <= 2000; ahead += 500) {
        rx_t r;
        memset(&r, 0, sizeof(r));
        marvin_ajoin_config_t cfg = { 0, 0, 0, on_rec, on_aud, &r };
        marvin_ajoin_t *j = marvin_ajoin_new(&cfg);
        for (uint64_t k = 0; k < 5000 + ahead; k++) {
            put_rec(j, &r, k);
            if (k < 5000 && idx(k) / 15 > idx(k ? k - 1 : 0) / 15)
                put_aud(j, &r, idx(k) / 15 * 15 - 15);
        }
        marvin_ajoin_flush(j);
        const marvin_ajoin_stats_t *s = marvin_ajoin_stats(j);
        CHECKEQ(s->lost_samples, 0, "stop: no loss");
        CHECK(r.rec_index <= r.next + MARVIN_AJOIN_TAIL, "stop: the records end where the audio does");
        CHECKEQ(r.nrec + s->tail_records, 5000 + ahead, "stop: the rest counted");
        CHECK((s->tail_records != 0) == (ahead > 0), "stop: tail records");
        CHECKEQ(r.bad_order + r.bad_index + r.bad_range + r.bad_value, 0, "stop: exact");
        marvin_ajoin_free(j);
    }
}

/* the USB side: both routes through marvin_ajoin_feed */
static void test_feed(int direct)
{
    rx_t r;
    memset(&r, 0, sizeof(r));
    marvin_ajoin_config_t cfg = { 0, 0, 0, on_rec, on_aud, &r };
    marvin_ajoin_t *j = marvin_ajoin_new(&cfg);
    marvin_fpkt_config_t fc = { MARVIN_FPKT_DESIGN_ACAP, 2, 4096, 1000, marvin_ajoin_on_record, j };
    marvin_fpkt_t *f = marvin_fpkt_new(&fc);
    static uint8_t tr[2][8 * 512], pay[MARVIN_FPKT_PAYLOAD];
    unsigned tn[2] = { 0, 0 }, pn = 0, an = 0;
    int boundary = -1;
    uint32_t seq = 0;
    uint64_t a = 0;
    static uint8_t apk[512];
    for (uint64_t k = 0; k < 30000; k++) {
        uint8_t rec[2 + 64] = { 0 };
        unsigned len = 10 + (unsigned)(k % 50);
        uint64_t i = idx(k);
        rec[0] = (uint8_t)(0x10 | len >> 8);
        rec[1] = (uint8_t)len;
        rec[5] = (uint8_t)i;
        rec[6] = (uint8_t)(i >> 8);
        rec[9] = (uint8_t)k;
        rec[10] = (uint8_t)(k >> 8);
        rec[11] = (uint8_t)(k >> 16);
        for (unsigned b = 0; b < len + 2; b++) {
            if (!b && boundary < 0)
                boundary = (int)pn;
            pay[pn++] = rec[b];
            if (pn < MARVIN_FPKT_PAYLOAD)
                continue;
            marvin_fpkt_header_t h = { MARVIN_FPKT_ST_VIDEO, seq ? 0 : MARVIN_FPKT_FLAG_START, MARVIN_FPKT_DESIGN_ACAP,
                                    MARVIN_FPKT_VERSION_ANALOG, seq, boundary < 0 ? MARVIN_FPKT_NO_BOUNDARY : (unsigned)boundary, 0 };
            unsigned e = direct ? 0 : seq & 1;
            seq++;
            if (seq % 97) {                /* a video packet lost now and then */
                marvin_fpkt_build(tr[e] + tn[e], &h, pay);
                tn[e] += 512;
                if (tn[e] == sizeof(tr[e])) {
                    marvin_ajoin_feed(j, f, e, tr[e], tn[e], k / 16);
                    tn[e] = 0;
                }
            }
            pn = 0;
            boundary = -1;
        }
        for (; a + 15 <= idx(k + 1); a += 15) {
            mk_aud(apk + an, a, 0, 0);
            if (!direct) {
                marvin_ajoin_feed(j, f, MARVIN_AJOIN_EP_AUDIO, apk, 64, k / 16);
                continue;
            }
            an += 64;
            if (an == 512) {
                CHECK(marvin_ajoin_is_audio(apk), "is audio");
                memcpy(tr[1] + tn[1], apk, 512);
                tn[1] += 512;
                an = 0;
                if (tn[1] >= 1024) {
                    marvin_ajoin_feed(j, f, 1, tr[1], tn[1], k / 16);
                    tn[1] = 0;
                }
            }
        }
    }
    for (unsigned e = 0; e < 2; e++)
        marvin_ajoin_feed(j, f, e, tr[e], tn[e], 2000);
    marvin_fpkt_flush(f);
    marvin_ajoin_flush(j);
    const marvin_ajoin_stats_t *s = marvin_ajoin_stats(j);
    const marvin_fpkt_stats_t *fs = marvin_fpkt_stats(f);
    CHECKEQ(r.bad_order + r.bad_index + r.bad_range + r.bad_value, 0, direct ? "direct route" : "CPU route");
    CHECKEQ(s->lost_samples + s->malformed + s->stray, 0, "no audio lost with the video");
    CHECK(fs->stream[3].lost >= seq / 97 && fs->stream[3].lost <= seq / 97 + 8, "video packets lost");
    CHECKEQ(fs->stream[3].lost_by_timeout, 0, "decided by the packets, not by time (one endpoint on the direct route)");
    CHECKEQ(fs->crc_errors[0] + fs->crc_errors[1] + fs->bad_headers, 0, "no audio packet in marvin_fpkt");
    CHECK(r.nrec > 28000 && r.nsmp > 91000, "both streams there");
    marvin_ajoin_free(j);
    marvin_fpkt_free(f);
}

/* anything at all in any order: no crash, never backwards, bounded */
typedef struct {
    uint64_t last;
    unsigned bad;
    volatile uint8_t sum;          /* every byte given out is read (sanitizer) */
} fz_t;
static void fz_rec(void *u, const uint8_t *rec, unsigned len, uint64_t index)
{
    fz_t *z = u;
    uint8_t x = 0;
    for (unsigned i = 0; i < len; i++)
        x ^= rec[i];
    z->sum ^= x;
    z->bad += index < z->last;
    z->last = index;
}
static void fz_aud(void *u, uint64_t first, const int16_t *pcm, unsigned n)
{
    fz_t *z = u;
    int16_t x = 0;
    for (unsigned i = 0; i < 2 * n; i++)
        x ^= pcm[i];
    z->sum ^= (uint8_t)x;
    z->bad += first < z->last || !n;
    z->last = first + n;
}

static void test_fuzz(unsigned rounds)
{
    for (unsigned t = 0; t < rounds; t++) {
        fz_t z = { 0, 0, 0 };
        marvin_ajoin_config_t cfg = { rnd() % 3 ? 0 : rnd() % 3000, rnd() % 3 ? 0 : 1 + rnd() % 500,
                                   rnd() % 3 ? 0 : 1 + rnd() % 100000, fz_rec, fz_aud, &z };
        marvin_ajoin_t *j = marvin_ajoin_new(&cfg);
        unsigned ri = rnd(), ai = ri, wild = 1 + rnd() % 200;
        for (unsigned i = 0; i < 4000; i++) {
            uint8_t b[2100];
            if (rnd() % 3) {
                unsigned len = rnd() % 40 ? 7 + rnd() % 1500 : rnd() % 8;
                memset(b, (int)i, sizeof(b));
                ri += rnd() % wild ? rnd() % 5 : rnd();
                b[3] = (uint8_t)ri;
                b[4] = (uint8_t)(ri >> 8);
                uint8_t *h = malloc(len ? len : 1);
                memcpy(h, b, len);
                marvin_ajoin_record(j, h, len);
                free(h);
            } else {
                ai += rnd() % wild ? 15 : rnd();
                mk_aud(b, ai & 0xffff, 0, rnd() % 8);
                marvin_ajoin_audio(j, b, rnd() % 50 ? 64 : rnd() % 65);
            }
        }
        if (rnd() % 4)
            marvin_ajoin_flush(j);
        CHECK(z.bad == 0, "fuzz: never backwards");
        CHECK(marvin_ajoin_stats(j)->held_bytes_max < (9u << 20), "fuzz: bounded");
        marvin_ajoin_free(j);
        if (g_failures)
            break;
    }
}

int main(int argc, char **argv)
{
    test_cases();
    test_codec_stop();
    test_no_audio();
    test_stray();
    test_stop();
    test_feed(0);
    test_feed(1);
    test_fuzz(argc > 2 && !strcmp(argv[1], "--fuzz") ? (unsigned)strtoul(argv[2], NULL, 0) : 200);
    if (g_failures) {
        printf("test_marvin_ajoin: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_marvin_ajoin: all passed\n");
    return 0;
}
