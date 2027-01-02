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

/* Winding, and finding the place: from the command to wind until the tape plays where it should.
 *
 * The rules that hold whatever the deck does:
 *   - Units that come after a command to wind are kept aside until it is clear what they are: the tape, when the deck turns out not to wind;
 *     dropped, when a place further back shows that it did (the re-read brings them again).
 *   - Nothing is taken for the tape from its timecode alone: the place has to be one the deck can have reached (marvin_dm_limit()), two units in a
 *     row have to agree, and on tape read before the picture must not be another one (HDV: search pictures with a clock that runs on).
 *     Where no picture can tell (picture_there()), a timecode that such a clock has by now is not believed until one does (runs_on()).
 *   - Every step has a time by which something must have happened, and another thing to try when it has not. Giving up means: back to the end of what
 *     is held, at normal speed, and on from the first frame that is not held (joining). */

#include "marvin_retry_priv.h"

#define UNWOUND_S 3.0       /* after PLAY, the tape still going on from where the wind was asked for: it did not wind */
#define CUES_TRIED 3          /* so many cues before their cost is known */
#define CUE_OFF_S 2.0         /* a cue that ends further off than this did not go where it was told */
#define UNWOUND_HDV_S 10.0  /* HDV: search pictures can look the same for so long (Canon HV10: up to 6 s) ... */
#define UNWOUND_MAX_S 30.0  /* ... where TRANSPORT STATE says that it wound */
#define NO_PICTURE_S 6.0    /* nothing since PLAY */
#define PROGRESS_S 30.0     /* pictures since PLAY, but no place */
#define MAX_WIND_S 180.0
#define PAST_PROOF_S 1.5    /* pictures must follow each other for so long before they count as past what is held */
#define RAN_OUT_S 20.0        /* a deck that stops by itself after so long without a picture is at the tape's end */
#define TO_START_S 300.0      /* the tape's start is a place to begin again from where the capture began so close to it */
#define JOIN_WINDS 6        /* back to the end of what is held at most so often */
#define ASIDE_MAX ((size_t)400 << 20)
#define FURTHER_MAX_S 40.0   /* ... another wind goes further back than the last by at most this */
#define UNSURE_DV 50         /* DV: frames whose timecode is in several recordings, the same */
#define UNSURE_MAX 8        /* HDV: GOPs at a place that no picture confirms, before the timecode alone counts */
#define REPLAY_WITHIN_S 30.0 /* so soon after a retry */
#define REPLAY_GOPS 4
#define REPLAY_LOOK_S 3.0
#define REPLAY_UNITS 25     /* after a jump of the timecode so many units are looked at: tape that was read already? */
#define ALIEN_UNITS 5       /* re-reading: so many frames in a row show another picture than the one held at their timecode */
#define BEHIND_MAX_S 300.0  /* waiting for known tape so long, s of tape */
#define OWN_CLOCK_S 300     /* HDV: a DTS from 0 to here can be of a clock that the deck started for its search pictures */
#define STILL_WINDS_S 5.0   /* TRANSPORT STATE says so long after PLAY that it winds: PLAY did not end it */
#define UNANSWERED_S 3.0    /* no answer to PLAY, and no tape that plays so long after it: STOP next */
#define BEFORE_MAX_S 1800.0 /* tape before the capture's start is played for so long */
#define BLANK_LIKELY_S 60.0 /* ... blank tape so long, where it is only likely that it is before the start */
#define UNTOLD_S 300.0      /* ... where nothing told that it wound back */
#define TRACK_ALIEN 25       /* DV: ... at once where so many frames in a row show another picture than the tape has at their track number */
#define TRACK_OLD_S 2.5     /* the deck's last number tells nothing any more */
#define TRACK_POLL_S 2.0    /* how well a number the deck was asked for belongs to the place the tape was at */
#define EPS 1e-6
#define SEARCH_MOST_X 20.0    /* no reverse search is faster than this */
#define REW_MOST_X 150.0      /* ... nor REW and FF than this (Sony DSR-1500: 128) */
#define OLD_AFTER_PLAY_S 1.0    /* pictures that go on from those before the wind command so long after PLAY: the deck never wound */
#define CLOCK_SAME_S 5       /* the recording clock of one place of the tape does not differ by more from read to read */
#define ALIEN_RUN 3         /* so many units in a row with a timecode of held tape and a picture that is nowhere on it: another recording */
#define AT_END_S 2.0        /* the deck was at the end of what is held, give or take this */
#define NEW_PROOF_S 3.0    /* so much tape that is nowhere on the tape read, with no wind since the deck was in the held tape: it is new tape */
#define TREND_MIN 10         /* so many timecodes, ... */
#define TREND_S 2.0          /* ... over so long, tell the place together */
#define REPLAY_HITS 5        /* so many pictures in a row (HDV: 2) that go on through tape held: it is played again. (One alone is a frame that a deck repeats in damage.) */
#define GONE_BY_S 1.0        /* DV: so much tape more than was left of what is held: it is past the end */
#define OTHER_REC_S 5.0      /* a timecode so far from the one expected is of another recording */
#define KEY_FROM 25          /* DV: the timecode of a frame that has none, from so many frames before it at most */
#define NEAR_END_S 2.0       /* the re-read is this near the end of what is held: what comes may be after it */
#define SEAM_GAP_S 0.3      /* HDV: no unit for so long, then the tape goes on: the deck stood, and its continuity counters may start anew */
#define JUMP_GAIN 0.6       /* a wind forward after an early landing has to cost less than this share of playing there */
#define BLIND 0.5           /* a wind forward at a speed not measured yet aims this share of the way short */

unsigned marvin_retry_search_op(int i)
{
    return i >= 0 && i < MARVIN_RETRY_SEARCH_OPS ? 0x4fu - (unsigned)i : 0;
}

unsigned marvin_retry_search_fwd_op(int i)
{
    return i >= 0 && i < MARVIN_RETRY_SEARCH_OPS ? 0x3fu - (unsigned)i : 0;
}

const char *rt_way_name(int way, char *buf, size_t cap)
{
    if (way == MARVIN_DM_REW || way == MARVIN_DM_FF)
        snprintf(buf, cap, way == MARVIN_DM_REW ? "REW" : "FF");
    else if (marvin_dm_is_cue(way))
        snprintf(buf, cap, way == MARVIN_DM_CUE_BACK ? "cue" : "cue on");
    else
        snprintf(buf, cap, "search %02x", way < MARVIN_DM_FWD ? marvin_retry_search_op(way) : marvin_retry_search_fwd_op(way - MARVIN_DM_FWD));
    return buf;
}

/* ---- the log and surprises ----------------------------------------------- */

static void fr_line(void *user, const char *line)
{
    rt_rlog(user, "retry: %s", line);
}

/* What led to this, from the flight recorder (at most 10 times in a capture; each entry is written once). */
static void record_dump(marvin_retry_t *r, double now)
{
    if (r->dumps++ >= 10)
        return;
    rt_record_setup(r, now);
    marvin_flightrec_dump(r->fr, now, fr_line, r);
}

/* The deck did something else than expected. Logged with what every source said, and what led to it. */
void rt_surprise(marvin_retry_t *r, double now, const char *fmt, ...)
{
    char what[300], w[16];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(what, sizeof(what), fmt, ap);
    va_end(ap);
    static const char *const states[] = { "nothing", "stopped", "playing", "winding back", "winding forward", "paused" };
    double err;
    const double x = marvin_dm_where(&r->dm, now, &err, NULL);
    r->st.surprises++;
    rt_surprise_note(r, fmt, what);
    rt_try_why(r, fmt, what);
    rt_rlog(r, "retry: surprise: %s. By %s, %.1f s after the command, %.1f s after PLAY; the deck should be at %.1f s of tape (give or take %.1f), "
               "TRANSPORT STATE says %s, TIME CODE %s, last unit %.1f s ago\n", what, rt_way_name(r->way, w, sizeof(w)),
            r->rew_t > 0 ? now - r->rew_t : 0.0, r->play_t > 0 ? now - r->play_t : 0.0, x, err,
            states[r->deck_state >= 0 && r->deck_state < 6 ? r->deck_state : 0],
            !r->deck_tc_valid || now - r->deck_tc_t > 3 ? "is silent" : r->dm.fixes ? "goes with it" : "shows no movement", now - r->last_push);
    record_dump(r, now);
}

/* ---- units kept aside ----------------------------------------------------- */

static void aside_add(marvin_retry_t *r, const marvin_retry_unit_t *u, double now)
{
    if (r->as_lost)
        return;
    if (r->as_n == r->as_cap) {
        const int cap = r->as_cap ? 2 * r->as_cap : 64;
        aside_t *a = realloc(r->as, (size_t)cap * sizeof(*a));
        if (!a) {
            r->as_lost = 1;
            return;
        }
        r->as = a;
        r->as_cap = cap;
    }
    aside_t *a = &r->as[r->as_n];
    uint8_t *data = malloc(u->len ? u->len : 1), *meta = malloc(u->meta_len ? u->meta_len : 1);
    if (!data || !meta || r->as_bytes + u->len > ASIDE_MAX) {
        free(data);
        free(meta);
        r->as_lost = 1;
        return;
    }
    memcpy(data, u->data, u->len);
    if (u->meta_len)
        memcpy(meta, u->meta, u->meta_len);
    a->u = *u;
    a->u.data = data;
    a->u.meta = meta;
    a->u.lost_before |= r->lost_pending != 0;
    r->lost_pending = 0;
    a->t = now;
    r->as_bytes += u->len;
    r->as_n++;
}

static void aside_free(marvin_retry_t *r)
{
    for (int i = 0; i < r->as_n; i++) {
        free((void *)(uintptr_t)r->as[i].u.data);
        free((void *)(uintptr_t)r->as[i].u.meta);
    }
    r->as_n = r->as_lost = 0;
    r->as_bytes = 0;
}

/* What may be new tape, while the way back is looked for without a wind. */
void rt_nw_free(marvin_retry_t *r)
{
    for (int i = 0; i < r->nw_n; i++) {
        free((void *)(uintptr_t)r->nw[i].u.data);
        free((void *)(uintptr_t)r->nw[i].u.meta);
    }
    r->nw_n = r->nw_lost = r->nw_from = r->fresh_n = r->stray_valid = 0;
    r->nw_cut = -1;
    r->nw_bytes = 0;
}

static void nw_add(marvin_retry_t *r, const marvin_retry_unit_t *u, double now)
{
    if (r->nw_lost)
        return;
    if (r->nw_n == r->nw_cap) {
        const int cap = r->nw_cap ? 2 * r->nw_cap : 64;
        aside_t *a = realloc(r->nw, (size_t)cap * sizeof(*a));
        if (!a) {
            r->nw_lost = 1;
            return;
        }
        r->nw = a;
        r->nw_cap = cap;
    }
    aside_t *a = &r->nw[r->nw_n];
    uint8_t *data = malloc(u->len ? u->len : 1), *meta = malloc(u->meta_len ? u->meta_len : 1);
    if (!data || !meta || r->nw_bytes + u->len > ASIDE_MAX) {
        free(data);
        free(meta);
        r->nw_lost = 1;
        return;
    }
    memcpy(data, u->data, u->len);
    if (u->meta_len)
        memcpy(meta, u->meta, u->meta_len);
    a->u = *u;
    a->u.data = data;
    a->u.meta = meta;
    a->t = now;
    r->nw_bytes += u->len;
    r->nw_n++;
}

/* HDV: the picture is one of those in the last GOPs held (as many as the re-read can still have before it: rt_reread_push()). The jump may be inside the last
 * one, too: its first pictures go by its key, its last by their own DTS. */
static int held_at_end(const marvin_retry_t *r, const marvin_retry_unit_t *u)
{
    for (int i = r->n - 1; u->dts_valid && i >= 0 && r->s[i]->pos > r->pos - NEAR_END_S - r->s[i]->dur; i--) {
        const slot_t *e = r->s[i];
        const double first = e->key_valid ? rt_key_seconds(r, u->dts, e->key) : -1, last = e->ldts_valid ? rt_key_seconds(r, u->dts, e->ldts) : 1;
        if ((first >= 0 && first < e->dur - 0.5 / r->fps) || (last <= 0 && last > -e->dur))
            return 1;
    }
    return 0;
}

/* HDV: the pictures around a jump that ended one recording and began another inside a GOP (nw_cut): the first of them in it that is not held already;
 * -1 none. They are tape, though no whole GOP. */
static int nw_after_cut(const marvin_retry_t *r)
{
    for (int i = r->nw_cut; r->n && i >= 0 && i < r->nw_n; i++)
        if (!held_at_end(r, &r->nw[i].u))
            return i;
    return -1;
}

/* Where the frame / GOP that was just looked at begins: the last unit (DV), or the GOP before the unit that has just come (HDV: that one opens the next;
 * what a cut left of the GOPs just before it belongs to it). */
static int nw_last(const marvin_retry_t *r)
{
    int at = r->nw_n - 1, opens = 0;
    if (!r->hdv)
        return at > 0 ? at : 0;
    while (at > 0 && !(r->nw[at].u.opens_gop && ++opens == 2))
        at--;
    const int cut = nw_after_cut(r);
    at = cut >= 0 && cut < at ? cut : at;
    return at > 0 ? at : 0;
}

/* Keeps only the stream that begins with the last frame / GOP. */
static void nw_restart(marvin_retry_t *r)
{
    const int from = nw_last(r);
    r->nw_from = 0;
    if (!from)
        return;
    for (int i = 0; i < from; i++) {
        r->nw_bytes -= r->nw[i].u.len;
        free((void *)(uintptr_t)r->nw[i].u.data);
        free((void *)(uintptr_t)r->nw[i].u.meta);
    }
    memmove(r->nw, r->nw + from, (size_t)(r->nw_n - from) * sizeof(*r->nw));
    r->nw_n -= from;
    r->nw_cut = r->nw_cut >= from ? r->nw_cut - from : -1;
}

/* It is new tape, from unit `from` on: takes the buffer out of r (what follows may begin another one). */
static aside_t *nw_take(marvin_retry_t *r, int *from, int *n)
{
    aside_t *nw = r->nw;
    *from = r->nw_from;
    *n = r->nw_n;
    r->nw = NULL;
    r->nw_n = r->nw_cap = r->nw_from = r->fresh_n = 0;
    r->nw_cut = -1;
    r->nw_bytes = 0;
    return nw;
}

/* ... and appends it to what is held (unless a section has begun in it: the deck winds, and reads the rest again). */
static void nw_append(marvin_retry_t *r, aside_t *nw, int from, int n, double now)
{
    for (int i = 0; i < n; i++) {
        if (i >= from && r->phase != MARVIN_RETRY_REWINDING)
            rt_append_live(r, &nw[i].u, now);
        free((void *)(uintptr_t)nw[i].u.data);
        free((void *)(uintptr_t)nw[i].u.meta);
    }
    free(nw);
    r->prev_len = 0;
}

/* The deck plays at pos of the held tape, for certain. */
void rt_verified(marvin_retry_t *r, double now, double pos)
{
    r->ver_ok = 1;
    r->low_valid = r->low_seen = 0;
    r->ver_t = now;
    r->ver_pos = pos;
    r->ver_units = 0;
    if (r->nw_n)
        rt_nw_free(r);
}

/* A wind was told, or seen: the deck can be anywhere. */
void rt_unverified(marvin_retry_t *r)
{
    r->ver_ok = 0;
    if (r->nw_n || r->nw_lost)
        rt_nw_free(r);
}

/* The deck did wind: what came meanwhile is read again, and so is the GOP that the wind cut short. */
void rt_aside_drop(marvin_retry_t *r)
{
    aside_free(r);
    r->lost_pending = 0;
    if (r->hdv && r->n > 1 && !r->s[r->n - 1]->complete && r->n - 1 > r->sec_start) {
        slot_t *s = r->s[--r->n];
        r->pos = s->pos;
        r->held_bytes -= s->bytes;
        rt_slot_free(s);
        r->sec_end = r->n - 1;
        r->last_bad = r->last_bad > r->sec_end ? r->sec_end : r->last_bad;
        r->first_bad = r->first_bad > r->sec_end ? r->sec_end : r->first_bad;
        r->need = r->need > r->sec_end ? r->sec_end : r->need;
    }
}

/* Both fingerprints say enough, and they have nothing in common. */
static int other_picture(const marvin_print_t *a, const marvin_print_t *b)
{
    int both = 0, same = 0;
    for (int i = 0; i < a->n && a->n == b->n; i++) {
        both += a->h[i] && b->h[i];
        same += a->h[i] && a->h[i] == b->h[i];
    }
    return both >= 16 && same == 0;
}

/* What is aside goes on from what is held: without a jump of the timecode, or (DV) with one now and then where a new recording begins, as long as the pictures
 * came in the time they take to play and show nothing that was read already. (Else the deck wound a little and landed near the end of what is held:
 * search pictures, then the tape.) */
/* What comes after `pause` s without pictures begins with timecode 00:00:00:00, the first frame of a recording. No wind lands there by chance: the
 * tape was played into it. But for the tape's start, where every wind ends that goes on long enough: a search cannot have got there in that time when
 * it is further back than the capture's own start is (REW can, there it says nothing). */
static int rec_start(const marvin_retry_t *r, int64_t key, double pause)
{
    return key >= 0 && key <= 2 && r->way >= 0 && r->way < MARVIN_DM_REW && pause * SEARCH_MOST_X < r->wind_from;
}

static int aside_goes_on(const marvin_retry_t *r, int jumps_max)
{
    int64_t last = 0;
    int have = 0, jumps = 0;
    double blank = 0;       /* no pictures for so long where the timecode jumps: blank tape between two recordings */
    int played_on = 0;      /* ... the pictures went on from those held until well after PLAY: the deck was not winding when PLAY came */
    for (int i = r->n - 1, after = 0; i >= 0 && i >= r->n - (r->hdv ? 4 : KEY_FROM) && !have; i--) {
        have = r->hdv ? r->s[i]->ldts_valid : r->s[i]->key_valid;
        last = r->hdv ? r->s[i]->ldts : r->s[i]->key + after;   /* (frames without one after it: a deck that shows the last of them again does not go on) */
        after += !r->s[i]->extra;
    }
    for (int i = 0; i < r->as_n; i++) {
        const marvin_retry_unit_t *u = &r->as[i].u;
        if (r->hdv ? !u->dts_valid : !u->key_valid)
            continue;
        const int64_t v = r->hdv ? u->dts : u->key;
        const double d = rt_key_seconds(r, v, last);
        if (have && (d <= 0 || d > (u->lost_before ? BREAK_HOLE_S : 0.5))) {   /* (a loss in transit explains a step forward, never one back) */
            marvin_print_t p;
            marvin_tapemap_place_t q;
            jumps++;
            if (r->hdv)
                return 0;
            marvin_print_dv(u->data, u->len, r->reenc == 1, &p);
            if (p.n && r->map && marvin_tapemap_by_print(r->map, &p, 1, -1, r->pos, r->pos, &q))
                return 0;
            for (int j = 0; j < i && d <= 0; j++) {     /* (nor what came since: it wound a little, and plays that again) */
                marvin_print_t was;
                if (!r->as[j].u.key_valid || r->as[j].u.key != u->key)
                    continue;
                marvin_print_dv(r->as[j].u.data, r->as[j].u.len, r->reenc == 1, &was);
                if (!other_picture(&was, &p))
                    return 0;
            }
            /* (a deck that wound in that time plays again only once it is told to; and one whose pictures went on from those before the command
             * until well after PLAY was not winding when PLAY came) */
            if (jumps == 1)     /* (what came up to here went on from what is held, without a break) */
                played_on = i && r->play_t > 0 && r->as[i - 1].t > r->play_t + OLD_AFTER_PLAY_S;
            if (i && r->as[i].t - r->as[i - 1].t > 2.0 / r->fps &&
                (r->play_t <= 0 || r->as[i].t < r->play_t || played_on || rec_start(r, v, r->as[i].t - r->as[i - 1].t)))
                blank += r->as[i].t - r->as[i - 1].t - 1.0 / r->fps;
            else if (jumps_max == INT_MAX && i && r->as[i].t - r->as[i - 1].t > 0.5)
                return 0;       /* (time enough for a wind that nothing showed, and nothing that says it was none) */
        }
        last = v;
        have = 1;
    }
    if (!jumps)
        return 1;
    if (jumps > jumps_max)
        return 0;
    const double s = r->as_n / r->fps, took = r->as[r->as_n - 1].t - r->as[0].t - blank;
    return jumps <= 1 + (int)(s / 5) && fabs(took - s) < 0.5 + 0.1 * s;
}

/* It did not: they are the tape, if they go on from what is held (returns 1). Else they are from somewhere further on (what was between them
 * and the held tape went by unkept): dropped, and the way back to the end of what is held is still to be made. */
int rt_aside_commit(marvin_retry_t *r, double now)
{
    /* (a deck that refused every wind just played on, also into a new recording; where some of what it played was dropped, a jump is that) */
    if (r->took_wind && !aside_goes_on(r, r->skipped ? 0 : INT_MAX)) {
        rt_aside_drop(r);
        r->skipped = 1;
        return 0;
    }
    aside_t *as = r->as;
    const int n = r->as_n, lost = r->as_lost;
    const unsigned long after = r->lost_pending;    /* (lost after the last of them) */
    r->lost_pending = 0;
    r->as = NULL;
    r->as_n = r->as_cap = r->as_lost = 0;
    r->as_bytes = 0;
    for (int i = 0; i < n; i++) {
        /* The deck stood for a moment and began a new run: a seam for the continuity counters, also inside a GOP */
        const int seam = r->hdv && i && as[i].t - as[i - 1].t > SEAM_GAP_S;
        const int before = r->n ? r->s[r->n - 1]->n : 0, slots = r->n;
        rt_append_live(r, &as[i].u, now);
        if (seam && r->n && !r->s[r->n - 1]->seam)
            r->s[r->n - 1]->seam = r->n == slots ? before + 1 : 1;
        if (!r->hdv && r->n)
            r->s[r->n - 1]->tail = 1;
        free((void *)(uintptr_t)as[i].u.data);
        free((void *)(uintptr_t)as[i].u.meta);
    }
    free(as);
    r->lost_pending += after + (lost != 0);
    r->nr_valid = r->skipped = 0;       /* (a recording that began meanwhile is held now) */
    if (r->phase != MARVIN_RETRY_IDLE)
        r->sec_end = r->n - 1;
    return 1;
}

/* Nothing showed that the deck wound, and what is aside goes on from what is held: it is the tape. Not for HDV, where search pictures may
 * go on as well. */
static int aside_is_tape(const marvin_retry_t *r)
{
    int keys = 0;
    if (r->hdv || !r->as_n || r->as_lost || !r->dm.winding || marvin_dm_moving(&r->dm) || r->deck_state == MARVIN_RETRY_DECK_BACK ||
        r->deck_state == MARVIN_RETRY_DECK_FORWARD)
        return 0;
    for (int i = 0; i < r->as_n; i++)
        keys += r->as[i].u.key_valid != 0;
    return keys > r->as_n / 2 && aside_goes_on(r, 0);   /* (a jump: it may have wound into another recording) */
}

/* Nothing showed that the deck wound since the command (no place the way of the wind, no state that says so), all that came since is
 * aside, and it goes on from what is held, also over the beginning of another recording: it is the tape. */
