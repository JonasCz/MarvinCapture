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
 * The text form, one entry or one run of units to a line, "fr <t> <kind> ...":
 *   fr 123.456 C search 4f                        command and operand (hex)
 *   fr 123.458 A done                             done, refused, timeout
 *   fr 123.5 S playing                            TRANSPORT STATE
 *   fr 123.5 T 90000                              TIME CODE
 *   fr 123.5 P 812.5 1.5                          place, give or take
 *   fr 124 R                                      bus reset
 *   fr 123.5~124.46 U 25 a dv k=90000+1 l=144000  25 units, times spread evenly from the first to the last
 *   fr 123.5~132.5 S 10 playing                   10 answers, all the same
 *   fr 123.5~124.3 T 5 90000 5*2,4,6              5 answers, and by how much each goes on from the one before
 * F, L, N, V and G (flags, lost units, track numbers, slow play, setup) are written as their a=, b=, x=, e= and nk= words.
 * Then name=value or flag words for whatever else of marvin_fr_t is not zero. In a run: k=K+S[/G][@F] is a key K at unit F
 * (0), then every G units (1) going on by S; c=C@F,G*N is a clock C that goes on by 1 at unit F and then N times
 * every G units; "gopk" means the units with a key open a GOP. A line "fr + ..." holds words that did not fit.
 * Lines are not in the order of time (a run is written when it ends); reading back sorts them.
 */

#include "marvin_flightrec.h"
#include "marvin_retry.h"

#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LINE_MAX_CHARS 200      /* with the newline */
#define RUN_MIN 3
#define RUN_GROUPS 6            /* of clock steps in one run */
#define RUN_T_SLACK 0.249       /* s; with the rounding of the two ends this stays within 0.25 s */
#define RUN_MAX_S 10.0          /* a run is cut here, so that the text stays roughly in order */
#define RUN_LEN_SPREAD 0.4      /* lengths this far from the run's mean, as a part of it */
#define DELTAS_MAX 150          /* characters of a TIME CODE run's steps */

struct marvin_flightrec {
    int head, count;            /* head: the oldest */
    uint64_t added, dumped;
    marvin_fr_t e[MARVIN_FLIGHTREC_MAX];
};

/* the names; no default case, so that the compiler asks for one when the enum grows. NULL: no such value */
static const char *action_name(int v)
{
    switch ((marvin_retry_action_t)v) {
    case MARVIN_RETRY_ACT_NONE: return "none";
    case MARVIN_RETRY_ACT_REW: return "rew";
    case MARVIN_RETRY_ACT_PLAY: return "play";
    case MARVIN_RETRY_ACT_STOP: return "stop";
    case MARVIN_RETRY_ACT_SEARCH: return "search";
    case MARVIN_RETRY_ACT_PLAY_ON: return "play-on";
    case MARVIN_RETRY_ACT_SEARCH_FWD: return "search-fwd";
    case MARVIN_RETRY_ACT_FF: return "ff";
    case MARVIN_RETRY_ACT_PAUSE: return "pause";
    case MARVIN_RETRY_ACT_CUE: return "cue";
    }
    return NULL;
}

static const char *answer_name(int v)
{
    switch ((marvin_retry_cmd_result_t)v) {
    case MARVIN_RETRY_CMD_OK: return "done";
    case MARVIN_RETRY_CMD_REFUSED: return "refused";
    case MARVIN_RETRY_CMD_NO_ANSWER: return "timeout";
    }
    return NULL;
}

static const char *state_name(int v)
{
    switch ((marvin_retry_deck_state_t)v) {
    case MARVIN_RETRY_DECK_UNKNOWN: return "unknown";
    case MARVIN_RETRY_DECK_STOPPED: return "stopped";
    case MARVIN_RETRY_DECK_PLAYING: return "playing";
    case MARVIN_RETRY_DECK_BACK: return "back";
    case MARVIN_RETRY_DECK_FORWARD: return "forward";
    case MARVIN_RETRY_DECK_PAUSED: return "paused";
    }
    return NULL;
}

#define NAMES_MAX 32            /* more than any of the enums has */

marvin_flightrec_t *marvin_flightrec_new(void)
{
    return calloc(1, sizeof(marvin_flightrec_t));
}

void marvin_flightrec_free(marvin_flightrec_t *f)
{
    free(f);
}

