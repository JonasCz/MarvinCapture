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

/* Retry of bad tape sections: grading what arrives, merging a re-read into what is held. */

#include "marvin_retry_priv.h"

/* Whether the timecode of slot i can be relied on: an undamaged picture, and one next to it follows. */
static int key_sure(const marvin_retry_t *r, int i)
{
    const slot_t *s = r->s[i], *p = i > 0 ? r->s[i - 1] : NULL, *q = i + 1 < r->n ? r->s[i + 1] : NULL;
    return s->key_valid && !s->extra && !rt_video_bad(s) &&
           ((p && p->key_valid && !p->extra && rt_key_next(r, p->key, s->key)) ||
            (q && q->key_valid && !q->extra && rt_key_next(r, s->key, q->key)));
}

/* Gives slot s the timecode key. What a frame with another one shows is not this frame: all of it is to be replaced. */
static void key_give(slot_t *s, int64_t key)
{
    if (s->key_valid && s->key != key) {
        const size_t nb = s->u[0].len / DV_BLOCK_SIZE;
        if (!s->map)
            s->map = malloc(nb ? nb : 1);
        if (s->map)
            memset(s->map, DV_BLOCK_ERROR, nb);
        s->grade = DV_BLOCK_ERROR;
        s->snd_sure = 0;
        s->print.n = 0;
    }
    s->key = key;
    s->key_valid = 1;
}

/* Which of n frames from slot `at` on go with which of m timecodes from `key` on, in order, all of the fewer ones used: so that
 * most keep the timecode they came with (*own). Returns which of the more to leave out (n > m: frames, else timecodes; to be
 * freed), NULL without memory. */
static uint8_t *keys_align(const marvin_retry_t *r, int at, int n, int64_t key, int m, int *own)
{
    const int many = n > m ? n : m, few = n > m ? m : n, off = many - few, w = off + 1;
    /* best[i][o]: the first i of the many, o of them left out */
    int *best = malloc((size_t)(many + 1) * (size_t)w * sizeof(int));
    uint8_t *skip = calloc((size_t)many + 1, 1);
    if (!best || !skip) {
        free(best);
        free(skip);
        return NULL;
    }
    for (int i = 0; i <= many; i++)
        for (int o = 0; o < w; o++) {
            int b = i == 0 && o == 0 ? 0 : -1000000;
            if (i > 0 && o > 0 && best[(i - 1) * w + o - 1] > b)
                b = best[(i - 1) * w + o - 1];
            if (i > 0 && i - o >= 1 && i - o <= few) {
                const int f = i - 1, g = i - o - 1;     /* this one of the many, that of the few */
                const slot_t *s = r->s[at + (n > m ? f : g)];
                const int v = best[(i - 1) * w + o] + (s->key_valid && s->key == key + (n > m ? g : f));
                if (v > b)
                    b = v;
            }
            best[i * w + o] = b;
        }
    *own = best[many * w + off];
    for (int i = many, o = off; i > 0; i--)
        if (o > 0 && best[(i - 1) * w + o - 1] == best[i * w + o]) {
            skip[i - 1] = 1;
            o--;
        }
    free(best);
    return skip;
}

/* DV: in a dropout the deck loses its hold of the tape: it repeats and skips timecodes (Panasonic NV-GS17: 50 frames for 41
 * timecodes, each a mixture of two frames) or shows old ones, so it sends more or fewer frames than the tape has there. Where the timecodes before and after it can be relied on, and are as far apart as the time that
 * passed (the frames that came) says, the frames between get the ones they must have; what is too many is marked
 * (rt_extras_drop()), what is missing a re-read puts in. */