static int aside_never_wound(const marvin_retry_t *r)
{
    if (r->hdv || !r->as_n || r->as_lost || !r->dm.winding || marvin_dm_moving(&r->dm) || r->at_start ||
        r->deck_state == MARVIN_RETRY_DECK_BACK || r->deck_state == MARVIN_RETRY_DECK_FORWARD || r->deck_state == MARVIN_RETRY_DECK_STOPPED)
        return 0;
    /* (told to wind somewhere else than at the end of what is held, what came does not go on from there) */
    if (r->wind_from < r->pos - AT_END_S)
        return 0;
    /* (all that came since the command; told to wind in blank tape, the first thing to come is the beginning of the next recording) */
    if (r->rew_t <= 0 || (r->as[0].t > r->rew_t + 1.0 && !(r->as[0].u.key_valid && rec_start(r, r->as[0].u.key, r->as[0].t - r->rew_t))))
        return 0;
    return aside_goes_on(r, r->skipped ? 0 : INT_MAX);
}

/* ---- the tape map ---------------------------------------------------------- */

static void map_put(marvin_retry_t *r, slot_t *s, int insert)
{
    if (s->mapped)
        return;
    if (!r->map)
        r->map = marvin_tapemap_new(rt_key_rate(r), r->hdv ? DTS_WRAP : 0, rt_key_rate_tc(r));
    if (!r->map)
        return;
    marvin_tapemap_unit_t u;
    memset(&u, 0, sizeof(u));
    u.pos = s->pos;
    u.dur = s->dur;
    u.key_valid = s->key_valid;
    u.key = s->key;
    u.tc_valid = r->hdv ? s->dtc_valid : s->key_valid;
    u.tc = r->hdv ? s->dtc : s->key;
    u.clock_valid = s->clock_valid;
    u.clock = s->clock;
    u.atn_valid = s->atn_valid;
    u.atn = s->atn;
    u.atn_bf = s->atn_bf;
    if (!r->hdv || !s->damaged)
        u.print = s->print;
    s->mapped = (insert ? marvin_tapemap_insert(r->map, &u) : marvin_tapemap_add(r->map, &u)) == 0;
}

void rt_map_add(marvin_retry_t *r, slot_t *s) { map_put(r, s, 0); }
void rt_map_insert(marvin_retry_t *r, slot_t *s) { map_put(r, s, 1); }

/* The slot's timecode or picture is known better now. */
void rt_map_fix(marvin_retry_t *r, const slot_t *s)
{
    if (r->map && s->mapped)
        marvin_tapemap_fix(r->map, s->pos, s->key_valid, s->key, s->print.n && !(r->hdv && s->damaged) ? &s->print : NULL);
}

/* How far (s of tape) the last unit read is before the place the read must not miss; 0: not known. */
int rt_ahead(const marvin_retry_t *r, double *far)
{
    if (r->at_n < 2 || r->need < 0 || r->need >= r->n)
        return 0;
    const int a = r->need == r->first_bad ? r->sec_start : r->need;
    *far = r->s[a]->pos - r->at_pos;
    return 1;
}

/* ---- track numbers ------------------------------------------------------------- */

/* No deck gets further in t s, however it winds (s of tape; with what an answer or a picture may be late). */
static double reach(double t)
{
    return 5 + REW_MOST_X * t;
}

/* How far back the deck can be at most, over all winds since its place was known for certain. A wind of this way went on until now. */
static void low_wound(marvin_retry_t *r, double now)
{
    const int first = r->low_wind != r->read;
    const double from = first ? r->rew_t : r->low_t;
    double low = first && !r->low_valid ? r->wind_from : r->low + (first ? r->rew_t - r->low_t : 0);
    if (marvin_dm_dir(r->way) < 0) {
        const marvin_dm_est_t *v = &r->dm.l.way[r->way].v;
        low = fmin(low, first ? r->wind_from : low) - (r->way >= MARVIN_DM_REW ? fmax(2 * v->mean + 5, REW_MOST_X) : v->n > 1 ? 2 * v->mean + 5 : SEARCH_MOST_X) * (now - from);
        /* (or this way has wound before, and the deck does not say that it plays: a weak sign) */
        if (marvin_dm_moving(&r->dm) || r->said_back || r->at_start)
            r->low_seen = 2;
        else if (!r->low_seen)
            r->low_seen = r->dm.l.way[r->way].ok > 0 && !r->said_not;
    } else {
        r->low_fwd = 1;         /* (and how far on, nobody knows: up to the tape's end) */
    }
    r->low = low;
    r->low_t = now;
    r->low_wind = r->read;
    r->low_valid = 1;
}

/* The deck was seen winding back, long enough to get to before the capture's start: so long it can take from now on, at most, until tape comes that is
 * known. 0: that is not so. */
static double before_most(const marvin_retry_t *r, double now)
{
    if (!r->low_valid || !(r->low_seen || r->at_start) || marvin_dm_dir(r->way) > 0 || r->low > 0 || (r->low_fwd && !r->at_start))
        return 0;
    /* told to wind in blank tape after the held tape, it may still be there as well: whichever takes the smaller error in how far it wound */
    const double end = r->wind_from - r->pos, wound = r->wind_from - r->dm.expect;
    if (!r->low_live && end > 0 && r->dm.winding && wound * wound < r->wind_from * end)
        return 0;
    const double v = r->slow_play && rt_reread_speed(r) > 0 ? rt_reread_speed(r) : r->slow_play ? 1.0 / SLOWEST : 1.0;
    return fmax(0, fmin(BEFORE_MAX_S, 15 - r->low) / v - (now - r->low_t));
}

static void track_feed(marvin_retry_t *r, int which, int32_t atn, int bf, double now)
{
    tracks_t *k = &r->trk[which];
    if (which == TRACKS_FRAME && fabs(now - r->trk_rec_t) >= 1.0) {
        r->trk_rec_t = now;
        rt_record_add(r, MARVIN_FR_ATN, atn, (bf != 0) | 2, 0);
    }
    const double rate = r->map && r->trk_wrong < TRACK_WRONG ? marvin_tapemap_track_rate(r->map) : 0;
    if (rate <= 0) {
        memset(k, 0, sizeof(*k));
        return;
    }
    const double dt = now - k->t, d = (atn - k->atn) / rate;
    const int on = k->n && bf == k->bf && dt < TRACK_OLD_S, dir = marvin_dm_dir(r->way > 0 ? r->way : 0);
    const double least = which == TRACKS_FRAME ? 0.02 : 0.3;
    k->went = on && dir * d > least && fabs(d) < 5 + REW_MOST_X * dt && (dir < 0 || d > 1.5 * dt + least) ? k->went + 1 : 0;
    const int plays = on && d > 0 && d < 1.3 * dt + 0.5;
    if ((plays || k->went) ? (k->odd = 0) : (k->n > 2 && k->odd++ < 2))
        return;             /* (junk now and then: the next one tells) */
    if (plays) {
        k->n++;
    } else {
        k->n = 1;
        k->t0 = now;
        k->atn0 = atn;
    }
    k->t = now;
    k->atn = atn;
    k->bf = bf;
    k->at = marvin_tapemap_by_track(r->map, atn, bf, &k->pos);
    if (k->at == MARVIN_TRACK_PAST && which == TRACKS_DECK)
        k->at = MARVIN_TRACK_NONE;
}

/* What it tells is a place, not a guess. */
static int track_tells(const tracks_t *k)
{
    return k->at == MARVIN_TRACK_AT || k->at == MARVIN_TRACK_BEFORE || k->at == MARVIN_TRACK_AFTER;
}

static double track_lag(const marvin_retry_t *r)
{
    return r->hdv ? 0 : r->trk_lag.n ? r->trk_lag.mean : r->dm.l.tc_lag.mean;
}

/* Where the tape plays by its track numbers, give or take *tol. Only numbers that go on as a playing tape's do count, and only for a place that the
 * deck can have reached. */
static marvin_track_t track_plays(const marvin_retry_t *r, double now, double *pos, double *tol)
{
    for (int i = 0; i < 2; i++) {
        const tracks_t *k = &r->trk[i];
        const int frame = i == TRACKS_FRAME;
        const double rate = r->map ? marvin_tapemap_track_rate(r->map) : 0;
        if (rate <= 0 || r->trk_wrong >= TRACK_WRONG || k->at == MARVIN_TRACK_NONE || k->n < (frame ? 5 : 3) || now - k->t > (frame ? 0.5 : TRACK_OLD_S) ||
            (k->atn - k->atn0) / rate < (frame ? 0.15 : 0.5))
            continue;
        if ((k->atn - k->atn0) / rate > 1.25 * (k->t - k->t0) + 0.5)
            continue;       /* (faster than it plays: a deck that guesses, Canon MV890) */
        *pos = k->pos + (frame ? 0 : now - k->t + track_lag(r));
        *tol = frame ? 0.5 : TRACK_POLL_S + 1;
        if (r->ver_ok && *pos < r->ver_pos - 2 * *tol)
            continue;       /* (no wind since: it began anew with another recording) */
        if (r->dm.winding && marvin_dm_dir(r->way) < 0 &&
            (*pos > marvin_dm_limit(&r->dm, now) + *tol || *pos < r->wind_from - 5 - REW_MOST_X * (r->seek_t - r->rew_t)) && k->at != MARVIN_TRACK_AWAY)
            continue;
        if (r->dm.winding && marvin_dm_dir(r->way) > 0 && *pos < r->wind_from - 5)
            continue;
        if (r->dm.winding && r->said_not && !r->said_back && !marvin_dm_moving(&r->dm) && *pos < 0)
            continue;       /* (nor did it wind: another recording whose numbers begin anew) */
        return k->at;
    }
    return MARVIN_TRACK_NONE;
}

static void track_wrong(marvin_retry_t *r, int by, double at)
{
    if (r->trk_wrong >= TRACK_WRONG)
        return;
    r->trk_wrong += by;
    r->trk_other = 0;
    rt_rlog(r, "retry: the track number told %.1f s of tape, but the tape there is another%s\n", at,
            r->trk_wrong >= TRACK_WRONG ? ": track numbers are not used any more" : "");
}

/* A picture showed for certain that the tape plays at pos: was the track number right? */
static void track_judge(marvin_retry_t *r, double now, double pos)
{
    double at, tol;
    const marvin_track_t t = r->trk_judged == r->read + 1 ? MARVIN_TRACK_NONE : track_plays(r, now, &at, &tol);
    if (t == MARVIN_TRACK_NONE)
        return;
    r->trk_judged = r->read + 1;
    if (t != MARVIN_TRACK_AWAY && t != MARVIN_TRACK_PAST && fabs(at - pos) < 2 * tol) {
        r->trk_wrong = 0;
        return;
    }
    track_wrong(r, 1, at);
}

/* The deck's answer. */
static void deck_track(marvin_retry_t *r, double now, const marvin_retry_deck_t *d, int winding)
{
    if (!d->atn_valid)
        return;
    const int32_t atn = dv_subcode_track_signed((uint32_t)d->atn);
    if (r->deck_atn_valid && atn == r->deck_atn)
        return;             /* (one that stands still is no news: a deck in blank tape says the last one again and again) */
    r->deck_atn_valid = 1;
    r->deck_atn = atn;
    rt_record_add(r, MARVIN_FR_ATN, atn, d->atn_bf, 0);
    tracks_t *k = &r->trk[TRACKS_DECK];
    const int plays = (r->phase == MARVIN_RETRY_IDLE || r->phase == MARVIN_RETRY_HOLDING) && !r->settling && r->n && now - r->last_push < 0.2;
    if (plays && r->map && !r->trk_frames)
        marvin_tapemap_track(r->map, r->pos, atn, d->atn_bf, TRACK_POLL_S);
    track_feed(r, TRACKS_DECK, atn, d->atn_bf, now);
    if (plays && r->trk_frames && k->n > 2 && (k->at == MARVIN_TRACK_AT || k->at == MARVIN_TRACK_AFTER) && r->pos - k->pos >= 0 && r->pos - k->pos < 10)
        marvin_dm_learn(&r->trk_lag, r->pos - k->pos);
    const double lag = track_lag(r);
    if (!winding || now - lag <= r->rew_t || k->went < 2 || !track_tells(k))
        return;
    /* TIME CODE tells the same: that is enough. Another place: its timecode is on the tape again there, the track number is not. */
    if (now - r->tc_fed_t < 1.5) {
        if (fabs(r->tc_place - k->pos) < 15 + 1.5 * marvin_dm_speed(&r->dm, r->way, NULL))
            return;
        if (!r->trk_tc_off)
            rt_rlog(r, "retry: TIME CODE is on the tape several times: %.1f s, by the track number %.1f s of tape\n", r->tc_place, k->pos);
        r->trk_tc_off = 1;
    }
    const int was = marvin_dm_moving(&r->dm);
    marvin_dm_seen(&r->dm, now, now - lag, k->pos, MARVIN_DM_BY_TRACK);
    if (!was && marvin_dm_moving(&r->dm))
        rt_aside_drop(r);
}

/* ---- the way ----------------------------------------------------------------- */

static double reread_found(const marvin_retry_t *r)
{
    return r->slow_found >= 0 && r->mode_speed[r->slow_found] > 0 ? r->mode_speed[r->slow_found] : 0;
}

/* The preroll for a way of winding: as set, or as learned from how far landings are off. */
double rt_preroll_for(marvin_retry_t *r, int way)
{
    if (r->cfg.preroll_s > 0)
        return r->cfg.preroll_s;
    double p = marvin_dm_preroll(&r->dm, way);
    /* the lead-in may have been too short for this deck */
    if (r->lead_failed > 0 && !r->joining)
        p += fmax(0, fmax(MARVIN_DM_LEAD_S, 2 * r->lead_failed) - marvin_dm_lead(&r->dm.l));
    if (!marvin_retry_plays_slow(r))
        return p;
    p += PREROLL_SLOW_S + rt_lead_len(r) - MARVIN_RETRY_SLOW_LEAD_S;
    /* room to measure the modes not known yet on the way (rt_survey()), as long as they are as fast as the one found */
    if (r->mode >= 0 && r->mode_speed[r->mode] == 0) {
        double room = 0;
        for (int i = 0; i < MARVIN_RETRY_SLOW_MODES; i++)
            room += r->mode_speed[i] == 0 ? SURVEY_MODE_S * reread_found(r) : 0;
        p += room > SURVEY_MAX_S ? SURVEY_MAX_S : room;
    }
    return p > MARVIN_RETRY_PREROLL_MAX ? MARVIN_RETRY_PREROLL_MAX : p;
}

/* The first operand of the searches from `first` on that is not known to fail, -1 none. */
static int search_way(const marvin_retry_t *r, int first)
{
    for (int i = 0; i < MARVIN_DM_OPS; i++)
        if (r->dm.l.way[first + i].ok >= 0)
            return first + i;
    return -1;
}

static int guessed(const marvin_retry_t *r, int way)
{
    int guess = 1;
    if (way >= 0)
        marvin_dm_speed(&r->dm, way, &guess);
    return guess;
}

static void plan_way(const marvin_retry_t *r, int way, marvin_plan_way_t *w)
{
    memset(w, 0, sizeof(*w));
    if (way < 0 || r->dm.l.way[way].ok < 0)
        return;
    w->v = marvin_dm_speed(&r->dm, way, NULL);
    w->dead = marvin_dm_dead(&r->dm, way);
    w->preroll = marvin_dm_preroll(&r->dm, way);
}

void rt_plan_deck(const marvin_retry_t *r, marvin_plan_deck_t *d)
{
    memset(d, 0, sizeof(*d));
    if (r->cfg.wind != MARVIN_RETRY_WIND_REW) {
        plan_way(r, search_way(r, MARVIN_DM_BACK), &d->back);
        plan_way(r, search_way(r, MARVIN_DM_FWD), &d->fwd);
    }
    if (r->cfg.wind != MARVIN_RETRY_WIND_SEARCH || !(d->back.v > 0)) {
        plan_way(r, MARVIN_DM_REW, &d->rew);
        plan_way(r, MARVIN_DM_FF, &d->ff);
    }
    const int slow = r->cfg.slow && !r->hdv;
    const double v = reread_found(r);
    d->speed = !slow ? 1.0 : v > 0 ? v : r->slow_speed > 0 ? r->slow_speed : 1.0 / 3;
    d->change = slow ? 3.5 : 0;
    d->after = slow ? rt_after_len(r) : ANCHOR_S;
    d->wear = r->cfg.gentle ? 3 : 1;
}

/* What winding back over dist was estimated to cost, by the way chosen and by the best other one (search against REW). */
static const char *back_why(const marvin_retry_t *r, double dist, int way, char *out, size_t cap)
{
    marvin_plan_deck_t d, other;
    rt_plan_deck(r, &d);
    other = d;
    const int rew = way == MARVIN_DM_REW;
    if (rew)
        other.rew.v = 0;
    else
        other.back.v = 0;
    if (rew)
        d.back.v = 0;
    else
        d.rew.v = 0;
    marvin_plan_how_t how, how2;
    const marvin_plan_cost_t a = marvin_plan_back(&d, dist, &how), b = marvin_plan_back(&other, dist, &how2);
    size_t o = 0;
    out[0] = 0;
    if (how != MARVIN_PLAN_PLAY)
        o = (size_t)snprintf(out, cap, "; est %.0f s (%.0f with wear)", a.time, a.total);
    if (how2 != MARVIN_PLAN_PLAY && o < cap)
        snprintf(out + o, cap - o, ", by %s %.0f s (%.0f)", rew ? "search" : "REW", b.time, b.total);
    else if (o < cap)
        snprintf(out + o, cap - o, ", no other way");
    return out;
}

/* Going back now: the bad places held, read in one sweep against a visit for each. */
static const char *sweep_why(const marvin_retry_t *r, char *out, size_t cap)
{
    double gaps[GAPS], end = 0;
    int places = 0;
    out[0] = 0;
    for (int i = r->sec_start; i <= r->sec_end && i < r->n && places <= GAPS; i++) {
        const slot_t *s = r->s[i];
        if (!rt_slot_bad(r, s))
            continue;
        if (!places || s->pos - end > ANCHOR_S) {
            if (places && places <= GAPS)
                gaps[places - 1] = s->pos - end;
            places++;
        }
        end = s->pos + s->dur;
    }
    if (places < 2 || places > GAPS)
        return out;
    marvin_plan_deck_t d;
    rt_plan_deck(r, &d);
    snprintf(out, cap, "; %d places: one sweep est %.0f s, a visit each %.0f s", places, marvin_plan_sweep(&d, gaps, places, 0.5).time,
             places * marvin_plan_visit(&d, 0.5).time);
    return out;
}

/* ---- the deck's own search to a place (a cue) */

int marvin_retry_cue(const marvin_retry_t *r, int64_t *to)
{
    *to = r->cue_value;
    return r->cue_kind;
}

/* What to tell a deck that can search by itself, for it to stand at pos. Only a number or timecode that no other tape read has: which of its places it
 * goes to is not known. 0: there is none. */
static int cue_for(const marvin_retry_t *r, double pos, int64_t *value)
{
    int32_t atn;
    int bf;
    if (!r->cues || !r->map || pos < 0 || r->cfg.wind != MARVIN_RETRY_WIND_AUTO)
        return 0;
    if ((r->cues & MARVIN_RETRY_CUE_TRACK) && r->trk_wrong < TRACK_WRONG && marvin_tapemap_track_at(r->map, pos, &atn, &bf)) {
        *value = atn;
        return MARVIN_RETRY_CUE_TRACK;
    }
    marvin_tapemap_place_t p;
    if ((r->cues & MARVIN_RETRY_CUE_TC) && marvin_tapemap_tc_at(r->map, pos, value) &&
        marvin_tapemap_by_tc(r->map, *value, -1, r->pos + 1, pos, 0, &p) && p.places == 1 && fabs(p.pos - pos) < 1.0)
        return MARVIN_RETRY_CUE_TC;
    return 0;
}

/* What a cue over dist s of tape costs, with the preroll; the time a deck is not known to take is a guess, so that it is tried. */
static marvin_plan_cost_t cue_cost(const marvin_retry_t *r, int way, double dist)
{
    marvin_plan_deck_t d;
    memset(&d, 0, sizeof(d));
    plan_way(r, way, &d.back);
    d.speed = 1;
    d.wear = r->cfg.gentle ? 3 : 1;
    return marvin_plan_back(&d, dist, NULL);
}

static int choose_back(const marvin_retry_t *r, double dist)
{
    marvin_plan_deck_t d;
    marvin_plan_how_t how;
    rt_plan_deck(r, &d);
    const int s = r->cfg.wind == MARVIN_RETRY_WIND_REW ? -1 : search_way(r, MARVIN_DM_BACK);
    if (s < 0)
        return MARVIN_DM_REW;
    if (r->cfg.wind == MARVIN_RETRY_WIND_SEARCH || !(d.rew.v > 0))
        return s;
    marvin_plan_back(&d, dist, &how);
    return how == MARVIN_PLAN_WIND ? MARVIN_DM_REW : s;
}

/* A cue back to the preroll before `target`, from `at`: 1 when that is possible, and cheaper than the way chosen. The capture's start is as far back
 * as it goes: no place before it has a number that was read. */
static int no_cue(marvin_retry_t *r, const char *why)
{
    if (r->cues && r->cue_no != why)
        rt_rlog(r, "retry: not by the deck's own search: %s\n", why);
    r->cue_no = why;
    return 0;
}

static int cue_back(marvin_retry_t *r, double at, double target)
{
    const int way = MARVIN_DM_CUE_BACK;
    if (r->dm.l.way[way].ok < 0)
        return no_cue(r, "it did not work before");
    if (at - target < -1.0)
        return no_cue(r, "the place is ahead");
    const double preroll = rt_preroll_for(r, way), pos = fmax(target - preroll, fmin(target, 0.1));
    int64_t value;
    const int kind = cue_for(r, pos, &value);
    if (!kind)
        return no_cue(r, r->cfg.wind != MARVIN_RETRY_WIND_AUTO ? "another way is set" : "no track number or timecode is there that no other place has");
    marvin_plan_deck_t d;
    rt_plan_deck(r, &d);
    /* (what the others cost is without the winds that miss; and a short one says little about how fast it can be) */
    if (r->dm.l.way[way].pairs >= CUES_TRIED && cue_cost(r, way, at - target).total > 1.3 * marvin_plan_back(&d, at - target, NULL).total)
        return no_cue(r, "it takes longer than the other ways");
    r->cue_no = NULL;
    r->way = way;
    r->cue_kind = kind;
    r->cue_value = value;
    r->cue_pos = pos;
    r->preroll = target - pos;
    return 1;
}

static void cue_log(const marvin_retry_t *r)
{
    char tc[24], to[48];
    if (r->cue_kind == MARVIN_RETRY_CUE_TRACK)
        snprintf(to, sizeof(to), "track number %lld", (long long)r->cue_value);
    else
        snprintf(to, sizeof(to), "TIME CODE %s", rt_tc_text(r, r->cue_value, tc, sizeof(tc)));
    rt_rlog(r, "retry: the deck is told to go by itself to %s, which is at %.1f s of tape\n", to, r->cue_pos);
}

/* The slot a read has to begin before. */
static int target_slot(const marvin_retry_t *r)
{
    if (r->joining)
        return r->n - 1;
    return r->need > r->first_bad && r->need < r->n ? rt_anchor_start(r, r->need) : r->sec_start;
}

