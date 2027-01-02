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

/* See marvin_tapemap.h. */
#include "marvin_tapemap.h"
#include "dv_subcode.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define DV_VIDEO_PER_SEQ 135
#define KEY_TOL_S 1.0
#define TC_TOL_S 3.0       /* the TIME CODE answer lags */
#define LOST_S 10.0        /* so far ahead a key may be where units were lost */
#define RUN_UNITS 3
#define CLOCK_NEAR_S 30.0  /* so far from a unit without a clock its neighbours' are looked for */

enum { F_KEY = 1, F_KEYOK = 2, F_TC = 4, F_TCOK = 8, F_PRINT = 16, F_CLOCK = 32 };
enum { LANE_KEY, LANE_TC, LANES };

/* The run state of one of the two values (key, TIME CODE). */
typedef struct {
    double rate, tol;
    int64_t wrap;
    uint8_t has, ok;        /* flag bits */
    int64_t *val;
    int32_t *run;
    int cur;                /* newest run */
    int ref;                /* its last good unit, -1 none yet */
    int good;               /* how many good units it has */
    int chain[RUN_UNITS];   /* units that follow each other but not the run */
    int nchain;
} lane_t;

/* A stretch of tape where the track number goes on evenly. */
typedef struct {
    double pos0, pos1;
    int32_t atn0, atn1;
    int bf;
    double rate;
} track_run_t;

#define TRACK_RUNS 256      /* no more are kept: such a tape's numbers are of no use */
#define TRACK_TOL_S 0.3     /* DV: a frame's number is where it should be, give or take this */
#define TRACK_DRIFT_S 0.7   /* ... or a new stretch begins: units are missing in between */

struct marvin_tapemap {
    int count, cap;
    int stale;              /* the runs are to be worked out again (settle()) */
    double *pos, *dur;
    uint8_t *flags;
    int64_t *clock;
    lane_t lane[LANES];
    uint32_t *prints;       /* cap * print_n */
    int print_n;
    track_run_t *track;     /* TRACK_RUNS, NULL until there is one */
    int track_n;
    struct { double pos; int32_t atn; int bf; } odd[RUN_UNITS];     /* numbers that follow each other but not the last stretch */
    int odd_n;
};

static double dist(double a, double b) { return a > b ? a - b : b - a; }

/* ---- fingerprints ---------------------------------------------------- */

#define FNV32_BASIS 2166136261u
#define FNV32_PRIME 16777619u
#define FNV64_BASIS 14695981039346656037ull
#define FNV64_PRIME 1099511628211ull

void marvin_print_dv(const uint8_t *frame, size_t len, int reencoded, marvin_print_t *out)
{
    memset(out, 0, sizeof(*out));
    if (len != 10 * DV_SEQ_SIZE && len != 12 * DV_SEQ_SIZE)
        return;
    int total = (int)(len / DV_SEQ_SIZE) * DV_VIDEO_PER_SEQ;
    out->n = MARVIN_PRINT_HASHES;
    for (int i = 0; i < MARVIN_PRINT_HASHES; i++) {
        int v = (2 * i + 1) * total / (2 * MARVIN_PRINT_HASHES);
        int k = v % DV_VIDEO_PER_SEQ;
        int b = v / DV_VIDEO_PER_SEQ * DV_SEQ_BLOCKS + 6 + k / 15 * 16 + 1 + k % 15;
        const uint8_t *p = frame + (size_t)b * DV_BLOCK_SIZE;
        /* not a video block (padding for a lost one), or STA: error or concealment */
        int sta = p[3] >> 4;
        if ((p[0] >> 5) != 4 || (sta != 0 && !(reencoded && sta == 14)))
            continue;
        uint32_t h = (FNV32_BASIS ^ (p[3] & 0x0f)) * FNV32_PRIME;
        for (int j = 4; j < DV_BLOCK_SIZE; j++)
            h = (h ^ p[j]) * FNV32_PRIME;
        out->h[i] = h ? h : 1;
    }
}

/* Where the payload of a TS packet begins, 188 when it has none. */
static int ts_payload_at(const uint8_t *p)
{
    const int at = p[3] & 0x20 ? 5 + p[4] : 4;
    return p[3] & 0x10 && at < 188 ? at : 188;
}