void rt_keys_repair(marvin_retry_t *r)
{
    if (r->hdv)
        return;
    int a = -1;
    /* the usual dropouts, as many frames as timecodes and none with a wrong one: told together */
    int plain = 0, plain_frames = 0, longest = 0;
    char first[32] = "", last[32] = "", at_longest[32] = "";
    for (int b = r->sec_start > 0 ? r->sec_start : 0; b < r->n; b++) {
        if (!key_sure(r, b))
            continue;
        const int from = a;
        a = b;
        if (from < 0 || b == from + 1)
            continue;
        /* n frames for m timecodes */
        const int64_t k0 = r->s[from]->key, k1 = r->s[b]->key, m = k1 - k0 - 1;
        int n = 0, wrong = 0, had = 0;
        for (int i = from + 1; i < b; i++) {
            had += r->s[i]->extra;
            if (r->s[i]->extra)
                continue;
            n++;
            wrong += !r->s[i]->key_valid || r->s[i]->key != k0 + n;
        }
        if (!wrong && n == m)
            continue;
        if (had || m < 1 || n < 1 || n > KEYS_MAX_S * r->fps || n < KEYS_RATE_MIN * (double)m - 2 ||
            n > KEYS_RATE_MAX * (double)m + 2) {
            if (wrong && !had)
                rt_rlog(r, "retry: timecodes at %.1f s of tape: %d frame(s) came for %lld between the good ones: left as read\n",
                     r->s[from + 1]->pos, n, (long long)m);
            continue;
        }
        int best = 0;
        uint8_t *skip = keys_align(r, from + 1, n, k0 + 1, (int)m, &best);
        if (!skip)
            continue;
        char was[160];
        size_t o = 0;
        was[0] = 0;
        for (int i = from + 1; i < b && o + 24 < sizeof(was); i++) {
            const slot_t *s = r->s[i], *p = r->s[i - 1];
            char t[32];
            if (i > from + 1 && s->key_valid && p->key_valid && rt_key_next(r, p->key, s->key))
                continue;
            o += (size_t)snprintf(was + o, sizeof(was) - o, " %s", s->key_valid ? rt_place_text(r, s, t, sizeof(t)) : "none");
        }
        int fixed = 0, odd = 0;
        const int few = n < m ? n : (int)m;
        for (int i = 0, k = 0; i < n || (n < m && k < m);) {
            /* skip: by frame if they are too many, by timecode if too few */
            if (n < m && skip[k]) {
                k++;
                r->s[from + 1 + i]->hole = 1;   /* the next one, or the good one after: the re-read has to come this far */
                continue;
            }
            slot_t *s = r->s[from + 1 + i];
            if (n >= m && skip[i++]) {
                s->extra = 1;
                s->key_valid = 0;
                continue;
            }
            if (n < m)
                i++;
            const int64_t key = k0 + 1 + k++;
            fixed += !s->key_valid || s->key != key;
            odd += s->key_valid && s->key != key;
            key_give(s, key);
            rt_map_fix(r, s);
        }
        free(skip);
        char t0[32], t1[32];
        if (n == m && !odd) {
            rt_place_text(r, r->s[from], t0, sizeof(t0));
            if (!plain++)
                snprintf(first, sizeof(first), "%s", t0);
            snprintf(last, sizeof(last), "%s", rt_place_text(r, r->s[b], t1, sizeof(t1)));
            plain_frames += fixed;
            if (n > longest) {
                longest = n;
                snprintf(at_longest, sizeof(at_longest), "%s", t0);
            }
            continue;
        }
        rt_rlog(r, "retry: timecodes in a dropout between %s and %s: %d frame(s) came for %lld; %d right, %d put right, %d too many, "
                 "%lld missing (runs began at%s)\n", rt_place_text(r, r->s[from], t0, sizeof(t0)),
             rt_place_text(r, r->s[b], t1, sizeof(t1)), n, (long long)m, best, fixed, n - few,
             (long long)m - few, was);
    }
    if (plain)
        rt_rlog(r, "retry: timecodes in a dropout: %d place(s) between %s and %s, as many frames as the tape has there, %d without a timecode "
                   "given theirs; the longest %d frame(s) after %s\n", plain, first, last, plain_frames, longest, at_longest);
    /* what is bad may be more now */
    if (r->sec_start >= 0)
        for (int i = r->sec_start; i < r->n; i++)
            if (rt_slot_bad(r, r->s[i])) {
                if (i < r->first_bad)
                    r->first_bad = i;
                break;
            }
}

