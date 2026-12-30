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

/* Records and audio packets of the acap / araw images, joined by sample index (marvin_ajoin.h). */

#include "marvin_ajoin.h"

#include <stdlib.h>
#include <string.h>

#define HEADER   7u              /* of a record (marvin_acap.h) */
#define PCM_CAP  131072u         /* stereo samples kept ahead of the records (2.7 s) */
#define SEGS     512u            /* pieces without a hole kept */
/* A record is taken as old (delayed on the host) up to this far behind the audio, beyond it as a wrap
 * later (records missing): 1.02 s of delay, 0.34 s ahead */
#define REC_BACK 0xC000u
#define REC_STEP 8u             /* the most samples a record counts for in clk (a line has 3-4) */

typedef struct {
    size_t off;                  /* in buf */
    unsigned len;
    uint64_t index;
    uint64_t clk;                /* j->clk when it came */
} rec_t;

typedef struct {
    uint64_t s, e;               /* samples [s, e) */
} seg_t;

struct marvin_ajoin {
    marvin_ajoin_config_t c;
    marvin_ajoin_stats_t st;

    /* records held, oldest first: r[(r0 + i) % rcap]; their bytes in buf, a ring where a record is never
     * split (one that does not fit before the end starts at 0) */
    rec_t *r;
    unsigned rcap, r0, nr;
    uint8_t *buf;
    size_t bcap, bw, bytes;      /* bw: where the next one goes */
    uint64_t rec_last;           /* index of the newest record */
    int have_rec;
    uint64_t clk;                /* samples the records stand for, without the jumps where some are missing:
                                  * the time that passes while a record waits */
    uint64_t last_n;             /* samples the record delivered last owned */

    /* audio: sample i at pcm[i % PCM_CAP]; the pieces that are there, in order */
    int16_t *pcm;
    seg_t seg[SEGS];
    unsigned s0, ns;
    uint64_t aend;               /* end of the newest audio, or of what was given up */
    uint64_t agot;               /* end of the newest audio that came: the next packet is never below it */
    uint64_t hole;               /* length of the hole at the end of what was delivered (0: none) */
    int flushing;
    /* a leap waiting for the packet that continues it */
    int have_cand;
    uint8_t cand[MARVIN_AJOIN_PACKET];
};

static unsigned rd16(const uint8_t *p)
{
    return (unsigned)p[0] | (unsigned)p[1] << 8;
}

int marvin_ajoin_is_audio(const uint8_t *p)
{
    for (unsigned o = 0; o < 512; o += MARVIN_AJOIN_PACKET)
        if (p[o] != MARVIN_AJOIN_MARK || p[o + 1] > 7)
            return 0;
    return 1;
}

marvin_ajoin_t *marvin_ajoin_new(const marvin_ajoin_config_t *cfg)
{
    marvin_ajoin_t *j = calloc(1, sizeof(*j));
    if (!j)
        return NULL;
    if (cfg)
        j->c = *cfg;
    if (!j->c.wait_samples)
        j->c.wait_samples = 9600;
    if (!j->c.max_records)
        j->c.max_records = 6400;
    if (!j->c.max_bytes)
        j->c.max_bytes = 8u << 20;
    j->rcap = 256;
    j->bcap = 256u << 10;
    j->r = malloc(j->rcap * sizeof(*j->r));
    j->buf = malloc(j->bcap);
    j->pcm = malloc((size_t)PCM_CAP * 4);
    if (!j->r || !j->buf || !j->pcm) {
        marvin_ajoin_free(j);
        return NULL;
    }
    return j;
}

void marvin_ajoin_free(marvin_ajoin_t *j)
{
    if (!j)
        return;
    free(j->r);
    free(j->buf);
    free(j->pcm);
    free(j);
}

unsigned marvin_ajoin_held(const marvin_ajoin_t *j)
{
    return j->nr;
}

const marvin_ajoin_stats_t *marvin_ajoin_stats(const marvin_ajoin_t *j)
{
    return &j->st;
}

/* ------------------------------------------------------------------ delivery */

static void hole_add(marvin_ajoin_t *j, uint64_t n)
{
    marvin_ajoin_stats_t *s = &j->st;
    if (!n)
        return;
    if (!j->hole)
        s->lost_runs++;
    s->lost_samples += n;
    j->hole += n;
    if (j->hole > s->lost_max)
        s->lost_max = j->hole;
}

