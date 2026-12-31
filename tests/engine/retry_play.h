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

/* Plays a flight recorder's dump (marvin_flightrec.h; a log will do) back into a fresh engine, and compares the deck commands the engine
 * sends with those recorded. The units are made up from the entries: their timecode, clock and damage, and a picture that is the same
 * wherever the recorder saw the tape's own picture at a timecode.
 *
 * A record that begins in mid-capture is compared from the first section that begins in it: what was known then (settings, the deck
 * model, the join gap) is in the record, what was held is not. After retry_sim.h. */

#ifndef RETRY_PLAY_H
#define RETRY_PLAY_H

#include "marvin_retry_priv.h"

#define PLAY_MAX_ENTRIES 400000
#define PLAY_MAX_CMDS 4096

typedef struct {
    int n;
    double t[PLAY_MAX_CMDS];
    int a[PLAY_MAX_CMDS], b[PLAY_MAX_CMDS];
} play_cmds_t;

typedef struct {
    int recorded, sent;     /* commands compared */
    int mid;                /* the record began in mid-capture */
    char why[200];          /* "" : the same commands in the same order */
} play_result_t;

static void play_release(void *user, uint8_t *data, size_t len, const void *meta, unsigned read, int mended)
{
    (void)user; (void)data; (void)len; (void)meta; (void)read; (void)mended;
}

static void play_cmd(play_cmds_t *c, double t, int a, int b)
{
    if (c->n < PLAY_MAX_CMDS) {
        c->t[c->n] = t;
        c->a[c->n] = a;
        c->b[c->n] = b;
        c->n++;
    }
}

typedef struct {
    uint32_t id;            /* the picture of the last unit of the tape */
    uint32_t others;
    int64_t dts;            /* HDV: of the last picture */
} play_units_t;

static void play_unit(marvin_retry_t *r, const marvin_fr_t *e, play_units_t *p, double fps, uint8_t *frame)
{
    marvin_retry_unit_t u;
    memset(&u, 0, sizeof(u));
    u.fps = fps;
    u.hdv = e->hdv;
    u.lost_before = e->lost_before;
    u.key_valid = e->key_valid;
    u.key = e->key;
    int meta = 0;
    u.meta = &meta;
    u.meta_len = sizeof(meta);
    if (e->hdv) {
        u.picture = !(e->a & MARVIN_FR_U_NOT_PICTURE);
        u.opens_gop = e->opens_gop;
        u.damaged = e->damaged != 0;
        u.dts_valid = !(e->a & MARVIN_FR_U_NO_DTS);
        u.dts = e->key_valid ? e->key : p->dts + (int64_t)llround(90000 / fps);
        p->dts = u.dts;
    } else {
        u.clock_valid = e->clock_valid;
        u.clock = e->clock;
    }
    /* the tape's picture at a timecode; one of its own where the recorder saw another */
    const uint32_t tape = e->key_valid ? (uint32_t)(e->hdv ? u.dts / 3600 : e->key) ^ (uint32_t)(e->clock_valid ? e->clock / 86400 : 0) * 2654435761u
                          : e->hdv ? (uint32_t)(u.dts / 3600) : p->id + 1;
    uint32_t id = tape;
    if (e->a & MARVIN_FR_U_OTHER)
        id = e->print ? e->print | 0x80000000u : 0x40000000u + ++p->others;
    else
        p->id = tape;
    if (e->hdv) {
        memset(frame, 0xFF, 188);
        frame[0] = 0x47;
        frame[1] = (uint8_t)(0x40 | (VPID >> 8));
        frame[2] = (uint8_t)(VPID & 0xFF);
        frame[3] = 0x10;
        frame[4] = u.damaged ? 0xEE : 0x00;
        make_hdv(frame, (int)id, id);
        u.len = 188;
    } else {
        make_dv(frame, (int)id, 0);
        for (unsigned si = 0; si < NSEQ; si++)
            for (unsigned b = 0; b < 150; b++)
                if (is_video(b) && ((e->damaged >> si & 1) || (e->damaged == 1 << 14 && !si)) && frame[si * DV_SEQ_SIZE + b * 80 + 2] % 9 == si % 9)
                    frame[si * DV_SEQ_SIZE + b * 80 + 3] = 0x70;
        u.len = FRAME_LEN;
    }
    u.data = frame;
    marvin_retry_push(r, e->t, &u);
}

