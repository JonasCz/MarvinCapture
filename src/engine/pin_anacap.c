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

#include "pin_anacap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RMAP 16384u            /* araw: records whose first-sample position is kept (~13 PAL frames) */
#define NOVID_RING 64u
#define FILL_RING 64u

typedef struct {
    int used;
    uint64_t slot;
    int64_t pos;
    uint8_t *pix;
    uint8_t *rows;             /* PIN_ANACAP_ROW_GOOD / _BAD per row */
} pend_t;

#define BAD_RING 512u          /* araw: pair ranges of bad records (lost, not decodable, flagged) */

typedef struct {
    uint64_t s, e;
} span_t;

struct pin_anacap {
    pin_anacap_config_t c;
    pin_fpkt_t *fp;
    pin_ajoin_t *j;            /* records + audio packets -> pin_acap */
    pin_acap_t *a;
    pin_anacap_stats_t st;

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
    uint64_t tl_last;          /* araw: transport losses counted up to the last slot */

    /* audio, samples [ab_base, ab_base + ab_n) not yet delivered */
    int16_t *ab;
    size_t ab_n, ab_cap;
    uint64_t ab_base;
    uint64_t fill_seen, fill_pending;
    span_t fills[FILL_RING];
    unsigned nfills;
    uint64_t fill_lost;        /* fill spans that did not fit the ring (flag may be missing) */

    /* records */
    int in_synth;
    pin_rawdec_t *rd;          /* araw: the decompressor in front of pin_acap */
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
    pend_t *pend;
    unsigned npend;
    uint64_t next_slot;
    int64_t dec_slot;          /* araw: the slot of the latest frame the decoder gave (-1 none) */
    /* araw slot grid (pin_anacap.h: aligned to the decoder's frames) */
    int rg_lead;               /* waiting for two locked decoded frames one frame apart */
    int rg_aligned;
    uint64_t rg_base;          /* B: the sample position of slot 0 */
    int rg_have;               /* lead-in: pend[0] holds the last locked frame (not placed) */
    uint64_t rg_max;           /* lead-in: give up (B = 0) once the audio reaches this */
    uint64_t unl[NOVID_RING];  /* araw: slot + 1 of slots that had a frame from an unlocked decoder */
    uint64_t bad_lo[BAD_RING], bad_hi[BAD_RING]; /* pushed-pair ranges [lo, hi) of bad records */
    unsigned bad_n;            /* written (ring index = bad_n % BAD_RING) */

    /* coder control */
    unsigned coder_level;
    unsigned coder_lanes;      /* 2 S-Video, 1 composite (one lane: on at once), 0 never */
    int coder_reg, coder_ph;
    uint64_t clk_used;
    double coder_t;
    int coder_rewrite, coder_pend_ph;

    /* speed */
    int have_t0;
    uint64_t t0_ms, s0;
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

void pin_anacap_config_default(pin_anacap_config_t *cfg, pin_anacap_mode_t mode, int ntsc)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode = mode;
    cfg->ntsc = ntsc ? 1 : 0;
    if (ntsc)
        pin_acap_config_ntsc(&cfg->acap);
    else
        pin_acap_config_pal(&cfg->acap);
    cfg->acap.raw_pairs = 432;
    pin_anacap_policy_default(&cfg->policy);
    pin_rawdec_config_default(&cfg->rawdec);
    cfg->rawdec.line_pairs = ntsc ? 858 : 864;
    cfg->rawdec_hold_ms = 40;
    cfg->width = 720;
    cfg->height = ntsc ? 480 : 576;
    cfg->fpkt.expect_design = mode == PIN_ANACAP_ARAW ? PIN_FPKT_DESIGN_ARAW : PIN_FPKT_DESIGN_ACAP;
}

void pin_anacap_policy_default(pin_anacap_policy_t *p)
{
    memset(p, 0, sizeof(*p));
    p->heavy_frac = 0.5;
    p->light = PIN_ANACAP_C_PATCH;
    p->heavy = PIN_ANACAP_C_REPEAT;
    p->missing = PIN_ANACAP_C_REPEAT;
    p->novideo = PIN_ANACAP_C_BLACK;
    p->unlocked = PIN_ANACAP_C_PASS;
}

uint64_t pin_anacap_slot_start(const pin_anacap_t *c, uint64_t k)
{
    /* acap: pin_acap's grid, aligned to the first frame start (pin_acap.h, start edge); araw: our
     * own, aligned to the decoder's first frames (raw_align) */
    if (c->c.mode == PIN_ANACAP_ARAW)
        return c->rg_base + k * c->c.acap.spf_num / c->c.acap.spf_den;
    return pin_acap_slot_start(c->a, k);
}

/* ------------------------------------------------------------------ audio */

static int ab_reserve(pin_anacap_t *c, size_t frames)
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
    pin_anacap_t *c = user;
    const pin_acap_stats_t *as = pin_acap_stats(c->a);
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
        /* cannot happen (pin_acap's on_audio is continuous): restart the buffer there */
        c->ab_n = 0;
        c->ab_base = first;
    }
    if (ab_reserve(c, n) != 0)
        return;
    memcpy(c->ab + 2 * c->ab_n, pcm, (size_t)n * 4);
    c->ab_n += n;
}

static uint64_t aud_end(const pin_anacap_t *c)
{
    return c->ab_base + c->ab_n;
}

