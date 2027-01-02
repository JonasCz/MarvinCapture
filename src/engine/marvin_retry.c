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

/* Retry of bad tape sections: see marvin_retry.h for the method. */

#include "marvin_retry_priv.h"

void marvin_retry_set_audio_whole(marvin_retry_t *r, int on)
{
    r->cfg.audio_whole = on;
}

void marvin_retry_set_log(marvin_retry_t *r, marvin_retry_log_fn fn, void *user)
{
    if (!r) return;
    r->log = fn;
    r->log_user = user;
}

/* ---- small helpers ---------------------------------------------------- */

void marvin_retry_cfg_defaults(marvin_retry_cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    c->attempts = MARVIN_RETRY_ATTEMPTS_DEFAULT;
    c->window_s = MARVIN_RETRY_WINDOW_DEFAULT;
    c->trigger = MARVIN_RETRY_TRIGGER_ANY;
    c->preroll_s = MARVIN_RETRY_PREROLL_DEFAULT;
    c->join_s = 0;
    c->mode = MARVIN_RETRY_MODE_AUTO;
    c->storage = MARVIN_RETRY_STORE_AUTO;
}

void marvin_retry_cfg_clamp(marvin_retry_cfg_t *c)
{
    if (c->attempts < 1 || c->attempts > MARVIN_RETRY_ATTEMPTS_MAX)
        c->attempts = c->attempts > MARVIN_RETRY_ATTEMPTS_MAX ? MARVIN_RETRY_ATTEMPTS_MAX
                                                          : MARVIN_RETRY_ATTEMPTS_DEFAULT;
    if (!(c->window_s > 0))
        c->window_s = 0;    /* automatic */
    else if (c->window_s < MARVIN_RETRY_WINDOW_MIN)
        c->window_s = MARVIN_RETRY_WINDOW_MIN;
    if (c->storage != MARVIN_RETRY_STORE_FILE && c->storage != MARVIN_RETRY_STORE_RAM)
        c->storage = MARVIN_RETRY_STORE_AUTO;
    if (c->mode != MARVIN_RETRY_MODE_SECTIONS && c->mode != MARVIN_RETRY_MODE_WHOLE)
        c->mode = MARVIN_RETRY_MODE_AUTO;
    if (c->wind != MARVIN_RETRY_WIND_REW && c->wind != MARVIN_RETRY_WIND_SEARCH)
        c->wind = MARVIN_RETRY_WIND_AUTO;
    double wmax = c->storage == MARVIN_RETRY_STORE_RAM ? MARVIN_RETRY_WINDOW_MAX_RAM : MARVIN_RETRY_WINDOW_MAX;
    if (c->window_s > wmax) c->window_s = wmax;
    c->spool_dir[sizeof(c->spool_dir) - 1] = 0;
    if (c->trigger != MARVIN_RETRY_TRIGGER_UNCORRECTED)
        c->trigger = MARVIN_RETRY_TRIGGER_ANY;
    if (!(c->preroll_s >= 0)) c->preroll_s = 0;
    if (c->preroll_s > MARVIN_RETRY_PREROLL_MAX) c->preroll_s = MARVIN_RETRY_PREROLL_MAX;
    if (!(c->ignore_s >= 0)) c->ignore_s = 0;
    if (c->ignore_s > MARVIN_RETRY_IGNORE_MAX) c->ignore_s = MARVIN_RETRY_IGNORE_MAX;
    if (!(c->join_s >= 0)) c->join_s = 0;
    double jmax = c->window_s > 0 && c->window_s / 2 < JOIN_MAX_S ? c->window_s / 2 : JOIN_MAX_S;
    if (c->join_s > jmax) c->join_s = jmax;
}

int64_t marvin_retry_tc_frames(int hour, int minute, int second, int frame, double fps)
{
    int nominal = fps > 27 ? 30 : 25;
    if (fps > 45) nominal = fps > 55 ? 60 : 50;
    return (((int64_t)hour * 60 + minute) * 60 + second) * nominal + frame;
}

