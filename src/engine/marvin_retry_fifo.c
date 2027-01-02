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

/* Retry of bad tape sections: the held frames, the temporary file they go to, their release; keys. */

#include "marvin_retry_priv.h"

/* a - b in key units, for DTS modulo 2^33 */
int64_t rt_key_diff(const marvin_retry_t *r, int64_t a, int64_t b)
{
    int64_t d = a - b;
    if (r->hdv) {
        d %= DTS_WRAP;
        if (d < 0) d += DTS_WRAP;
        if (d >= DTS_WRAP / 2) d -= DTS_WRAP;
    }
    return d;
}

/* key units per second */
double rt_key_rate(const marvin_retry_t *r)
{
    if (r->hdv)
        return 90000.0;
    return r->fps > 27 ? 30.0 : 25.0;
}

/* TIME CODE frames per second (marvin_retry_tc_frames()'s nominal rate) */
double rt_key_rate_tc(const marvin_retry_t *r)
{
    return r->fps > 27 ? 30.0 : 25.0;
}

double rt_key_seconds(const marvin_retry_t *r, int64_t a, int64_t b)
{
    return (double)rt_key_diff(r, a, b) / rt_key_rate(r);
}

/* DV: timecode b is the one after a, allowing for drop-frame timecode. */
int rt_key_next(const marvin_retry_t *r, int64_t a, int64_t b)
{
    return b == a + 1 || (b == a + 3 && rt_key_skips(r, a, b) == 2);
}

/* DV: how many numbers drop-frame timecode leaves out between a and b: two at each full minute but every tenth. (That a tape has
 * non-drop timecode is not known: two frames lost just there are taken for this.) */
int rt_key_skips(const marvin_retry_t *r, int64_t a, int64_t b)
{
    int n = 0;
    if (r->hdv || r->fps <= 27 || a < 0 || b <= a)
        return 0;
    for (int64_t m = a / 1800 + 1; m * 1800 + 2 <= b; m++)
        n += m % 10 ? 2 : 0;
    return n;
}

int rt_key_near(const marvin_retry_t *r, int64_t a, int64_t b)
{
    double d = rt_key_seconds(r, a, b);
    return d > -NEAR_S && d < NEAR_S;
}

/* HDV: picture b decodes right after picture a (one picture's DTS step, 90 kHz), but for `between` pictures whose DTS is not known. */
int rt_dts_follows(const marvin_retry_t *r, int64_t a, int64_t b, int between)
{
    int64_t d = b - a;
    d %= DTS_WRAP;
    if (d < 0) d += DTS_WRAP;
    double step = 90000.0 / (r->fps > 1 ? r->fps : 25.0);
    return d > 0 && d <= (between + 1.6) * step;
}

/* ---- the temporary file ----------------------------------------------- */

/* Kept in memory of what is in the file: the slots about to be let go and those around the re-read. */
#define SPOOL_KEEP ((size_t)64 << 20)
/* So much waiting in memory for the drive (70 s of DV): it is too slow for this */
#define SPOOL_WAITING_MAX ((size_t)256 << 20)
/* Down to this it has caught up: the file is used again */
#define SPOOL_WAITING_OK ((size_t)32 << 20)
#define READ_AHEAD ((size_t)16 << 20)

/* The file itself is made on the spool's own thread: a folder that cannot be written shows later (rt_spool_check()). */
int rt_spool_open(marvin_retry_t *r)
{
    if (r->sp)
        return 0;
    if (r->spool_failed)
        return -1;
    r->sp = marvin_spool_open(r->cfg.spool_dir, SPOOL_KEEP);
    if (!r->sp) {
        r->spool_failed = 1;
        return -1;
    }
    return 0;
}

/* The drive is full or failing: RAM from here on. Too slow: RAM until it has caught up. Either way no more holding the whole tape. */
void rt_spool_check(marvin_retry_t *r)
{
    if (!r->sp || r->spool_failed)
        return;
    const int failed = marvin_spool_failed(r->sp);
    const size_t waiting = marvin_spool_waiting(r->sp);
    if (!failed && r->spool_behind) {
        if (waiting <= SPOOL_WAITING_OK) {
            r->spool_behind = 0;
            rt_rlog(r, "retry: the temporary file has caught up: used again\n");
        }
        return;
    }
    if (!failed && waiting <= SPOOL_WAITING_MAX)
        return;
    r->spool_failed = failed;
    r->spool_behind = !failed;
    r->whole = 0;
    rt_rlog(r, "retry: the temporary file %s (%.0f MB wait): held tape stays in memory %s\n",
            failed ? "cannot be written" : "is written too slowly", (double)waiting / 1e6, failed ? "from here on" : "until it has caught up");
}