/* Takes the frames the deck made up out where the tape's own around them are there, good, and follow each other. */
void rt_extras_drop(marvin_retry_t *r)
{
    int out = 0;
    for (int i = r->sec_start > 0 ? r->sec_start : 1; i < r->n; i++) {
        if (!r->s[i]->extra)
            continue;
        int e = i;
        while (e < r->n && r->s[e]->extra)
            e++;
        const slot_t *p = r->s[i - 1], *q = e < r->n ? r->s[e] : NULL;
        if (!q || !p->key_valid || !q->key_valid || !rt_key_next(r, p->key, q->key) || rt_slot_bad(r, p) || rt_slot_bad(r, q)) {
            i = e;
            continue;
        }
        const int k = e - i;
        for (int j = i; j < e; j++) {
            r->held_bytes -= r->s[j]->bytes;
            if (r->map && r->s[j]->mapped)
                marvin_tapemap_remove(r->map, r->s[j]->pos - 1e-6, r->s[j]->pos + r->s[j]->dur / 2);
            if (r->snd && r->snd->held_of == r->s[j])
                r->snd->held_of = NULL;
            rt_slot_free(r->s[j]);
        }
        memmove(r->s + i, r->s + e, (size_t)(r->n - e) * sizeof(slot_t *));
        r->n -= k;
        int *const at[] = { &r->first_bad, &r->last_bad, &r->sec_end, &r->cursor, &r->need };
        for (int j = 0; j < 5; j++)
            if (*at[j] >= e)
                *at[j] -= k;
            else if (*at[j] >= i)
                *at[j] = i - 1;
        out += k;
    }
    if (out)
        rt_rlog(r, "retry: %d frame(s) taken out that the tape does not have (the deck repeated old ones in a dropout)\n", out);
}

/* Frames the deck itself skipped (it changed its speed): the timecode runs ahead from one slot to the
 * next, from tape position `from` on, and goes on from there. Marked as holes, which a re-read fills. */
unsigned rt_mark_gaps(marvin_retry_t *r, double from)
{
    unsigned n = 0;
    for (int i = 1; i < r->n; i++) {
        const slot_t *p = r->s[i - 1], *q = i + 1 < r->n ? r->s[i + 1] : NULL;
        slot_t *s = r->s[i];
        if (s->pos < from - 1e-9 || s->hole || !p->key_valid || !s->key_valid)
            continue;
        double d = rt_key_seconds(r, s->key, p->key);
        double step = (p->dur > 0 ? p->dur : 1.0 / r->fps) + 0.5 / r->fps + rt_key_skips(r, p->key, s->key) / 30.0;
        if (d <= step || d >= BREAK_HOLE_S)
            continue;
        if (q && q->key_valid) {
            double e = rt_key_seconds(r, q->key, s->key);
            if (e <= 0 || e >= BREAK_HOLE_S)
                continue;       /* a misread timecode */
        }
        s->hole = 1;
        n++;
    }
    return n;
}

/* Damage in the audio blocks of a group (marvin_sndalign.h). */
int rt_audio_bad(const slot_t *s, int group)
{
    if (!s->map || !s->n)
        return 0;
    int half = (int)(s->u[0].len / DV_SEQ_SIZE) / 2;
    for (int i = group * half; i < (group + 1) * half; i++)
        for (int j = 0; j < 9; j++)
            if (s->map[i * DV_SEQ_BLOCKS + 6 + j * 16] > DV_BLOCK_SUSPECT)
                return 1;
    return 0;
}

int rt_video_bad(const slot_t *s)
{
    if (!s->map || !s->n)
        return 0;
    for (size_t b = 0; b < s->u[0].len / DV_BLOCK_SIZE; b++)
        if (s->map[b] > DV_BLOCK_SUSPECT && !(b % DV_SEQ_BLOCKS >= 6 && (b % DV_SEQ_BLOCKS - 6) % 16 == 0))
            return 1;
    return 0;
}

/* Half of the frame's video blocks or more are damaged. */
int rt_mostly_bad(const slot_t *s)
{
    unsigned bad = 0, n = 0;
    for (size_t b = 0; s->map && b < s->u[0].len / DV_BLOCK_SIZE; b++) {
        const unsigned k = b % DV_SEQ_BLOCKS;
        if (k < 6 || (k - 6) % 16 == 0)
            continue;
        n++;
        bad += s->map[b] > DV_BLOCK_SUSPECT;
    }
    return n && bad * 2 >= n;
}

