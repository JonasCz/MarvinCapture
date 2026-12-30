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

/* Retry of bad tape sections: the debug log and its totals. */

#include "marvin_retry_priv.h"

#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
void rt_rlog(const marvin_retry_t *r, const char *fmt, ...)
{
    if (!r->log)
        return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n >= LINE_MAX_CHARS)        /* a line of the log stays a line */
        snprintf(buf + LINE_MAX_CHARS - 5, 5, "...\n");
    r->log(r->log_user, buf);
}

void rt_surprise_note(marvin_retry_t *r, const char *fmt, const char *what)
{
    int i = 0;
    while (i < SURPRISE_KINDS - 1 && r->tl.surprise[i].fmt && r->tl.surprise[i].fmt != fmt)
        i++;
    if (!r->tl.surprise[i].fmt) {
        r->tl.surprise[i].fmt = fmt;
        snprintf(r->tl.surprise[i].first, sizeof(r->tl.surprise[i].first), "%s", what);
    }
    r->tl.surprise[i].n++;
}

/* ---- tries: how many winds it took to get to a place, and what was wrong with those that did not do --------------------------- */

/* A wind to the place looked for goes out (planned). */
void rt_try_begin(marvin_retry_t *r, double now, int way)
{
    tally_t *q = &r->tl;
    const int i = q->tries_n++;
    if (i >= TRIES_MAX)
        return;
    q->tries[i].way = way;
    q->tries[i].kind = NULL;
    q->tries[i].why[0] = 0;
    q->tries[i].t = now;
}

/* Why the running wind does not do; the first reason stays. kind: a string constant. */
void rt_try_why(marvin_retry_t *r, const char *kind, const char *why)
{
    tally_t *q = &r->tl;
    const int i = q->tries_n - 1;
    if (i < 0 || i >= TRIES_MAX || q->tries[i].kind)
        return;
    q->tries[i].kind = kind;
    snprintf(q->tries[i].why, sizeof(q->tries[i].why), "%s", why);
}

/* The place is found (given_up NULL), or not looked for any more. When it took more than one wind: a line for each. */
void rt_try_end(marvin_retry_t *r, double now, const char *given_up)
{
    tally_t *q = &r->tl;
    const int all = q->tries_n, n = all < TRIES_MAX ? all : TRIES_MAX, bad = given_up ? n : all > n ? n : n - 1;
    q->tries_n = 0;
    if (!all)
        return;
    if (given_up) {
        q->not_found++;
    } else {
        q->found++;
        q->found_first += all == 1;
    }
    q->more_winds += (unsigned)all - 1;
    if (all > 1 || given_up)
        rt_rlog(r, "retry: tries: %s after %d wind(s), %.1f s%s%s\n", given_up ? "place not found" : "place found", all, now - q->tries[0].t,
                given_up ? ": " : "", given_up ? given_up : "");
    for (int i = 0; i < n; i++) {
        const double s = (i + 1 < n ? q->tries[i + 1].t : now) - q->tries[i].t;
        const char *kind = q->tries[i].kind ? q->tries[i].kind : given_up ? given_up : "no reason noted", *why = q->tries[i].kind ? q->tries[i].why : kind;
        char name[16];
        if (all > 1 || given_up)
            rt_rlog(r, "retry: tries: %d. %s, %.1f s: %s\n", i + 1, rt_way_name(q->tries[i].way, name, sizeof(name)), s, i < bad ? why : "found");
        if (i >= bad)
            continue;
        q->more_s += s;
        int k = 0;
        while (k < SURPRISE_KINDS - 1 && q->failed_try[k].kind && q->failed_try[k].kind != kind)
            k++;
        if (!q->failed_try[k].kind) {
            q->failed_try[k].kind = kind;
            snprintf(q->failed_try[k].first, sizeof(q->failed_try[k].first), "%s", why);
        }
        q->failed_try[k].n++;
        q->failed_try[k].s += s;
    }
}