void marvin_flightrec_add(marvin_flightrec_t *f, const marvin_fr_t *e)
{
    if (!f || !e) return;
    f->e[(f->head + f->count) % MARVIN_FLIGHTREC_MAX] = *e;
    if (f->count < MARVIN_FLIGHTREC_MAX) f->count++;
    else f->head = (f->head + 1) % MARVIN_FLIGHTREC_MAX;
    f->added++;
}

int marvin_flightrec_count(const marvin_flightrec_t *f)
{
    return f ? f->count : 0;
}

/* ---- writing ---- */

typedef struct {
    char s[LINE_MAX_CHARS + 1];
    int len, lines;
    marvin_flightrec_line_fn fn;
    void *user;
} out_t;

static void flush(out_t *o)
{
    if (!o->len) return;
    o->s[o->len++] = '\n';
    o->s[o->len] = 0;
    if (o->fn) o->fn(o->user, o->s);
    o->lines++;
    o->len = 0;
}

/* one word, on a continuation line when it does not fit */
__attribute__((format(printf, 2, 3)))
static void word(out_t *o, const char *fmt, ...)
{
    char w[LINE_MAX_CHARS];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(w, sizeof w, fmt, ap);
    va_end(ap);
    if (n < 0 || n >= (int)sizeof w - 8) return;
    if (o->len && o->len + 1 + n > LINE_MAX_CHARS - 1) {
        flush(o);
        o->len = snprintf(o->s, sizeof o->s, "fr +");
    }
    if (o->len) o->s[o->len++] = ' ';
    memcpy(o->s + o->len, w, (size_t)n);
    o->len += n;
}

/* the shortest text that reads back as v */
static const char *num(double v, char *s)
{
    for (int p = 15; p <= 17; p++) {
        snprintf(s, 32, "%.*g", p, v);
        if (strtod(s, NULL) == v) break;
    }
    return s;
}

static void flag(out_t *o, const char *name, int v)
{
    if (v == 1) word(o, "%s", name);
    else if (v) word(o, "%s=%d", name, v);
}

static void word_name(out_t *o, const char *name, int v)
{
    if (name) word(o, "%s", name);
    else word(o, "%d", v);
}

static int nonzero(double v)
{
    return v != 0 || signbit(v);
}

static void put_single(out_t *o, const marvin_fr_t *e)
{
    char t[32], u[32];
    /* which fields the positional words have covered */
    int has_a = 0, has_b = 0, has_key = 0, has_place = 0, has_fate = 0, has_hdv = 0;
    word(o, "fr");
    word(o, "%s", num(e->t, t));
    word(o, "%c", (char)e->kind);
    switch (e->kind) {
    case MARVIN_FR_COMMAND:
        word_name(o, action_name(e->a), e->a);
        if (e->b) word(o, "%x", (unsigned)e->b);
        has_a = has_b = 1;
        break;
    case MARVIN_FR_ANSWER:
        word_name(o, answer_name(e->a), e->a);
        has_a = 1;
        break;
    case MARVIN_FR_STATE:
        word_name(o, state_name(e->a), e->a);
        has_a = 1;
        break;
    case MARVIN_FR_TC:
        word(o, "%" PRId64, e->key);
        has_key = 1;
        break;
    case MARVIN_FR_PLACE:
        word(o, "%s", num(e->x, t));
        word(o, "%s", num(e->err, u));
        has_place = 1;
        break;
    case MARVIN_FR_UNIT:
        word(o, "1");
        if (e->fate == MARVIN_FR_TAPE || e->fate == MARVIN_FR_ASIDE || e->fate == MARVIN_FR_DROPPED || e->fate == MARVIN_FR_MERGED)
            word(o, "%c", (char)e->fate);
        else
            word(o, "#%d", (int)e->fate);
        word(o, "%s", e->hdv == 1 ? "hdv" : "dv");
        has_fate = 1;
        has_hdv = e->hdv == 0 || e->hdv == 1;
        break;
    default:
        break;
    }
    if (!has_a && e->a) word(o, "a=%d", e->a);
    if (!has_b && e->b) word(o, "b=%d", e->b);
    if (!has_fate && e->fate) word(o, "f=%d", (int)e->fate);
    if (!has_hdv) flag(o, "hdv", e->hdv);
    flag(o, "gop", e->opens_gop);
    flag(o, "dmg", e->damaged);
    flag(o, "lost", e->lost_before);
    if (has_key) {
        flag(o, "kv", e->key_valid);
    } else if (e->key_valid) {
        word(o, "k=%" PRId64, e->key);
        if (e->key_valid != 1) word(o, "kv=%d", e->key_valid);
    } else if (e->key) {
        word(o, "nk=%" PRId64, e->key);
    }
    if (e->clock_valid) {
        word(o, "c=%" PRId64, e->clock);
        if (e->clock_valid != 1) word(o, "cv=%d", e->clock_valid);
    } else if (e->clock) {
        word(o, "nc=%" PRId64, e->clock);
    }
    if (e->len) word(o, "l=%" PRIu32, e->len);
    if (e->print) word(o, "p=%08" PRIx32, e->print);
    if (!has_place && nonzero(e->x)) word(o, "x=%s", num(e->x, t));
    if (!has_place && nonzero(e->err)) word(o, "e=%s", num(e->err, t));
    flush(o);
}

