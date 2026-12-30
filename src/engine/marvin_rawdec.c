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

#include "marvin_rawdec.h"

#include "marvin_acap.h"
#include "marvin_codec.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#define HIST 8u
#define MAX_THREADS 16

typedef struct {
    size_t in_off, out_off;
    unsigned in_len, out_len;
    uint64_t ctr;              /* extended record counter (raw records) */
    unsigned n, rl;            /* samples per lane, raw bytes (coded records) */
    uint8_t coded, is2d, two, swap;
    uint8_t flags;             /* result: MARVIN_RAWDEC_* */
    uint8_t ok;                /* decoded: its lane 0 can be a reference */
} rrec_t;

typedef struct {
    uint8_t *in;
    size_t in_n, in_cap;
    uint8_t *out;
    size_t out_n, out_cap;
    rrec_t *r;
    unsigned nr, rcap;
    unsigned *seg;             /* segment starts; seg[nseg] = nr */
    unsigned nseg;
} batch_t;

typedef struct {
    uint64_t ctr;
    unsigned n;
    int ok;
    uint8_t y[MARVIN_CODEC_MAX_N];
} hist_t;

struct marvin_rawdec {
    marvin_rawdec_config_t c;
    marvin_rawdec_stats_t st;
    batch_t b[2];
    batch_t *fill, *fly;       /* filling / in flight (NULL) */
    uint64_t ctr_next;
    hist_t *hist;              /* the last coded records of the delivered batches */
    unsigned nhist, hist_w;
    /* pool */
    pthread_t th[MAX_THREADS];
    unsigned nth;
    pthread_mutex_t mu;
    pthread_cond_t work, done;
    batch_t *job;
    unsigned next_seg, remaining;
    int quit;
};

unsigned marvin_rawdec_cpus(void)
{
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors ? (unsigned)si.dwNumberOfProcessors : 1u;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (unsigned)n : 1u;
#endif
}

void marvin_rawdec_config_default(marvin_rawdec_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->threads = 0;
    cfg->batch = 1024;
    cfg->line_pairs = 864;
    cfg->min_segment = 16;
}

/* ------------------------------------------------------------------ one record */

static uint8_t lane0_at(const batch_t *b, unsigned j, unsigned off)
{
    const rrec_t *r = &b->r[j];
    const uint8_t *raw = b->out + r->out_off + MARVIN_ACAP_HEADER;
    return r->two ? raw[2 * off + r->swap] : raw[off];
}

/* the part of reference line [st, st + n) (lane-0 positions) that record rr holds: its lane 0 is
 * src[2 i + swap] (two lanes) or src[i] */
static void ref_copy(uint8_t *ref, uint64_t st, uint64_t rr, unsigned n, const uint8_t *src, int two, int swap)
{
    uint64_t r0 = rr * n;
    unsigned i0 = r0 > st ? (unsigned)(r0 - st) : 0;
    unsigned i1 = r0 + n - st < n ? (unsigned)(r0 + n - st) : n;
    unsigned off = (unsigned)(st + i0 - r0);
    if (two)
        for (unsigned i = i0; i < i1; i++)
            ref[i] = src[2 * (off + i - i0) + swap];
    else
        memcpy(ref + i0, src + off, i1 - i0);
}

/* the reference line of record j (segment [s0, j)), NULL if not all there */
static const uint8_t *build_ref(const marvin_rawdec_t *d, const batch_t *b, unsigned s0, unsigned j, uint8_t *ref)
{
    const rrec_t *x = &b->r[j];
    unsigned n = x->n, L = d->c.line_pairs;
    uint64_t pos = x->ctr * n;
    if (n == 0 || L > pos || L < n)
        return NULL;
    uint64_t st = pos - L;
    uint64_t r0 = st / n, r1 = (st + n - 1) / n;
    for (uint64_t rr = r0; rr <= r1; rr++) {
        /* in this segment (counters increase: look back from j) */
        int found = 0;
        for (unsigned k = j; k-- > s0;) {
            const rrec_t *y = &b->r[k];
            if (!y->coded)
                continue;
            if (y->ctr < rr)
                break;
            if (y->ctr == rr) {
                if (!y->ok || y->n != n)
                    return NULL;
                ref_copy(ref, st, rr, n, b->out + y->out_off + MARVIN_ACAP_HEADER, y->two, y->swap);
                found = 1;
                break;
            }
        }
        if (!found && s0 == 0) {
            /* the previous batch (complete) */
            for (unsigned h = 0; h < d->nhist; h++) {
                const hist_t *y = &d->hist[h];
                if (y->ctr == rr && y->ok && y->n == n) {
                    ref_copy(ref, st, rr, n, y->y, 0, 0);
                    found = 1;
                    break;
                }
            }
        }
        if (!found)
            return NULL;
    }
    return ref;
}