int64_t marvin_retry_clock_s(int year, int month, int day, int hour, int minute, int second)
{
    /* days from civil (H. Hinnant) */
    int64_t y = year - (month <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468;
    return ((days * 24 + hour) * 60 + minute) * 60 + second;
}

/* ---- life cycle ------------------------------------------------------- */

marvin_retry_t *marvin_retry_new(const marvin_retry_cfg_t *cfg, marvin_retry_release_fn release, void *user)
{
    marvin_retry_t *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    if (cfg) r->cfg = *cfg; else marvin_retry_cfg_defaults(&r->cfg);
    marvin_retry_cfg_clamp(&r->cfg);
    r->slow_asked = r->cfg.slow;
    r->release = release;
    r->user = user;
    r->budget = SIZE_MAX;
    r->disk_free = UINT64_MAX;
    marvin_dm_init(&r->dm);
    if (r->cfg.at_tape_start)
        marvin_dm_tape_end(&r->dm, 0, 0);
    r->fr = marvin_flightrec_new();
    r->fps = 25;
    r->st.attempts = r->cfg.attempts;
    r->cursor = r->nw_cut = -1;
    r->join = JOIN_MIN_S;
    r->edge_until = r->cfg.ignore_s;    /* the capture's start */
    r->slow_found = r->mode = r->mode_best = r->mode_take = r->fr_found = -1;
    r->fr_slow = -1;
    r->reenc = -1;
    if (r->cfg.mode == MARVIN_RETRY_MODE_WHOLE && rt_spool_open(r) == 0)
        r->whole = 1;
    return r;
}

void marvin_retry_free(marvin_retry_t *r)
{
    if (!r) return;
    rt_aside_drop(r);       /* (first: it looks at the last slot) */
    for (int i = 0; i < r->n; i++)
        rt_slot_free(r->s[i]);
    free(r->s);
    rt_slot_free(r->pend);
    rt_slot_free(r->before);
    free(r->as);
    rt_nw_free(r);
    free(r->nw);
    marvin_tapemap_free(r->map);
    marvin_flightrec_free(r->fr);
    free(r->prev);
    free(r->mapbuf);
    free(r->iobuf);
    free(r->mbuf);
    if (r->snd)
        for (int c = 0; c < 4; c++)
            free(r->snd->pcm[c]);
    free(r->snd);
    free(r->mutebuf);
    marvin_spool_close(r->sp);
    free(r);
}

/* The learned model, and what of it the session's log shows. */
void marvin_retry_get_learned(const marvin_retry_t *r, marvin_retry_learned_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!r)
        return;
    const marvin_dm_learned_t *l = &r->dm.l;
    const marvin_dm_way_t *w = &l->way[MARVIN_DM_REW];
    out->deck = *l;
    out->unproven = r->dm.unproven;
    out->deck.other.stop_first = r->stop_first;
    out->rew_rate = w->v.n || w->pairs ? marvin_dm_speed(&r->dm, MARVIN_DM_REW, NULL) : 0;
    out->rew_spread_s = w->miss.spread;
    out->rew_coast_s = w->run_on.mean;
    for (int i = 0; i < MARVIN_RETRY_SEARCH_OPS; i++) {
        w = &l->way[MARVIN_DM_BACK + i];
        out->search_ok[i] = (signed char)w->ok;
        out->search_rate[i] = w->v.n || w->pairs ? marvin_dm_speed(&r->dm, MARVIN_DM_BACK + i, NULL) : 0;
        out->search_spread_s[i] = w->miss.spread;
        out->search_coast_s[i] = w->run_on.mean;
    }
    out->slow_move_s = l->slow_move.mean;
    out->back_move_s = l->back_move.mean;
}

