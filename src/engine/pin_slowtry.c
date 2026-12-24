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

#include "pin_slowtry.h"

#include <stddef.h>

#define SETTLE_S 1.5    /* the deck changes speed; frames of the one before are still coming */
#define GIVE_UP_S 9.0   /* it still stands then: not a mode to use */
#define MIN_RAW 75      /* frames measured (3 s) ... */
#define MIN_TAPE 10     /* ... of at least so many tape frames, */
#define MAX_RAW 200     /* but no longer than this (a very slow one) */

static const unsigned OPS[PIN_SLOWTRY_MODES] = { 0x37, 0x36, 0x35, 0x34, 0x33, 0x32, 0x31 };

unsigned pin_slowtry_operand(const pin_slowtry_t *t)
{
    if (t->chosen)
        return OPS[t->chosen - 1];
    return t->tried < PIN_SLOWTRY_MODES ? OPS[t->tried] : 0;
}

void pin_slowtry_sent(pin_slowtry_t *t, double now)
{
    t->measuring = !t->chosen && t->tried < PIN_SLOWTRY_MODES;
    t->sent_t = now;
    t->raw = t->tape = t->moved = 0;
    t->bad = t->blocks = 0;
}

void pin_slowtry_stop(pin_slowtry_t *t)
{
    t->measuring = 0;
}

static pin_slowtry_action_t next(pin_slowtry_t *t, double speed, double share)
{
    t->measuring = 0;
    t->speed[t->tried] = speed;
    t->share[t->tried] = share;
    if (speed > 0 && share <= PIN_SLOWTRY_CLEAN) {
        t->chosen = t->tried + 1;
        return PIN_SLOWTRY_TAKEN;
    }
    if (++t->tried < PIN_SLOWTRY_MODES)
        return PIN_SLOWTRY_SEND;
    for (int i = 0; i < PIN_SLOWTRY_MODES; i++)
        if (t->speed[i] > 0 && (!t->chosen || t->share[i] < t->share[t->chosen - 1]))
            t->chosen = i + 1;
    return !t->chosen ? PIN_SLOWTRY_NORMAL
         : t->chosen == PIN_SLOWTRY_MODES ? PIN_SLOWTRY_TAKEN : PIN_SLOWTRY_SEND;
}

pin_slowtry_action_t pin_slowtry_refused(pin_slowtry_t *t)
{
    if (t->chosen) {
        /* it took it before: for this time normally, it is not forgotten */
        t->measuring = 0;
        return PIN_SLOWTRY_NORMAL;
    }
    return t->tried < PIN_SLOWTRY_MODES ? next(t, 0, 0) : PIN_SLOWTRY_NORMAL;
}

pin_slowtry_action_t pin_slowtry_frame(pin_slowtry_t *t, double now, int fresh, unsigned bad, unsigned blocks)
{
    if (!t->measuring)
        return PIN_SLOWTRY_NONE;
    double dt = now - t->sent_t;
    if (dt < SETTLE_S)
        return PIN_SLOWTRY_NONE;
    if (t->moved < 2) {
        /* from the first copy of a frame on, once the tape moves */
        t->moved += fresh;
        if (t->moved < 2)
            return dt > GIVE_UP_S ? next(t, 0, 0) : PIN_SLOWTRY_NONE;
    }
    t->raw++;
    t->tape += fresh;
    t->bad += bad;
    t->blocks += blocks;
    double speed = (double)t->tape / t->raw;
    if (t->raw >= 25 && speed > 0.75)
        return next(t, 0, 0);
    if ((t->raw < MIN_RAW || t->tape < MIN_TAPE) && t->raw < MAX_RAW)
        return PIN_SLOWTRY_NONE;
    if (t->tape < 3)
        return next(t, 0, 0);
    return next(t, speed, t->blocks > 0 ? t->bad / t->blocks : 0);
}

const char *pin_slowtry_name(unsigned operand)
{
    static const char *const n[PIN_SLOWTRY_MODES] = { "slow-fwd-1", "slow-fwd-2", "slow-fwd-3", "slow-fwd-4",
                                                       "slow-fwd-5", "slow-fwd-6", "slowest-fwd" };
    return operand >= 0x31 && operand <= 0x37 ? n[0x37 - operand] : "?";
}

#define STALE_S 1.0     /* frames of the time before the command still come this long */

unsigned pin_slowstart_play(pin_slowstart_t *t, unsigned op, pin_slowstart_from_t from, int at_start, double now)
{
    t->op = op;
    t->wait_s = at_start ? PIN_SLOWSTART_WAIT_START_S : PIN_SLOWSTART_WAIT_S;
    t->t = now;
    t->phase = from == PIN_SLOWSTART_FROM_PLAY ? 0 : from == PIN_SLOWSTART_FROM_SEARCH || t->no_stop ? 2 : 1;
    return t->phase == 2 ? PIN_SLOWSTART_PLAY : op;
}

void pin_slowstart_stop(pin_slowstart_t *t)
{
    t->phase = 0;
}

unsigned pin_slowstart_tick(pin_slowstart_t *t, double now, int cmd_busy, double frame_t)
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
        return PIN_SLOWSTART_PLAY;
    }
    return 0;
}