static void slot_want(marvin_retry_t *r, const slot_t *s)
{
    for (int j = 0; j < s->n; j++)
        if (s->u[j].blk)
            marvin_spool_want(r->sp, s->u[j].blk);
}

static void slots_want(marvin_retry_t *r, int from, int to)
{
    for (int i = from < 0 ? 0 : from; i < to && i < r->n; i++)
        slot_want(r, r->s[i]);
}

/* DV: what a re-read is merged into, and the sound around it, back in memory before the deck gets there. (A GOP is
 * replaced as a whole.) */
void rt_spool_ahead(marvin_retry_t *r)
{
    if (!r->sp || r->hdv || r->phase == MARVIN_RETRY_IDLE || r->phase == MARVIN_RETRY_HOLDING ||
        (r->ahead_need == r->need && r->ahead_cursor == r->cursor))
        return;
    r->ahead_need = r->need;
    r->ahead_cursor = r->cursor;
    slots_want(r, r->need - 60, r->need + 60);
    if (r->cursor >= 0)
        slots_want(r, r->cursor - 75, r->cursor + 50);
}

/* How many of the first `limit` slots can go without waiting for the drive; the ones after them are asked for. */
int rt_front_ready(marvin_retry_t *r, int limit)
{
    if (!r->sp || r->cfg.spool_waits)
        return limit;
    int ready = -1;
    size_t ahead = 0;
    for (int i = 0; i < limit && ahead < READ_AHEAD; i++) {
        const slot_t *s = r->s[i];
        slot_want(r, s);
        ahead += s->bytes;
        for (int j = 0; j < s->n && ready < 0; j++)
            if (s->u[j].blk && !marvin_spool_ready(r->sp, s->u[j].blk))
                ready = i;
        if (i == limit - 1 && ready < 0)
            ready = limit;
        else if (ahead >= READ_AHEAD && ready < 0)
            ready = i + 1;
    }
    return ready < 0 ? 0 : ready;
}

int rt_spool_wanted(const marvin_retry_t *r)
{
    if (r->spool_failed || r->spool_behind)
        return 0;
    if (r->cfg.storage == MARVIN_RETRY_STORE_FILE || r->whole)
        return 1;
    /* AUTO: RAM for a short hold, the file once a long one builds up */
    return r->cfg.storage == MARVIN_RETRY_STORE_AUTO && r->n &&
           r->pos - r->s[0]->pos > MARVIN_RETRY_RAM_HOLD_S;
}

/* Stores len bytes for a unit: in the file when it is wanted and works, else in RAM. */
static int unit_put(marvin_retry_t *r, unit_t *d, const uint8_t *src, size_t len, int disk)
{
    d->blk = NULL;
    d->len = len;
    d->data = malloc(len ? len : 1);
    if (!d->data)
        return -1;
    memcpy(d->data, src, len);
    if (disk && rt_spool_open(r) == 0 && (d->blk = marvin_spool_put(r->sp, d->data, len)) != NULL)
        d->data = NULL;
    return 0;
}

/* The unit's bytes: its RAM copy, or copied into buf (grown as needed); waits for the drive when they are not back in
 * memory yet (rt_front_ready(), rt_spool_ahead()). NULL on a read error. */
uint8_t *rt_unit_get(marvin_retry_t *r, const unit_t *d, uint8_t **buf, size_t *cap)
{
    if (d->data)
        return d->data;
    if (!d->blk)
        return NULL;
    if (*cap < d->len) {
        uint8_t *b = realloc(*buf, d->len);
        if (!b) return NULL;
        *buf = b;
        *cap = d->len;
    }
    return marvin_spool_get(r->sp, d->blk, *buf) == 0 ? *buf : NULL;
}

/* Writes a mended unit back where it is kept. */
void rt_unit_set(marvin_retry_t *r, unit_t *d, const uint8_t *src)
{
    if (d->data) {
        if (d->data != src)
            memcpy(d->data, src, d->len);
    } else if (d->blk) {
        marvin_spool_set(r->sp, d->blk, src);
    }
}