void marvin_retry_put_learned(marvin_retry_t *r, const marvin_retry_learned_t *in)
{
    if (!r || !in)
        return;
    r->dm.l = in->deck;
    r->dm.unproven = in->unproven;
    r->stop_first = in->deck.other.stop_first;
    marvin_dm_carry_over(&r->dm.l);
}

void marvin_retry_set_disk_free(marvin_retry_t *r, uint64_t bytes)
{
    if (r)
        r->disk_free = bytes;
}

unsigned marvin_retry_search_operand(const marvin_retry_t *r)
{
    return r ? r->sent_op : 0;
}

void marvin_retry_set_release_budget(marvin_retry_t *r, size_t bytes)
{
    r->budget = bytes;
}

size_t marvin_retry_front_bytes(const marvin_retry_t *r)
{
    return r->n ? r->s[0]->bytes : 0;
}

int marvin_retry_busy(const marvin_retry_t *r)
{
    return r && !r->join_wait && (r->phase == MARVIN_RETRY_REWINDING || r->phase == MARVIN_RETRY_SEEKING ||
                 r->phase == MARVIN_RETRY_REREADING);
}

void marvin_retry_lost(marvin_retry_t *r, unsigned long frames)
{
    if (!r || !frames)
        return;
    rt_record_add(r, MARVIN_FR_LOST, (int)(frames > 100000 ? 100000 : frames), 0, 0);
    /* also while what comes is kept aside: it may turn out to be the tape (aside_add() hands it to the next unit) */
    if (!marvin_retry_busy(r) || ((r->phase == MARVIN_RETRY_REWINDING || (r->phase == MARVIN_RETRY_SEEKING && !r->matched)) &&
                                  r->dm.winding && !marvin_dm_moving(&r->dm)))
        r->lost_pending += frames;
}

/* A deck with nothing to read can go on sending the last picture with its timecode (Sony DSR deck, 2026-12-29: as long as it is stopped, and for
 * seconds in tape it cannot read, saying that it plays; others may on blank tape). While the engine looks for a place or re-reads, that is no picture. (In normal play the session sees it,
 * marvin_playdir.h.) */
static int frozen_unit(marvin_retry_t *r, const marvin_retry_unit_t *u)
{
    if (u->hdv || !u->key_valid || u->len < 120000) {
        r->frozen_n = 0;
        return 0;
    }
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i + 80 <= u->len; i += 80) {
        const size_t b = i / 80 % 150;
        if (b < 6 || (b - 6) % 16 == 0)
            continue;       /* header, subcode, VAUX, sound */
        for (int j = 3; j < 80; j += 7) {
            uint64_t w = 0;
            memcpy(&w, u->data + i + j, 7);
            h = (h ^ w) * 1099511628211ull;
        }
    }
    r->frozen_n = u->key == r->frozen_key && h == r->frozen_hash ? r->frozen_n + 1 : 0;
    r->frozen_key = u->key;
    r->frozen_hash = h;
    return r->frozen_n >= FROZEN_N;
}

