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

/* Retry of bad tape sections: sections and attempts, edges of recordings, scene changes. */

#include "marvin_retry_priv.h"


/* How much clean tape after the last bad place is waited for before going back: as set, or the plan's (hold_plan()). */
double rt_join_gap(const marvin_retry_t *r)
{
    if (r->cfg.join_s > 0)
        return r->cfg.join_s;
    return r->join > 0 ? r->join : JOIN_MIN_S;
}

/* The longest section held: as set, or automatic (a whole tape with the temporary file; the
 * RAM limit without one). */
static double window_eff(const marvin_retry_t *r)
{
    int ram = r->cfg.storage == MARVIN_RETRY_STORE_RAM || r->spool_failed || r->spool_behind;
    double w = r->cfg.window_s > 0 ? r->cfg.window_s : ram ? MARVIN_RETRY_WINDOW_MAX_RAM
                                                           : MARVIN_RETRY_WINDOW_AUTO;
    return ram && w > MARVIN_RETRY_WINDOW_MAX_RAM ? MARVIN_RETRY_WINDOW_MAX_RAM : w;
}

double rt_join_max(const marvin_retry_t *r)
{
    double w = window_eff(r) / 2;
    return w < JOIN_MAX_S ? w : JOIN_MAX_S;
}

/* A bad slot: is it a new place? Then the wait for the next one is worked out anew, from the distances between the last places. */
static void hold_plan(marvin_retry_t *r, const slot_t *s)
{
    const double gap = s->pos - r->place_end;
    const int first = r->place_end <= 0;
    if (s->pos + s->dur <= r->place_end)
        return;
    r->place_end = s->pos + s->dur;
    if (!first && gap < ANCHOR_S)
        return;
    if (!first) {
        memmove(r->gaps, r->gaps + 1, sizeof(r->gaps) - sizeof(r->gaps[0]));
        r->gaps[GAPS - 1] = gap;
        r->gaps_n += r->gaps_n < GAPS;
    }
    marvin_plan_deck_t d;
    rt_plan_deck(r, &d);
    const double lo = r->cfg.slow && !r->hdv ? rt_after_len(r) : JOIN_MIN_S;
    marvin_plan_wait_t w;
    r->join = marvin_plan_hold_why(&d, r->gaps + GAPS - r->gaps_n, r->gaps_n, 0.5, lo, fmin(rt_join_max(r), HOLD_WAIT_MAX_S), &w);
    if (r->cfg.join_s > 0 || r->whole)
        return;     /* (it does not go by that) */
    char known[160] = "";
    size_t o = 0;
    for (int i = GAPS - r->gaps_n; i < GAPS && o < sizeof(known); i++)
        o += (size_t)snprintf(known + o, sizeof(known) - o, "%s%.1f", o ? ", " : "distances known (s): ", r->gaps[i]);
    rt_rlog(r, "retry: bad place at %.1f s of tape: wait %.1f s for the next one, est with wear %.0f; going back after %.1f s %.0f; %s\n", s->pos, r->join,
            w.cost, lo, w.at_once, o ? known : "no distance known yet");
}

/* Damaged by the deck as it left PLAY: no slow read for that, it is read at normal speed after the damage (or with the
 * seam, rt_settle_check()). */
int rt_tail_bad(const marvin_retry_t *r, const slot_t *s)
{
    return s->tail && r->cfg.slow && !r->hdv && !r->join_pass && rt_slot_bad(r, s);
}

/* Slots still bad, but for those that only wait for their sound at normal speed (slot_t.late). */
unsigned rt_tape_bad(const marvin_retry_t *r)
{
    unsigned n = 0;
    for (int i = r->sec_start; i <= r->sec_end && i < r->n; i++) {
        const slot_t *s = r->s[i];
        n += rt_slot_bad(r, s) && !rt_tail_bad(r, s) && (!s->late || s->hole || rt_video_bad(s));
    }
    return n;
}

/* ---- spots of tape ------------------------------------------------------ */

int rt_spot(const marvin_retry_t *r, double pos)
{
    const double i = floor((pos - r->spot_pos) / SPOT_S);
    return i < 0 ? 0 : i >= SPOTS ? SPOTS - 1 : (int)i;
}

/* A new section, from tape position pos on. */
void rt_spots_reset(marvin_retry_t *r, double pos)
{
    r->spot_pos = pos;
    r->no_slow = 0;
    memset(r->spot_slow, 0, sizeof(r->spot_slow));
    memset(r->spot_reads, 0, sizeof(r->spot_reads));
    memset(r->spot_read, 0, sizeof(r->spot_read));
}

/* ---- sections --------------------------------------------------------- */

/* No section any more; what is held is let go as it is. */
static void section_reset(marvin_retry_t *r)
{
    r->phase = MARVIN_RETRY_IDLE;
    r->attempt = 0;
    r->act = MARVIN_RETRY_ACT_NONE;
    r->matched = 0;
    r->need = 0;
    r->cursor = -1;
    r->ext = r->bonus = r->join_pass = r->settling = r->coast = r->from_cursor = 0;
    r->lead_in = r->probing = r->no_slow = r->leaving = 0;
    r->mode = -1;
    rt_slot_free(r->pend);
    r->pend = NULL;
}