/* ---- runs ---- */

/* entries of one kind being put together: the first, second and last of them, and the time steps that fit them all */
typedef struct {
    int n;
    const marvin_fr_t *first, *second, *last;
    double lo, hi;
} span_t;

typedef struct {
    span_t s;
    int first, period, keys;            /* keys: how many units had one; the first at `first`, then every `period` */
    int64_t k0, step;
    int gop_none, gop_all, gop_keys;    /* which ways of saying opens_gop still hold */
    int64_t clock;                      /* of the newest unit */
    int last_inc, groups;
    int inc_first, gap[RUN_GROUPS], times[RUN_GROUPS];
    uint64_t len_sum;
    uint32_t len_min, len_max;
} units_t;

typedef struct {
    span_t s;
    char d[DELTAS_MAX + 48];            /* the steps written out, but for the last one */
    int used;
    int64_t delta, times;               /* the last step and how often */
} codes_t;

/* Can e join the span's time? Narrows *lo, *hi. */
static int span_fits(const span_t *s, const marvin_fr_t *e, double *lo, double *hi)
{
    *lo = -HUGE_VAL;
    *hi = HUGE_VAL;
    if (!isfinite(e->t) || fabs(e->t) >= 1e9) return 0;
    if (!s->n) return 1;
    const double since = e->t - s->first->t, step = since / s->n;
    if (since > RUN_MAX_S || step < s->lo || step > s->hi) return 0;
    *lo = fmax(s->lo, (since - RUN_T_SLACK) / s->n);
    *hi = fmin(s->hi, (since + RUN_T_SLACK) / s->n);
    return 1;
}

static void span_take(span_t *s, const marvin_fr_t *e, double lo, double hi)
{
    if (!s->n) s->first = e;
    if (s->n == 1) s->second = e;
    s->last = e;
    s->lo = lo;
    s->hi = hi;
    s->n++;
}

static int plain_unit(const marvin_fr_t *e)
{
    return !(e->a & ~7) && !e->b && !e->lost_before && !nonzero(e->x) && !nonzero(e->err) && e->damaged >= 0 &&
           (e->hdv == 0 || e->hdv == 1) && (e->opens_gop == 0 || e->opens_gop == 1) &&
           (e->key_valid == 1 || (!e->key_valid && !e->key)) && (e->clock_valid == 1 || (!e->clock_valid && !e->clock)) &&
           (e->fate == MARVIN_FR_TAPE || e->fate == MARVIN_FR_ASIDE || e->fate == MARVIN_FR_DROPPED || e->fate == MARVIN_FR_MERGED);
}

