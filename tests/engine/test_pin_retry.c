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

/* pin_retry against a simulated tape and deck: a tape of numbered DV frames / HDV pictures
 * with damage that goes away on a re-read (dirt) or stays (a crease), frames lost in transit,
 * a deck that winds at some speed and may or may not tell its timecode while winding. The
 * output must hold every frame of the tape exactly once, in order, as clean as the reads allow. */

#include "pin_retry.h"
#include "dv_error.h"
#include "dv_audio.h"
#include "dv_subcode.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

#define FPS 25.0
#define NSEQ 12
#define FRAME_LEN (NSEQ * DV_SEQ_SIZE)
#define KEY_BASE 90000   /* timecode 01:00:00:00 at 25 fps */
#define GOP 12
#define VPID 0x810

typedef struct {
    int n;
    int hdv;
    unsigned char *perm;    /* damaged on every read */
    int *trans;             /* damaged on the first trans[k] reads */
    unsigned char *lost1;   /* lost in transit on the first read */
    unsigned char *notc;    /* timecode unreadable when damaged */
    unsigned char *notc2;   /* timecode unreadable on every read after the first */
    int *reads;
    double rate;            /* wind speed, x real time */
    int tc_wind;            /* TIME CODE answers while winding */
    int ignore_rew;         /* the deck refuses REW */
    int stale;              /* after PLAY the deck first sends the last frame it showed again */
    /* reverse search (PLAY with a FAST REVERSE operand): search_rate 0 = refused (NOT
     * IMPLEMENTED); else the operands from pin_retry_search_op(search_from) on are taken */
    double search_rate;
    int search_from;
    int search_pics;        /* sends pictures (with their timecode) while it searches */
    int search_ignored;     /* accepts the search but plays on forward */
    double coast_s;         /* after PLAY from winding / searching it winds on this long */
    double search_delay_s;  /* from PLAY to searching back it stands this long, sending nothing
                               (the Canon ZR85: about 3 s IN_TRANSITION) */
    int ignore_search_play;     /* this many PLAYs sent while it searches go unanswered, and it
                                   searches on (the NV-GS17 of 2026-12-18) */
    /* edges of recordings */
    int key_jump_at, key_jump;  /* from this frame on the timecode jumps by key_jump frames */
    int clock_jump_at;          /* from this frame on the DV recording clock is an hour later */
    int garble_at;              /* this frame's timecode is garbage on its first read */
    int grow;                   /* the end of the recording: partial frames after the last one,
                                   damaged, grow more each time the end is read */
    int extra;
    /* slow re-reads (pin_retry_cfg_t.slow) */
    unsigned char *slow_only;   /* damaged on every read at normal speed, clean in slow play */
    double slow_rate;           /* the slow speed, x real time */
    int slow_skip;              /* frames the deck skips as it changes its speed, either way */
    double trial_s;             /* the slow mode is looked for this long (0: known), its first half in a mode
                                   that damages every frame */
    int sound;                  /* 48 kHz sound, each frame's own; 1 noise, 2 silence. In slow play it comes late
                                   (late[]), slow_only damages it too */
    int late[2];
    /* the deck's slow modes (pin_retry_set_slow_modes()): 0 in modes: none told */
    int modes;
    double mode_rate[PIN_RETRY_SLOW_MODES];     /* < 0: refused */
    int mode_known;             /* the speeds are known from the start, else once a mode played */
    int reenc;                  /* the camera re-encodes: every video block of every frame STA 14 */
    int conceal;                /* frames of STA 14 only the deck sends as it leaves PLAY for a wind, and as it changes speed */
    int conceal_play;           /* ... and as it starts to play after a wind (Canon MV890: about a second) */
    double run_on, run_on_young;    /* s of tape it winds on after PLAY; the same from a wind begun less than 0.3 s ago */
    double slow_delay_s;        /* from the command until the speed changes */
    /* dropouts at normal speed: drop_len frames of the tape from each of drop_at on come as drop_n, all damaged, that show old
     * timecodes and pictures. drop_kind 0: the one before, now and then a right one, and the second one of the dropout at
     * its end; 1: none; 2: of anywhere; 3: the tape slips, one is repeated or skipped now and then (NV-GS17) */
    int drop_at[4], drop_len, drop_n, drop_kind;
    int drop_once;              /* only on the first read */
    int slow_tape;              /* the tape as a whole plays in the mode found (cfg.slow 0) */
    unsigned char *needs;       /* damaged unless read in this mode or a later one */
    double tc_lag;              /* its TIME CODE answers are of this long ago (Canon HV10: 1 to 3 s) */
    int early_state;            /* its TRANSPORT STATE says that it searches back before the tape moves (search_delay_s) */
    int plays_on;               /* it plays on during search_delay_s (else it stands, sending nothing) */
    double play_delay_s;        /* from PLAY to the first picture; 0: PLAY_DELAY_S */
    int trick_dts;              /* the DTS of search pictures: 0 runs on, 1 starts at 0, 2 starts at 0 with PLAY (HV10) */
    int trick;                  /* HDV: while it winds back, and until it plays again, the deck sends search pictures whose
                                   DTS runs on from the last one played (Sony HDR-HC1E) */
    int no_tc;                  /* never answers TIME CODE */
    int says_winding;           /* its TRANSPORT STATE says that it winds back, a second late */
    int stuck_play;             /* so many PLAYs are taken but the deck shows search pictures for 60 s more */
} tape_t;

#define TAPE_SLACK 512          /* frames after the tape's end (grow) */

static int64_t tape_key(const tape_t *t, int k)
{
    return KEY_BASE + k + (t->key_jump_at && k >= t->key_jump_at ? t->key_jump : 0);
}

#define DTS_BASE (INT64_C(90000) * 5000)   /* the camera's clock at the tape's start */
#define JUNK 100000            /* the number of a search picture (tape_t.trick): never to come out */

typedef struct {
    int idx[20000];
    int bad[20000];
    int n;
    int cc_breaks;
    pin_retry_cc_fix_t cc;
    int last_cc;
} out_t;

static tape_t *tape_new(int n, int hdv)
{
    tape_t *t = calloc(1, sizeof(*t));
    t->n = n;
    t->hdv = hdv;
    t->perm = calloc(n + TAPE_SLACK, 1);
    t->trans = calloc(n + TAPE_SLACK, sizeof(int));
    t->lost1 = calloc(n + TAPE_SLACK, 1);
    t->notc = calloc(n + TAPE_SLACK, 1);
    t->notc2 = calloc(n + TAPE_SLACK, 1);
    t->slow_only = calloc(n + TAPE_SLACK, 1);
    t->needs = calloc(n + TAPE_SLACK, 1);
    t->reads = calloc(n + TAPE_SLACK, sizeof(int));
    t->rate = 10;
    t->tc_wind = 1;
    return t;
}

static void tape_free(tape_t *t)
{
    free(t->perm); free(t->trans); free(t->lost1); free(t->notc); free(t->notc2); free(t->reads);
    free(t->slow_only);
    free(t->needs);
    free(t);
}

/* A clean DV frame numbered k (in every video block's payload). */
static void make_dv(uint8_t *f, int k, int damaged)
{
    memset(f, 0, FRAME_LEN);
    for (unsigned si = 0; si < NSEQ; si++) {
        unsigned vdbn = 0, adbn = 0;
        for (unsigned b = 0; b < 150; b++) {
            uint8_t *p = f + si * DV_SEQ_SIZE + b * 80;
            unsigned sct, dbn;
            if (b == 0) { sct = 0; dbn = 0; }
            else if (b < 3) { sct = 1; dbn = b - 1; }
            else if (b < 6) { sct = 2; dbn = b - 3; }
            else if ((b - 6) % 16 == 0) { sct = 3; dbn = adbn++; }
            else { sct = 4; dbn = vdbn++; }
            p[0] = (uint8_t)((sct << 5) | 0x1F);
            p[1] = (uint8_t)((si << 4) | 7);
            p[2] = (uint8_t)dbn;
            if (sct == 3)
                for (int i = 0; i < 72; i++)
                    p[8 + i] = (uint8_t)(k * 7 + si * 13 + dbn * 5 + i);
            if (sct == 4) {
                p[4] = (uint8_t)(k >> 24); p[5] = (uint8_t)(k >> 16);
                p[6] = (uint8_t)(k >> 8); p[7] = (uint8_t)k;
                p[8] = (uint8_t)(si * 31 + dbn);
                if (damaged && (dbn % 9 == si % 9))
                    p[3] = 0x70;    /* STA 7: an error nobody concealed */
            }
        }
    }
}

static void all_sta14(uint8_t *f)
{
    for (unsigned i = 0; i < NSEQ * 150; i++)
        if (i % 150 >= 6 && (i % 150 - 6) % 16)
            f[i * 80 + 3] = f[i * 80 + 3] ? f[i * 80 + 3] : 0xE0;
}

#define SPF 1920

static int16_t tape_sound(long i, int ch)
{
    uint32_t x = (uint32_t)i * 2654435761u + (uint32_t)ch * 40503u;
    x ^= x >> 15;
    x *= 2246822519u;
    x ^= x >> 13;
    return (int16_t)((int)(x % 20001) - 10000);
}

/* Puts frame k's sound in, as it comes late[] samples late; bad: some blocks of both channels carry the error code. */
static void put_sound(uint8_t *f, int k, int kind, const int late[2], int bad)
{
    static dv_audio_pcm_t p;
    for (int s = 0; s < NSEQ; s++)
        for (int j = 0; j < 9; j++) {
            uint8_t *b = f + s * DV_SEQ_SIZE + (6 + j * 16) * 80;
            b[3] = DV_PACK_AAUX_SOURCE;
            b[4] = 0xc0;
            b[5] = (uint8_t)(s >= NSEQ / 2);
            b[6] = 0xe0;
            b[7] = 0xc0;
        }
    memset(&p, 0, sizeof(p));
    p.valid = 1;
    p.sample_rate = 48000;
    p.pair1_samples = SPF;
    for (int i = 0; kind == 1 && i < SPF; i++)
        for (int c = 0; c < 2; c++)
            p.pair1[2 * i + c] = tape_sound((long)k * SPF + i - late[c], c);
    CHECK(dv_audio_insert(f, FRAME_LEN, &p) == 0, "the frame's sound");
    for (int s = 0; bad && s < NSEQ; s += 2)
        for (int i = 0; i < 72; i++)
            f[s * DV_SEQ_SIZE + 6 * 80 + 8 + i] = (i & 1) ? 0x00 : 0x80;
}

static int g_sound;         /* the tape's sound (tape_t.sound) ... */
static int g_sound_wrong;   /* ... and the frames that came out with another one, damaged ones apart */

static void check_sound(const uint8_t *f, int k)
{
    static dv_audio_pcm_t p;
    if (dv_audio_extract(f, FRAME_LEN, &p) != 0 || !p.valid || p.pair1_samples != SPF) {
        g_sound_wrong++;
        return;
    }
    for (int i = 0; i < SPF; i++)
        for (int c = 0; c < 2; c++)
            if (p.pair1[2 * i + c] != (g_sound == 1 ? tape_sound((long)k * SPF + i, c) : 0)) {
                g_sound_wrong++;
                return;
            }
}

static int dv_index(const uint8_t *f)
{
    const uint8_t *p = f + 7 * 80;  /* block 7: the first video block */
    return (p[4] << 24) | (p[5] << 16) | (p[6] << 8) | p[7];
}