void marvin_print_hdv(const uint8_t *ts, size_t len, marvin_print_t *out)
{
    memset(out, 0, sizeof(*out));
    uint64_t h = FNV64_BASIS;
    int used = 0, video = -1;
    for (size_t off = 0; off + 188 <= len && video < 0; off += 188) {
        const uint8_t *p = ts + off;
        const int at = ts_payload_at(p);
        if (p[0] == 0x47 && p[1] & 0x40 && at + 4 <= 188 && !p[at] && !p[at + 1] && p[at + 2] == 1 && (p[at + 3] & 0xf0) == 0xe0)
            video = (p[1] & 0x1f) << 8 | p[2];
    }
    for (size_t off = 0; off + 188 <= len && video >= 0; off += 188) {
        const uint8_t *p = ts + off;
        if (p[0] != 0x47 || ((p[1] & 0x1f) << 8 | p[2]) != video)
            continue;
        for (int j = ts_payload_at(p); j < 188; j++)
            h = (h ^ p[j]) * FNV64_PRIME;
        used = 1;
    }
    if (!used)
        return;
    out->n = 2;
    out->h[0] = (uint32_t)h ? (uint32_t)h : 1;
    out->h[1] = (uint32_t)(h >> 32) ? (uint32_t)(h >> 32) : 1;
}

/* The share of equal hashes, 0 when too few to tell. */
static double match_hashes(const uint32_t *a, const uint32_t *b, int n)
{
    if (n == 2)
        return a[0] && a[0] == b[0] && a[1] == b[1] ? 1.0 : 0.0;
    int eq = 0;
    for (int i = 0; i < n; i++)
        eq += (a[i] == b[i]) & (b[i] != 0);
    if (eq < 2)             /* quick way out: 2 of 8 is the least that counts */
        return 0.0;
    int shared = 0;
    for (int i = 0; i < n; i++)
        shared += (a[i] != 0) & (b[i] != 0);
    return shared >= 8 ? (double)eq / shared : 0.0;
}

double marvin_print_match(const marvin_print_t *a, const marvin_print_t *b)
{
    if (a->n != b->n || a->n <= 0 || a->n > MARVIN_PRINT_HASHES)
        return 0.0;
    return match_hashes(a->h, b->h, a->n);
}

/* ---- runs ------------------------------------------------------------ */

static int64_t val_diff(const lane_t *l, int64_t a, int64_t b)
{
    int64_t d = a - b;
    if (l->wrap) {
        d %= l->wrap;
        if (d > l->wrap / 2) d -= l->wrap;
        else if (d < -l->wrap / 2) d += l->wrap;
    }
    return d;
}

/* Seconds the value of unit b is ahead of where a's and the positions put it. */
static double off_by(const marvin_tapemap_t *m, const lane_t *l, int a, int b)
{
    return (double)val_diff(l, l->val[b], l->val[a]) / l->rate - (m->pos[b] - m->pos[a]);
}

static void lane_reset(lane_t *l)
{
    l->cur = 0;
    l->ref = -1;
    l->good = 0;
    l->nchain = 0;
}

static void lane_feed(marvin_tapemap_t *m, lane_t *l, int i)
{
    l->run[i] = l->cur;
    m->flags[i] &= (uint8_t)~l->ok;
    if (!(m->flags[i] & l->has))
        return;
    if (l->ref < 0) {
        m->flags[i] |= l->ok;
        l->ref = i;
        l->good = 1;
        return;
    }
    double e = off_by(m, l, l->ref, i);
    if (e >= -l->tol && e <= l->tol) {
        m->flags[i] |= l->ok;
        l->ref = i;
        l->good++;
        l->nchain = 0;
        return;
    }
    if (l->nchain) {
        double c = off_by(m, l, l->chain[l->nchain - 1], i);
        if (c < -l->tol || c > l->tol)
            l->nchain = 0;
    }
    l->chain[l->nchain++] = i;
    if (l->nchain < RUN_UNITS)
        return;
    double jump = off_by(m, l, l->ref, l->chain[0]);
    if (jump < -l->tol || jump > LOST_S) {
        if (l->good == 1)   /* a lone unit was no run: it was the misfit */
            m->flags[l->ref] &= (uint8_t)~l->ok;
        else
            l->cur++;
        l->good = 0;
        for (int j = l->chain[0]; j <= i; j++)
            l->run[j] = l->cur;
    }
    for (int k = 0; k < RUN_UNITS; k++)
        m->flags[l->chain[k]] |= l->ok;
    l->good += RUN_UNITS;
    l->ref = i;
    l->nchain = 0;
}

