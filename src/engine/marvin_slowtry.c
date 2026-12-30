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

#include "marvin_slowtry.h"

#include <stddef.h>
#include <string.h>

#define SETTLE_S 2.0    /* the deck changes speed; frames of the one before are still coming */
#define GIVE_UP_S 9.0   /* it still stands then: not a mode to use */
#define MIN_RAW 75      /* frames measured (3 s) ... */
#define MIN_TAPE 20     /* ... with at least so many tape frames judged (8 s at 1/10), */
#define MAX_RAW 250     /* but no longer than this (16 at 1/15) */
#define PROBE_RAW 50    /* a probe: only its speed counts, the retry judges how it reads */
#define PROBE_TAPE 4
#define REENC_MIN 2     /* a mode is re-encoded if all its tape frames are, so many at least; */
#define REENC_SURE 6    /* after so many it is not measured any longer */
#define MOST_TAPE 40    /* more tape frames than any sample has (37 at 1/2) */

static const unsigned OPS[MARVIN_SLOWTRY_MODES] = { 0x37, 0x36, 0x35, 0x34, 0x33, 0x32, 0x31 };

int marvin_slowtry_mode(const marvin_slowtry_t *t, int k)
{
    if (!t->first)
        return k;
    /* the others after it, from the fastest on */
    return k == 0 ? t->first - 1 : k < t->first ? k - 1 : k;
}

unsigned marvin_slowtry_operand(const marvin_slowtry_t *t)
{
    if (t->probe)
        return OPS[t->probe - 1];
    if (t->chosen)
        return OPS[t->chosen - 1];
    return t->tried < MARVIN_SLOWTRY_MODES ? OPS[marvin_slowtry_mode(t, t->tried)] : 0;
}

void marvin_slowtry_sent(marvin_slowtry_t *t, double now)
{
    t->measuring = t->probe ? marvin_slowtry_speed(t, t->probe - 1) == 0 : !t->chosen && t->tried < MARVIN_SLOWTRY_MODES;
    t->sent_t = now;
    t->raw = t->tape = t->moved = t->judged = t->raw_fresh = t->reenc = 0;
    memset(t->bad, 0, sizeof(t->bad));
    memset(t->blocks, 0, sizeof(t->blocks));
    memset(t->worst, 0, sizeof(t->worst));
    memset(t->worst_blocks, 0, sizeof(t->worst_blocks));
}

void marvin_slowtry_stop(marvin_slowtry_t *t)
{
    t->measuring = 0;
}

void marvin_slowtry_probe(marvin_slowtry_t *t, int i)
{
    t->measuring = 0;
    t->probe = i >= 0 && i < MARVIN_SLOWTRY_MODES && i != t->chosen - 1 ? i + 1 : 0;
}

void marvin_slowtry_take(marvin_slowtry_t *t, int i)
{
    if (i < 0 || i >= MARVIN_SLOWTRY_MODES)
        return;
    if (t->probe == i + 1)
        t->probe = 0;
    t->chosen = i + 1;
}

void marvin_slowtry_start(marvin_slowtry_t *t, int i)
{
    memset(t, 0, sizeof(*t));
    t->first = i >= 0 && i < MARVIN_SLOWTRY_MODES ? i + 1 : 0;
}

double marvin_slowtry_speed(const marvin_slowtry_t *t, int i)
{
    return i < 0 || i >= MARVIN_SLOWTRY_MODES || t->out[i] ? -1 : t->speed[i];
}