/* Whether the source re-encodes all it sends (pct: STA 14, of this frame's video blocks): found out once, from the tape as it
 * plays. A deck sends such frames for up to a second after a search too, and a few as it changes its speed: those are its
 * concealment, so nothing read while it winds or re-reads counts. */
static void reenc_watch(marvin_retry_t *r, int pct)
{
    if (r->reenc >= 0 || (r->phase != MARVIN_RETRY_IDLE && r->phase != MARVIN_RETRY_HOLDING) || r->settling)
        return;
    const int all = pct >= DV_REENCODED_PCT;
    if (!all && pct > 50)
        return;     /* with damage besides: says nothing */
    r->run14 = all ? r->run14 + 1 : 0;
    r->run_other = all ? 0 : r->run_other + 1;
    if (r->run_other >= REENC_NO)
        r->reenc = 0;
    if (r->run14 >= REENC_YES) {
        r->reenc = 1;
        rt_rlog(r, "retry: every video block of %d frames in a row is STA 14: the source re-encodes, that is no damage\n",
             REENC_YES);
    }
}

/* ---- arriving units --------------------------------------------------- */

/* Grades a DV frame (data, len: the bytes as they arrived); the map is kept only for a frame with
 * something wrong (a whole tape of good frames keeps none). */
static void dv_grade(marvin_retry_t *r, slot_t *s, const uint8_t *data, size_t len)
{
    if (r->reenc < 0)
        reenc_watch(r, dv_error_sta14_pct(data, len));
    size_t nb = len / 80;
    if (r->mapcap < nb) {
        uint8_t *m = realloc(r->mapbuf, nb ? nb : 1);
        if (!m) { s->grade = DV_BLOCK_ERROR; return; }
        r->mapbuf = m;
        r->mapcap = nb;
    }
    const uint8_t *prev = r->prev && r->prev_len == len ? r->prev : NULL;
    int g = dv_error_block_map(data, len, prev, r->reenc != 0, r->mapbuf);
    if (g < 0) {
        memset(r->mapbuf, DV_BLOCK_ERROR, nb);
        g = DV_BLOCK_ERROR;
    }
    s->grade = g;
    free(s->map);
    s->map = NULL;
    if (g > DV_BLOCK_GOOD) {
        s->map = malloc(nb ? nb : 1);
        if (s->map)
            memcpy(s->map, r->mapbuf, nb);
        else
            s->grade = DV_BLOCK_ERROR;
    }
    if (r->prev_cap < len) {
        uint8_t *p = realloc(r->prev, len);
        if (!p) { r->prev_len = 0; return; }
        r->prev = p;
        r->prev_cap = len;
    }
    memcpy(r->prev, data, len);
    r->prev_len = len;
}

/* ---- muted sound (marvin_mute.h) --------------------------------------- */

static int mutes_count(const marvin_retry_t *r)
{
    return r->cfg.trigger != MARVIN_RETRY_TRIGGER_UNCORRECTED;  /* (a mute is a concealment) */
}

/* DV: a frame's sound is to be replaced: all of it, it can be half a mute. */
static void mute_grade(slot_t *s)
{
    const size_t nb = s->u[0].len / DV_BLOCK_SIZE;
    if (!s->map)
        s->map = calloc(nb ? nb : 1, 1);
    if (s->map)
        for (size_t b = 6; b < nb; b += 16) {
            if (b % DV_SEQ_BLOCKS < 6)
                b += 6;
            if (b < nb && s->map[b] < DV_BLOCK_CONCEALED)
                s->map[b] = DV_BLOCK_CONCEALED;
        }
    if (s->grade < DV_BLOCK_CONCEALED)
        s->grade = DV_BLOCK_CONCEALED;
}

