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

#include "marvin_anacap.h"

#include "marvin_afit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RMAP 16384u            /* araw: records whose first-sample position is kept (~13 PAL frames) */
#define MARK_RING 64u
#define FILL_RING 64u
#define AB_KEEP 4096u          /* delivered samples kept (the resampler's taps, a cut that goes back) */

/* a frame waiting for its turn, in the order received */
typedef struct {
    int64_t pos;               /* the sample position it starts at */
    uint8_t *pix;
    uint8_t *rows;             /* MARVIN_ANACAP_ROW_GOOD / _BAD / _MISSING per row */
    unsigned nbad;             /* rows not good */
    int unlocked;              /* araw: the decoder said so */
    int lead_ok;               /* araw lead-in: locked, can be slot 0 */
    int transport;             /* acap: records were lost while it was made */
    uint64_t fid[2];           /* acap: its fields' ids (marvin_acap's on_move) */
    uint64_t tl;               /* transport losses counted when it came */
} pend_t;

#define BAD_RING 512u          /* araw: pair ranges of bad records (lost, not decodable, flagged) */

typedef struct {
    uint64_t s, e;
} span_t;

#define SPEED_WINDOW_MS 300000u
#define SPEED_STEP_MS 5000u
#define SPEED_POINTS (SPEED_WINDOW_MS / SPEED_STEP_MS + 1)

struct marvin_anacap {
    marvin_anacap_config_t c;
    marvin_fpkt_t *fp;
    marvin_ajoin_t *j;         /* records + audio packets -> marvin_acap */
    marvin_acap_t *a;
    marvin_anacap_stats_t st;

    /* output frames */
    unsigned w, h, stride;
    size_t fsize;
    uint8_t *out, *prev, *black;
    int have_prev;
    uint8_t *rows_in;          /* the frame's rows: GOOD / BAD / MISSING */
    uint8_t *rows_out;         /* what was done per row (slot.rows) */
    unsigned xflags;           /* added to the slot being delivered (V_UNLOCKED) */
    int cur_transport;         /* the slot being delivered: its frame saw transport losses */
    int dec_unlocked;          /* the decoder's own status says not locked */
    uint64_t tl_last;          /* transport losses counted up to the last frame shown */

    /* the output timeline (marvin_anacap.h "Time base"): positions in 1 / spf_den samples */
    int started;               /* slot 0's position is known */
    int aligned;
    uint64_t base;             /* B: the sample position of slot 0 */
    int64_t tx;                /* where the next frame is due */
    uint64_t next_slot;
    pend_t *q;                 /* frames received, oldest first */
    unsigned nq, qcap;
    uint64_t edge;             /* frames before slot 0 / behind the stop */
    span_t nov[MARK_RING];     /* acap: stretches without video (sample positions) */
    unsigned nnov;
    int64_t unl[MARK_RING];    /* acap: fields of the unlocked decoder (position + 1, 0 = none) */
    unsigned nunl;

    /* the audio of the slot being delivered (marvin_afit) */
    marvin_afit_t fit;
    uint64_t apos;             /* the next source sample to deliver */
    unsigned cur_n, cur_take;  /* output samples, the source samples they are made of */
    int64_t cur_cut;
    int16_t *fitbuf;

    /* audio, samples [ab_base, ab_base + ab_n): not yet delivered, and AB_KEEP before */
    int16_t *ab;
    size_t ab_n, ab_cap;
    uint64_t ab_base;
    uint64_t fill_seen, fill_pending;
    span_t fills[FILL_RING];
    unsigned nfills;
    uint64_t fill_lost;        /* fill spans that did not fit the ring (flag may be missing) */

    /* records */
    int in_synth;
    marvin_rawdec_t *rd;       /* araw: the decompressor in front of marvin_acap */
    uint64_t now_ms, batch_ms; /* poll clock; when the part batch got its first record */
    int batch_open;

    /* araw */
    int raw_started;
    uint64_t rec_first, rec_next;
    unsigned rec_bytes;        /* bytes per record as decoded (2 x raw_pairs, or raw_pairs) */
    unsigned bpp;              /* bytes per pair: 2, 1 decimated */
    uint8_t last_pair[2];
    uint8_t *fillbuf;
    uint8_t *hold;
    size_t hold_n, hold_cap;
    uint64_t hold_recs;
    uint64_t rq_rec[RMAP];     /* record index + 1 */
    uint64_t rq_q[RMAP];       /* sample position of its first sample */
    uint64_t last_q, last_q_rec;
    int have_q;
    int last_phase;
    int64_t dec_pos;           /* the position of the latest frame the decoder gave */
    int rg_lead;               /* waiting for two locked decoded frames one frame apart (the first in q) */
    uint64_t rg_max;           /* ... at most until the audio reaches this */
    uint64_t bad_lo[BAD_RING], bad_hi[BAD_RING]; /* pushed-pair ranges [lo, hi) of bad records */
    unsigned bad_n;            /* written (ring index = bad_n % BAD_RING) */

    /* coder control */
    unsigned coder_level;
    unsigned coder_lanes;      /* 2 S-Video, 1 composite (one lane: on at once), 0 never */
    int coder_reg, coder_ph;
    uint64_t clk_used;
    double coder_t;
    int coder_rewrite, coder_pend_ph;

    /* speed: (time, samples) every SPEED_STEP_MS over the last SPEED_WINDOW_MS, a ring */
    uint64_t sp_ms[SPEED_POINTS], sp_s[SPEED_POINTS];
    unsigned sp_head, sp_n;
};

static int64_t floordiv(int64_t a, int64_t b)
{
    int64_t q = a / b;
    if ((a % b) != 0 && ((a < 0) != (b < 0)))
        q--;
    return q;
}

static void fill_black(uint8_t *p, size_t n)
{
    for (size_t i = 0; i + 1 < n; i += 2) {
        p[i] = 0x80;
        p[i + 1] = 0x10;
    }
}

/* ------------------------------------------------------------------ config */

void marvin_anacap_config_default(marvin_anacap_config_t *cfg, marvin_anacap_mode_t mode, int ntsc)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode = mode;
    cfg->ntsc = ntsc ? 1 : 0;
    if (ntsc)
        marvin_acap_config_ntsc(&cfg->acap);
    else
        marvin_acap_config_pal(&cfg->acap);
    cfg->acap.raw_pairs = 432;
    marvin_anacap_policy_default(&cfg->policy);
    marvin_rawdec_config_default(&cfg->rawdec);
    cfg->rawdec.line_pairs = ntsc ? 858 : 864;
    cfg->rawdec_hold_ms = 40;
    cfg->width = 720;
    cfg->height = ntsc ? 480 : 576;
    cfg->fpkt.expect_design = mode == MARVIN_ANACAP_ARAW ? MARVIN_FPKT_DESIGN_ARAW : MARVIN_FPKT_DESIGN_ACAP;
}

void marvin_anacap_policy_default(marvin_anacap_policy_t *p)
{
    memset(p, 0, sizeof(*p));
    p->heavy_frac = 0.5;
    p->light = MARVIN_ANACAP_C_PATCH;
    p->heavy = MARVIN_ANACAP_C_REPEAT;
    p->missing = MARVIN_ANACAP_C_REPEAT;
    p->novideo = MARVIN_ANACAP_C_BLACK;
    p->unlocked = MARVIN_ANACAP_C_PASS;
}

/* samples in the first k slots */
static uint64_t slot_samples(const marvin_anacap_t *c, uint64_t k)
{
    return k * c->c.acap.spf_num / c->c.acap.spf_den;
}

/* slot 0 starts at sample position base */
static void timeline_start(marvin_anacap_t *c, uint64_t base, int aligned)
{
    c->started = 1;
    c->aligned = aligned;
    c->base = c->apos = base;
    c->tx = (int64_t)base * c->c.acap.spf_den;
}

/* ------------------------------------------------------------------ audio */

static int ab_reserve(marvin_anacap_t *c, size_t frames)
{
    if (c->ab_n + frames <= c->ab_cap)
        return 0;
    size_t cap = c->ab_cap ? c->ab_cap : 16384;
    while (cap < c->ab_n + frames)
        cap *= 2;
    int16_t *b = realloc(c->ab, cap * 4);
    if (!b)
        return -1;
    c->ab = b;
    c->ab_cap = cap;
    return 0;
}