static void seg_drop(marvin_ajoin_t *j)
{
    j->s0 = (j->s0 + 1) % SEGS;
    j->ns--;
}

/* the samples [at, to) that are there; the rest is a loss */
static void audio_range(marvin_ajoin_t *j, uint64_t at, uint64_t to)
{
    while (j->ns) {
        seg_t *g = &j->seg[j->s0];
        if (g->s >= to)
            break;
        if (g->e <= at) {                /* behind: before the first record, or given up */
            j->st.late_samples += g->e - g->s;
            seg_drop(j);
            continue;
        }
        if (g->s < at) {
            j->st.late_samples += at - g->s;
            g->s = at;
        }
        hole_add(j, g->s - at);
        j->hole = 0;
        uint64_t e = g->e < to ? g->e : to;
        for (at = g->s; at < e;) {
            unsigned o = (unsigned)(at % PCM_CAP), n = PCM_CAP - o;
            if (n > e - at)
                n = (unsigned)(e - at);
            if (j->c.on_audio)
                j->c.on_audio(j->c.user, at, j->pcm + 2 * (size_t)o, n);
            j->st.samples += n;
            at += n;
        }
        if (g->e > to) {
            g->s = to;
            return;
        }
        seg_drop(j);
    }
    if (at < to) {
        if (j->flushing && !j->ns)
            j->st.tail_samples += to - at;
        else
            hole_add(j, to - at);
    }
}

/* the oldest record out, with its samples up to end */
static void rec_out(marvin_ajoin_t *j, uint64_t end)
{
    rec_t x = j->r[j->r0];
    if (j->c.on_record)
        j->c.on_record(j->c.user, j->buf + x.off, x.len, x.index);
    j->r0 = (j->r0 + 1) % j->rcap;
    j->nr--;
    j->bytes -= x.len;
    if (end > x.index)
        audio_range(j, x.index, end);
    j->last_n = end - x.index;
    if (j->aend < end)
        j->aend = end;                   /* given up: what still comes of it is late */
}

/* the record after the oldest one: its index is the oldest one's end */
static const rec_t *second(const marvin_ajoin_t *j)
{
    return &j->r[(j->r0 + 1) % j->rcap];
}

static void pump(marvin_ajoin_t *j)
{
    while (j->nr > 1) {
        uint64_t end = second(j)->index;
        if (j->aend < end) {
            if (j->clk - second(j)->clk < j->c.wait_samples && j->nr <= j->c.max_records &&
                j->bytes <= j->c.max_bytes)
                return;
            j->st.given_up++;
        }
        rec_out(j, end);
    }
}

/* ------------------------------------------------------------------ records */

/* room for one more record of len bytes (len > 0) at *off; the held ones may move */
static int reserve(marvin_ajoin_t *j, size_t len, size_t *off)
{
    if (j->nr == j->rcap) {
        rec_t *n = malloc((size_t)j->rcap * 2 * sizeof(*n));
        if (!n)
            return -1;
        for (unsigned i = 0; i < j->nr; i++)
            n[i] = j->r[(j->r0 + i) % j->rcap];
        free(j->r);
        j->r = n;
        j->r0 = 0;
        j->rcap *= 2;
    }
    if (!j->nr) {
        j->bw = 0;
        if (len <= j->bcap) {
            *off = 0;
            return 0;
        }
    } else {
        size_t first = j->r[j->r0].off;  /* the oldest byte held; bw never reaches it from below */
        if (j->bw > first) {
            if (j->bcap - j->bw >= len) {
                *off = j->bw;
                return 0;
            }
            if (first > len) {
                *off = 0;
                return 0;
            }
        } else if (first - j->bw > len) {
            *off = j->bw;
            return 0;
        }
    }
    size_t cap = j->bcap * 2;
    while (cap < 2 * (j->bytes + j->nr + len))
        cap *= 2;
    uint8_t *b = malloc(cap);
    if (!b)
        return -1;
    size_t w = 0;
    for (unsigned i = 0; i < j->nr; i++) {
        rec_t *x = &j->r[(j->r0 + i) % j->rcap];
        memcpy(b + w, j->buf + x->off, x->len);
        x->off = w;
        w += x->len + 1u;
    }
    free(j->buf);
    j->buf = b;
    j->bcap = cap;
    j->bw = w;
    *off = w;
    return 0;
}