/* ---- slots ------------------------------------------------------------ */

slot_t *rt_slot_new(void)
{
    return calloc(1, sizeof(slot_t));
}

void rt_slot_free(slot_t *s)
{
    if (!s) return;
    for (int i = 0; i < s->n; i++) {
        free(s->u[i].data);
        marvin_spool_free(s->u[i].blk);
        free(s->u[i].meta);
    }
    free(s->u);
    free(s->map);
    free(s);
}

int rt_slot_add(marvin_retry_t *r, slot_t *s, const marvin_retry_unit_t *u, int disk)
{
    if (s->n == s->cap) {
        int nc = s->cap ? s->cap * 2 : 4;
        unit_t *nu = realloc(s->u, (size_t)nc * sizeof(unit_t));
        if (!nu) return -1;
        s->u = nu;
        s->cap = nc;
    }
    unit_t *d = &s->u[s->n];
    d->mu = u->mu;
    d->meta = u->meta_len ? malloc(u->meta_len) : NULL;
    if ((u->meta_len && !d->meta) || unit_put(r, d, u->data, u->len, disk) != 0) {
        free(d->meta);
        return -1;
    }
    if (u->meta_len) memcpy(d->meta, u->meta, u->meta_len);
    s->n++;
    s->bytes += u->len;
    {
        const int q = marvin_mute_silent_ms(&u->mu);
        s->silent_ms += q;
        s->sound_ms += u->mu.n - q;
    }
    return 0;
}

/* The slot asks for a re-read. */
int rt_slot_bad(const marvin_retry_t *r, const slot_t *s)
{
    if (s->extra) return 0;     /* it goes once the frames around it are there (rt_extras_drop()) */
    if (s->late) return 1;      /* no usable sound yet: near an edge too, it is not the tape's damage */
    if (s->edge) return 0;      /* the start / end of a recording, a scene change: ignored */
    if (s->hole) return 1;
    if (r->hdv) return s->damaged > 0 || s->mute;
    if (r->cfg.trigger == MARVIN_RETRY_TRIGGER_UNCORRECTED)
        return s->grade >= DV_BLOCK_ERROR;
    return s->grade >= DV_BLOCK_CONCEALED;
}

/* For HDV only complete GOPs are judged (the open one is still growing). */
int rt_slot_judged(const marvin_retry_t *r, const slot_t *s)
{
    return !r->hdv || s->complete;
}

/* Moves a slot's RAM units into the temporary file, when units are kept there. */
void rt_slot_spool(marvin_retry_t *r, slot_t *s)
{
    if (!rt_spool_wanted(r))
        return;
    for (int i = 0; i < s->n; i++) {
        unit_t *d = &s->u[i];
        if (!d->data)
            continue;
        if (rt_spool_open(r) == 0 && (d->blk = marvin_spool_put(r->sp, d->data, d->len)) != NULL)
            d->data = NULL;
    }
}

int rt_fifo_insert(marvin_retry_t *r, int at, slot_t *s)
{
    if (r->n == r->cap) {
        int nc = r->cap ? r->cap * 2 : 256;
        slot_t **ns = realloc(r->s, (size_t)nc * sizeof(slot_t *));
        if (!ns) return -1;
        r->s = ns;
        r->cap = nc;
    }
    memmove(r->s + at + 1, r->s + at, (size_t)(r->n - at) * sizeof(slot_t *));
    r->s[at] = s;
    r->n++;
    r->held_bytes += s->bytes;
    return 0;
}

/* Lets the k oldest slots go. */
/* A slot about to go to the file. Where two reads meet (or frames were lost in transit), its key shows whether anything of the tape is
 * between it and what went before: that is missing for good now. */