static void on_audio(void *user, uint64_t first, const int16_t *pcm, unsigned n)
{
    marvin_anacap_t *c = user;
    const marvin_acap_stats_t *as = marvin_acap_stats(c->a);
    if (!c->started && c->c.mode == MARVIN_ANACAP_ACAP)
        timeline_start(c, first, as->aligned);   /* marvin_acap's audio starts with the first whole frame */
    if (as->audio_fill > c->fill_seen) {
        c->fill_pending += as->audio_fill - c->fill_seen;
        c->fill_seen = as->audio_fill;
    }
    if (c->fill_pending && n) {
        unsigned k = c->fill_pending < n ? (unsigned)c->fill_pending : n;
        if (c->nfills && c->fills[c->nfills - 1].e == first) {
            c->fills[c->nfills - 1].e += k;
        } else if (c->nfills < FILL_RING) {
            c->fills[c->nfills].s = first;
            c->fills[c->nfills].e = first + k;
            c->nfills++;
        } else {
            c->fill_lost++;
        }
        c->fill_pending -= k;
    }
    /* the buffer starts at the first undelivered sample; samples arrive in order */
    if (c->ab_base + c->ab_n != first) {
        /* cannot happen (marvin_acap's on_audio is continuous): restart the buffer there */
        c->ab_n = 0;
        c->ab_base = first;
    }
    if (ab_reserve(c, n) != 0)
        return;
    memcpy(c->ab + 2 * c->ab_n, pcm, (size_t)n * 4);
    c->ab_n += n;
}

static uint64_t aud_end(const marvin_anacap_t *c)
{
    return c->ab_base + c->ab_n;
}

/* Delivers slot k with its audio (slot_audio), then drops audio no longer needed from the buffer. */
static void deliver(marvin_anacap_t *c, uint64_t k, const uint8_t *video, unsigned flags, int64_t pos,
                    marvin_anacap_conceal_t conceal, const uint8_t *rows, unsigned rows_missing, unsigned rows_bad,
                    unsigned rows_patched)
{
    marvin_anacap_stats_t *s = &c->st;
    unsigned n = c->cur_n, take = c->cur_take;
    uint64_t s0 = (uint64_t)((int64_t)c->apos + c->cur_cut), s1 = s0 + take;
    size_t at = (size_t)(s0 - c->ab_base);
    const int16_t *pcm;
    if (take == n && !c->cur_cut && at + n <= c->ab_n) {
        pcm = c->ab + 2 * at;   /* as received */
    } else {
        marvin_afit_resample(c->ab, c->ab_n, at, take, c->fitbuf, n);
        if (c->cur_cut)
            marvin_afit_crossfade(c->ab, c->ab_n, (size_t)(c->apos - c->ab_base), c->fitbuf, n);
        pcm = c->fitbuf;
        flags |= MARVIN_ANACAP_A_FITTED;
        s->audio_fitted++;
    }
    for (unsigned i = 0; i < c->nfills; i++)
        if (c->fills[i].s < s1 && c->fills[i].e > s0)
            flags |= MARVIN_ANACAP_A_FILLED;
    unsigned j = 0;
    for (unsigned i = 0; i < c->nfills; i++)
        if (c->fills[i].e > s1)
            c->fills[j++] = c->fills[i];
    c->nfills = j;

    flags |= c->xflags;
    s->slots++;
    if (flags & MARVIN_ANACAP_V_NOVIDEO)
        s->slots_novideo++;
    if (flags & MARVIN_ANACAP_V_UNLOCKED)
        s->slots_unlocked++;
    if (flags & (MARVIN_ANACAP_V_BLACK | MARVIN_ANACAP_V_NONE))
        s->slots_black++;
    else if (flags & MARVIN_ANACAP_V_REPEATED)
        s->slots_repeated++;
    else if (flags & MARVIN_ANACAP_V_DAMAGED)
        s->slots_damaged++;
    else if (!(flags & MARVIN_ANACAP_V_UNLOCKED))
        s->slots_good++;
    if ((flags & MARVIN_ANACAP_V_DAMAGED) && !(flags & (MARVIN_ANACAP_V_REPEATED | MARVIN_ANACAP_V_BLACK))) {
        if (conceal == MARVIN_ANACAP_C_PASS)
            s->slots_passed++;
        else
            s->slots_patched++;
    }
    s->rows_missing += rows_missing;
    s->rows_bad += rows_bad;
    s->rows_patched += rows_patched;
    s->audio_samples += n;

    if (c->c.on_slot) {
        marvin_anacap_slot_t o;
        memset(&o, 0, sizeof(o));
        o.slot = k;
        o.first_sample = s0;
        o.video = (flags & MARVIN_ANACAP_V_NONE) ? NULL : video;
        o.width = c->w;
        o.height = c->h;
        o.stride = c->stride;
        o.pcm = pcm;
        o.nsamples = n;
        o.ntaken = take;
        o.flags = flags;
        o.frame_pos = pos;
        o.conceal = conceal;
        o.rows = rows;
        o.rows_missing = rows_missing;
        o.rows_bad = rows_bad;
        o.rows_patched = rows_patched;
        o.transport_loss = c->cur_transport;
        c->c.on_slot(c->c.user, &o);
    }
    c->apos = s1;
    if (c->apos > c->ab_base + AB_KEEP) {
        size_t d = (size_t)(c->apos - AB_KEEP - c->ab_base);
        if (d > c->ab_n)
            d = c->ab_n;
        memmove(c->ab, c->ab + 2 * d, (c->ab_n - d) * 4);
        c->ab_n -= d;
        c->ab_base += d;
    }
}

/* A fresh frame (in c->out) was delivered: it becomes the one repeats and concealment use. */
static void keep_out(marvin_anacap_t *c)
{
    uint8_t *t = c->prev;
    c->prev = c->out;
    c->out = t;
    c->have_prev = 1;
}

/* ------------------------------------------------------------------ concealment */

/* A slot without a frame: sync loss (novideo) or none (missing). */
static void present_none(marvin_anacap_t *c, uint64_t k, int novideo)
{
    marvin_anacap_conceal_t st = novideo ? c->c.policy.novideo : c->c.policy.missing;
    unsigned nv = novideo ? MARVIN_ANACAP_V_NOVIDEO : 0;
    if (!novideo)
        c->st.frames_missing++;
    if (st == MARVIN_ANACAP_C_REPEAT && c->have_prev)
        deliver(c, k, c->prev, MARVIN_ANACAP_V_REPEATED | nv, -1, st, NULL, 0, 0, 0);
    else
        deliver(c, k, c->black, MARVIN_ANACAP_V_BLACK | nv, -1, MARVIN_ANACAP_C_BLACK, NULL, 0, 0, 0);
}

/* A slot of an unlocked decoder whose policy hides it (BLACK, REPEAT; c->xflags has V_UNLOCKED). */
static void present_unlocked(marvin_anacap_t *c, uint64_t k)
{
    if (c->c.policy.unlocked == MARVIN_ANACAP_C_REPEAT && c->have_prev)
        deliver(c, k, c->prev, MARVIN_ANACAP_V_REPEATED, -1, MARVIN_ANACAP_C_REPEAT, NULL, 0, 0, 0);
    else
        deliver(c, k, c->black, MARVIN_ANACAP_V_BLACK, -1, MARVIN_ANACAP_C_BLACK, NULL, 0, 0, 0);
}

/* The unlocked policy hides the picture (PASS and PATCH show it through the other rules). */
static int unlocked_hides(const marvin_anacap_t *c)
{
    return c->c.policy.unlocked == MARVIN_ANACAP_C_BLACK || c->c.policy.unlocked == MARVIN_ANACAP_C_REPEAT;
}

static void copy_row(marvin_anacap_t *c, unsigned r, const uint8_t *from)
{
    if (from)
        memcpy(c->out + (size_t)r * c->stride, from + (size_t)r * c->stride, c->stride);
    else
        fill_black(c->out + (size_t)r * c->stride, c->stride);
}

/* A frame for slot k in c->out, its rows in c->rows_in (GOOD / BAD / MISSING): the policy
 * decides what is shown. */