static void rebuild(marvin_tapemap_t *m)
{
    m->stale = 0;
    for (int k = 0; k < LANES; k++) {
        lane_reset(&m->lane[k]);
        for (int i = 0; i < m->count; i++)
            lane_feed(m, &m->lane[k], i);
    }
}

/* A change in the middle makes the runs stale; they are worked out again once, when somebody asks next (a dropout changes hundreds of units). */
static void settle(const marvin_tapemap_t *m)
{
    if (m->stale)
        rebuild((marvin_tapemap_t *)(uintptr_t)m);
}

/* ---- track numbers --------------------------------------------------- */

/* The tape's speeds, tracks per second. */
static double track_rate(double measured)
{
    static const double rates[] = { 300, 200, 450 };
    for (int i = 0; i < 3; i++)
        if (measured > 0.82 * rates[i] && measured < 1.2 * rates[i])
            return rates[i];
    return 0;
}

void marvin_tapemap_track(marvin_tapemap_t *m, double pos, int32_t atn, int bf, double tol)
{
    track_run_t *t = m->track_n ? &m->track[m->track_n - 1] : NULL;
    if (m->track_n >= TRACK_RUNS || (t && pos <= t->pos1))
        return;
    if (t && t->bf == bf && dist((atn - t->atn1) / t->rate, pos - t->pos1) < tol) {
        m->odd_n = 0;
        if (dist(t->pos0 + (atn - t->atn0) / t->rate, pos) > (tol > TRACK_DRIFT_S ? tol : TRACK_DRIFT_S) && m->track_n < TRACK_RUNS) {
            const track_run_t on = { t->pos1, pos, t->atn1, atn, bf, t->rate };
            m->track[m->track_n++] = on;
            return;
        }
        t->pos1 = pos;
        t->atn1 = atn;
        return;
    }
    if (m->odd_n && (m->odd[m->odd_n - 1].bf != bf || pos <= m->odd[m->odd_n - 1].pos ||
                     dist((atn - m->odd[m->odd_n - 1].atn) / 300.0, pos - m->odd[m->odd_n - 1].pos) > tol + 0.6 * (pos - m->odd[m->odd_n - 1].pos)))
        m->odd_n = 0;
    m->odd[m->odd_n].pos = pos;
    m->odd[m->odd_n].atn = atn;
    m->odd[m->odd_n++].bf = bf;
    if (m->odd_n < RUN_UNITS)
        return;
    m->odd_n = 0;
    const double rate = track_rate((atn - m->odd[0].atn) / (pos - m->odd[0].pos));
    if (rate <= 0)
        return;
    if (!m->track && !(m->track = malloc(TRACK_RUNS * sizeof(*m->track))))
        return;
    const track_run_t n = { m->odd[0].pos, pos, m->odd[0].atn, atn, bf, rate };
    m->track[m->track_n++] = n;
}

double marvin_tapemap_track_rate(const marvin_tapemap_t *m)
{
    return m->track_n ? m->track[m->track_n - 1].rate : 0;
}

int marvin_tapemap_tracks(const marvin_tapemap_t *m, int i, double *pos, int32_t *atn, int *bf, double *rate)
{
    if (i >= 0 && i < m->track_n) {
        const track_run_t *t = &m->track[i];
        if (pos) *pos = t->pos0;
        if (atn) *atn = t->atn0;
        if (bf) *bf = t->bf;
        if (rate) *rate = t->rate;
    }
    return m->track_n;
}