static void totals_tries(const marvin_retry_t *r)
{
    const tally_t *q = &r->tl;
    rt_rlog(r, "retry: tries: %u place(s) found, %u of them by the first wind; %u not found; %u more wind(s), %.1f s spent on those that did not do; "
               "%u landing(s) not where the model had them\n", q->found, q->found_first, q->not_found, q->more_winds, q->more_s, q->model_off);
    for (int i = 0; i < SURPRISE_KINDS && q->failed_try[i].kind; i++)
        rt_rlog(r, "retry: tries: %u wind(s), %.1f s lost: like \"%s\"\n", q->failed_try[i].n, q->failed_try[i].s, q->failed_try[i].first);
}

/* What was learned about the deck (one line for each way of winding), what surprised, what was done instead, and the time. */
static void totals_model(const marvin_retry_t *r)
{
    const tally_t *q = &r->tl;
    for (int w = 0; w < MARVIN_DM_WAYS; w++) {
        const marvin_dm_way_t *d = &r->dm.l.way[w];
        if (!d->ok && !d->v.n && !d->pairs && !d->miss.n)
            continue;
        char name[16], line[320];
        size_t o = 0;
        const marvin_dm_est_t *const est[] = { &d->v, &d->start, &d->run_on, &d->play, &d->miss };
        static const char *const what[] = { "speed (x)", "starts after (s)", "runs on (s)", "picture after (s)", "lands off (s)" };
        line[0] = 0;
        for (int i = 0; i < 5 && o < sizeof(line); i++)
            if (est[i]->n)
                o += (size_t)snprintf(line + o, sizeof(line) - o, ", %s %.1f (spread %.1f, n %d)", what[i], est[i]->mean, est[i]->spread,
                                      est[i]->n);
        rt_rlog(r, "retry: learned: %s: %s%s\n", rt_way_name(w, name, sizeof(name)), d->ok < 0 ? "does not work" : d->ok ? "works" : "tried", line);
    }
    const marvin_dm_est_t *const rest[] = { &r->dm.l.tc_lag, &r->dm.l.slow_move, &r->dm.l.back_move };
    static const char *const what[] = { "TIME CODE is late by (s)", "slow play begins after (s of tape)", "normal speed is back after (s of tape)" };
    for (int i = 0; i < 3; i++)
        if (rest[i]->n)
            rt_rlog(r, "retry: learned: %s %.1f (spread %.1f, n %d)\n", what[i], rest[i]->mean, rest[i]->spread, rest[i]->n);
    for (int i = 0; i < SURPRISE_KINDS && q->surprise[i].fmt; i++)
        rt_rlog(r, "retry: surprises: %u of the kind \"%s\"\n", q->surprise[i].n, q->surprise[i].first);
    static const char *const fb[FB_N] = { "STOP", "PAUSE", "way of winding given up", "wind again", "wound forward after an early landing",
                                          "slow play stopped after a minute", "section given up", "waited for tape that goes on" };
    char line[320];
    size_t o = 0;
    line[0] = 0;
    for (int i = 0; i < FB_N && o < sizeof(line); i++)
        if (q->fallbacks[i])
            o += (size_t)snprintf(line + o, sizeof(line) - o, "%s%s %u", o ? ", " : "", fb[i], q->fallbacks[i]);
    rt_rlog(r, "retry: fallbacks used: %s\n", o ? line : "none");
    double real = 0;
    for (int i = 0; i < LAPS; i++)
        real += q->lap[i];
    rt_rlog(r, "retry: the retries were estimated at %.0f s and took %.0f s\n", q->est_s, real);
}

/* ---- for the log --------------------------------------------------------- */

void rt_lap(marvin_retry_t *r, double now)
{
    tally_t *q = &r->tl;
    int i = r->phase == MARVIN_RETRY_REWINDING ? LAP_WIND : r->phase == MARVIN_RETRY_SEEKING ? LAP_SEEK
          : r->phase == MARVIN_RETRY_REREADING ? (r->coast ? LAP_SPEED : LAP_READ)
          : r->phase == MARVIN_RETRY_HOLDING && r->settling ? LAP_SPEED : -1;
    if (i >= 0 && q->lap_t > 0 && now > q->lap_t)
        q->lap[i] += now - q->lap_t;
    q->lap_t = now;
}