/* HDV search pictures can have a clock that goes on from the last picture the deck played: it is where it would be by now had the deck played on from
 * there. A wind that moved the tape lands further on than that, or behind. */
static void clock_from(marvin_retry_t *r, int valid, int64_t key, double now)
{
    r->clock_valid = valid;
    r->clock_key = key;
    r->clock_t = now;
}

static int runs_on(const marvin_retry_t *r, int64_t key, double now)
{
    const double d = r->clock_valid ? rt_key_seconds(r, key, r->clock_key) : -1;
    return d > 0 && d < now - r->clock_t + 1.0;
}

/* What the track numbers say about the tape: how fast it was recorded, and, where they were never broken (bf 1), where it starts. */
static void tape_from_tracks(marvin_retry_t *r)
{
    const double rate = marvin_tapemap_track_rate(r->map);
    if (!(rate > 0) || r->trk_wrong >= TRACK_WRONG)
        return;
    marvin_dm_tape(&r->dm, rate / 300);
    const int known = r->dm.end_known[0];
    double start;
    if (!r->dm.end_known[0] && marvin_tapemap_by_track(r->map, 0, 1, &start) == MARVIN_TRACK_BEFORE && start <= 0)
        marvin_dm_tape_end(&r->dm, 0, start);
    if (!known && r->dm.end_known[0])
        rt_rlog(r, "retry: by the track numbers the tape starts %.1f s before the capture did\n", -r->dm.end_pos[0]);
}

static void way_begin(marvin_retry_t *r, double at)
{
    rt_wind_log(r);         /* (the one before, where it did not land) */
    r->cue_late = 0;
    if (r->map)
        tape_from_tracks(r);
    r->bot = 0;
    if (r->snd)
        rt_sound_forget(r->snd, r->snd->n);
    r->run_on = r->lead_in = r->probing = r->replay = 0;
    r->tl.fwd_t = r->tl.back_t = 0;
    r->phase = MARVIN_RETRY_REWINDING;
    r->wind_from = at;
    r->rew_t = r->play_t = r->way_t = 0;
    r->sent = r->steps = r->stopped_first = 0;
    r->coast = 0;
    r->stop_wait = 0;
    r->stop_done_t = 0;
    r->slow_key_valid = 0;
    r->back_from_t = 0;
    r->at_n = r->prints_n = r->cand_valid = r->at_sure = r->unsure = r->went_n = r->tc_went_n = r->key_jump = 0;
    r->tr_n = r->nr_n = 0;
    r->nr_valid = r->nr_valid && !r->nr_left[r->hdv != 0];
    r->nr_sure = 0;
    r->alien = 0;
    r->far_winds = r->far_n > 0;
    r->far_n = 0;
    r->follow_s = r->unread_s = r->after_s = 0;
    r->winds_n = 0;
    r->unanswered = 0;
    r->sk_nokey = r->sk_nofollow = r->sk_before = r->sk_nottape = 0;
    r->blind_s = 0;
    r->slow_measured = 0;
    r->matched = 0;
    r->cursor = -1;
    r->seek_s = 0;
    r->deck_state = MARVIN_RETRY_DECK_UNKNOWN;
    memset(r->trk, 0, sizeof(r->trk));
    r->trk_tc_off = r->trk_told = r->said_back = r->said_not = r->trk_other = 0;
    r->tc_fed_t = r->wait_from = 0;
    rt_slot_free(r->pend);
    r->pend = NULL;
    rt_slot_free(r->before);
    r->before = NULL;
    r->old_key = r->last_key;
    r->old_valid = r->last_key_valid;
    clock_from(r, r->last_key_valid, r->last_key, r->now);
}

/* Wind back from where the deck is now (`at` tape seconds) to a preroll before what has to be read. */
void rt_wind_back(marvin_retry_t *r, double now, double at)
{
    const slot_t *t = r->s[target_slot(r)];
    const double target = r->joining ? r->pos - ANCHOR_S : t->pos;
    double base = at - target;
    if (base < 0) base = 0;
    way_begin(r, at);
    r->way = choose_back(r, base);
    r->preroll = rt_preroll_for(r, r->way);
    /* never the same plan twice: what the last wind taught is in the model, and what it did not teach is made up for by going further */
    const int cue = r->reseeks + r->join_winds < 2 && cue_back(r, at, target);
    if (!cue && (r->reseeks > 0 || r->join_winds > 0))
        r->preroll += fmin(FURTHER_MAX_S, (r->reseeks + r->join_winds) * marvin_dm_speed(&r->dm, r->way, NULL));
    r->aim = target - r->preroll;
    r->dist_s = base + r->preroll;
    r->st.preroll_s = r->preroll;
    r->act = cue ? MARVIN_RETRY_ACT_CUE : r->way == MARVIN_DM_REW ? MARVIN_RETRY_ACT_REW : MARVIN_RETRY_ACT_SEARCH;
    char w[16], why[120], sweep[100];
    int guess;
    const double v = marvin_dm_speed(&r->dm, r->way, &guess);
    sweep[0] = 0;
    if (r->attempt <= 1 && !r->reseeks && !r->joining)
        sweep_why(r, sweep, sizeof(sweep));
    rt_rlog(r, "retry: section %llu attempt %d/%d%s: wind back %.1f s (deck at %.1f s, section at %.1f s, preroll %.1f s%s) by %s, "
               "%.1fx%s, runs on %.1f s%s%s%s\n", (unsigned long long)r->st.sections, r->attempt, rt_attempts_max(r),
            r->joining ? ", given up" : "", r->dist_s, at, target, r->preroll, r->cfg.preroll_s > 0 ? " set" : "",
            rt_way_name(r->way, w, sizeof(w)), v, guess ? " (guess)" : "", r->dm.l.way[r->way].run_on.mean,
            r->reseeks || r->join_winds ? " (again)" : "", back_why(r, base, r->way, why, sizeof(why)), sweep);
    if (cue)
        cue_log(r);
    rt_try_begin(r, now, r->way);
}

/* The cheapest way over `gap` s of tape that need not be read: what it costs, the way (-1: played) and its preroll. A landing past the place costs a wind
 * back: the preroll has room for one that is off as far as known, and with a speed not measured yet for a wind of twice that speed. */
static marvin_plan_cost_t choose_forward(marvin_retry_t *r, double gap, int *way, double *preroll)
{
    const int search = search_way(r, MARVIN_DM_FWD);
    marvin_plan_deck_t d;
    marvin_plan_how_t how;
    rt_plan_deck(r, &d);
    d.fwd.preroll = d.fwd.v > 0 ? fmax(rt_preroll_for(r, search), guessed(r, search) ? BLIND * gap : 0) : 0;
    d.ff.preroll = d.ff.v > 0 ? fmax(rt_preroll_for(r, MARVIN_DM_FF), guessed(r, MARVIN_DM_FF) ? BLIND * gap : 0) : 0;
    /* a way that cannot stop before the place is none */
    if (d.fwd.v > 0 && marvin_dm_least(&r->dm, search) > gap - marvin_dm_lead(&r->dm.l))
        d.fwd.v = 0;
    if (d.ff.v > 0 && marvin_dm_least(&r->dm, MARVIN_DM_FF) > gap - marvin_dm_lead(&r->dm.l))
        d.ff.v = 0;
    marvin_plan_cost_t c = marvin_plan_pass(&d, gap, &how);
    *way = how == MARVIN_PLAN_WIND ? MARVIN_DM_FF : how == MARVIN_PLAN_SEARCH ? search : -1;
    *preroll = how == MARVIN_PLAN_WIND ? d.ff.preroll : d.fwd.preroll;
    if (r->cues && r->dm.l.way[MARVIN_DM_CUE_FWD].ok >= 0) {
        const double pre = rt_preroll_for(r, MARVIN_DM_CUE_FWD);
        const marvin_plan_cost_t q = cue_cost(r, MARVIN_DM_CUE_FWD, gap - 2 * pre);      /* (as for a way back, whose preroll is tape read again) */
        if (gap > 2 * pre && q.total < c.total) {
            *way = MARVIN_DM_CUE_FWD;
            *preroll = pre;
            c = q;
        }
    }
    return c;
}

/* Forward over good tape to slot `to`, by search or FF. */
static void wind_forward(marvin_retry_t *r, int to, int way, double at, double preroll)
{
    r->need = to;
    const double target = r->s[rt_anchor_start(r, to)]->pos;
    way_begin(r, at);
    r->way = way;
    r->preroll = preroll;
    r->aim = target - r->preroll;
    r->dist_s = r->aim - at;
    r->act = way == MARVIN_DM_FF ? MARVIN_RETRY_ACT_FF : MARVIN_RETRY_ACT_SEARCH_FWD;
    if (marvin_dm_is_cue(way)) {
        r->cue_pos = r->aim;
        r->cue_kind = cue_for(r, r->aim, &r->cue_value);
        r->act = MARVIN_RETRY_ACT_CUE;
    }
    rt_try_begin(r, r->now, way);
    /* what the three ways over it cost: playing, forward search, FF */
    marvin_plan_deck_t d;
    rt_plan_deck(r, &d);
    d.fwd.preroll = d.ff.preroll = preroll;
    const double gap = target - at, play = gap * (1 + d.wear * MARVIN_PLAN_WEAR_HEADS);
    marvin_plan_deck_t one = d;
    one.ff.v = 0;
    const marvin_plan_cost_t fwd = marvin_plan_pass(&one, gap, NULL);
    one = d;
    one.fwd.v = 0;
    const marvin_plan_cost_t ff = marvin_plan_pass(&one, gap, NULL);
    char w[16];
    rt_rlog(r, "retry: section %llu attempt %d/%d: forward %.1f s to %s at %.1f s, by %s, %.1fx, preroll %.1f s; "
               "est with wear: playing %.0f, search %.0f, FF %.0f\n",
            (unsigned long long)r->st.sections, r->attempt, rt_attempts_max(r), r->dist_s,
            r->leaving || r->joining ? "the end of what is held" : "the next bad place", target, rt_way_name(way, w, sizeof(w)),
            marvin_dm_speed(&r->dm, way, NULL), r->preroll, play, d.fwd.v > 0 ? fwd.total : 0.0, d.ff.v > 0 ? ff.total : 0.0);
    if (marvin_dm_is_cue(way))
        cue_log(r);
}

/* The read is at tape position `at` and slot `to` is the next it has to read (bad, or the end of what is held): over the good tape between by search
 * or FF, where that is cheaper. Returns 1 when it winds. */
int rt_pass_on(marvin_retry_t *r, int to, double at)
{
    int way;
    double preroll;
    if (r->joining || r->join_pass)
        return 0;
    const double target = r->s[rt_anchor_start(r, to)]->pos;
    choose_forward(r, target - at, &way, &preroll);
    int64_t value;
    if (way >= 0 && marvin_dm_is_cue(way) && !cue_for(r, target - preroll, &value)) {
        const int cues = r->cues;       /* (nothing there to tell it: the best of the others) */
        r->cues = 0;
        choose_forward(r, target - at, &way, &preroll);
        r->cues = cues;
    }
    if (way < 0)
        return 0;
    wind_forward(r, to, way, at, preroll);
    return 1;
}

/* ---- giving up without loss ------------------------------------------------------ */

/* The way back to the end of what is held is over: from here on it is the tape. gap: s of tape missing there (< 0: not known). */
static void join_accept(marvin_retry_t *r, double gap)
{
    if (gap == 0 && !r->join_wait)
        rt_return_log(r, r->now);
    r->ret_t = 0;
    if (r->join_wait) {
        r->st.missing += r->wait_units;
        r->waited = r->wait_units + 1;      /* (rt_give_up() counted one; the timecodes there may say it better: count_missing()) */
        r->waited_pos = r->pos;
    }
    r->wait_units = r->nr_valid = r->skipped = 0;
    r->joining = r->join_winds = r->join_wait = r->join_moved = 0;
    rt_nw_free(r);
    rt_try_end(r, r->now, gap == 0 ? NULL : "the end of what is held was not reached");
    r->phase = MARVIN_RETRY_IDLE;
    r->at_n = 0;
    r->act = MARVIN_RETRY_ACT_NONE;
    if (r->settle_again && gap == 0 && r->n) {
        int seam = r->n;
        while (seam > 0 && r->s[seam - 1]->pos >= r->settle_pos - EPS)
            seam--;
        rt_settle_begin(r, seam, r->now);
    }
    r->settle_again = 0;
    if (gap == 0)
        return;
    /* how much is missing shows when what comes now goes to the file (count_missing()); where the end was never reached and nothing
     * may tell, something is */
    if (gap < 0)
        r->st.missing++;
    r->left = 1;
    r->left_pos = r->pos;
    char t[32];
    rt_rlog(r, "retry: the deck could not be brought back to the end of what was read, after %s\n",
            r->n ? rt_place_text(r, r->s[r->n - 1], t, sizeof(t)) : "the start");
}

/* HDV: the way back arrived at the end of what is held and no more pictures come: the GOP being read is the tape's last (it was taken off
 * again when a wind cut it short, or never complete), and no next one will close it. */
void rt_join_tail(marvin_retry_t *r)
{
    slot_t *g = r->pend;
    if (!g || !r->hdv || !r->joining || r->join_wait || r->phase != MARVIN_RETRY_SEEKING || r->at_n < 2 || !g->key_valid || !r->cand_valid ||
        r->at_pos + r->at_dur < r->pos - EPS)
        return;
    const double d = rt_key_seconds(r, g->key, r->cand_key);
    if (!(d > 0 && d <= 1.0))
        return;
    r->pend = NULL;
    g->pos = r->pos;
    g->complete = 1;
    g->edge = g->pos < r->edge_until - 1e-9;
    r->pos += g->dur;
    rt_slot_spool(r, g);
    if (rt_fifo_insert(r, r->n, g) != 0) {
        rt_slot_free(g);
    } else {
        rt_map_add(r, g);
        rt_mute_feed(r, g, 0, r->now);
    }
}

/* While the capture goes on: whether the deck plays tape again that was read before (a camera that rewound by itself at the tape's end and was told
 * to play; a deck that went astray). Looked at where the timecode does not go on, and only soon after
 * the engine drove the deck: what the user does with it is recorded as it comes. */
int rt_replays(marvin_retry_t *r, const marvin_retry_unit_t *u, double now_t)
{
    if (!u->key_valid || (u->hdv && !u->opens_gop))
        return 0;
    const double d = r->live_valid ? rt_key_seconds(r, u->key, r->live_key) : 1;
    const int follows = !r->live_valid || (d > 0 && d <= 1.0);
    r->live_key = u->key;
    r->live_valid = 1;
    if (!follows) {
        r->jump_left = now_t - r->busy_t > REPLAY_WITHIN_S ? 0 : u->hdv ? REPLAY_GOPS : REPLAY_UNITS;
        r->jump_pos = r->pos;
        if (!r->hdv && r->frozen_n == 0 && r->jump_left)
            r->replay_hits = 0;
    }
    if (!r->st.rewinds || !r->map || r->settling || r->pos - r->jump_pos > REPLAY_LOOK_S)
        r->jump_left = 0;
    if (r->jump_left <= 0)
        return 0;
    r->jump_left--;
    marvin_print_t now;
    marvin_tapemap_place_t p;
    if (u->hdv)
        marvin_print_hdv(u->data, u->len, &now);
    else
        marvin_print_dv(u->data, u->len, r->reenc == 1, &now);
    if (!now.n || !marvin_tapemap_by_print(r->map, &now, 1, -1, r->jump_pos - 0.5, r->pos, &p) || p.places != 1)
        return 0;
    r->replay_hits = r->replay_hits && p.pos > r->replay_at + 0.5 / r->fps && p.pos < r->replay_at + (u->hdv ? 1.0 : 0.2) ? r->replay_hits + 1 : 1;
    r->replay_at = p.pos;
    if (r->replay_hits < (u->hdv ? 2 : REPLAY_HITS))
        return 0;
    r->replay_hits = 0;
    /* what came since the jump (its pictures said nothing) is not new either */
    r->jump_left = 0;
    while (r->n > 1 && r->s[r->n - 1]->pos >= r->jump_pos - EPS) {
        slot_t *s = r->s[--r->n];
        r->held_bytes -= s->bytes;
        r->pos = s->pos;
        rt_slot_free(s);
    }
    marvin_tapemap_remove(r->map, r->pos - EPS, 1e18);
    r->run_valid = r->brk_n = 0;
    if (r->phase == MARVIN_RETRY_HOLDING) {
        r->sec_end = r->n - 1;
        if (r->first_bad > r->sec_end)
            r->phase = MARVIN_RETRY_IDLE;
        else if (r->last_bad > r->sec_end)
            r->last_bad = r->sec_end;
    }
    return 1;
}

/* The deck has to be brought back to the end of what is held, playing at normal speed. playing: it does play. */
void rt_join_begin(marvin_retry_t *r, double now, int playing)
{
    const int at_n = r->at_n;
    rt_return_begin(r, now, -1);
    r->joining = 1;
    r->join_winds = r->jumped = r->to_start = 0;
    r->phase = MARVIN_RETRY_SEEKING;
    r->matched = 0;
    r->steps = 0;
    r->slow_play = r->replay = 0;
    if (!playing) {
        rt_rlog(r, "retry: PLAY: the section is given up, back to the end of what is held\n");
        r->act = MARVIN_RETRY_ACT_PLAY;
        r->play_t = 0;
        r->at_n = 0;
    } else {
        r->at_n = at_n;
        r->play_t = r->seek_t = now;
    }
}

/* One more section in a row given up for what the deck did. */
void rt_count_given_up(marvin_retry_t *r)
{
    if (++r->given_up >= MARVIN_RETRY_PAUSE_AFTER && !r->st.paused) {
        r->st.paused = 1;
        rt_rlog(r, "retry: %d sections in a row given up for what the deck did: no more retries in this capture, it goes on without\n", r->given_up);
    }
}

/* The section is given up for what the deck does (not for damage that stays). */
void rt_give_up(marvin_retry_t *r, double now, const char *why)
{
    /* it never wound: the tape simply went on */
    const int went_on = r->went_on || (r->phase == MARVIN_RETRY_REWINDING && !r->took_wind && !r->as_lost && !r->joining) || (r->phase == MARVIN_RETRY_REWINDING && r->play_t <= 0 && !marvin_dm_moving(&r->dm) && !r->reseeks && !r->as_lost &&
                        r->deck_state != MARVIN_RETRY_DECK_BACK && now - r->last_push < 1.0);
    r->went_on = 0;
    const int playing = r->phase == MARVIN_RETRY_SEEKING && r->at_n >= 2 && now - r->last_push < 1.0;
    const int was_slow = r->slow_play;
    rt_try_why(r, "given up", why);
    if (!r->joining) {
        rt_try_end(r, now, why);
        record_dump(r, now);
    }
    if (r->joining) {
        /* All was tried. What the deck does now is not in our hands: nothing goes to the file until it is the tape again (seek_slot()). */
        if (aside_is_tape(r) && rt_aside_commit(r, now)) {
            r->dm.winding = 0;
            join_accept(r, 0);
            return;
        }
        rt_try_end(r, now, "the end of what is held was not reached");
        rt_aside_drop(r);
        r->join_wait = 1;
        r->back_most = before_most(r, now);
        r->tl.fallbacks[FB_WAIT]++;
        r->phase = MARVIN_RETRY_SEEKING;
        r->act = MARVIN_RETRY_ACT_NONE;
        r->matched = r->at_n = r->at_sure = r->unsure = 0;
        r->dm.winding = 0;
        r->st.missing++;
        rt_rlog(r, "retry: the deck does not come back to the end of what was read (%s): waiting for tape that goes on\n", why);
        record_dump(r, now);
        return;
    }
    if (r->leaving) {
        /* the section was done, only the way on failed */
        rt_aside_drop(r);
        rt_count_given_up(r);
        rt_attempt_end(r, now, 0);
        return;
    }
    r->tl.fallbacks[FB_GIVEN_UP]++;
    rt_count_failed(r, why);
    rt_count_given_up(r);
    r->slow_play = 0;
    const int kept = went_on && rt_aside_commit(r, now);
    rt_section_close(r);
    if (kept)
        return;
    rt_join_begin(r, now, playing && !was_slow);
}

/* ---- a recording after the end of what is held ----------------------------------------- */

/* The deck plays tape after the end of what is held that was not read yet, at timecode `key` and `pos` or so. Its timecodes can be those of held tape
 * too: until a wind has left it, they are places there. */
static void after_end(marvin_retry_t *r, int64_t key, double pos)
{
    /* (before another wind it was told only where the deck may be) */
    r->nr_known = (!r->reseeks && !r->joining) || (r->nr_valid && r->nr_known);
    r->nr_valid = 1;
    r->nr_sure = 0;
    r->nr_last = r->nr_key[0] = r->nr_key[1] = key;
    r->nr_left[0] = r->nr_left[1] = 0;
    r->nr_t[0] = r->nr_t[1] = r->now;
    r->nr_pos = pos;
}

/* Told to wind back at the end of what is held, the deck still plays, at timecode (HDV: TIME CODE) tc: is that of another recording than what is held
 * there? That goes on by no more than the time gone by since (less in blank tape, or in slow play), give or take what an answer is old. */
static int past_end_by_tc(const marvin_retry_t *r, int64_t tc, double now)
{
    int64_t end;
    if (!r->n || !r->map || !r->cmd_played || marvin_dm_dir(r->way) > 0 || marvin_dm_moving(&r->dm) || r->wind_from < r->pos - AT_END_S ||
        !marvin_tapemap_tc_at(r->map, r->s[r->n - 1]->pos, &end))
        return 0;
    const double on = r->wind_from + (now - r->rew_t) - r->s[r->n - 1]->pos;
    const double d = (tc - end) / rt_key_rate_tc(r);
    return d < -OTHER_REC_S || d > on + OTHER_REC_S;
}

/* Whether this timecode, seen while the deck winds back (by_tc: of TIME CODE), is still of that recording: it has come down to it without a jump.
 * *pos: where. */
static int still_after_end(marvin_retry_t *r, int64_t key, int by_tc, double *pos)
{
    if (!r->nr_valid || r->nr_left[by_tc])
        return 0;
    const double rate = rt_key_rate_tc(r), up = (key - r->nr_key[by_tc]) / rate;
    if (key > r->nr_last || up > 1.0 || -up > reach(r->now - r->nr_t[by_tc])) {
        r->nr_left[by_tc] = 1;
        return 0;
    }
    r->nr_key[by_tc] = key;
    r->nr_t[by_tc] = r->now;
    *pos = fmax(r->pos, r->nr_pos - (r->nr_last - key) / rate);
    return 1;
}

/* ---- commands ----------------------------------------------------------------------- */