static void present(marvin_anacap_t *c, uint64_t k, int64_t pos)
{
    const marvin_anacap_policy_t *pol = &c->c.policy;
    unsigned nbad = 0, nmiss = 0;
    for (unsigned r = 0; r < c->h; r++) {
        if (c->rows_in[r] == MARVIN_ANACAP_ROW_BAD)
            nbad++;
        else if (c->rows_in[r] == MARVIN_ANACAP_ROW_MISSING)
            nmiss++;
    }
    if (!nbad && !nmiss) {
        memset(c->rows_out, MARVIN_ANACAP_ROW_GOOD, c->h);
        deliver(c, k, c->out, 0, pos, MARVIN_ANACAP_C_PATCH, c->rows_out, 0, 0, 0);
        keep_out(c);
        return;
    }
    double frac = (double)(nbad + nmiss) / (double)c->h;
    int heavy = frac > pol->heavy_frac;
    if (heavy)
        c->st.frames_heavy++;
    marvin_anacap_conceal_t st = heavy ? pol->heavy : pol->light;
    if (pol->decide) {
        marvin_anacap_damage_t d;
        d.slot = k;
        d.height = c->h;
        d.rows = c->rows_in;
        d.rows_bad = nbad;
        d.rows_missing = nmiss;
        d.frac = frac;
        d.have_prev = c->have_prev;
        st = pol->decide(pol->decide_user, &d, st);
    }
    const uint8_t *prev = c->have_prev ? c->prev : NULL;
    memcpy(c->rows_out, c->rows_in, c->h);
    switch (st) {
    case MARVIN_ANACAP_C_REPEAT:
        if (prev) {
            deliver(c, k, prev, MARVIN_ANACAP_V_REPEATED | MARVIN_ANACAP_V_DAMAGED, -1, st, c->rows_out, nmiss, nbad, 0);
            return;
        }
        /* nothing to repeat */
        /* fall through */
    case MARVIN_ANACAP_C_BLACK:
        deliver(c, k, c->black, MARVIN_ANACAP_V_BLACK | MARVIN_ANACAP_V_DAMAGED, -1, MARVIN_ANACAP_C_BLACK, c->rows_out, nmiss,
                nbad, 0);
        return;
    case MARVIN_ANACAP_C_PASS:
        for (unsigned r = 0; r < c->h; r++)
            if (c->rows_in[r] == MARVIN_ANACAP_ROW_MISSING)
                fill_black(c->out + (size_t)r * c->stride, c->stride);
        deliver(c, k, c->out, MARVIN_ANACAP_V_DAMAGED, pos, st, c->rows_out, nmiss, nbad, 0);
        /* the next frame's "previous frame" has these rows patched */
        for (unsigned r = 0; r < c->h; r++)
            if (c->rows_in[r] != MARVIN_ANACAP_ROW_GOOD)
                copy_row(c, r, prev);
        keep_out(c);
        return;
    case MARVIN_ANACAP_C_PATCH:
    default: {
        unsigned np = 0;
        for (unsigned r = 0; r < c->h; r++)
            if (c->rows_in[r] != MARVIN_ANACAP_ROW_GOOD) {
                copy_row(c, r, prev);
                c->rows_out[r] = MARVIN_ANACAP_ROW_PATCHED;
                np++;
            }
        deliver(c, k, c->out, MARVIN_ANACAP_V_DAMAGED, pos, MARVIN_ANACAP_C_PATCH, c->rows_out, nmiss, nbad, np);
        keep_out(c);
        return;
    }
    }
}

/* ------------------------------------------------------------------ the output timeline */

/* transport losses so far (lost records, packets) */
static uint64_t transport_count(const marvin_anacap_t *c)
{
    const marvin_acap_stats_t *s = marvin_acap_stats(c->a);
    uint64_t n = marvin_fpkt_stats(c->fp)->stream[MARVIN_FPKT_ST_VIDEO].lost;
    if (c->c.mode == MARVIN_ANACAP_ARAW)
        return n + s->raw_lost + s->raw_vdrop;
    return n + s->records_missing + s->lines_vdrop + s->lines_badcode + s->record_gaps;
}

/* the entry the next frame goes to (the caller fills it, then q_push), NULL: no room */
static pend_t *q_free(marvin_anacap_t *c)
{
    return c->nq < c->qcap ? &c->q[c->nq] : NULL;
}

static void count_bad(const marvin_anacap_t *c, pend_t *e)
{
    e->nbad = 0;
    for (unsigned r = 0; r < c->h; r++)
        e->nbad += e->rows[r] != MARVIN_ANACAP_ROW_GOOD;
}

static void q_push(marvin_anacap_t *c, int64_t pos, int unlocked, int transport)
{
    pend_t *e = &c->q[c->nq++];
    e->pos = pos;
    e->unlocked = unlocked;
    e->transport = transport;
    e->tl = transport_count(c);
    count_bad(c, e);
}

static void q_drop(marvin_anacap_t *c, unsigned i)
{
    pend_t t = c->q[i];
    memmove(c->q + i, c->q + i + 1, (c->nq - i - 1) * sizeof(*c->q));
    c->q[--c->nq] = t;   /* its buffers */
}

/* acap: a frame of marvin_acap, as it ended */
static void on_every(void *user, const uint8_t *frame, const marvin_acap_frame_info_t *info)
{
    marvin_anacap_t *c = user;
    pend_t *e = q_free(c);
    if (!e) {
        c->st.frames_late++;
        return;
    }
    memcpy(e->pix, frame, c->fsize);
    for (unsigned r = 0; r < c->h; r++)
        e->rows[r] = info->row_status[r] == MARVIN_ACAP_ROW_FLAGGED  ? MARVIN_ANACAP_ROW_BAD
                     : info->row_status[r] == MARVIN_ACAP_ROW_MISSING ? MARVIN_ANACAP_ROW_MISSING
                                                                   : MARVIN_ANACAP_ROW_GOOD;
    e->fid[0] = info->fid[0];
    e->fid[1] = info->fid[1];
    q_push(c, info->pos, 0, info->transport_loss);
}

/* acap: the decoder had put a field in the wrong place. Its frame is still here, unless the decoder took
 * longer to find back than the latency. */
static void on_move(void *user, uint64_t fid, unsigned F, int lines, int64_t dpos)
{
    marvin_anacap_t *c = user;
    for (unsigned i = 0; i < c->nq; i++) {
        pend_t *e = &c->q[i];
        if (e->fid[F] != fid)
            continue;
        marvin_acap_move_rows(&c->c.acap, e->pix, e->rows, F, lines, MARVIN_ANACAP_ROW_MISSING);
        count_bad(c, e);
        if (F == c->c.acap.first_f)
            e->pos += dpos;
        return;
    }
    c->st.fields_unmoved++;
}

static void on_mark(void *user, int mark, int64_t pos)
{
    marvin_anacap_t *c = user;
    if (mark == MARVIN_ACAP_MARK_NOVIDEO) {
        span_t *l = c->nnov ? &c->nov[(c->nnov - 1) % MARK_RING] : NULL;
        if (l && (uint64_t)pos >= l->s && (uint64_t)pos < l->e + 256) {
            l->e = (uint64_t)pos + 1;
        } else {
            c->nov[c->nnov % MARK_RING].s = (uint64_t)pos;
            c->nov[c->nnov++ % MARK_RING].e = (uint64_t)pos + 1;
        }
    } else if (mark == MARVIN_ACAP_MARK_UNLOCKED) {
        c->unl[c->nunl++ % MARK_RING] = pos + 1;
    } else {
        for (unsigned i = 0; i < MARK_RING; i++)
            if (c->unl[i] == pos + 1)
                c->unl[i] = 0;
    }
}

static int novideo_in(const marvin_anacap_t *c, int64_t s, int64_t e)
{
    for (unsigned i = 0; i < MARK_RING && i < c->nnov; i++)
        if ((int64_t)c->nov[i].s < e && (int64_t)c->nov[i].e > s)
            return 1;
    return 0;
}

static int unlocked_in(const marvin_anacap_t *c, int64_t s, int64_t e)
{
    for (unsigned i = 0; i < MARK_RING; i++)
        if (c->unl[i] && c->unl[i] - 1 >= s && c->unl[i] - 1 < e)
            return 1;
    return 0;
}

static void dec_pull(marvin_anacap_t *c);