/* Delivers slot k with its audio, then drops that audio from the buffer. */
static void deliver(pin_anacap_t *c, uint64_t k, const uint8_t *video, unsigned flags, int64_t pos,
                    pin_anacap_conceal_t conceal, const uint8_t *rows, unsigned rows_missing, unsigned rows_bad,
                    unsigned rows_patched)
{
    pin_anacap_stats_t *s = &c->st;
    uint64_t s0 = pin_anacap_slot_start(c, k), s1 = pin_anacap_slot_start(c, k + 1);
    if (c->ab_base < s0) {
        uint64_t d = s0 - c->ab_base;
        if (d > c->ab_n)
            d = c->ab_n;
        memmove(c->ab, c->ab + 2 * d, (c->ab_n - d) * 4);
        c->ab_n -= d;
        c->ab_base += d;
    }
    unsigned n = 0;
    if (c->ab_base == s0)
        n = (unsigned)(c->ab_n < s1 - s0 ? c->ab_n : s1 - s0);
    for (unsigned i = 0; i < c->nfills; i++)
        if (c->fills[i].s < s1 && c->fills[i].e > s0)
            flags |= PIN_ANACAP_A_FILLED;
    unsigned j = 0;
    for (unsigned i = 0; i < c->nfills; i++)
        if (c->fills[i].e > s1)
            c->fills[j++] = c->fills[i];
    c->nfills = j;

    flags |= c->xflags;
    s->slots++;
    if (flags & PIN_ANACAP_V_NOVIDEO)
        s->slots_novideo++;
    if (flags & PIN_ANACAP_V_UNLOCKED)
        s->slots_unlocked++;
    if (flags & (PIN_ANACAP_V_BLACK | PIN_ANACAP_V_NONE))
        s->slots_black++;
    else if (flags & PIN_ANACAP_V_REPEATED)
        s->slots_repeated++;
    else if (flags & PIN_ANACAP_V_DAMAGED)
        s->slots_damaged++;
    else if (!(flags & PIN_ANACAP_V_UNLOCKED))
        s->slots_good++;
    if ((flags & PIN_ANACAP_V_DAMAGED) && !(flags & (PIN_ANACAP_V_REPEATED | PIN_ANACAP_V_BLACK))) {
        if (conceal == PIN_ANACAP_C_PASS)
            s->slots_passed++;
        else
            s->slots_patched++;
    }
    s->rows_missing += rows_missing;
    s->rows_bad += rows_bad;
    s->rows_patched += rows_patched;
    s->audio_samples += n;

    if (c->c.on_slot) {
        pin_anacap_slot_t o;
        memset(&o, 0, sizeof(o));
        o.slot = k;
        o.first_sample = s0;
        o.video = (flags & PIN_ANACAP_V_NONE) ? NULL : video;
        o.width = c->w;
        o.height = c->h;
        o.stride = c->stride;
        o.pcm = c->ab;
        o.nsamples = n;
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
    memmove(c->ab, c->ab + 2 * n, (c->ab_n - n) * 4);
    c->ab_n -= n;
    c->ab_base += n;
}

/* A fresh frame (in c->out) was delivered: it becomes the one repeats and concealment use. */
static void keep_out(pin_anacap_t *c)
{
    uint8_t *t = c->prev;
    c->prev = c->out;
    c->out = t;
    c->have_prev = 1;
}

/* ------------------------------------------------------------------ concealment */

/* A slot without a frame: sync loss (novideo) or none (missing). */
static void present_none(pin_anacap_t *c, uint64_t k, int novideo)
{
    pin_anacap_conceal_t st = novideo ? c->c.policy.novideo : c->c.policy.missing;
    unsigned nv = novideo ? PIN_ANACAP_V_NOVIDEO : 0;
    if (!novideo)
        c->st.frames_missing++;
    if (st == PIN_ANACAP_C_REPEAT && c->have_prev)
        deliver(c, k, c->prev, PIN_ANACAP_V_REPEATED | nv, -1, st, NULL, 0, 0, 0);
    else
        deliver(c, k, c->black, PIN_ANACAP_V_BLACK | nv, -1, PIN_ANACAP_C_BLACK, NULL, 0, 0, 0);
}

/* A slot of an unlocked decoder whose policy hides it (BLACK, REPEAT; c->xflags has V_UNLOCKED). */
static void present_unlocked(pin_anacap_t *c, uint64_t k)
{
    if (c->c.policy.unlocked == PIN_ANACAP_C_REPEAT && c->have_prev)
        deliver(c, k, c->prev, PIN_ANACAP_V_REPEATED, -1, PIN_ANACAP_C_REPEAT, NULL, 0, 0, 0);
    else
        deliver(c, k, c->black, PIN_ANACAP_V_BLACK, -1, PIN_ANACAP_C_BLACK, NULL, 0, 0, 0);
}

/* The unlocked policy hides the picture (PASS and PATCH show it through the other rules). */
static int unlocked_hides(const pin_anacap_t *c)
{
    return c->c.policy.unlocked == PIN_ANACAP_C_BLACK || c->c.policy.unlocked == PIN_ANACAP_C_REPEAT;
}

static void copy_row(pin_anacap_t *c, unsigned r, const uint8_t *from)
{
    if (from)
        memcpy(c->out + (size_t)r * c->stride, from + (size_t)r * c->stride, c->stride);
    else
        fill_black(c->out + (size_t)r * c->stride, c->stride);
}

/* A frame for slot k in c->out, its rows in c->rows_in (GOOD / BAD / MISSING): the policy
 * decides what is shown. */
static void present(pin_anacap_t *c, uint64_t k, int64_t pos)
{
    const pin_anacap_policy_t *pol = &c->c.policy;
    unsigned nbad = 0, nmiss = 0;
    for (unsigned r = 0; r < c->h; r++) {
        if (c->rows_in[r] == PIN_ANACAP_ROW_BAD)
            nbad++;
        else if (c->rows_in[r] == PIN_ANACAP_ROW_MISSING)
            nmiss++;
    }
    if (!nbad && !nmiss) {
        memset(c->rows_out, PIN_ANACAP_ROW_GOOD, c->h);
        deliver(c, k, c->out, 0, pos, PIN_ANACAP_C_PATCH, c->rows_out, 0, 0, 0);
        keep_out(c);
        return;
    }
    double frac = (double)(nbad + nmiss) / (double)c->h;
    int heavy = frac > pol->heavy_frac;
    if (heavy)
        c->st.frames_heavy++;
    pin_anacap_conceal_t st = heavy ? pol->heavy : pol->light;
    if (pol->decide) {
        pin_anacap_damage_t d;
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
    case PIN_ANACAP_C_REPEAT:
        if (prev) {
            deliver(c, k, prev, PIN_ANACAP_V_REPEATED | PIN_ANACAP_V_DAMAGED, -1, st, c->rows_out, nmiss, nbad, 0);
            return;
        }
        /* fall through: nothing to repeat */
    case PIN_ANACAP_C_BLACK:
        deliver(c, k, c->black, PIN_ANACAP_V_BLACK | PIN_ANACAP_V_DAMAGED, -1, PIN_ANACAP_C_BLACK, c->rows_out, nmiss,
                nbad, 0);
        return;
    case PIN_ANACAP_C_PASS:
        for (unsigned r = 0; r < c->h; r++)
            if (c->rows_in[r] == PIN_ANACAP_ROW_MISSING)
                fill_black(c->out + (size_t)r * c->stride, c->stride);
        deliver(c, k, c->out, PIN_ANACAP_V_DAMAGED, pos, st, c->rows_out, nmiss, nbad, 0);
        /* the next frame's "previous frame" has these rows patched */
        for (unsigned r = 0; r < c->h; r++)
            if (c->rows_in[r] != PIN_ANACAP_ROW_GOOD)
                copy_row(c, r, prev);
        keep_out(c);
        return;
    case PIN_ANACAP_C_PATCH:
    default: {
        unsigned np = 0;
        for (unsigned r = 0; r < c->h; r++)
            if (c->rows_in[r] != PIN_ANACAP_ROW_GOOD) {
                copy_row(c, r, prev);
                c->rows_out[r] = PIN_ANACAP_ROW_PATCHED;
                np++;
            }
        deliver(c, k, c->out, PIN_ANACAP_V_DAMAGED, pos, PIN_ANACAP_C_PATCH, c->rows_out, nmiss, nbad, np);
        keep_out(c);
        return;
    }
    }
}

/* ------------------------------------------------------------------ acap: pin_acap's slots */

static void frame_in(pin_anacap_t *c, uint64_t slot, const uint8_t *frame, const pin_acap_frame_info_t *info);

static void on_frame(void *user, uint64_t slot, const uint8_t *frame, unsigned line_len, unsigned height,
                     unsigned flags, const pin_acap_frame_info_t *info)
{
    pin_anacap_t *c = user;
    (void)line_len;
    (void)height;
    int unl = (flags & PIN_ACAP_FRAME_UNLOCKED) || c->dec_unlocked;
    c->xflags = unl ? PIN_ANACAP_V_UNLOCKED : 0;
    c->cur_transport = 0;
    if (flags & PIN_ACAP_FRAME_BLACK) {
        if (flags & PIN_ACAP_FRAME_NOVIDEO)
            present_none(c, slot, 1);
        else if (unl && unlocked_hides(c))
            present_unlocked(c, slot);
        else
            deliver(c, slot, c->black, PIN_ANACAP_V_BLACK, -1, PIN_ANACAP_C_BLACK, NULL, 0, 0, 0);
    } else if (unl && unlocked_hides(c)) {
        present_unlocked(c, slot);
    } else if (flags & PIN_ACAP_FRAME_REPEATED) {
        present_none(c, slot, 0);
    } else {
        c->cur_transport = info ? info->transport_loss : 0;
        frame_in(c, slot, frame, info);
    }
    c->xflags = 0;
    c->cur_transport = 0;
}

/* pin_acap's frame for slot k into the policy */
static void frame_in(pin_anacap_t *c, uint64_t slot, const uint8_t *frame, const pin_acap_frame_info_t *info)
{
    memcpy(c->out, frame, c->fsize);
    for (unsigned r = 0; r < c->h; r++) {
        unsigned st = info && info->row_status ? info->row_status[r] : PIN_ACAP_ROW_GOOD;
        c->rows_in[r] = st == PIN_ACAP_ROW_FLAGGED ? PIN_ANACAP_ROW_BAD
                      : st == PIN_ACAP_ROW_MISSING ? PIN_ANACAP_ROW_MISSING : PIN_ANACAP_ROW_GOOD;
    }
    present(c, slot, info ? info->pos : -1);
}

/* ------------------------------------------------------------------ araw */

/* araw: the slot of a frame starting at sample position pos. Aligned: the nearest slot start (a
 * frame half a slot early or late keeps its slot: the decoder's start moving by a few lines, a
 * re-lock, does not move a frame); unaligned (B = 0): the slot holding its first sample. */
static int64_t slot_of_pos(const pin_anacap_t *c, int64_t pos)
{
    const pin_acap_config_t *a = &c->c.acap;
    int64_t x = (pos - (int64_t)c->rg_base + a->slot_offset) * (int64_t)a->spf_den;
    if (c->rg_aligned)
        return floordiv(2 * x + (int64_t)a->spf_num, 2 * (int64_t)a->spf_num);
    return floordiv(x, (int64_t)a->spf_num);
}

/* sample position of a pushed pair position: the record's first sample (the first that arrived
 * after the record started) plus the pairs into it at the nominal rate, rounded (unbiased: the
 * first sample's own phase against the record start is not known; +-1 sample) */
static int64_t pair_to_sample(const pin_anacap_t *c, uint64_t pair)
{
    const pin_acap_config_t *a = &c->c.acap;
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

static void raw_mark_unlocked(pin_anacap_t *c, int64_t pos)
{
    int64_t s = slot_of_pos(c, pos);
    if (s >= 0)
        c->unl[(uint64_t)s % NOVID_RING] = (uint64_t)s + 1;
}

/* araw: a pushed-pair range [lo, hi) whose bytes are not what the source sent */
static void raw_mark_bad(pin_anacap_t *c, uint64_t lo, uint64_t hi)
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
static void raw_rows(pin_anacap_t *c, uint64_t P, uint8_t *rows)
{
    const pin_acap_config_t *g = &c->c.acap;
    unsigned ppl = g->pairs_per_line, F0 = g->first_f;
    unsigned lpf = g->field_total[0] + g->field_total[1];
    uint64_t end = P + (uint64_t)lpf * ppl;
    memset(rows, PIN_ANACAP_ROW_GOOD, c->h);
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
            if (li < g->field_first[F] || li - g->field_first[F] >= g->field_lines[F])
                continue;
            unsigned i = li - g->field_first[F];
            unsigned row = F == g->top_f ? 2 * i : 2 * i + 1;
            if (row < c->h)
                rows[row] = PIN_ANACAP_ROW_BAD;
        }
    }
}