static void hand_out(marvin_retry_t *r, double now, marvin_retry_action_t a)
{
    if (a == MARVIN_RETRY_ACT_REW || a == MARVIN_RETRY_ACT_SEARCH || a == MARVIN_RETRY_ACT_FF || a == MARVIN_RETRY_ACT_SEARCH_FWD || a == MARVIN_RETRY_ACT_CUE) {
        const int forward = marvin_dm_dir(r->way) > 0;
        if (a == MARVIN_RETRY_ACT_SEARCH)
            r->sent_op = marvin_retry_search_op(r->way);
        else if (a == MARVIN_RETRY_ACT_SEARCH_FWD)
            r->sent_op = marvin_retry_search_fwd_op(r->way - MARVIN_DM_FWD);
        r->rew_t = now;
        if (!r->low_valid) {
            r->low_live = now - r->last_push < 0.5;
            r->low_fwd = 0;
        }
        rt_unverified(r);
        r->deck_state = MARVIN_RETRY_DECK_UNKNOWN;
        r->tc_at_cmd = r->deck_tc;
        r->cmd_played = r->says != MARVIN_RETRY_DECK_STOPPED && r->says != MARVIN_RETRY_DECK_BACK;
        marvin_dm_wind(&r->dm, now, r->way, r->wind_from);
        marvin_dm_cue(&r->dm, r->cue_pos);
        if (r->hdv && !r->nr_valid && r->deck_tc_valid && now - r->deck_tc_t < 1.5 && past_end_by_tc(r, r->deck_tc, now))
            after_end(r, r->deck_tc, r->wind_from);
        if (!r->sent++) {
            if (forward) {
                r->st.forwards++;
            } else {
                r->st.rewinds++;
                r->st.searches += a == MARVIN_RETRY_ACT_SEARCH;
            }
            r->read++;
        }
    } else if (a == MARVIN_RETRY_ACT_PLAY) {
        if (!r->replay && r->play_t <= 0) {     /* (not where the wind ended) */
            r->play_t = now;
            marvin_dm_play(&r->dm, now);
        }
        r->replay = 0;
        if (r->rew_t > 0 && (r->low_wind != r->read || r->low_more))
            low_wound(r, now);
        r->low_more = 0;
        r->seek_t = r->last_push = now;
        memset(r->trk, 0, sizeof(r->trk));
        r->tr_n = r->trk_other = 0;
        r->slow_play = marvin_retry_plays_slow(r) || marvin_retry_slow_mode(r) >= 0;
        r->tl.way = !r->slow_play ? MARVIN_RETRY_SLOW_MODES + 1 : r->mode >= 0 ? r->mode
                  : r->slow_found >= 0 ? r->slow_found : MARVIN_RETRY_SLOW_MODES;
        if (r->slow_found >= 0 && !r->join_pass && !r->joining)
            r->mode_mask |= 1u << (r->mode >= 0 ? r->mode : r->slow_found);
        r->probing = r->mode >= 0 && !r->join_pass && !r->joining && r->mode_speed[r->mode] == 0;
        r->lead_in = marvin_retry_plays_slow(r) && !r->probing;
    } else if (a == MARVIN_RETRY_ACT_PLAY_ON) {
        r->on_t = r->settling ? now : 0;
        r->on_told = 1;
        rt_rlog(r, "retry: PLAY on at the tape's speed: %s\n", r->no_slow ? "slow play is over" : "the damage is read");
        r->lead_in = 0;
        r->back_from_t = r->cfg.slow && !r->no_slow ? now : 0;
        r->back_pos = r->coast && r->cursor >= 0 && r->cursor < r->n ? r->s[r->cursor]->pos + r->s[r->cursor]->dur : r->pos;
        r->slow_play = 0;
        r->settle_t = r->coast_t = r->tl.back_t = now;
    } else if (a == MARVIN_RETRY_ACT_STOP || a == MARVIN_RETRY_ACT_PAUSE) {
        rt_rlog(r, "retry: %s, then %s: PLAY alone did not do it\n", a == MARVIN_RETRY_ACT_STOP ? "STOP" : "PAUSE",
                r->after_stop == MARVIN_RETRY_ACT_PLAY ? "PLAY" : "the wind again");
        if (r->play_t <= 0)
            marvin_dm_play(&r->dm, now); /* this ends the wind */
        r->act = r->after_stop;          /* once this was answered, and settled */
        r->stop_wait = 1;
        r->stop_done_t = 0;
    }
}

static void setup_add(marvin_retry_t *r, double now, int what, int way, double x, double err, int64_t n);

/* An action was handed out. */
void rt_handed_out(marvin_retry_t *r, double now, marvin_retry_action_t a)
{
    hand_out(r, now, a);
    if (a == MARVIN_RETRY_ACT_CUE)
        setup_add(r, now, MARVIN_FR_G_CUE, r->cue_kind, r->cue_pos, 0, r->cue_value);
    marvin_fr_t e;
    memset(&e, 0, sizeof(e));
    e.t = now;
    e.kind = MARVIN_FR_COMMAND;
    e.a = a;
    e.b = a == MARVIN_RETRY_ACT_SEARCH || a == MARVIN_RETRY_ACT_SEARCH_FWD ? (int)r->sent_op : 0;
    marvin_flightrec_add(r->fr, &e);
    e.kind = MARVIN_FR_PLACE;
    e.a = e.b = 0;
    e.x = marvin_dm_where(&r->dm, now, &e.err, NULL);
    marvin_flightrec_add(r->fr, &e);
}

/* What became of a unit, for the flight recorder. */
void rt_record(marvin_retry_t *r, const marvin_retry_unit_t *u, double now, marvin_fr_fate_t fate)
{
    marvin_fr_t e;
    memset(&e, 0, sizeof(e));
    e.t = now;
    e.kind = MARVIN_FR_UNIT;
    e.fate = fate;
    e.hdv = u->hdv;
    e.opens_gop = u->opens_gop;
    e.damaged = u->hdv ? u->damaged != 0 : 0;
    e.lost_before = u->lost_before;
    e.key_valid = u->key_valid;
    e.key = u->key_valid ? u->key : 0;
    e.clock_valid = u->clock_valid;
    e.clock = u->clock_valid ? u->clock : 0;
    e.len = (uint32_t)u->len;
    marvin_print_t p;
    memset(&p, 0, sizeof(p));
    if (u->hdv && u->picture)
        marvin_print_hdv(u->data, u->len, &p);
    else if (!u->hdv)
        marvin_print_dv(u->data, u->len, r->reenc == 1, &p);
    for (int i = 0; i < p.n; i++)
        e.print = e.print * 16777619u ^ p.h[i];
    if (u->hdv) {
        e.a = (u->dts_valid ? 0 : MARVIN_FR_U_NO_DTS) | (u->picture ? 0 : MARVIN_FR_U_NOT_PICTURE);
    } else {
        uint8_t map[MARVIN_DV_BLOCKS_MAX];
        const size_t n = u->len / DV_BLOCK_SIZE;
        if (n <= MARVIN_DV_BLOCKS_MAX && dv_error_block_map(u->data, u->len, NULL, r->reenc != 0, map) > DV_BLOCK_SUSPECT)
            for (size_t b = 0; b < n; b++)
                if (map[b] > DV_BLOCK_SUSPECT)
                    e.damaged |= b % DV_SEQ_BLOCKS >= 6 && (b % DV_SEQ_BLOCKS - 6) % 16 == 0 ? 1 << 14 : 1 << (b / DV_SEQ_BLOCKS % 12);
    }
    /* whether it is the picture the tape has there: enough to make it up again, and runs of units stay short to write */
    marvin_tapemap_place_t at;
    marvin_print_t was;
    if (u->key_valid && (!u->hdv || u->opens_gop) && p.n && !e.damaged && r->map &&
        marvin_tapemap_by_key(r->map, u->key, -1e9, 1e18, r->pos, 1e9, &at) && marvin_tapemap_print_at(r->map, at.pos, &was) && was.n &&
        marvin_print_match(&was, &p) < 0.25)
        e.a |= MARVIN_FR_U_OTHER;
    marvin_flightrec_add(r->fr, &e);
}

void rt_record_add(marvin_retry_t *r, marvin_fr_kind_t kind, int a, int b, double x)
{
    marvin_fr_t e;
    memset(&e, 0, sizeof(e));
    e.t = r->now;
    e.kind = kind;
    e.a = a;
    e.b = b;
    e.x = x;
    marvin_flightrec_add(r->fr, &e);
}

static void setup_add(marvin_retry_t *r, double now, int what, int way, double x, double err, int64_t n)
{
    marvin_fr_t e;
    memset(&e, 0, sizeof(e));
    e.t = now;
    e.kind = MARVIN_FR_SETUP;
    e.a = what;
    e.b = way;
    e.x = x;
    e.err = err;
    e.key = n;
    marvin_flightrec_add(r->fr, &e);
}

/* The settings, and what is known now: what a playback of the record needs when it begins in mid-capture. */
void rt_record_setup(marvin_retry_t *r, double now)
{
    const marvin_retry_cfg_t *c = &r->cfg;
    const struct { int what; double x; } set[] = {
        { MARVIN_FR_G_ATTEMPTS, c->attempts }, { MARVIN_FR_G_WINDOW, c->window_s }, { MARVIN_FR_G_JOIN_SET, c->join_s },
        { MARVIN_FR_G_PREROLL, c->preroll_s }, { MARVIN_FR_G_IGNORE, c->ignore_s }, { MARVIN_FR_G_MODE, c->mode }, { MARVIN_FR_G_WIND, c->wind },
        { MARVIN_FR_G_SLOW, r->slow_asked }, { MARVIN_FR_G_TRIGGER, c->trigger }, { MARVIN_FR_G_GENTLE, c->gentle }, { MARVIN_FR_G_FPS, r->fps },
    };
    for (size_t i = 0; i < sizeof(set) / sizeof(set[0]); i++)
        setup_add(r, now, set[i].what, 0, set[i].x, 0, 0);
    setup_add(r, now, MARVIN_FR_G_JOIN, r->given_up, r->join, 0, r->st.paused);
    for (int w = 0; w < MARVIN_DM_WAYS; w++) {
        const marvin_dm_way_t *d = &r->dm.l.way[w];
        if (d->ok)
            setup_add(r, now, MARVIN_FR_G_OK, w, d->ok, 0, 0);
        const marvin_dm_est_t *const est[] = { &d->v, &d->start, &d->run_on, &d->play, &d->miss };
        for (int i = 0; i < 5; i++)
            if (est[i]->n)
                setup_add(r, now, MARVIN_FR_G_V + i, w, est[i]->mean, est[i]->spread, est[i]->n);
        if (!d->v.n && d->pairs)
            setup_add(r, now, MARVIN_FR_G_V, w, marvin_dm_speed(&r->dm, w, NULL), 0, 1);
    }
    const marvin_dm_est_t *const rest[] = { &r->dm.l.tc_lag, &r->dm.l.slow_move, &r->dm.l.back_move };
    for (int i = 0; i < 3; i++)
        if (rest[i]->n)
            setup_add(r, now, MARVIN_FR_G_TC_LAG + i, 0, rest[i]->mean, rest[i]->spread, rest[i]->n);
    for (int w = 0; w < MARVIN_DM_WAYS; w++) {
        const marvin_dm_way_t *d = &r->dm.l.way[w];
        for (int k = d->runs < MARVIN_DM_PAIRS ? d->runs : MARVIN_DM_PAIRS; k > 0; k--) {
            const int i = (d->runs - k) % MARVIN_DM_PAIRS;
            setup_add(r, now, MARVIN_FR_G_RUN, w, d->run_v[i], d->run_d[i], 0);
        }
    }
    for (int ff = 0; ff < 2; ff++) {
        const marvin_dm_profile_t *p = &r->dm.l.profile[ff];
        for (int i = 0; i < MARVIN_DM_UPS; i++)
            if (p->up[i].n)
                setup_add(r, now, MARVIN_FR_G_PROFILE, 32 * ff + i, p->up[i].mean, p->up[i].spread, p->up[i].n);
        for (int i = 0; i < MARVIN_DM_NEARS; i++)
            if (p->ahead[i].n)
                setup_add(r, now, MARVIN_FR_G_PROFILE, 32 * ff + 16 + i, p->ahead[i].mean, p->ahead[i].spread, p->ahead[i].n);
    }
    setup_add(r, now, MARVIN_FR_G_CUES, 0, r->cues, 0, 0);
    if (r->dm.l.lead > 0 || r->dm.l.lead_short > 0)
        setup_add(r, now, MARVIN_FR_G_LEAD, 0, r->dm.l.lead, r->dm.l.lead_short, r->dm.l.lead_n);
    for (int i = 0; i < 2; i++)
        if (r->dm.end_known[i])
            setup_add(r, now, MARVIN_FR_G_END, i, r->dm.end_pos[i], 0, 0);
    if (r->dm.tape_known)
        setup_add(r, now, MARVIN_FR_G_TAPE, 0, r->dm.tape_x, 0, 0);
}

/* What ends a wind that PLAY did not end: STOP, then PLAY; PAUSE, then PLAY. 0: all tried. */
static int next_brake(marvin_retry_t *r)
{
    if (r->steps >= 2)
        return 0;
    r->tl.fallbacks[r->steps ? FB_PAUSE : FB_STOP]++;
    r->act = r->steps++ ? MARVIN_RETRY_ACT_PAUSE : MARVIN_RETRY_ACT_STOP;
    r->after_stop = MARVIN_RETRY_ACT_PLAY;
    return 1;
}

/* The way of winding does not work on this deck. */
static void way_fails(marvin_retry_t *r)
{
    r->dm.l.way[r->way].ok = -1;
    r->tl.fallbacks[FB_WAY]++;
    rt_try_why(r, "refused, or not answered", "refused, or not answered");
    if (r->leaving && marvin_dm_dir(r->way) > 0)
        r->leaving = 1;         /* (another way may do better than playing all of it) */
    r->dm.winding = 0;          /* no wind: what follows says nothing about where one lands */
    if (r->sent) {
        if (marvin_dm_dir(r->way) > 0) {
            r->st.forwards -= r->st.forwards > 0;
        } else if (r->way != MARVIN_DM_REW) {
            r->st.rewinds -= r->st.rewinds > 0;
            r->st.searches -= r->st.searches > 0;
        }
    }
}

/* A place before the capture's start is only worked out from the timecode: no tape there was read. One far from where the deck can be is more likely a
 * recording not read yet, whose timecode starts at 0 again. */
static int far_fetched(const marvin_retry_t *r, double pos, double now)
{
    /* the tape's start was reached, or the wind before led to the same: it is before the capture's start */
    if (r->at_start || r->far_winds)
        return 0;
    double err;
    const double x = marvin_dm_where(&r->dm, now, &err, NULL);
    return pos < -1.0 && (r->key_jump || fabs(pos - x) > err + 10);
}

/* TIME CODE, TRANSPORT STATE and the bus, each tick. */
void rt_deck_says(marvin_retry_t *r, double now, const marvin_retry_deck_t *d)
{
    marvin_fr_t e;
    memset(&e, 0, sizeof(e));
    e.t = now;
    const int winding = r->phase == MARVIN_RETRY_REWINDING && r->rew_t > 0 && r->play_t <= 0;
    const int flags = (d->can_send ? 0 : MARVIN_FR_F_BUSY) | (d->at_start ? MARVIN_FR_F_AT_START : 0) | (d->slow_now ? MARVIN_FR_F_SLOW_NOW : 0) |
                      (d->slow ? MARVIN_FR_F_SLOW : 0) | (d->signal ? 0 : MARVIN_FR_F_NO_SIGNAL) | (d->tc_valid ? 0 : MARVIN_FR_F_NO_TC);
    if (flags != r->fr_flags) {
        r->fr_flags = flags;
        e.kind = MARVIN_FR_FLAGS;
        e.a = flags;
        marvin_flightrec_add(r->fr, &e);
        e.a = 0;
    }
    if (d->cmd_failed) {
        e.kind = MARVIN_FR_ANSWER;
        e.a = d->cmd_failed;
        marvin_flightrec_add(r->fr, &e);
        e.a = 0;
    }
    if (d->at_start && r->ver_ok)
        rt_unverified(r);
    if (d->bus_reset) {
        e.kind = MARVIN_FR_RESET;
        marvin_flightrec_add(r->fr, &e);
        r->reset_t = now;
    }
    const int st = d->winding ? MARVIN_RETRY_DECK_BACK : d->state;
    r->says = st;
    if (d->cues != r->cues) {
        r->cues = d->cues;
        rt_rlog(r, "retry: the deck says that it can search by itself to: %s\n", r->cues == (MARVIN_RETRY_CUE_TC | MARVIN_RETRY_CUE_TRACK) ? "a track number, a timecode"
                : r->cues & MARVIN_RETRY_CUE_TRACK ? "a track number" : r->cues ? "a timecode" : "nothing");
        setup_add(r, now, MARVIN_FR_G_CUES, 0, r->cues, 0, 0);
    }
    rt_tracks_log(r);
    if ((d->winding || d->state_t > r->rew_t + 0.2) && st != r->deck_state) {
        e.kind = MARVIN_FR_STATE;
        e.a = st;
        marvin_flightrec_add(r->fr, &e);
        r->deck_state = st;
        r->deck_state_t = now;
        if (st == MARVIN_RETRY_DECK_BACK || st == MARVIN_RETRY_DECK_FORWARD)
            rt_unverified(r);
        r->said_back |= st == MARVIN_RETRY_DECK_BACK;
    }
    if (winding && d->state_t > r->rew_t + 2.5)
        r->said_not |= st == MARVIN_RETRY_DECK_PLAYING || st == MARVIN_RETRY_DECK_STOPPED || st == MARVIN_RETRY_DECK_PAUSED;
    deck_track(r, now, d, winding);
    if (!d->tc_valid)
        return;
    const int news = !r->deck_tc_valid || d->tc_frames != r->deck_tc;
    const int64_t was_tc = r->deck_tc_valid ? r->deck_tc : d->tc_frames;
    if (news) {
        e.kind = MARVIN_FR_TC;
        e.key = d->tc_frames;
        marvin_flightrec_add(r->fr, &e);
    }
    /* further in this time than any deck winds: another recording's timecode */
    const int jump = winding && news && fabs((double)(d->tc_frames - was_tc)) / rt_key_rate_tc(r) > reach(now - fmax(r->deck_tc_new_t, r->rew_t));
    r->key_jump |= jump;
    r->deck_tc = d->tc_frames;
    if (news || !r->deck_tc_valid)
        r->deck_tc_new_t = now;
    r->deck_tc_t = now;
    r->deck_tc_valid = 1;
    if (!news || !r->map)
        return;
    if (winding && r->wind_from >= r->pos - AT_END_S) {
        /* (HDV search pictures have no timecode of the tape: TIME CODE tells where it still plays; the last answer before the command, and any that go on) */
        const int plays = d->tc_frames > was_tc && !jump && !marvin_dm_moving(&r->dm);
        if (r->hdv)
            r->nr_n = plays ? r->nr_n + 1 : 0;
        if (r->nr_valid ? plays && !r->nr_left[1] && d->tc_frames > r->nr_last && (r->hdv || (d->tc_frames - r->nr_last) / rt_key_rate_tc(r) < 1.0)
                        : r->hdv && r->nr_n >= ALIEN_RUN && past_end_by_tc(r, d->tc_frames, now))
            after_end(r, d->tc_frames, r->wind_from + (now - r->rew_t));
    }
    marvin_tapemap_place_t p;
    /* Told to wind back at the end of what is held, not seen to move yet, and the timecode is another recording's: the one before it on the tape, if the
     * tape has that timecode where a wind can have got to by now; else the deck still played, and the next one began. (Only where TIME CODE told a place
     * of the held tape until now: some decks answer with a counter of their own.) */
    const double seen_ago = r->tc_place_t > 0 ? now - r->tc_place_t : 99;
    const double least = winding ? fmax(r->wind_from - reach(now - r->rew_t), seen_ago < 3 ? r->tc_place - reach(seen_ago) : -NEAR_S) : -NEAR_S;
    if (winding && !r->nr_valid && seen_ago < 3 && past_end_by_tc(r, d->tc_frames, now) &&
        !marvin_tapemap_by_tc(r->map, d->tc_frames, least, r->pos, r->wind_from, 1, &p))
        after_end(r, d->tc_frames, r->wind_from + (now - r->rew_t));
    const int still = winding && !marvin_dm_moving(&r->dm);  /* (a wind is not believed from a place that it cannot have got to) */
    const int playing = r->n && r->phase <= MARVIN_RETRY_HOLDING;
    /* where this answer is: nearest to where the last one was, in whichever recording that is */
    const tracks_t *trk = &r->trk[TRACKS_DECK];
    const int by_track = winding && trk->went && now - trk->t < 1.5 && track_tells(trk);
    const double near_pos = by_track ? trk->pos : seen_ago < 3 ? r->tc_place : marvin_dm_where(&r->dm, now, NULL, NULL);
    r->tc_place_t = 0;
    if (winding && marvin_dm_dir(r->way) < 0 && still_after_end(r, d->tc_frames, 1, &p.pos)) {
        r->tc_place = p.pos;
        r->tc_place_t = now;
    } else if (marvin_tapemap_by_tc(r->map, d->tc_frames, still && marvin_dm_dir(r->way) < 0 ? least : -NEAR_S, r->pos + 60, playing ? r->pos : near_pos, NEAR_S, &p) &&
               !(playing && fabs(p.pos - r->pos) > reach(0) + r->dm.l.tc_lag.mean)) {     /* (else a recording that has only just begun) */
        r->tc_place = p.pos;
        r->tc_place_t = now;
    }
    const double lag = r->hdv ? 0 : r->dm.l.tc_lag.mean;
    /* an old answer, of the tape still playing, is behind where the wind began too: it has to go the way of the wind (forward: faster than play) */
    const int goes = marvin_dm_dir(r->way > 0 ? r->way : 0) < 0
                         ? d->tc_frames < was_tc
                         : (double)(d->tc_frames - r->tc_at_cmd) / rt_key_rate_tc(r) > 1.5 * (now - r->rew_t) + 1;
    r->tc_went_n = goes && winding && !jump ? r->tc_went_n + 1 : 0;     /* (a jump is a step from one recording to another, whichever way) */
    if (winding && now - lag > r->rew_t && r->tc_went_n >= 2) {
        if (r->tc_place_t == now && !r->trk_tc_off && (by_track ? fabs(p.pos - trk->pos) < 60 : !far_fetched(r, p.pos, now))) {
            const int was = marvin_dm_moving(&r->dm);
            if (marvin_dm_seen(&r->dm, now, now - lag, p.pos, MARVIN_DM_BY_TIMECODE))
                r->tc_fed_t = now;
            if (!was && marvin_dm_moving(&r->dm))
                rt_aside_drop(r);
        }
    } else if (!r->hdv && (r->phase == MARVIN_RETRY_IDLE || r->phase == MARVIN_RETRY_HOLDING) && !r->settling && r->n &&
               now - r->last_push < 0.2 && marvin_tapemap_by_tc(r->map, d->tc_frames, r->pos - 20, r->pos + 1, r->pos, 1, &p)) {
        const double l = r->pos - p.pos;
        if (l >= 0 && l < 10)
            marvin_dm_learn(&r->dm.l.tc_lag, l);
    }
}