marvin_track_t marvin_tapemap_by_track(const marvin_tapemap_t *m, int32_t atn, int bf, double *pos)
{
    int found = 0, same = 0;
    if (!m->track_n || m->track_n >= TRACK_RUNS)
        return MARVIN_TRACK_NONE;
    for (int i = 0; i < m->track_n; i++) {
        const track_run_t *t = &m->track[i];
        if (t->bf != bf)
            continue;
        same++;
        if (atn < t->atn0 || atn > t->atn1)
            continue;
        const double p = t->pos0 + (t->pos1 - t->pos0) * (atn - t->atn0) / fmax(1, t->atn1 - t->atn0);
        if (found++ && dist(p, *pos) > 1.0)
            return MARVIN_TRACK_NONE;
        *pos = p;
    }
    if (found)
        return MARVIN_TRACK_AT;
    const track_run_t *a = &m->track[0], *z = &m->track[m->track_n - 1];
    if (bf && !a->bf) {
        /* (a deck counts on over blank tape, about right) */
        const double p = a->pos0 - (a->atn0 - atn) / a->rate;
        *pos = p < -1 ? p : -1;
        return MARVIN_TRACK_AWAY;
    }
    if (!bf && z->bf && !same) {
        const double p = z->pos1 + (atn - z->atn1) / z->rate;
        *pos = p > z->pos1 + 1 ? p : z->pos1 + 1;
        return MARVIN_TRACK_PAST;
    }
    if (!same)
        return MARVIN_TRACK_NONE;
    if (a->bf == bf && atn < a->atn0) {
        *pos = a->pos0 - (a->atn0 - atn) / a->rate;
        return *pos < 0 ? MARVIN_TRACK_BEFORE : MARVIN_TRACK_AT;
    }
    if (z->bf == bf && atn > z->atn1) {
        *pos = z->pos1 + (atn - z->atn1) / z->rate;
        return MARVIN_TRACK_AFTER;
    }
    /* between two stretches: blank tape, or a break */
    for (int i = 1; i < m->track_n; i++)
        if (atn > m->track[i - 1].atn1 && atn < m->track[i].atn0) {
            *pos = m->track[i].pos0;
            return MARVIN_TRACK_AT;
        }
    return MARVIN_TRACK_NONE;
}

int marvin_tapemap_track_at(const marvin_tapemap_t *m, double pos, int32_t *atn, int *bf)
{
    for (int i = 0; i < m->track_n; i++) {
        const track_run_t *t = &m->track[i];
        if (pos < t->pos0 || pos > t->pos1)
            continue;
        *atn = t->atn0 + (int32_t)((t->atn1 - t->atn0) * (pos - t->pos0) / fmax(1e-6, t->pos1 - t->pos0));
        *bf = t->bf;
        double p;
        return marvin_tapemap_by_track(m, *atn, *bf, &p) == MARVIN_TRACK_AT && dist(p, pos) < 1.0;
    }
    return 0;
}

/* What was read from pos on is taken back. */
static void track_cut(marvin_tapemap_t *m, double pos)
{
    m->odd_n = 0;
    while (m->track_n && m->track[m->track_n - 1].pos0 >= pos)
        m->track_n--;
    if (!m->track_n || m->track[m->track_n - 1].pos1 < pos)
        return;
    track_run_t *t = &m->track[m->track_n - 1];
    t->atn1 -= (int32_t)((t->pos1 - pos) * t->rate);
    t->pos1 = pos;
}

/* ---- storage --------------------------------------------------------- */

marvin_tapemap_t *marvin_tapemap_new(double key_rate, int64_t key_wrap, double tc_rate)
{
    marvin_tapemap_t *m = calloc(1, sizeof(*m));
    if (!m)
        return NULL;
    lane_t *k = &m->lane[LANE_KEY], *t = &m->lane[LANE_TC];
    k->rate = key_rate;
    k->wrap = key_wrap;
    k->tol = KEY_TOL_S;
    k->has = F_KEY;
    k->ok = F_KEYOK;
    t->rate = tc_rate;
    t->tol = TC_TOL_S;
    t->has = F_TC;
    t->ok = F_TCOK;
    marvin_tapemap_clear(m);
    return m;
}