static int g_sta14;         /* frames of STA 14 only that came out ... */
static int g_reenc;         /* ... of a tape of nothing else (tape_t.reenc) */
static int dv_damaged(const uint8_t *f, size_t len)
{
    dv_frame_errors_t e;
    dv_error_analyze(f, len, &e);
    g_sta14 += e.reencoded;
    return g_reenc ? e.video_err > 0 : e.frame_error;
}

static int g_dropouts;
static void on_release(void *user, uint8_t *data, size_t len, const void *meta, unsigned read, int mended)
{
    out_t *o = user;
    (void)mended;
    int k = *(const int *)meta;
    if (len == FRAME_LEN && g_dropouts)
        k = dv_index(data);     /* a frame of a dropout is in the place of another */
    if (len == FRAME_LEN) {
        CHECK(dv_index(data) == k, "the released frame is the one its descriptor names");
        o->idx[o->n] = k;
        o->bad[o->n] = dv_damaged(data, len);
        if (g_sound && !o->bad[o->n])
            check_sound(data, k);
    } else {
        pin_retry_cc_fix_apply(&o->cc, data, len / 188, read);
        int cc = data[3] & 15;
        if (o->last_cc >= 0 && cc != ((o->last_cc + 1) & 15))
            o->cc_breaks++;
        o->last_cc = cc;
        o->idx[o->n] = k;
        o->bad[o->n] = data[4] == 0xEE;
    }
    o->n++;
}

/* A frame on its way from the deck to the engine (the bus, USB and the reassembler take time). */
typedef struct {
    double at;
    int k, dam, cc, lost, slow, sta14;
    int drop;           /* of a dropout: 1 with the timecode of tape frame old, 2 without; it shows that frame */
    int old;
    int64_t dts;        /* of a search picture (tape_t.trick) */
    int opens;
} inflight_t;

#define DELIVERY_S 0.3      /* frames reach the engine this long after the deck sent them */
#define WIND_DELAY_S 0.5    /* after REW the deck plays on this long before it winds (the virtual deck, pout_deck) */
#define PLAY_DELAY_S 1.0    /* after PLAY from winding, the first frame comes this much later */

typedef struct {
    int state;          /* 0 stop, 1 play, 2 rew, 3 reverse search */
    int want;           /* the commanded state (takes effect at switch_at) */
    int last_k;         /* the last frame sent */
    double switch_at;
    double p;           /* position, frames */
    double rew_t;
    int next;           /* next frame to emit while playing */
    double last_emit;
    double search_emit; /* the last search picture sent */
    double brake_at;    /* PLAY from winding: it stops winding then (coast_s) */
    int cc;             /* continuity counter of the running play */
    int at_start;
    int slow;           /* plays slowly */
    double slow_at;     /* slow play begins then, 0 not */
    int slow_wait;      /* ... or once the engine wants it (pin_retry_lead_in()) */
    double moving_t;    /* it began to wind back then */
    double slow_t;      /* it plays slowly since then */
    double played_t;    /* since then it plays */
    double mode_t;      /* played in this mode for so long: its speed is measured after 3 s */
    int conceal;        /* so many frames more of STA 14 only */
    double normal_at;   /* back to normal speed then, 0 not */
    double fast_since;  /* when it last went back to normal speed */
    double trial_left;  /* of trial_s */
    int mode, next_mode;    /* the slow mode it plays in, and will once slow_at is there */
    int64_t dts;        /* the last DTS sent */
    int wound;          /* it wound back and has not played since */
    int trick_n;
    int zeroed;         /* (trick_dts 2) in this wind */
    double hist[1024];  /* p, step by step (tc_lag) */
    int hn;
    double trick_t;
} deck_t;

/* What the engine learned (after run()), and what it starts with (NULL: nothing). */
static pin_retry_learned_t g_learned;
static int g_stops;                 /* STOPs the engine sent in the last run() */
static int g_found;                 /* the slow mode found, at the end of the last run() */
static double g_total_s;            /* how long the last run() took, s */
static double g_idle_held;          /* the most tape held in the last run() with no section open */
static double g_stop_play_gap;      /* the shortest time from such a STOP to the PLAY after it */
static const pin_retry_learned_t *g_learned_in;

/* The log of the last run() (and all of it on stdout with PIN_TEST_LOG set). */
static char g_log[400000];
static size_t g_log_n;
static void on_log(void *user, const char *line)
{
    (void)user;
    size_t n = strlen(line);
    CHECK(n && line[n - 1] == '\n' && !strstr(line, "nan") && !strstr(line, "inf"), "log: a whole line");
    if (getenv("PIN_TEST_LOG"))
        fputs(line, stdout);
    if (g_log_n + n < sizeof(g_log)) {
        memcpy(g_log + g_log_n, line, n + 1);
        g_log_n += n;
    }
}
static int logged(const char *what) { return strstr(g_log, what) != NULL; }

static int search_index(unsigned op)
{
    for (int i = 0; i < PIN_RETRY_SEARCH_OPS; i++)
        if (pin_retry_search_op(i) == op)
            return i;
    return -1;
}