/* The re-read is just as silent: that is what the tape has. */
static void mute_keep(marvin_retry_t *r, slot_t *s)
{
    s->mute = 0;
    s->mute_kept = 1;
    r->mutes_kept++;
    if (r->hdv)
        return;
    s->grade = DV_BLOCK_GOOD;
    for (size_t b = 0; s->map && b < s->u[0].len / DV_BLOCK_SIZE; b++) {
        const size_t k = b % DV_SEQ_BLOCKS;
        if (k >= 6 && (k - 6) % 16 == 0 && s->map[b] == DV_BLOCK_CONCEALED)
            s->map[b] = DV_BLOCK_GOOD;
        if (s->map[b] > s->grade)
            s->grade = s->map[b];
    }
    if (s->grade == DV_BLOCK_GOOD) {
        free(s->map);
        s->map = NULL;
    }
}

/* Where the silence not decided yet begins, tape seconds; -1 none. */
double rt_mute_from(const marvin_retry_t *r)
{
    const int64_t k = mutes_count(r) ? marvin_mute_undecided(&r->mu) : -1;
    for (int i = r->n - 1; k >= 0 && i >= 0; i--)
        if (r->s[i]->mu_n && r->s[i]->mu_first <= k)
            return r->s[i]->pos;
    return -1;
}

static void mute_found(marvin_retry_t *r, const marvin_mute_run_t *m, double now)
{
    int first = -1, marked = 0;
    for (int i = 0; i < r->n; i++) {
        slot_t *s = r->s[i];
        if (!s->mu_n || s->mu_last < m->first || s->mu_first > m->last || s->retried || s->mute)
            continue;
        s->mute = 1;
        if (!r->hdv)
            mute_grade(s);
        marked++;
        if (first < 0)
            first = i;
        if (!rt_slot_judged(r, s) || r->unreadable)
            continue;       /* (the GOP still growing is judged when it is whole) */
        const int last_bad = r->last_bad;
        rt_judge_slot(r, i, now);
        if (r->phase == MARVIN_RETRY_HOLDING && !r->settling && rt_slot_bad(r, s)) {
            /* it came before damage that is held already */
            if (i < r->first_bad) {
                r->first_bad = i;
                r->sec_start = rt_anchor_start(r, i);
            }
            if (r->last_bad < last_bad)
                r->last_bad = last_bad;
        }
    }
    if (marked)
        rt_rlog(r, "retry: the sound is muted for %.2f s at %.1f s of tape\n", m->ms / 1000.0, r->s[first]->pos);
}

/* Units of a slot at the live end, from unit j on: part of the tape's sound as it goes on. */
void rt_mute_feed(marvin_retry_t *r, slot_t *s, int j, double now)
{
    for (; j < s->n; j++) {
        if (!s->mu_n++)
            s->mu_first = r->mu.units;
        s->mu_last = r->mu.units;
        marvin_mute_feed(&r->mu, &s->u[j].mu);
    }
    marvin_mute_run_t m;
    while (marvin_mute_next(&r->mu, &m))
        if (mutes_count(r))
            mute_found(r, &m, now);
}

/* A new slot from one DV frame / the start of an HDV GOP, at the live end. */
slot_t *rt_make_slot(marvin_retry_t *r, const marvin_retry_unit_t *u, double now, int disk)
{
    slot_t *s = rt_slot_new();
    if (!s) return NULL;
    if (rt_slot_add(r, s, u, disk) != 0) { rt_slot_free(s); return NULL; }
    s->key_valid = u->key_valid;
    s->key = u->key;
    if (u->tc_valid) {
        s->dtc_valid = 1;
        s->dtc = u->tc;
    } else if (r->deck_tc_valid && now - r->deck_tc_t < 2.0) {
        s->dtc_valid = 1;
        s->dtc = r->deck_tc;
    }
    s->read = r->read;
    s->hole = u->lost_before ? 1 : 0;
    s->lost = r->hdv && u->lost_before;
    if (r->hdv) {
        s->ldts_valid = u->dts_valid;
        s->ldts = u->dts;
        s->pics = u->picture ? 1 : 0;
        s->damaged = u->damaged ? 1 : 0;
        s->dur = u->picture ? 1.0 / r->fps : 0;
        if (u->picture && !u->damaged)
            marvin_print_hdv(u->data, u->len, &s->print);
    } else {
        s->dur = 1.0 / r->fps;
        marvin_print_dv(u->data, u->len, r->reenc == 1, &s->print);
        dv_grade(r, s, u->data, u->len);
        s->atn_valid = dv_subcode_track(u->data, u->len, &s->atn, &s->atn_bf);
        r->trk_frames |= s->atn_valid;
        s->clock_valid = u->clock_valid && !rt_video_bad(s);
        s->clock = u->clock;
        if (r->slow_asked) {
            s->snd_sure = marvin_snd_layout(u->data, u->len, &s->snd) && u->sound == MARVIN_RETRY_SOUND_TAPE;
            s->late = u->sound != MARVIN_RETRY_SOUND_TAPE;
            s->heard = r->heard;
        }
    }
    return s;
}