void marvin_tapemap_clear(marvin_tapemap_t *m)
{
    m->count = 0;
    free(m->prints);
    m->prints = NULL;
    m->print_n = 0;
    m->track_n = m->odd_n = 0;
    for (int k = 0; k < LANES; k++)
        lane_reset(&m->lane[k]);
}

void marvin_tapemap_free(marvin_tapemap_t *m)
{
    if (!m)
        return;
    free(m->pos);
    free(m->dur);
    free(m->flags);
    free(m->clock);
    free(m->prints);
    free(m->track);
    for (int k = 0; k < LANES; k++) {
        free(m->lane[k].val);
        free(m->lane[k].run);
    }
    free(m);
}

size_t marvin_tapemap_bytes(const marvin_tapemap_t *m)
{
    size_t unit = sizeof(*m->pos) + sizeof(*m->dur) + sizeof(*m->flags) + sizeof(*m->clock) +
                  LANES * (sizeof(int64_t) + sizeof(int32_t)) + (size_t)m->print_n * sizeof(uint32_t);
    return sizeof(*m) + (size_t)m->cap * unit;
}

int marvin_tapemap_count(const marvin_tapemap_t *m) { return m->count; }

int marvin_tapemap_runs(const marvin_tapemap_t *m) { settle(m); return m->count ? m->lane[LANE_KEY].cur + 1 : 0; }

double marvin_tapemap_end(const marvin_tapemap_t *m)
{
    return m->count ? m->pos[m->count - 1] + m->dur[m->count - 1] : 0.0;
}

static int grow(void *arr, size_t n, size_t size)
{
    void **a = arr;
    void *p = realloc(*a, n * size);
    if (!p)
        return -1;
    *a = p;
    return 0;
}

static int reserve(marvin_tapemap_t *m)
{
    if (m->count < m->cap)
        return 0;
    size_t cap = m->cap ? (size_t)m->cap * 2 : 1024;
    if (grow(&m->pos, cap, sizeof(*m->pos)) || grow(&m->dur, cap, sizeof(*m->dur)) ||
        grow(&m->flags, cap, sizeof(*m->flags)) || grow(&m->clock, cap, sizeof(*m->clock)))
        return -1;
    for (int k = 0; k < LANES; k++)
        if (grow(&m->lane[k].val, cap, sizeof(int64_t)) || grow(&m->lane[k].run, cap, sizeof(int32_t)))
            return -1;
    if (m->print_n && grow(&m->prints, cap * (size_t)m->print_n, sizeof(uint32_t)))
        return -1;
    m->cap = (int)cap;
    return 0;
}

static void set_print(marvin_tapemap_t *m, int i, const marvin_print_t *p)
{
    memcpy(m->prints + (size_t)i * m->print_n, p->h, (size_t)m->print_n * sizeof(uint32_t));
    m->flags[i] |= F_PRINT;
}

/* The first unit with pos > x (after = 1) or >= x (0). */
static int bound(const marvin_tapemap_t *m, double x, int after)
{
    int a = 0, b = m->count;
    while (a < b) {
        int c = a + (b - a) / 2;
        if (m->pos[c] < x || (after && m->pos[c] == x))
            a = c + 1;
        else
            b = c;
    }
    return a;
}

#define OPEN_GAP(arr, stride) \
    memmove((arr) + (size_t)(i + 1) * (stride), (arr) + (size_t)i * (stride), \
            (size_t)(m->count - i) * (stride) * sizeof(*(arr)))