/* The next output frame, once it is due: the next frame received, or a stand-in when none starts
 * within half a frame of where it should. Returns 0 = not due yet. */
static int emit_next(marvin_anacap_t *c, int flush)
{
    const marvin_acap_config_t *a = &c->c.acap;
    const int64_t num = a->spf_num, den = a->spf_den;
    const int nodec = c->c.mode == MARVIN_ANACAP_ARAW && !c->c.decoder.push;
    if (!c->started)
        return 0;
    int have;
    for (;;) {
        if (c->nq && c->q[0].pos < (int64_t)c->base) {
            c->edge++;               /* it began before slot 0 */
            q_drop(c, 0);
        } else if (c->nq && 2 * (c->q[0].pos * den - c->tx) < -num) {
            c->st.frames_late++;     /* stand-ins went out for it already */
            q_drop(c, 0);
        } else if (c->nq >= 2 && 2 * (c->q[1].pos - c->q[0].pos) * den < num) {
            /* two starts within half a frame: a part of a frame (cut by a jump, a new time base), not
             * a frame. The one with more of its rows stays. */
            c->st.frames_extra++;
            q_drop(c, c->q[1].nbad <= c->q[0].nbad ? 0 : 1);
        } else {
            int64_t open;
            have = c->nq && 2 * (c->q[0].pos * den - c->tx) < num;
            int64_t end = (have ? c->q[0].pos * den : c->tx) + num;
            if (!flush && (int64_t)aud_end(c) * den < end + (int64_t)c->c.latency * den)
                return 0;
            if (have || nodec)
                break;
            if (c->c.mode == MARVIN_ANACAP_ACAP) {
                /* due, and still being built: ended as it is */
                if (!marvin_acap_open_frame(c->a, &open) || 2 * (open * den - c->tx) >= num)
                    break;
                marvin_acap_close_frame(c->a);
            } else {
                /* a frame the decoder's threads still work on is not a missing one (its output is in
                 * order: once a frame that starts here or later is out, nothing more comes for this
                 * one). Waits only where the input ran ahead of the threads by more than the latency:
                 * a replay, the backlog after a host stall, a decoder slower than real time. */
                if (!c->c.decoder.wait || 2 * ((c->dec_pos - 1) * den - c->tx) >= -num ||
                    c->c.decoder.wait(c->c.decoder.ctx) <= 0)
                    break;
                c->st.dec_waits++;
                dec_pull(c);
            }
        }
    }
    uint64_t k = c->next_slot;
    int64_t sx = have ? c->q[0].pos * den : c->tx, pos = floordiv(sx, den);
    if (flush && c->c.mode == MARVIN_ANACAP_ACAP && marvin_acap_cut_pos(c->a) >= 0 &&
        2 * (marvin_acap_cut_pos(c->a) * den - sx) < num)
        return 0;   /* the frame the stop cut */
    unsigned n = (unsigned)(slot_samples(c, k + 1) - slot_samples(c, k));
    if (aud_end(c) < c->apos + n + (flush ? 0 : n / 8 + MARVIN_AFIT_TAPS))
        return 0;
    pend_t e;
    memset(&e, 0, sizeof(e));
    if (have) {
        e = c->q[0];
        uint8_t *t = c->out;   /* its picture into c->out, the buffer back to the queue */
        c->out = c->q[0].pix;
        c->q[0].pix = t;
        memcpy(c->rows_in, e.rows, c->h);
        q_drop(c, 0);
    }
    int unl = c->dec_unlocked || e.unlocked || unlocked_in(c, pos, pos + num / den);
    /* the audio: from where the frame starts, as closely as marvin_afit follows */
    c->cur_n = n;
    c->cur_take = (unsigned)marvin_afit_next(&c->fit, k, pos, (int64_t)c->apos, n, have && !unl, &c->cur_cut);
    if ((int64_t)c->apos + c->cur_cut < (int64_t)c->ab_base)
        c->cur_cut = (int64_t)c->ab_base - (int64_t)c->apos;
    uint64_t from = (uint64_t)((int64_t)c->apos + c->cur_cut);
    if (from + c->cur_take > aud_end(c)) {   /* only at the stop */
        if (from >= aud_end(c)) {
            c->edge += have;
            return 0;
        }
        c->cur_take = (unsigned)(aud_end(c) - from);
    }
    if (have) {
        c->cur_transport = c->c.mode == MARVIN_ANACAP_ARAW ? e.tl != c->tl_last : e.transport;
        c->tl_last = e.tl;
    } else {
        c->cur_transport = transport_count(c) != c->tl_last;
    }
    c->xflags = unl ? MARVIN_ANACAP_V_UNLOCKED : 0;
    if (nodec)
        deliver(c, k, NULL, MARVIN_ANACAP_V_NONE, -1, MARVIN_ANACAP_C_BLACK, NULL, 0, 0, 0);
    else if (!have && novideo_in(c, pos, pos + num / den))
        present_none(c, k, 1);
    else if (unl && unlocked_hides(c))
        present_unlocked(c, k);
    else if (have)
        present(c, k, e.pos);
    else
        present_none(c, k, 0);
    c->xflags = 0;
    c->cur_transport = 0;
    c->tx = sx + num;
    c->next_slot++;
    return 1;
}

static void raw_lead_give_up(marvin_anacap_t *c);

static void emit_ready(marvin_anacap_t *c, int flush)
{
    if (c->rg_lead) {
        /* nothing before slot 0 is known; the audio waits in the buffer (bounded by rg_max) */
        if (!flush && aud_end(c) < c->rg_max)
            return;
        raw_lead_give_up(c);
    }
    while (emit_next(c, flush))
        ;
}

/* ------------------------------------------------------------------ araw */

/* sample position of a pushed pair position: the record's first sample (the first that arrived
 * after the record started) plus the pairs into it at the nominal rate, rounded (unbiased: the
 * first sample's own phase against the record start is not known; +-1 sample) */
static int64_t pair_to_sample(const marvin_anacap_t *c, uint64_t pair)
{
    const marvin_acap_config_t *a = &c->c.acap;
    unsigned rp = a->raw_pairs ? a->raw_pairs : 432;
    uint64_t rec = c->rec_first + pair / rp;
    uint64_t within = pair % rp;
    uint64_t q;
    if (c->rq_rec[rec % RMAP] == rec + 1) {
        q = c->rq_q[rec % RMAP];
    } else if (c->have_q) {
        /* not kept (too old, or not yet seen): from the last known record, nominal rate */
        int64_t dp = ((int64_t)rec - (int64_t)c->last_q_rec) * rp;
        return (int64_t)c->last_q + floordiv(2 * (dp + (int64_t)within) * a->pps_den + a->pps_num, 2 * (int64_t)a->pps_num);
    } else {
        q = 0;
    }
    return (int64_t)q + (int64_t)((2 * within * a->pps_den + a->pps_num) / (2 * (uint64_t)a->pps_num));
}

/* araw: a pushed-pair range [lo, hi) whose bytes are not what the source sent */
static void raw_mark_bad(marvin_anacap_t *c, uint64_t lo, uint64_t hi)
{
    unsigned i = c->bad_n % BAD_RING;
    if (c->bad_n && c->bad_hi[(c->bad_n - 1) % BAD_RING] == lo) {
        c->bad_hi[(c->bad_n - 1) % BAD_RING] = hi;   /* extends the last range */
        return;
    }
    c->bad_lo[i] = lo;
    c->bad_hi[i] = hi;
    c->bad_n++;
}

/* araw: the rows of a decoded frame starting at pair P that bad ranges touch, by the BT.656 line
 * numbers of the geometry: frame line t (0 = the first field's line 0) */