/* REWINDING, each tick: is it time for PLAY, did the deck do what it should? */
void rt_wind_tick(marvin_retry_t *r, double now, const marvin_retry_deck_t *d)
{
    if (r->act != MARVIN_RETRY_ACT_NONE)
        return;
    const int forward = marvin_dm_dir(r->way) > 0;
    const marvin_retry_action_t again = r->way == MARVIN_DM_REW ? MARVIN_RETRY_ACT_REW : r->way == MARVIN_DM_FF ? MARVIN_RETRY_ACT_FF
                                   : marvin_dm_is_cue(r->way) ? MARVIN_RETRY_ACT_CUE : forward ? MARVIN_RETRY_ACT_SEARCH_FWD : MARVIN_RETRY_ACT_SEARCH;
    const int cue = marvin_dm_is_cue(r->way);
    char w[16];
    if (r->rew_t > 0 && (d->cmd_failed ? d->cmd_failed != MARVIN_RETRY_CMD_REFUSED : d->can_send && now > r->rew_t))
        r->took_wind = 1;
    /* (a cue is answered once it is there: a long one not within the time that a command has) */
    if (cue && r->rew_t > 0 && d->cmd_failed == MARVIN_RETRY_CMD_NO_ANSWER && !r->cue_late++)
        rt_rlog(r, "retry: no answer to the search %.1f s after the command: it may be on its way still\n", now - r->rew_t);
    if (d->cmd_failed && r->rew_t > 0 && !(cue && d->cmd_failed == MARVIN_RETRY_CMD_NO_ANSWER)) {
        if (d->cmd_failed == MARVIN_RETRY_CMD_NO_ANSWER && r->sent < 2) {
            r->look_t = now + 1.5;      /* look first: it may have worked */
            return;
        }
        rt_rlog(r, "retry: %s %s: not tried again\n", rt_way_name(r->way, w, sizeof(w)),
                d->cmd_failed == MARVIN_RETRY_CMD_REFUSED ? "refused" : "not answered");
        way_fails(r);
        if (forward)
            r->act = MARVIN_RETRY_ACT_PLAY, r->phase = MARVIN_RETRY_SEEKING;  /* over the good tape at normal speed */
        else if (r->way == MARVIN_DM_REW)
            rt_give_up(r, now, "the deck refused or did not answer the command");
        else
            rt_wind_back(r, now, r->wind_from);
        return;
    }
    if (r->rew_t <= 0)
        return;
    const double t = now - r->rew_t;
    if (cue && d->can_send && r->deck_state == MARVIN_RETRY_DECK_PAUSED && r->deck_state_t > r->rew_t + 0.5) {
        char tc[24], trk_text[24] = "not told";
        if (r->deck_atn_valid)
            snprintf(trk_text, sizeof(trk_text), "%d", (int)r->deck_atn);
        rt_rlog(r, "retry: the deck stands where it was told to go after %.1f s; its last answers: TIME CODE %s, track number %s\n", t,
                r->deck_tc_valid ? rt_tc_text(r, r->deck_tc, tc, sizeof(tc)) : "not told", trk_text);
        r->act = MARVIN_RETRY_ACT_PLAY;
        r->phase = MARVIN_RETRY_SEEKING;
        r->seek_s = 0;
        r->prev_len = 0;
        return;
    }
    /* a command not answered yet (a refusal can take 8 s, silence 10 s) is no sign of anything: what the deck failed to do counts from
     * the answer on */
    const double since_answer = now - fmax(r->rew_t, r->answered_t);
    const int moving = marvin_dm_moving(&r->dm);
    const int says = r->deck_state == (forward ? MARVIN_RETRY_DECK_FORWARD : MARVIN_RETRY_DECK_BACK);
    if (r->look_t > 0 && now >= r->look_t && d->can_send) {
        r->look_t = 0;
        if (!moving && !says) {
            rt_surprise(r, now, "the command to wind was lost or not answered: sent again");
            r->act = again;
            return;
        }
    }
    if (r->reset_t > r->rew_t && !moving && !says && r->look_t <= 0 && r->sent < 3) {
        r->reset_t = 0;
        r->look_t = now + 1.5;
    }
    /* (not before the deck can have answered and come to rest: until then it may be what is left of an earlier wind) */
    if (d->at_start && !forward && since_answer > 2.5) {
        rt_rlog(r, "retry: at the tape start after %.1f s of winding\n", t);
        r->act = MARVIN_RETRY_ACT_PLAY;
        r->phase = MARVIN_RETRY_SEEKING;
        r->at_start = r->bot = 1;
        return;
    }
    /* accepted, but it plays on: pictures come that go on from the tape held, and nothing says that it winds */
    /* (DV pictures that go on by their timecode are the tape, whatever TRANSPORT STATE says; HDV ones can be search pictures) */
    const int runs_on = !r->hdv && now - r->old_t < 0.5;
    const int plays_on = !moving && (!says || (runs_on && since_answer > marvin_dm_start_max(&r->dm, r->way) + 3)) && now - r->last_push < 0.5 && r->as_n > 0 &&
                         (!r->hdv || r->deck_state == MARVIN_RETRY_DECK_PLAYING ||
                          (r->deck_tc_valid && now - r->deck_tc_new_t < 2.0 && r->deck_tc > r->tc_at_cmd));
    if (plays_on && d->can_send && since_answer > marvin_dm_start_max(&r->dm, r->way)) {
        const int search = r->way < MARVIN_DM_REW || cue;
        if (forward) {
            /* played on over the good tape instead: that is where it had to go */
            rt_surprise(r, now, "%s does nothing, the deck plays on", rt_way_name(r->way, w, sizeof(w)));
            way_fails(r);
            r->act = MARVIN_RETRY_ACT_PLAY;
            r->phase = MARVIN_RETRY_SEEKING;
            return;
        }
        rt_surprise(r, now, "%s accepted but the deck plays on: %s", rt_way_name(r->way, w, sizeof(w)),
                    search ? "not tried again" : r->sent < 2 ? "STOP, then once more" : "given up");
        if (!search && r->sent < 2) {
            r->act = MARVIN_RETRY_ACT_STOP;
            r->after_stop = again;
            return;
        }
        r->dm.l.way[r->way].ok = -1;
        r->tl.fallbacks[FB_WAY]++;
        if (!search) {
            rt_give_up(r, now, "the deck plays on after the wind command");
            return;
        }
        rt_wind_back(r, now, rt_aside_commit(r, now) ? r->pos : r->wind_from + t);
        return;
    }
    if (r->deck_state == MARVIN_RETRY_DECK_STOPPED && d->can_send && r->deck_state_t > fmax(r->rew_t, r->answered_t) + 3.0) {
        rt_surprise(r, now, "the deck stopped winding by itself");
        r->act = MARVIN_RETRY_ACT_PLAY;
        r->phase = MARVIN_RETRY_SEEKING;
        r->at_start = 1;
        return;
    }
    /* (a cue that has not arrived long after it could have: it does not find the place) */
    const double most = cue ? 20 + 3 * (marvin_dm_dead(&r->dm, r->way) + r->dist_s / marvin_dm_speed(&r->dm, r->way, NULL)) : r->dist_s / 2 + 60 > MAX_WIND_S ? r->dist_s / 2 + 60 : MAX_WIND_S;
    /* its pictures go on as if nothing had been said: it has not begun to wind, and a PLAY now would leave the tape where it is */
    const int still = !moving && now - r->old_t < 0.5 && (!r->hdv || r->deck_state == MARVIN_RETRY_DECK_PLAYING);
    if (still)
        r->still_t = now;
    else if (!moving && r->still_t > r->rew_t + 2.0)
        marvin_dm_began(&r->dm, r->old_t);  /* (before the question whether PLAY is due: its time counts from here) */
    int go = !still && marvin_dm_play_due(&r->dm, now, r->aim);
    /* Its pictures went on after the command, then stopped, and TRANSPORT STATE still says that it plays: blank tape, not a wind */
    const int says_plays = !moving && d->state == MARVIN_RETRY_DECK_PLAYING && d->state_t > fmax(r->rew_t, r->answered_t) + 1.5 &&
                           now - d->state_t < 1.5 && r->still_t > r->rew_t + 1.0 && r->as_n > 0;
    if (go && says_plays && t < marvin_dm_start_max(&r->dm, r->way) + 12.0)
        go = 0;
    /* TIME CODE answered until now: it shows when the deck begins to wind */
    if (go && !moving && t < 3.0 && r->deck_tc_valid && now - r->deck_tc_t < 1.5)
        go = 0;
    if (!go && t < most)
        return;
    marvin_dm_source_t src;
    const double x = marvin_dm_where(&r->dm, now, NULL, &src);
    rt_rlog(r, "retry: PLAY after %.1f s of winding, on %s (deck at %.1f s, to land at %.1f s)\n", t,
            go ? marvin_dm_source_name(src) : cue ? "its own search, which does not arrive" : "a wind too long", x, r->aim);
    r->act = MARVIN_RETRY_ACT_PLAY;
    r->steps = r->stop_first > 1;
    if (r->stop_first && next_brake(r))     /* (PLAY alone has not ended a wind on this deck, nor STOP where stop_first is 2) */
        r->stopped_first = r->steps;
    r->phase = MARVIN_RETRY_SEEKING;
    r->at_start = !go;
    r->seek_s = 0;
    r->prev_len = 0;
}

/* Nothing tells where the deck is: all the way to the tape's start, the one place that needs no telling, and on from there. Once in a section and once
 * on the way back after it, and only where the capture began near the start. */
static int from_the_start(marvin_retry_t *r, double at)
{
    const int rew = r->dm.l.way[MARVIN_DM_REW].ok >= 0 && r->cfg.wind != MARVIN_RETRY_WIND_SEARCH, way = rew || search_way(r, MARVIN_DM_BACK) < 0 ? MARVIN_DM_REW : search_way(r, MARVIN_DM_BACK);
    if (r->to_start || !r->dm.end_known[0] || r->dm.end_pos[0] < -TO_START_S) {
        rt_rlog(r, "retry: the place is lost; not back to the tape's start: %s\n", r->to_start ? "that was done already" : !r->dm.end_known[0] ? "it is not known how far that is"
                : "the capture began too far from it");
        return 0;
    }
    r->to_start = 1;
    r->ran_out = 0;
    r->nr_valid = 0;
    r->low_valid = 0;
    way_begin(r, at);
    r->way = way;
    r->preroll = 0;
    r->aim = -1e7;
    r->dist_s = 2400;           /* (how long it may take goes by it) */
    r->act = way == MARVIN_DM_REW ? MARVIN_RETRY_ACT_REW : MARVIN_RETRY_ACT_SEARCH;
    char w[16];
    rt_rlog(r, "retry: the place is lost: back to the tape's start, by %s, and on from there\n", rt_way_name(way, w, sizeof(w)));
    rt_try_begin(r, r->now, way);
    return 1;
}

/* Another wind back in this attempt, from `at`; 0: there were enough. */
static int wind_again(marvin_retry_t *r, double now, double at, const char *why)
{
    if (!r->joining && now > r->budget_t) {
        rt_give_up(r, now, "it took too long");
        return 0;
    }
    if (r->dm.winding && r->rew_t > 0 && !marvin_dm_moving(&r->dm) && r->deck_state != MARVIN_RETRY_DECK_BACK && r->deck_state != MARVIN_RETRY_DECK_FORWARD) {
        /* nothing at all showed that it wound: this way may be none, from here at least */
        if (++r->no_wind[r->way] >= (r->dm.l.way[r->way].ok > 0 ? 2 : 1)) {
            char w[16];
            rt_rlog(r, "retry: nothing showed that %s winds: another way next\n", rt_way_name(r->way, w, sizeof(w)));
            r->dm.l.way[r->way].ok = -1;
            r->tl.fallbacks[FB_WAY]++;
            /* (two of its searches did nothing: the other five would not either. REW every deck has) */
            int none = 0;
            for (int i = 0; i < MARVIN_DM_OPS; i++)
                none += r->no_wind[MARVIN_DM_BACK + i] > 0;
            if (none >= 2 && r->dm.l.way[MARVIN_DM_REW].ok >= 0 && r->cfg.wind != MARVIN_RETRY_WIND_SEARCH)
                for (int i = 0; i < MARVIN_DM_OPS; i++)
                    if (r->dm.l.way[MARVIN_DM_BACK + i].ok == 0)
                        r->dm.l.way[MARVIN_DM_BACK + i].ok = -1;
        }
    }
    if (r->landed_past)
        r->join_moved = 0;      /* wherever it wound: it plays after the end now */
    else if (r->rew_t > 0 && (marvin_dm_moving(&r->dm) || r->deck_state == MARVIN_RETRY_DECK_BACK || r->at_start))
        r->join_moved = 1;
    r->landed_past = 0;
    /* (the tape's end is far from anything held; and winds that did not find the place before will hardly do now) */
    if ((r->ran_out || (r->joining ? r->join_winds >= 2 : r->reseeks >= MAX_RESEEKS)) && from_the_start(r, at))
        return 1;
    if (r->joining ? r->join_winds++ >= JOIN_WINDS : r->reseeks++ >= MAX_RESEEKS) {
        rt_give_up(r, now, why);
        return 0;
    }
    r->tl.fallbacks[FB_AGAIN]++;
    rt_wind_back(r, now, at);
    return 1;
}

static void never_wound(marvin_retry_t *r, double now);

/* So much tape in a row that is nowhere on the tape read, in one stream, 0 none. HDV search pictures are nowhere on it either, for as long as they can come. */
static double unread(const marvin_retry_t *r)
{
    if (!r->hdv)
        return fmax(r->unread_s, r->after_s);
    const int plays = r->deck_state == MARVIN_RETRY_DECK_UNKNOWN || r->deck_state == MARVIN_RETRY_DECK_PLAYING;
    return plays && r->prints_same && !r->print_doubt && r->now - r->play_t > UNWOUND_MAX_S / 2 ? r->unread_s : 0;
}

/* Where this wind can have ended, tape that was not read yet is after the end of what is held: it went forward, or back from the end for less time than any
 * search takes to the capture's start. (REW may have.) */
static int after_wind(const marvin_retry_t *r)
{
    if (!r->dm.winding || r->at_start)
        return 0;
    return marvin_dm_dir(r->way) > 0 || r->after_s > 0 ||
           (r->way < MARVIN_DM_REW && r->wind_from > r->pos - AT_END_S && (r->play_t - r->rew_t) * SEARCH_MOST_X < r->wind_from);
}

/* The tape that plays is after the end of what is held: where, at least. */
static double found_after_end(marvin_retry_t *r)
{
    const double at = r->after_s > 0 ? r->nr_pos + rt_key_seconds(r, r->cand_key, r->nr_last)
                                     : fmax(r->pos + r->follow_s, marvin_dm_where(&r->dm, r->now, NULL, NULL));
    rt_rlog(r, "retry: %.1f s of another recording, not read yet: the deck is after the end of what is held\n", fmax(r->unread_s, r->after_s));
    /* (what told on the way that it had wound into the held tape was a timecode that is there as well) */
    if (r->dm.winding && r->dm.play_known && marvin_dm_dir(r->way) < 0 && at > r->dm.play_pos + 60)
        r->dm.distrust[r->dm.fix_src]++;
    if (!r->hdv)
        after_end(r, r->cand_key, at);
    else if (r->deck_tc_valid && r->now - r->deck_tc_t < 3)     /* (its search pictures have no timecode of the tape, TIME CODE may) */
        after_end(r, r->deck_tc, at);
    r->landed_past = 1;
    return at;
}

/* No place before this one for what comes after the last wind (s of tape). */
static double nearest(const marvin_retry_t *r)
{
    return r->dm.way >= 0 && marvin_dm_dir(r->dm.way) > 0 ? r->wind_from - 5 : -NEAR_S;
}

/* Where the deck is, for a timecode that is on the tape more than once: a wind that ended at the tape's start has only been played on from since. */
static double about(const marvin_retry_t *r, double now)
{
    return r->at_start && r->dm.winding ? now - r->play_t : marvin_dm_where(&r->dm, now, NULL, NULL);
}

/* A place before the capture's start, worked out from a timecode while the deck is known to be in a recording after the end of what is held. */
static int not_before(const marvin_retry_t *r, double pos)
{
    return r->nr_valid && !r->nr_left[r->hdv != 0] && !r->at_start && pos < -1.0;
}

/* The deck plays before the capture's start: all it can do is play on. (Another wind back, the answer to anything unknown else, would only take it further
 * off, and what comes then was never read.) */
static int plays_before(marvin_retry_t *r, double now)
{
    double at, tol;
    const marvin_track_t t = track_plays(r, now, &at, &tol);
    const int away = t == MARVIN_TRACK_AWAY || (t == MARVIN_TRACK_BEFORE && at < -tol);
    if (r->deck_state == MARVIN_RETRY_DECK_STOPPED || r->deck_state == MARVIN_RETRY_DECK_PAUSED || r->deck_state == MARVIN_RETRY_DECK_BACK ||
        r->deck_state == MARVIN_RETRY_DECK_FORWARD || t == MARVIN_TRACK_AT || t == MARVIN_TRACK_AFTER || t == MARVIN_TRACK_PAST || (!away && before_most(r, now) <= 0))
        return 0;
    if (!r->trk_told)
        rt_rlog(r, "retry: the deck did wind back, and what comes %.0f s after PLAY is no tape that was read: it is before the capture's start, and plays on "
                   "(at most %.0f s)\n", now - r->seek_t, before_most(r, now));
    r->trk_told = 1;
    return 1;
}

/* SEEKING, each tick. */
void rt_seek_tick(marvin_retry_t *r, double now, const marvin_retry_deck_t *d)
{
    if (!r->joining)
        rt_survey(r);
    if (r->act != MARVIN_RETRY_ACT_NONE || r->join_wait)
        return;
    /* Not answered: it may have been taken all the same. Tape that plays says so. */
    if (r->play_t <= 0)
        r->unanswered = 0;
    else if (d->cmd_failed == MARVIN_RETRY_CMD_NO_ANSWER)
        r->unanswered = 1;
    /* (HDV search pictures follow each other too: there a picture has to be the tape's, or TRANSPORT STATE says that it plays) */
    const int tape = r->hdv ? r->at_sure || (r->deck_state == MARVIN_RETRY_DECK_PLAYING && r->deck_state_t > r->play_t + 0.5)
                            : r->at_n >= 2 || r->follow_s > 0;
    if (r->unanswered && r->last_push > r->play_t && now - r->last_push < 0.5 && tape &&
        r->deck_state != MARVIN_RETRY_DECK_BACK && r->deck_state != MARVIN_RETRY_DECK_FORWARD) {
        r->unanswered = 0;
        rt_rlog(r, "retry: PLAY was not answered, but the tape plays\n");
    }
    const int unanswered = r->unanswered && (r->hdv || now - r->play_t > UNANSWERED_S);
    if (r->play_t > 0 && (d->cmd_failed == MARVIN_RETRY_CMD_REFUSED || unanswered)) {
        r->unanswered = 0;
        if (!next_brake(r))
            rt_give_up(r, now, "the deck refused or did not answer PLAY");
        return;
    }
    if (r->play_t <= 0)
        return;
    if (!d->can_send)
        return;     /* PLAY (or what came before it) is not answered yet */
    const double from = fmax(fmax(r->seek_t, r->answered_t), r->wait_from);
    double since = now - fmax(r->way_t, from);
    /* (between a place before the capture's start and that start nothing that plays is known) */
    if (r->way_t > 0 && !r->dm.winding)
        since = fmin(since, fmax(0, marvin_dm_where(&r->dm, now, NULL, NULL)));
    const double blank = now - fmax(r->last_push, fmax(r->seek_t, r->answered_t));
    /* (a deck that does not say so shows it: DV pictures that go on the way of the wind, faster than play) */
    const int winds = r->deck_state == MARVIN_RETRY_DECK_BACK || r->deck_state == MARVIN_RETRY_DECK_FORWARD || r->winds_n > r->fps * STILL_WINDS_S / 2 ||
                      (r->trk[TRACKS_DECK].went > 2 && now - r->trk[TRACKS_DECK].t < 1.5);
    if (winds && now - from > STILL_WINDS_S && r->at_n < 2 && r->steps < 2) {
        rt_surprise(r, now, "the deck still winds %.1f s after PLAY", now - r->play_t);
        next_brake(r);
        r->low_more = 1;
        r->winds_n = 0;
        r->deck_state = MARVIN_RETRY_DECK_UNKNOWN;  /* (until it says so again) */
        return;
    }
    /* (what came last counts, not d->signal: the session keeps that up while a retry is at work) */
    if (blank > NO_PICTURE_S) {
        /* the command may have been lost, or the deck stopped by itself: PLAY again, after a STOP */
        const int stopped = r->deck_state == MARVIN_RETRY_DECK_STOPPED || r->deck_state == MARVIN_RETRY_DECK_PAUSED ||
                            r->deck_state == MARVIN_RETRY_DECK_BACK || r->reset_t > r->play_t;
        /* (a deck that does not say what it does may wind on: STOP once, before this is taken for blank tape) */
        const int silent = r->deck_state == MARVIN_RETRY_DECK_UNKNOWN && r->steps <= r->stopped_first && r->steps < 2 && !(r->joining && r->at_n >= 2);
        if (r->joining && r->at_n >= 2 && r->way_t > 0 && r->at_pos + r->at_dur > r->pos - 2.0) {
            /* a deck that stopped by itself just before the end says the same: unless the recording ended there, it is told to
             * play once more before the tape is taken to end */
            if (!r->sec_last && !r->steps && next_brake(r))
                return;
            rt_join_tail(r);
            rt_aside_drop(r);       /* it played up to the end of what is held, and there is no more */
            join_accept(r, 0);
            return;
        }
        if ((stopped && r->steps < 2) || silent) {
            rt_surprise(r, now, "no picture %.1f s after PLAY", now - r->play_t);
            next_brake(r);
            r->reset_t = 0;
            return;
        }
        if (aside_is_tape(r) || aside_never_wound(r)) {
            /* (nothing says that it wound, but the pictures stopped as it was told to, and it can be before the capture's start by now: what comes next
             * tells, and until then nothing is lost) */
            if (!r->hdv && !r->sec_last && !r->said_not && r->low_valid && r->low < 0 && now - r->low_t < fmin(UNTOLD_S, 15 - r->low)) {
                r->wait_from = now;
                return;
            }
            if (r->way < MARVIN_DM_REW)
                r->no_wind[r->way] = 1;     /* (a search that does nothing is not tried again) */
            never_wound(r, now);    /* it played on to the recording's end */
            return;
        }
        /* It was in the held tape, was not told to wind since and does not say that it stands: this is blank tape after the end of what is held.
         * What comes after it is new tape; nothing for so long is the tape's end. */
        if (r->joining && r->ver_ok && r->deck_state != MARVIN_RETRY_DECK_STOPPED && r->deck_state != MARVIN_RETRY_DECK_PAUSED &&
            now - r->ver_t > r->pos - r->ver_pos) {
            if (blank < NOSIG_WHOLE_S)
                return;
            rt_rlog(r, "retry: nothing came for %.0f s after the end of what is held, and the deck was not told to wind: the recording ended there\n", blank);
            rt_join_tail(r);
            rt_aside_drop(r);
            rt_nw_free(r);
            join_accept(r, 0);
            return;
        }
        /* (blank for long: from the tape's start on is surer, and quicker than all that it can have wound) */
        if (r->wait_from > 0 && blank > BLANK_LIKELY_S && plays_before(r, now) && from_the_start(r, marvin_dm_where(&r->dm, now, NULL, NULL))) {
            rt_aside_drop(r);
            return;
        }
        if (blank < (r->low_seen == 1 || r->deck_state == MARVIN_RETRY_DECK_UNKNOWN ? BLANK_LIKELY_S : BEFORE_MAX_S) && plays_before(r, now)) {
            r->wait_from = now;
            return;
        }
        if (r->wait_from > 0 && r->deck_state == MARVIN_RETRY_DECK_UNKNOWN && r->steps < 2 && next_brake(r))
            return;         /* (it does not say whether it plays: it may stand at the tape's start) */
        if (r->wait_from > 0)
            r->low_valid = r->low_seen = 0;     /* (it was not before the capture's start, after all) */
        /* it plays, so this is blank tape after the recording: back again, by that much more */
        double at = fmin(r->pos + 60, fmax(r->pos, marvin_dm_where(&r->dm, now, NULL, NULL)) + (now - r->play_t));
        r->ran_out = r->deck_state == MARVIN_RETRY_DECK_STOPPED && now - r->play_t > RAN_OUT_S;
        if (r->ran_out || r->wait_from > 0) {
            /* it was taken to be before the capture's start, and played all this time after the end: it is that much further off, and what told a
             * place on the way was the same timecode in a recording not read yet */
            at = r->pos + (now - r->play_t);
            if (r->dm.play_known && marvin_dm_dir(r->way) < 0)
                r->dm.distrust[r->dm.fix_src] = 2;
        }
        /* (blank again and again: how far it is into it nobody knows, nor how fast it winds. Too far back is no harm, it plays on from there) */
        if (r->joining && r->join_winds >= 2)
            at += r->dist_s * (1 << (r->join_winds - 1));
        rt_rlog(r, "retry: no picture %.1f s after PLAY: winding again, further\n", now - r->play_t);
        rt_aside_drop(r);
        rt_try_why(r, "no picture after PLAY", "no picture after PLAY");
        wind_again(r, now, at + (r->way_t > 0 ? 0 : r->dist_s), "no picture after PLAY");
        return;
    }
    const double v = !marvin_retry_plays_slow(r) && (r->slow_found < 0 || r->join_pass || r->joining) ? 1.0
                   : rt_reread_speed(r) > 0 ? rt_reread_speed(r) : 1.0 / SLOWEST;
    if (since > PROGRESS_S + (r->way_t > 0 ? 0 : 0.5 * fmin(60, r->dist_s) / v) && !(r->way_t <= 0 && r->follow_s < 5 && r->steps < 2 && next_brake(r))) {
        char why[200];
        snprintf(why, sizeof(why), "nothing read in %.0f s since PLAY tells the place: %u without a timecode, %u not "
                 "following the one before, %u before it, %u not the tape", now - r->play_t, r->sk_nokey, r->sk_nofollow, r->sk_before,
                 r->sk_nottape);
        if (aside_never_wound(r)) {
            never_wound(r, now);
            return;
        }
        if (r->sk_nottape > r->sk_nokey + r->sk_nofollow && plays_before(r, now))
            return;
        rt_surprise(r, now, "the place is not known: %u unit(s) without a timecode, %u not following, %u not the tape", r->sk_nokey,
                    r->sk_nofollow, r->sk_nottape);
        double at = marvin_dm_where(&r->dm, now, NULL, NULL);
        if (unread(r) > 0 && (after_wind(r) || (r->dm.winding && r->cmd_played && !marvin_dm_moving(&r->dm) && r->deck_state != MARVIN_RETRY_DECK_BACK && !r->at_start &&
                                                r->wind_from > r->pos - AT_END_S)))
            at = found_after_end(r);    /* (nothing showed that it wound: it played on) */
        if (r->way == MARVIN_DM_REW)
            r->nr_valid = 0;            /* (REW can as well have got to tape before the capture's start unseen: no place there is ruled out) */
        wind_again(r, now, at, why);
    }
}