/* From slot `seam` on (r->n: only what comes now) the tape is held until it is seen that the change of speed at time t (0: not told yet) cost nothing
 * there. */
void rt_settle_begin(marvin_retry_t *r, int seam, double t)
{
    r->phase = MARVIN_RETRY_HOLDING;
    r->settling = 1;
    r->settle_pos = seam < r->n ? r->s[seam]->pos : r->pos;
    r->settle_t = t;
    r->last_bad = r->sec_end = r->n - 1;
    r->first_bad = seam < r->n ? seam : r->n - 1;
    r->sec_start = rt_anchor_start(r, r->first_bad);
}

void rt_section_close(marvin_retry_t *r)
{
    /* what has only a slow read's late sound is read at normal speed with the seam */
    int seam_coast = r->coast, seam_left = 0;
    int seam = r->sec_end + 1 < r->n ? r->sec_end + 1 : r->n;
    if (seam < 0)
        seam = 0;
    for (int i = r->sec_start > 0 ? r->sec_start : 0; i < seam; i++)
        if (r->s[i]->late || rt_tail_bad(r, r->s[i])) {
            seam = i;
            seam_left = r->leaving;     /* (it went on from the slow read with a wind, not told to play faster) */
        }
    for (int i = r->sec_start; i <= r->sec_end && i < r->n; i++)
        if (i >= 0) r->s[i]->retried = 1;
    section_reset(r);
    if (r->slow_play || seam_coast || seam_left) {
        /* back to the tape's speed, or told so already; what comes until then is held (rt_settle_check()) */
        if (r->slow_play)
            r->act = MARVIN_RETRY_ACT_PLAY_ON;
        if (r->n)
            rt_settle_begin(r, seam, r->slow_play ? 0 : seam_coast ? r->coast_t : r->now);
    }
}

unsigned rt_section_bad(const marvin_retry_t *r, int *first)
{
    unsigned n = 0;
    *first = -1;
    for (int i = r->sec_start; i <= r->sec_end && i < r->n; i++)
        if (rt_slot_bad(r, r->s[i]) && !rt_tail_bad(r, r->s[i])) {
            if (*first < 0) *first = i;
            n++;
        }
    return n;
}

/* The first slot of a section: the anchor margin in front of `bad`. */
int rt_anchor_start(const marvin_retry_t *r, int bad)
{
    int i = bad;
    while (i > 0 && r->s[i - 1]->pos > r->s[bad]->pos - ANCHOR_S - 1e-9 && !r->s[i - 1]->hole)
        i--;
    if (i == bad && bad > 0)
        i = bad - 1;
    return i;
}

static int section_keyed(const marvin_retry_t *r)
{
    for (int i = r->sec_start; i <= r->sec_end && i < r->n; i++)
        if (r->s[i]->key_valid) return 1;
    return 0;
}

/* What this attempt should take: the way back as learned (or guessed), and reading from there to the section's end. */
static void estimate(marvin_retry_t *r)
{
    marvin_plan_deck_t d;
    rt_plan_deck(r, &d);
    const double v = marvin_dm_speed(&r->dm, r->way, NULL), end = r->s[r->sec_end]->pos + r->s[r->sec_end]->dur;
    double bad = 0;     /* read at the re-read's speed, the good tape at the tape's */
    for (int i = r->sec_start; i <= r->sec_end && i < r->n; i++)
        bad += rt_slot_bad(r, r->s[i]) ? r->s[i]->dur : 0;
    r->tl.est_s += marvin_dm_dead(&r->dm, r->way) + r->dist_s / v + r->preroll + fmax(0, end - r->aim - r->preroll) + bad * (1 / d.speed - 1);
}

static void attempt_begin(marvin_retry_t *r, double now)
{
    /* far more than any plan takes: winding and reading the section several times over */
    r->budget_t = now + BUDGET_MIN_S + BUDGET_PER_S * (r->pos - r->s[r->sec_start]->pos);
    r->attempt++;
    r->st.attempt = r->attempt;
    r->mended_sec += r->mended_now;
    r->mended_now = 0;
    r->reseeks = r->jumped = r->took_wind = 0;
    r->lead_had = -1;
    r->need = r->first_bad;
    r->passed = -1;
    r->leaving = r->nr_valid = r->skipped = 0;
    r->ret_t = 0;
    r->sec_end = r->n - 1;
    rt_keys_repair(r);
    r->coast = 0;
    r->rd_bad = r->rd_blocks = 0;
    r->mode_judged = 0;
    r->bad_before = rt_tape_bad(r);
    r->tl.before = rt_damage_now(r);
    r->tl.read_n = r->tl.read_bad = 0;
    memcpy(r->tl.lap0, r->tl.lap, sizeof(r->tl.lap0));
    if (r->from_cursor && r->cursor >= 0 && r->cursor < r->n) {
        r->from_cursor = 0;
        rt_wind_back(r, now, r->s[r->cursor]->pos + r->s[r->cursor]->dur);
        estimate(r);
        return;
    }
    /* With the signal gone (the end of the recording) the deck has played on into blank tape
     * since the last unit: that is further to wind back. */
    double blank = r->last_push > 0 && now - r->last_push > 0.5 ? now - r->last_push : 0;
    rt_wind_back(r, now, r->pos + blank);
    estimate(r);
}