/* Runs the whole tape through the engine. Returns the engine's stats. */
static void run(tape_t *t, const pin_retry_cfg_t *cfg, out_t *o, pin_retry_stats_t *st)
{
    memset(o, 0, sizeof(*o));
    o->last_cc = -1;
    pin_retry_cc_fix_init(&o->cc);
    pin_retry_t *r = pin_retry_new(cfg, on_release, o);
    g_log_n = 0;
    g_log[0] = 0;
    pin_retry_set_log(r, on_log, NULL);
    if (g_learned_in)
        pin_retry_put_learned(r, g_learned_in);
    deck_t d;
    memset(&d, 0, sizeof(d));
    d.state = 1;
    d.cc = 3;
    d.fast_since = -10;
    d.trial_left = t->trial_s;
    d.slow = t->slow_tape;
    g_found = t->modes ? 0 : -1;
    double speeds[PIN_RETRY_SLOW_MODES] = { t->mode_rate[0] };
    if (t->mode_known)
        memcpy(speeds, t->mode_rate, sizeof(speeds));
    g_sound = t->sound;
    g_sound_wrong = 0;
    g_sta14 = 0;
    g_reenc = t->reenc;
    g_dropouts = t->drop_len;
    uint8_t *frame = malloc(FRAME_LEN);
    double dt = 1.0 / FPS / 4;
    int failed = 0;
    double t_end = 0;
    double stop_t = -1;
    g_stops = 0;
    g_idle_held = 0;
    g_stop_play_gap = 1e9;
    t->extra = t->grow;
    static inflight_t q[4096];
    int qh = 0, qt = 0;
    d.want = 1;
    for (double now = 0; now < 2000; now += dt) {
        if (d.brake_at > 0 && now >= d.brake_at) {
            if (d.state == 2 || d.state == 3)
                d.state = 0;
            d.brake_at = 0;
        }
        if (d.want != d.state && now >= d.switch_at) {
            d.state = d.want;
            if (d.state == 2 || d.state == 3) {
                d.moving_t = now;
                d.wound = 1;
                d.zeroed = 0;
                d.trick_t = now;
                d.trick_n = 0;
            }
            if (d.state == 1) {
                d.next = (int)ceil(d.p);
                d.played_t = now;
                d.conceal = t->conceal_play;
                d.wound = 0;
            }
        }
        if (d.slow_wait && d.state == 1 && d.want == 1 && now - d.played_t >= 1.0 && (!pin_retry_lead_in(r) || t->trial_s > 0)) {
            d.slow_wait = 0;
            d.slow_at = now + 0.1 + t->slow_delay_s;
        }
        if (d.state == 1 && ((d.slow_at > 0 && now >= d.slow_at) || (d.normal_at > 0 && now >= d.normal_at))) {
            if (d.slow && d.normal_at > 0)
                d.fast_since = now;
            d.slow = d.slow_at > 0;
            d.slow_t = now;
            d.mode = d.next_mode;
            d.mode_t = 0;
            d.conceal = t->conceal;
            d.slow_at = d.normal_at = 0;
            d.next += t->slow_skip;
            d.p += t->slow_skip;
        }
        int trial_bad = d.slow && d.trial_left > t->trial_s / 2;
        if (d.state == 1) {
            if (d.slow && d.trial_left > 0)
                d.trial_left -= dt;
            d.mode_t += dt;
            d.p += FPS * dt * (!d.slow ? 1.0 : t->modes ? t->mode_rate[d.mode] : t->slow_rate);
            while (d.next <= (int)floor(d.p)) {
                int k = d.next++;
                if (k < 0 || k >= t->n + t->extra)
                    continue;
                t->reads[k]++;
                if (t->grow && k == t->n - 1 && t->reads[k] > 1 && t->extra + t->grow < TAPE_SLACK)
                    t->extra += t->grow;    /* a re-read gets a little further into the end */
                inflight_t *f = &q[qt++ % 4096];
                f->at = now + DELIVERY_S;
                d.last_k = k;
                d.dts = DTS_BASE + (int64_t)k * 3600;
                f->k = k;
                f->drop = 0;
                f->dam = t->perm[k] || t->reads[k] <= t->trans[k] || k >= t->n ||
                         trial_bad || (t->slow_only[k] && !d.slow) ||
                         (t->needs[k] && (!d.slow || d.mode < t->needs[k]));
                f->lost = t->lost1[k] && t->reads[k] == 1;
                f->sta14 = d.conceal > 0 ? d.conceal-- : t->reenc != 0;
                f->cc = d.cc;
                f->slow = d.slow;
                d.cc += 1;
                for (int s = 0; s < 4 && t->drop_len && !d.slow; s++) {
                    const int j = k - t->drop_at[s], a = t->drop_at[s];
                    if (!a || j < 0 || j >= t->drop_len || (t->drop_once && t->reads[k] > 1))
                        continue;
                    const int from = j * t->drop_n / t->drop_len, to = (j + 1) * t->drop_n / t->drop_len;
                    const inflight_t f0 = *f;
                    qt--;
                    for (int i = from; i < to; i++) {
                        inflight_t *g = &q[qt++ % 4096];
                        *g = f0;
                        g->drop = t->drop_kind == 1 ? 2 : 1;
                        g->old = t->drop_kind == 3 ? a + (i * t->drop_len + i * 7 % 5 * 12) / t->drop_n - 1 + (i > 0)
                               : t->drop_kind == 2 ? a - 40 + i * 37 % 90
                               : i == t->drop_n - 1 ? a + 1 : i % 7 == 3 && i < t->drop_len ? a + i : a - 1;
                    }
                    break;
                }
            }
            if (d.p > t->n + t->extra + 2 * FPS && !t_end)
                t_end = now;
        } else if (d.state == 2 || d.state == 3) {
            double before = d.p;
            d.p -= (d.state == 3 ? t->search_rate : t->rate) * FPS * dt;
            if (d.state == 3 && t->search_pics && now - d.search_emit >= 1.0 / FPS) {
                /* a search picture: the frame under the heads, not a read of it */
                int k = (int)floor(before);
                if (k >= 0 && k < t->n) {
                    inflight_t *f = &q[qt++ % 4096];
                    f->at = now + DELIVERY_S;
                    f->k = k;
                    f->drop = 0;
                    f->dam = 0;
                    f->sta14 = 0;
                    f->lost = 0;
                    f->cc = d.cc;
                f->slow = d.slow;
                    d.search_emit = now;
                }
            }
            if (d.p <= 0) {
                d.p = 0;
                d.state = 0;
                if (d.want != 1)    /* a PLAY given while it wound on still plays */
                    d.want = 0;
                d.at_start = 1;
            }
        }
        if (t->trick && d.wound && now - d.trick_t >= 1.0 / FPS) {
            inflight_t *f = &q[qt++ % 4096];
            memset(f, 0, sizeof(*f));
            f->at = now + DELIVERY_S;
            f->k = JUNK;
            f->cc = d.cc++;
            if (t->trick_dts == 1 ? d.trick_n == 0 : t->trick_dts == 2 && d.want == 1 && !d.zeroed) {
                d.dts = 0;
                d.zeroed = 1;
            }
            f->dts = d.dts += 3600;
            f->opens = d.trick_n++ % 6 == 0;
            d.trick_t = now;
        }
        while (qh < qt && q[qh % 4096].at <= now) {
            inflight_t *f = &q[qh++ % 4096];
            int k = f->k, dam = f->dam;
            if (f->lost) {
                pin_retry_lost(r, 1);
                continue;
            }
            {
                d.last_emit = now;
                pin_retry_unit_t u;
                memset(&u, 0, sizeof(u));
                u.fps = FPS;
                u.meta = &k;
                u.meta_len = sizeof(k);
                if (!t->hdv) {
                    make_dv(frame, k, dam && !t->sound);
                    if (t->sound) {
                        static const int none[2];
                        put_sound(frame, k, t->sound, f->slow ? t->late : none, dam);
                        u.sound = f->slow ? PIN_RETRY_SOUND_LATE : PIN_RETRY_SOUND_TAPE;
                    }
                    if (f->sta14)
                        all_sta14(frame);
                    if (f->drop) {
                        make_dv(frame, f->old, 0);
                        for (unsigned i = 0; i < NSEQ * 150; i++)
                            if (i % 150 >= 6 && (i % 150 - 6) % 16)
                                frame[i * 80 + 3] = 0x70;
                    }
                    u.data = frame;
                    u.len = FRAME_LEN;
                    u.key_valid = !(dam && t->notc[k]) && !(t->notc2[k] && t->reads[k] > 1);
                    u.key = tape_key(t, f->drop ? f->old : k);
                    u.key_valid &= f->drop != 2;
                    if (k == t->garble_at && t->garble_at && t->reads[k] <= 1)
                        u.key = KEY_BASE + 77777;
                    u.clock_valid = 1;
                    u.clock = 1000000 + k / 25 + (t->clock_jump_at && k >= t->clock_jump_at ? 3600 : 0);
                } else {
                    memset(frame, 0xFF, 188);
                    frame[0] = 0x47;
                    frame[1] = (uint8_t)(0x40 | (VPID >> 8));
                    frame[2] = (uint8_t)(VPID & 0xFF);
                    frame[3] = (uint8_t)(0x10 | (f->cc & 15));
                    frame[4] = dam ? 0xEE : 0x00;
                    u.hdv = 1;
                    u.data = frame;
                    u.len = 188;
                    u.picture = 1;
                    u.opens_gop = k % GOP == 0;
                    u.damaged = dam;
                    u.key_valid = u.opens_gop && !(dam && k != JUNK && t->notc[k]);
                    u.key = DTS_BASE + (int64_t)k * 3600;
                    u.dts_valid = !(dam && k != JUNK && t->notc[k]);
                    u.dts = DTS_BASE + (int64_t)k * 3600;
                    if (k == JUNK) {
                        u.opens_gop = u.key_valid = f->opens;
                        u.dts_valid = 1;
                        u.key = u.dts = f->dts;
                    }
                }
                pin_retry_push(r, now, &u);
            }
        }
        d.hist[d.hn++ & 1023] = d.p;
        pin_retry_deck_t dk;
        memset(&dk, 0, sizeof(dk));
        dk.signal = now - d.last_emit < 1.0 && (d.state == 1 || d.state == 3);
        dk.can_send = 1;
        dk.at_start = d.at_start;
        dk.cmd_failed = failed;
        failed = 0;
        if (d.state != 2 || t->tc_wind || d.want != 2) {
            dk.tc_valid = 1;
            const int lag = (int)(t->tc_lag / dt);
            dk.tc_frames = tape_key(t, (int)floor(d.hist[(d.hn - 1 - (lag < d.hn ? lag : d.hn - 1)) & 1023]));
        }
        if (t->no_tc)
            dk.tc_valid = 0;
        dk.winding = t->says_winding && (d.state == 2 || d.state == 3) && now - d.moving_t > 1.0;
        if (t->early_state && d.want == 3 && now - d.rew_t > 0.5)
            dk.winding = 1;
        dk.slow = d.slow || now - d.fast_since < 1.5;
        dk.slow_now = d.slow && now - d.slow_t > DELIVERY_S + 0.2;
        if (cfg->slow)
            pin_retry_set_slow(r, 1, d.trial_left > 0 && (d.slow || d.slow_at > 0 || d.slow_wait), t->slow_rate);
        if (t->slow_tape)
            dk.slow = now - d.fast_since < 2.0;
        if (t->modes) {
            if (d.slow && speeds[d.mode] == 0 && d.mode_t > 3.0)
                speeds[d.mode] = t->mode_rate[d.mode];
            pin_retry_set_slow_modes(r, g_found, speeds);
        }
        pin_retry_action_t a = pin_retry_tick(r, now, &dk);
        {
            int m = pin_retry_slow_best(r);
            CHECK(m < 0 || (t->modes && m != g_found), "another mode than the one found");
            if (m >= 0)
                g_found = m;
        }
        if (a == PIN_RETRY_ACT_REW || a == PIN_RETRY_ACT_SEARCH) {
            d.slow = d.slow_wait = 0;
            d.slow_at = d.normal_at = 0;
            d.conceal = t->conceal;
        }
        if (a == PIN_RETRY_ACT_PLAY && (pin_retry_plays_slow(r) || t->slow_tape)) {
            /* PLAY first, slow play once pictures come; from slow play another one at once */
            int m = pin_retry_slow_mode(r);
            while (m >= 0 && t->mode_rate[m] < 0) {
                speeds[m] = -1;
                m = pin_retry_slow_refused(r);
            }
            d.next_mode = m >= 0 ? m : g_found >= 0 ? g_found : 0;
            if (d.state == 1 && !pin_retry_lead_in(r)) {
                d.slow_at = now + 0.1;
            } else {
                if (d.state == 1 && d.slow)
                    d.normal_at = now + 0.1;
                d.slow_wait = 1;
                d.played_t = now;
            }
        }
        if (a == PIN_RETRY_ACT_PLAY_ON) {
            CHECK(d.slow || d.slow_at > 0 || d.slow_wait, "back to normal speed only from slow play");
            if (t->slow_tape) {
                d.slow_at = now + 0.3;
                d.next_mode = g_found;
                d.fast_since = now;
            } else {
                d.slow_wait = 0;
                d.slow_at = 0;
                d.normal_at = now + 0.3;
            }
        } else if (a == PIN_RETRY_ACT_REW && t->ignore_rew) {
            failed = 1;
        } else if (a == PIN_RETRY_ACT_REW) {
            /* plays on for a moment, then winds */
            d.want = 2;
            d.switch_at = now + WIND_DELAY_S;
            d.rew_t = now;
            d.at_start = 0;
        } else if (a == PIN_RETRY_ACT_SEARCH) {
            int i = search_index(pin_retry_search_operand(r));
            CHECK(i >= 0, "a search operand of the table");
            if (t->search_rate <= 0 || i < t->search_from) {
                failed = 1;     /* NOT IMPLEMENTED */
            } else if (!t->search_ignored) {
                d.want = 3;
                d.switch_at = now + WIND_DELAY_S + t->search_delay_s;
                if (t->search_delay_s > 0 && !t->plays_on)
                    d.state = 0;    /* in transition: nothing comes */
                d.rew_t = now;
                d.at_start = 0;
            }
        } else if (a == PIN_RETRY_ACT_PLAY && d.state == 3 && t->ignore_search_play > 0) {
            t->ignore_search_play--;
            failed = 1;     /* not answered: searches on */
        } else if (a == PIN_RETRY_ACT_PLAY) {
            if (stop_t >= 0) {
                if (now - stop_t < g_stop_play_gap)
                    g_stop_play_gap = now - stop_t;
                stop_t = -1;
            }
            /* brakes at once (or after coast_s), the picture comes later */
            double coast = 0;
            if ((d.state == 2 || d.state == 3) && t->coast_s > 0) {
                coast = t->coast_s;
                d.brake_at = now + coast;
            } else if ((d.state == 2 || d.state == 3) && t->run_on > 0) {
                /* the pictures the engine sees are DELIVERY_S old */
                d.p -= FPS * (now - d.moving_t < 0.3 ? t->run_on_young : t->run_on);
                d.p = d.p < 0 ? 0 : d.p;
                d.state = 0;
            } else if (d.state == 2 || d.state == 3) {
                d.state = 0;
            }
            d.want = 1;
            d.switch_at = now + (d.state == 1 ? 0 : (t->play_delay_s > 0 ? t->play_delay_s : PLAY_DELAY_S) + coast);
            if (t->stuck_play > 0 && d.wound) {
                t->stuck_play--;
                d.switch_at = now + 60;
            }
            if (t->stale && d.state != 1) {
                inflight_t *f = &q[qt++ % 4096];
                f->at = d.switch_at;
                f->k = d.last_k;
                f->drop = 0;
                f->dam = 0;
                f->sta14 = 0;
                f->lost = 0;
                f->cc = d.cc;
                f->slow = d.slow;
            }
            d.cc = (d.cc * 7 + 5) & 15;   /* a new run starts anywhere */
        } else if (a == PIN_RETRY_ACT_STOP) {
            d.state = d.want = 0;
            g_stops++;
            stop_t = now;
        }
        {
            pin_retry_stats_t hs;
            pin_retry_get_stats(r, &hs);
            if (hs.phase == PIN_RETRY_IDLE && hs.held_s > g_idle_held)
                g_idle_held = hs.held_s;
        }
        if (t_end && now - t_end > 10 && !pin_retry_busy(r) && qh == qt) {
            pin_retry_stats_t ps;
            pin_retry_get_stats(r, &ps);
            if (ps.phase == PIN_RETRY_IDLE || now - t_end > 40)
                break;
        }
    }
    g_total_s = t_end;
    pin_retry_flush(r);
    pin_retry_log_totals(r);
    pin_retry_get_stats(r, st);
    pin_retry_get_learned(r, &g_learned);
    pin_retry_free(r);
    free(frame);
}

/* every frame once, in order; returns the damaged ones */
static int check_complete(const tape_t *t, const out_t *o, const char *what)
{
    int ok = o->n == t->n;
    for (int i = 0; ok && i < o->n; i++)
        if (o->idx[i] != i) ok = 0;
    if (!ok) {
        printf("FAIL %s: output not the tape in order (%d of %d units)\n", what, o->n, t->n);
        for (int i = 1; i < o->n; i++)
            if (o->idx[i] != o->idx[i - 1] + 1) {
                printf("  first break at %d: %d -> %d\n", i, o->idx[i - 1], o->idx[i]);
                break;
            }
        g_failures++;
    }
    int bad = 0;
    for (int i = 0; i < o->n; i++)
        bad += o->bad[i];
    return bad;
}

static void cfg_def(pin_retry_cfg_t *c)
{
    pin_retry_cfg_defaults(c);
}

static out_t g_out;

static void test_clean(void)
{
    tape_t *t = tape_new(400, 0);
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "clean") == 0, "clean tape: no damage");
    CHECK(st.rewinds == 0, "clean tape: no rewind");
    tape_free(t);
}