/* a decoded frame into a pend entry (UYVY, the output geometry; its bad rows) */
static void raw_store(pin_anacap_t *c, pend_t *e, const pin_anacap_rawframe_t *f, int64_t pos)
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
                e->rows[r] = PIN_ANACAP_ROW_BAD;
    e->pos = pos;
}

/* araw lead-in: no slot grid yet. Two locked frames one frame apart (+-2.5 samples) align it: slot
 * 0 = the first of them (kept in pend[0] meanwhile). Returns 1 when the grid was set (the frame
 * is then placed as any other), 0 when the frame was taken by the lead-in. */
static int raw_lead_frame(pin_anacap_t *c, const pin_anacap_rawframe_t *f, int64_t pos)
{
    const pin_acap_config_t *a = &c->c.acap;
    pend_t *e = &c->pend[0];
    int usable = !(f->flags & (PIN_ANACAP_RF_NO_VLOCK | PIN_ANACAP_RF_NO_HLOCK));
    if (usable && c->rg_have && pos > e->pos) {
        int64_t d2 = 2 * ((pos - e->pos) * (int64_t)a->spf_den - (int64_t)a->spf_num);
        if (d2 >= -5 * (int64_t)a->spf_den && d2 <= 5 * (int64_t)a->spf_den) {
            c->rg_lead = 0;
            c->rg_aligned = 1;
            c->rg_base = (uint64_t)e->pos;
            c->rg_have = 0;
            e->used = 1;
            e->slot = 0;
            return 1;
        }
    }
    if (c->rg_have)
        c->st.frames_edge++;   /* not the start of a pair: before slot 0 */
    c->rg_have = 0;
    if (!usable || pos < 0) {
        c->st.frames_edge++;
        return 0;
    }
    raw_store(c, e, f, pos);
    c->rg_have = 1;
    return 0;
}