/* Takes e into the run, if the run can still be given back. */
static int units_add(units_t *r, const marvin_fr_t *e)
{
    units_t c = *r;
    const int i = c.s.n;
    const marvin_fr_t *e0 = i ? c.s.first : e;
    double lo, hi;
    if (!plain_unit(e) || e->fate != e0->fate || e->hdv != e0->hdv || e->a != e0->a || e->damaged != e0->damaged ||
        e->clock_valid != e0->clock_valid ||
        !span_fits(&c.s, e, &lo, &hi))
        return 0;
    if (!i) c.gop_none = c.gop_all = c.gop_keys = 1;
    c.len_sum += e->len;
    if (!i || e->len < c.len_min) c.len_min = e->len;
    if (!i || e->len > c.len_max) c.len_max = e->len;
    const double mean = (double)c.len_sum / (i + 1);
    if (c.len_max > mean * (1 + RUN_LEN_SPREAD) || c.len_min < mean * (1 - RUN_LEN_SPREAD)) return 0;
    const int due = c.period > 0 && i == c.first + c.keys * c.period;
    if (e->key_valid) {
        if (!c.keys) {
            c.first = i;
            c.k0 = e->key;
        } else if (c.keys == 1) {
            c.period = i - c.first;
            c.step = (int64_t)((uint64_t)e->key - (uint64_t)c.k0);
        } else if (!due || (uint64_t)e->key != (uint64_t)c.k0 + (uint64_t)c.keys * (uint64_t)c.step) {
            return 0;
        }
        c.keys++;
    } else if (due) {
        return 0;
    }
    c.gop_none &= !e->opens_gop;
    c.gop_all &= e->opens_gop;
    c.gop_keys &= e->opens_gop == e->key_valid;
    if (!c.gop_none && !c.gop_all && !c.gop_keys) return 0;
    if (i && e->clock_valid && e->clock != c.clock) {
        if ((uint64_t)e->clock - (uint64_t)c.clock != 1) return 0;
        if (!c.inc_first) {
            c.inc_first = i;
        } else {
            const int gap = i - c.last_inc;
            if (c.groups && c.gap[c.groups - 1] == gap) {
                c.times[c.groups - 1]++;
            } else if (c.groups < RUN_GROUPS) {
                c.gap[c.groups] = gap;
                c.times[c.groups++] = 1;
            } else {
                return 0;
            }
        }
        c.last_inc = i;
    }
    c.clock = e->clock;
    span_take(&c.s, e, lo, hi);
    *r = c;
    return 1;
}

/* a TIME CODE or TRANSPORT STATE answer with nothing else in it */
static int plain_answer(const marvin_fr_t *e)
{
    return !e->b && !e->fate && !e->hdv && !e->opens_gop && !e->damaged && !e->lost_before && !e->clock_valid && !e->clock &&
           !e->len && !e->print && !nonzero(e->x) && !nonzero(e->err) && (e->kind == MARVIN_FR_TC ? !e->a : !e->key && !e->key_valid);
}

static int states_add(span_t *s, const marvin_fr_t *e)
{
    double lo, hi;
    if (!plain_answer(e) || (s->n && e->a != s->first->a) || !span_fits(s, e, &lo, &hi)) return 0;
    span_take(s, e, lo, hi);
    return 1;
}

static int put_delta(char *s, size_t cap, int64_t delta, int64_t times, int first)
{
    int n = snprintf(s, cap, "%s%" PRId64, first ? "" : ",", delta);
    if (times > 1) n += snprintf(s + n, cap - (size_t)n, "*%" PRId64, times);
    return n;
}

static int codes_add(codes_t *c, const marvin_fr_t *e)
{
    double lo, hi;
    if (!plain_answer(e) || (c->s.n && e->key_valid != c->s.first->key_valid) || !span_fits(&c->s, e, &lo, &hi)) return 0;
    if (c->s.n) {
        const int64_t delta = (int64_t)((uint64_t)e->key - (uint64_t)c->s.last->key);
        if (c->times && delta == c->delta) {
            c->times++;
        } else {
            if (c->used >= DELTAS_MAX) return 0;
            if (c->times)
                c->used += put_delta(c->d + c->used, sizeof c->d - (size_t)c->used, c->delta, c->times, !c->used);
            c->delta = delta;
            c->times = 1;
        }
    }
    span_take(&c->s, e, lo, hi);
    return 1;
}

/* "fr t0~t1 K n" with the ends inside the real ones, so that the run stays between its neighbours */
static void put_head(out_t *o, const span_t *s)
{
    char t[32], u[32];
    double a = ceil(s->first->t * 1e4) / 1e4, b = floor(s->last->t * 1e4) / 1e4;
    if (a < s->first->t || b > s->last->t || !(b - a > 1e-3)) {     /* rounding, or a very short run */
        a = s->first->t;
        b = s->last->t;
    }
    word(o, "fr");
    word(o, "%s~%s", num(a, t), num(b, u));
    word(o, "%c", (char)s->first->kind);
    word(o, "%d", s->n);
}