/* Damage in the first ignore_s seconds is kept as read, damage after it is retried. */
static void test_ignore_start(void)
{
    tape_t *t = tape_new(600, 0);
    for (int k = 60; k < 65; k++) t->trans[k] = 1;     /* 2.4 s: inside the ignored start */
    for (int k = 300; k < 305; k++) t->trans[k] = 1;   /* 12 s: after it */
    pin_retry_cfg_t c; cfg_def(&c);
    c.ignore_s = 5;
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    int bad = check_complete(t, &g_out, "ignore start");
    int early = 0;
    for (int i = 60; i < 65 && i < g_out.n; i++) early += g_out.bad[i];
    CHECK(bad == 5 && early == 5, "ignore start: the damage at the start is left as read");
    CHECK(st.sections == 1 && st.sections_fixed == 1 && st.rewinds == 1,
          "ignore start: only the later damage is retried");
    tape_free(t);

    /* the same tape without the setting: both spots retried */
    t = tape_new(600, 0);
    for (int k = 60; k < 65; k++) t->trans[k] = 1;
    for (int k = 300; k < 305; k++) t->trans[k] = 1;
    cfg_def(&c);
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "ignore start off") == 0 && st.sections == 2,
          "ignore start off: both spots retried");
    tape_free(t);
}

/* The end of a recording: partial frames after the last one, damaged, a few more on every read
 * of the end (the deck gets a little further into them). Each re-read past a section there
 * brought new damaged frames after it, which opened a new section with attempts of its own: the
 * end was retried over and over. */
static int check_with_junk(const tape_t *t, const out_t *o, const char *what)
{
    int ok = o->n >= t->n;
    for (int i = 0; ok && i < o->n; i++)
        if (i < t->n ? o->idx[i] != i : o->idx[i] <= o->idx[i - 1]) ok = 0;
    if (!ok) {
        printf("FAIL %s: output not the tape in order (%d units, tape %d)\n", what, o->n, t->n);
        g_failures++;
    }
    int bad = 0;
    for (int i = 0; i < o->n && i < t->n; i++)
        bad += o->bad[i];
    return bad;
}

static void test_end_junk(void)
{
    /* on (the API default): the end is kept as read, no section at all */
    tape_t *t = tape_new(600, 0);
    t->grow = 3;
    for (int k = 590; k < 600; k++) t->perm[k] = 1;    /* the last frames of the recording */
    for (int k = 300; k < 305; k++) t->trans[k] = 1;   /* real dirt in the middle */
    pin_retry_cfg_t c; cfg_def(&c);
    c.ignore_s = 5;
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_with_junk(t, &g_out, "end junk") == 10, "end junk: the end kept as read");
    CHECK(st.sections == 1 && st.sections_fixed == 1 && st.rewinds == 1,
          "end junk: only the dirt in the middle is retried");
    tape_free(t);

    /* off: the end is retried with its attempts, once */
    t = tape_new(600, 0);
    t->grow = 3;
    for (int k = 590; k < 600; k++) t->perm[k] = 1;
    cfg_def(&c);
    run(t, &c, &g_out, &st);
    check_with_junk(t, &g_out, "end junk, ignore off");
    CHECK(st.sections == 1, "end junk, ignore off: one section at the end, not a new one per read");
    CHECK(st.rewinds <= (uint64_t)c.attempts + 3, "end junk, ignore off: rewinds bounded by the attempts");
    tape_free(t);
}

/* A scene change (the timecode jumps, or only the DV recording clock): damage around it is kept
 * as read; damage away from it is retried; a single garbled timecode is no scene change. */
static void test_scene_change(void)
{
    pin_retry_cfg_t c; cfg_def(&c);
    c.ignore_s = 3;
    pin_retry_stats_t st;
    for (int pass = 0; pass < 2; pass++) {
        tape_t *t = tape_new(900, 0);
        if (pass == 0) {
            t->key_jump_at = 400;
            t->key_jump = 5000;
        } else {
            t->clock_jump_at = 400;
        }
        for (int k = 396; k < 403; k++) t->trans[k] = 1;   /* around the change */
        for (int k = 700; k < 704; k++) t->trans[k] = 1;   /* 12 s after it */
        run(t, &c, &g_out, &st);
        int bad = check_complete(t, &g_out, pass ? "scene change (clock)" : "scene change (timecode)");
        int near = 0;
        for (int i = 396; i < 403 && i < g_out.n; i++) near += g_out.bad[i];
        CHECK(bad == 7 && near == 7, "scene change: the damage around it is kept as read");
        CHECK(st.sections == 1 && st.sections_fixed == 1, "scene change: the damage after it is retried");
        tape_free(t);
    }

    /* a garbled timecode on one frame right before damage: not a scene change, the damage is
     * retried */
    tape_t *t = tape_new(900, 0);
    t->garble_at = 400;
    for (int k = 401; k < 405; k++) t->trans[k] = 1;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "garbled timecode") == 0 && st.sections == 1 &&
          st.sections_fixed == 1, "garbled timecode: no scene change, the damage mended");
    tape_free(t);
}

/* A deck with reverse search: the operands it refuses are tried once, the one it takes winds
 * back every time, its speed is learned, and REW is never sent. */
static void test_search(void)
{
    tape_t *t = tape_new(1500, 0);
    for (int k = 300; k < 305; k++) t->trans[k] = 1;
    for (int k = 700; k < 705; k++) t->trans[k] = 1;
    for (int k = 1100; k < 1104; k++) t->trans[k] = 2;
    t->search_rate = 8;
    t->search_from = 2;
    t->search_pics = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    g_learned_in = NULL;
    run(t, &c, &g_out, &st);
    printf("search: %llu sections, %llu winds (%llu searches), op %02x at %.1fx\n",
           (unsigned long long)st.sections, (unsigned long long)st.rewinds,
           (unsigned long long)st.searches, st.search_op, st.search_rate);
    CHECK(check_complete(t, &g_out, "search") == 0, "search: every spot mended");
    CHECK(st.sections == 3 && st.searches == st.rewinds && st.rewinds >= 4,
          "search: every wind back is a search");
    CHECK(st.search_op == pin_retry_search_op(2), "search: the operand the deck takes");
    CHECK(st.search_rate > 6 && st.search_rate < 10, "search: its speed learned");
    CHECK(g_learned.search_ok[0] < 0 && g_learned.search_ok[1] < 0 && g_learned.search_ok[2] > 0 &&
          g_learned.search_ok[3] == 0, "search: refused ones marked, the next ones not tried");
    tape_free(t);

    /* the next capture starts with what was learned: no refused operand is sent again */
    pin_retry_learned_t keep = g_learned;
    t = tape_new(800, 0);
    for (int k = 400; k < 405; k++) t->trans[k] = 1;
    t->search_rate = 8;
    t->search_from = 2;
    t->search_pics = 1;
    g_learned_in = &keep;
    run(t, &c, &g_out, &st);
    g_learned_in = NULL;
    CHECK(check_complete(t, &g_out, "search learned") == 0 && st.searches == 1 && st.rewinds == 1,
          "search learned: one search, straight away");
    tape_free(t);
}

/* PLAY during a search not answered (the deck searches on): STOP, then PLAY once the STOP was
 * answered and STOP_SETTLE_S (0.25 s) later, not straight after it */
static void test_search_play_unanswered(void)
{
    tape_t *t = tape_new(1200, 0);
    for (int k = 600; k < 604; k++) t->trans[k] = 1;
    t->search_rate = 8;
    t->search_from = 2;
    t->search_pics = 1;
    t->ignore_search_play = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    g_learned_in = NULL;
    run(t, &c, &g_out, &st);
    printf("search, PLAY unanswered: %d stop(s), PLAY %.2f s after the STOP\n", g_stops,
           g_stop_play_gap);
    CHECK(check_complete(t, &g_out, "search play unanswered") == 0, "PLAY unanswered: spot mended");
    CHECK(g_stops == 1, "PLAY unanswered: one STOP");
    CHECK(g_stop_play_gap >= 0.25 && g_stop_play_gap < 1.0, "PLAY unanswered: PLAY waits 0.25 s after the STOP");
    tape_free(t);
}

/* A deck that takes 3 s to go from play to searching back (the Canon ZR85): PLAY waits until it is
 * seen moving, so it does not land after the section and the preroll stays small. */
static void test_search_slow_start(void)
{
    tape_t *t = tape_new(2000, 0);
    for (int s = 0; s < 3; s++)
        for (int k = 400 + 500 * s; k < 403 + 500 * s; k++) t->trans[k] = 2;   /* two attempts each */
    t->search_rate = 7;
    t->search_pics = 1;
    t->search_delay_s = 3.0;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    g_learned_in = NULL;
    run(t, &c, &g_out, &st);
    printf("search slow start: %llu winds, preroll %.2f s, scatter %.2f s\n",
           (unsigned long long)st.rewinds, st.preroll_s, g_learned.search_spread_s[0]);
    CHECK(check_complete(t, &g_out, "search slow start") == 0, "search slow start: every spot mended");
    CHECK(st.rewinds == 6, "search slow start: no wind lands after the section");
    CHECK(g_learned.search_ok[0] > 0, "search slow start: the search is kept");
    CHECK(st.preroll_s < 4.0, "search slow start: the preroll stays small");
    tape_free(t);
}

/* The preroll is learned: generous at first, then about twice the landing scatter plus a second. */
static void test_preroll_learned(void)
{
    tape_t *t = tape_new(3200, 0);
    for (int s = 0; s < 6; s++)
        for (int k = 400 + 450 * s; k < 403 + 450 * s; k++) t->trans[k] = 1;
    t->search_rate = 8;
    t->search_from = 0;
    t->search_pics = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    g_learned_in = NULL;
    run(t, &c, &g_out, &st);
    printf("preroll learned: %llu winds, preroll %.2f s, scatter %.2f s\n",
           (unsigned long long)st.rewinds, st.preroll_s, g_learned.search_spread_s[0]);
    CHECK(check_complete(t, &g_out, "preroll learned") == 0, "preroll learned: every spot mended");
    CHECK(st.rewinds == 6, "preroll learned: one wind per spot");
    CHECK(g_learned.search_spread_s[0] > 0, "preroll learned: landing scatter measured");
    CHECK(st.preroll_s >= 1.0 && st.preroll_s < 3.0, "preroll learned: below the first guess");
    tape_free(t);

    /* REW: the first guess is wider */
    t = tape_new(800, 0);
    for (int k = 400; k < 403; k++) t->trans[k] = 1;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "preroll rew") == 0 && st.preroll_s == 6.0,
          "preroll learned: REW starts at 6 s");
    tape_free(t);

    /* a preroll set by hand is used as it is */
    t = tape_new(800, 0);
    for (int k = 400; k < 403; k++) t->trans[k] = 1;
    c.preroll_s = 4;
    run(t, &c, &g_out, &st);
    CHECK(st.preroll_s == 4.0, "preroll set: used as it is");
    tape_free(t);
}

/* A deck that searches on for a while after PLAY (5 s of tape): learned for the search (speed and
 * stop lead together), so after the first wind it lands where it should, a preroll before the
 * section, not 5 s further back. */