/* The settings of the record, and (at time `at`) what was known then. */
static void play_setup(const marvin_fr_t *e, int n, marvin_retry_cfg_t *c)
{
    for (int i = 0; i < n; i++) {
        if (e[i].kind != MARVIN_FR_SETUP)
            continue;
        const double x = e[i].x;
        switch (e[i].a) {
        case MARVIN_FR_G_ATTEMPTS: c->attempts = (int)x; break;
        case MARVIN_FR_G_WINDOW: c->window_s = x; break;
        case MARVIN_FR_G_JOIN_SET: c->join_s = x; break;
        case MARVIN_FR_G_PREROLL: c->preroll_s = x; break;
        case MARVIN_FR_G_IGNORE: c->ignore_s = x; break;
        case MARVIN_FR_G_MODE: c->mode = (int)x; break;
        case MARVIN_FR_G_WIND: c->wind = (int)x; break;
        case MARVIN_FR_G_SLOW: c->slow = (int)x; break;
        case MARVIN_FR_G_TRIGGER: c->trigger = (int)x; break;
        case MARVIN_FR_G_GENTLE: c->gentle = (int)x; break;
        case MARVIN_FR_G_END: c->at_tape_start |= !e[i].b && x == 0 && e[i].t == e[0].t; break;
        default: break;
        }
    }
}

static void play_known(const marvin_fr_t *e, int n, double at, marvin_retry_t *r)
{
    for (int i = 0; i < n; i++) {
        if (e[i].kind != MARVIN_FR_SETUP || e[i].t != at)
            continue;
        const int w = e[i].b >= 0 && e[i].b < MARVIN_DM_WAYS ? e[i].b : 0;
        marvin_dm_way_t *d = &r->dm.l.way[w];
        marvin_dm_est_t *const est[] = { &d->v, &d->start, &d->run_on, &d->play, &d->miss };
        marvin_dm_est_t *const rest[] = { &r->dm.l.tc_lag, &r->dm.l.slow_move, &r->dm.l.back_move };
        marvin_dm_est_t *m = e[i].a >= MARVIN_FR_G_V && e[i].a <= MARVIN_FR_G_MISS ? est[e[i].a - MARVIN_FR_G_V]
                        : e[i].a >= MARVIN_FR_G_TC_LAG && e[i].a <= MARVIN_FR_G_BACK_MOVE ? rest[e[i].a - MARVIN_FR_G_TC_LAG] : NULL;
        if (m) {
            m->mean = e[i].x;
            m->spread = e[i].err;
            m->n = (int)e[i].key;
        } else if (e[i].a == MARVIN_FR_G_OK) {
            d->ok = (int)e[i].x;
        } else if (e[i].a == MARVIN_FR_G_RUN) {
            d->run_v[d->runs % MARVIN_DM_PAIRS] = e[i].x;
            d->run_d[d->runs++ % MARVIN_DM_PAIRS] = e[i].err;
        } else if (e[i].a == MARVIN_FR_G_PROFILE) {
            marvin_dm_profile_t *p = &r->dm.l.profile[e[i].b >> 5 & 1];
            const int k = e[i].b & 15, ahead = e[i].b & 16;
            if (k < (ahead ? MARVIN_DM_NEARS : MARVIN_DM_UPS))
                *(ahead ? &p->ahead[k] : &p->up[k]) = (marvin_dm_est_t){ e[i].x, e[i].err, (int)e[i].key };
        } else if (e[i].a == MARVIN_FR_G_LEAD) {
            r->dm.l.lead = e[i].x;
            r->dm.l.lead_short = e[i].err;
            r->dm.l.lead_n = (int)e[i].key;
        } else if (e[i].a == MARVIN_FR_G_END) {
            marvin_dm_tape_end(&r->dm, e[i].b & 1, e[i].x);
        } else if (e[i].a == MARVIN_FR_G_TAPE) {
            marvin_dm_tape(&r->dm, e[i].x);
        } else if (e[i].a == MARVIN_FR_G_JOIN) {
            r->join = e[i].x;
            r->given_up = e[i].b;
            r->st.paused = (int)e[i].key;
        }
    }
}