void marvin_retry_push(marvin_retry_t *r, double now, const marvin_retry_unit_t *u)
{
    if (!r || !u || !u->data)
        return;
    if (frozen_unit(r, u) && marvin_retry_busy(r)) {
        rt_lap(r, now);
        r->now = now;
        if (r->phase == MARVIN_RETRY_REREADING && r->deck_state == MARVIN_RETRY_DECK_PLAYING)
            r->ver_units += 1.0 / r->fps;   /* (the tape moves all the same) */
        return;
    }
    rt_lap(r, now);
    r->now = now;
    if (u->fps > 1 && u->fps < 100)
        r->fps = u->fps;
    if (!r->fr_started) {
        r->fr_started = 1;
        rt_record_add(r, MARVIN_FR_SETUP, MARVIN_FR_G_CAPTURE, 0, 0);
        rt_record_setup(r, now);
    }
    if (u->hdv != r->hdv) {
        /* DV <-> HDV: a new stream, nothing to line up across it */
        marvin_retry_flush(r);
        r->hdv = u->hdv;
        r->prev_len = 0;
    }
    if ((r->phase == MARVIN_RETRY_IDLE || r->phase == MARVIN_RETRY_HOLDING) && r->n && !r->settling &&
        r->last_push > 0 && now - r->last_push >= NOSIG_TRIGGER_S)
        rt_signal_back(r);
    r->gap_marked = 0;
    r->last_push = now;
    if (u->key_valid) {
        r->last_key = u->key;
        r->last_key_valid = 1;
    }
    marvin_retry_unit_t muted;
    r->heard = 0;
    if (!r->hdv && r->slow_asked && u->sound != MARVIN_RETRY_SOUND_TAPE) {
        if ((r->phase == MARVIN_RETRY_SEEKING || r->phase == MARVIN_RETRY_REREADING) && !r->coast)
            rt_sound_keep(r, u, now);
        if (r->mutecap < u->len) {
            uint8_t *b = realloc(r->mutebuf, u->len);
            if (!b)
                return;
            r->mutebuf = b;
            r->mutecap = u->len;
        }
        memcpy(r->mutebuf, u->data, u->len);
        marvin_snd_mute(r->mutebuf, u->len);
        muted = *u;
        muted.data = r->mutebuf;
        memset(&muted.mu, 0, sizeof(muted.mu));
        u = &muted;
    }
    switch (r->phase) {
    case MARVIN_RETRY_IDLE:
    case MARVIN_RETRY_HOLDING:
        if (rt_replays(r, u, now)) {
            rt_surprise(r, now, "the deck plays tape that was read already");
            rt_join_begin(r, now, 1);
            rt_reread_push(r, u, now);
            rt_record(r, u, now, MARVIN_FR_DROPPED);
            break;
        }
        rt_append_live(r, u, now);
        rt_holding_check(r, now, 0.0);
        rt_record(r, u, now, MARVIN_FR_TAPE);
        break;
    case MARVIN_RETRY_REWINDING:
    case MARVIN_RETRY_FORWARDING:
        rt_wind_push(r, u, now);
        rt_record(r, u, now, marvin_dm_moving(&r->dm) ? MARVIN_FR_DROPPED : MARVIN_FR_ASIDE);
        break;
    case MARVIN_RETRY_SEEKING:
    case MARVIN_RETRY_REREADING:
        rt_reread_push(r, u, now);
        rt_record(r, u, now, r->phase == MARVIN_RETRY_REREADING ? MARVIN_FR_MERGED : r->phase != MARVIN_RETRY_SEEKING ? MARVIN_FR_TAPE
                             : r->as_n ? MARVIN_FR_ASIDE : MARVIN_FR_DROPPED);
        break;
    }
    rt_spool_check(r);
    rt_spool_ahead(r);
    rt_release_ready(r);
}

/* ---- the clock and the deck ------------------------------------------- */