/* Appends a unit at the live end (passing through, holding, the tail before a wind). */
void rt_append_live(marvin_retry_t *r, const marvin_retry_unit_t *u, double now)
{
    /* frames that never arrived: a hole in front of this unit */
    int hole = r->lost_pending ? 1 : 0;
    r->lost_pending = 0;
    if (r->hdv) {
        slot_t *cur = r->n ? r->s[r->n - 1] : NULL;
        if (!cur || (u->opens_gop && cur->n) || cur->complete) {
            if (cur && !cur->complete) {
                cur->complete = 1;
                rt_judge_slot(r, r->n - 1, now);
            }
            slot_t *s = rt_make_slot(r, u, now, rt_spool_wanted(r));
            if (!s) return;
            s->pos = r->pos;
            /* units lost inside the GOP before: whole GOPs may be gone behind it too. A re-read has to come on to here, not only to it. */
            if (cur && cur->hole && cur->key_valid && s->key_valid && rt_key_seconds(r, s->key, cur->key) > cur->dur + 0.5 / r->fps)
                hole = 1;
            s->hole |= hole;
            s->edge = s->pos < r->edge_until - 1e-9;
            r->pos += s->dur;
            if (rt_fifo_insert(r, r->n, s) != 0) { rt_slot_free(s); return; }
            rt_break_watch(r, s, u);
            rt_mute_feed(r, s, 0, now);
        } else {
            if (rt_slot_add(r, cur, u, rt_spool_wanted(r)) != 0) return;
            r->held_bytes += u->len;
            if (u->picture) {
                cur->pics++;
                cur->dur += 1.0 / r->fps;
                r->pos += 1.0 / r->fps;
            }
            if (u->damaged) cur->damaged++;
            if (u->lost_before || hole) cur->hole = 1;
            cur->lost += u->lost_before != 0;
            if (u->dts_valid) {
                cur->ldts_valid = 1;
                cur->ldts = u->dts;
            }
            rt_mute_feed(r, cur, cur->n - 1, now);
        }
    } else {
        slot_t *s = rt_make_slot(r, u, now, rt_spool_wanted(r));
        if (!s) return;
        s->pos = r->pos;
        s->hole |= hole;
        s->edge = s->pos < r->edge_until - 1e-9;
        r->pos += s->dur;
        if (rt_fifo_insert(r, r->n, s) != 0) { rt_slot_free(s); return; }
        rt_break_watch(r, s, u);
        rt_judge_slot(r, r->n - 1, now);
        rt_mute_feed(r, s, 0, now);
    }
}

/* A bad slot made better by this attempt: counted once per attempt, however often the deck sends
 * the same frame (a still frame repeated around PLAY). */
void rt_count_mended(marvin_retry_t *r, slot_t *s)
{
    if (s->mend_read == r->read + 1)
        return;
    s->mend_read = r->read + 1;
    r->mended_now++;
}

/* The GOP n, read again for slot i, has only its own pictures: with the beginning of the next GOP lost, that one's are in it too. */
static int ends_before_next(const marvin_retry_t *r, int i, const slot_t *n)
{
    const slot_t *next = i + 1 < r->n ? r->s[i + 1] : NULL;
    return next && next->key_valid && n->key_valid && rt_key_seconds(r, next->key, n->key) > n->dur - 0.5 / r->fps;
}