/* The join pass is over, or cannot be done: what is still bad after the section is new damage. */
static void join_done(marvin_retry_t *r, double now)
{
    double from = r->settle_pos;
    section_reset(r);
    for (int i = 0; i < r->n; i++)
        if (r->s[i]->pos >= from - 1e-9) {
            r->s[i]->hole = 0;      /* not on the tape either, or it cannot be had: kept as read */
            r->s[i]->retried = r->s[i]->tail = 0;
            r->s[i]->late = 0;      /* had its chance at normal speed: plain damage now */
        }
    for (int i = 0; i < r->n; i++)
        if (r->s[i]->pos >= from - 1e-9)
            rt_judge_slot(r, i, now);
}

/* After a slow section, each tick: once the tape plays at normal speed again, see whether the change cost
 * anything, and read the seam once more if so. */
void rt_settle_check(marvin_retry_t *r, double now, int slow)
{
    double dt = now - r->settle_t;
    if (r->settle_t <= 0 || dt < PLAY_ON_MIN_S || (slow && dt < PLAY_ON_MAX_S))
        return;
    unsigned gaps = rt_mark_gaps(r, r->settle_pos), bad = 0;
    int first = -1;
    for (int i = 0; i < r->n; i++)
        if (r->s[i]->pos >= r->settle_pos - 1e-9 && rt_slot_bad(r, r->s[i])) {
            if (first < 0) first = i;
            bad++;
        }
    if (first < 0) {
        section_reset(r);
        return;
    }
    r->settling = 0;
    r->first_bad = first;
    r->last_bad = r->sec_end = r->n - 1;
    r->sec_start = rt_anchor_start(r, first);
    if (!section_keyed(r)) {
        join_done(r, now);
        return;
    }
    rt_rlog(r, "retry: back at the tape's speed: %u place(s) with frames skipped, %u bad frame(s): read once more\n",
         gaps, bad);
    r->join_pass = 1;
    rt_spots_reset(r, r->s[r->sec_start]->pos);
    r->trigger_t = now;
    r->attempt = 0;
    attempt_begin(r, now);
}

/* After a section the deck is to go on (after a slow one it was told to, at the tape's speed). One that had paused or stopped by itself just before does
 * not, and nothing more would come: it is brought to the end of what is held. Returns 1 then. */
int rt_stands_still(marvin_retry_t *r, double now, const marvin_retry_deck_t *d)
{
    if (r->on_t <= 0 || now - r->on_t < PLAY_ON_MIN_S)
        return 0;
    if (r->last_push > r->on_t + PLAY_ON_SEEN_S || (!r->on_told && (d->winding || d->state == MARVIN_RETRY_DECK_BACK))) {  /* (it rewinds at the tape's end) */
        r->on_t = 0;
        return 0;
    }
    if (now - r->last_push < LATE_S)
        return 0;       /* (pictures come: it plays, whatever it says) */
    if (d->state_t < r->on_t + PLAY_ON_MIN_S || (d->state != MARVIN_RETRY_DECK_PAUSED && d->state != MARVIN_RETRY_DECK_STOPPED))
        return 0;
    rt_surprise(r, now, "the deck stands still after the section");
    r->on_t = 0;
    section_reset(r);
    r->settle_again = r->on_told;
    rt_join_begin(r, now, 0);
    if (!r->on_told) {      /* (it stands somewhere in a frame or GOP: what is held there is read again) */
        rt_aside_drop(r);
        r->join_winds = 1;
        rt_wind_back(r, now, r->pos);
    }
    return 1;
}