marvin_retry_action_t marvin_retry_tick(marvin_retry_t *r, double now, const marvin_retry_deck_t *d)
{
    if (!r)
        return MARVIN_RETRY_ACT_NONE;
    marvin_retry_deck_t none;
    if (!d) {
        memset(&none, 0, sizeof(none));
        none.signal = 1;
        none.can_send = 1;
        d = &none;
    }
    rt_lap(r, now);
    r->now = now;
    if (r->phase != MARVIN_RETRY_IDLE && r->phase != MARVIN_RETRY_HOLDING)
        r->busy_t = now;
    if (!d->can_send)
        r->answered_t = now;
    if (r->tl.back_t > 0 && !d->slow && now - r->tl.back_t >= PLAY_ON_MIN_S) {
        /* what is left of the held tape is what a deck that takes longer has to spare */
        const slot_t *c = r->phase == MARVIN_RETRY_REREADING && r->cursor >= 0 && r->cursor < r->n ? r->s[r->cursor] : NULL;
        rt_rlog(r, "retry: back at the tape's speed %.1f s after the command, %.1f s %s the held tape's end\n",
             now - r->tl.back_t, c ? r->pos - (c->pos + c->dur) : r->settling ? r->pos - r->settle_pos : 0.0,
             c ? "before" : "after");
        r->tl.back_t = 0;
    }
    if (r->slow_key_valid && d->slow_now) {
        const slot_t *c = r->matched && r->cursor >= 0 && r->cursor < r->n ? r->s[r->cursor] : NULL;
        r->slow_key_valid = 0;
        if (c ? c->key_valid && rt_key_near(r, c->key, r->slow_key) : r->cand_valid && rt_key_near(r, r->cand_key, r->slow_key)) {
            double x = rt_key_seconds(r, c ? c->key : r->cand_key, r->slow_key);
            marvin_dm_learn(&r->dm.l.slow_move, x);
            rt_rlog(r, "retry: the tape moved %.1f s until it played slowly: slow play %.1f s before the section next\n", x,
                 rt_lead_len(r));
        }
    }
    if (r->back_from_t > 0 && !d->slow && now - r->back_from_t >= PLAY_ON_MIN_S) {
        const slot_t *c = r->phase == MARVIN_RETRY_REREADING && r->cursor >= 0 && r->cursor < r->n ? r->s[r->cursor] : NULL;
        r->back_from_t = 0;
        if (c || r->settling)
            marvin_dm_learn(&r->dm.l.back_move, (c ? c->pos + c->dur : r->pos) - r->back_pos);
    }
    rt_deck_says(r, now, d);

    if (r->slow_trying && (r->phase == MARVIN_RETRY_SEEKING || r->phase == MARVIN_RETRY_REREADING))
        r->bonus = 1;

    switch (r->phase) {
    case MARVIN_RETRY_IDLE:
    case MARVIN_RETRY_HOLDING: {
        if (rt_stands_still(r, now, d))
            break;
        if (r->settling) {
            rt_settle_check(r, now, d->slow);
            break;
        }
        double nosig = d->signal ? 0.0 : now - r->last_push;
        if (r->phase == MARVIN_RETRY_HOLDING && r->n && nosig >= NOSIG_TRIGGER_S && r->hdv &&
            !r->s[r->n - 1]->complete) {
            /* the last GOP will get no successor: judge it now */
            r->s[r->n - 1]->complete = 1;
            rt_judge_slot(r, r->n - 1, now);
        }
        if (nosig >= NOSIG_TRIGGER_S && !r->gap_marked && r->n) {
            /* the end of a recording: partial frames there are normal */
            r->gap_marked = 1;
            rt_recording_end(r);
        }
        rt_holding_check(r, now, nosig);
        break;
    }
    case MARVIN_RETRY_REWINDING:
    case MARVIN_RETRY_FORWARDING:
        rt_wind_tick(r, now, d);
        break;
    case MARVIN_RETRY_SEEKING:
        rt_seek_tick(r, now, d);
        break;
    case MARVIN_RETRY_REREADING:
        rt_reread_tick(r, now, d);
        break;
    }

    if (r->act != MARVIN_RETRY_ACT_NONE && r->stop_wait) {
        /* the STOP before it: answered (nothing in flight any more), then a moment for the
         * deck's mechanism to come to rest before PLAY */
        if (r->stop_done_t <= 0 && d->can_send)
            r->stop_done_t = now;
        if (r->stop_done_t > 0 && now - r->stop_done_t >= STOP_SETTLE_S)
            r->stop_wait = 0;
    }
    marvin_retry_action_t a = MARVIN_RETRY_ACT_NONE;
    if (r->act != MARVIN_RETRY_ACT_NONE && d->can_send && !r->stop_wait) {
        a = r->act;
        r->act = MARVIN_RETRY_ACT_NONE;
        rt_handed_out(r, now, a);
    }
    rt_spool_ahead(r);
    rt_release_ready(r);
    return a;
}