/* Merges a re-read slot (n = the re-read DV frame / HDV GOP, owned by the caller) into slot i. */
static void merge(marvin_retry_t *r, int i, slot_t *n)
{
    slot_t *s = r->s[i];
    int better = 0;
    r->tl.read_n++;
    r->tl.read_bad += r->hdv ? n->damaged > 0 : n->map && (n->late ? rt_video_bad(n) : n->grade > DV_BLOCK_SUSPECT);
    const int n_bad = r->hdv ? n->damaged || n->hole : rt_audio_bad(n, 0) || rt_audio_bad(n, 1);
    if (s->mute && !n->late && !n_bad && n->silent_ms * 10 >= s->silent_ms * 8)
        mute_keep(r, s);
    /* the other way round: silence where there was sound is no better sound */
    const int muted = mutes_count(r) && !n->late && n->sound_ms + 10 < s->sound_ms && n->silent_ms > s->silent_ms + 10;
    if (r->hdv) {
        int before = rt_slot_bad(r, s);
        /* By the good pictures in it: the most of them. The GOP stays whole, its pictures are not put together from several reads: a camera
         * that cannot read on sends nothing more until a GOP begins (HDR-HC1E, HV30), so the longer of two reads has all that the
         * shorter one has. */
        const int more = n->pics - n->damaged > s->pics - s->damaged && ends_before_next(r, i, n);
        if (n->hole && !s->hole)
            better = 0;         /* pictures are missing in it */
        else if (more)
            better = 1;
        else if (s->hole && !n->hole && n->damaged <= s->damaged)
            better = 1;
        else if (n->damaged < s->damaged || (n->damaged == s->damaged && n->pics > s->pics && !n->hole))
            better = 1;
        else if (s->mute && !n->hole && n->damaged <= s->damaged)
            better = 1;         /* (it has sound) */
        if (better) {
            /* swap the contents, keep the place */
            if (!n->hole)
                r->st.lost_mended += s->lost;
            slot_t tmp = *s;
            double pos = s->pos;
            int retried = s->retried, was = s->mended, edge = s->edge, mapped = s->mapped;
            *s = *n;
            *n = tmp;
            s->pos = pos;
            s->retried = retried;
            s->mapped = mapped;
            s->edge = edge;
            s->mute = muted;
            s->mute_kept = n->mute_kept;    /* (n is the one it was) */
            s->mu_n = n->mu_n;
            s->mu_first = n->mu_first;
            s->mu_last = n->mu_last;
            s->mended = was == 2 ? 2 : 1;
            s->complete = 1;
            r->held_bytes = r->held_bytes - n->bytes + s->bytes;
            rt_slot_spool(r, s);
            if (before) rt_count_mended(r, s);
            r->st.frames_mended++;
        }
        return;
    }
    if (muted && !rt_audio_bad(s, 0) && !rt_audio_bad(s, 1))
        mute_grade(n);
    /* DV: block by block. (A slow read's late sound carries the error code here: it never wins.) */
    if (n->heard)
        s->heard = n->heard;
    for (size_t b = 0; b < n->u[0].len / DV_BLOCK_SIZE; b++) {
        int is_audio = b % DV_SEQ_BLOCKS >= 6 && (b % DV_SEQ_BLOCKS - 6) % 16 == 0;
        if (is_audio && n->late)
            continue;           /* the error code is ours */
        r->rd_blocks++;
        r->rd_bad += n->map && n->map[b] > DV_BLOCK_SUSPECT;
    }
    if (!n->map && n->grade > DV_BLOCK_SUSPECT)
        return;             /* (no memory for its map) */
    /* a slot without a map is all good: nothing to mend */
    if (!s->map)
        return;
    if (r->slow_asked && !n->late && n->snd_sure && !s->snd_sure && s->u[0].len == n->u[0].len) {
        s->snd = n->snd;
        s->snd_sure = 1;
    }
    int was_bad = rt_slot_bad(r, s);
    uint8_t *nd = n->u[0].data;     /* a re-read is always in RAM */
    if (s->u[0].len != n->u[0].len || !nd) {
        if (n->grade < s->grade && nd && s->u[0].len == n->u[0].len) {
            rt_unit_set(r, &s->u[0], nd);
            free(s->map);
            s->map = n->map;
            n->map = NULL;
            s->grade = n->grade;
            s->mended = s->mended ? s->mended : 1;
            rt_count_mended(r, s);
            r->st.frames_mended++;
        }
        return;
    }
    if (!n->map) {
        /* the re-read is clean everywhere: it replaces the frame */
        rt_unit_set(r, &s->u[0], nd);
        free(s->map);
        s->map = NULL;
        s->grade = DV_BLOCK_GOOD;
        s->late = s->mute = 0;
        s->silent_ms = n->silent_ms;
        s->sound_ms = n->sound_ms;
        if (!s->mended) s->mended = 1;
        r->st.frames_mended++;
        if (was_bad) rt_count_mended(r, s);
        return;
    }
    uint8_t *sd = rt_unit_get(r, &s->u[0], &r->mbuf, &r->mcap);
    if (!sd)
        return;
    size_t nb = s->u[0].len / 80;
    int changed = 0, worst = 0, aud = 1;
    if (r->cfg.audio_whole) {
        /* fewer bad audio blocks than the frame has: all of them from the re-read, else none */
        int as = 0, an = 0;
        for (size_t b = 0; b < nb; b++)
            if (b % 150 >= 6 && (b % 150 - 6) % 16 == 0) {
                as += s->map[b] > DV_BLOCK_SUSPECT;
                an += n->map[b] > DV_BLOCK_SUSPECT;
            }
        aud = an < as ? 2 : 0;
    }
    /* TODO: could be shared with copy_add() (dv_slow.c), see there: dv_error_merge() */
    for (size_t b = 0; b < nb; b++) {
        int is_audio = b % 150 >= 6 && (b % 150 - 6) % 16 == 0;
        if (is_audio && aud != 1 ? aud == 2 : n->map[b] < s->map[b]) {
            memcpy(sd + b * 80, nd + b * 80, 80);
            s->map[b] = n->map[b];
            changed = 1;
        }
        if (s->map[b] > worst) worst = s->map[b];
    }
    s->grade = worst;
    if (s->late && !rt_audio_bad(s, 0) && !rt_audio_bad(s, 1))
        s->late = 0;
    if (s->mute && !rt_audio_bad(s, 0) && !rt_audio_bad(s, 1)) {
        s->mute = 0;
        s->silent_ms = n->silent_ms;
        s->sound_ms = n->sound_ms;
    }
    if (changed)
        rt_unit_set(r, &s->u[0], sd);
    if (worst == DV_BLOCK_GOOD) {
        free(s->map);
        s->map = NULL;
    }
    if (changed) {
        if (!s->mended) s->mended = 1;
        r->st.frames_mended++;
        if (was_bad) rt_count_mended(r, s);
    }
}