/* too short for a run: line by line; 1: that is what was done */
static int put_short(out_t *o, const span_t *s)
{
    if (s->n >= RUN_MIN) return 0;
    if (s->n) put_single(o, s->first);
    if (s->n > 1) put_single(o, s->second);
    return 1;
}

static void end_units(out_t *o, units_t *r)
{
    if (!put_short(o, &r->s)) {
        const marvin_fr_t *e0 = r->s.first;
        char w[160];
        put_head(o, &r->s);
        word(o, "%c", (char)e0->fate);
        word(o, "%s", e0->hdv ? "hdv" : "dv");
        if (r->keys) {
            int n = snprintf(w, sizeof w, "k=%" PRId64, r->k0);
            if (r->keys > 1) {
                n += snprintf(w + n, sizeof w - (size_t)n, "%+" PRId64, r->step);
                if (r->period != 1) n += snprintf(w + n, sizeof w - (size_t)n, "/%d", r->period);
            }
            if (r->first) snprintf(w + n, sizeof w - (size_t)n, "@%d", r->first);
            word(o, "%s", w);
        }
        if (e0->clock_valid) {
            int n = snprintf(w, sizeof w, "c=%" PRId64, e0->clock);
            if (r->inc_first) n += snprintf(w + n, sizeof w - (size_t)n, "@%d", r->inc_first);
            for (int g = 0; g < r->groups; g++) {
                n += snprintf(w + n, sizeof w - (size_t)n, ",%d", r->gap[g]);
                if (r->times[g] > 1) n += snprintf(w + n, sizeof w - (size_t)n, "*%d", r->times[g]);
            }
            word(o, "%s", w);
        }
        const uint32_t len = (uint32_t)((r->len_sum + (uint64_t)r->s.n / 2) / (uint64_t)r->s.n);
        if (len) word(o, "l=%" PRIu32, len);
        if (!r->gop_none) word(o, "%s", r->gop_all ? "gop" : "gopk");
        if (e0->a) word(o, "a=%d", e0->a);
        flag(o, "dmg", e0->damaged);
        flush(o);
    }
    memset(r, 0, sizeof *r);
}

static void end_states(out_t *o, span_t *s)
{
    if (!put_short(o, s)) {
        put_head(o, s);
        word_name(o, state_name(s->first->a), s->first->a);
        flush(o);
    }
    memset(s, 0, sizeof *s);
}

static void end_codes(out_t *o, codes_t *c)
{
    if (!put_short(o, &c->s)) {
        put_delta(c->d + c->used, sizeof c->d - (size_t)c->used, c->delta, c->times, !c->used);
        put_head(o, &c->s);
        word(o, "%" PRId64, c->s.first->key);
        word(o, "%s", c->d);
        flag(o, "kv", c->s.first->key_valid);
        flush(o);
    }
    memset(c, 0, sizeof *c);
}

int marvin_flightrec_dump(marvin_flightrec_t *f, double now, marvin_flightrec_line_fn line, void *user)
{
    if (!f || !line) return 0;
    out_t o = { .fn = line, .user = user };
    units_t units = { 0 };
    span_t states = { 0 };
    codes_t codes = { 0 };
    const uint64_t oldest = f->added - (uint64_t)f->count;
    for (int i = f->dumped > oldest ? (int)(f->dumped - oldest) : 0; i < f->count; i++) {
        const marvin_fr_t *e = &f->e[(f->head + i) % MARVIN_FLIGHTREC_MAX];
        if (e->t < now - MARVIN_FLIGHTREC_S) continue;
        switch (e->kind) {
        case MARVIN_FR_UNIT:
            if (units_add(&units, e)) break;
            end_units(&o, &units);
            if (!units_add(&units, e)) put_single(&o, e);
            break;
        case MARVIN_FR_STATE:
            if (states_add(&states, e)) break;
            end_states(&o, &states);
            if (!states_add(&states, e)) put_single(&o, e);
            break;
        case MARVIN_FR_TC:
            if (codes_add(&codes, e)) break;
            end_codes(&o, &codes);
            if (!codes_add(&codes, e)) put_single(&o, e);
            break;
        case MARVIN_FR_RESET:
            end_units(&o, &units);
            put_single(&o, e);
            break;
        default:
            put_single(&o, e);
            break;
        }
    }
    end_units(&o, &units);
    end_states(&o, &states);
    end_codes(&o, &codes);
    f->dumped = f->added;
    return o.lines;
}