/* "31.3 s (winding 1.8, finding it 22.2, reading 3.5)" */
static const char *laps_text(const marvin_retry_t *r, const double from[LAPS], char *out, size_t cap)
{
    static const char *const name[LAPS] = { "winding", "finding it", "reading", "back to the tape's speed" };
    double d[LAPS], all = 0;
    for (int i = 0; i < LAPS; i++)
        all += d[i] = r->tl.lap[i] - from[i];
    size_t o = (size_t)snprintf(out, cap, "%.1f s (", all);
    int any = 0;
    for (int i = 0; i < LAPS && o < cap; i++)
        if (d[i] >= 0.05)
            o += (size_t)snprintf(out + o, cap - o, "%s%s %.1f", any++ ? ", " : "", name[i], d[i]);
    if (o < cap)
        snprintf(out + o, cap - o, any ? ")" : "-)");
    return out;
}

/* The damage in the section that asks for a re-read. */
damage_t rt_damage_now(const marvin_retry_t *r)
{
    damage_t d;
    memset(&d, 0, sizeof(d));
    for (int i = r->sec_start < 0 ? 0 : r->sec_start; i <= r->sec_end && i < r->n; i++) {
        const slot_t *s = r->s[i];
        if (!rt_slot_bad(r, s) || rt_tail_bad(r, s))
            continue;
        d.slots++;
        d.holes += s->hole != 0;
        d.pics += (unsigned)s->damaged;
        if (!s->map || !s->n)
            continue;
        for (size_t b = 0; b < s->u[0].len / DV_BLOCK_SIZE; b++) {
            if (s->map[b] <= DV_BLOCK_SUSPECT)
                continue;
            if (b % DV_SEQ_BLOCKS >= 6 && (b % DV_SEQ_BLOCKS - 6) % 16 == 0) {
                d.sound++;
            } else {
                d.video++;
                d.track[b / DV_SEQ_BLOCKS & 1]++;
            }
        }
    }
    return d;
}

/* "damaged blocks: video 1200 -> 30, sound 8 -> 0"; what there was none of is left out. */
static const char *damage_text(const marvin_retry_t *r, const damage_t *a, const damage_t *b, char *out, size_t cap)
{
    size_t o = (size_t)(r->hdv ? snprintf(out, cap, "damaged pictures %llu -> %llu", a->pics, b->pics)
                               : snprintf(out, cap, "damaged blocks: video %llu -> %llu", a->video, b->video));
    if (o < cap && (a->sound || b->sound))
        o += (size_t)snprintf(out + o, cap - o, ", sound %llu -> %llu", a->sound, b->sound);
    if (o < cap && (a->holes || b->holes))
        snprintf(out + o, cap - o, ", places with frames missing %u -> %u", a->holes, b->holes);
    return out;
}

/* ", 1.67 % of the blocks" (DV) */
static const char *share_text(double bad, double blocks, char *out, size_t cap)
{
    if (blocks > 0)
        snprintf(out, cap, ", %.2f %% of the blocks", 100 * bad / blocks);
    else
        out[0] = 0;
    return out;
}

/* A slot's place: its timecode (DV), or its tape position. */
const char *rt_place_text(const marvin_retry_t *r, const slot_t *s, char *out, size_t cap)
{
    if (r->hdv || !s->key_valid) {
        snprintf(out, cap, "%.1f s", s->pos);
    } else {
        long long k = (long long)s->key, f = (long long)rt_key_rate(r);
        snprintf(out, cap, "%02lld:%02lld:%02lld:%02lld", k / f / 3600, k / f / 60 % 60, k / f % 60, k % f);
    }
    return out;
}

/* Where the section is still bad: runs (half a second of good tape ends one), with the bad slots in each. */
const char *rt_where_text(const marvin_retry_t *r, char *out, size_t cap)
{
    size_t o = 0;
    int runs = 0, more = 0;
    out[0] = 0;
    for (int i = r->sec_start < 0 ? 0 : r->sec_start; i <= r->sec_end && i < r->n; i++) {
        if (!rt_slot_bad(r, r->s[i]))
            continue;
        int last = i, k = i + 1, n = 1;
        for (; k <= r->sec_end && k < r->n && r->s[k]->pos - r->s[last]->pos <= 0.5 + r->s[last]->dur; k++)
            if (rt_slot_bad(r, r->s[k])) {
                last = k;
                n++;
            }
        if (++runs > 8) {
            more++;
        } else if (o < cap) {
            char a[48], b[48];
            o += (size_t)snprintf(out + o, cap - o, "%s%s-%s (%d)", o ? ", " : "", rt_place_text(r, r->s[i], a, sizeof(a)),
                                  rt_place_text(r, r->s[last], b, sizeof(b)), n);
        }
        i = last;
    }
    if (more && o < cap)
        snprintf(out + o, cap - o, " and %d more places", more);
    return out;
}