void rt_merge_into(marvin_retry_t *r, int i, slot_t *n)
{
    slot_t *s = r->s[i];
    const int was_bad = rt_slot_bad(r, s) || !s->print.n;
    const marvin_print_t p = n->print;
    merge(r, i, n);
    if (!was_bad)
        return;
    /* the blocks that say nothing in one read may in the other */
    if (!r->hdv && p.n) {
        if (!s->print.n)
            s->print = p;
        for (int k = 0; k < p.n; k++)
            if (!s->print.h[k])
                s->print.h[k] = p.h[k];
    }
    rt_map_fix(r, s);
}

/* Clears the hole flag of slot i when its key follows the previous slot's without a gap. */
void rt_hole_check(marvin_retry_t *r, int i)
{
    if (i <= 0 || i >= r->n || !r->s[i]->hole)
        return;
    const slot_t *p = r->s[i - 1], *s = r->s[i];
    if (!p->key_valid || !s->key_valid)
        return;
    double d = rt_key_seconds(r, s->key, p->key);
    double step = p->dur > 0 ? p->dur : 1.0 / r->fps;
    if (d > 0 && d < step + 0.5 / r->fps + rt_key_skips(r, p->key, s->key) / 30.0) {
        r->s[i]->hole = 0;
        r->st.lost_mended += r->s[i]->lost;
        r->s[i]->lost = 0;
        if (!rt_slot_bad(r, r->s[i]))
            rt_count_mended(r, r->s[i]);
    }
}