/* The section is complete (join gap, window, signal end): retry it or let it go. */
static void section_trigger(marvin_retry_t *r, double now, const char *why)
{
    r->sec_last = now - r->last_push >= NOSIG_TRIGGER_S;
    r->sec_end = r->n - 1;
    if (!section_keyed(r)) {
        /* nothing to line a re-read up on: keep what there is */
        rt_rlog(r, "retry: damage at %.1f s of tape kept as read: no timecode there to line a re-read up on\n",
             r->s[r->sec_start]->pos);
        rt_section_close(r);
        return;
    }
    rt_keys_repair(r);
    rt_spots_reset(r, r->s[r->sec_start]->pos);
    rt_record_setup(r, now);
    r->st.sections++;
    r->sec_t0 = now;
    r->sec_est0 = r->tl.est_s;
    r->trigger_t = now;
    r->attempt = 0;
    r->lead_failed = r->lead_again = 0;
    r->to_start = r->ran_out = 0;
    r->bonus = r->ext = r->repeated = r->slow_missed = 0;
    r->mode = r->mode_best = -1;
    r->mode_mask = 0;
    r->found_share = -1;
    r->mended_sec = 0;
    r->mended_now = 0;
    r->mutes_kept = 0;
    {
        const slot_t *a = r->s[r->sec_start], *e = r->s[r->sec_end];
        const damage_t d = r->tl.first = rt_damage_now(r);
        char where[120];
        r->tl.bad_first += d.slots;
        r->tl.winds0 = (unsigned)r->st.rewinds;
        memcpy(r->tl.sec_lap0, r->tl.lap, sizeof(r->tl.sec_lap0));
        char dmg[160];
        if (r->hdv)
            snprintf(dmg, sizeof(dmg), "damaged pictures %llu, muted GOPs %u", d.pics, d.mutes);
        else    /* a head that reads badly has its damage on every other track */
            snprintf(dmg, sizeof(dmg), "damaged blocks: video %llu (even/odd tracks %llu/%llu), sound %llu", d.video,
                     d.track[0], d.track[1], d.sound);
        rt_rlog(r, "retry: section %llu: %.1f-%.1f s of tape (%.1f s), %u bad %s, join gap %.1f s%s, re-read because %s; "
                 "%s%s; at %s\n", (unsigned long long)r->st.sections, a->pos, e->pos + e->dur,
             e->pos + e->dur - a->pos, d.slots, r->hdv ? "GOP(s)" : "frame(s)", rt_join_gap(r),
             r->whole ? ", whole tape" : "", why, dmg, d.holes ? ", frames missing" : "",
             rt_where_text(r, where, sizeof(where)));
    }
    attempt_begin(r, now);
}

/* The attempt made the section better, if only a part of a frame or GOP. */
static int attempt_helped(const marvin_retry_t *r)
{
    const damage_t a = r->tl.before, b = rt_damage_now(r);
    return r->mended_now || b.slots < a.slots || b.video + b.sound + b.pics + b.holes + b.mutes < a.video + a.sound + a.pics + a.holes + a.mutes;
}

/* Whether damage left in the section gets another attempt; *mode: the slow mode for it (-1 the one found). */
static int attempt_again(const marvin_retry_t *r, int *mode)
{
    int left = r->attempt < r->cfg.attempts + r->bonus && (!r->cfg.while_better || r->bonus || attempt_helped(r)), m = rt_next_mode(r, r->mode_mask), same = rt_only_unmatched_sound(r);
    *mode = m >= 0 ? (m == r->slow_found ? -1 : m) : r->mode_best;
    if (r->no_slow)
        *mode = -1;
    if (r->st.paused)
        return 0;           /* the deck does not follow: no more winds than the way back takes */
    /* hard limit: the same tape is not read for ever, whatever speeds are left */
    int first;
    if (r->attempt >= r->cfg.attempts + SPOT_READS_MORE ||
        (rt_section_bad(r, &first) && r->spot_reads[rt_spot(r, r->s[first]->pos)] >= r->cfg.attempts + SPOT_READS_MORE))
        return 0;
    /* read at every speed the deck has: once more in the best one, a second pass often mends what the first left */
    if (m < 0 && r->cfg.slow && r->slow_found >= 0 && !r->repeated && !same)
        return 1;
    return (m >= 0 && (!same || (left && r->bonus))) || (left && (r->bonus || !same));
}

/* The section is over. at_end: the read went on to the end of what is held, so what comes now is new tape; else the deck has to be brought there. */
static void section_leave(marvin_retry_t *r, double now, int at_end)
{
    const int playing = r->phase != MARVIN_RETRY_REWINDING && !r->slow_play && !r->coast && r->at_n >= 2 && now - r->last_push < 1.0;
    if (r->sec_t0 > 0) {
        /* A deck on which the retries take many times what was planned, twice in a row or once for very long: no more of them in this capture */
        const double took = now - r->sec_t0, est = r->tl.est_s - r->sec_est0;
        r->costly = took > fmax(COSTLY_MIN_S, COSTLY_TIMES * est) ? r->costly + 1 : 0;
        if ((r->costly >= 2 || (r->costly && took > COSTLY_ONCE_S)) && !r->st.paused) {
            r->st.paused = 1;
            rt_rlog(r, "retry: the retries take many times what was planned (the last section %.0f s for %.0f s): no more of them in this capture\n", took, est);
        }
        r->sec_t0 = 0;
    }
    if (at_end) {
        rt_section_close(r);
        r->on_t = r->sec_last ? 0 : now;
        r->on_told = 0;
        return;
    }
    r->slow_play = r->coast = r->leaving = 0;
    rt_section_close(r);
    r->settling = 0;
    rt_join_begin(r, now, playing);
}

/* What the attempt says about how much tape this deck has to play before its reading is good (marvin_dm_learned_t.lead): by the first bad place alone,
 * those after it had more. Returns 1 when it did not mend it with so little that one more attempt is due, whatever their number. */