/* text: the dump (a whole log will do). Returns 0 when the engine sends what was recorded. */
static int retry_play(const char *text, play_result_t *res)
{
    memset(res, 0, sizeof(*res));
    marvin_fr_t *e = malloc(PLAY_MAX_ENTRIES * sizeof(*e));
    const int n = e ? marvin_flightrec_parse(text, e, PLAY_MAX_ENTRIES) : -1;
    if (n <= 0) {
        snprintf(res->why, sizeof(res->why), n ? "the record cannot be read" : "no record in the text");
        free(e);
        return 1;
    }
    /* from where on it can be compared */
    double t0 = e[0].t, fps = 25;
    int whole = 0, section = -1;
    for (int i = 0; i < n; i++) {
        if (e[i].kind != MARVIN_FR_SETUP)
            continue;
        whole |= e[i].a == MARVIN_FR_G_CAPTURE;
        if (e[i].a == MARVIN_FR_G_JOIN && section < 0)
            section = i;
        if (e[i].a == MARVIN_FR_G_FPS && e[i].x > 1)
            fps = e[i].x;
    }
    res->mid = !whole;
    if (!whole && section >= 0)
        t0 = e[section].t;
    marvin_retry_cfg_t c;
    marvin_retry_cfg_defaults(&c);
    play_setup(e, n, &c);
    c.spool_waits = 1;
    marvin_retry_t *r = marvin_retry_new(&c, play_release, NULL);
    if (getenv("MARVIN_TEST_LOG"))
        marvin_retry_set_log(r, on_log, NULL);
    if (!whole) {
        r->fps = fps;
        r->edge_until = 0;      /* not the capture's start */
        r->fr_started = 1;
        if (section >= 0)
            play_known(e, n, t0, r);
    }
    static play_cmds_t was, now;
    was.n = now.n = 0;
    marvin_retry_deck_t d;
    memset(&d, 0, sizeof(d));
    d.signal = d.can_send = 1;
    int slow_set = -1, found = -1;
    double slow_speed = 0, modes[MARVIN_RETRY_SLOW_MODES] = { 0 };
    play_units_t units = { 0 };
    uint8_t *frame = malloc(FRAME_LEN);
    const double dt = 0.01, end = e[n - 1].t;
    int i = 0;
    for (double t = floor(e[0].t / dt) * dt; i < n || t <= end; t += dt) {
        int refused = 0;
        for (; i < n && e[i].t <= t + 1e-9; i++) {
            const marvin_fr_t *q = &e[i];
            switch (q->kind) {
            case MARVIN_FR_COMMAND:
                if (q->t >= t0)
                    play_cmd(&was, q->t, q->a, q->b);
                break;
            case MARVIN_FR_UNIT:
                play_unit(r, q, &units, fps, frame);
                break;
            case MARVIN_FR_ANSWER:
                d.cmd_failed = q->a;
                break;
            case MARVIN_FR_STATE:
                d.state = q->a;
                d.state_t = t;
                break;
            case MARVIN_FR_TC:
                d.tc_valid = 1;
                d.tc_frames = q->key;
                break;
            case MARVIN_FR_SETUP:
                if (q->a == MARVIN_FR_G_CUES)
                    d.cues = (int)q->x;
                break;
            case MARVIN_FR_ATN:
                if (q->b & 2)
                    break;
                d.atn_valid = 1;
                d.atn = q->a & 0x7fffff;
                d.atn_bf = q->b;
                break;
            case MARVIN_FR_RESET:
                d.bus_reset = 1;
                break;
            case MARVIN_FR_FLAGS:
                d.can_send = !(q->a & MARVIN_FR_F_BUSY);
                d.at_start = (q->a & MARVIN_FR_F_AT_START) != 0;
                d.slow_now = (q->a & MARVIN_FR_F_SLOW_NOW) != 0;
                d.slow = (q->a & MARVIN_FR_F_SLOW) != 0;
                d.signal = !(q->a & MARVIN_FR_F_NO_SIGNAL);
                if (q->a & MARVIN_FR_F_NO_TC)
                    d.tc_valid = 0;
                else if (units.id || d.tc_frames)
                    d.tc_valid = 1;
                break;
            case MARVIN_FR_LOST:
                marvin_retry_lost(r, (unsigned long)q->a);
                break;
            case MARVIN_FR_SLOW:
                if (q->a == MARVIN_FR_V_SET) {
                    slow_set = q->b;
                    slow_speed = q->x;
                } else if (q->a == MARVIN_FR_V_FOUND) {
                    found = q->b;
                } else if (q->a == MARVIN_FR_V_REFUSED) {
                    refused = 1;
                } else if (q->a >= MARVIN_FR_V_MODE && q->a < MARVIN_FR_V_MODE + MARVIN_RETRY_SLOW_MODES) {
                    modes[q->a - MARVIN_FR_V_MODE] = q->x;
                }
                break;
            default:
                break;
            }
        }
        if (slow_set >= 0) {
            marvin_retry_set_slow(r, slow_set & 1, slow_set >> 1 & 1, slow_speed);
            marvin_retry_set_slow_modes(r, found, modes);
        }
        const marvin_retry_action_t a = marvin_retry_tick(r, t, &d);
        marvin_retry_slow_best(r);
        if (refused)
            marvin_retry_slow_refused(r);
        d.cmd_failed = d.bus_reset = 0;
        if (a != MARVIN_RETRY_ACT_NONE && t >= t0 - 0.5)    /* (the times in a run of units are within 0.25 s) */
            play_cmd(&now, t, a, a == MARVIN_RETRY_ACT_SEARCH || a == MARVIN_RETRY_ACT_SEARCH_FWD ? (int)marvin_retry_search_operand(r) : 0);
    }
    res->recorded = was.n;
    res->sent = now.n;
    static const char *const name[] = { "none", "REW", "PLAY", "STOP", "search", "PLAY_ON", "search forward", "FF", "PAUSE", "cue" };
    for (int k = 0; k < was.n || k < now.n; k++) {
        if (k < was.n && k < now.n && was.a[k] == now.a[k] && was.b[k] == now.b[k])
            continue;
        /* (a command at the very end of the record may fall on either side of it) */
        if ((k >= was.n && now.t[k] > end - 0.5) || (k >= now.n && was.t[k] > end - 0.5))
            break;
        snprintf(res->why, sizeof(res->why), "command %d: recorded %s %02x at %.2f s, the engine sends %s %02x at %.2f s", k + 1,
                 k < was.n ? name[was.a[k]] : "nothing", k < was.n ? was.b[k] : 0, k < was.n ? was.t[k] : 0.0,
                 k < now.n ? name[now.a[k]] : "nothing", k < now.n ? now.b[k] : 0, k < now.n ? now.t[k] : 0.0);
        break;
    }
    marvin_retry_free(r);
    free(frame);
    free(e);
    return res->why[0] != 0;
}

/* A dump saved as a file (test_marvin_retry play FILE). */
static int retry_play_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("cannot open %s\n", path);
        return 2;
    }
    size_t cap = 1 << 20, len = 0;
    char *text = malloc(cap);
    for (size_t got; text && (got = fread(text + len, 1, cap - len - 1, f)) > 0; ) {
        len += got;
        if (len + 1 >= cap)
            text = realloc(text, cap *= 2);
    }
    fclose(f);
    if (!text)
        return 2;
    text[len] = 0;
    play_result_t res;
    const int rc = retry_play(text, &res);
    printf("%s: %d command(s) recorded, %d sent%s: %s\n", path, res.recorded, res.sent, res.mid ? ", record begins in mid-capture" : "",
           rc ? res.why : "the same");
    free(text);
    return rc;
}

#endif /* RETRY_PLAY_H */