static void raw_rows(marvin_anacap_t *c, uint64_t P, uint8_t *rows)
{
    const marvin_acap_config_t *g = &c->c.acap;
    unsigned ppl = g->pairs_per_line, F0 = g->first_f;
    unsigned lpf = g->field_total[0] + g->field_total[1];
    uint64_t end = P + (uint64_t)lpf * ppl;
    memset(rows, MARVIN_ANACAP_ROW_GOOD, c->h);
    unsigned n = c->bad_n < BAD_RING ? c->bad_n : BAD_RING;
    for (unsigned k = 0; k < n; k++) {
        uint64_t lo = c->bad_lo[k], hi = c->bad_hi[k];
        if (hi <= P || lo >= end)
            continue;
        if (lo < P)
            lo = P;
        if (hi > end)
            hi = end;
        for (uint64_t t = (lo - P) / ppl; t <= (hi - 1 - P) / ppl; t++) {
            unsigned F = t < g->field_total[F0] ? F0 : F0 ^ 1u;
            unsigned li = (unsigned)(F == F0 ? t : t - g->field_total[F0]);
            int i = (int)li - (int)g->field_first[F];
            if (!c->c.full_y && (i < 0 || i >= (int)g->field_lines[F]))
                continue;
            int row = 2 * i + (F == g->top_f ? 0 : 1) + c->c.full_y;
            if (row >= 0 && row < (int)c->h)
                rows[row] = MARVIN_ANACAP_ROW_BAD;
        }
    }
}

/* a decoded frame into a pend entry (UYVY, the output geometry; its bad rows) */
static void raw_store(marvin_anacap_t *c, pend_t *e, const marvin_anacap_rawframe_t *f)
{
    unsigned rows = f->height < c->h ? f->height : c->h;
    size_t rowb = (size_t)(f->width < c->w ? f->width : c->w) * 2;
    for (unsigned r = 0; r < c->h; r++) {
        uint8_t *d = e->pix + (size_t)r * c->stride;
        if (r >= rows) {
            fill_black(d, c->stride);
            continue;
        }
        const uint8_t *src = f->uyvy + (size_t)r * f->stride;
        if (f->yuyv) {
            for (size_t i = 0; i + 1 < rowb; i += 2) {
                d[i] = src[i + 1];
                d[i + 1] = src[i];
            }
        } else {
            memcpy(d, src, rowb);
        }
        if (rowb < c->stride)
            fill_black(d + rowb, c->stride - rowb);
    }
    raw_rows(c, f->pair_pos, e->rows);
    if (f->stale)   /* rows the decoder did not renew (its field timing moved): the frame before's */
        for (unsigned r = 0; r < rows; r++)
            if (f->stale[r])
                e->rows[r] = MARVIN_ANACAP_ROW_BAD;
}

static void raw_push_frame(marvin_anacap_t *c, const marvin_anacap_rawframe_t *f, int64_t pos)
{
    pend_t *e = q_free(c);
    if (!e) {
        c->st.frames_late++;   /* no room: more frames ahead of the audio than the latency allows */
        return;
    }
    raw_store(c, e, f);
    q_push(c, pos, (f->flags & MARVIN_ANACAP_RF_NO_VLOCK) != 0, 0);
}

/* araw lead-in: slot 0 not known yet. Two locked frames one frame apart (+-2.5 samples): slot 0 = the
 * first of them (the one in the queue meanwhile). Returns 1 when that was found (the frame then goes
 * on as any other), 0 when the lead-in took the frame. */
static int raw_lead_frame(marvin_anacap_t *c, const marvin_anacap_rawframe_t *f, int64_t pos)
{
    const marvin_acap_config_t *a = &c->c.acap;
    int usable = !(f->flags & (MARVIN_ANACAP_RF_NO_VLOCK | MARVIN_ANACAP_RF_NO_HLOCK));
    if (usable && c->nq && c->q[0].lead_ok && pos > c->q[0].pos) {
        int64_t d2 = 2 * ((pos - c->q[0].pos) * (int64_t)a->spf_den - (int64_t)a->spf_num);
        if (d2 >= -5 * (int64_t)a->spf_den && d2 <= 5 * (int64_t)a->spf_den) {
            c->rg_lead = 0;
            timeline_start(c, (uint64_t)c->q[0].pos, 1);
            return 1;
        }
    }
    c->edge += c->nq;   /* not the start of a pair: before slot 0 */
    c->nq = 0;
    if (pos < 0) {
        c->edge++;
        return 0;
    }
    raw_push_frame(c, f, pos);
    c->q[0].lead_ok = usable;
    return 0;
}

/* araw lead-in without such a pair in time (or the stop): slot 0 = the last frame that came (no lock,
 * but a frame; the audio follows once the decoder locks), the stream start if none did */
static void raw_lead_give_up(marvin_anacap_t *c)
{
    c->rg_lead = 0;
    timeline_start(c, c->nq ? (uint64_t)c->q[0].pos : 0, 0);
}

static void raw_frame(marvin_anacap_t *c, const marvin_anacap_rawframe_t *f)
{
    marvin_anacap_stats_t *s = &c->st;
    s->dec_frames++;
    int64_t pos = pair_to_sample(c, f->pair_pos);
    if (pos > c->dec_pos)
        c->dec_pos = pos;
    if (f->flags & MARVIN_ANACAP_RF_REPEATED) {
        s->dec_repeated++;
        return;
    }
    if (f->flags & MARVIN_ANACAP_RF_NO_VLOCK)
        s->dec_nolock++;
    if (c->rg_lead && !raw_lead_frame(c, f, pos))
        return;
    raw_push_frame(c, f, pos);
}

static void dec_pull(marvin_anacap_t *c)
{
    marvin_anacap_rawframe_t f;
    if (!c->c.decoder.pull)
        return;
    for (;;) {
        memset(&f, 0, sizeof(f));
        if (c->c.decoder.pull(c->c.decoder.ctx, &f) != 1)
            break;
        raw_frame(c, &f);
    }
}

static void raw_push(marvin_anacap_t *c, const uint8_t *d, size_t n)
{
    if (!n)
        return;
    if (c->c.on_raw)
        c->c.on_raw(c->c.user, d, n);
    if (c->c.decoder.push) {
        if (c->c.decoder.push(c->c.decoder.ctx, d, n) != 0)
            c->st.dec_errors++;
        dec_pull(c);
    }
    if (n >= 2) {
        c->last_pair[0] = d[n - 2];
        c->last_pair[1] = d[n - 1];
    } else {
        c->last_pair[0] = c->last_pair[1] = d[0];
    }
}

static void swap_pairs(uint8_t *p, size_t n)
{
    for (size_t i = 0; i + 1 < n; i += 2) {
        uint8_t t = p[i];
        p[i] = p[i + 1];
        p[i + 1] = t;
    }
}

/* Held records go out: Y first if the phase is known now (marvin_acap delivered them as on VPO). */
static void hold_release(marvin_anacap_t *c, int known)
{
    if (!c->hold_n)
        return;
    if (marvin_acap_raw_phase(c->a) < 0)
        known = 0;
    if (known && marvin_acap_raw_phase(c->a) == 1 && c->c.acap.raw_y_first && c->bpp == 2)
        swap_pairs(c->hold, c->hold_n);
    if (!known)
        c->st.raw_unknown += c->hold_recs;
    raw_push(c, c->hold, c->hold_n);
    c->hold_n = 0;
    c->hold_recs = 0;
}

/* One record's bytes (or a fill record's) in stream order. unknown: as on VPO, the Y / C phase
 * not known yet: held (up to hold_cap bytes) until a record with a known phase comes. */
static void raw_out(marvin_anacap_t *c, const uint8_t *d, size_t n, int unknown)
{
    if (unknown) {
        if (c->hold_n + n <= c->hold_cap) {
            memcpy(c->hold + c->hold_n, d, n);
            c->hold_n += n;
            c->hold_recs++;
            c->st.raw_held++;
            if (n >= 2) {
                c->last_pair[0] = d[n - 2];
                c->last_pair[1] = d[n - 1];
            }
            return;
        }
        hold_release(c, 0);   /* full: as they came */
        c->st.raw_unknown++;
        raw_push(c, d, n);
        return;
    }
    hold_release(c, 1);
    raw_push(c, d, n);
}

static void rq_put(marvin_anacap_t *c, uint64_t rec, uint64_t q)
{
    c->rq_rec[rec % RMAP] = rec + 1;
    c->rq_q[rec % RMAP] = q;
}