static void test_search_coast(void)
{
    tape_t *t = tape_new(2500, 0);
    for (int s = 0; s < 6; s++)
        for (int k = 0; k < 3; k++) t->trans[300 + s * 350 + k] = 1;
    t->search_rate = 10;
    t->search_pics = 1;
    t->coast_s = 0.5;    /* 5 s of tape */
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    int reads = 0;
    for (int k = 0; k < t->n; k++) reads += t->reads[k];
    double extra = (reads - t->n) / FPS;
    printf("search coast: %llu winds, lead %.2f s, %.1f s of tape read again\n",
           (unsigned long long)st.rewinds, g_learned.search_lead_s[0], extra);
    CHECK(check_complete(t, &g_out, "search coast") == 0 && st.rewinds == 6, "search coast: one wind per spot");
    /* landing right costs about 7 s per section (preroll, anchor, the spot, running past it);
     * 2 s more for a search is not left before it moved for 0.4 s;
     * 5 s more each when the coast were not learned */
    CHECK(extra < 65, "search coast: lands a preroll before the section");
    tape_free(t);
}

/* Search without pictures (as HDV, or a deck that sends none): the TIME CODE answers place it. */
static void test_search_no_pictures(void)
{
    tape_t *t = tape_new(1000, 0);
    for (int k = 500; k < 505; k++) t->trans[k] = 1;
    t->search_rate = 12;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "search no pictures") == 0 && st.searches >= 1 &&
          st.searches == st.rewinds, "search without pictures: mended by search");
    tape_free(t);

    t = tape_new(1200, 1);
    for (int k = 400; k < 410; k++) t->trans[k] = 1;
    t->search_rate = 12;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "hdv search") == 0 && st.searches >= 1 && g_out.cc_breaks == 0,
          "HDV search: GOPs replaced, continuity counters re-phased");
    tape_free(t);
}

/* A deck that accepts every search and plays on forward: each tried once, then REW. */
static void test_search_ignored(void)
{
    tape_t *t = tape_new(1500, 0);
    for (int k = 300; k < 305; k++) t->trans[k] = 1;
    for (int k = 900; k < 905; k++) t->trans[k] = 1;
    t->search_rate = 8;
    t->search_ignored = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    printf("search ignored: %llu winds, %llu searches\n", (unsigned long long)st.rewinds,
           (unsigned long long)st.searches);
    CHECK(check_complete(t, &g_out, "search ignored") == 0, "search ignored: mended by REW");
    CHECK(st.searches == PIN_RETRY_SEARCH_OPS && st.search_op == 0,
          "search ignored: each operand tried once, none kept");
    tape_free(t);
}

/* Winding set to REW: no search is sent, even to a deck that has one. */
static void test_search_off(void)
{
    tape_t *t = tape_new(800, 0);
    for (int k = 400; k < 405; k++) t->trans[k] = 1;
    t->search_rate = 8;
    pin_retry_cfg_t c; cfg_def(&c);
    c.wind = PIN_RETRY_WIND_REW;
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "search off") == 0 && st.searches == 0 && st.rewinds == 1,
          "wind = REW: REW only");
    tape_free(t);
}

static void test_cluster(void)
{
    /* the first spot is retried at once; the next one comes soon after: the join gap grows and
     * the third joins the second's section */
    tape_t *t = tape_new(900, 0);
    for (int k = 200; k < 203; k++) t->trans[k] = 1;
    for (int k = 240; k < 243; k++) t->trans[k] = 1;
    for (int k = 280; k < 282; k++) t->trans[k] = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "cluster") == 0, "cluster: mended");
    printf("cluster: %llu sections, %llu rewinds, join %.1f s\n", (unsigned long long)st.sections,
           (unsigned long long)st.rewinds, st.join_s);
    CHECK(st.sections == 2 && st.rewinds == 2, "cluster: first spot alone, the next two together");
    tape_free(t);
}

static void test_lone_spot_quick(void)
{
    /* one bad spot: re-read at once, a short section (the join gap starts at about a second) */
    tape_t *t = tape_new(900, 0);
    for (int k = 300; k < 302; k++) t->trans[k] = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "lone") == 0, "lone spot: mended");
    CHECK(st.rewinds == 1 && st.join_s <= 1.01, "lone spot: one rewind, short join gap");
    tape_free(t);
}

static void test_dense_then_sparse(void)
{
    /* a badly damaged minute (a spot every 2 s), then clean tape with two lone spots far apart:
     * the dense stretch takes far fewer rewinds than spots, and the join gap comes back down */
    tape_t *t = tape_new(25 * 180, 0);
    int spots = 0;
    for (int k = 500; k < 500 + 25 * 60; k += 50) { t->trans[k] = 1; spots++; }
    t->trans[25 * 110] = 1;
    t->trans[25 * 165] = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    c.mode = PIN_RETRY_MODE_SECTIONS;
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "dense") == 0, "dense then sparse: mended");
    printf("dense: %d spots, %llu sections, %llu rewinds, join at the end %.1f s\n", spots + 2,
           (unsigned long long)st.sections, (unsigned long long)st.rewinds, st.join_s);
    CHECK(st.rewinds < (uint64_t)spots / 2, "dense: many spots per rewind");
    CHECK(st.join_s <= 2.01, "sparse again: short join gap");
    tape_free(t);
}

static void test_whole_tape(void)
{
    /* WHOLE: one pass to the end, then a re-read from the first bad frame; a temporary file */
    tape_t *t = tape_new(25 * 60, 0);
    for (int k = 300; k < 303; k++) t->trans[k] = 1;
    for (int k = 800; k < 802; k++) t->trans[k] = 1;
    for (int k = 1300; k < 1301; k++) t->trans[k] = 2;
    pin_retry_cfg_t c; cfg_def(&c);
    c.mode = PIN_RETRY_MODE_WHOLE;
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "whole") == 0, "whole tape: mended");
    printf("whole: %llu sections, %llu rewinds, whole %d, spool failed %d\n",
           (unsigned long long)st.sections, (unsigned long long)st.rewinds, st.whole, st.spool_failed);
    CHECK(st.whole && !st.spool_failed, "whole tape: held in the temporary file");
    CHECK(st.sections == 1 && st.rewinds == 2, "whole tape: one section, a pass per attempt");
    tape_free(t);
}

static void test_file_storage(void)
{
    /* two attempts (reads 1 and 2 damaged) with the section kept in the temporary file: the same result as in RAM */
    tape_t *t = tape_new(900, 0);
    for (int k = 300; k < 306; k++) t->trans[k] = k < 303 ? 1 : 2;
    pin_retry_cfg_t c; cfg_def(&c);
    c.storage = PIN_RETRY_STORE_FILE;
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "file storage") == 0, "file storage: mended");
    CHECK(!st.spool_failed && st.rewinds == 2 && st.sections_fixed == 1, "file storage: works like RAM");
    tape_free(t);
}

static void test_auto_turns_whole(void)
{
    /* AUTO on a very poor tape: damage every second for minutes: it turns to the whole tape */
    tape_t *t = tape_new(25 * 130, 0);
    for (int k = 250; k < 25 * 110; k += 25) t->trans[k] = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    c.window_s = 10;
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "auto whole") == 0, "auto: mended");
    printf("auto: %llu sections, %llu rewinds, whole %d\n", (unsigned long long)st.sections,
           (unsigned long long)st.rewinds, st.whole);
    CHECK(st.whole, "auto: a very poor tape is done whole");
    tape_free(t);
}

/* AUTO: a bad stretch, then a lone bad frame every 40 s or so: not a very poor tape, the rest of it is not held (DV, Canon MV890
 * 2026-12-28: 24 minutes held for 27 bad frames). A bad stretch long enough for it ends with a long clean one. */
static void test_auto_stays_sections(void)
{
    tape_t *t = tape_new(25 * 700, 0);
    for (int k = 500; k < 25 * 160; k += 60) t->trans[k] = 1;
    for (int k = 25 * 195; k < 25 * 640; k += 25 * 38) t->trans[k] = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "auto sections") == 0, "auto, lone spots: mended");
    CHECK(!logged("holding the rest"), "auto, lone spots: section by section");
    tape_free(t);

    t = tape_new(25 * 450, 0);
    for (int k = 250; k < 25 * 110; k += 25) t->trans[k] = 1;
    t->trans[25 * 300] = 1;
    c.window_s = 10;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "auto whole, over") == 0, "auto, a bad stretch: mended");
    CHECK(logged("holding the rest") && logged("section by section again") && !st.whole, "auto: back to sections after it");
    tape_free(t);
}

/* Slow re-reads: damage that only slow play reads clean. The deck goes back to normal speed after the
 * section; frames it skips there are read once more, at normal speed. */
static void test_slow_reread(void)
{
    pin_retry_cfg_t c;
    pin_retry_stats_t st;
    for (int skip = 0; skip <= 3; skip += 3) {
        tape_t *t = tape_new(1000, 0);
        for (int k = 400; k < 405; k++) t->slow_only[k] = 1;
        t->slow_rate = 1.0 / 3;
        t->slow_skip = skip;
        cfg_def(&c);
        c.slow = 1;
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "slow re-read") == 0, "slow re-read: mended");
        CHECK(st.sections == 1 && st.sections_fixed == 1, "slow re-read: one section");
        CHECK(st.rewinds == 1, "slow re-read: one wind, frames the deck skips on its way back were read before");
        tape_free(t);
    }

    /* the same damage without it stays */
    tape_t *t = tape_new(1000, 0);
    for (int k = 400; k < 405; k++) t->slow_only[k] = 1;
    cfg_def(&c);
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "normal re-read") == 5 && st.sections_failed == 1, "normal re-read: not mended");
    tape_free(t);
}

/* A deck that slows the sound down sends it late: it is lined up by the undamaged sound around the damage, and
 * what cannot be is left as it was read. No frame comes out with sound that is not its own. */
static void test_slow_sound(void)
{
    pin_retry_cfg_t c;
    pin_retry_stats_t st;
    tape_t *t = tape_new(1000, 0);
    for (int k = 400; k < 405; k++) t->slow_only[k] = 1;
    t->slow_only[410] = 1;
    t->slow_rate = 0.5;
    t->sound = 1;
    t->late[0] = 2881;
    t->late[1] = 1921;
    cfg_def(&c);
    c.slow = 1;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "slow sound") == 0, "slow sound: mended");
    CHECK(g_sound_wrong == 0, "slow sound: every frame has its own sound");
    CHECK(st.sections == 1 && st.sections_fixed == 1, "slow sound: one section");
    CHECK(st.rewinds == 1, "slow sound: one re-read, no other for the seam");
    tape_free(t);

    /* silence tells no delay: but where the slow read is all silent it needs none */
    t = tape_new(1000, 0);
    for (int k = 400; k < 405; k++) t->slow_only[k] = 1;
    t->slow_rate = 0.5;
    t->sound = 2;
    t->late[0] = t->late[1] = 1921;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "slow silence") == 0 && g_sound_wrong == 0, "slow silence: mended");
    tape_free(t);

    /* later than any deck: not found, the first read's sound stays, and no more attempts are spent on it */
    t = tape_new(1000, 0);
    for (int k = 400; k < 405; k++) t->slow_only[k] = 1;
    t->slow_rate = 0.5;
    t->sound = 1;
    t->late[0] = t->late[1] = 30000;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "slow sound, no delay") == 5 && g_sound_wrong == 0,
          "slow sound, no delay: kept as first read");
    CHECK(st.rewinds == 1, "slow sound, no delay: one attempt");
    tape_free(t);

    /* the search for the slow mode plays on past the section: that tape has late sound only */
    t = tape_new(1500, 0);
    for (int k = 400; k < 405; k++) t->slow_only[k] = 1;
    t->slow_rate = 0.5;
    t->sound = 1;
    t->late[0] = 2881;
    t->late[1] = 1921;
    t->trial_s = 30;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "slow sound, trial") == 0 && g_sound_wrong == 0, "slow sound, trial: mended");
    tape_free(t);
}