/* Ends any section, with everything held about to go: nothing to wait for after a slow one. */
static void section_drop(marvin_retry_t *r)
{
    if (r->join_wait) {
        r->st.missing += r->wait_units;
        r->wait_units = 0;
    }
    rt_join_tail(r);
    if (r->phase != MARVIN_RETRY_IDLE)
        rt_try_end(r, r->now, "cut short (the capture or the recording format ended)");
    if (marvin_retry_busy(r))
        rt_section_log(r, "cut short (the capture or the recording format ended)");
    else if (r->phase == MARVIN_RETRY_HOLDING && !r->settling)
        rt_rlog(r, "retry: damage held at the capture's end, not re-read: %u bad\n", rt_damage_now(r).slots);
    if (r->phase != MARVIN_RETRY_IDLE)
        rt_section_close(r);
    r->phase = MARVIN_RETRY_IDLE;
    r->settling = 0;
}

/* Nothing is held any more, and what comes next is another stretch of tape: places count from there. */
static void positions_restart(marvin_retry_t *r)
{
    r->pos = 0;
    marvin_tapemap_free(r->map);    /* (its rates are those of DV or HDV) */
    r->map = NULL;
    r->gaps_n = 0;
    r->place_end = 0;
    r->last_key_valid = r->joining = r->join_wait = r->join_winds = r->join_moved = r->out_valid = r->live_valid = 0;
    r->wait_units = 0;
    r->jump_left = r->replay = r->coast = r->settle_again = 0;
    r->on_t = r->ret_t = 0;
    r->nr_valid = r->skipped = 0;
    r->dm.winding = 0;
    memset(r->trk, 0, sizeof(r->trk));
    r->trk_frames = r->trk_wrong = r->low_valid = r->low_seen = 0;
    rt_unverified(r);
}

void marvin_retry_flush(marvin_retry_t *r)
{
    if (!r)
        return;
    section_drop(r);
    size_t b = r->budget;
    r->budget = SIZE_MAX;
    if (r->n && r->hdv)
        r->s[r->n - 1]->complete = 1;
    rt_release_front(r, r->n);
    r->budget = b;
    positions_restart(r);
    r->prev_len = 0;
    r->lost_pending = 0;
    marvin_mute_reset(&r->mu);
    r->edge_until = r->cfg.ignore_s;    /* tape positions start over: a new start */
    r->run_valid = r->brk_n = r->end_sec_valid = 0;
}

int marvin_retry_flush_some(marvin_retry_t *r)
{
    if (!r)
        return 0;
    section_drop(r);
    if (r->n && r->hdv)
        r->s[r->n - 1]->complete = 1;
    size_t spent = 0;
    int k = 0;
    const int ready = rt_front_ready(r, r->n);
    while (k < ready) {
        size_t b = r->s[k]->bytes;
        if (r->budget != SIZE_MAX && spent + b > r->budget)
            break;
        spent += b;
        k++;
    }
    if (k)
        rt_release_front(r, k);
    if (r->budget != SIZE_MAX)
        r->budget -= spent < r->budget ? spent : r->budget;
    if (!r->n) {
        positions_restart(r);
        r->prev_len = 0;
        r->lost_pending = 0;
        marvin_mute_reset(&r->mu);
        r->edge_until = r->cfg.ignore_s;
        r->run_valid = r->brk_n = r->end_sec_valid = 0;
    }
    return r->n;
}