static void on_raw(void *user, uint64_t rec, unsigned flags, const uint8_t *data, unsigned len)
{
    marvin_anacap_t *c = user;
    marvin_anacap_stats_t *s = &c->st;
    uint64_t q = marvin_acap_record_pos(c->a);
    if (!c->raw_started) {
        c->raw_started = 1;
        c->rec_first = c->rec_next = rec;
        c->rec_bytes = len;
        c->bpp = (flags & MARVIN_ACAP_RAW_DECIMATED) ? 1 : 2;
        c->last_pair[0] = 0x10;
        c->last_pair[1] = 0x80;
        free(c->fillbuf);
        c->fillbuf = malloc(len ? len : 1);
        if (!c->fillbuf)
            return;
    }
    if (rec < c->rec_next || len != c->rec_bytes)
        return;   /* marvin_acap never goes back; the record size is fixed per stream (register 2b) */
    uint64_t rp = c->rec_bytes / c->bpp;   /* pairs per record */
    if (rec > c->rec_next) {
        uint64_t gap = rec - c->rec_next;
        for (uint64_t j = 0; j < gap; j++) {
            uint64_t r = c->rec_next + j;
            /* its first sample: between the last known record's and this one's */
            uint64_t qj = c->have_q ? c->last_q + (q - c->last_q) * (r - c->last_q_rec) / (rec - c->last_q_rec) : q;
            rq_put(c, r, qj);
            for (unsigned i = 0; i + 1 < len; i += 2) {
                c->fillbuf[i] = c->last_pair[0];
                c->fillbuf[i + 1] = c->last_pair[1];
            }
            if (len & 1)
                c->fillbuf[len - 1] = c->last_pair[0];
            raw_out(c, c->fillbuf, len, c->hold_n > 0);   /* in the hold: as the bytes around it */
            raw_mark_bad(c, (r - c->rec_first) * rp, (r - c->rec_first + 1) * rp);
            s->raw_fill_bytes += len;
        }
    }
    c->rec_next = rec + 1;
    /* a record that is not what the source sent: not decodable, or flagged by the FPGA (SLIP: the
     * bytes up to ~3 lines before it may be one position off) */
    unsigned lf = (flags >> 8) & 0xff;
    if ((flags & MARVIN_ACAP_RAW_BADCODE) || (lf & (MARVIN_ACAP_LINE_SHORT | MARVIN_ACAP_LINE_LONG | MARVIN_ACAP_LINE_STRAY |
                                                    MARVIN_ACAP_LINE_TIMEOUT | MARVIN_ACAP_LINE_LOST))) {
        raw_mark_bad(c, (rec - c->rec_first) * rp, (rec - c->rec_first + 1) * rp);
    } else if (lf & MARVIN_ACAP_LINE_SLIP) {
        uint64_t back = 3ull * c->c.acap.pairs_per_line, lo = (rec - c->rec_first) * rp;
        raw_mark_bad(c, lo > back ? lo - back : 0, lo + rp);
    }
    rq_put(c, rec, q);
    c->last_q = q;
    c->last_q_rec = rec;
    c->have_q = 1;
    raw_out(c, data, len, (flags & MARVIN_ACAP_RAW_PHASE_UNKNOWN) != 0);
}

/* ------------------------------------------------------------------ setup */

static void rawdec_out(void *user, const uint8_t *rec, unsigned len, unsigned flags);
static void record_in(void *user, const uint8_t *p, unsigned len, uint64_t index);
static void audio_in(void *user, uint64_t first, const int16_t *pcm, unsigned n);

marvin_anacap_t *marvin_anacap_new(const marvin_anacap_config_t *cfg)
{
    if (!cfg)
        return NULL;
    marvin_anacap_t *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->c = *cfg;
    c->dec_pos = INT64_MIN / 4096;
    marvin_acap_config_t ac = cfg->acap;
    if (!ac.spf_num || !ac.spf_den || !ac.pps_num || !ac.pps_den) {
        free(c);
        return NULL;
    }
    ac.long_ok = 0;                       /* a LONG line is a bad row like any flagged one */
    ac.on_audio = on_audio;
    if (cfg->mode == MARVIN_ANACAP_ACAP) {
        ac.on_every = on_every;
        ac.on_mark = on_mark;
        ac.on_move = on_move;
    }
    ac.on_raw = cfg->mode == MARVIN_ANACAP_ARAW ? on_raw : NULL;
    ac.user = c;
    unsigned spf = ac.spf_num / ac.spf_den + 1;
    if (!c->c.latency)
        c->c.latency = 3 * spf;
    ac.latency = c->c.latency;
    c->c.acap = ac;
    c->a = marvin_acap_new(&ac);
    if (!c->a)
        goto fail;
    if (cfg->mode == MARVIN_ANACAP_ACAP) {
        c->w = ac.line_len / 2;
        c->h = marvin_acap_height(c->a);
    } else {
        c->w = cfg->width ? cfg->width : 720;
        c->h = cfg->height ? cfg->height : (cfg->ntsc ? 480 : 576);
    }
    c->stride = c->w * 2;
    c->fsize = (size_t)c->stride * c->h;
    c->out = malloc(c->fsize);
    c->prev = malloc(c->fsize);
    c->black = malloc(c->fsize);
    c->rows_in = calloc(c->h ? c->h : 1, 1);
    c->rows_out = calloc(c->h ? c->h : 1, 1);
    if (!c->out || !c->prev || !c->black || !c->rows_in || !c->rows_out)
        goto fail;
    fill_black(c->black, c->fsize);
    fill_black(c->prev, c->fsize);
    c->qcap = c->c.latency / spf + 5;
    c->q = calloc(c->qcap, sizeof(*c->q));
    c->fitbuf = malloc((size_t)spf * 4);
    if (!c->q || !c->fitbuf)
        goto fail;
    for (unsigned i = 0; i < c->qcap; i++)
        if (!(c->q[i].pix = malloc(c->fsize)) || !(c->q[i].rows = calloc(c->h ? c->h : 1, 1)))
            goto fail;
    marvin_afit_init(&c->fit, (double)ac.spf_num / ac.spf_den);
    marvin_afit_table();
    if (cfg->mode == MARVIN_ANACAP_ARAW) {
        c->hold_cap = cfg->raw_hold_max ? cfg->raw_hold_max : (1u << 20);
        c->hold = malloc(c->hold_cap);
        /* slot 0 waits for the decoder's first frames (raw_lead_frame) */
        c->rg_lead = ac.align && cfg->decoder.push != NULL;
        c->rg_max = cfg->raw_align_max ? cfg->raw_align_max : 48000u;
        if (!c->hold)
            goto fail;
        if (!c->rg_lead)
            timeline_start(c, 0, 0);
        marvin_rawdec_config_t rc = cfg->rawdec;
        rc.line_pairs = ac.pairs_per_line;
        rc.on_record = rawdec_out;
        rc.user = c;
        if (!(c->rd = marvin_rawdec_new(&rc)))
            goto fail;
    }
    marvin_ajoin_config_t jc = cfg->join;
    jc.on_record = record_in;
    jc.on_audio = audio_in;
    jc.user = c;
    if (!(c->j = marvin_ajoin_new(&jc)))
        goto fail;
    marvin_fpkt_config_t fc = cfg->fpkt;
    fc.on_record = marvin_anacap_on_record;
    fc.user = c;
    if (!(c->fp = marvin_fpkt_new(&fc)))
        goto fail;
    c->coder_reg = -1;
    c->coder_ph = -1;
    c->coder_level = 3;
    c->coder_lanes = 2;
    c->last_phase = -1;
    return c;
fail:
    marvin_anacap_free(c);
    return NULL;
}

void marvin_anacap_free(marvin_anacap_t *c)
{
    if (!c)
        return;
    marvin_rawdec_free(c->rd);
    marvin_ajoin_free(c->j);
    marvin_acap_free(c->a);
    marvin_fpkt_free(c->fp);
    free(c->rows_in);
    free(c->rows_out);
    free(c->out);
    free(c->prev);
    free(c->black);
    free(c->ab);
    free(c->fillbuf);
    free(c->hold);
    if (c->q)
        for (unsigned i = 0; i < c->qcap; i++) {
            free(c->q[i].pix);
            free(c->q[i].rows);
        }
    free(c->q);
    free(c->fitbuf);
    free(c);
}

/* ------------------------------------------------------------------ entry points */