void marvin_ajoin_record(marvin_ajoin_t *j, const uint8_t *rec, unsigned len)
{
    if (!rec)
        return;
    j->st.records++;
    uint64_t index = j->rec_last;
    if (len >= HEADER) {
        unsigned i16 = rd16(rec + 3);
        index = j->have_rec ? index + ((i16 - (unsigned)index) & 0xffffu) : i16;
        while (index + REC_BACK < j->aend)   /* records missing for longer: the audio went on */
            index += 0x10000u;
        j->have_rec = 1;
    }
    /* len + 1: a record of no bytes has a place of its own too */
    size_t off;
    while (reserve(j, (size_t)len + 1, &off) != 0) {
        /* out of memory: the oldest goes (nothing held: this record is lost) */
        if (!j->nr)
            return;
        j->st.given_up++;
        rec_out(j, j->nr > 1 ? second(j)->index : index);
    }
    j->clk += index - j->rec_last < REC_STEP ? index - j->rec_last : REC_STEP;
    j->rec_last = j->st.rec_index = index;
    memcpy(j->buf + off, rec, len);
    rec_t *x = &j->r[(j->r0 + j->nr) % j->rcap];
    x->off = off;
    x->len = len;
    x->index = index;
    x->clk = j->clk;
    j->bw = off + len + 1;
    j->nr++;
    j->bytes += len;
    if (j->nr > j->st.held_max)
        j->st.held_max = j->nr;
    if (j->bytes > j->st.held_bytes_max)
        j->st.held_bytes_max = j->bytes;
    pump(j);
}

/* ------------------------------------------------------------------ audio */

static void take(marvin_ajoin_t *j, const uint8_t *p, uint64_t first)
{
    marvin_ajoin_stats_t *s = &j->st;
    uint64_t end = first + MARVIN_AJOIN_PACKET_SAMPLES;
    /* room: the oldest samples go when the records are far behind */
    while (j->ns && end - j->seg[j->s0].s > PCM_CAP) {
        seg_t *g = &j->seg[j->s0];
        uint64_t to = end - PCM_CAP;
        if (g->e > to) {
            s->overflow_samples += to - g->s;
            g->s = to;
            break;
        }
        s->overflow_samples += g->e - g->s;
        seg_drop(j);
    }
    for (unsigned i = 0; i < MARVIN_AJOIN_PACKET_SAMPLES; i++) {
        size_t o = 2 * (size_t)((first + i) % PCM_CAP);
        j->pcm[o] = (int16_t)rd16(p + 4 + 4 * i);
        j->pcm[o + 1] = (int16_t)rd16(p + 6 + 4 * i);
    }
    seg_t *last = j->ns ? &j->seg[(j->s0 + j->ns - 1) % SEGS] : NULL;
    if (last && last->e == first) {
        last->e = end;
    } else {
        if (j->ns == SEGS) {
            s->overflow_samples += j->seg[j->s0].e - j->seg[j->s0].s;
            seg_drop(j);
        }
        j->seg[(j->s0 + j->ns++) % SEGS] = (seg_t){ first, end };
    }
    j->aend = end;
    j->agot = end;
}

static void count_packet(marvin_ajoin_t *j, const uint8_t *p)
{
    marvin_ajoin_stats_t *s = &j->st;
    s->packets++;
    s->not_ready += (p[1] & MARVIN_AJOIN_F_NOT_READY) != 0;
    s->invalid += (p[1] & MARVIN_AJOIN_F_INVALID) != 0;
    s->lost_flag += (p[1] & MARVIN_AJOIN_F_LOST) != 0;
}

static uint64_t known(const marvin_ajoin_t *j)
{
    return j->aend > j->rec_last ? j->aend : j->rec_last;
}

/* the extended index of a packet: audio never goes back, so from the end of what came on; of those with
 * these 16 bits the one closest to where the stream is known to be. (Below aend: samples that were given up
 * and come after all. Without that, any loss of up to 1.37 s on both paths is taken forward.) */