/* araw lead-in without an aligning pair in time (or the stop): slot 0 at the stream start */
static void raw_lead_give_up(pin_anacap_t *c)
{
    c->rg_lead = 0;
    c->rg_aligned = 0;
    c->rg_base = 0;
    if (c->rg_have)
        c->st.frames_edge++;
    c->rg_have = 0;
}

/* the decoder's output got this far (its frames come in order): a due slot before it waits for no
 * more (raw_emit_ready). Only on the slot grid: none during the lead-in (no slot is due then). */
static void raw_dec_progress(pin_anacap_t *c, int64_t pos)
{
    if (c->rg_lead)
        return;
    int64_t fs = slot_of_pos(c, pos);
    if (fs > c->dec_slot)
        c->dec_slot = fs;
}

static void raw_frame(pin_anacap_t *c, const pin_anacap_rawframe_t *f)
{
    pin_anacap_stats_t *s = &c->st;
    s->dec_frames++;
    int64_t pos = pair_to_sample(c, f->pair_pos);
    if (f->flags & PIN_ANACAP_RF_REPEATED) {
        s->dec_repeated++;
        raw_dec_progress(c, pos);
        return;
    }
    int lead = c->rg_lead;
    if (lead) {
        if (f->flags & PIN_ANACAP_RF_NO_VLOCK)
            s->dec_nolock++;
        if (!raw_lead_frame(c, f, pos))
            return;
    }
    raw_dec_progress(c, pos);
    if (!lead && (f->flags & PIN_ANACAP_RF_NO_VLOCK)) {
        /* the decoder unlocked: the slot is V_UNLOCKED; its frame is used unless the policy hides it */
        s->dec_nolock++;
        raw_mark_unlocked(c, pos);
        if (unlocked_hides(c))
            return;
    }
    int64_t slot = slot_of_pos(c, pos);
    if (slot < 0 || (uint64_t)slot < c->next_slot) {
        s->frames_late++;
        return;
    }
    pend_t *free_e = NULL;
    for (unsigned i = 0; i < c->npend; i++) {
        if (c->pend[i].used && c->pend[i].slot == (uint64_t)slot) {
            s->frames_extra++;
            return;
        }
        if (!c->pend[i].used && !free_e)
            free_e = &c->pend[i];
    }
    if (!free_e) {
        s->frames_late++;   /* no room: more frames ahead than the latency allows */
        return;
    }
    raw_store(c, free_e, f, pos);
    free_e->used = 1;
    free_e->slot = (uint64_t)slot;
}

static void raw_emit_slot(pin_anacap_t *c)
{
    pend_t *e = NULL;
    for (unsigned i = 0; i < c->npend; i++)
        if (c->pend[i].used && c->pend[i].slot <= c->next_slot) {
            if (c->pend[i].slot == c->next_slot)
                e = &c->pend[i];
            else
                c->pend[i].used = 0;
        }
    uint64_t k = c->next_slot++;
    /* transport losses since the slot before (lost records, packets) */
    const pin_acap_stats_t *as = pin_acap_stats(c->a);
    uint64_t tl = as->raw_lost + as->raw_vdrop + pin_fpkt_stats(c->fp)->stream[PIN_FPKT_ST_VIDEO].lost;
    c->cur_transport = tl != c->tl_last;
    c->tl_last = tl;
    if (!c->c.decoder.push) {
        deliver(c, k, NULL, PIN_ANACAP_V_NONE, -1, PIN_ANACAP_C_BLACK, NULL, 0, 0, 0);
        c->cur_transport = 0;
        return;
    }
    int unl = c->unl[k % NOVID_RING] == k + 1 || c->dec_unlocked;
    c->xflags = unl ? PIN_ANACAP_V_UNLOCKED : 0;
    if (unl && unlocked_hides(c)) {
        if (e)
            e->used = 0;
        present_unlocked(c, k);
    } else if (e) {
        uint8_t *t = c->out;
        c->out = e->pix;
        e->pix = t;
        memcpy(c->rows_in, e->rows, c->h);
        e->used = 0;
        present(c, k, e->pos);
    } else {
        present_none(c, k, 0);
    }
    c->xflags = 0;
    c->cur_transport = 0;
}