/* a record (araw: after the decompressor), joined with its audio, into the counters and marvin_acap */
static void record_in(void *user, const uint8_t *p, unsigned len, uint64_t index)
{
    marvin_anacap_t *c = user;
    marvin_anacap_stats_t *s = &c->st;
    if (len >= MARVIN_ACAP_HEADER) {
        unsigned b0 = p[0], fl = p[6];
        if (!(b0 & MARVIN_ACAP_H_RAW)) {
            if (b0 & MARVIN_ACAP_H_SYNTH) {
                s->synth_lines++;
                if (!c->in_synth)
                    s->sync_losses++;
                c->in_synth = 1;
            } else {
                c->in_synth = 0;
            }
            if (b0 & MARVIN_ACAP_H_PAYLOAD) {
                s->lines++;
                if (fl & MARVIN_ACAP_LINE_LONG)
                    s->lines_long++;
                if (fl & MARVIN_ACAP_LINE_SHORT)
                    s->lines_short++;
                if (fl & 0x7c)
                    s->lines_other_flags++;
            }
        } else if (b0 & MARVIN_ACAP_H_PAYLOAD) {
            if (fl & MARVIN_ACAP_LINE_LONG)
                s->raw_long++;
            if (fl & MARVIN_ACAP_LINE_SHORT)
                s->raw_short++;
            if (fl & MARVIN_ACAP_LINE_STRAY)
                s->raw_stray++;
            if (fl & MARVIN_ACAP_LINE_SLIP)
                s->yc_slips++;
        }
        if (fl & MARVIN_ACAP_LINE_CLK) {
            /* HDL rev 4: the LLC side restarted (a new time base); marvin_acap parses the CLK record
             * itself (it closes the frame being built) */
            s->clk_restarts++;
        }
    }
    marvin_acap_on_record(c->a, p, len, index);
    if (c->c.mode == MARVIN_ANACAP_ARAW) {
        int ph = marvin_acap_raw_phase(c->a);
        if (ph >= 0 && c->last_phase >= 0 && ph != c->last_phase)
            s->yc_phase_changes++;
        if (ph >= 0)
            c->last_phase = ph;
    }
    emit_ready(c, 0);
}

/* the samples of the record before */
static void audio_in(void *user, uint64_t first, const int16_t *pcm, unsigned n)
{
    marvin_anacap_t *c = user;
    marvin_acap_on_audio(c->a, first, pcm, n);
    emit_ready(c, 0);
}

static void rawdec_out(void *user, const uint8_t *rec, unsigned len, unsigned flags)
{
    marvin_anacap_t *c = user;
    if (flags & MARVIN_RAWDEC_DECODED)
        c->st.raw_decoded_mt++;
    marvin_ajoin_record(c->j, rec, len);
}

void marvin_anacap_on_record(void *user, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len)
{
    marvin_anacap_t *c = user;
    if (c->c.on_record)
        c->c.on_record(c->c.user, stream, rtype, p, len);
    if (c->rd && stream == MARVIN_FPKT_ST_VIDEO && rtype == MARVIN_ACAP_REC_LINE && p) {
        /* araw: through the decompressor, in order */
        if (!marvin_rawdec_held(c->rd))
            c->batch_ms = c->now_ms;
        marvin_rawdec_push(c->rd, p, len);
        return;
    }
    marvin_ajoin_on_record(c->j, stream, rtype, p, len);
}

void marvin_anacap_on_audio(marvin_anacap_t *c, const uint8_t *data, size_t len)
{
    marvin_ajoin_audio(c->j, data, len);
}

static void speed_update(marvin_anacap_t *c, uint64_t now_ms)
{
    uint64_t samples = aud_end(c);
    if (!samples)
        return;
    /* against the oldest point still inside the window */
    for (unsigned i = 0; i < c->sp_n; i++) {
        unsigned k = (c->sp_head + SPEED_POINTS - c->sp_n + i) % SPEED_POINTS;
        if (now_ms - c->sp_ms[k] > SPEED_WINDOW_MS)
            continue;
        if (now_ms > c->sp_ms[k] + 1000)
            c->st.speed = (double)(samples - c->sp_s[k]) / 48.0 / (double)(now_ms - c->sp_ms[k]);
        break;
    }
    if (!c->sp_n || now_ms >= c->sp_ms[(c->sp_head + SPEED_POINTS - 1) % SPEED_POINTS] + SPEED_STEP_MS) {
        c->sp_ms[c->sp_head] = now_ms;
        c->sp_s[c->sp_head] = samples;
        c->sp_head = (c->sp_head + 1) % SPEED_POINTS;
        if (c->sp_n < SPEED_POINTS)
            c->sp_n++;
    }
}

void marvin_anacap_feed(marvin_anacap_t *c, unsigned ep, const uint8_t *data, size_t len, uint64_t now_ms)
{
    c->now_ms = now_ms;
    marvin_ajoin_feed(c->j, c->fp, ep, data, len, now_ms);
    speed_update(c, now_ms);
}

void marvin_anacap_poll(marvin_anacap_t *c, uint64_t now_ms)
{
    c->now_ms = now_ms;
    marvin_fpkt_poll(c->fp, now_ms);
    /* a part batch waits for more records; decoded once it is old (a slow or stopped stream) */
    if (c->rd && marvin_rawdec_held(c->rd) && now_ms >= c->batch_ms + c->c.rawdec_hold_ms)
        marvin_rawdec_flush(c->rd);
    marvin_acap_poll(c->a);
    emit_ready(c, 0);
    speed_update(c, now_ms);
}

void marvin_anacap_finish(marvin_anacap_t *c)
{
    marvin_fpkt_flush(c->fp);
    if (c->rd)
        marvin_rawdec_flush(c->rd);
    marvin_ajoin_flush(c->j);
    if (c->c.mode == MARVIN_ANACAP_ARAW) {
        hold_release(c, marvin_acap_raw_phase(c->a) >= 0);
        marvin_acap_flush(c->a);
        if (c->c.decoder.drain)
            c->c.decoder.drain(c->c.decoder.ctx);
        dec_pull(c);
    } else {
        marvin_acap_flush(c->a);
    }
    emit_ready(c, 1);
    c->edge += c->nq;   /* their audio is not complete */
    c->nq = 0;
    c->st.audio_tail = c->started && aud_end(c) > c->apos ? aud_end(c) - c->apos : 0;
}

const marvin_anacap_stats_t *marvin_anacap_stats(marvin_anacap_t *c)
{
    marvin_anacap_stats_t *s = &c->st;
    const marvin_acap_stats_t *a = marvin_acap_stats(c->a);
    const marvin_fpkt_stats_t *f = marvin_fpkt_stats(c->fp);
    s->lines_missing = a->records_missing;
    s->lines_vdrop = a->lines_vdrop + a->raw_vdrop;
    s->lines_coded = a->lines_coded;
    s->lines_coded_bytes = a->lines_coded_bytes;
    s->lines_badcode = a->lines_badcode;
    s->resyncs = a->resyncs;
    s->field_parity = a->field_parity;
    s->fields_vcut = a->fields_vcut;
    s->fields_moved = a->fields_moved - s->fields_unmoved;
    s->fields_timed = a->fields_timed;
    s->fields_dead = a->fields_dead;
    s->unlocks = a->unlocks;
    s->vperiods_bad = a->vperiods_bad;
    s->raw_records = a->raw_records;
    s->raw_lost = a->raw_lost;
    s->raw_coded = a->raw_coded + s->raw_decoded_mt;
    s->raw_badcode = a->raw_badcode;
    s->raw_noref = a->raw_noref;
    s->audio_start_fill = a->audio_start_fill;
    s->audio_lead = c->base;
    s->slot0_sample = c->base;
    s->aligned = c->aligned;
    s->frames_edge = c->edge + (c->c.mode == MARVIN_ANACAP_ACAP ? a->frames_lead + a->frames_cut : 0);
    s->audio_cuts = c->fit.cuts;
    s->av_offset = c->fit.off;
    s->av_offset_max = c->fit.off_max;
    s->audio_fill = a->audio_fill;
    s->audio_gaps = a->audio_gaps;
    s->audio_jumps = a->audio_jumps;
    const marvin_ajoin_stats_t *js = marvin_ajoin_stats(c->j);
    s->audio_packets = js->packets;
    s->audio_not_ready = js->not_ready;
    s->audio_invalid = js->invalid;
    s->audio_late = js->late_samples;
    s->audio_lost_max = js->lost_max;
    s->join_held_max = js->held_max;
    s->packets = f->stream[MARVIN_FPKT_ST_VIDEO].packets;
    /* the reads cut at the stop are edges, not losses (marvin_fpkt cut_at_stop) */
    s->packets_cut = f->stream[MARVIN_FPKT_ST_VIDEO].cut_at_stop;
    s->packets_lost = f->stream[MARVIN_FPKT_ST_VIDEO].lost - s->packets_cut;
    s->crc_errors = f->crc_errors[0] + f->crc_errors[1];
    s->fpga_dropped_records = f->stream[MARVIN_FPKT_ST_VIDEO].dropped;
    memcpy(s->fillq, f->stream[MARVIN_FPKT_ST_VIDEO].fillq, sizeof(s->fillq));
    s->usb_bytes = 0;
    for (unsigned i = 0; i < MARVIN_FPKT_EPS; i++)
        s->usb_bytes += f->bytes[i];
    return s;
}