/* The slow mode is looked for in the first slow re-read: it plays on past the section until it is found, and
 * the damage left by it gets one attempt more than set. */
static void test_slow_trial(void)
{
    pin_retry_cfg_t c;
    pin_retry_stats_t st;
    tape_t *t = tape_new(1500, 0);
    for (int k = 400; k < 405; k++) t->slow_only[k] = 1;
    for (int k = 1100; k < 1105; k++) t->slow_only[k] = 1;
    t->slow_rate = 1.0 / 3;
    t->trial_s = 60;        /* 20 s of tape: well past the section */
    cfg_def(&c);
    c.slow = 1;
    c.attempts = 1;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "slow trial") == 0, "slow trial: all mended, the tape after the section too");
    CHECK(st.sections == 2 && st.sections_fixed == 2, "slow trial: two sections");
    CHECK(st.rewinds == 3, "slow trial: one attempt more, in the first section only");
    tape_free(t);
}

static tape_t *mode_tape(int n)
{
    static const double rate[PIN_RETRY_SLOW_MODES] = { 0.33, 0.33, 0.33, 0.1, 0.1, 0.1, 0.1 };
    tape_t *t = tape_new(n, 0);
    t->modes = 1;
    memcpy(t->mode_rate, rate, sizeof(rate));
    t->slow_rate = rate[0];
    return t;
}

/* A section the slow mode found does not mend is read in the others, whatever number of attempts is set; the one that
 * did it is the first for the next section. */
static void test_slow_modes(void)
{
    pin_retry_cfg_t c;
    pin_retry_stats_t st;
    cfg_def(&c);
    c.slow = 1;
    c.attempts = 1;
    for (int sound = 0; sound < 2; sound++) {
        tape_t *t = mode_tape(3000);
        t->mode_known = 1;
        t->sound = sound;
        t->late[0] = 2881;
        t->late[1] = 1921;
        for (int k = 0; k < 5; k++) {
            t->slow_only[500 + k] = 1;
            t->needs[1500 + k] = t->needs[2400 + k] = 3;
        }
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "slow modes") == 0 && g_sound_wrong == 0, "slow modes: all mended");
        CHECK(st.sections == 3 && st.sections_fixed == 3, "slow modes: three sections");
        CHECK(st.rewinds == 4, "slow modes: the second section in two modes, the third at once in the better one");
        CHECK(g_found == 3, "slow modes: the better one is kept");
        if (!sound) {
            CHECK(logged("section 2 attempt 1/") && logged("(slow-fwd-1): 0 mended, 5 bad left; damaged blocks: video") &&
                  logged("(slow-fwd-4): 5 mended, 0 bad left"), "slow modes, log: each attempt with its mode");
            CHECK(logged("section 2: all mended after 2 attempt(s), 0 of 5 bad left") && logged("; 2 wind(s) back, "),
                  "slow modes, log: the section");
            CHECK(logged("in all: 3 section(s): 3 mended, 0 partly, 0 unchanged; 15 bad frame(s) at first, 0 left; mended by "
                         "attempt 1: 10, 2: 5, 3: 0, later: 0"), "slow modes, log: the totals");
            CHECK(logged("in all: slow-fwd-1: 2 re-read(s)") && logged("in all: slow-fwd-4: 2 re-read(s)") &&
                  !logged("in all: normal speed"), "slow modes, log: by mode");
        }
        CHECK(logged("back at the tape's speed"), "slow modes, log: the way back to normal speed");
        tape_free(t);
    }

    /* a crease: every mode once, later only one of each speed; none is better */
    tape_t *t = mode_tape(2500);
    for (int k = 0; k < 5; k++) t->perm[500 + k] = t->perm[1500 + k] = 1;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "slow modes, crease") == 10, "slow modes, crease: stays");
    CHECK(st.sections_failed == 2 && st.rewinds == 3 + 3, "slow modes, crease: each speed once, then one again");
    CHECK(g_found == 0, "slow modes, crease: the mode found stays");
    CHECK(logged("nothing mended") && logged("still bad: 01:00:20:00-01:00:20:04 (5)"), "slow modes, crease, log: where");
    tape_free(t);

    /* refused ones cost no wind */
    t = mode_tape(1500);
    t->mode_rate[1] = t->mode_rate[2] = -1;
    for (int k = 0; k < 5; k++) t->needs[500 + k] = 3;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "slow modes, refused") == 0 && st.rewinds == 2 && g_found == 3, "slow modes, refused");
    tape_free(t);

    /* the whole tape plays slowly: the same, and it plays on in the mode found, or in the better one */
    c.slow = 0;
    for (int perm = 0; perm < 2; perm++) {
        t = mode_tape(1500);
        t->mode_known = t->slow_tape = 1;
        t->slow_skip = 2;
        for (int k = 0; k < 5; k++) {
            t->perm[500 + k] = perm;
            t->needs[500 + k] = t->needs[1000 + k] = 3;
        }
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "slow modes, whole tape") == (perm ? 5 : 0), "slow modes, whole tape: complete");
        CHECK(g_found == 3, "slow modes, whole tape: the better one is kept");
        tape_free(t);
    }
}

/* The deck sends a few frames of STA 14 only as it leaves PLAY for a wind and as it changes its speed (Canon MV890): none
 * of them may stay in the file. A camera that re-encodes everything sends nothing else: no damage. */
static void test_deck_concealed(void)
{
    pin_retry_cfg_t c;
    pin_retry_stats_t st;
    for (int kind = 0; kind < 6; kind++) {
        cfg_def(&c);
        c.slow = kind > 0;
        c.attempts = kind == 0 ? 2 : 1;
        tape_t *t = kind < 2 ? tape_new(2500, 0) : mode_tape(2500);
        t->slow_rate = 1.0 / 3;
        t->conceal = 4;
        t->conceal_play = 30;
        t->slow_skip = kind == 3 ? 2 : 0;
        t->search_rate = 12;
        t->search_pics = 1;
        for (int k = 0; k < 5; k++) {
            if (kind == 0)
                t->trans[500 + k] = t->trans[1500 + k] = 1;
            else if (kind == 5)
                t->perm[500 + k] = 1;
            else
                (kind == 4 ? t->needs : t->slow_only)[500 + k] = kind == 4 ? 3 : 1;
        }
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "deck concealed") == (kind == 5 ? 5 : 0), "deck concealed: the damage");
        CHECK(g_sta14 == 0, "deck concealed: none of its frames is in the file");
        printf("deck concealed %d: %d such frames, %llu winds\n", kind, g_sta14, (unsigned long long)st.rewinds);
        CHECK(st.sections <= 2, "deck concealed: they make no sections");
        tape_free(t);
    }

    for (int ignore = 0; ignore < 2; ignore++) {
        cfg_def(&c);
        c.ignore_s = ignore ? 5 : 0;
        tape_t *t = tape_new(1000, 0);
        t->reenc = 1;
        t->conceal_play = 30;
        for (int k = 0; k < 5; k++) t->trans[500 + k] = 1;
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "re-encoding camera") == 0 && st.sections == 1 && st.rewinds == 1,
              "re-encoding camera: only the damage is re-read");
        tape_free(t);
    }
}

/* The way to the section is played at normal speed, slow play begins 2 s before it; a deck whose modes all have one speed
 * needs no more than one wind to find that out. */
static void test_slow_lead(void)
{
    pin_retry_cfg_t c;
    pin_retry_stats_t st;
    cfg_def(&c);
    c.slow = 1;
    c.attempts = 1;
    c.preroll_s = 12;
    tape_t *t = mode_tape(2500);
    for (int k = 0; k < PIN_RETRY_SLOW_MODES; k++) t->mode_rate[k] = 0.34;
    for (int k = 0; k < 5; k++) t->perm[1000 + k] = 1;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "one speed") == 5 && st.rewinds == 2, "one speed: twice, not seven times");
    CHECK(logged("no other speed left"), "one speed: said so");
    tape_free(t);

    t = tape_new(2500, 0);
    t->slow_rate = 0.1;
    for (int k = 0; k < 5; k++) t->slow_only[1000 + k] = 1;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "lead-in") == 0 && st.rewinds == 1, "lead-in: mended");
    const char *p = strstr(g_log, "finding it ");
    double s = p ? atof(p + 11) : 0;
    printf("lead-in: %.1f s to the section, 12 s of tape at 1/10\n", s);
    CHECK(s > 15 && s < 40, "lead-in: most of it at normal speed");
    tape_free(t);
}

/* How far the tape moves with a command is learned: a search that runs on for 6 s of tape after PLAY, but for 1 s if it had
 * only just begun (Canon MV890); a deck that takes long to change its speed. */
/* Dropouts in which the deck repeats old timecodes and pictures, and sends more or fewer frames than the tape has there: the
 * frames get the timecodes they must have, so that the re-read's go where they belong, and none is too many. */
static void test_dropout(void)
{
    static const int came[] = { 48, 42, 38, 63, 28 };     /* the last two: DVCAM tape at DV speed, DV tape at DVCAM speed */
    pin_retry_cfg_t c;
    pin_retry_stats_t st;
    for (int slow = 0; slow < 2; slow++)
        for (int kind = 0; kind < 4; kind++)
            for (int k = 0; k < 5; k++) {
                cfg_def(&c);
                c.slow = slow;
                c.attempts = 1;
                tape_t *t = tape_new(2600, 0);
                t->slow_rate = 1.0 / 3;
                t->search_rate = 8;
                t->search_pics = 1;
                t->drop_len = 42;
                t->drop_n = came[k];
                t->drop_kind = kind;
                t->drop_at[0] = 600;
                t->drop_at[1] = slow ? 1000 : 0;
                t->drop_at[2] = 2000;
                if (!slow)  /* read well the second time */
                    t->drop_once = 1;
                run(t, &c, &g_out, &st);
                char what[64];
                snprintf(what, sizeof(what), "dropout, kind %d, %d frames for 42%s", kind, came[k], slow ? ", slow" : "");
                int bad = check_complete(t, &g_out, what);
                printf("%s: %d bad, %llu section(s), %llu wind(s)\n", what, bad, (unsigned long long)st.sections,
                       (unsigned long long)st.rewinds);
                CHECK(bad == 0, what);
                CHECK(st.rewinds == st.sections, "dropout: one re-read each");
                CHECK(logged("timecodes in a dropout"), "dropout: said so");
                tape_free(t);
            }
    /* more or fewer frames than any tape speed explains */
    for (int k = 0; k < 2; k++) {
        cfg_def(&c);
        tape_t *t = tape_new(1500, 0);
        t->drop_len = 42;
        t->drop_n = k ? 20 : 76;
        t->drop_kind = 3;
        t->drop_at[0] = 600;
        run(t, &c, &g_out, &st);
        CHECK(logged("left as read") && !logged("put right"), "dropout with too many or too few frames: left alone");
        tape_free(t);
    }
    /* a recording begins in the dropout: its timecodes are not as far apart as the time that passed */
    cfg_def(&c);
    c.ignore_s = 0;
    tape_t *t = tape_new(1500, 0);
    t->drop_len = 42;
    t->drop_n = 48;
    t->drop_at[0] = 600;
    t->key_jump_at = 620;
    t->key_jump = 5000;
    run(t, &c, &g_out, &st);
    CHECK(logged("left as read") && !logged("put right"), "dropout with a new recording in it: left alone");
    tape_free(t);
}