int marvin_tapemap_insert(marvin_tapemap_t *m, const marvin_tapemap_unit_t *u)
{
    if (reserve(m))
        return -1;
    if (!m->print_n && u->print.n > 0 && u->print.n <= MARVIN_PRINT_HASHES) {
        m->prints = calloc((size_t)m->cap * (size_t)u->print.n, sizeof(uint32_t));
        if (!m->prints)
            return -1;
        m->print_n = u->print.n;
    }
    int i = bound(m, u->pos, 1);
    int append = i == m->count;
    if (!append) {
        OPEN_GAP(m->pos, 1);
        OPEN_GAP(m->dur, 1);
        OPEN_GAP(m->flags, 1);
        OPEN_GAP(m->clock, 1);
        for (int k = 0; k < LANES; k++)
            OPEN_GAP(m->lane[k].val, 1);
        if (m->print_n)
            OPEN_GAP(m->prints, m->print_n);
    }
    m->count++;
    m->pos[i] = u->pos;
    m->dur[i] = u->dur;
    m->flags[i] = (uint8_t)((u->key_valid ? F_KEY : 0) | (u->tc_valid ? F_TC : 0) | (u->clock_valid ? F_CLOCK : 0));
    m->clock[i] = u->clock;
    m->lane[LANE_KEY].val[i] = u->key;
    m->lane[LANE_TC].val[i] = u->tc;
    if (m->print_n) {
        if (u->print.n == m->print_n)
            set_print(m, i, &u->print);
        else
            memset(m->prints + (size_t)i * m->print_n, 0, (size_t)m->print_n * sizeof(uint32_t));
    }
    if (append && u->atn_valid)
        marvin_tapemap_track(m, u->pos, u->atn, u->atn_bf, TRACK_TOL_S);
    if (append && !m->stale)
        for (int k = 0; k < LANES; k++)
            lane_feed(m, &m->lane[k], i);
    else
        m->stale = 1;
    return 0;
}

int marvin_tapemap_add(marvin_tapemap_t *m, const marvin_tapemap_unit_t *u)
{
    settle(m);
    return marvin_tapemap_insert(m, u);
}

/* The unit nearest to pos, -1 when none is within half a unit. */
static int unit_at(const marvin_tapemap_t *m, double pos)
{
    int i = bound(m, pos, 0);
    if (i == m->count || (i > 0 && pos - m->pos[i - 1] < m->pos[i] - pos))
        i--;
    return i >= 0 && dist(m->pos[i], pos) <= m->dur[i] / 2 ? i : -1;
}

int marvin_tapemap_fix(marvin_tapemap_t *m, double pos, int key_valid, int64_t key, const marvin_print_t *print)
{
    int i = unit_at(m, pos);
    if (i < 0)
        return 0;
    if (print && print->n > 0 && print->n <= MARVIN_PRINT_HASHES) {
        if (!m->print_n) {
            m->prints = calloc((size_t)m->cap * (size_t)print->n, sizeof(uint32_t));
            if (m->prints)
                m->print_n = print->n;
        }
        if (print->n == m->print_n)
            set_print(m, i, print);
    }
    lane_t *l = &m->lane[LANE_KEY], *t = &m->lane[LANE_TC];
    if (!key_valid)
        return 1;
    int changed = 0;
    int tc_is_key = !l->wrap && l->rate == t->rate &&
                    (!(m->flags[i] & F_TC) || ((m->flags[i] & F_KEY) && t->val[i] == l->val[i]));
    if (tc_is_key && (!(m->flags[i] & F_TC) || t->val[i] != key)) {
        t->val[i] = key;
        m->flags[i] |= F_TC;
        changed = 1;
    }
    if (!(m->flags[i] & F_KEY) || l->val[i] != key) {
        l->val[i] = key;
        m->flags[i] |= F_KEY;
        changed = 1;
    }
    if (changed)
        m->stale = 1;
    return 1;
}

#define CLOSE_GAP(arr, stride) \
    memmove((arr) + (size_t)a * (stride), (arr) + (size_t)b * (stride), (size_t)(m->count - b) * (stride) * sizeof(*(arr)))

void marvin_tapemap_remove(marvin_tapemap_t *m, double from, double to)
{
    int a = bound(m, from, 0), b = bound(m, to, 0);
    if (b <= a)
        return;
    if (b == m->count)
        track_cut(m, from);
    CLOSE_GAP(m->pos, 1);
    CLOSE_GAP(m->dur, 1);
    CLOSE_GAP(m->flags, 1);
    CLOSE_GAP(m->clock, 1);
    for (int k = 0; k < LANES; k++)
        CLOSE_GAP(m->lane[k].val, 1);
    if (m->print_n)
        CLOSE_GAP(m->prints, m->print_n);
    m->count -= b - a;
    m->stale = 1;
}