const marvin_acap_stats_t *marvin_anacap_acap_stats(const marvin_anacap_t *c)
{
    return marvin_acap_stats(c->a);
}

const marvin_fpkt_stats_t *marvin_anacap_fpkt_stats(const marvin_anacap_t *c)
{
    return marvin_fpkt_stats(c->fp);
}

const marvin_ajoin_stats_t *marvin_anacap_join_stats(const marvin_anacap_t *c)
{
    return marvin_ajoin_stats(c->j);
}

void marvin_anacap_set_decoder_lock(marvin_anacap_t *c, int locked)
{
    if (c)
        c->dec_unlocked = !locked;
}

void marvin_anacap_set_policy(marvin_anacap_t *c, const marvin_anacap_policy_t *p)
{
    if (c && p)
        c->c.policy = *p;
}

int marvin_anacap_raw_phase(const marvin_anacap_t *c)
{
    return marvin_acap_raw_phase(c->a);
}

/* ------------------------------------------------------------------ coder control */

void marvin_anacap_coder_level(marvin_anacap_t *c, unsigned level)
{
    c->coder_level = level & 3;
}

void marvin_anacap_coder_lanes(marvin_anacap_t *c, unsigned lanes)
{
    c->coder_lanes = lanes > 2 ? 2 : lanes;
}

int marvin_anacap_coder_poll(marvin_anacap_t *c, double t, uint8_t *reg)
{
    if (c->c.mode != MARVIN_ANACAP_ARAW || !c->coder_level || !c->coder_lanes)
        return 0;
    int ph = marvin_acap_raw_phase(c->a);
    uint64_t clk = c->st.clk_restarts;
    int want = c->coder_reg, wph = c->coder_ph, rewrite = 0;
    if (ph >= 0 && (c->coder_reg < 0 || c->coder_ph < 0)) {
        want = (int)marvin_acap_coder_reg(c->coder_level, c->c.ntsc, ph);
        wph = ph;
    } else if (ph >= 0 && ph != c->coder_ph) {
        /* the phase cannot change within a time base: follow it only after a CLK record */
        if (clk > c->clk_used) {
            want = (int)marvin_acap_coder_reg(c->coder_level, c->c.ntsc, ph);
            wph = ph;
            rewrite = 1;
        }
    } else if (c->coder_reg < 0 && (t >= 0.5 || c->coder_lanes == 1)) {
        /* one lane (composite): no phase to wait for; S-Video: 0.5 s without one */
        want = (int)marvin_acap_coder_reg(c->coder_level, c->c.ntsc, -1);
        wph = -1;
    }
    if (want < 0 || (want == c->coder_reg && !rewrite))
        return 0;
    c->coder_pend_ph = wph;
    c->coder_rewrite = rewrite;
    *reg = (uint8_t)want;
    return 1;
}

void marvin_anacap_coder_written(marvin_anacap_t *c, uint8_t reg, double t)
{
    c->coder_reg = reg;
    c->coder_ph = c->coder_pend_ph;
    c->coder_t = t;
    if (c->coder_rewrite)
        c->clk_used = c->st.clk_restarts;
    c->coder_rewrite = 0;
}

/* ------------------------------------------------------------------ summary */

void marvin_anacap_summary(marvin_anacap_t *c, char *buf, size_t cap)
{
    const marvin_anacap_stats_t *s = marvin_anacap_stats(c);
    snprintf(buf, cap,
             "%s %s: slots %llu (good %llu, damaged %llu, repeated %llu, black %llu, no video %llu, "
             "decoder unlocked %llu); V sync: unlocked %llu time(s), fields started at V %llu, moved %llu (too late %llu), by own timing %llu, dead %llu; LONG %llu, SHORT %llu, missing lines %llu, sync losses %llu, CLK %llu, Y/C slips %llu; "
             "audio %llu (fill %llu in %llu gaps, jumps %llu); packets lost %llu; "
             "edges (not losses): lead-in %llu samples, tail %llu, part frames %llu, packets cut at the stop %llu; "
             "%s%llu; audio fitted for %llu frame(s) (%llu cut(s)), off by %.2f ms at most, now %.2f; %llu part frame(s) dropped",
             c->c.mode == MARVIN_ANACAP_ARAW ? "araw" : "acap", c->c.ntsc ? "NTSC" : "PAL",
             (unsigned long long)s->slots, (unsigned long long)s->slots_good,
             (unsigned long long)s->slots_damaged, (unsigned long long)s->slots_repeated,
             (unsigned long long)s->slots_black, (unsigned long long)s->slots_novideo,
             (unsigned long long)s->slots_unlocked, (unsigned long long)s->unlocks,
             (unsigned long long)s->fields_vcut, (unsigned long long)s->fields_moved,
             (unsigned long long)s->fields_unmoved, (unsigned long long)s->fields_timed,
             (unsigned long long)s->fields_dead,
             (unsigned long long)(s->lines_long + s->raw_long), (unsigned long long)(s->lines_short + s->raw_short),
             (unsigned long long)s->lines_missing, (unsigned long long)s->sync_losses,
             (unsigned long long)s->clk_restarts, (unsigned long long)s->yc_slips,
             (unsigned long long)s->audio_samples, (unsigned long long)s->audio_fill,
             (unsigned long long)s->audio_gaps, (unsigned long long)s->audio_jumps,
             (unsigned long long)s->packets_lost, (unsigned long long)s->audio_lead,
             (unsigned long long)s->audio_tail, (unsigned long long)s->frames_edge, (unsigned long long)s->packets_cut,
             c->c.mode == MARVIN_ANACAP_ARAW
                 ? (s->aligned ? "aligned to the decoder's first frame, slot 0 at sample "
                    : c->rg_lead ? "waiting for the decoder's frames, slot 0 at sample "
                    : "NOT aligned (no locked decoder frames in the lead-in), slot 0 at sample ")
             : s->aligned ? "aligned, slot 0 at sample " : "NOT aligned (no frame start in the lead-in), slot 0 at sample ",
             (unsigned long long)s->slot0_sample, (unsigned long long)s->audio_fitted,
             (unsigned long long)s->audio_cuts, s->av_offset_max / 48.0, s->av_offset / 48.0,
             (unsigned long long)s->frames_extra);
    size_t n = strlen(buf);
    if (n < cap)
        snprintf(buf + n, cap - n, "; audio packets %llu, longest gap %llu samples, late %llu, most records waiting "
                 "for audio %u", (unsigned long long)s->audio_packets, (unsigned long long)s->audio_lost_max,
                 (unsigned long long)s->audio_late, s->join_held_max);
    n = strlen(buf);
    if (s->lines_coded && n < cap)
        snprintf(buf + n, cap - n, "; coded lines %llu (%.2fx), not decodable %llu", (unsigned long long)s->lines_coded,
                 (double)s->lines_coded * c->c.acap.line_len / (double)(s->lines_coded_bytes ? s->lines_coded_bytes : 1),
                 (unsigned long long)s->lines_badcode);
    n = strlen(buf);
    if (c->c.mode == MARVIN_ANACAP_ARAW && n < cap)
        snprintf(buf + n, cap - n, "; decoder frames %llu (late %llu), slots that waited for its threads %llu",
                 (unsigned long long)s->dec_frames, (unsigned long long)s->frames_late,
                 (unsigned long long)s->dec_waits);
}