/* A minute of slow play on one spot of tape is enough for a section: it goes on at normal speed. */
static void spot_tick(marvin_retry_t *r, double now)
{
    const double dt = fmin(now - r->spot_t, 1.0);
    r->spot_t = now;
    if (!(dt > 0) || !r->slow_play || r->coast || r->lead_in || r->no_slow || r->join_pass || r->joining || !r->matched ||
        r->cursor < 0 || r->cursor >= r->n || now - r->last_push > 1.0)
        return;
    const int i = rt_spot(r, r->s[r->cursor]->pos);
    r->spot_slow[i] += (float)dt;
    if (r->spot_slow[i] <= SPOT_SLOW_MAX_S || r->act != MARVIN_RETRY_ACT_NONE || !r->cfg.slow)
        return;
    rt_rlog(r, "retry: %.0f s of slow play on one spot: this section goes on at normal speed\n", r->spot_slow[i]);
    rt_sound_finish(r);
    r->no_slow = 1;
    r->tl.fallbacks[FB_NORMAL]++;
    r->mode = r->mode_best = -1;
    r->probing = r->slow_trying = 0;
    r->slow_key_valid = 0;
    r->act = MARVIN_RETRY_ACT_PLAY_ON;
}

/* REREADING, each tick: has the deck stopped delivering, or does it do something nobody asked for? */
void rt_reread_tick(marvin_retry_t *r, double now, const marvin_retry_deck_t *d)
{
    spot_tick(r, now);
    if (!d->can_send)
        return;
    const int gone = now - r->last_push > REREAD_NOSIG_S;
    /* it stopped, paused or winds by itself (what it played before that may still be on its way); or pictures come that never get the read further */
    const int other = !r->coast && r->act == MARVIN_RETRY_ACT_NONE && r->deck_state_t > r->seek_t + UNASKED_S && now - r->prog_t > LATE_S &&
                      (r->deck_state == MARVIN_RETRY_DECK_STOPPED || r->deck_state == MARVIN_RETRY_DECK_PAUSED ||
                       r->deck_state == MARVIN_RETRY_DECK_BACK || r->deck_state == MARVIN_RETRY_DECK_FORWARD);
    const int stuck = !gone && !r->ext && !r->coast && now - fmax(r->prog_t, r->answered_t) > STUCK_S;
    if (!gone && !other && !stuck && !(r->ext && !r->slow_trying))
        return;
    if (gone)
        rt_rlog(r, "retry: the re-read stopped: no picture for %.1f s\n", now - r->last_push);
    else if (other || stuck)
        rt_surprise(r, now, other ? "the deck does something else while it re-reads" : "the re-read does not get any further");
    rt_pend_flush(r, now);
    /* (at the end of a recording there may be a few frames less this time) */
    const int covered = r->ext || r->cursor >= r->sec_end || r->s[r->sec_end]->pos - r->s[r->cursor]->pos < 2.0;
    if (other)
        r->slow_play = 0;       /* whatever it does, it is not playing slowly */
    /* Silence, or a deck that says it does something else, is the tape's end only where the section was re-read because the
     * recording ended. Else it may have stopped by itself just before the held tape's end: it is brought there. */
    const int at_end = covered && (r->sec_last || (!gone && !other && !stuck));
    if (at_end && stuck)
        r->st.missing += r->nowhere;        /* (what came was no part of what is held, and is taken for nothing) */
    rt_attempt_end(r, now, at_end);
}

/* ---- arriving units -------------------------------------------------------------------- */

/* A frame from before the wind that arrives late: it goes on from the last one of those. */
static int from_before(marvin_retry_t *r, int64_t key, double now)
{
    const double d = r->old_valid ? rt_key_seconds(r, key, r->old_key) : -1;
    if (!(d > 0 && d <= (r->hdv ? 1.0 : 2.5 / r->fps)))
        return 0;
    r->old_key = key;
    r->old_t = now;
    /* (not where TIME CODE is in that recording already, and the pictures still on their way are not) */
    if (!r->hdv && r->nr_valid && !r->nr_left[0] && key > r->nr_last && rt_key_seconds(r, key, r->nr_last) < 1.0)
        after_end(r, key, r->nr_pos + rt_key_seconds(r, key, r->nr_last));
    return 1;
}

/* While it winds: aside, and a DV picture's timecode says where the deck is. */
void rt_wind_push(marvin_retry_t *r, const marvin_retry_unit_t *u, double now)
{
    const int moving = marvin_dm_moving(&r->dm);
    if (!moving)
        aside_add(r, u, now);
    /* (it can play on for a while, also at a place nothing was seen of before: the clock goes on from there) */
    if (r->hdv && u->key_valid && !runs_on(r, u->key, now))
        clock_from(r, 1, u->key, now);
    /* DV pictures that go on forward are the tape, still played */
    const int before = u->key_valid && from_before(r, u->key, now);
    if (r->hdv || !u->key_valid || r->rew_t <= 0 || !r->map)
        return;
    int32_t atn;
    int bf;
    const int atn_valid = dv_subcode_track(u->data, u->len, &atn, &bf);
    if (atn_valid)
        track_feed(r, TRACKS_FRAME, atn, bf, now);
    const double on = r->cand_valid ? rt_key_seconds(r, u->key, r->cand_key) : -1;
    r->nr_n = before || (on > 0 && on <= 2.5 / r->fps) ? r->nr_n + 1 : 0;
    if (!before && r->nr_n >= ALIEN_RUN && past_end_by_tc(r, u->key, now)) {
        /* (TIME CODE may have told so already, and be further on: pictures are late) */
        if (!r->nr_valid || r->nr_left[1] || u->key > r->nr_last)
            after_end(r, u->key, r->wind_from + (now - r->rew_t));
        r->old_key = u->key;
        r->old_valid = 1;
        r->old_t = now;
        return;
    }
    if (before) {
        if (!r->nr_valid && r->nr_n >= ALIEN_RUN && past_end_by_tc(r, u->key, now))
            after_end(r, u->key, r->wind_from + (now - r->rew_t));
        return;
    }
    const int dir = marvin_dm_dir(r->way);
    const tracks_t *k = &r->trk[TRACKS_FRAME];
    /* twice in a row: once only, it can be a new recording that starts at 0, played */
    r->went_n = r->cand_valid && (dir < 0 ? u->key < r->cand_key : u->key > r->cand_key + 1) ? r->went_n + 1 : 0;
    const int went = r->went_n >= 2;
    r->cand_key = u->key;
    r->cand_valid = 1;
    marvin_tapemap_place_t p;
    if (!went)
        return;
    if (atn_valid && k->went >= 2 && track_tells(k)) {
        p.pos = k->pos;
    } else if (atn_valid && (k->at == MARVIN_TRACK_AFTER || k->at == MARVIN_TRACK_PAST) && dir < 0) {
        return;             /* (that timecode is on held tape as well) */
    } else if (!still_after_end(r, u->key, 0, &p.pos)) {
        if (!marvin_tapemap_by_key(r->map, u->key, dir < 0 && !moving ? r->wind_from - reach(now - r->rew_t) : -NEAR_S, dir < 0 ? r->wind_from + 5 : r->pos + 60,
                                   moving ? marvin_dm_where(&r->dm, now, NULL, NULL) : r->wind_from, NEAR_S, &p))
            return;
        if (far_fetched(r, p.pos, now))
            return;
    }
    marvin_dm_seen(&r->dm, now, now, p.pos, MARVIN_DM_BY_PICTURE);
    if (!moving && marvin_dm_moving(&r->dm)) {
        r->prev_len = 0;
        rt_aside_drop(r);
    }
}

/* DV: the tape at pos was recorded at another time than n: another recording. Unlike the picture this also tells on a source that re-encodes. (Where the
 * picture is the one read there it is that place: what the deck sends as the recording clock is not the tape's then.) */
static int other_time_at(const marvin_retry_t *r, const slot_t *n, double pos)
{
    marvin_print_t was;
    return !r->hdv && n->clock_valid && r->map && marvin_tapemap_clock_fits(r->map, pos, n->clock, CLOCK_SAME_S) == 0 &&
           !(marvin_tapemap_print_at(r->map, pos, &was) && marvin_print_match(&was, &n->print) >= 0.25);
}

/* How many places in lo..hi with n's timecode were recorded when n was; out: the one nearest to near_pos. (Several where the camera's clock starts again
 * whenever it is switched on: they are as good as each other then.) */
static int by_clock(const marvin_retry_t *r, const slot_t *n, double lo, double hi, double near_pos, marvin_tapemap_place_t *out)
{
    marvin_tapemap_place_t p;
    int found = 0;
    for (int left = 1000; left-- && marvin_tapemap_by_key(r->map, n->key, lo, hi, lo, NEAR_S, &p); lo = p.pos + 0.5)
        if (marvin_tapemap_clock_fits(r->map, p.pos, n->clock, CLOCK_SAME_S) == 1 &&
            (!found++ || fabs(p.pos - near_pos) < fabs(out->pos - near_pos)))
            *out = p;
    if (found)
        out->places = found;
    return found;
}

/* HDV: the picture of n against the one read at pos before. */
typedef enum { PIC_NONE, PIC_SAME, PIC_OTHER } pic_t;   /* PIC_NONE: one of them is damaged, or no GOP begins there (halfway between two) */

static pic_t picture_there(const marvin_retry_t *r, const slot_t *n, double pos)
{
    marvin_print_t was;
    if (!n->print.n || n->damaged || pos < 0 || !marvin_tapemap_print_at(r->map, pos, &was) || !was.n)
        return PIC_NONE;
    return marvin_print_match(&was, &n->print) >= 1 ? PIC_SAME : PIC_OTHER;
}

typedef enum { PLACE_NONE, PLACE_KNOWN, PLACE_NOT_TAPE } place_t;

/* DV: the first picture since the deck was told to wind back, at the end of what is held (in blank tape: there was none before it), is the first frame of
 * a recording, and nothing showed that it wound: it played on into the next one. A wind does not end at a recording's first frame by chance, but for the
 * tape's start; where that can be it, this is believed once only: another wind costs nothing but time, tape taken for other tape is lost. */
static int begins_next(const marvin_retry_t *r, const slot_t *n, double now)
{
    const double wound = (r->play_t > 0 ? r->play_t : now) - r->rew_t;
    return !r->hdv && r->dm.winding && r->rew_t > 0 && !r->as_lost && n->key >= 0 && n->key <= 2 && marvin_dm_dir(r->way) < 0 && r->cmd_played &&
           !marvin_dm_moving(&r->dm) && !r->at_start && r->deck_state != MARVIN_RETRY_DECK_BACK && r->wind_from >= r->pos - AT_END_S &&
           (reach(wound) < r->wind_from || (!r->reseeks && !r->joining));
}

/* The place of a unit told by the track number alone: outside of the tape read. */
static place_t track_place(marvin_retry_t *r, const slot_t *n, marvin_track_t t, double pos)
{
    r->alien = r->unsure = r->trk_other = 0;
    r->unread_s = r->after_s = 0;
    r->at_n = r->at_n ? r->at_n + 1 : 2;
    /* (a guess is never on the tape read) */
    r->at_pos = t == MARVIN_TRACK_AWAY ? fmin(pos, -1.0) : t == MARVIN_TRACK_PAST ? fmax(pos, r->pos + 1.0) : pos;
    r->at_dur = n->dur;
    r->trk_away = t == MARVIN_TRACK_AWAY || t == MARVIN_TRACK_PAST;
    if (!r->trk_told)
        rt_rlog(r, "retry: by the track number this is %s%.1f s of tape, %s\n", r->trk_away ? "about " : "", pos,
                t == MARVIN_TRACK_AFTER || t == MARVIN_TRACK_PAST ? "after the end of what was read" : "before the capture's start");
    r->trk_told = 1;
    return PLACE_KNOWN;
}

/* Where the unit that has just come (a DV frame, a whole HDV GOP) is on the tape: r->at_pos. */
static place_t locate(marvin_retry_t *r, const slot_t *n, double now)
{
    const double step = r->hdv ? 1.0 : 1.5 / r->fps + (r->cand_valid && n->key_valid ? rt_key_skips(r, r->cand_key, n->key) / 30.0 : 0);
    marvin_tapemap_place_t p, q;
    if (r->prints_n == 3) {
        r->prints[0] = r->prints[1];
        r->prints[1] = r->prints[2];
        r->prints_n = 2;
    }
    r->prints[r->prints_n++] = n->print;
    r->trk_away = 0;
    double tpos = 0, ttol = 0;
    const marvin_track_t trk = r->hdv || n->atn_valid ? track_plays(r, now, &tpos, &ttol) : MARVIN_TRACK_NONE;
    /* before the capture's start, where nothing was read: only the track number tells it */
    const int before = trk == MARVIN_TRACK_AWAY || (trk == MARVIN_TRACK_BEFORE && tpos < (r->hdv ? -ttol : -0.6 * n->dur));
    if (!n->key_valid) {
        r->sk_nokey++;
        if (before)
            return track_place(r, n, trk, tpos);
        if (r->at_n >= 2 && !r->hdv && !n->hole) {      /* the one after the last */
            r->at_pos += r->at_dur;
            r->at_dur = n->dur;
            return PLACE_KNOWN;
        }
        if (r->prints_n == 3 && marvin_tapemap_by_print(r->map, r->prints, 3, -1, r->pos, marvin_dm_where(&r->dm, now, NULL, NULL), &p) && p.places == 1) {
            r->at_pos = p.pos;
            r->at_dur = n->dur;
            r->at_n = 2;
            return PLACE_KNOWN;
        }
        return PLACE_NONE;
    }
    const int had = r->cand_valid;
    const double gap = had ? rt_key_seconds(r, n->key, r->cand_key) : -1;
    if (!had && begins_next(r, n, now)) {
        after_end(r, n->key, r->wind_from + (now - r->rew_t));
        r->nr_sure = r->nr_known = 1;
    }
    const int follows = r->cand_valid && gap > 0 && gap <= step, back = r->cand_valid && gap < 0;
    r->cand_key = n->key;
    r->cand_valid = 1;
    r->cand_follows = follows;
    r->follow_s = follows ? r->follow_s + n->dur : 0;
    r->winds_n = !r->hdv && !follows && had && gap != 0 && (gap < 0) == (r->way >= 0 && marvin_dm_dir(r->way) < 0) ? r->winds_n + 1 : 0;
    if (!follows)
        r->unread_s = r->after_s = 0;
    if (!follows) {
        /* a stale frame (the one shown before the wind, sent again as PLAY starts) must not move anything: two in a row */
        r->sk_nofollow++;
        r->alien = 0;
        r->at_n = r->at_sure = r->unsure = 0;
        /* late pictures of a search: the tape read since PLAY starts here. (Those of an HDV deck can have a clock of their own, from 0: then the tape's
         * is far ahead of it.) */
        if (back || gap > BREAK_JUMP_S)
            r->seek_s = n->dur;
        return PLACE_NONE;
    }
    /* An unmistakable picture tells the place, whatever the timecode and what TIME CODE said on the way (the same timecode is on the tape again and
     * again where recordings start at 0). */
    const int tells = !r->at_sure && n->print.n && !r->print_doubt, seen = tells && marvin_tapemap_by_print(r->map, &n->print, 1, -1, r->pos, r->pos, &q);
    if (seen)
        r->unread_s = 0;
    else if (tells && (r->hdv ? !n->damaged : !rt_video_bad(n) && r->reenc != 1))
        r->unread_s += n->dur;
    if (seen && q.places == 1) {
        track_judge(r, now, q.pos);
        r->at_sure = r->prints_same = 1;
        r->alien = 0;
        r->at_n = r->at_n ? r->at_n + 1 : 2;
        r->at_pos = q.pos;
        r->at_dur = n->dur;
        return PLACE_KNOWN;
    }
    if (!r->at_sure && (before || (trk == MARVIN_TRACK_AFTER && tpos > r->pos + 2 * ttol && !r->ver_ok) || (trk == MARVIN_TRACK_PAST && !r->ver_ok)))
        return track_place(r, n, trk, tpos);
    const int forward = r->dm.way >= 0 && marvin_dm_dir(r->dm.way) > 0;
    const double hi = forward ? r->pos + NEAR_S : marvin_dm_limit(&r->dm, now) + n->dur;
    double lo = nearest(r);
    /* No wind since the deck was at a place known for certain: it is not before it */
    if (r->ver_ok && r->joining && lo < r->ver_pos - 1.0)
        lo = r->ver_pos - 1.0;
    const double near_pos = r->at_n ? r->at_pos + r->at_dur : about(r, now);
    /* of the places with this timecode the one where the track number is */
    const int both = trk != MARVIN_TRACK_NONE && !before && marvin_tapemap_by_key(r->map, n->key, fmax(lo, tpos - 2 * ttol), fmin(hi, tpos + 2 * ttol), tpos, NEAR_S, &p);
    if (!both && trk != MARVIN_TRACK_NONE) {
        if (r->trk_other++ < (r->hdv ? UNSURE_MAX : UNSURE_DV))
            return PLACE_NONE;      /* its timecode is somewhere else: a picture will tell, or the next ones */
        track_wrong(r, 1, tpos);
    }
    if (!both && !marvin_tapemap_by_key(r->map, n->key, lo, hi, near_pos, NEAR_S, &p))
        return PLACE_NOT_TAPE;      /* no such place, or one the deck cannot be at */
    const tracks_t *k = &r->trk[TRACKS_FRAME];
    if (!r->hdv && trk == MARVIN_TRACK_NONE && !r->at_sure && n->atn_valid && k->at != MARVIN_TRACK_NONE &&
        (k->at == MARVIN_TRACK_AWAY ? p.pos > -1 : k->at == MARVIN_TRACK_PAST ? p.pos < r->pos : fabs(k->pos - p.pos) > 2) && r->trk_other++ < UNSURE_DV)
        return PLACE_NONE;          /* (not enough numbers yet to go by, but they do not agree) */
    /* ... or in the recording after the end of what is held, that the deck was in when the wind was told: whichever is nearer to where it can be */
    if (!r->hdv && !both && !r->at_sure && !r->at_n && r->nr_valid && r->nr_known && !r->nr_left[0] && !r->nr_left[1] && !r->at_start) {
        const double after = r->nr_pos - rt_key_seconds(r, r->nr_last, n->key);
        if (after > r->pos - n->dur && after < r->nr_pos + (now - r->rew_t) && (r->nr_sure || fabs(after - near_pos) < fabs(p.pos - near_pos))) {
            r->after_s += n->dur;
            return PLACE_NOT_TAPE;
        }
    }
    /* The same timecode, but recorded at another time: another recording too, maybe one that was read as well */
    int other_time = !r->at_sure && p.pos >= 0 && p.pos < r->pos - n->dur / 2 && other_time_at(r, n, p.pos);
    if (other_time && p.places > 1 && by_clock(r, n, lo, hi, near_pos, &p))
        other_time = r->alien = 0;
    if (!r->at_sure && !both && (far_fetched(r, p.pos, now) || not_before(r, p.pos))) {
        r->far_n++;
        return PLACE_NOT_TAPE;
    }
    /* A timecode of tape that is held, and a picture that is nowhere on the tape read: this stream is another recording with the same
     * timecodes, and stays one until it breaks, also where it runs past the end of what is held (no picture to compare with there) */
    if (!r->hdv && !r->at_sure && r->reenc != 1 && n->print.n && !rt_video_bad(n) && p.pos >= 0 && p.pos < r->pos - n->dur / 2) {
        marvin_print_t was;
        if (marvin_tapemap_print_at(r->map, p.pos, &was) && was.n) {
            if (other_picture(&was, &n->print) && !marvin_tapemap_by_print(r->map, &n->print, 1, -1, r->pos, r->pos, &q))
                r->alien++;
            else if (marvin_print_match(&was, &n->print) >= 0.25)
                r->alien = 0;
        }
    }
    if (other_time)
        r->alien++;
    if (both && !r->hdv && r->alien >= TRACK_ALIEN)
        track_wrong(r, TRACK_WRONG, tpos);      /* (nor is it where the track number says) */
    if (!r->hdv && r->alien >= ALIEN_RUN && !r->at_sure)
        return PLACE_NOT_TAPE;
    if (p.places > 1 && !both && !r->at_sure && !r->hdv && r->unsure++ < UNSURE_DV)
        return PLACE_NONE;          /* the same timecode in several recordings: read on, a picture will tell */
    if (other_time)
        return PLACE_NOT_TAPE;
    if (!r->hdv && !r->at_sure && r->reenc != 1 && n->print.n && p.pos < r->pos - n->dur / 2) {
        /* the timecode of tape that was read, but another picture: the same timecode in another recording */
        marvin_print_t was;
        if (marvin_tapemap_print_at(r->map, p.pos, &was) && other_picture(&was, &n->print))
            return PLACE_NOT_TAPE;
    }
    if (r->hdv && p.pos < r->pos - n->dur / 2) {
        const pic_t pic = picture_there(r, n, p.pos);
        if (pic == PIC_SAME) {
            track_judge(r, now, p.pos);
            r->at_sure = r->prints_same = 1;
            r->print_doubt = r->alien = 0;
        } else if (pic == PIC_OTHER && !r->print_doubt) {
            /* Not the tape (or, where a picture has told the place already, one that the first read got wrong without a sign). No reason to doubt
             * the pictures of a deck that has sent one twice, nor of one that says it does not play. */
            const int plays = r->deck_state == MARVIN_RETRY_DECK_UNKNOWN || r->deck_state == MARVIN_RETRY_DECK_PLAYING;
            /* (or it is before the capture's start, where that timecode would be too) */
            const int early = before_most(r, now) > 0 && marvin_tapemap_by_key(r->map, n->key, r->low, -1, -1, -r->low, &q);
            if (early || now - r->play_t < UNWOUND_MAX_S / 2 || (!r->at_sure && (r->prints_same || !plays))) {
                r->unsure = 0;
                r->alien++;
                return PLACE_NOT_TAPE;
            }
            if (!r->at_sure) {
                r->print_doubt = 1;
                rt_rlog(r, "retry: this deck does not send the same data twice for the same tape (no picture was the same so far): places by "
                           "timecode only\n");
            }
        }
    }
    /* (pictures that were not the tape's do not become it where their clock runs past the end of what is held) */
    if (r->hdv && r->alien && !r->at_sure && !r->print_doubt && p.pos >= r->pos - n->dur / 2)
        return PLACE_NOT_TAPE;
    /* (from places on tape that was read up to its end: no clock that merely runs on does that) */
    if (r->hdv && !r->at_sure && r->unsure >= 2 && p.pos >= r->pos - n->dur / 2 && p.pos < r->pos + n->dur)
        r->at_sure = 1;
    /* A timecode of tape that was read, and no picture to compare with. Search pictures have such a timecode too, where their
     * clock runs on from inside the held tape, or starts at 0: there a picture has to be the tape's once. */
    if (r->hdv && !r->at_sure && p.pos < r->pos - n->dur / 2) {
        if (runs_on(r, n->key, now) && now - r->play_t < UNWOUND_MAX_S / 2)
            return PLACE_NONE;
        if (!r->print_doubt && n->key < OWN_CLOCK_S * 90000 && r->unsure++ < UNSURE_MAX)
            return PLACE_NONE;
    }
    r->at_n = r->at_n ? r->at_n + 1 : 2;
    r->at_pos = p.pos;
    r->at_dur = n->dur;
    return PLACE_KNOWN;
}