/* ---- reading back ---- */

/* one line's entry, with its continuation lines */
typedef struct {
    int have, n;
    double t0, t1;
    marvin_fr_t e;
    int has_k, kv, has_c, cv;
    char k[LINE_MAX_CHARS], c[LINE_MAX_CHARS], d[LINE_MAX_CHARS];   /* d: a TIME CODE run's steps */
} entry_t;

static int get_i64(const char **s, int base, int64_t *v)
{
    char *end;
    if (!**s || **s == ' ') return 0;
    if (base == 16) *v = (int64_t)strtoull(*s, &end, 16);
    else *v = strtoll(*s, &end, 10);
    if (end == *s) return 0;
    *s = end;
    return 1;
}

static int get_int(const char *s, int base, int *v)
{
    int64_t x;
    if (!get_i64(&s, base, &x) || *s || x < INT32_MIN || x > (int64_t)UINT32_MAX) return 0;
    *v = (int)(uint32_t)x;
    return 1;
}

static int get_num(const char *s, double *v)
{
    char *end;
    *v = strtod(s, &end);
    return end != s && !*end;
}

static int lookup(const char *s, const char *(*name)(int), int *v)
{
    for (int i = 0; i < NAMES_MAX; i++)
        if (name(i) && !strcmp(s, name(i))) {
            *v = i;
            return 1;
        }
    return get_int(s, 10, v);
}

/* a name=value or flag word */
static int named(entry_t *p, const char *w)
{
    static const char *const FLAGS[] = { "hdv", "gop", "dmg", "lost" };
    int *const flags[] = { &p->e.hdv, &p->e.opens_gop, &p->e.damaged, &p->e.lost_before };
    const char *v = strchr(w, '=');
    const size_t n = v ? (size_t)(v - w) : strlen(w);
#define IS(name) (n == strlen(name) && !strncmp(w, name, n))
    for (int i = 0; i < 4; i++)
        if (IS(FLAGS[i])) {
            if (!v) *flags[i] = 1;
            else return get_int(v + 1, 10, flags[i]);
            return 1;
        }
    if (IS("gopk") && !v) {
        p->e.opens_gop = -1;            /* as the keys */
        return 1;
    }
    if (IS("kv") && !v) { p->kv = 1; return 1; }
    if (!v || !*++v) return 0;
    if (IS("a")) return get_int(v, 10, &p->e.a);
    if (IS("b")) return get_int(v, 10, &p->e.b);
    if (IS("f")) {
        int x;
        if (!get_int(v, 10, &x)) return 0;
        p->e.fate = (marvin_fr_fate_t)x;
        return 1;
    }
    if (IS("k")) { p->has_k = 1; strcpy(p->k, v); return 1; }
    if (IS("c")) { p->has_c = 1; strcpy(p->c, v); return 1; }
    if (IS("kv")) return get_int(v, 10, &p->kv);
    if (IS("cv")) return get_int(v, 10, &p->cv);
    if (IS("nk")) return get_i64(&v, 10, &p->e.key) && !*v;
    if (IS("nc")) return get_i64(&v, 10, &p->e.clock) && !*v;
    if (IS("l") || IS("p")) {
        int64_t x;
        const int hex = IS("p");
        if (!get_i64(&v, hex ? 16 : 10, &x) || *v || x < 0 || x > (int64_t)UINT32_MAX) return 0;
        if (hex) p->e.print = (uint32_t)x;
        else p->e.len = (uint32_t)x;
        return 1;
    }
    if (IS("x")) return get_num(v, &p->e.x);
    if (IS("e")) return get_num(v, &p->e.err);
#undef IS
    return 0;
}

static char *next_word(char **s)
{
    char *w = *s;
    while (*w == ' ') w++;
    if (!*w) return NULL;
    char *end = w;
    while (*end && *end != ' ') end++;
    if (*end) *end++ = 0;
    *s = end;
    return w;
}