static int lead_judge(marvin_retry_t *r)
{
    const double had = r->lead_had;
    if (r->cfg.preroll_s > 0 || had < 0 || r->first_bad < 0 || r->first_bad >= r->n || r->s[r->first_bad]->mute_kept)
        return 0;
    if (!rt_slot_bad(r, r->s[r->first_bad])) {
        const double was = marvin_dm_lead(&r->dm.l);
        marvin_dm_lead_mended(&r->dm.l, had, r->lead_failed > 0 && had > 1.3 * r->lead_failed ? r->lead_failed : 0);
        if (fabs(marvin_dm_lead(&r->dm.l) - was) > 0.01)
            rt_rlog(r, "retry: mended with %.1f s of tape before it%s: lead-in %.2f s next, was %.2f s\n", had,
                    r->lead_failed > 0 ? ", not with less" : "", marvin_dm_lead(&r->dm.l), was);
        r->lead_failed = 0;
        return 0;
    }
    if (had >= MARVIN_DM_LEAD_S) {
        rt_rlog(r, "retry: not mended with %.1f s of tape before it: that is enough for any deck, so nothing is learned about the lead-in\n", had);
        return 0;
    }
    r->lead_failed = fmax(r->lead_failed, fmax(0.1, had));
    rt_rlog(r, "retry: not mended with %.2f s of tape before it (lead-in %.2f s): %s\n", had, marvin_dm_lead(&r->dm.l),
            r->lead_again ? "a longer lead-in had its attempt" : "maybe too short, the next attempt has a longer one");
    if (r->lead_again)
        return 0;
    return r->lead_again = 1;
}

/* An attempt has read all it was to read. With damage left and attempts too: again, from the first slot still bad (from_cursor: the deck is where the
 * read is, else at the end of what is held). Returns 1 then; 0: the section is as good as it gets. */
static int attempt_over(marvin_retry_t *r, double now, int from_cursor)
{
    int first, mode;
    rt_sound_finish(r);
    rt_slow_late(r);
    const unsigned bad = rt_section_bad(r, &first);
    r->st.bad_slots = bad;
    rt_attempt_log(r);
    rt_mode_judge(r);
    /* Dirt can take more than one more read to come off (a clog that clears on the third pass):
     * every attempt is used while damage is left, and every slow mode. */
    const int lead_again = lead_judge(r);
    int again = bad && attempt_again(r, &mode);
    if (bad && !again && lead_again && !r->st.paused) {
        mode = r->mode;
        again = 1;
    }
    if (!again) {
        rt_modes_done(r);
        return 0;
    }
    r->from_cursor = from_cursor;
    r->mode = mode;
    r->repeated |= rt_next_mode(r, r->mode_mask) < 0;
    /* what is before it is done */
    r->sec_start = rt_anchor_start(r, first);
    r->first_bad = first;
    r->trigger_t = now;
    attempt_begin(r, now);
    return 1;
}

/* The read is over: at the end of what is held (at_end), or the deck has to be brought there. */
void rt_attempt_end(marvin_retry_t *r, double now, int at_end)
{
    int first;
    if (r->leaving && at_end)
        rt_return_log(r, now);
    rt_extras_drop(r);
    if (r->join_pass) {
        rt_attempt_log(r);
        join_done(r, now);
        if (!at_end)
            rt_join_begin(r, now, 0);
        return;
    }
    if (!r->leaving) {
        if (r->ext)
            rt_mark_gaps(r, r->ext_pos);
        r->ext = 0;
        rt_sound_finish(r);
        /* the last frames of a stretch only the slow read has: their sound comes after its end. No damage to wind back
         * for slowly, the join pass reads them at normal speed */
        if (r->slow_play)
            while (r->sec_end > r->sec_start && r->sec_end < r->n && r->s[r->sec_end]->late &&
                   !r->s[r->sec_end]->hole && !rt_video_bad(r->s[r->sec_end]))
                r->sec_end--;
        if (attempt_over(r, now, 0))
            return;
    }
    if (r->mutes_kept)
        rt_rlog(r, "retry: the re-read has the same silence in %u %s: it is on the tape\n", r->mutes_kept, r->hdv ? "GOP(s)" : "frame(s)");
    if (rt_section_bad(r, &first) == 0 && !r->mutes_kept) {
        r->st.sections_fixed++;
        rt_section_log(r, "all mended");
        section_leave(r, now, at_end);
        return;
    }
    if (r->mended_sec + r->mended_now > 0)
        r->st.sections_partly++;
    else
        rt_count_failed(r, NULL);
    rt_section_log(r, r->mended_sec + r->mended_now > 0 ? "partly mended" : "nothing mended");
    {
        int left = 0, all = 0;  /* (muted sound on the tape is none of it) */
        for (int i = r->first_bad > 0 ? r->first_bad : 0; i <= r->last_bad && i < r->n; i++, all++)
            left += rt_slot_bad(r, r->s[i]);
        const unsigned mended = r->mended_sec + r->mended_now;
        if (all * r->s[r->first_bad > 0 ? r->first_bad : 0]->dur >= 1.0 && left >= UNREADABLE_BAD * all && mended < UNREADABLE_MENDED * (left + mended)) {
            r->unreadable = 1;
            r->good_s = 0;
            rt_rlog(r, "retry: the deck cannot read this tape (another format, or ruined): damage is kept as read until %.0f s of it were good\n",
                    READS_AGAIN_S);
        }
    }
    section_leave(r, now, at_end);
}