static void test_moves(void)
{
    pin_retry_cfg_t c;
    pin_retry_stats_t st;
    cfg_def(&c);
    c.slow = 1;
    c.attempts = 1;
    for (int kind = 0; kind < 3; kind++) {
        tape_t *t = tape_new(6000, 0);
        t->slow_rate = 1.0 / 3;
        t->search_rate = 13;
        t->search_pics = 1;
        t->search_delay_s = kind == 1 ? 0.7 : 2.5;
        t->run_on = kind == 1 ? 4 : 6;
        t->run_on_young = 1;
        t->conceal = 4;
        t->conceal_play = 30;
        t->slow_delay_s = kind == 2 ? 3 : 0.8;
        t->slow_skip = 3;
        for (int s = 0; s < 8; s++)
            for (int k = 0; k < 3; k++) t->slow_only[600 + s * 650 + k] = 1;
        run(t, &c, &g_out, &st);
        printf("moves %d: %llu winds, runs on %.1f s, preroll %.1f s, slow play after %.1f s, back after %.1f s of tape\n", kind,
               (unsigned long long)st.rewinds, g_learned.search_coast_s[0], st.preroll_s, g_learned.slow_move_s,
               g_learned.back_move_s);
        CHECK(check_complete(t, &g_out, "moves") == 0, "moves: all mended");
        CHECK(st.rewinds == 8 + (kind == 2), "moves: one wind per spot, one more to learn that slow play begins late");
        CHECK(g_sta14 == 0, "moves: none of the deck's frames in the file");
        CHECK(fabs(g_learned.search_coast_s[0] - t->run_on - DELIVERY_S * t->search_rate) < 1, "moves: how far the search runs on");
        CHECK(fabs(g_learned.slow_move_s - t->slow_delay_s) < 0.8, "moves: how far the tape goes until slow play");
        CHECK(st.preroll_s < 6 + t->slow_delay_s, "moves: the preroll stays small");
        const pin_retry_learned_t keep = g_learned;
        g_learned_in = &keep;
        run(t, &c, &g_out, &st);
        g_learned_in = NULL;
        CHECK(st.rewinds == 8 && check_complete(t, &g_out, "moves, known") == 0, "moves: known the next time");
        tape_free(t);
    }
}

static void test_apart(void)
{
    tape_t *t = tape_new(2000, 0);
    for (int k = 200; k < 203; k++) t->trans[k] = 1;
    for (int k = 1200; k < 1203; k++) t->trans[k] = 1;  /* 40 s later: separate */
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "apart") == 0, "apart: mended");
    CHECK(st.sections == 2 && st.sections_fixed == 2, "apart: two sections");
    tape_free(t);
}

static void test_permanent(void)
{
    tape_t *t = tape_new(700, 0);
    for (int k = 300; k < 304; k++) t->perm[k] = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    int bad = check_complete(t, &g_out, "permanent");
    CHECK(bad == 4, "crease: the damage stays");
    CHECK(st.sections_failed == 1, "crease: counted as failed");
    CHECK(st.rewinds == PIN_RETRY_ATTEMPTS_DEFAULT, "crease: every attempt used while damage is left");
    tape_free(t);
}

static void test_attempt_limit(void)
{
    tape_t *t = tape_new(700, 0);
    for (int k = 300; k < 306; k++) t->trans[k] = k - 299;   /* 1..6 reads to come clean */
    pin_retry_cfg_t c; cfg_def(&c);
    c.attempts = 2;
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    int bad = check_complete(t, &g_out, "attempt limit");
    CHECK(bad == 4, "attempt limit: what three reads could not mend stays");
    CHECK(st.rewinds == 2 && st.sections_partly == 1, "attempt limit: stops after 2 attempts");
    tape_free(t);
}

static void test_lost(void)
{
    tape_t *t = tape_new(600, 0);
    t->lost1[250] = 1;
    t->lost1[251] = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "lost") == 0, "lost frames: filled in by the re-read");
    CHECK(st.sections_fixed == 1, "lost frames: fixed");
    tape_free(t);
}

static void test_no_timecode(void)
{
    tape_t *t = tape_new(800, 0);
    for (int k = 400; k < 404; k++) { t->trans[k] = 1; t->notc[k] = 1; }
    t->tc_wind = 0;
    t->rate = 20;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "no tc") == 0, "no timecode while winding: mended");
    CHECK(st.rew_rate > 10, "no timecode while winding: the wind speed was learned");
    tape_free(t);
}

/* The re-read's timecode is unreadable from before the section to past the damage (both reads
 * damaged there): the first unit that lines up is after the first bad frame, though the deck
 * played from before the section. That is no "too late" landing: one wind per attempt, not
 * MAX_RESEEKS + 1 (each wind landing the same way). */
static void test_reread_no_timecode(void)
{
    tape_t *t = tape_new(900, 0);
    for (int k = 400; k < 425; k++) t->perm[k] = 1;
    for (int k = 360; k < 410; k++) t->notc2[k] = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    c.attempts = 2;
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    int bad = check_complete(t, &g_out, "re-read no tc");
    CHECK(bad == 25, "re-read without timecode: the damage stays");
    CHECK(st.rewinds == 2, "re-read without timecode: one wind per attempt");
    CHECK(st.sections_failed == 1, "re-read without timecode: given up after 2 attempts");
    tape_free(t);
}

static void test_slow_deck(void)
{
    /* winds slower than the first guess: lands too late, winds again */
    tape_t *t = tape_new(1500, 0);
    for (int k = 500; k < 700; k += 20) t->trans[k] = 1;
    t->tc_wind = 0;
    t->rate = 2;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "slow deck") == 0, "slow deck: mended");
    printf("slow deck: %llu rewinds, speed %.1f\n", (unsigned long long)st.rewinds, st.rew_rate);
    CHECK(st.rew_rate < 4, "slow deck: the slow wind speed was learned");
    tape_free(t);
}

static void test_stale_frame(void)
{
    /* the deck sends the frame it showed last once more as PLAY starts: no extra wind for it */
    tape_t *t = tape_new(1200, 0);
    for (int k = 400; k < 404; k++) t->trans[k] = 1;
    for (int k = 900; k < 902; k++) t->trans[k] = 1;
    t->stale = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "stale") == 0, "stale frame after PLAY: mended");
    CHECK(st.rewinds == 2, "stale frame after PLAY: one wind per section");
    tape_free(t);
}

static void test_hdv_stale(void)
{
    /* HDV: a stale picture after PLAY, the deck playing on after REW: GOPs stay whole */
    tape_t *t = tape_new(1500, 1);
    for (int k = 400; k < 404; k++) t->trans[k] = 1;
    for (int k = 1000; k < 1003; k++) t->trans[k] = 2;
    t->stale = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "hdv stale") == 0, "HDV stale picture: mended, every picture once");
    CHECK(g_out.cc_breaks == 0, "HDV stale picture: continuity counters");
    tape_free(t);
}

static void test_end_of_tape(void)
{
    tape_t *t = tape_new(500, 0);
    for (int k = 494; k < 500; k++) t->trans[k] = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "end of tape") == 0, "damage at the end: mended");
    tape_free(t);
}

static void test_window(void)
{
    /* damage every 2 s for 72 s: more than the 30 s window holds */
    tape_t *t = tape_new(2600, 0);
    for (int k = 300; k < 2100; k += 50) t->trans[k] = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    c.window_s = 30;
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "window") == 0, "window: mended");
    CHECK(st.sections >= 3, "window: split into window-sized sections");
    tape_free(t);
}

static void test_uncorrected_mode(void)
{
    tape_t *t = tape_new(600, 0);
    for (int k = 200; k < 205; k++) t->trans[k] = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    c.trigger = PIN_RETRY_TRIGGER_UNCORRECTED;
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "uncorrected") == 0, "STA 7 is uncorrected: retried");
    CHECK(st.rewinds == 1, "uncorrected: one rewind");
    tape_free(t);
}

static void test_hdv(void)
{
    tape_t *t = tape_new(1200, 1);
    for (int k = 400; k < 410; k++) t->trans[k] = 1;
    t->lost1[700] = 0;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "hdv") == 0, "HDV: damaged GOPs replaced");
    CHECK(st.sections_fixed == 1, "HDV: fixed");
    CHECK(g_out.cc_breaks == 0, "HDV: continuity counters re-phased at the seams");
    tape_free(t);
}

static void test_hdv_permanent(void)
{
    tape_t *t = tape_new(1200, 1);
    for (int k = 400; k < 403; k++) t->perm[k] = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "hdv permanent") == 3, "HDV crease: stays");
    CHECK(g_out.cc_breaks == 0, "HDV crease: continuity counters re-phased");
    tape_free(t);
}

static void test_block_map(void)
{
    uint8_t *f = malloc(FRAME_LEN), *g = malloc(FRAME_LEN);
    uint8_t map[NSEQ * 150];
    make_dv(f, 5, 0);
    CHECK(dv_error_block_map(f, FRAME_LEN, NULL, 1, map) == DV_BLOCK_GOOD, "clean frame grades good");
    make_dv(g, 5, 1);
    CHECK(dv_error_block_map(g, FRAME_LEN, NULL, 1, map) == DV_BLOCK_ERROR, "STA 7 grades error");
    /* copied audio: a block equal to another of the frame */
    make_dv(f, 5, 0);
    memcpy(f + 22 * 80 + 8, f + 6 * 80 + 8, 72);
    CHECK(dv_error_block_map(f, FRAME_LEN, NULL, 1, map) == DV_BLOCK_SUSPECT, "copied audio is suspect");
    CHECK(map[6] == DV_BLOCK_SUSPECT && map[22] == DV_BLOCK_SUSPECT, "both copies suspect");
    /* re-encoding camera: every video block STA 14; only those equal to the previous frame count */
    make_dv(f, 5, 0);
    make_dv(g, 6, 0);
    CHECK(dv_error_sta14_pct(f, FRAME_LEN) == 0, "not re-encoded");
    all_sta14(f);
    all_sta14(g);
    CHECK(dv_error_sta14_pct(f, FRAME_LEN) == 100, "re-encoded");
    memcpy(g + 7 * 80 + 4, f + 7 * 80 + 4, 76);   /* one block stuck from the previous frame */
    CHECK(dv_error_block_map(g, FRAME_LEN, f, 1, map) == DV_BLOCK_CONCEALED, "re-encoded: stuck block concealed");
    CHECK(map[7] == DV_BLOCK_CONCEALED && map[8] == DV_BLOCK_GOOD, "re-encoded: new picture data good");
    CHECK(dv_error_block_map(g, FRAME_LEN, f, 0, map) == DV_BLOCK_CONCEALED && map[8] == DV_BLOCK_CONCEALED,
          "a deck that does not re-encode: concealed");
    free(f);
    free(g);
}

static void test_cc_fix(void)
{
    pin_retry_cc_fix_t f;
    pin_retry_cc_fix_init(&f);
    uint8_t p[188];
    memset(p, 0xFF, sizeof(p));
    p[0] = 0x47; p[1] = 0x48; p[2] = 0x10;
    int out[6];
    int in[6] = {4, 5, 6, 11, 12, 13};
    unsigned rd[6] = {0, 0, 0, 1, 1, 1};
    for (int i = 0; i < 6; i++) {
        p[3] = (uint8_t)(0x10 | in[i]);
        pin_retry_cc_fix_apply(&f, p, 1, rd[i]);
        out[i] = p[3] & 15;
    }
    CHECK(out[0] == 4 && out[2] == 6 && out[3] == 7 && out[5] == 9, "CC continues across the seam");
}