static void decode_one(const marvin_rawdec_t *d, batch_t *b, unsigned s0, unsigned j, uint8_t *refbuf)
{
    rrec_t *x = &b->r[j];
    const uint8_t *in = b->in + x->in_off;
    unsigned plen = x->in_len - MARVIN_ACAP_HEADER;
    const uint8_t *ref = NULL;
    if (x->is2d && !(ref = build_ref(d, b, s0, j, refbuf))) {
        x->flags = MARVIN_RAWDEC_BAD;
        x->ok = 0;
        return;
    }
    uint8_t *o = b->out + x->out_off;
    unsigned got = 0;
    int rc = marvin_acap_decode_raw(in + MARVIN_ACAP_HEADER, plen, ref, ref ? x->n : 0, o + MARVIN_ACAP_HEADER, x->rl, &got);
    if (rc != MARVIN_CODEC_OK || got != x->rl) {
        x->flags = MARVIN_RAWDEC_BAD;
        x->ok = 0;
        return;
    }
    memcpy(o, in, MARVIN_ACAP_HEADER);
    o[0] &= (uint8_t)~MARVIN_ACAP_H_CODED;
    x->flags = (uint8_t)(MARVIN_RAWDEC_DECODED | (x->is2d ? MARVIN_RAWDEC_2D : 0));
    x->ok = 1;
}

static void decode_segment(const marvin_rawdec_t *d, batch_t *b, unsigned s)
{
    uint8_t ref[MARVIN_CODEC_MAX_N];
    unsigned s0 = b->seg[s], s1 = b->seg[s + 1];
    for (unsigned j = s0; j < s1; j++)
        if (b->r[j].coded)
            decode_one(d, b, s0, j, ref);
}

/* ------------------------------------------------------------------ pool */

static void *worker(void *arg)
{
    marvin_rawdec_t *d = arg;
    pthread_mutex_lock(&d->mu);
    for (;;) {
        while (!d->quit && (!d->job || d->next_seg >= d->job->nseg))
            pthread_cond_wait(&d->work, &d->mu);
        if (d->quit)
            break;
        batch_t *b = d->job;
        unsigned s = d->next_seg++;
        pthread_mutex_unlock(&d->mu);
        decode_segment(d, b, s);
        pthread_mutex_lock(&d->mu);
        if (--d->remaining == 0) {
            d->job = NULL;
            pthread_cond_broadcast(&d->done);
        }
    }
    pthread_mutex_unlock(&d->mu);
    return NULL;
}

/* cut points: before coded record p when no 2-D record from p on reaches back before it */
static void segment(marvin_rawdec_t *d, batch_t *b)
{
    unsigned L = d->c.line_pairs, last = 0;
    b->nseg = 0;
    b->seg[b->nseg++] = 0;
    for (unsigned p = 1; p < b->nr; p++) {
        const rrec_t *x = &b->r[p];
        if (!x->coded || p - last < d->c.min_segment || !x->n)
            continue;
        uint64_t reach = x->ctr + (L + x->n - 1) / x->n + 1;
        int ok = 1;
        for (unsigned j = p; j < b->nr && ok; j++) {
            const rrec_t *y = &b->r[j];
            if (!y->coded)
                continue;
            if (y->ctr > reach)
                break;
            if (y->is2d && y->n && y->ctr * y->n >= L && (y->ctr * y->n - L) / y->n < x->ctr)
                ok = 0;
        }
        if (ok) {
            b->seg[b->nseg++] = p;
            last = p;
        }
    }
    b->seg[b->nseg] = b->nr;
    d->st.segments += b->nseg;
}

static void run_batch(marvin_rawdec_t *d, batch_t *b, int wait)
{
    segment(d, b);
    d->st.batches++;
    if (!d->nth) {
        for (unsigned s = 0; s < b->nseg; s++)
            decode_segment(d, b, s);
        return;
    }
    pthread_mutex_lock(&d->mu);
    d->job = b;
    d->next_seg = 0;
    d->remaining = b->nseg;
    pthread_cond_broadcast(&d->work);
    if (wait)
        while (d->job)
            pthread_cond_wait(&d->done, &d->mu);
    pthread_mutex_unlock(&d->mu);
}