/* The re-read is past the damage, on good tape for long enough to line another read up on. */
static int anchor_read(const marvin_retry_t *r)
{
    double since = 0;
    for (int i = r->cursor; i >= r->sec_start && since < ANCHOR_S && !rt_slot_bad(r, r->s[i]); i--)
        since += r->s[i]->dur;
    return since >= ANCHOR_S;
}

/* The last frames read have damaged sound: a slow read sends theirs with the next ones. */
static int sound_to_come(const marvin_retry_t *r)
{
    for (int i = r->cursor; r->heard && i >= r->sec_start && i > r->cursor - SND_RUN_ON; i--)
        if (rt_audio_bad(r->s[i], 0) || rt_audio_bad(r->s[i], 1))
            return 1;
    return 0;
}

/* The re-read has passed a bad place: is there a long way of good tape to the next one? Then over it by search or FF, or (a slow re-read) at
 * normal speed. Looked at once for each place. Returns 1 when the deck was told something. */
static int pass_good_tape(marvin_retry_t *r)
{
    if (r->joining || r->join_pass || r->coast || r->ext || r->slow_trying || r->act != MARVIN_RETRY_ACT_NONE || r->cursor <= r->passed)
        return 0;
    int next = r->cursor + 1;
    while (next <= r->sec_end && next < r->n && !(rt_slot_bad(r, r->s[next]) && !rt_tail_bad(r, r->s[next])))
        next++;
    if (next > r->sec_end || next >= r->n)
        return 0;
    const double at = r->s[r->cursor]->pos + r->s[r->cursor]->dur, gap = r->s[next]->pos - at;
    if (gap < PASS_MIN_S || !anchor_read(r) || sound_to_come(r))
        return 0;
    r->passed = next - 1;
    rt_sound_finish(r);
    if (rt_pass_on(r, next, at))
        return 1;
    const double v = rt_reread_speed(r);
    if (!marvin_retry_plays_slow(r) || !r->slow_play || r->lead_in || !(v > 0) || gap * (1 / v - 1) < SLOW_PASS_S)
        return 0;
    rt_rlog(r, "retry: %.1f s of good tape to the next bad place: at normal speed\n", gap);
    r->need = next;
    r->act = MARVIN_RETRY_ACT_PLAY;
    r->replay = 1;
    return 1;
}

/* The section needs no more reading: over the rest of what is held to its end, by search or FF where that is cheaper than playing there. What the deck
 * damaged itself as it left PLAY is still to be read, at normal speed. */
static void leave_quickly(marvin_retry_t *r)
{
    int to = r->cursor + 1;
    while (to < r->n - 1 && !rt_tail_bad(r, r->s[to]))
        to++;
    r->leaving = 2;
    if (to < r->n && rt_pass_on(r, to, r->s[r->cursor]->pos + r->s[r->cursor]->dur))
        r->slow_play = 0;
}

/* A frame / GOP of a re-read was merged. Once all the damage is passed, and its sound measured: wind back from here if it
 * is to be read again, else on to the end of what is held, at the tape's speed. */
void rt_reread_covered(marvin_retry_t *r, double now)
{
    if (r->phase != MARVIN_RETRY_REREADING || !r->matched || r->cursor < 0 || r->cursor >= r->n)
        return;
    const int spot = rt_spot(r, r->s[r->cursor]->pos);
    if (r->spot_read[spot] != r->read + 1) {
        r->spot_read[spot] = r->read + 1;
        r->spot_reads[spot] += r->spot_reads[spot] < 255;
    }
    if (r->lead_in && r->need < r->n && r->s[r->need]->pos - r->s[r->cursor]->pos <= rt_lead_len(r) + ANCHOR_S) {
        r->lead_in = 0;         /* (rt_pass_on(): normal speed until here) */
        r->slow_key_valid = r->s[r->cursor]->key_valid;
        r->slow_key = r->s[r->cursor]->key;
    }
    if (pass_good_tape(r))
        return;
    if (r->join_pass || r->slow_trying || r->ext || r->act != MARVIN_RETRY_ACT_NONE || r->cursor >= r->sec_end)
        return;
    if (!r->leaving) {
        for (int i = r->cursor + 1; i <= r->sec_end && i < r->n; i++)
            if (rt_slot_bad(r, r->s[i]) && !rt_tail_bad(r, r->s[i]))
                return;
        /* (in slow play every frame more costs several times its length) */
        if (sound_to_come(r) || (!r->slow_play && !anchor_read(r)))
            return;
        rt_extras_drop(r);
        if (attempt_over(r, now, 1))
            return;
        r->leaving = 1;
        rt_return_begin(r, now, r->s[r->cursor]->pos + r->s[r->cursor]->dur);
        r->mode = -1;
        r->jumped = 0;
    }
    if (r->leaving == 1 && anchor_read(r))
        leave_quickly(r);
    if (r->slow_play) {
        r->coast = 1;
        r->act = MARVIN_RETRY_ACT_PLAY_ON;
    }
}