int marvin_tapemap_run_at(const marvin_tapemap_t *m, double pos)
{
    settle(m);
    const int32_t *run = m->lane[LANE_KEY].run;
    int i = unit_at(m, pos);
    if (i >= 0)
        return run[i];
    i = bound(m, pos, 0);
    return i > 0 && i < m->count && run[i - 1] == run[i] ? run[i] : -1;
}

static int value_at(const marvin_tapemap_t *m, const lane_t *l, double pos, int64_t *out)
{
    int i = unit_at(m, pos);
    if (i >= 0 && (m->flags[i] & l->ok)) {
        *out = l->val[i];
        return 1;
    }
    int next = i >= 0 ? i : bound(m, pos, 0);
    int a = next - 1, b = i >= 0 ? i + 1 : next;
    while (a >= 0 && !(m->flags[a] & l->ok))
        a--;
    while (b < m->count && !(m->flags[b] & l->ok))
        b++;
    if (a < 0 || b >= m->count || l->run[a] != l->run[b] || (i >= 0 && l->run[i] != l->run[a]))
        return 0;
    double span = m->pos[b] - m->pos[a];
    double f = span > 0 ? (pos - m->pos[a]) / span : 0.0;
    double d = f * (double)val_diff(l, l->val[b], l->val[a]);
    int64_t v = l->val[a] + (int64_t)(d < 0 ? d - 0.5 : d + 0.5);
    if (l->wrap)
        v = (v % l->wrap + l->wrap) % l->wrap;
    *out = v;
    return 1;
}

int marvin_tapemap_key_at(const marvin_tapemap_t *m, double pos, int64_t *key)
{
    settle(m);
    return value_at(m, &m->lane[LANE_KEY], pos, key);
}

int marvin_tapemap_print_at(const marvin_tapemap_t *m, double pos, marvin_print_t *out)
{
    const int i = unit_at(m, pos);
    memset(out, 0, sizeof(*out));
    if (i < 0 || !(m->flags[i] & F_PRINT))
        return 0;
    out->n = m->print_n;
    memcpy(out->h, m->prints + (size_t)i * (size_t)m->print_n, (size_t)m->print_n * sizeof(uint32_t));
    return 1;
}

int marvin_tapemap_clock_fits(const marvin_tapemap_t *m, double pos, int64_t clock, double tol)
{
    settle(m);
    const int i = unit_at(m, pos);
    if (i < 0)
        return -1;
    if (m->flags[i] & F_CLOCK)
        return dist((double)m->clock[i], (double)clock) <= tol;
    const int32_t *run = m->lane[LANE_KEY].run;
    int a = i - 1, b = i + 1;
    while (a >= 0 && run[a] == run[i] && !(m->flags[a] & F_CLOCK) && pos - m->pos[a] < CLOCK_NEAR_S)
        a--;
    while (b < m->count && run[b] == run[i] && !(m->flags[b] & F_CLOCK) && m->pos[b] - pos < CLOCK_NEAR_S)
        b++;
    const int before = a >= 0 && run[a] == run[i] && (m->flags[a] & F_CLOCK), after = b < m->count && run[b] == run[i] && (m->flags[b] & F_CLOCK);
    if (!before && !after)
        return -1;
    /* (between two of them the camera may have been off: any time between; else it ran on) */
    const double lo = before ? (double)m->clock[a] : (double)m->clock[b] - (m->pos[b] - pos),
                 hi = after ? (double)m->clock[b] : (double)m->clock[a] + (pos - m->pos[a]);
    if (hi < lo)
        return -1;      /* (the camera's clock started again somewhere between them) */
    return (double)clock >= lo - tol && (double)clock <= hi + tol;
}

int marvin_tapemap_tc_at(const marvin_tapemap_t *m, double pos, int64_t *tc)
{
    settle(m);
    return value_at(m, &m->lane[LANE_TC], pos, tc);
}

/* ---- lookups --------------------------------------------------------- */