void marvin_retry_get_stats(const marvin_retry_t *r, marvin_retry_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!r)
        return;
    *out = r->st;
    {
        const marvin_dm_way_t *w = &r->dm.l.way[MARVIN_DM_REW];
        out->rew_rate = w->v.n || w->pairs ? marvin_dm_speed(&r->dm, MARVIN_DM_REW, NULL) : 0;
    }
    out->phase = r->join_wait ? MARVIN_RETRY_IDLE   /* (it only looks at what comes) */
               : r->phase == MARVIN_RETRY_REWINDING && marvin_dm_dir(r->way) > 0 ? MARVIN_RETRY_FORWARDING : r->phase;
    out->waiting = r->join_wait;
    out->attempt = r->join_wait || r->phase == MARVIN_RETRY_IDLE || r->phase == MARVIN_RETRY_HOLDING ? 0 : r->attempt;
    out->attempts = r->join_pass ? 1 : rt_attempts_max(r);
    out->held_s = r->n ? r->pos - r->s[0]->pos : 0;
    if (r->phase != MARVIN_RETRY_IDLE && !r->joining && r->n && r->sec_start < r->n && r->sec_end >= r->sec_start) {
        int e = r->sec_end < r->n ? r->sec_end : r->n - 1;
        out->section_s = r->s[e]->pos + r->s[e]->dur - r->s[r->sec_start]->pos;
        int f;
        out->bad_slots = rt_section_bad(r, &f);
    }
    out->join_s = rt_join_gap(r);
    {
        marvin_plan_deck_t d;
        rt_plan_deck(r, &d);
        out->cycle_s = marvin_plan_visit(&d, 0.5).time;
    }
    out->whole = r->whole;
    out->spooling = r->sp != NULL && rt_spool_wanted(r);
    out->spool_bytes = r->sp ? marvin_spool_bytes(r->sp) : 0;
    out->spool_failed = r->spool_failed || r->spool_behind;
    /* the search in use: the one winding now, else the first that worked */
    int op = r->way >= 0 && r->way < MARVIN_DM_FWD && r->st.rewinds ? r->way : -1;
    if (op < 0)
        for (int i = 0; i < MARVIN_RETRY_SEARCH_OPS; i++)
            if (r->dm.l.way[MARVIN_DM_BACK + i].ok > 0) {
                op = i;
                break;
            }
    if (op >= 0) {
        out->search_op = marvin_retry_search_op(op);
        out->search_rate = r->dm.l.way[op].v.n || r->dm.l.way[op].pairs ? marvin_dm_speed(&r->dm, op, NULL) : 0;
    }
}

/* ---- HDV continuity counters ------------------------------------------ */

void marvin_retry_cc_fix_init(marvin_retry_cc_fix_t *f)
{
    memset(f->last, -1, sizeof(f->last));
    memset(f->off, 0, sizeof(f->off));
    memset(f->gen, 0, sizeof(f->gen));
    f->cur = 0;
}

void marvin_retry_cc_fix_apply(marvin_retry_cc_fix_t *f, uint8_t *ts, size_t n, unsigned read)
{
    uint32_t g = read + 1;
    if (f->cur != g)
        f->cur = g;     /* a seam: each PID takes a new offset at its next packet */
    for (size_t i = 0; i < n; i++) {
        uint8_t *p = ts + i * 188;
        if (p[0] != 0x47)
            continue;
        int pid = ((p[1] & 0x1F) << 8) | p[2];
        if (pid == 0x1FFF)
            continue;
        int afc = (p[3] >> 4) & 3;
        int payload = afc & 1;
        int cc = p[3] & 0x0F;
        if (f->gen[pid] != g) {
            /* first packet of this PID in this read: continue from what was written */
            if (f->last[pid] >= 0 && payload)
                f->off[pid] = (int8_t)(((f->last[pid] + 1) - cc) & 0x0F);
            else if (f->last[pid] >= 0)
                f->off[pid] = (int8_t)((f->last[pid] - cc) & 0x0F);
            else
                f->off[pid] = 0;
            f->gen[pid] = g;
        }
        int ncc = (cc + f->off[pid]) & 0x0F;
        p[3] = (uint8_t)((p[3] & 0xF0) | ncc);
        f->last[pid] = (int8_t)ncc;
    }
}
