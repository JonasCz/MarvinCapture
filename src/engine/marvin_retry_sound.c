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

/* Retry of bad tape sections: the late sound of a slow re-read. */

#include "marvin_retry_priv.h"

/* ---- the late sound of a slow re-read (see the header) ------------------ */

/* Drops the k oldest frames of the slow read's sound. */
void rt_sound_forget(sound_t *q, int k)
{
    int gone = k < q->n ? q->f[k].at : q->used;
    for (int c = 0; c < 4; c++)
        if (q->pcm[c])
            memmove(q->pcm[c], q->pcm[c] + gone, (size_t)(q->used - gone) * sizeof(int16_t));
    q->used -= gone;
    memmove(q->f, q->f + k, (size_t)(q->n - k) * sizeof(q->f[0]));
    q->n -= k;
    q->base += (unsigned)k;
    for (int i = 0; i < q->n; i++) {
        q->f[i].at -= gone;
        memset(q->f[i].match, 0, sizeof(q->f[i].match));
    }
    if (q->n)
        q->f[0].follows = 0;
}

void marvin_retry_sound_break(marvin_retry_t *r, double now)
{
    if (!r)
        return;
    r->snd_from = now + SND_BREAK_S;
    if (r->snd && r->snd->n)
        r->snd->f[r->snd->n - 1].breaks = 1;
}

static heard_t *heard_of(const marvin_retry_t *r, const slot_t *s)
{
    sound_t *q = r->snd;
    if (!q || !s->heard || s->heard < q->base || s->heard - q->base >= (unsigned)q->n)
        return NULL;
    return &q->f[s->heard - q->base];
}

/* The samples around f that run on without a break and are all good, for a group. */
static void good_stretch(const sound_t *q, const heard_t *f, int group, int *lo, int *hi)
{
    int a = (int)(f - q->f), b = a;
    while (a > 0 && q->f[a].follows && q->f[a - 1].ok[group])
        a--;
    while (b + 1 < q->n && q->f[b + 1].follows && q->f[b + 1].ok[group])
        b++;
    *lo = q->f[a].at;
    *hi = q->f[b].at + q->f[b].n;
}

/* Where the sound of a frame can be in the slow read, from the start of its slow read: a little before
 * to 9000 samples at 48 kHz after (twice the longest delay seen). */
static int delay_min(const marvin_snd_layout_t *l) { return -l->rate / 50; }
static int delay_max(const marvin_snd_layout_t *l) { return l->rate * 3 / 16; }

/* The start of held slot i's sound in the slow read, for a channel; -1 not found. */
static int sound_find(marvin_retry_t *r, int i, int group, int ch)
{
    sound_t *q = r->snd;
    slot_t *s = r->s[i];
    heard_t *f = heard_of(r, s);
    if (!f || !f->ok[group] || rt_audio_bad(s, group) || !marvin_snd_same_kind(&f->snd, &s->snd))
        return -1;
    if (f->match[ch])
        return f->match[ch] - (f->match[ch] > 0);
    f->match[ch] = -1;
    if (q->held_of != s) {
        uint8_t *d = rt_unit_get(r, &s->u[0], &r->mbuf, &r->mcap);
        q->held_of = NULL;
        if (!d || dv_audio_extract(d, s->u[0].len, &q->held) != 0 || !q->held.valid)
            return -1;
        q->held_of = s;
    }
    int16_t ref[DV_AUDIO_MAX_PAIR_SAMPLES];
    const int16_t *p = ch >= 2 ? q->held.pair2 : q->held.pair1;
    for (int k = 0; k < s->snd.n; k++)
        ref[k] = p[2 * k + (ch & 1)];
    int lo, hi, at = 0;
    good_stretch(q, f, group, &lo, &hi);
    marvin_snd_match_t m = marvin_snd_match(ref, s->snd.n, q->pcm[ch], lo, hi, f->at + delay_min(&f->snd),
                                            f->at + delay_max(&f->snd), &at);
    if (m != MARVIN_SND_MATCH) {
        q->why = m == MARVIN_SND_AMBIGUOUS ? "silent or repeating sound" : "no match";
        return -1;
    }
    q->delay[ch] = at - f->at;
    q->delay_known[ch] = 1;
    f->match[ch] = at + 1;
    return at;
}