static const char *way_of_reading(int way)
{
    return way < MARVIN_RETRY_SLOW_MODES ? marvin_slowtry_name(0x37 - (unsigned)way)
         : way == MARVIN_RETRY_SLOW_MODES ? "slow" : "normal speed";
}

/* An attempt (or the join pass) is over. */
void rt_attempt_log(marvin_retry_t *r)
{
    tally_t *q = &r->tl;
    const damage_t d = rt_damage_now(r);
    char laps[160], dmg[240], name[64], share[48];
    if (r->join_pass)
        snprintf(name, sizeof(name), "the tape after section %llu", (unsigned long long)r->st.sections);
    else
        snprintf(name, sizeof(name), "section %llu attempt %d/%d", (unsigned long long)r->st.sections, r->attempt,
                 rt_attempts_max(r));
    double s = 0;
    for (int i = 0; i < LAPS; i++)
        s += q->lap[i] - q->lap0[i];
    rt_rlog(r, "retry: %s (%s): %u mended, %u bad left; %s; read %u %s, %u damaged%s; %s\n", name,
         way_of_reading(q->way), r->mended_now, d.slots, damage_text(r, &q->before, &d, dmg, sizeof(dmg)), q->read_n,
         r->hdv ? "GOP(s)" : "frame(s)", q->read_bad, share_text(r->rd_bad, r->rd_blocks, share, sizeof(share)),
         laps_text(r, q->lap0, laps, sizeof(laps)));
    q->by_way[q->way].n++;
    q->by_way[q->way].read += q->read_n;
    q->by_way[q->way].bad += q->read_bad;
    q->by_way[q->way].mended += r->mended_now;
    q->by_way[q->way].blocks += r->rd_blocks;
    q->by_way[q->way].bad_blocks += r->rd_bad;
    q->by_way[q->way].s += s;
    if (!r->join_pass && r->attempt > 0)
        q->by_attempt[r->attempt > 4 ? 3 : r->attempt - 1] += r->mended_now;
}

/* A section gets no more attempts; how: "all mended", ... */
void rt_section_log(marvin_retry_t *r, const char *how)
{
    tally_t *q = &r->tl;
    if (r->join_pass) {
        rt_rlog(r, "retry: the tape after section %llu: %s\n", (unsigned long long)r->st.sections, how);
        return;
    }
    const damage_t d = rt_damage_now(r);
    char laps[160], dmg[240], where[120], sums[460] = "";
    q->bad_left += d.slots;
    rt_where_text(r, where, sizeof(where));
    /* (after one attempt its own line says the rest) */
    if (r->attempt > 1 || r->st.rewinds - q->winds0 > 1)
        snprintf(sums, sizeof(sums), "; %s; %llu wind(s) back, %s", damage_text(r, &q->first, &d, dmg, sizeof(dmg)),
                 (unsigned long long)r->st.rewinds - q->winds0, laps_text(r, q->sec_lap0, laps, sizeof(laps)));
    rt_rlog(r, "retry: section %llu: %s after %d attempt(s), %u of %u bad left%s%s%s\n", (unsigned long long)r->st.sections,
         how, r->attempt, d.slots, q->first.slots, sums, where[0] ? "; still bad: " : "", where);
}