static int raw_has_frame(const pin_anacap_t *c, uint64_t slot)
{
    for (unsigned i = 0; i < c->npend; i++)
        if (c->pend[i].used && c->pend[i].slot == slot)
            return 1;
    return 0;
}

static void dec_pull(pin_anacap_t *c);

static void raw_emit_ready(pin_anacap_t *c, int flush)
{
    if (c->rg_lead) {
        /* no slot before the grid is known; the audio waits in the buffer (bounded by rg_max) */
        if (!flush && aud_end(c) < c->rg_max)
            return;
        raw_lead_give_up(c);
    }
    for (;;) {
        uint64_t end = pin_anacap_slot_start(c, c->next_slot + 1);
        if (aud_end(c) < end + (flush ? 0 : c->c.latency))
            break;
        /* the slot is due: a frame the decoder's threads still work on is not a missing one (its
         * output is in order: once a frame of this slot or a later one is out, nothing more comes
         * for this one). Waits only where the input ran ahead of the threads by more than the
         * latency: a replay, the backlog after a host stall, a decoder slower than real time. */
        if (c->c.decoder.wait) {
            while (!raw_has_frame(c, c->next_slot) && c->dec_slot < (int64_t)c->next_slot &&
                   c->c.decoder.wait(c->c.decoder.ctx) > 0) {
                c->st.dec_waits++;
                dec_pull(c);
            }
        }
        raw_emit_slot(c);
    }
}

static void dec_pull(pin_anacap_t *c)
{
    pin_anacap_rawframe_t f;
    if (!c->c.decoder.pull)
        return;
    for (;;) {
        memset(&f, 0, sizeof(f));
        if (c->c.decoder.pull(c->c.decoder.ctx, &f) != 1)
            break;
        raw_frame(c, &f);
    }
}

static void raw_push(pin_anacap_t *c, const uint8_t *d, size_t n)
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

/* Held records go out: Y first if the phase is known now (pin_acap delivered them as on VPO). */
static void hold_release(pin_anacap_t *c, int known)
{
    if (!c->hold_n)
        return;
    if (pin_acap_raw_phase(c->a) < 0)
        known = 0;
    if (known && pin_acap_raw_phase(c->a) == 1 && c->c.acap.raw_y_first && c->bpp == 2)
        swap_pairs(c->hold, c->hold_n);
    if (!known)
        c->st.raw_unknown += c->hold_recs;
    raw_push(c, c->hold, c->hold_n);
    c->hold_n = 0;
    c->hold_recs = 0;
}

/* One record's bytes (or a fill record's) in stream order. unknown: as on VPO, the Y / C phase
 * not known yet: held (up to hold_cap bytes) until a record with a known phase comes. */
static void raw_out(pin_anacap_t *c, const uint8_t *d, size_t n, int unknown)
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

static void rq_put(pin_anacap_t *c, uint64_t rec, uint64_t q)
{
    c->rq_rec[rec % RMAP] = rec + 1;
    c->rq_q[rec % RMAP] = q;
}

static void on_raw(void *user, uint64_t rec, unsigned flags, const uint8_t *data, unsigned len)
{
    pin_anacap_t *c = user;
    pin_anacap_stats_t *s = &c->st;
    uint64_t q = pin_acap_record_pos(c->a);
    if (!c->raw_started) {
        c->raw_started = 1;
        c->rec_first = c->rec_next = rec;
        c->rec_bytes = len;
        c->bpp = (flags & PIN_ACAP_RAW_DECIMATED) ? 1 : 2;
        c->last_pair[0] = 0x10;
        c->last_pair[1] = 0x80;
        free(c->fillbuf);
        c->fillbuf = malloc(len ? len : 1);
        if (!c->fillbuf)
            return;
    }
    if (rec < c->rec_next || len != c->rec_bytes)
        return;   /* pin_acap never goes back; the record size is fixed per stream (register 2b) */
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
    if ((flags & PIN_ACAP_RAW_BADCODE) || (lf & (PIN_ACAP_LINE_SHORT | PIN_ACAP_LINE_LONG | PIN_ACAP_LINE_STRAY |
                                                 PIN_ACAP_LINE_TIMEOUT | PIN_ACAP_LINE_LOST))) {
        raw_mark_bad(c, (rec - c->rec_first) * rp, (rec - c->rec_first + 1) * rp);
    } else if (lf & PIN_ACAP_LINE_SLIP) {
        uint64_t back = 3ull * c->c.acap.pairs_per_line, lo = (rec - c->rec_first) * rp;
        raw_mark_bad(c, lo > back ? lo - back : 0, lo + rp);
    }
    rq_put(c, rec, q);
    c->last_q = q;
    c->last_q_rec = rec;
    c->have_q = 1;
    raw_out(c, data, len, (flags & PIN_ACAP_RAW_PHASE_UNKNOWN) != 0);
}

/* ------------------------------------------------------------------ setup */

static void rawdec_out(void *user, const uint8_t *rec, unsigned len, unsigned flags);
static void record_in(void *user, const uint8_t *p, unsigned len, uint64_t index);
static void audio_in(void *user, uint64_t first, const int16_t *pcm, unsigned n);