static void wait_batch(marvin_rawdec_t *d)
{
    if (!d->nth)
        return;
    pthread_mutex_lock(&d->mu);
    while (d->job)
        pthread_cond_wait(&d->done, &d->mu);
    pthread_mutex_unlock(&d->mu);
}

/* in order, on the caller's thread; the end of the batch becomes the history */
static void deliver(marvin_rawdec_t *d, batch_t *b)
{
    marvin_rawdec_stats_t *s = &d->st;
    for (unsigned j = 0; j < b->nr; j++) {
        const rrec_t *x = &b->r[j];
        if (x->coded && (x->flags & MARVIN_RAWDEC_DECODED)) {
            s->decoded++;
            if (x->flags & MARVIN_RAWDEC_2D)
                s->decoded_2d++;
            s->raw_bytes += x->rl;
            if (d->c.on_record)
                d->c.on_record(d->c.user, b->out + x->out_off, x->out_len, x->flags);
        } else {
            if (x->coded)
                s->bad++;
            if (d->c.on_record)
                d->c.on_record(d->c.user, b->in + x->in_off, x->in_len, x->coded ? MARVIN_RAWDEC_BAD : 0u);
        }
    }
    /* history: a ring of the last HIST coded records (lane 0 copied only for the batch's last HIST) */
    unsigned first = 0, cnt = 0;
    for (unsigned j = b->nr; j-- > 0;)
        if (b->r[j].coded && ++cnt == HIST) {
            first = j;
            break;
        }
    for (unsigned j = first; j < b->nr; j++) {
        const rrec_t *x = &b->r[j];
        if (!x->coded)
            continue;
        hist_t *h = &d->hist[d->hist_w++ % HIST];
        h->ctr = x->ctr;
        h->n = x->n;
        h->ok = x->ok;
        if (x->ok)
            for (unsigned i = 0; i < x->n; i++)
                h->y[i] = lane0_at(b, j, i);
    }
    d->nhist = d->hist_w < HIST ? d->hist_w : HIST;
    b->nr = 0;
    b->in_n = 0;
    b->out_n = 0;
}

/* ------------------------------------------------------------------ setup */

static int batch_alloc(batch_t *b, unsigned n)
{
    memset(b, 0, sizeof(*b));
    b->rcap = n;
    b->r = calloc(n, sizeof(*b->r));
    b->seg = calloc(n + 1, sizeof(*b->seg));
    b->in_cap = (size_t)n * 1024;
    b->out_cap = (size_t)n * 1024;
    b->in = malloc(b->in_cap);
    b->out = malloc(b->out_cap);
    return b->r && b->seg && b->in && b->out ? 0 : -1;
}

static void batch_free(batch_t *b)
{
    free(b->r);
    free(b->seg);
    free(b->in);
    free(b->out);
}

static int grow(uint8_t **p, size_t *cap, size_t need)
{
    if (need <= *cap)
        return 0;
    size_t c = *cap * 2;
    while (c < need)
        c *= 2;
    uint8_t *q = realloc(*p, c);
    if (!q)
        return -1;
    *p = q;
    *cap = c;
    return 0;
}

marvin_rawdec_t *marvin_rawdec_new(const marvin_rawdec_config_t *cfg)
{
    marvin_rawdec_t *d = calloc(1, sizeof(*d));
    if (!d)
        return NULL;
    if (cfg)
        d->c = *cfg;
    else
        marvin_rawdec_config_default(&d->c);
    if (!d->c.batch)
        d->c.batch = 1024;
    if (!d->c.line_pairs)
        d->c.line_pairs = 864;
    if (!d->c.min_segment)
        d->c.min_segment = 16;
    d->hist = calloc(HIST, sizeof(hist_t));
    if (!d->hist || batch_alloc(&d->b[0], d->c.batch) || batch_alloc(&d->b[1], d->c.batch)) {
        marvin_rawdec_free(d);
        return NULL;
    }
    d->fill = &d->b[0];
    unsigned nth = d->c.threads == 1 ? 0 : d->c.threads >= 2 ? (unsigned)d->c.threads : 0;
    if (d->c.threads == 0) {
        unsigned cpus = marvin_rawdec_cpus();
        nth = cpus > 1 ? cpus - 1 : 0;
        if (nth > 8)
            nth = 8;
    }
    if (nth > MAX_THREADS)
        nth = MAX_THREADS;
    pthread_mutex_init(&d->mu, NULL);
    pthread_cond_init(&d->work, NULL);
    pthread_cond_init(&d->done, NULL);
    for (unsigned i = 0; i < nth; i++) {
        if (pthread_create(&d->th[i], NULL, worker, d) != 0)
            break;
        d->nth++;
    }
    d->st.threads = d->nth;
    return d;
}