/* A slot was completed while passing through or holding. */
void rt_judge_slot(marvin_retry_t *r, int i, double now)
{
    slot_t *s = r->s[i];
    rt_map_add(r, s);
    if (r->unreadable) {
        r->good_s = rt_slot_bad(r, s) || !s->key_valid ? 0 : r->good_s + s->dur;
        if (r->good_s < READS_AGAIN_S)
            return;
        r->unreadable = 0;
        rt_rlog(r, "retry: the tape reads well again at %.1f s: damage is retried again\n", s->pos);
    }
    if (s->retried || !rt_slot_bad(r, s) || r->st.paused || r->joining)
        return;
    hold_plan(r, s);
    if (r->phase == MARVIN_RETRY_IDLE) {
        r->phase = MARVIN_RETRY_HOLDING;
        r->first_bad = r->last_bad = i;
        r->sec_start = rt_anchor_start(r, i);
        r->sec_end = r->n - 1;
    } else if (r->phase == MARVIN_RETRY_HOLDING) {
        r->last_bad = i;
    }
    (void)now;
}

/* What is held has to go into the output file yet, and that needs as much again. */
static int disk_short(const marvin_retry_t *r)
{
    return r->disk_free != UINT64_MAX && r->sp && r->disk_free < (uint64_t)r->held_bytes + DISK_SPARE;
}

/* nosig: seconds the signal has been away (0 while it is there). */
void rt_holding_check(marvin_retry_t *r, double now, double nosig)
{
    if (r->phase != MARVIN_RETRY_HOLDING || r->settling)
        return;
    r->sec_end = r->n - 1;
    if (r->whole) {
        /* everything to the end of the recording, then the passes */
        if (nosig >= NOSIG_WHOLE_S)
            section_trigger(r, now, "the recording ended");
        else if (disk_short(r))
            section_trigger(r, now, "the drive of the temporary file is nearly full");
        return;
    }
    slot_t *lb = r->s[r->last_bad];
    double clean = r->pos - (lb->pos + lb->dur);
    if (rt_mute_from(r) >= 0)
        clean = 0;          /* (not known to be clean yet) */
    double span = r->pos - r->s[r->sec_start]->pos;
    double gap = rt_join_gap(r);
    if (r->cfg.slow && !r->hdv && gap < rt_after_len(r))
        gap = rt_after_len(r);
    /* a window that was set is honoured; automatic holds no more than HOLD_MAX_S */
    const double most = r->cfg.window_s > 0 ? window_eff(r) : fmin(window_eff(r), HOLD_MAX_S);
    if (clean >= gap || span >= most || disk_short(r)) {
        section_trigger(r, now, clean >= gap ? "clean tape followed" : disk_short(r) ? "the drive of the temporary file is nearly full"
                                                                                   : "the window is full");
    } else if (nosig >= NOSIG_TRIGGER_S) {
        /* The end of the recording. A re-read that ran past a section there brings the frames
         * after it again (partial frames into blank tape, each read a little different): that is
         * the same end, retried already, not a new section with attempts of its own. */
        if (r->end_sec_valid && fabs(r->pos - r->end_sec_pos) < END_AGAIN_S) {
            rt_rlog(r, "retry: damage at the end of the recording again (%.1f s of tape), retried "
                     "already: kept as read\n", r->s[r->first_bad]->pos);
            rt_section_close(r);
            return;
        }
        r->end_sec_valid = 1;
        r->end_sec_pos = r->pos;
        section_trigger(r, now, "the signal ended");
    }
}

/* ---- edges of recordings (cfg.ignore_s) -------------------------------- */

/* After slots were marked as near an edge: a held section with no damage left that counts is let
 * go without a retry; otherwise it starts at its first damage that counts. */
static void holding_recheck(marvin_retry_t *r)
{
    if (r->phase != MARVIN_RETRY_HOLDING || r->settling)
        return;
    int first = -1, last = -1;
    for (int i = r->sec_start; i < r->n; i++) {
        const slot_t *s = r->s[i];
        if (!s->retried && rt_slot_judged(r, s) && rt_slot_bad(r, s)) {
            if (first < 0) first = i;
            last = i;
        }
    }
    if (first < 0) {
        rt_rlog(r, "retry: the damage held is near the start or end of a recording or a scene "
                 "change: kept as read, not re-read\n");
        r->phase = MARVIN_RETRY_IDLE;
        r->cursor = -1;
        return;
    }
    if (first != r->first_bad) {
        r->first_bad = first;
        r->sec_start = rt_anchor_start(r, first);
    }
    r->last_bad = last;
}