/* The slot at tape position pos; -1 when it is not held. */
static int slot_at(const marvin_retry_t *r, double pos)
{
    int a = 0, b = r->n;
    while (a < b) {
        const int m = (a + b) / 2;
        if (r->s[m]->pos + r->s[m]->dur / 2 <= pos) a = m + 1; else b = m;
    }
    return a < r->n && r->s[a]->pos - pos < r->s[a]->dur / 2 + EPS ? a : -1;
}

/* The tape plays at a place known for the first time since the wind. */
static void landed(marvin_retry_t *r, double now)
{
    rt_wind_log(r);
    /* (blank tape before the capture's start: it landed there, and has played since) */
    const double read = fmax(0, r->seek_s - r->at_dur), blank = r->wait_from > r->play_t ? fmax(0, now - read - r->play_t - 2.0) : 0;
    const double landing = r->at_pos - read - blank;
    const double fwd_t = now - read - blank, aim_miss = r->aim - landing;
    const marvin_dm_way_t *w = &r->dm.l.way[r->way];
    marvin_dm_source_t src;
    marvin_dm_where(&r->dm, r->play_t, NULL, &src);
    char name[16], mv[40] = "";
    if (r->dm.moving_t > r->rew_t)
        snprintf(mv, sizeof(mv), ", moving after %.1f s", r->dm.moving_t - r->rew_t);
    const double T = r->play_t - r->rew_t, wound = fabs(landing - r->wind_from);
    int guess;
    const double was_v = marvin_dm_speed(&r->dm, r->way, &guess), allowed = fmax(2.0, w->miss.spread), moved = r->dm.moving_t > r->rew_t ? r->dm.moving_t - r->rew_t : 0,
                 dead = marvin_dm_dead(&r->dm, r->way);
    const marvin_dm_way_t was = *w;
    const double miss = marvin_dm_landed(&r->dm, fwd_t, landing, !r->at_start && r->steps == r->stopped_first && !r->slow_measured);
    if (r->steps > r->stopped_first && !r->at_start)
        r->stop_first = r->steps;
    if (r->dm.discarded)
        rt_rlog(r, "retry: this deck does not wind as the saved values say (%.1f s off, %.1fx, saved %.1fx): they are dropped, all is measured afresh\n",
                miss, marvin_dm_speed(&r->dm, r->way, NULL), was_v);
    r->tl.fwd_t = now;
    r->ret_land = landing;
    if (r->lead_had < 0 && !r->joining && r->first_bad < r->n)
        r->lead_had = r->s[r->first_bad]->pos - landing;
    r->ret_way = r->way;
    r->ret_winds++;
    rt_landing_note(r, aim_miss, 0);
    rt_rlog(r, "retry: landed at %.1f s of tape, %.1f s %s the aim, %.1f s off what was expected; %.1f s wound in %.1f s by %s%s, playing "
               "%.1f s after PLAY: speed %.1fx, runs on %.1f s, off by up to %.1f s -> preroll %.1f s next\n", landing, fabs(aim_miss),
            aim_miss >= 0 ? "before" : "after", miss, wound, T, rt_way_name(r->way, name, sizeof(name)), mv, fwd_t - r->play_t,
            marvin_dm_speed(&r->dm, r->way, NULL), w->run_on.mean, w->miss.spread, rt_preroll_for(r, r->way));
    if (fabs(miss) > allowed && !r->at_start) {
        /* which of the model's numbers was wrong */
        r->tl.model_off++;
        char st[32] = "not seen";
        if (moved > 0)
            snprintf(st, sizeof(st), "%.1f s", moved);
        rt_rlog(r, "retry: model off by %+.1f s (%.1f was allowed for): %s from %.1f s of tape, %.1f s wound in %.1f s, PLAY on %s; assumed: %.1fx%s, "
                   "starts %.1f s, runs on %.1f s, picture %.1f s (n %d); was: starts %s, picture %.1f s; now: %.1fx, runs on %.1f s\n",
                miss, allowed, name, r->wind_from, wound, T, marvin_dm_source_name(src), was_v, guess ? " (guess)" : "", dead, was.run_on.mean,
                was.play.mean, was.play.n, st, fwd_t - r->play_t, marvin_dm_speed(&r->dm, r->way, NULL), w->run_on.mean);
    }
    const int cue_off = marvin_dm_is_cue(r->way) && (r->at_start || fabs(miss) > CUE_OFF_S);
    if (cue_off || r->dm.discarded || (fabs(miss) > fmax(15, 3 * allowed) && !r->at_start))
        record_dump(r, now);
    if (cue_off && ++r->cue_wrong >= 2) {
        rt_rlog(r, "retry: the deck does not go where it is told (%.1f s off): its own search is not used any more\n", miss);
        r->dm.l.way[MARVIN_DM_CUE_BACK].ok = r->dm.l.way[MARVIN_DM_CUE_FWD].ok = -1;
    }
    if (r->bot)
        marvin_dm_tape_end(&r->dm, 0, landing);
    r->bot = 0;
    r->from_start = r->at_start && landing < 1.0;     /* no landing can be earlier */
    r->at_start = 0;
}

/* Landed far short of where it has to go: over the tape between by search or FF, where that is clearly cheaper than playing on. Once in
 * an attempt; while joining only over more than a minute (a wind can lose the place), in the join pass never. Returns 1 when it winds. */
static int jump_ahead(marvin_retry_t *r)
{
    const int before = r->at_pos < 0 && r->trk_told;    /* (by the track number, a landing off again can be put right the same way) */
    if (r->jumped >= (before ? 3 : 1) || r->join_pass || r->act != MARVIN_RETRY_ACT_NONE || !r->n || (!r->at_sure && r->at_n < 5))
        return 0;
    const int to = r->joining || r->need < 0 || r->need >= r->n ? r->n - 1 : r->need;
    const double gap = r->s[rt_anchor_start(r, to)]->pos - r->at_pos;
    if (gap <= (r->joining ? 60.0 : PASS_MIN_S))
        return 0;
    int way;
    double preroll;
    marvin_plan_deck_t d;
    rt_plan_deck(r, &d);
    const marvin_plan_cost_t c = choose_forward(r, gap, &way, &preroll);
    if (way < 0 || c.total > JUMP_GAIN * gap * (1 + d.wear * MARVIN_PLAN_WEAR_HEADS))
        return 0;
    if (r->trk_away)
        preroll = fmax(preroll, 0.3 * gap);
    r->jumped++;
    r->tl.fallbacks[FB_JUMP]++;
    rt_try_why(r, "landed far too early", "landed far too early");
    const int need = r->need;
    rt_rlog(r, "retry: landed far too early: %.1f s to go; winding there is est %.0f s, playing %.0f s\n", gap, c.time, gap);
    wind_forward(r, to, way, r->at_pos, preroll);
    if (r->joining)
        r->need = need;
    return 1;
}

/* A DV frame or whole HDV GOP while the place is being looked for. 1: it goes on after the end of what is held (joined): the caller
 * appends it. 2: aside (the caller has the units). Takes ownership of n, unless 1. */
/* Badly damaged tape (DV): the timecode stands still and jumps, no two frames follow each other. But it goes on at the tape's speed: the timecodes
 * since PLAY tell the place together. A frame that shows an old timecode is late, none is early, so the furthest ones count. Returns 1 and the place
 * of the frame that has just come. */