static void count_missing(marvin_retry_t *r, const slot_t *s)
{
    if (!s->key_valid) {
        r->out_dur += s->dur;       /* (a frame without a timecode is there all the same) */
        return;
    }
    const int waited = r->waited > 0 && s->pos >= r->waited_pos - 1e-6;
    if (r->out_valid && (s->read != r->out_read || s->hole || waited)) {
        const double d = rt_key_seconds(r, s->key, r->out_key);
        const double frames = d < NEAR_S ? floor((d - r->out_dur) * r->fps + 0.5) - rt_key_skips(r, r->out_key, s->key) : 0;
        if (waited && d > 0 && d < NEAR_S && frames >= 0)
            r->st.missing -= r->waited < r->st.missing ? r->waited : r->st.missing;     /* this is exact */
        if (d >= NEAR_S && waited)
            rt_rlog(r, "retry: the timecode jumps %.0f s ahead where the deck was not brought back: new tape, or so much is missing\n", d);
        if (frames >= 1) {
            /* HDV: a camera sends nothing in a dropout, until a GOP begins that it can read */
            const int left = r->left && s->pos >= r->left_pos - 1e-6;
            const int dropout = r->hdv && !waited && !left && (s->hole || s->damaged || r->out_bad);
            *(dropout ? &r->st.unread : &r->st.missing) += (uint64_t)frames;
            char t[32];
            rt_rlog(r, "retry: %.0f frame(s) %s before %s\n", frames, dropout ? "not read in the dropout" : "missing",
                    rt_place_text(r, s, t, sizeof(t)));
        }
    }
    if (waited)
        r->waited = 0;
    if (r->left && s->pos >= r->left_pos - 1e-6)
        r->left = 0;
    r->out_bad = s->hole || s->damaged;
    r->out_valid = 1;
    r->out_key = s->key;
    r->out_dur = s->dur;
    r->out_read = s->read;
}

void rt_release_front(marvin_retry_t *r, int k)
{
    for (int i = 0; i < k; i++) {
        slot_t *s = r->s[i];
        count_missing(r, s);
        for (int j = 0; j < s->n; j++) {
            uint8_t *data = rt_unit_get(r, &s->u[j], &r->iobuf, &r->iocap);
            if (data)
                r->release(r->user, data, s->u[j].len, s->u[j].meta, s->seam > 0 && j >= s->seam - 1 ? s->read ^ 0x80000000u : s->read, s->mended);
            else
                r->st.missing++;    /* (the temporary file could not be read) */
        }
        r->held_bytes -= s->bytes;
        rt_slot_free(s);
    }
    if (r->n > k)
        memmove(r->s, r->s + k, (size_t)(r->n - k) * sizeof(slot_t *));
    r->n -= k;
    r->sec_start -= k; r->first_bad -= k; r->last_bad -= k; r->sec_end -= k;
    if (r->cursor >= 0) r->cursor -= k;
    r->need = r->need > k ? r->need - k : 0;
    r->passed -= k;
    if (r->sec_start < 0) r->sec_start = 0;
}

/* How many of the oldest slots may go now: everything older than the anchor margin, but not an
 * open section, not an HDV GOP that is still growing, and within the release budget. */
void rt_release_ready(marvin_retry_t *r)
{
    if (!r->n)
        return;
    int limit = r->n;
    if (r->phase != MARVIN_RETRY_IDLE)
        limit = r->sec_start;
    double newest = r->pos;
    /* a silence that may be a mute yet (marvin_mute.h): it stays, with the tape before it that a re-read needs */
    const double quiet = r->phase == MARVIN_RETRY_IDLE ? rt_mute_from(r) : -1;
    limit = rt_front_ready(r, limit);
    size_t spent = 0;
    int k = 0;
    while (k < limit) {
        slot_t *s = r->s[k];
        if (!rt_slot_judged(r, s) && k == r->n - 1)     /* (one with others after it does not grow any more) */
            break;
        if (r->phase == MARVIN_RETRY_IDLE && s->pos + s->dur > newest - ANCHOR_S)
            break;
        if (quiet >= 0 && s->pos + s->dur > quiet - ANCHOR_S)
            break;
        if (r->jump_left > 0 && s->pos >= r->jump_pos - 1e-6 && r->pos - r->jump_pos < 4.0)
            break;          /* perhaps read before (rt_replays()) */
        if (r->budget != SIZE_MAX && spent + s->bytes > r->budget && k > 0)
            break;
        if (r->budget != SIZE_MAX && s->bytes > r->budget)
            break;
        spent += s->bytes;
        k++;
    }
    if (k) {
        if (r->budget != SIZE_MAX)
            r->budget -= spent < r->budget ? spent : r->budget;
        rt_release_front(r, k);
    }
}