static void test_rew_refused(void)
{
    tape_t *t = tape_new(900, 0);
    for (int k = 300; k < 304; k++) t->trans[k] = 1;
    t->ignore_rew = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "rew refused") == 4, "REW refused: nothing lost, damage kept");
    CHECK(st.sections_failed == 1, "REW refused: section given up");
    tape_free(t);
}

static void test_hdv_lost_gop(void)
{
    tape_t *t = tape_new(1200, 1);
    for (int k = 600; k < 612; k++) t->lost1[k] = 1;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "hdv lost gop") == 0, "HDV: a GOP lost in transit is read again");
    CHECK(g_out.cc_breaks == 0, "HDV lost GOP: continuity counters re-phased");
    tape_free(t);
}

/* A deck that sends search pictures while it winds back an HDV tape, their DTS running on from the last picture played as if
 * the tape went on (Sony HDR-HC1E, 2026-12-28: they were taken for the tape after the section, went into the file, every
 * landing looked too late, and after that nothing was let go any more until the capture ended). */
static void test_hdv_trick_play(void)
{
    static const struct { double search, run_on, coast; int tc_wind, no_tc, state; } D[] = {
        { 12, 0, 0, 1, 0, 0 }, { 9, 18, 0, 1, 0, 0 }, { 0, 0, 0, 1, 0, 0 }, { 5, 2, 0, 1, 0, 1 },
        { 0, 6, 0, 1, 0, 0 }, { 20, 0, 1, 1, 0, 0 },
        { 0, 0, 0, 0, 0, 1 }, { 0, 4, 0, 0, 0, 0 },         /* no TIME CODE while it rewinds */
        { 12, 0, 0, 0, 1, 1 }, { 0, 0, 1, 0, 1, 1 },        /* none at all, TRANSPORT STATE only */
    };
    char what[96];
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    for (unsigned i = 0; i < sizeof(D) / sizeof(D[0]); i++) {
        tape_t *t = tape_new(3600, 1);
        for (int k = 1400; k < 1412; k++) t->trans[k] = 1;
        for (int k = 2400; k < 2403; k++) t->perm[k] = 1;
        t->trick = 1;
        t->search_rate = D[i].search;
        t->run_on = t->run_on_young = D[i].run_on;
        t->coast_s = D[i].coast;
        t->tc_wind = D[i].tc_wind;
        t->no_tc = D[i].no_tc;
        t->says_winding = D[i].state;
        run(t, &c, &g_out, &st);
        snprintf(what, sizeof(what), "hdv search pictures, deck %u", i);
        CHECK(check_complete(t, &g_out, what) == 3, "HDV search pictures: only the crease is left");
        CHECK(st.sections_fixed == 1 && st.sections == 2, "HDV search pictures: the dirt is mended");
        CHECK(g_out.cc_breaks == 0, "HDV search pictures: continuity counters");
        CHECK(D[i].no_tc || !D[i].tc_wind || !logged("landed past the section"), "HDV search pictures: not taken for a landing");
        CHECK(g_idle_held < 3, "HDV search pictures: nothing is held once a section is done");
        tape_free(t);
    }
    /* the deck takes PLAY but goes on showing search pictures for a minute: wound again, and nothing is written twice */
    tape_t *t = tape_new(4000, 1);
    for (int k = 1400; k < 1412; k++) t->trans[k] = 1;
    t->trick = 1;
    t->search_rate = 12;
    t->stuck_play = 1;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "hdv stuck") == 0, "HDV, a PLAY that does nothing: mended");
    CHECK(g_idle_held < 3, "HDV, a PLAY that does nothing: nothing is held after it");
    tape_free(t);
}

static double pick(unsigned *seed, double a, double b)
{
    *seed = *seed * 1103515245u + 12345u;
    return a + (b - a) * ((*seed >> 8 & 0xffff) / 65536.0);
}

/* Decks of all kinds, by chance: how fast they wind, how long they take for it, how far they run on, what they say meanwhile
 * and how late, what their search pictures' clock does. Whatever the deck, no picture of the tape is missing. A deck that answers
 * TIME CODE: every picture once, in order. (Left, 2026-12-28, of 4000 decks: 13 get some tape twice, 1 in 40 some dirt not
 * mended.) */
static void test_hdv_any_deck(int from, int n, int verbose)
{
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_stats_t st;
    unsigned long long winds = 0, sections = 0;
    double over = 0;
    int worst = 0, unmended = 0;
    for (int i = from; i < from + n; i++) {
        unsigned seed = 77u + (unsigned)i * 7919u;
        tape_t *t = tape_new(3600, 1);
        for (int j = 0; j < 4; j++) {
            const int at = 900 + 600 * j + (int)pick(&seed, 0, 150);
            for (int k = at; k < at + 5; k++) t->trans[k] = 1;
        }
        t->trick = pick(&seed, 0, 1) < 0.8;
        t->trick_dts = (int)pick(&seed, 0, 3);
        t->search_rate = pick(&seed, 0, 1) < 0.8 ? pick(&seed, 3, 25) : 0;
        t->rate = pick(&seed, 8, 40);
        t->search_delay_s = pick(&seed, 0, 1) < 0.5 ? pick(&seed, 0, 3) : 0;
        t->early_state = pick(&seed, 0, 1) < 0.5;
        t->says_winding = pick(&seed, 0, 1) < 0.7;
        t->tc_lag = pick(&seed, 0, 1) < 0.5 ? pick(&seed, 0, 3) : 0;
        t->no_tc = pick(&seed, 0, 1) < 0.15;
        t->tc_wind = pick(&seed, 0, 1) < 0.7;
        t->run_on = pick(&seed, 0, 1) < 0.5 ? pick(&seed, 0, 9) : 0;
        t->run_on_young = t->run_on / 4;
        t->play_delay_s = pick(&seed, 0.3, 5);
        t->plays_on = pick(&seed, 0, 1) < 0.5;
        run(t, &c, &g_out, &st);
        char what[200];
        snprintf(what, sizeof(what), "deck %d: search %.0fx rew %.0fx delay %.1f early %d state %d tc lag %.1f no_tc %d tc_wind %d "
                 "run on %.1f play %.1f trick %d/%d plays on %d", i, t->search_rate, t->rate, t->search_delay_s, t->early_state,
                 t->says_winding, t->tc_lag, t->no_tc, t->tc_wind, t->run_on, t->play_delay_s, t->trick, t->trick_dts, t->plays_on);
        static unsigned char seen[4096];
        memset(seen, 0, sizeof(seen));
        int missing = t->n, bad = 0;
        for (int k = 0; k < g_out.n; k++) {
            bad += g_out.bad[k];
            if (g_out.idx[k] < t->n && !seen[g_out.idx[k]]) {
                seen[g_out.idx[k]] = 1;
                missing--;
            }
        }
        if (missing)
            printf("FAIL %s: %d picture(s) of the tape missing\n", what, missing);
        CHECK(!missing, "any deck: nothing of the tape is lost");
        if (!t->no_tc || verbose)
            check_complete(t, &g_out, what);
        const int extra = (int)(st.rewinds - st.sections);
        if (bad || (verbose && extra > 1))
            printf("%s%s: %d bad, %llu sections, %llu winds, %.0f s\n", bad ? "left: " : "", what, bad,
                   (unsigned long long)st.sections, (unsigned long long)st.rewinds, g_total_s);
        unmended += bad != 0;
        CHECK(g_idle_held < 3, "any deck: nothing is held once a section is done");
        winds += st.rewinds;
        sections += st.sections;
        over += g_total_s - t->n / FPS;
        worst = extra > worst ? extra : worst;
        tape_free(t);
    }
    printf("any deck: %d decks, %llu sections, %llu winds, at most %d more than sections, %.1f s a section\n", n, sections, winds,
           worst, over / (double)sections);
    CHECK(unmended * 20 <= n, "any deck: the dirt is mended on nearly all");
}

/* The release budget (writer queue room): nothing beyond it goes, and a budgeted flush lets
 * everything go in order, a piece per call. */
static void test_budget(void)
{
    memset(&g_out, 0, sizeof(g_out));
    g_out.last_cc = -1;
    pin_retry_cfg_t c; cfg_def(&c);
    pin_retry_t *r = pin_retry_new(&c, on_release, &g_out);
    uint8_t *frame = malloc(FRAME_LEN);
    pin_retry_set_release_budget(r, 0);
    for (int k = 0; k < 100; k++) {
        pin_retry_unit_t u;
        memset(&u, 0, sizeof(u));
        make_dv(frame, k, 0);
        u.data = frame; u.len = FRAME_LEN; u.fps = FPS; u.meta = &k; u.meta_len = sizeof(k);
        u.key_valid = 1; u.key = KEY_BASE + k;
        pin_retry_push(r, k / FPS, &u);
    }
    CHECK(g_out.n == 0, "budget 0: nothing released");
    int calls = 0, left;
    do {
        pin_retry_set_release_budget(r, 3 * FRAME_LEN);
        int before = g_out.n;
        left = pin_retry_flush_some(r);
        CHECK(g_out.n - before <= 3, "a budgeted flush stays within the budget");
        calls++;
    } while (left > 0 && calls < 100);
    CHECK(left == 0 && g_out.n == 100 && calls == 34, "budgeted flush: all of it, in pieces");
    for (int i = 0; i < g_out.n; i++)
        if (g_out.idx[i] != i) { CHECK(0, "budgeted flush: in order"); break; }
    pin_retry_free(r);
    free(frame);
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "decks")) {
        test_hdv_any_deck(argc > 3 ? atoi(argv[3]) : 0, argc > 2 ? atoi(argv[2]) : 300, 1);
        return g_failures != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "auto")) {
        test_auto_turns_whole();
        test_auto_stays_sections();
        return g_failures != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "hdv")) {     /* these alone, quickly */
        test_search_no_pictures();
        test_hdv_stale();
        test_hdv();
        test_hdv_permanent();
        test_hdv_lost_gop();
        test_hdv_trick_play();
        printf("%d failure(s)\n", g_failures);
        return g_failures != 0;
    }
    test_block_map();
    test_budget();
    test_cc_fix();
    test_clean();
    test_ignore_start();
    test_end_junk();
    test_scene_change();
    test_search();
    test_preroll_learned();
    test_search_slow_start();
    test_search_play_unanswered();
    test_search_no_pictures();
    test_search_coast();
    test_search_ignored();
    test_search_off();
    test_cluster();
    test_lone_spot_quick();
    test_dense_then_sparse();
    test_whole_tape();
    test_file_storage();
    test_auto_turns_whole();
    test_auto_stays_sections();
    test_slow_reread();
    test_slow_sound();
    test_slow_trial();
    test_slow_modes();
    test_deck_concealed();
    test_slow_lead();
    test_moves();
    test_dropout();
    test_apart();
    test_permanent();
    test_attempt_limit();
    test_lost();
    test_no_timecode();
    test_reread_no_timecode();
    test_slow_deck();
    test_stale_frame();
    test_hdv_stale();
    test_end_of_tape();
    test_window();
    test_uncorrected_mode();
    test_hdv();
    test_hdv_permanent();
    test_rew_refused();
    test_hdv_lost_gop();
    test_hdv_trick_play();
    test_hdv_any_deck(0, 200, 0);
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("all pin_retry tests passed\n");
    return 0;
}