void marvin_retry_log_totals(const marvin_retry_t *r)
{
    if (!r || !r->st.sections)
        return;
    totals_model(r);
    totals_tries(r);
    const tally_t *q = &r->tl;
    static const double zero[LAPS];
    char laps[160], share[48];
    rt_rlog(r, "retry: in all: %llu section(s): %llu mended, %llu partly, %llu unchanged; %llu bad %s at first, %llu left; "
             "mended by attempt 1: %llu, 2: %llu, 3: %llu, later: %llu\n", (unsigned long long)r->st.sections,
         (unsigned long long)r->st.sections_fixed, (unsigned long long)r->st.sections_partly,
         (unsigned long long)r->st.sections_failed, q->bad_first, r->hdv ? "GOP(s)" : "frame(s)", q->bad_left,
         q->by_attempt[0], q->by_attempt[1], q->by_attempt[2], q->by_attempt[3]);
    rt_rlog(r, "retry: in all: %llu wind(s) back (%llu by reverse search), %s; %u landing(s), off by %+.1f s on average, "
             "%.1f s without the sign, %.1f s at most, %u too late\n", (unsigned long long)r->st.rewinds,
         (unsigned long long)r->st.searches, laps_text(r, zero, laps, sizeof(laps)), q->landings,
         q->landings ? q->land_err / q->landings : 0.0, q->landings ? q->land_abs / q->landings : 0.0, q->land_max,
         q->late);
    for (int i = 0; i < MARVIN_RETRY_SLOW_MODES + 2; i++)
        if (q->by_way[i].n)
            rt_rlog(r, "retry: in all: %s: %u re-read(s), %.1f s; read %llu %s, %llu damaged%s; %llu mended\n", way_of_reading(i), q->by_way[i].n, q->by_way[i].s, q->by_way[i].read,
                 r->hdv ? "GOP(s)" : "frame(s)", q->by_way[i].bad,
                 share_text(q->by_way[i].bad_blocks, q->by_way[i].blocks, share, sizeof(share)),
                 q->by_way[i].mended);
}

/* The section needs no more reading, or gets none: the way to the end of what is held begins, from tape position `from` (< 0: not known). */
void rt_return_begin(marvin_retry_t *r, double now, double from)
{
    if (r->ret_t > 0)
        return;     /* (another way there) */
    r->ret_t = now;
    r->ret_from = from;
    r->ret_winds = 0;
}

/* ... and is over: the deck plays there. */
void rt_return_log(marvin_retry_t *r, double now)
{
    if (r->ret_t <= 0)
        return;
    char from[40] = "", how[120] = "played", w[16];
    if (r->ret_from >= 0)
        snprintf(from, sizeof(from), " from %.1f s", r->ret_from);
    if (r->ret_winds)
        snprintf(how, sizeof(how), "%d wind(s), by %s, landed %.1f s %s it", r->ret_winds, rt_way_name(r->ret_way, w, sizeof(w)),
                 fabs(r->pos - r->ret_land), r->ret_land <= r->pos ? "before" : "after");
    rt_rlog(r, "retry: at the end of what is held, %.1f s of tape,%s in %.1f s: %s\n", r->pos, from, now - r->ret_t, how);
    r->ret_t = 0;
}

/* A landing measured, for the totals (err as in learn_spread()). */
void rt_landing_note(marvin_retry_t *r, double err, int late)
{
    tally_t *q = &r->tl;
    q->landings++;
    q->late += late != 0;
    q->land_err += err;
    q->land_abs += fabs(err);
    if (fabs(err) > q->land_max)
        q->land_max = fabs(err);
}

/* A section nothing could be done for (the join pass is not one of the sections counted). why: given up with an
 * attempt under way, for that reason; NULL: the attempts are over. */
void rt_count_failed(marvin_retry_t *r, const char *why)
{
    if (!r->join_pass)
        r->st.sections_failed++;
    if (why) {
        char how[240];
        snprintf(how, sizeof(how), "given up (%s)", why);
        rt_section_log(r, how);
    }
}

void rt_sound_log(marvin_retry_t *r)
{
    sound_t *q = r->snd;
    char d[96];
    size_t o = 0;
    d[0] = 0;
    for (int c = 0; c < 4; c++)
        if (q->delay_known[c] && o < sizeof(d))
            o += (size_t)snprintf(d + o, sizeof(d) - o, "%s%d: %d", o ? ", " : "", c + 1, q->delay[c]);
    rt_rlog(r, "retry: the slow read's sound is late (samples, by channel): %s; damaged sound (frames x channels or "
             "pairs): %u mended, %u kept as it was%s%s%s\n", o ? d : "not measured", q->fixed, q->kept,
             q->kept && q->why ? " (" : "", q->kept && q->why ? q->why : "", q->kept && q->why ? ")" : "");
    memset(q->delay_known, 0, sizeof(q->delay_known));
    q->fixed = q->kept = 0;
    q->why = NULL;
}