/* The fastest of the modes tried that are similar to the best (see the header); -1 if none is usable. */
static int choose(const marvin_slowtry_t *t)
{
    int best = -1, pick = -1;
    double least = 0;
    for (int k = 0; k < t->tried; k++) {
        const int i = marvin_slowtry_mode(t, k);
        double sum = t->share[i][MARVIN_SLOWTRY_VIDEO] + t->share[i][MARVIN_SLOWTRY_AUDIO];
        if (t->speed[i] > 0 && (best < 0 || sum < least)) {
            best = i;
            least = sum;
        }
    }
    for (int j = 0; j < t->tried; j++) {
        const int i = marvin_slowtry_mode(t, j);
        int similar = t->speed[i] > 0;
        for (int k = 0; k < MARVIN_SLOWTRY_KINDS; k++) {
            double b = t->share[best < 0 ? 0 : best][k];
            similar &= t->share[i][k] <= b + MARVIN_SLOWTRY_NEAR || t->share[i][k] <= b * 1.5;
        }
        /* the same speed, but for the measuring: the first */
        if (similar && (pick < 0 || t->speed[i] > t->speed[pick] * 1.1))
            pick = i;
    }
    return pick;
}

/* The mode being tried has more damage than one before it, whatever its sample still brings. */
static int beaten(const marvin_slowtry_t *t)
{
    double sum = 0;
    for (int k = 0; k < MARVIN_SLOWTRY_KINDS; k++)
        if (t->blocks[k] > 0)
            sum += (t->bad[k] - t->worst[k]) / (t->blocks[k] / t->judged * MOST_TAPE);
    for (int j = 0, i; j < t->tried && ((i = marvin_slowtry_mode(t, j)), 1); j++)
        if (t->speed[i] > 0 && sum > t->share[i][MARVIN_SLOWTRY_VIDEO] + t->share[i][MARVIN_SLOWTRY_AUDIO])
            return 1;
    return 0;
}

/* The mode being tried is done with; speed 0: not usable. */
static marvin_slowtry_action_t next(marvin_slowtry_t *t, double speed)
{
    const int reenc = t->judged >= REENC_MIN && t->reenc == t->judged;
    if (reenc)
        speed = 0;
    int clean = speed > 0, at = t->probe ? t->probe - 1 : marvin_slowtry_mode(t, t->tried);
    t->measuring = 0;
    t->speed[at] = speed;
    t->out[at] = reenc ? MARVIN_SLOWTRY_REENCODES : !(speed > 0);
    for (int k = 0; k < MARVIN_SLOWTRY_KINDS; k++) {
        double n = t->blocks[k] - t->worst_blocks[k];
        t->share[at][k] = speed > 0 && n > 0 ? (t->bad[k] - t->worst[k]) / n : 0;
        clean &= t->bad[k] == 0;
    }
    if (t->probe)
        return speed > 0 ? MARVIN_SLOWTRY_NONE : MARVIN_SLOWTRY_OUT;
    if (t->tried == 0 && clean && at > 0)
        t->first_clean = 1;
    t->tried++;
    /* the one begun with is clean: on through the faster ones, whichever is clean is it */
    const int more = t->first_clean ? marvin_slowtry_mode(t, t->tried) < t->first - 1 && (!clean || t->tried == 1) : !clean;
    if (more && t->tried < MARVIN_SLOWTRY_MODES)
        return MARVIN_SLOWTRY_SEND;
    t->chosen = choose(t) + 1;
    return !t->chosen ? MARVIN_SLOWTRY_NORMAL : t->chosen == at + 1 && speed > 0 ? MARVIN_SLOWTRY_TAKEN : MARVIN_SLOWTRY_SEND;
}

marvin_slowtry_action_t marvin_slowtry_refused(marvin_slowtry_t *t)
{
    if (t->probe)
        return next(t, 0);
    if (t->chosen) {
        /* it took it before: for this time normally, it is not forgotten */
        t->measuring = 0;
        return MARVIN_SLOWTRY_NORMAL;
    }
    return t->tried < MARVIN_SLOWTRY_MODES ? next(t, 0) : MARVIN_SLOWTRY_NORMAL;
}