static int by_offset(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static int trend(marvin_retry_t *r, const slot_t *n, double now, double *pos)
{
    if (r->hdv || r->slow_play || r->cfg.slow || r->play_t <= 0 || !r->map)
        return 0;
    marvin_tapemap_place_t p;
    if (n->key_valid && (!r->tr_n || n->key != r->tr_key)) {
        r->tr_key = n->key;
        if (marvin_tapemap_by_key(r->map, n->key, nearest(r), r->pos + 5, about(r, now), NEAR_S, &p) && p.places == 1 &&
            !not_before(r, p.pos)) {
            if (r->tr_n == TREND_MAX) {
                memmove(r->tr_off, r->tr_off + 1, (TREND_MAX - 1) * sizeof(*r->tr_off));
                memmove(r->tr_t, r->tr_t + 1, (TREND_MAX - 1) * sizeof(*r->tr_t));
                r->tr_n--;
            }
            r->tr_off[r->tr_n] = p.pos - now;
            r->tr_t[r->tr_n++] = now;
        }
    }
    if (r->tr_n < TREND_MIN || r->tr_t[r->tr_n - 1] - r->tr_t[0] < TREND_S)
        return 0;
    double o[TREND_MAX];
    memcpy(o, r->tr_off, (size_t)r->tr_n * sizeof(*o));
    qsort(o, (size_t)r->tr_n, sizeof(*o), by_offset);
    const double at = o[r->tr_n * 4 / 5];
    int near = 0;
    for (int i = 0; i < r->tr_n; i++)
        near += o[i] > at - 1.0 && o[i] < at + 0.3;
    if (near * 4 < r->tr_n * 3)
        return 0;
    *pos = at + now;
    return 1;
}

static int seek_slot(marvin_retry_t *r, slot_t *n, double now)
{
    if (n->key_valid && from_before(r, n->key, now) && now - r->play_t < 1.0 && (marvin_dm_moving(&r->dm) || r->at_start)) {
        rt_slot_free(n);
        return 2;
    }
    r->seek_s += n->dur;
    if (n->atn_valid)
        track_feed(r, TRACKS_FRAME, n->atn, n->atn_bf, now);
    place_t pl = locate(r, n, now);
    double at;
    if (trend(r, n, now, &at) && pl != PLACE_KNOWN && !r->join_wait && (!r->dm.winding || marvin_dm_moving(&r->dm) || !r->as_n)) {
        if (r->joining && at > r->pos - 0.5) {
            /* the end of what is held goes by: the first timecode after the last one held is new tape; without one, soon after it, whatever comes */
            int64_t last = 0;
            int have = 0;
            for (int i = r->n - 1; i >= 0 && i >= r->n - 25; i--)
                if (r->s[i]->key_valid && (!have || rt_key_diff(r, r->s[i]->key, last) > 0)) {
                    have = 1;
                    last = r->s[i]->key;
                }
            const double d = have && n->key_valid ? rt_key_seconds(r, n->key, last) : -1;
            if ((d > 0 && d < 2.0) || at > r->pos + 1.0) {
                rt_rlog(r, "retry: at the end of what is held, by the timecodes since PLAY together (damaged tape)\n");
                if (r->dm.winding)
                    landed(r, now);
                rt_aside_drop(r);
                join_accept(r, 0);
                return 1;
            }
        } else if (n->key_valid) {
            marvin_tapemap_place_t p;
            if (marvin_tapemap_by_key(r->map, n->key, at - 1.5, at + 0.5, at, NEAR_S, &p) && p.pos < r->pos - n->dur) {
                r->at_pos = p.pos;
                r->at_dur = n->dur;
                r->at_n = 2;
                pl = PLACE_KNOWN;
            }
        }
    }
    if (pl == PLACE_NOT_TAPE)
        r->sk_nottape++;
    if (pl != PLACE_KNOWN && !r->join_wait && after_wind(r) && unread(r) >= NEW_PROOF_S) {
        rt_slot_free(n);
        rt_aside_drop(r);
        at = found_after_end(r);
        rt_try_why(r, "landed after the end of what is held", "landed after the end of what is held");
        wind_again(r, now, at, "every wind landed after it");
        return 0;
    }
    if (r->joining && !r->join_wait && r->ver_ok && r->nw_n && !r->nw_lost) {
        /* The deck was in the held tape and was not told to wind since. Pictures that follow each other and are nowhere on the tape read
         * can then only be from after its end: new tape, whatever their timecode says (another recording may begin there). */
        marvin_tapemap_place_t q;
        if (n->key_valid && !r->cand_follows) {
            nw_restart(r);
            r->fresh_n = 0;
        }
        const int held = pl == PLACE_KNOWN && r->at_pos < r->pos - n->dur / 2;
        const int usable = n->print.n && (r->hdv ? !n->damaged : !rt_video_bad(n) && r->reenc != 1);
        const int fresh = usable && n->key_valid && !held && !r->print_doubt &&
                          !marvin_tapemap_by_print(r->map, &n->print, 1, -1, r->pos, r->pos, &q);
        if (fresh) {
            if (!r->fresh_n++)
                r->nw_from = nw_last(r);
        } else {
            r->fresh_n = 0;
        }
        if (fresh && r->fresh_n * n->dur >= NEW_PROOF_S && now - r->ver_t >= r->pos - r->ver_pos - 1.0) {
            int from, cnt;
            aside_t *nw = nw_take(r, &from, &cnt);
            uint64_t left = 0;
            for (int i = 0; i < from; i++)
                left += r->hdv ? nw[i].u.picture != 0 : 1;
            rt_slot_free(n);
            rt_aside_drop(r);
            rt_rlog(r, "retry: the deck played on from the held tape without a wind, and what comes is nowhere on the tape read: new tape from here "
                       "(%.1f s of it kept meanwhile, %llu unit(s) before it left out)\n", (cnt - from) / (r->hdv ? r->fps * 1.2 : r->fps),
                    (unsigned long long)left);
            r->st.missing += left;
            join_accept(r, 0);
            rt_slot_free(r->pend);
            r->pend = NULL;
            if (r->n && r->hdv)
                r->s[r->n - 1]->complete = 1;
            nw_append(r, nw, from, cnt, now);
            return 4;
        }
    }
    if (r->join_wait) {
        r->wait_s = r->cand_valid && r->cand_follows ? r->wait_s + n->dur : 0;
        const int past = pl == PLACE_KNOWN && r->at_pos > r->pos - n->dur / 2;
        /* A deck that was seen winding is behind the end, maybe before the capture's start: it will play into tape that is known. */
        const double need = r->join_moved ? (past && r->hdv ? UNWOUND_MAX_S : fmax(BEHIND_MAX_S, r->back_most)) : past || !r->hdv ? 3 * PAST_PROOF_S : UNWOUND_MAX_S;
        if ((pl != PLACE_KNOWN || past) && r->wait_s > need && r->deck_state != MARVIN_RETRY_DECK_BACK) {
            join_accept(r, 0);
            return 1;
        }
        if (!past || r->at_pos > r->pos + n->dur) {
            /* (perhaps new tape: it counts as missing, unless known tape comes and shows that it was from before) */
            /* (a place told by its timecode alone may be another recording's: what went by still counts) */
            if (pl == PLACE_KNOWN && !past && (r->at_sure || r->hdv)) {
                r->wait_units = 0;
            }
            else if (!(r->hdv && r->deck_state == MARVIN_RETRY_DECK_BACK))
                r->wait_units += r->hdv ? (unsigned)n->pics : 1;
            rt_slot_free(n);
            return 0;
        }
    }
    if (pl != PLACE_KNOWN) {
        /* slow play early where nothing tells the place: only good pictures without a timecode, before any with one, say so (a deck may
         * send concealed frames for seconds after a search) */
        if (!n->key_valid && !r->cand_valid && !rt_video_bad(n))
            r->blind_s += n->dur;
        if (r->lead_in && r->blind_s > LEAD_BLIND_S &&
            marvin_dm_where(&r->dm, now, NULL, NULL) > r->s[r->sec_start]->pos - rt_lead_len(r) - 2)
            r->lead_in = 0;
        rt_slot_free(r->before);
        r->before = n;
        return 2;
    }
    const double end = r->pos;
    if (r->at_pos > end - n->dur / 2) {
        /* at or past the end of what is held */
        /* (HDV: TRANSPORT STATE said that it winds back, and this is not further back than where that began) */
        const int nowhere = r->hdv && r->said_back && r->at_pos - (now - r->play_t) > r->wind_from - 1;
        if ((r->at_start || nowhere) && r->dm.winding && marvin_dm_dir(r->way) < 0 && now - r->play_t < UNWOUND_MAX_S) {
            r->sk_nottape++;        /* it wound back until it stopped: it cannot be here, whatever its pictures' clock says */
            r->at_n = 0;
            rt_slot_free(n);
            return 2;
        }
        const int moved = !r->dm.winding || marvin_dm_moving(&r->dm);
        const double wait = !r->hdv ? UNWOUND_S : r->said_back ? UNWOUND_MAX_S : UNWOUND_HDV_S;
        if (r->joining && (moved || !r->as_n) && r->at_pos < end + n->dur / 2 + 0.5 / r->fps) {
            join_accept(r, 0);
            return 1;
        }
        /* (a deck that says it stands still did not play on: what came was pictures of its winding) */
        if (!moved && r->as_n && !r->as_lost && r->as[0].t < r->play_t + 0.5 && r->deck_state != MARVIN_RETRY_DECK_STOPPED &&
            r->deck_state != MARVIN_RETRY_DECK_PAUSED) {
            if (now - r->play_t < wait || (r->hdv && r->deck_state == MARVIN_RETRY_DECK_BACK && r->steps < 2)) {
                rt_slot_free(n);
                return 2;
            }
            /* it goes on from where the wind was asked for: it never wound */
            rt_slot_free(n);
            r->unwound = 1;
            return 2;
        }
        /* It was in the held tape and was not told to wind since: blank tape and then new tape, whose pictures are to show that (above) */
        if (r->joining && !r->join_wait && r->ver_ok && r->at_n * r->at_dur < 3 * PAST_PROOF_S) {
            rt_slot_free(n);
            return 2;
        }
        /* That it is further on than all that was read cannot be checked against anything: a few pictures that follow each other are not
         * enough (a deck's search pictures may have any clock), and what follows from here on would go to the file as new tape. */
        /* (going on from there for good, with a loss, takes longer to prove than another wind does) */
        if (r->at_n * r->at_dur < (r->joining && r->join_winds >= JOIN_WINDS ? 3 * PAST_PROOF_S : PAST_PROOF_S)) {
            rt_slot_free(n);
            return 2;
        }
        const double over = r->at_pos - end;
        if (r->dm.winding && !r->trk_away)
            landed(r, now);
        r->dm.winding = 0;
        r->tl.late++;
        rt_rlog(r, "retry: that is %.1f s past the end of what is held\n", over);
        rt_slot_free(n);
        rt_aside_drop(r);
        if (r->joining && r->join_winds >= JOIN_WINDS) {
            join_accept(r, over);
            return 1 + 2;
        }
        r->landed_past = 1;
        rt_try_why(r, "landed after the end of what is held", "landed after the end of what is held");
        wind_again(r, now, r->at_pos + r->at_dur, "every wind landed after it");
        return 0;
    }
    const double landing = r->at_pos - fmax(0, r->seek_s - n->dur);
    r->nr_valid = r->skipped = 0;
    if (r->dm.winding && r->trk_away) {
        r->dm.winding = 0;      /* (about there: nothing to learn from) */
        r->dm.from = r->at_pos;
        r->dm.cmd_t = now;
    }
    if (r->dm.winding)
        landed(r, now);
    rt_aside_drop(r);
    r->way_t = now;
    if (r->at_sure)
        r->low_valid = r->low_seen = 0;
    if (r->joining) {
        if (r->at_sure)
            rt_verified(r, now, r->at_pos + n->dur);
        rt_slot_free(n);
        jump_ahead(r);
        return 0;
    }
    double far;
    if (r->lead_in && rt_ahead(r, &far) && far <= rt_lead_len(r)) {
        r->lead_in = 0;
        r->slow_key = r->cand_key;
        r->slow_key_valid = 1;
    }
    const int i = slot_at(r, r->at_pos);
    if (i < 0 || i < r->sec_start) {
        r->sk_before++;
        rt_slot_free(n);
        jump_ahead(r);
        return 0;
    }
    /* the unit before this one is the slot before (the capture's first frame can be the damaged one) */
    slot_t *b = r->before;
    r->before = NULL;
    const int two = b && b->key_valid && i > r->sec_start && r->s[i - 1]->key_valid && b->key == r->s[i - 1]->key;
    const int miss = r->need > 0 && r->need < r->n && r->s[r->need]->hole;     /* what is missing there comes before it */
    if (i - two + miss > r->need && i > r->sec_start && landing > r->s[r->need]->pos - 0.5 && !r->from_start) {
        /* too late: the start of the damage went by unread */
        rt_rlog(r, "retry: too late, %.1f s after the first bad %s: winding again\n", r->s[i]->pos - r->s[r->need]->pos,
                r->hdv ? "GOP" : "frame");
        r->tl.late++;
        rt_slot_free(n);
        rt_slot_free(b);
        if (r->reseeks >= MAX_RESEEKS) {
            rt_count_given_up(r);
            rt_attempt_end(r, now, 0);
            return 0;
        }
        rt_try_why(r, "landed too late", "landed too late");
        wind_again(r, now, r->at_pos + r->at_dur, "");
        return 0;
    }
    rt_try_end(r, now, NULL);
    r->matched = 1;
    r->given_up = 0;
    if (r->need > r->first_bad)
        r->reseeks = 0;         /* (they count for each place of a sweep) */
    r->prog_t = now;
    r->nowhere = 0;
    r->read_key_valid = 0;
    /* (a long way to the next bad place: slow play only from the lead before it, rt_reread_covered()) */
    if (!(r->lead_in && rt_ahead(r, &far) && far > rt_lead_len(r) + ANCHOR_S))
        r->lead_in = 0;
    r->probing = 0;
    r->phase = MARVIN_RETRY_REREADING;
    r->cursor = i;
    rt_verified(r, now, r->s[i]->pos + r->s[i]->dur);       /* (it may have landed just before the end of what is held) */
    if (two)
        rt_merge_into(r, i - 1, b);
    rt_slot_free(b);
    rt_merge_into(r, i, n);
    rt_hole_check(r, i);
    rt_slot_free(n);
    return 0;
}

/* Find the slot a re-read key belongs to: from `from` on, then anywhere in the section. */
static int find_key(const marvin_retry_t *r, int64_t key, int from)
{
    if (from < r->sec_start) from = r->sec_start;
    for (int i = from; i <= r->sec_end && i < r->n; i++)
        if (r->s[i]->key_valid && r->s[i]->key == key)
            return i;
    for (int i = r->sec_start; i < from && i < r->n; i++)
        if (r->s[i]->key_valid && r->s[i]->key == key)
            return i;
    return -1;
}

static int64_t section_last_key(const marvin_retry_t *r, int *valid)
{
    for (int i = r->sec_end; i >= r->sec_start && i >= 0; i--)
        if (i < r->n && r->s[i]->key_valid) {
            *valid = 1;
            return r->s[i]->key;
        }
    *valid = 0;
    return 0;
}

/* The last slot read that has a timecode (DV: damage can hide it for a few frames). */
static int keyed_before(const marvin_retry_t *r)
{
    int i = r->cursor;
    while (!r->hdv && i > r->sec_start && i > r->cursor - KEY_FROM && !r->s[i]->key_valid)
        i--;
    return i;
}

/* A re-read slot, lined up with what is held. Returns 1 when it is past the section (new tape): the caller appends it live. Takes ownership
 * of n otherwise. */
static int reread_slot(marvin_retry_t *r, slot_t *n)
{
    /* lined up: the next slot, by key or by position */
    int i = -1;
    r->stray = 0;
    if (!r->hdv && n->key_valid) {
        /* a damaged frame whose timecode does not go on from the one before: the deck shows an old one in a dropout, and
         * what is in the frame is as old */
        const slot_t *c = r->s[r->cursor];
        const int at = keyed_before(r);
        const int on = (c->key_valid && rt_key_next(r, c->key, n->key)) || (r->read_key_valid && rt_key_next(r, r->read_key, n->key)) ||
                       (at < r->cursor && r->s[at]->key_valid && rt_key_next(r, r->s[at]->key + r->cursor - at, n->key));
        r->read_key = n->key;
        r->read_key_valid = 1;
        if (!on && rt_video_bad(n)) {
            r->stray = 1;   /* (unless another recording begins with it: stray_is_new()) */
            rt_slot_free(n);
            return 0;
        }
    }
    if (n->key_valid) {
        i = find_key(r, n->key, r->cursor + 1);
        /* the same timecode in another recording: another picture, or (tape that plays does not go back) none that says it is the same */
        if (i >= 0 && !r->hdv && fabs(r->s[i]->pos - r->s[r->cursor]->pos) > 1.0 &&
            (other_picture(&r->s[i]->print, &n->print) || other_time_at(r, n, r->s[i]->pos) ||
             (i < r->cursor && marvin_print_match(&r->s[i]->print, &n->print) < 0.25)))
            i = -1;
        const int from = keyed_before(r);
        if (i < 0 && r->s[from]->key_valid) {
            /* held slots without a key of their own (damage hid it): by the distance from the
             * last keyed one */
            const slot_t *c = r->s[from];
            double d = rt_key_seconds(r, n->key, c->key);
            double step = c->dur > 0 ? c->dur : 1.0 / r->fps;
            int j = from + (int)floor(d / step + 0.5);
            if (j > r->cursor && j <= r->sec_end && !r->s[j]->key_valid && !r->s[j]->extra) {
                i = j;
                r->s[i]->key = n->key;
                r->s[i]->key_valid = 1;
            }
        }
        if (i < 0) {
            const slot_t *c = r->s[r->cursor];
            const slot_t *nx = r->cursor + 1 <= r->sec_end ? r->s[r->cursor + 1] : NULL;
            if (c->key_valid && rt_key_near(r, n->key, c->key) && rt_key_diff(r, n->key, c->key) > 0 &&
                nx && nx->key_valid && rt_key_diff(r, nx->key, n->key) > 0 &&
                rt_key_seconds(r, nx->key, c->key) < BREAK_HOLE_S) {
                /* (a gap of frames lost in transit, not a held key that was misread) */
                /* between two held slots: a frame / GOP lost in the first read */
                n->pos = (c->pos + nx->pos) / 2;    /* (a place of its own in the map; the slots after it keep theirs) */
                n->dur = n->dur > 0 ? n->dur : 1.0 / r->fps;
                n->retried = 1;
                n->edge = c->edge;
                n->mended = 2;      /* a unit the first read lost: the session counted it dropped */
                rt_slot_spool(r, n);
                if (rt_fifo_insert(r, r->cursor + 1, n) == 0) {
                    rt_map_insert(r, n);
                    r->sec_end++;
                    if (r->first_bad > r->cursor) r->first_bad++;
                    if (r->last_bad > r->cursor) r->last_bad++;
                    if (r->need > r->cursor) r->need++;
                    r->cursor++;
                    r->mended_now++;
                    r->st.frames_mended++;
                    rt_hole_check(r, r->cursor + 1);
                    return 0;
                }
                rt_slot_free(n);
                return 0;
            }
            int lv;
            int64_t last = section_last_key(r, &lv);
            if (r->cursor >= r->sec_end || (lv && rt_key_near(r, n->key, last) && rt_key_diff(r, n->key, last) > 0))
                return 1;   /* past the section */
            r->stray = 1;
            rt_slot_free(n);   /* a stray key: drop it */
            return 0;
        }
    } else {
        i = r->cursor + 1;
        while (i <= r->sec_end && r->s[i]->extra)
            i++;
        if (i > r->sec_end)
            return 1;
    }
    if (!r->hdv && !n->key_valid && r->s[i]->print.n && n->print.n && other_picture(&r->s[i]->print, &n->print)) {
        /* by its place it would be this one, but it shows something else: the frame that is missing here, or not known */
        if (r->s[i]->hole && r->cursor + 1 == i) {
            n->pos = (r->s[r->cursor]->pos + r->s[i]->pos) / 2;
            n->retried = 1;
            n->edge = r->s[r->cursor]->edge;
            n->mended = 2;
            const slot_t *c = r->s[r->cursor];
            if (c->key_valid && r->s[i]->key_valid && rt_key_next(r, c->key + 1, r->s[i]->key)) {
                n->key = c->key + 1;    /* the only one missing */
                n->key_valid = 1;
            }
            rt_slot_spool(r, n);
            if (rt_fifo_insert(r, i, n) == 0) {
                rt_map_insert(r, n);
                r->sec_end++;
                r->first_bad += r->first_bad >= i;
                r->last_bad += r->last_bad >= i;
                r->need += r->need >= i;
                r->cursor = i;
                r->mended_now++;
                r->st.frames_mended++;
                rt_hole_check(r, i + 1);
                return 0;
            }
        }
        rt_slot_free(n);
        return 0;
    }
    if (!r->hdv && n->key_valid && ((r->reenc != 1 && other_picture(&r->s[i]->print, &n->print)) || other_time_at(r, n, r->s[i]->pos))) {
        /* What is read is not what is held there: never merged. Several in a row: this is another place, with the same timecodes. */
        rt_slot_free(n);
        if (++r->alien_n >= ALIEN_UNITS)
            r->lost_place = 1;
        return 0;
    }
    r->alien_n = 0;
    rt_merge_into(r, i, n);
    if (i > r->cursor)
        r->cursor = i;
    rt_hole_check(r, i);
    rt_slot_free(n);
    return 0;
}

/* The deck never wound: what came since the command is the tape. */
static void never_wound(marvin_retry_t *r, double now)
{
    r->unwound = 0;
    marvin_dm_way_t *w = &r->dm.l.way[r->way];
    const int winding = r->dm.winding;
    r->dm.winding = 0;
    if (!rt_aside_commit(r, now)) {
        r->dm.winding = winding;
        if (winding && r->at_n >= 2)
            landed(r, now);     /* it wound a little: that teaches how long it takes to begin */
        if (winding && r->at_n >= 2 && !r->trk_away && fabs(r->at_pos - r->wind_from) < 3)
            marvin_dm_learn(&w->start, r->play_t - r->rew_t);   /* (or longer) */
        r->dm.winding = 0;
        rt_surprise(r, now, "it goes on near the end of what is held, but not from there");
        wind_again(r, now, r->at_pos + r->at_dur, "every wind landed after it");
        return;
    }
    rt_surprise(r, now, "the deck did not wind, it went on playing");
    r->went_on = 1;
    if (++r->no_wind[r->way] >= 2 || w->ok == 0)
        w->ok = r->no_wind[r->way] >= 2 ? -1 : 0;
    if (r->joining) {
        r->went_on = 0;
        join_accept(r, 0);
        return;
    }
    if (r->dm.l.way[MARVIN_DM_REW].ok < 0 && search_way(r, MARVIN_DM_BACK) < 0) {
        r->phase = MARVIN_RETRY_REWINDING;
        r->play_t = 0;
        rt_give_up(r, now, "the deck does not wind");
        return;
    }
    wind_again(r, now, r->pos, "the deck does not wind");
    r->went_on = 0;
}

/* The re-read is past the end of what is held: what was kept meanwhile is new tape. (The section may want another re-read: then all of it is read again.) */
static void reread_past(marvin_retry_t *r, double now)
{
    int from, cnt;
    aside_t *nw = nw_take(r, &from, &cnt);
    rt_slot_free(r->pend);
    r->pend = NULL;
    rt_attempt_end(r, now, 1);
    nw_append(r, nw, from, cnt, now);
    if (r->phase != MARVIN_RETRY_REWINDING)
        rt_holding_check(r, now, 0.0);
}

/* The re-read is at the end of what is held (no wind since), and what comes has timecodes that are nowhere in the section and pictures that are
 * nowhere on the tape read: another recording begins after it. New tape, from its first unit on. Returns 1 when it took over. */
static int stray_is_new(marvin_retry_t *r, int key_valid, int64_t key, const marvin_print_t *print, int usable, double dur, double now)
{
    marvin_tapemap_place_t q;
    const double d = r->stray_valid && key_valid ? rt_key_seconds(r, key, r->stray_key) : -1;
    const int follows = d > 0 && d <= (r->hdv ? 1.0 : 2.5 / r->fps);
    const int tells = usable && key_valid && print->n && !r->print_doubt && r->map;
    const int seen = tells && marvin_tapemap_by_print(r->map, print, 1, -1, r->pos, r->pos, &q);
    r->stray_key = key;
    r->stray_valid = key_valid && !(seen && q.places == 1);
    if (!r->stray_valid || !r->nw_n || r->nw_lost) {
        r->stray_valid = r->fresh_n = 0;
        return 0;
    }
    if (!follows) {
        r->nw_from = nw_last(r);
        r->fresh_n = 0;
    }
    if (!tells || seen)     /* (says nothing, a still or black picture: what comes after it without a break does) */
        return 0;
    if (++r->fresh_n * dur < 0.9)
        return 0;
    rt_rlog(r, "retry: the re-read is at the end of what is held, and another recording begins there: new tape from its first %s on\n",
            r->hdv ? "GOP" : "frame");
    reread_past(r, now);
    return 1;
}

/* The first unit after the way back, or after a section: new tape. Unless the deck jumped just there, to tape read before (one that rewound by itself at the
 * tape's end): rt_replays() looks at what comes from here on. */
static void append_first(marvin_retry_t *r, const marvin_retry_unit_t *u, double now)
{
    r->replay_hits = 0;
    rt_replays(r, u, now);
    rt_append_live(r, u, now);
}

void rt_reread_push(marvin_retry_t *r, const marvin_retry_unit_t *u, double now)
{
    const int seeking = !r->matched && r->phase == MARVIN_RETRY_SEEKING;
    if (seeking && r->act == MARVIN_RETRY_ACT_PLAY && r->play_t <= 0) {
        rt_wind_push(r, u, now);        /* PLAY has not gone out yet */
        return;
    }
    if (seeking && r->dm.winding && !marvin_dm_moving(&r->dm))
        aside_add(r, u, now);
    if (seeking && r->joining && !r->join_wait && r->ver_ok)
        nw_add(r, u, now);
    const int at_end = !seeking && r->phase == MARVIN_RETRY_REREADING && r->matched && r->ver_ok && !r->ext && !r->join_pass && r->cursor >= 0 &&
                       r->cursor < r->n && r->sec_end == r->n - 1 && r->s[r->sec_end]->pos - r->s[r->cursor]->pos < NEAR_END_S;
    /* Where the tape is hardly readable the re-read loses its place before the end. But the deck plays on: after as much tape as is left of what is held,
     * it is past it. */
    if (!r->hdv && !seeking)
        r->ver_units += 1.0 / r->fps;
    const int gone_by = !r->hdv && !seeking && r->phase == MARVIN_RETRY_REREADING && r->matched && r->ver_ok && !r->ext && !r->join_pass && !r->slow_play &&
                        !r->cfg.slow && r->sec_end == r->n - 1 && r->ver_units > r->pos - r->ver_pos + 0.5 / r->fps;
    if (at_end || gone_by)
        nw_add(r, u, now);
    else if (!seeking && r->nw_n)
        rt_nw_free(r);
    if (!r->hdv) {
        slot_t *n = rt_make_slot(r, u, now, 0);
        if (!n) return;
        n->read = r->read;
        int past;
        if (seeking) {
            past = seek_slot(r, n, now);
            if (past == 4)
                return;
            if (r->unwound)
                never_wound(r, now);
            if (past & 1) {
                if (past == 1)
                    rt_slot_free(n);
                r->prev_len = 0;
                append_first(r, u, now);
            } else if (r->phase == MARVIN_RETRY_REREADING) {
                rt_reread_covered(r, now);
            }
            return;
        }
        const int was = r->cursor;
        const marvin_print_t print = n->print;
        const int kv = n->key_valid, usable = !rt_video_bad(n) && r->reenc != 1;
        const int64_t key = n->key;
        const double dur = n->dur;
        past = reread_slot(r, n);
        if (at_end && !past && r->stray && stray_is_new(r, kv, key, &print, usable, dur, now))
            return;
        /* the first frame after what is held goes on from one that was dropped, for not going on from there: both are new tape */
        const double on = r->stray_valid && kv ? rt_key_seconds(r, key, r->stray_key) : -1;
        const int begun = at_end && past && on > 0 && on <= 2.5 / r->fps && r->nw_n && !r->nw_lost;
        if (!r->stray)
            r->fresh_n = r->stray_valid = 0;
        if (r->lost_place) {
            r->lost_place = r->alien_n = 0;
            rt_surprise(r, now, "it re-reads other tape than what is held at these timecodes");
            wind_again(r, now, marvin_dm_where(&r->dm, now, NULL, NULL), "the place cannot be told from another with the same timecodes");
            return;
        }
        r->nowhere = r->cursor > was ? 0 : r->nowhere + !past;
        if (r->cursor > was) {
            r->prog_t = now;
            rt_verified(r, now, r->s[r->cursor]->pos + r->s[r->cursor]->dur);
        } else if (gone_by && !past && r->ver_units > r->pos - r->ver_pos + GONE_BY_S && r->nw_n && !r->nw_lost) {
            const int n_new = (int)(GONE_BY_S * r->fps);
            r->nw_from = r->nw_n > n_new ? r->nw_n - n_new : 0;
            rt_rlog(r, "retry: the re-read lost its place %.1f s before the end of what is held, and the deck played on past it: new tape\n",
                    r->pos - r->ver_pos);
            reread_past(r, now);
            return;
        }
        if (!past) {
            rt_reread_covered(r, now);
            return;
        }
        rt_slot_free(n);
        r->prev_len = 0;    /* graded again below: not against itself */
        if (r->slow_trying && marvin_retry_plays_slow(r)) {
            /* past the section, but the slow mode is still being looked for: on, and this is part
             * of the section (marvin_retry_tick() ends it) */
            if (!r->ext) {
                r->ext = 1;
                r->ext_pos = r->pos;
            }
            rt_append_live(r, u, now);
            r->sec_end = r->cursor = r->n - 1;
            return;
        }
        if (begun && !rt_sound_wants_more(r)) {
            reread_past(r, now);
            return;
        }
        if (rt_sound_wants_more(r)) {
            /* new tape, after the section: it goes live, and its sound is that of the section's end */
            r->run_on++;
            rt_append_live(r, u, now);
            return;
        }
        /* the first frame after the section: wind again, or carry on */
        rt_attempt_end(r, now, 1);
        if (r->phase == MARVIN_RETRY_REWINDING) {
            aside_add(r, u, now);
        } else {
            append_first(r, u, now);
            rt_holding_check(r, now, 0.0);
        }
        return;
    }
    /* HDV: assemble the re-read GOP first */
    if (r->pend && u->opens_gop && r->pend->n) {
        slot_t *g = r->pend;
        r->pend = NULL;
        g->complete = 1;
        int past;
        if (seeking) {
            past = seek_slot(r, g, now);
            if (past == 4)
                return;
            if (r->unwound) {
                never_wound(r, now);
                return;         /* (this unit was aside too) */
            }
            if (past == 2 || past == 0)
                past = 0;
            else if (past == 3)
                g = NULL;
        } else {
            const int was = r->cursor;
            const marvin_print_t print = g->print;
            const int kv = g->key_valid, usable = !g->damaged, pics = g->pics;
            const int64_t key = g->key;
            const double dur = g->dur;
            past = reread_slot(r, g);
            r->nowhere = r->cursor > was ? 0 : r->nowhere + (past ? 0 : (unsigned)pics);
            if (r->cursor > was) {
                r->prog_t = now;
                rt_verified(r, now, r->s[r->cursor]->pos + r->s[r->cursor]->dur);
                if (at_end)
                    nw_add(r, u, now);      /* (the unit that opens the next GOP) */
            }
            if (at_end && !past && r->stray && stray_is_new(r, kv, key, &print, usable, dur, now))
                return;
            if (!r->stray)
                r->fresh_n = r->stray_valid = 0;
        }
        if (past) {
            const int cut = at_end && !r->nw_lost ? nw_after_cut(r) : -1;
            if (cut >= 0) {
                /* the recording after the held one began in the middle of a GOP: from there on */
                r->nw_from = cut;
                rt_slot_free(g);
                reread_past(r, now);
                return;
            }
            if (r->phase == MARVIN_RETRY_REREADING)
                rt_attempt_end(r, now, 1);
            if (r->phase == MARVIN_RETRY_REWINDING) {
                rt_slot_free(g);        /* read again after the section */
                return;
            }
            if (g) {
                /* the GOP is new tape: it goes live */
                g->pos = r->pos;
                g->retried = 0;
                g->edge = g->pos < r->edge_until - 1e-9;
                r->pos += g->dur;
                rt_slot_spool(r, g);
                if (rt_fifo_insert(r, r->n, g) != 0) {
                    rt_slot_free(g);
                } else {
                    rt_judge_slot(r, r->n - 1, now);
                    rt_mute_feed(r, g, 0, now);
                }
            }
            append_first(r, u, now);
            rt_holding_check(r, now, 0.0);
            return;
        }
        if (!r->fresh_n)
            r->nw_cut = -1;     /* (that GOP was not the first of new tape) */
        if (r->phase == MARVIN_RETRY_REREADING)
            rt_reread_covered(r, now);
        if (r->phase == MARVIN_RETRY_REWINDING)
            return;             /* this unit was read before the wind */
    }
    /* (pictures lost in transit just before this one: the GOP is the same, with a hole) */
    const double on = r->pend && u->dts_valid && r->pend->ldts_valid ? rt_key_seconds(r, u->dts, r->pend->ldts) : 0;
    const int hole = u->lost_before && !u->opens_gop && on > 0 && on < 1.0;
    if (r->pend && u->dts_valid && r->pend->ldts_valid && !hole && !rt_dts_follows(r, r->pend->ldts, u->dts, r->pend->ldts_ago)) {
        /* the deck jumped (a stale picture, the wind taking effect): what was assembled is not
         * one stretch of tape */
        rt_slot_free(r->pend);
        r->pend = NULL;
        if (!u->opens_gop) {
            int i = r->nw_n - 2;        /* (with what came of the GOP before the jump) */
            while (i > 0 && !r->nw[i].u.opens_gop)
                i--;
            r->nw_cut = i >= 0 ? i : r->nw_n - 1;
            return;
        }
    }
    if (!r->pend) {
        if (!u->opens_gop)
            return;             /* a GOP that began before: its start is not there */
        r->pend = rt_make_slot(r, u, now, 0);
        if (r->pend) r->pend->read = r->read;
        return;
    }
    if (rt_slot_add(r, r->pend, u, 0) != 0)
        return;
    if (u->picture) {
        r->pend->pics++;
        r->pend->dur += 1.0 / r->fps;
    }
    if (u->damaged) r->pend->damaged++;
    if (u->lost_before) r->pend->hole = 1;
    r->pend->lost += u->lost_before != 0;
    if (u->dts_valid) {
        r->pend->ldts_valid = 1;
        r->pend->ldts = u->dts;
        r->pend->ldts_ago = 0;
    } else if (u->picture) {
        r->pend->ldts_ago++;
    }
}

/* HDV: no more pictures come (the recording's end): the GOP being read is all there is of it. */
void rt_pend_flush(marvin_retry_t *r, double now)
{
    slot_t *g = r->pend;
    if (!g || !r->hdv || r->phase != MARVIN_RETRY_REREADING)
        return;
    r->pend = NULL;
    g->complete = 1;
    if (!reread_slot(r, g))
        return;
    g->pos = r->pos;
    g->edge = g->pos < r->edge_until - 1e-9;
    r->pos += g->dur;
    rt_slot_spool(r, g);
    if (rt_fifo_insert(r, r->n, g) != 0) {
        rt_slot_free(g);
        return;
    }
    rt_judge_slot(r, r->n - 1, now);
    rt_mute_feed(r, g, 0, now);
    r->sec_end = r->n - 1;
}