/* The candidate of the run in units [a, b) for v. first: of equal values the first one counts (TIME CODE). */
static int run_place(const marvin_tapemap_t *m, const lane_t *l, int a, int b, int64_t v, double lo, double hi,
                     double near_pos, double beyond, int first, double *pos)
{
    int exact = 0, fits = 0, below = -1, above = -1;
    int64_t dbelow = 0, dabove = 0;
    for (int i = a; i < b; i++) {
        if (!(m->flags[i] & l->ok))
            continue;
        int64_t d = val_diff(l, v, l->val[i]);
        if (d == 0) {
            if (first && exact)
                continue;
            exact = 1;
            if (m->pos[i] >= lo && m->pos[i] <= hi && (!fits || dist(m->pos[i], near_pos) < dist(*pos, near_pos))) {
                *pos = m->pos[i];
                fits = 1;
            }
        } else if (d > 0) {
            if (below < 0 || d < dbelow) {
                below = i;
                dbelow = d;
            }
        } else if (above < 0 || d > dabove) {
            above = i;
            dabove = d;
        }
    }
    if (exact)
        return fits;
    double p;
    if (below >= 0 && above >= 0)
        p = m->pos[below] + (m->pos[above] - m->pos[below]) * ((double)dbelow / (double)(dbelow - dabove));
    else if (below >= 0 && (double)dbelow / l->rate <= beyond)
        p = m->pos[below] + (double)dbelow / l->rate;
    else if (above >= 0 && (double)-dabove / l->rate <= beyond)
        p = m->pos[above] - (double)-dabove / l->rate;
    else
        return 0;
    if (p < lo || p > hi)
        return 0;
    *pos = p;
    return 1;
}

static int by_value(const marvin_tapemap_t *m, const lane_t *l, int64_t v, double lo, double hi, double near_pos,
                    double beyond, int first, marvin_tapemap_place_t *out)
{
    int places = 0;
    for (int a = 0, b; a < m->count; a = b) {
        for (b = a + 1; b < m->count && l->run[b] == l->run[a]; b++)
            ;
        double pos = 0.0;
        if (!run_place(m, l, a, b, v, lo, hi, near_pos, beyond, first, &pos))
            continue;
        if (!places++ || dist(pos, near_pos) < dist(out->pos, near_pos)) {
            out->pos = pos;
            out->run = l->run[a];
            out->match = 0.0;
        }
    }
    if (places) {
        out->places = places;
        if (l != &m->lane[LANE_KEY]) {      /* out->run is always the key's run */
            int i = bound(m, out->pos, 1);
            out->run = m->lane[LANE_KEY].run[i ? i - 1 : 0];
        }
    }
    return places > 0;
}

int marvin_tapemap_by_key(const marvin_tapemap_t *m, int64_t key, double lo, double hi, double near_pos, double beyond,
                          marvin_tapemap_place_t *out)
{
    settle(m);
    return by_value(m, &m->lane[LANE_KEY], key, lo, hi, near_pos, beyond, 0, out);
}

int marvin_tapemap_by_tc(const marvin_tapemap_t *m, int64_t tc, double lo, double hi, double near_pos, double beyond,
                         marvin_tapemap_place_t *out)
{
    settle(m);
    return by_value(m, &m->lane[LANE_TC], tc, lo, hi, near_pos, beyond, 1, out);
}

int marvin_tapemap_by_print(const marvin_tapemap_t *m, const marvin_print_t *p, int n, double lo, double hi, double near_pos,
                            marvin_tapemap_place_t *out)
{
    int pn = m->print_n;
    if (n < 1 || n > 8 || !pn)
        return 0;
    for (int j = 0; j < n; j++)
        if (p[j].n != pn)
            return 0;
    double least = pn == 2 ? 1.0 : 0.25;
    int places = 0;
    int from = bound(m, lo, 0), to = bound(m, hi, 1);
    for (int i = from < n - 1 ? n - 1 : from; i < to; i++) {
        double sum = 0.0;
        int j;
        for (j = 0; j < n; j++) {       /* the last one first */
            double s = match_hashes(m->prints + (size_t)(i - j) * pn, p[n - 1 - j].h, pn);
            if (s < least)
                break;
            sum += s;
        }
        if (j < n)
            continue;
        if (!places++ || dist(m->pos[i], near_pos) < dist(out->pos, near_pos)) {
            out->pos = m->pos[i];
            out->run = m->lane[LANE_KEY].run[i];
            out->match = sum / n;
        }
    }
    if (places)
        out->places = places;
    return places > 0;
}