/* Slot i's sound runs on from the one before it, as far as is known. */
static int sound_runs_on(const marvin_retry_t *r, int i)
{
    const slot_t *p = r->s[i - 1], *s = r->s[i];
    if (s->hole)
        return 0;
    if (!p->key_valid || !s->key_valid)
        return 1;
    double d = rt_key_seconds(r, s->key, p->key);
    return d > 0 && d < 1.5 / r->fps + rt_key_skips(r, p->key, s->key) / 30.0;
}

typedef struct {
    int found;
    int at;             /* where in the slow read the damaged stretch begins, or what follows it */
    int lo, hi;         /* the samples around it that can be used */
} side_t;

/* Measures the delay on the undamaged frames before slot a (dir -1), or from slot a on (dir 1). */
static side_t sound_side(marvin_retry_t *r, int a, int dir, int group, int ch)
{
    side_t d = { 0, 0, 0, 0 };
    int sum = 0;
    for (int k = 0; k < SND_REFS; k++) {
        int i = dir < 0 ? a - 1 - k : a + k;
        if (i < r->sec_start || i < 0 || i >= r->n || (dir < 0 ? !sound_runs_on(r, i + 1) : i > 0 && !sound_runs_on(r, i)) ||
            !r->s[i]->snd_sure)
            break;
        if (dir < 0)
            sum += r->s[i]->snd.n;
        int at = sound_find(r, i, group, ch);
        if (at >= 0) {
            d.found = 1;
            d.at = at + dir * -sum;
            good_stretch(r->snd, heard_of(r, r->s[i]), group, &d.lo, &d.hi);
            return d;
        }
        if (dir > 0)
            sum += r->s[i]->snd.n;
    }
    return d;
}

/* The slow read has one value all over where this frame's sound can be: any delay gives the same. */
static int sound_flat(const marvin_retry_t *r, const slot_t *s, int group, int ch)
{
    const heard_t *f = heard_of(r, s);
    int lo, hi;
    if (!f || !f->ok[group])
        return 0;
    good_stretch(r->snd, f, group, &lo, &hi);
    int a = f->at + delay_min(&f->snd), b = f->at + f->n + delay_max(&f->snd);
    if (b > hi)
        return 0;
    const int16_t *p = r->snd->pcm[ch];
    for (int k = a > lo ? a : lo; k < b; k++)
        if (p[k] != p[f->at])
            return 0;
    return 1;
}

/* A group's sound of slot s is good now. */
static void sound_fixed(marvin_retry_t *r, slot_t *s, int group)
{
    int was_bad = rt_slot_bad(r, s), worst = 0;
    size_t nb = s->u[0].len / DV_BLOCK_SIZE;
    int half = (int)(nb / DV_SEQ_BLOCKS) / 2;
    for (int i = group * half; i < (group + 1) * half; i++)
        for (int j = 0; j < 9; j++)
            s->map[i * DV_SEQ_BLOCKS + 6 + j * 16] = DV_BLOCK_GOOD;
    for (size_t b = 0; b < nb; b++)
        if (s->map[b] > worst) worst = s->map[b];
    s->grade = worst;
    if (!rt_audio_bad(s, 0) && !rt_audio_bad(s, 1))
        s->late = 0;
    if (worst == DV_BLOCK_GOOD) {
        free(s->map);
        s->map = NULL;
    }
    if (!s->mended) s->mended = 1;
    if (s->mend_read != r->read + 1)
        r->st.frames_mended++;
    if (was_bad) rt_count_mended(r, s);
    r->snd->fixed++;
}