/* the line after "fr " up to its named words */
static int head_words(entry_t *p, char **s)
{
    char *w = next_word(s), *end;
    if (!w) return 0;
    p->t0 = p->t1 = strtod(w, &end);
    if (end == w) return 0;
    const int run = *end == '~';
    if (run ? !get_num(end + 1, &p->t1) : *end != 0) return 0;
    w = next_word(s);
    if (!w || w[1] || !strchr("CASTNUPRFLVG", w[0])) return 0;
    p->e.kind = (marvin_fr_kind_t)w[0];
    if (run && !strchr("UST", (char)p->e.kind)) return 0;
    if (run || p->e.kind == MARVIN_FR_UNIT)
        if (!(w = next_word(s)) || !get_int(w, 10, &p->n) || p->n < 1 || p->n > MARVIN_FLIGHTREC_MAX || (p->n > 1) != run) return 0;
    switch (p->e.kind) {
    case MARVIN_FR_COMMAND:
        if (!(w = next_word(s)) || !lookup(w, action_name, &p->e.a)) return 0;
        {
            char *rest = *s;
            w = next_word(&rest);
            if (w && !strchr(w, '=') && get_int(w, 16, &p->e.b)) *s = rest;   /* else a named word */
            else if (w) {
                if (!named(p, w)) return 0;
                *s = rest;
            }
        }
        return 1;
    case MARVIN_FR_ANSWER:
        return (w = next_word(s)) && lookup(w, answer_name, &p->e.a);
    case MARVIN_FR_STATE:
        return (w = next_word(s)) && lookup(w, state_name, &p->e.a);
    case MARVIN_FR_TC: {
        const char *v = next_word(s);
        if (!v || !get_i64(&v, 10, &p->e.key) || *v) return 0;
        if (!run) return 1;
        if (!(w = next_word(s))) return 0;
        strcpy(p->d, w);
        return 1;
    }
    case MARVIN_FR_PLACE:
        if (!(w = next_word(s)) || !get_num(w, &p->e.x)) return 0;
        return (w = next_word(s)) && get_num(w, &p->e.err);
    case MARVIN_FR_UNIT:
        if (!(w = next_word(s))) return 0;
        if (w[0] == '#') {
            int x;
            if (!get_int(w + 1, 10, &x)) return 0;
            p->e.fate = (marvin_fr_fate_t)x;
        } else if (!w[1] && strchr("tadm", w[0])) {
            p->e.fate = (marvin_fr_fate_t)w[0];
        } else {
            return 0;
        }
        if (!(w = next_word(s)) || (strcmp(w, "dv") && strcmp(w, "hdv"))) return 0;
        p->e.hdv = w[0] == 'h';
        return 1;
    default:
        return 1;
    }
}

/* Puts the entry out (n units). -1: its key or clock makes no sense. */
static int emit(entry_t *p, marvin_fr_t *out, int max, int *count)
{
    if (!p->have) return 0;
    p->have = 0;
    int64_t k0 = 0, step = 0, clock = 0;
    int first = 0, period = 0;
    if (p->has_k) {
        const char *s = p->k;
        if (!get_i64(&s, 10, &k0)) return -1;
        if (*s == '+' || *s == '-') {
            if (!get_i64(&s, 10, &step)) return -1;
            period = 1;
            if (*s == '/') {
                int64_t g;
                s++;
                if (!get_i64(&s, 10, &g) || g < 1 || g > MARVIN_FLIGHTREC_MAX) return -1;
                period = (int)g;
            }
        }
        if (*s == '@') {
            int64_t f;
            s++;
            if (!get_i64(&s, 10, &f) || f < 0 || f >= p->n) return -1;
            first = (int)f;
        }
        if (*s) return -1;
    }
    /* the clock's steps: where the next one is, how far apart, how many more that far */
    const char *c = p->c;
    int64_t next = -1, gap = 0, times = 0;
    if (p->has_c) {
        if (!get_i64(&c, 10, &clock)) return -1;
        if (*c == '@') {
            c++;
            if (!get_i64(&c, 10, &next) || next < 1) return -1;
        }
    }
    const int gop = p->e.opens_gop;
    const char *d = p->d;
    int64_t delta = 0, more = 0, code = p->e.key;
    for (int i = 0; i < p->n; i++) {
        marvin_fr_t e = p->e;
        e.t = p->n > 1 ? p->t0 + (p->t1 - p->t0) * i / (p->n - 1) : p->t0;
        const int keyed = p->has_k && (i == first || (period && i > first && (i - first) % period == 0));
        if (keyed) {
            e.key_valid = p->kv ? p->kv : 1;
            e.key = (int64_t)((uint64_t)k0 + (uint64_t)(period ? (i - first) / period : 0) * (uint64_t)step);
        } else if (!p->has_k && p->kv) {
            e.key_valid = p->kv;
        }
        if (gop == -1) e.opens_gop = keyed;
        if (p->e.kind == MARVIN_FR_TC && p->n > 1) {
            if (i) {
                if (!more) {
                    if (d != p->d && *d++ != ',') return -1;
                    if (!get_i64(&d, 10, &delta)) return -1;
                    more = 1;
                    if (*d == '*') {
                        d++;
                        if (!get_i64(&d, 10, &more) || more < 1) return -1;
                    }
                }
                more--;
                code = (int64_t)((uint64_t)code + (uint64_t)delta);
            }
            e.key = code;
            e.key_valid = p->kv;
        }
        if (i == next) {
            clock = (int64_t)((uint64_t)clock + 1);
            if (!times && *c == ',') {
                c++;
                if (!get_i64(&c, 10, &gap) || gap < 1 || gap > MARVIN_FLIGHTREC_MAX) return -1;
                times = 1;
                if (*c == '*') {
                    c++;
                    if (!get_i64(&c, 10, &times) || times < 1) return -1;
                }
            }
            if (times) {
                times--;
                next += gap;
            } else {
                next = -1;
            }
        }
        if (p->has_c) {
            e.clock_valid = p->cv ? p->cv : 1;
            e.clock = clock;
        }
        if (*count < max) out[(*count)++] = e;
    }
    return (p->has_c && (*c || times)) || *d || more ? -1 : 0;
}