pin_anacap_t *pin_anacap_new(const pin_anacap_config_t *cfg)
{
    if (!cfg)
        return NULL;
    pin_anacap_t *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->c = *cfg;
    c->dec_slot = -1;
    pin_acap_config_t ac = cfg->acap;
    if (!ac.spf_num || !ac.spf_den || !ac.pps_num || !ac.pps_den) {
        free(c);
        return NULL;
    }
    ac.long_ok = 0;                       /* a LONG line is a bad row like any flagged one */
    ac.max_bad_rows = 1u << 20;           /* every frame comes here: the policy decides */
    ac.novideo_black = 1;                 /* sync loss marked; the policy decides what is shown */
    ac.on_audio = on_audio;
    ac.on_frame = cfg->mode == PIN_ANACAP_ACAP ? on_frame : NULL;
    ac.on_raw = cfg->mode == PIN_ANACAP_ARAW ? on_raw : NULL;
    ac.user = c;
    unsigned spf = ac.spf_num / ac.spf_den + 1;
    if (!c->c.latency)
        c->c.latency = cfg->mode == PIN_ANACAP_ACAP ? ac.latency : 3 * spf;
    ac.latency = c->c.latency;
    c->c.acap = ac;
    c->a = pin_acap_new(&ac);
    if (!c->a)
        goto fail;
    if (cfg->mode == PIN_ANACAP_ACAP) {
        c->w = ac.line_len / 2;
        c->h = pin_acap_height(c->a);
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
    if (cfg->mode == PIN_ANACAP_ARAW) {
        c->hold_cap = cfg->raw_hold_max ? cfg->raw_hold_max : (1u << 20);
        c->hold = malloc(c->hold_cap);
        c->npend = c->c.latency / spf + 3;
        c->pend = calloc(c->npend, sizeof(*c->pend));
        /* the slot grid waits for the decoder's first frames (raw_lead_frame) */
        c->rg_lead = ac.align && cfg->decoder.push != NULL;
        c->rg_max = cfg->raw_align_max ? cfg->raw_align_max : 3u * 48000u;
        if (!c->hold || !c->pend)
            goto fail;
        for (unsigned i = 0; i < c->npend; i++)
            if (!(c->pend[i].pix = malloc(c->fsize)) || !(c->pend[i].rows = calloc(c->h, 1)))
                goto fail;
        pin_rawdec_config_t rc = cfg->rawdec;
        rc.line_pairs = ac.pairs_per_line;
        rc.on_record = rawdec_out;
        rc.user = c;
        if (!(c->rd = pin_rawdec_new(&rc)))
            goto fail;
    }
    pin_ajoin_config_t jc = cfg->join;
    jc.on_record = record_in;
    jc.on_audio = audio_in;
    jc.user = c;
    if (!(c->j = pin_ajoin_new(&jc)))
        goto fail;
    pin_fpkt_config_t fc = cfg->fpkt;
    fc.on_record = pin_anacap_on_record;
    fc.user = c;
    if (!(c->fp = pin_fpkt_new(&fc)))
        goto fail;
    c->coder_reg = -1;
    c->coder_ph = -1;
    c->coder_level = 3;
    c->coder_lanes = 2;
    c->last_phase = -1;
    return c;
fail:
    pin_anacap_free(c);
    return NULL;
}

void pin_anacap_free(pin_anacap_t *c)
{
    if (!c)
        return;
    pin_rawdec_free(c->rd);
    pin_ajoin_free(c->j);
    pin_acap_free(c->a);
    pin_fpkt_free(c->fp);
    free(c->rows_in);
    free(c->rows_out);
    free(c->out);
    free(c->prev);
    free(c->black);
    free(c->ab);
    free(c->fillbuf);
    free(c->hold);
    if (c->pend)
        for (unsigned i = 0; i < c->npend; i++) {
            free(c->pend[i].pix);
            free(c->pend[i].rows);
        }
    free(c->pend);
    free(c);
}

/* ------------------------------------------------------------------ entry points */

/* a record (araw: after the decompressor), joined with its audio, into the counters and pin_acap */
static void record_in(void *user, const uint8_t *p, unsigned len, uint64_t index)
{
    pin_anacap_t *c = user;
    pin_anacap_stats_t *s = &c->st;
    if (len >= PIN_ACAP_HEADER) {
        unsigned b0 = p[0], fl = p[6];
        if (!(b0 & PIN_ACAP_H_RAW)) {
            if (b0 & PIN_ACAP_H_SYNTH) {
                s->synth_lines++;
                if (!c->in_synth)
                    s->sync_losses++;
                c->in_synth = 1;
            } else {
                c->in_synth = 0;
            }
            if (b0 & PIN_ACAP_H_PAYLOAD) {
                s->lines++;
                if (fl & PIN_ACAP_LINE_LONG)
                    s->lines_long++;
                if (fl & PIN_ACAP_LINE_SHORT)
                    s->lines_short++;
                if (fl & 0x7c)
                    s->lines_other_flags++;
            }
        } else if (b0 & PIN_ACAP_H_PAYLOAD) {
            if (fl & PIN_ACAP_LINE_LONG)
                s->raw_long++;
            if (fl & PIN_ACAP_LINE_SHORT)
                s->raw_short++;
            if (fl & PIN_ACAP_LINE_STRAY)
                s->raw_stray++;
            if (fl & PIN_ACAP_LINE_SLIP)
                s->yc_slips++;
        }
        if (fl & PIN_ACAP_LINE_CLK) {
            /* HDL rev 4: the LLC side restarted (a new time base); pin_acap parses the CLK record
             * itself (it closes the frame being built) */
            s->clk_restarts++;
        }
    }
    pin_acap_on_record(c->a, p, len, index);
    if (c->c.mode == PIN_ANACAP_ARAW) {
        int ph = pin_acap_raw_phase(c->a);
        if (ph >= 0 && c->last_phase >= 0 && ph != c->last_phase)
            s->yc_phase_changes++;
        if (ph >= 0)
            c->last_phase = ph;
        raw_emit_ready(c, 0);
    }
}

/* the samples of the record before */
static void audio_in(void *user, uint64_t first, const int16_t *pcm, unsigned n)
{
    pin_anacap_t *c = user;
    pin_acap_on_audio(c->a, first, pcm, n);
    if (c->c.mode == PIN_ANACAP_ARAW)
        raw_emit_ready(c, 0);
}

static void rawdec_out(void *user, const uint8_t *rec, unsigned len, unsigned flags)
{
    pin_anacap_t *c = user;
    if (flags & PIN_RAWDEC_DECODED)
        c->st.raw_decoded_mt++;
    pin_ajoin_record(c->j, rec, len);
}

void pin_anacap_on_record(void *user, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len)
{
    pin_anacap_t *c = user;
    if (c->c.on_record)
        c->c.on_record(c->c.user, stream, rtype, p, len);
    if (c->rd && stream == PIN_FPKT_ST_VIDEO && rtype == PIN_ACAP_REC_LINE && p) {
        /* araw: through the decompressor, in order */
        if (!pin_rawdec_held(c->rd))
            c->batch_ms = c->now_ms;
        pin_rawdec_push(c->rd, p, len);
        return;
    }
    pin_ajoin_on_record(c->j, stream, rtype, p, len);
}

void pin_anacap_on_audio(pin_anacap_t *c, const uint8_t *data, size_t len)
{
    pin_ajoin_audio(c->j, data, len);
}

static void speed_update(pin_anacap_t *c, uint64_t now_ms)
{
    uint64_t samples = aud_end(c);
    if (!c->have_t0) {
        if (samples) {
            c->have_t0 = 1;
            c->t0_ms = now_ms;
            c->s0 = samples;
        }
        return;
    }
    if (now_ms > c->t0_ms + 1000)
        c->st.speed = (double)(samples - c->s0) / 48.0 / (double)(now_ms - c->t0_ms);
}

void pin_anacap_feed(pin_anacap_t *c, unsigned ep, const uint8_t *data, size_t len, uint64_t now_ms)
{
    c->now_ms = now_ms;
    pin_ajoin_feed(c->j, c->fp, ep, data, len, now_ms);
    speed_update(c, now_ms);
}

void pin_anacap_poll(pin_anacap_t *c, uint64_t now_ms)
{
    c->now_ms = now_ms;
    pin_fpkt_poll(c->fp, now_ms);
    /* a part batch waits for more records; decoded once it is old (a slow or stopped stream) */
    if (c->rd && pin_rawdec_held(c->rd) && now_ms >= c->batch_ms + c->c.rawdec_hold_ms)
        pin_rawdec_flush(c->rd);
    pin_acap_poll(c->a);
    if (c->c.mode == PIN_ANACAP_ARAW)
        raw_emit_ready(c, 0);
    speed_update(c, now_ms);
}

void pin_anacap_finish(pin_anacap_t *c)
{
    pin_fpkt_flush(c->fp);
    if (c->rd)
        pin_rawdec_flush(c->rd);
    pin_ajoin_flush(c->j);
    if (c->c.mode == PIN_ANACAP_ARAW) {
        hold_release(c, pin_acap_raw_phase(c->a) >= 0);
        pin_acap_flush(c->a);
        if (c->c.decoder.drain)
            c->c.decoder.drain(c->c.decoder.ctx);
        dec_pull(c);
        raw_emit_ready(c, 1);
        for (unsigned i = 0; i < c->npend; i++)
            if (c->pend[i].used) {
                c->pend[i].used = 0;
                c->st.frames_late++;
            }
    } else {
        pin_acap_flush(c->a);
    }
    c->st.audio_tail = c->ab_n;
}

const pin_anacap_stats_t *pin_anacap_stats(pin_anacap_t *c)
{
    pin_anacap_stats_t *s = &c->st;
    const pin_acap_stats_t *a = pin_acap_stats(c->a);
    const pin_fpkt_stats_t *f = pin_fpkt_stats(c->fp);
    s->lines_missing = a->records_missing;
    s->lines_vdrop = a->lines_vdrop + a->raw_vdrop;
    s->lines_coded = a->lines_coded;
    s->lines_coded_bytes = a->lines_coded_bytes;
    s->lines_badcode = a->lines_badcode;
    s->resyncs = a->resyncs;
    s->field_parity = a->field_parity;
    s->fields_vcut = a->fields_vcut;
    s->fields_dead = a->fields_dead;
    s->unlocks = a->unlocks;
    s->vperiods_bad = a->vperiods_bad;
    if (c->c.mode == PIN_ANACAP_ACAP) {
        s->frames_extra = a->frames_extra;
        s->frames_late = a->frames_late + a->frames_unplaced;
    }
    s->raw_records = a->raw_records;
    s->raw_lost = a->raw_lost;
    s->raw_coded = a->raw_coded + s->raw_decoded_mt;
    s->raw_badcode = a->raw_badcode;
    s->raw_noref = a->raw_noref;
    s->audio_start_fill = a->audio_start_fill;
    if (c->c.mode == PIN_ANACAP_ARAW) {
        /* our own grid (pin_acap's raw grid is the stream start) */
        s->audio_lead = c->rg_base;
        s->slot0_sample = c->rg_base;
        s->aligned = c->rg_aligned;
    } else {
        s->audio_lead = a->audio_lead;
        s->slot0_sample = a->slot0_sample;
        s->aligned = a->aligned;
    }
    if (c->c.mode == PIN_ANACAP_ACAP)
        s->frames_edge = a->frames_lead + a->frames_cut + a->frames_unemitted;
    s->audio_fill = a->audio_fill;
    s->audio_gaps = a->audio_gaps;
    s->audio_jumps = a->audio_jumps;
    const pin_ajoin_stats_t *js = pin_ajoin_stats(c->j);
    s->audio_packets = js->packets;
    s->audio_not_ready = js->not_ready;
    s->audio_invalid = js->invalid;
    s->audio_late = js->late_samples;
    s->audio_lost_max = js->lost_max;
    s->join_held_max = js->held_max;
    s->packets = f->stream[PIN_FPKT_ST_VIDEO].packets;
    /* the reads cut at the stop are edges, not losses (pin_fpkt cut_at_stop) */
    s->packets_cut = f->stream[PIN_FPKT_ST_VIDEO].cut_at_stop;
    s->packets_lost = f->stream[PIN_FPKT_ST_VIDEO].lost - s->packets_cut;
    s->crc_errors = f->crc_errors[0] + f->crc_errors[1];
    s->fpga_dropped_records = f->stream[PIN_FPKT_ST_VIDEO].dropped;
    memcpy(s->fillq, f->stream[PIN_FPKT_ST_VIDEO].fillq, sizeof(s->fillq));
    return s;
}

const pin_acap_stats_t *pin_anacap_acap_stats(const pin_anacap_t *c)
{
    return pin_acap_stats(c->a);
}

const pin_fpkt_stats_t *pin_anacap_fpkt_stats(const pin_anacap_t *c)
{
    return pin_fpkt_stats(c->fp);
}

const pin_ajoin_stats_t *pin_anacap_join_stats(const pin_anacap_t *c)
{
    return pin_ajoin_stats(c->j);
}

void pin_anacap_set_decoder_lock(pin_anacap_t *c, int locked)
{
    if (c)
        c->dec_unlocked = !locked;
}

void pin_anacap_set_policy(pin_anacap_t *c, const pin_anacap_policy_t *p)
{
    if (c && p)
        c->c.policy = *p;
}

int pin_anacap_raw_phase(const pin_anacap_t *c)
{
    return pin_acap_raw_phase(c->a);
}

/* ------------------------------------------------------------------ coder control */

void pin_anacap_coder_level(pin_anacap_t *c, unsigned level)
{
    c->coder_level = level & 3;
}

void pin_anacap_coder_lanes(pin_anacap_t *c, unsigned lanes)
{
    c->coder_lanes = lanes > 2 ? 2 : lanes;
}

int pin_anacap_coder_poll(pin_anacap_t *c, double t, uint8_t *reg)
{
    if (c->c.mode != PIN_ANACAP_ARAW || !c->coder_level || !c->coder_lanes)
        return 0;
    int ph = pin_acap_raw_phase(c->a);
    uint64_t clk = c->st.clk_restarts;
    int want = c->coder_reg, wph = c->coder_ph, rewrite = 0;
    if (ph >= 0 && (c->coder_reg < 0 || c->coder_ph < 0)) {
        want = (int)pin_acap_coder_reg(c->coder_level, c->c.ntsc, ph);
        wph = ph;
    } else if (ph >= 0 && ph != c->coder_ph) {
        /* the phase cannot change within a time base: follow it only after a CLK record */
        if (clk > c->clk_used) {
            want = (int)pin_acap_coder_reg(c->coder_level, c->c.ntsc, ph);
            wph = ph;
            rewrite = 1;
        }
    } else if (c->coder_reg < 0 && (t >= 0.5 || c->coder_lanes == 1)) {
        /* one lane (composite): no phase to wait for; S-Video: 0.5 s without one */
        want = (int)pin_acap_coder_reg(c->coder_level, c->c.ntsc, -1);
        wph = -1;
    }
    if (want < 0 || (want == c->coder_reg && !rewrite))
        return 0;
    c->coder_pend_ph = wph;
    c->coder_rewrite = rewrite;
    *reg = (uint8_t)want;
    return 1;
}

void pin_anacap_coder_written(pin_anacap_t *c, uint8_t reg, double t)
{
    c->coder_reg = reg;
    c->coder_ph = c->coder_pend_ph;
    c->coder_t = t;
    if (c->coder_rewrite)
        c->clk_used = c->st.clk_restarts;
    c->coder_rewrite = 0;
}

/* ------------------------------------------------------------------ summary */

void pin_anacap_summary(pin_anacap_t *c, char *buf, size_t cap)
{
    const pin_anacap_stats_t *s = pin_anacap_stats(c);
    snprintf(buf, cap,
             "%s %s: slots %llu (good %llu, damaged %llu, repeated %llu, black %llu, no video %llu, "
             "decoder unlocked %llu); V sync: unlocked %llu time(s), fields started at V %llu, dead %llu; LONG %llu, SHORT %llu, missing lines %llu, sync losses %llu, CLK %llu, Y/C slips %llu; "
             "audio %llu (fill %llu in %llu gaps, jumps %llu); packets lost %llu; "
             "edges (not losses): lead-in %llu samples, tail %llu, part frames %llu, packets cut at the stop %llu; "
             "slot grid %s%llu",
             c->c.mode == PIN_ANACAP_ARAW ? "araw" : "acap", c->c.ntsc ? "NTSC" : "PAL",
             (unsigned long long)s->slots, (unsigned long long)s->slots_good,
             (unsigned long long)s->slots_damaged, (unsigned long long)s->slots_repeated,
             (unsigned long long)s->slots_black, (unsigned long long)s->slots_novideo,
             (unsigned long long)s->slots_unlocked, (unsigned long long)s->unlocks,
             (unsigned long long)s->fields_vcut, (unsigned long long)s->fields_dead,
             (unsigned long long)(s->lines_long + s->raw_long), (unsigned long long)(s->lines_short + s->raw_short),
             (unsigned long long)s->lines_missing, (unsigned long long)s->sync_losses,
             (unsigned long long)s->clk_restarts, (unsigned long long)s->yc_slips,
             (unsigned long long)s->audio_samples, (unsigned long long)s->audio_fill,
             (unsigned long long)s->audio_gaps, (unsigned long long)s->audio_jumps,
             (unsigned long long)s->packets_lost, (unsigned long long)s->audio_lead,
             (unsigned long long)s->audio_tail, (unsigned long long)s->frames_edge, (unsigned long long)s->packets_cut,
             c->c.mode == PIN_ANACAP_ARAW
                 ? (s->aligned ? "aligned to the decoder's first frame, slot 0 at sample "
                    : c->rg_lead ? "not yet aligned (waiting for the decoder's frames), slot 0 at sample "
                    : "NOT aligned (no locked decoder frames in the lead-in), slot 0 at sample ")
             : s->aligned ? "aligned, slot 0 at sample " : "NOT aligned (no frame start in the lead-in), slot 0 at sample ",
             (unsigned long long)s->slot0_sample);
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
    if (c->c.mode == PIN_ANACAP_ARAW && n < cap)
        snprintf(buf + n, cap - n, "; decoder frames %llu (late %llu), slots that waited for its threads %llu",
                 (unsigned long long)s->dec_frames, (unsigned long long)s->frames_late,
                 (unsigned long long)s->dec_waits);
}