/* Mends a group's sound in slots a .. b, all of them damaged in it. open: what follows b is not known. */
static void sound_stretch(marvin_retry_t *r, int group, int a, int b, int open)
{
    sound_t *q = r->snd;
    side_t before[2], after[2];
    int ch[2], unsure = 0, total = 0, agreed = 0, delta = 0;
    const marvin_snd_layout_t *l = NULL;
    const char *why = NULL;
    for (int i = a; i <= b; i++) {
        slot_t *s = r->s[i];
        const heard_t *f = heard_of(r, s);
        if (!s->snd_sure) {
            if (!f || !f->n) {
                why = "a frame not read";
                break;
            }
            s->snd = f->snd;
            unsure++;
        }
        if (i > a && !sound_runs_on(r, i)) {
            why = "frames missing";
            break;
        }
        if (l && !marvin_snd_same_kind(l, &s->snd)) {
            why = "another kind of sound";
            break;
        }
        l = &s->snd;
        total += s->snd.n;
    }
    if (why) {
        q->why = why;
        q->kept += (unsigned)(b - a + 1);
        return;
    }
    int nch = marvin_snd_group_channels(l, group, ch);
    for (int c = 0; c < nch; c++) {
        before[c] = sound_side(r, a, -1, group, ch[c]);
        after[c] = open ? (side_t){ 0, 0, 0, 0 } : sound_side(r, b + 1, 1, group, ch[c]);
        if (before[c].found && after[c].found && before[c].lo == after[c].lo) {
            int d = after[c].at - (before[c].at + total);
            if (agreed && d != delta)
                why = "the channels do not agree";
            agreed = 1;
            delta = d;
        }
    }
    /* both sides measured: the frames between them have to fill the time exactly. Those whose sample count is not
     * known take up a difference (the slow read has another count than the tape). */
    if (!why && delta) {
        for (int i = a; i <= b && delta && unsure; i++) {
            slot_t *s = r->s[i];
            int lo, hi;
            if (s->snd_sure || dv_audio_sample_range(s->u[0].len == (size_t)DV_SEQ_COUNT_PAL * DV_SEQ_SIZE, s->snd.rate,
                                                     s->snd.bits, &lo, &hi) != 0)
                continue;
            int n = s->snd.n + delta;
            n = n < lo ? lo : n > hi ? hi : n;
            delta -= n - s->snd.n;
            total += n - s->snd.n;
            s->snd.n = n;
        }
        if (delta)
            why = "the delay before and after the damage differs";
    } else if (!why && nch && unsure && !agreed && !open) {
        why = "the delay is not known on both sides";
    }
    int sum = 0;
    for (int i = a; i <= b; i++) {
        slot_t *s = r->s[i];
        const heard_t *f = heard_of(r, s);
        const int n = s->snd.n;
        const int16_t *src[2] = { NULL, NULL };
        int ok = !why, matched = !why;
        for (int c = 0; c < nch && ok; c++) {
            int p = before[c].at + sum, e = after[c].at - total + sum;
            if (before[c].found && p >= before[c].lo && p + n <= before[c].hi) {
                src[c] = q->pcm[ch[c]] + p;
            } else if (after[c].found && e >= after[c].lo && e + n <= after[c].hi) {
                src[c] = q->pcm[ch[c]] + e;
            } else if (sound_flat(r, s, group, ch[c])) {
                src[c] = q->pcm[ch[c]] + f->at;
            } else {
                ok = 0;
                matched = before[c].found || after[c].found;
            }
        }
        sum += n;
        uint8_t *d = ok ? rt_unit_get(r, &s->u[0], &r->mbuf, &r->mcap) : NULL;
        if (d && marvin_snd_put(d, s->u[0].len, group, f ? (const uint8_t (*)[8])f->hdr : NULL, src[0], src[1], n) == 0) {
            rt_unit_set(r, &s->u[0], d);
            q->held_of = NULL;
            s->snd_sure = 1;
            s->no_match = 0;
            sound_fixed(r, s, group);
        } else {
            q->kept++;
            s->no_match = !matched;
            if (why)
                q->why = why;
            else if (matched)
                q->why = "the slow read is damaged there too";
        }
    }
}

/* Mends the held sound with what was heard so far; last: the attempt is over, else the newest frames
 * wait for the next time. */
static void sound_mend(marvin_retry_t *r, int last)
{
    sound_t *q = r->snd;
    q->held_of = NULL;
    int first = -1, end = -1;
    for (int i = r->sec_start; i < r->n; i++)
        if (heard_of(r, r->s[i])) {
            if (first < 0) first = i;
            end = i;
        }
    if (first < 0)
        return;
    if (!last)
        end -= SND_KEEP / 2;
    for (int g = 0; g < 2; g++)
        for (int i = first; i <= end; i++) {
            if (!rt_audio_bad(r->s[i], g))
                continue;
            int b = i;
            while (b < end && rt_audio_bad(r->s[b + 1], g))
                b++;
            sound_stretch(r, g, i, b, b + 1 >= r->n || rt_audio_bad(r->s[b + 1], g));
            i = b;
        }
}