/* "fr " as a word of its own, with a time or "+" after it */
static const char *find_fr(const char *line, const char *end)
{
    for (const char *s = line; end - s > 3; s++)
        if (!memcmp(s, "fr ", 3) && (s == line || s[-1] == ' ' || s[-1] == '\t') &&
            ((s[3] >= '0' && s[3] <= '9') || s[3] == '-' || s[3] == '+'))
            return s;
    return NULL;
}

/* by time, entries of the same time staying as they are */
static void sort_by_time(marvin_fr_t *e, int n)
{
    marvin_fr_t *tmp = n > 1 ? malloc((size_t)n * sizeof *e) : NULL;
    if (!tmp) return;
    marvin_fr_t *from = e, *to = tmp;
    for (int w = 1; w < n; w *= 2) {
        for (int lo = 0; lo < n; lo += 2 * w) {
            const int mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n;
            for (int i = lo, j = mid, k = lo; k < hi; k++)
                to[k] = j >= hi || (i < mid && !(from[j].t < from[i].t)) ? from[i++] : from[j++];
        }
        marvin_fr_t *swap = from;
        from = to;
        to = swap;
    }
    if (from != e) memcpy(e, from, (size_t)n * sizeof *e);
    free(tmp);
}

int marvin_flightrec_parse(const char *text, marvin_fr_t *out, int max)
{
    if (!text || !out || max < 0) return 0;
    entry_t p = { 0 };
    int count = 0;
    while (*text) {
        const char *eol = strchr(text, '\n');
        const char *end = eol ? eol : text + strlen(text);
        const char *fr = find_fr(text, end);
        text = eol ? eol + 1 : end;
        if (!fr) continue;
        while (end > fr && (end[-1] == '\r' || end[-1] == ' ')) end--;
        char buf[LINE_MAX_CHARS + 1], *s = buf;
        const size_t n = (size_t)(end - fr) - 3 < sizeof buf ? (size_t)(end - fr) - 3 : sizeof buf;
        if (n >= sizeof buf) return -1;
        memcpy(buf, fr + 3, n);
        buf[n] = 0;
        if (buf[0] == '+') {
            if (!p.have || (buf[1] && buf[1] != ' ')) return -1;
            s++;
        } else {
            if (emit(&p, out, max, &count) < 0) return -1;
            memset(&p, 0, sizeof p);
            p.n = 1;
            if (!head_words(&p, &s)) return -1;
            p.have = 1;
        }
        for (char *w; (w = next_word(&s)) != NULL; )
            if (!named(&p, w)) return -1;
    }
    if (emit(&p, out, max, &count) < 0) return -1;
    sort_by_time(out, count);
    return count;
}