/* An edge of a recording at tape position `at` (what: the log's name for it): slots that start
 * within ignore_s of it are near it, those held now and those still to come. */
static void edge_mark(marvin_retry_t *r, double at, const char *what)
{
    double w = r->cfg.ignore_s;
    if (w <= 0)
        return;
    unsigned bad = 0;
    for (int i = 0; i < r->n; i++) {
        slot_t *s = r->s[i];
        if (s->edge || s->pos + s->dur <= at - w + 1e-9 || s->pos >= at + w - 1e-9)
            continue;
        if (!s->retried && rt_slot_judged(r, s) && rt_slot_bad(r, s))
            bad++;
        s->edge = 1;
    }
    if (at + w > r->edge_until)
        r->edge_until = at + w;
    rt_rlog(r, "retry: %s at %.1f s of tape: damage within %.0f s of it is kept as read (%u %s "
             "held)\n", what, at, w, bad, r->hdv ? "GOP(s)" : "frame(s)");
    holding_recheck(r);
}

/* The signal ended (blank tape, the end of a recording). */
void rt_recording_end(marvin_retry_t *r)
{
    if (r->n)
        edge_mark(r, r->pos, "the recording ends");
    marvin_mute_reset(&r->mu);
}

/* Whether a slot at pos with key (and clock) continues a run whose last keyed slot is at rpos
 * with rkey (rclock): the key moved as far as the tape did, within BREAK_JUMP_S, and so did the
 * recording clock. A hole (frames lost in transit) lets the key run ahead. */
static int run_continues(const marvin_retry_t *r, double rpos, int64_t rkey, int rcv, int64_t rclock,
                         double pos, int64_t key, int cv, int64_t clock, int hole)
{
    if (!rt_key_near(r, key, rkey))
        return 0;
    double moved = pos - rpos;
    double off = rt_key_seconds(r, key, rkey) - moved;
    if (off < -BREAK_JUMP_S || off > (hole ? BREAK_HOLE_S : BREAK_JUMP_S))
        return 0;
    if (rcv && cv) {
        double c = (double)(clock - rclock);
        if (c < -BREAK_JUMP_S || c > moved + (hole ? BREAK_HOLE_S : 0) + BREAK_JUMP_S + 1.0)
            return 0;
    }
    return 1;
}

/* A new live slot (DV frame / HDV GOP; its unit u): a scene change is a run of keyed slots that
 * do not continue the recording before them but each other, BREAK_CONFIRM_* in a row (a frame
 * with a garbled timecode goes back to the old run and is no change). */
void rt_break_watch(marvin_retry_t *r, const slot_t *s, const marvin_retry_unit_t *u)
{
    if (!s->key_valid || (!r->hdv && rt_mostly_bad(s)))
        return;     /* (nor does a dropout's timecode, or its clock, say anything) */
    int cv = !r->hdv && u->clock_valid;
    if (!r->run_valid || run_continues(r, r->run_pos, r->run_key, r->run_clock_valid, r->run_clock,
                                       s->pos, s->key, cv, u->clock, s->hole)) {
        r->run_valid = 1;
        r->run_key = s->key;
        r->run_pos = s->pos;
        r->run_clock_valid = cv;
        r->run_clock = u->clock;
        r->brk_n = 0;
        return;
    }
    if (r->brk_n > 0 && run_continues(r, r->brk_kpos, r->brk_key, r->brk_clock_valid, r->brk_clock,
                                      s->pos, s->key, cv, u->clock, s->hole)) {
        r->brk_n++;
    } else {
        r->brk_n = 1;
        r->brk_pos = s->pos;
    }
    r->brk_key = s->key;
    r->brk_kpos = s->pos;
    r->brk_clock_valid = cv;
    r->brk_clock = u->clock;
    if (r->brk_n >= (r->hdv ? BREAK_CONFIRM_HDV : BREAK_CONFIRM_DV)) {
        double p = r->brk_pos;
        r->run_valid = 1;
        r->run_key = s->key;
        r->run_pos = s->pos;
        r->run_clock_valid = cv;
        r->run_clock = u->clock;
        r->brk_n = 0;
        edge_mark(r, p, "a scene change");
    }
}

/* A unit arrives after the signal was away (blank tape between recordings): the end before the
 * gap, if the clock did not mark it yet, and a new recording from here. */
void rt_signal_back(marvin_retry_t *r)
{
    if (!r->gap_marked)
        rt_recording_end(r);
    r->run_valid = 0;
    r->brk_n = 0;
    if (r->cfg.ignore_s > 0 && r->pos + r->cfg.ignore_s > r->edge_until) {
        r->edge_until = r->pos + r->cfg.ignore_s;
        rt_rlog(r, "retry: the signal is back at %.1f s of tape: damage up to %.1f s is kept as read\n",
                 r->pos, r->edge_until);
    }
}