marvin_slowtry_action_t marvin_slowtry_frame(marvin_slowtry_t *t, double now, int fresh, const marvin_slowtry_tape_t *done)
{
    if (!t->measuring)
        return MARVIN_SLOWTRY_NONE;
    double dt = now - t->sent_t;
    if (dt < SETTLE_S)
        return MARVIN_SLOWTRY_NONE;
    if (t->moved < 2) {
        /* from the first copy of a frame on, once the tape moves */
        t->moved += fresh;
        if (t->moved < 2)
            return dt > GIVE_UP_S ? next(t, 0) : MARVIN_SLOWTRY_NONE;
    }
    if (fresh && t->tape > 0 && done) {
        /* all its copies came since the measuring began */
        t->judged++;
        t->reenc += done->reencoded != 0;
        for (int k = 0; k < MARVIN_SLOWTRY_KINDS; k++) {
            t->bad[k] += done->bad[k];
            t->blocks[k] += done->blocks[k];
            if (done->bad[k] > t->worst[k] || t->judged == 1) {
                t->worst[k] = done->bad[k];
                t->worst_blocks[k] = done->blocks[k];
            }
        }
    }
    t->raw++;
    t->tape += fresh;
    if (fresh)
        t->raw_fresh = t->raw;
    if (t->reenc >= REENC_SURE && t->reenc == t->judged)
        return next(t, 0);
    double speed = t->tape > 1 ? (t->tape - 1.0) / (t->raw_fresh - 1) : 0;
    if (t->raw >= 25 && speed > 0.75) {
        marvin_slowtry_action_t a = next(t, 0);
        return t->probe ? MARVIN_SLOWTRY_NONE : a;  /* (a probe: the read goes on, at normal speed) */
    }
    if (t->probe) {
        if ((t->raw < PROBE_RAW || t->tape < PROBE_TAPE) && t->raw < MAX_RAW)
            return MARVIN_SLOWTRY_NONE;
        return next(t, t->tape < PROBE_TAPE ? 0 : speed);
    }
    if ((t->raw < MIN_RAW || t->judged < MIN_TAPE) && t->raw < MAX_RAW && !(t->judged >= 3 && beaten(t)))
        return MARVIN_SLOWTRY_NONE;
    return next(t, t->judged < 3 ? 0 : speed);
}

const char *marvin_slowtry_name(unsigned operand)
{
    static const char *const n[MARVIN_SLOWTRY_MODES] = { "slow-fwd-1", "slow-fwd-2", "slow-fwd-3", "slow-fwd-4",
                                                       "slow-fwd-5", "slow-fwd-6", "slowest-fwd" };
    return operand >= 0x31 && operand <= 0x37 ? n[0x37 - operand] : "?";
}

#define STALE_S 1.0     /* frames of the time before the command still come this long */

unsigned marvin_slowstart_play(marvin_slowstart_t *t, unsigned op, marvin_slowstart_from_t from, int at_start, double now)
{
    t->op = op;
    t->wait_s = at_start ? MARVIN_SLOWSTART_WAIT_START_S : MARVIN_SLOWSTART_WAIT_S;
    t->t = now;
    t->phase = from == MARVIN_SLOWSTART_FROM_PLAY ? 0 : from == MARVIN_SLOWSTART_FROM_SEARCH || t->no_stop ? 2 : 1;
    return t->phase == 2 ? MARVIN_SLOWSTART_PLAY : op;
}

void marvin_slowstart_stop(marvin_slowstart_t *t)
{
    t->phase = 0;
}

unsigned marvin_slowstart_tick(marvin_slowstart_t *t, double now, int cmd_busy, double frame_t)
{
    if (!t->phase)
        return 0;
    if (cmd_busy) {
        t->t = now;
        return 0;
    }
    if (frame_t > t->t + STALE_S) {
        /* pictures: it plays slowly, or it plays and can go slow now */
        int slow_next = t->phase == 2;
        t->phase = 0;
        return slow_next ? t->op : 0;
    }
    if (t->phase == 1 && now - t->t > t->wait_s) {
        t->no_stop = 1;
        t->phase = 2;
        t->t = now;
        return MARVIN_SLOWSTART_PLAY;
    }
    return 0;
}