void marvin_rawdec_free(marvin_rawdec_t *d)
{
    if (!d)
        return;
    if (d->nth) {
        wait_batch(d);
        pthread_mutex_lock(&d->mu);
        d->quit = 1;
        pthread_cond_broadcast(&d->work);
        pthread_mutex_unlock(&d->mu);
        for (unsigned i = 0; i < d->nth; i++)
            pthread_join(d->th[i], NULL);
    }
    if (d->b[0].r || d->b[1].r || d->hist) {
        pthread_mutex_destroy(&d->mu);
        pthread_cond_destroy(&d->work);
        pthread_cond_destroy(&d->done);
    }
    batch_free(&d->b[0]);
    batch_free(&d->b[1]);
    free(d->hist);
    free(d);
}

/* the filling batch is full: the one in flight is delivered, this one goes to the workers */
static void cycle(marvin_rawdec_t *d)
{
    if (d->fly) {
        wait_batch(d);
        deliver(d, d->fly);
        d->fly = NULL;
    }
    batch_t *b = d->fill;
    if (!d->nth) {
        run_batch(d, b, 1);
        deliver(d, b);
        return;
    }
    run_batch(d, b, 0);
    d->fly = b;
    d->fill = b == &d->b[0] ? &d->b[1] : &d->b[0];
}

void marvin_rawdec_push(marvin_rawdec_t *d, const uint8_t *rec, unsigned len)
{
    batch_t *b = d->fill;
    marvin_rawdec_stats_t *s = &d->st;
    s->records++;
    if (grow(&b->in, &b->in_cap, b->in_n + len) != 0)
        return;
    rrec_t *x = &b->r[b->nr];
    memset(x, 0, sizeof(*x));
    x->in_off = b->in_n;
    x->in_len = len;
    memcpy(b->in + b->in_n, rec, len);
    b->in_n += len;
    if (len >= MARVIN_ACAP_HEADER && (rec[0] & MARVIN_ACAP_H_RAW)) {
        unsigned c16 = (unsigned)(rec[1] | rec[2] << 8);
        x->ctr = d->ctr_next + ((c16 - (unsigned)d->ctr_next) & 0xffff);
        d->ctr_next = x->ctr + 1;
        if ((rec[0] & MARVIN_ACAP_H_CODED) && (rec[0] & MARVIN_ACAP_H_PAYLOAD) && !rec[5]) {
            marvin_acap_code_cfg_t cc;
            unsigned n, rl;
            unsigned plen = len - MARVIN_ACAP_HEADER;
            if (marvin_acap_laneset_peek(rec + MARVIN_ACAP_HEADER, plen, &cc, &n, &rl) == MARVIN_CODEC_OK &&
                grow(&b->out, &b->out_cap, b->out_n + MARVIN_ACAP_HEADER + rl) == 0) {
                x->coded = 1;
                x->n = n;
                x->rl = rl;
                x->two = cc.pred1 != MARVIN_ACAP_LANE_NONE;
                x->swap = (uint8_t)cc.swap;
                x->is2d = cc.block_code != MARVIN_CODEC_BLOCK_RAWLINE && marvin_codec_pred_is_2d(cc.pred0) == 1;
                x->out_off = b->out_n;
                x->out_len = MARVIN_ACAP_HEADER + rl;
                b->out_n += x->out_len;
                s->coded++;
                s->coded_bytes += plen;
            }
        }
    }
    if (!x->coded)
        s->passed++;
    b->nr++;
    if (b->nr == b->rcap)
        cycle(d);
}

void marvin_rawdec_flush(marvin_rawdec_t *d)
{
    if (d->fly) {
        wait_batch(d);
        deliver(d, d->fly);
        d->fly = NULL;
    }
    batch_t *b = d->fill;
    if (b->nr) {
        run_batch(d, b, 1);
        deliver(d, b);
    }
}

unsigned marvin_rawdec_held(const marvin_rawdec_t *d)
{
    return d->fill->nr + (d->fly ? d->fly->nr : 0);
}

const marvin_rawdec_stats_t *marvin_rawdec_stats(const marvin_rawdec_t *d)
{
    return &d->st;
}