static uint64_t extend(const marvin_ajoin_t *j, unsigned i16)
{
    uint64_t x = j->agot + ((i16 - (unsigned)j->agot) & 0xffffu);
    while (x + 0x8000u < known(j))
        x += 0x10000u;
    return x;
}

/* a packet whose index is settled */
static void accept(marvin_ajoin_t *j, const uint8_t *p, uint64_t first)
{
    count_packet(j, p);
    if (first + MARVIN_AJOIN_PACKET_SAMPLES > j->aend) {
        take(j, p, first);
    } else {
        j->st.late_samples += MARVIN_AJOIN_PACKET_SAMPLES;
        j->agot = first + MARVIN_AJOIN_PACKET_SAMPLES;
    }
}

static void packet(marvin_ajoin_t *j, const uint8_t *p)
{
    if (p[0] != MARVIN_AJOIN_MARK || p[1] > 7) {
        j->st.malformed++;
        return;
    }
    unsigned i16 = rd16(p + 2);
    if (j->have_cand) {
        unsigned c16 = rd16(j->cand + 2);
        j->have_cand = 0;
        if (((i16 - c16) & 0xffffu) == MARVIN_AJOIN_PACKET_SAMPLES) {
            accept(j, j->cand, extend(j, c16));
        } else {
            j->st.stray++;
        }
    }
    uint64_t first = extend(j, i16);
    if (first > known(j) + MARVIN_AJOIN_LEAP) {
        memcpy(j->cand, p, sizeof(j->cand));
        j->have_cand = 1;
        return;
    }
    accept(j, p, first);
}

void marvin_ajoin_audio(marvin_ajoin_t *j, const uint8_t *data, size_t len)
{
    size_t o = 0;
    for (; o + MARVIN_AJOIN_PACKET <= len; o += MARVIN_AJOIN_PACKET)
        packet(j, data + o);
    if (o < len)
        j->st.malformed++;
    pump(j);
}

void marvin_ajoin_on_record(void *user, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len)
{
    marvin_ajoin_t *j = user;
    if (stream == MARVIN_FPKT_ST_VIDEO && rtype == 1)
        marvin_ajoin_record(j, p, len);
    else
        j->st.unknown++;
}

void marvin_ajoin_feed(marvin_ajoin_t *j, marvin_fpkt_t *f, unsigned ep, const uint8_t *data, size_t len, uint64_t now_ms)
{
    if (ep == MARVIN_AJOIN_EP_AUDIO) {
        marvin_ajoin_audio(j, data, len);
        return;
    }
    if (ep == 1) {
        /* runs of audio packets; anything else is marvin_fpkt's (it checks and counts) */
        size_t n = 0;
        while (n + MARVIN_FPKT_SIZE <= len && marvin_ajoin_is_audio(data + n))
            n += MARVIN_FPKT_SIZE;
        if (n) {
            marvin_fpkt_one_endpoint(f);
            marvin_ajoin_audio(j, data, n);
            if (n < len)
                marvin_ajoin_feed(j, f, ep, data + n, len - n, now_ms);
            return;
        }
        for (n = MARVIN_FPKT_SIZE; n + MARVIN_FPKT_SIZE <= len && !marvin_ajoin_is_audio(data + n);)
            n += MARVIN_FPKT_SIZE;
        if (n + MARVIN_FPKT_SIZE <= len) {
            marvin_fpkt_feed(f, ep, data, n, now_ms);
            marvin_ajoin_feed(j, f, ep, data + n, len - n, now_ms);
            return;
        }
    }
    marvin_fpkt_feed(f, ep, data, len, now_ms);
}

void marvin_ajoin_flush(marvin_ajoin_t *j)
{
    j->flushing = 1;
    uint64_t end = j->aend;
    while (j->nr > 1 && j->r[j->r0].index <= end + MARVIN_AJOIN_TAIL)
        rec_out(j, second(j)->index);
    if (j->nr && j->r[j->r0].index > end + MARVIN_AJOIN_TAIL) {
        j->st.tail_records += j->nr;
        j->nr = 0;
        j->bytes = 0;
    } else if (j->nr) {
        uint64_t s = j->r[j->r0].index, e = s + (j->last_n < 8 ? j->last_n : 8);
        rec_out(j, e <= end ? e : end > s ? end : s);
    }
    j->flushing = 0;
}