/* A frame of the slow re-read with late sound, before the error code goes in its place: r->heard is its number. */
void rt_sound_keep(marvin_retry_t *r, const marvin_retry_unit_t *u, double now)
{
    if (!r->snd) {
        r->snd = calloc(1, sizeof(*r->snd));
        if (!r->snd)
            return;
        r->snd->base = 1;
    }
    sound_t *q = r->snd;
    if (q->n >= SND_FRAMES) {
        sound_mend(r, 0);
        rt_sound_forget(q, q->n - SND_KEEP);
    } else if (!r->matched && q->n >= SND_KEEP) {
        rt_sound_forget(q, q->n - SND_RUN_ON);     /* still before the section */
    }
    heard_t *f = &q->f[q->n];
    const heard_t *p = q->n ? f - 1 : NULL;
    memset(f, 0, sizeof(*f));
    f->at = q->used;
    f->key_valid = u->key_valid;
    f->key = u->key;
    f->breaks = 1;
    uint8_t map[DV_SEQ_COUNT_PAL * DV_SEQ_BLOCKS];
    if (u->sound == MARVIN_RETRY_SOUND_LATE && now >= r->snd_from && marvin_snd_layout(u->data, u->len, &f->snd) &&
        dv_error_block_map(u->data, u->len, NULL, 0, map) >= 0 &&
        dv_audio_extract(u->data, u->len, &q->held) == 0 && q->held.valid) {
        int nseq = (int)(u->len / DV_SEQ_SIZE), good = 0;
        q->held_of = NULL;
        f->ok[0] = f->ok[1] = 1;
        for (int i = 0; i < nseq; i++)
            for (int j = 0; j < 9; j++) {
                int bad = map[i * DV_SEQ_BLOCKS + 6 + j * 16] > DV_BLOCK_SUSPECT;
                f->ok[i / (nseq / 2)] &= !bad;
                good += !bad;
            }
        int need = q->used + f->snd.n;
        if (need > q->cap) {
            int cap = need + need / 2 + 64 * DV_AUDIO_MAX_PAIR_SAMPLES;
            for (int c = 0; c < 4; c++) {
                int16_t *b = realloc(q->pcm[c], (size_t)cap * sizeof(int16_t));
                if (!b)
                    return;
                q->pcm[c] = b;
            }
            q->cap = cap;
        }
        for (int k = 0; k < f->snd.n; k++) {
            q->pcm[0][q->used + k] = q->held.pair1[2 * k];
            q->pcm[1][q->used + k] = q->held.pair1[2 * k + 1];
            q->pcm[2][q->used + k] = q->held.pair2[2 * k];
            q->pcm[3][q->used + k] = q->held.pair2[2 * k + 1];
        }
        f->n = f->snd.n;
        q->used += f->n;
        marvin_snd_headers(u->data, u->len, f->hdr);
        f->breaks = !good;      /* dv_slow.h lost a copy: the samples do not run on after it */
        double d = p && p->key_valid && f->key_valid ? rt_key_seconds(r, f->key, p->key) : 0;
        f->follows = p && !p->breaks && good && !u->lost_before && marvin_snd_same_kind(&p->snd, &f->snd) &&
                     d > 0 && d < 1.5 / r->fps + rt_key_skips(r, p->key, f->key) / 30.0;
    }
    r->heard = q->base + (unsigned)q->n;
    q->n++;
}

/* The re-read is at the section's end, but the sound of its last damaged frames is still to come. */
int rt_sound_wants_more(const marvin_retry_t *r)
{
    if (!r->heard || r->run_on >= SND_RUN_ON || !marvin_retry_plays_slow(r))
        return 0;
    for (int i = r->sec_end; i >= r->sec_start && i > r->sec_end - SND_RUN_ON; i--)
        if (rt_audio_bad(r->s[i], 0) || rt_audio_bad(r->s[i], 1))
            return 1;
    return 0;
}

/* All that is still bad in the section is sound for which no delay could be measured: the first read's sound
 * decides that, so another slow read would not either. */
int rt_only_unmatched_sound(const marvin_retry_t *r)
{
    for (int i = r->sec_start; i <= r->sec_end && i < r->n; i++) {
        const slot_t *s = r->s[i];
        if (rt_slot_bad(r, s) && !rt_tail_bad(r, s) && (s->hole || rt_video_bad(s) || !s->no_match))
            return 0;
    }
    return 1;
}

/* Mends the sound with what the re-read brought, and drops that. */
void rt_sound_finish(marvin_retry_t *r)
{
    if (!r->snd || !r->snd->n)
        return;
    sound_mend(r, 1);
    rt_sound_log(r);
    rt_sound_forget(r->snd, r->snd->n);
}
