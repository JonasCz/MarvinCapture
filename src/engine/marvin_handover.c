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

#include "marvin_handover.h"
#include "../core/marvin_cond.h"

#include <math.h>
#include <pthread.h>
#include <string.h>

#define SLOTS 32
#define ID_MAX 256

typedef struct {
    char id[ID_MAX];
    int releasing;      /* begin/end nesting */
    int failures;       /* bring-ups failed in a row */
    double last_fail;
} slot_t;

static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static slot_t g_slots[SLOTS];
static int g_pending;
static unsigned g_events;   /* bumped by every end / kick */

static void init_once(void) { marvin_cond_init_timed(&g_cond); }

static void lock(void)
{
    pthread_once(&g_once, init_once);
    pthread_mutex_lock(&g_mtx);
}

static slot_t *find(const char *id, int create)
{
    if (!id || !id[0])
        return NULL;
    slot_t *free_slot = NULL;
    for (int i = 0; i < SLOTS; i++) {
        slot_t *s = &g_slots[i];
        if (s->id[0] && strncmp(s->id, id, ID_MAX - 1) == 0)
            return s;
        if (!free_slot && (!s->id[0] || (s->releasing == 0 && s->failures == 0)))
            free_slot = s;
    }
    if (!create || !free_slot)
        return NULL;
    memset(free_slot, 0, sizeof(*free_slot));
    strncpy(free_slot->id, id, ID_MAX - 1);
    return free_slot;
}

void marvin_handover_begin(const char *id)
{
    lock();
    slot_t *s = find(id, 1);
    if (s)
        s->releasing++;
    g_pending++;
    pthread_mutex_unlock(&g_mtx);
}

void marvin_handover_end(const char *id)
{
    lock();
    slot_t *s = find(id, 0);
    if (s && s->releasing > 0)
        s->releasing--;
    if (g_pending > 0)
        g_pending--;
    g_events++;
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_mtx);
}

int marvin_handover_releasing(const char *id)
{
    lock();
    slot_t *s = find(id, 0);
    int r = s && s->releasing > 0;
    pthread_mutex_unlock(&g_mtx);
    return r;
}

int marvin_handover_try(const char *id, int (*try_fn)(const char *id, void *user), void *user,
                        int *releasing)
{
    lock();
    int r = try_fn(id, user);
    slot_t *s = find(id, 0);
    if (releasing)
        *releasing = s && s->releasing > 0;
    pthread_mutex_unlock(&g_mtx);
    return r;
}

void marvin_handover_wait(unsigned *seen, int ms)
{
    lock();
    if (*seen == g_events)
        marvin_cond_timedwait_ms(&g_cond, &g_mtx, ms);
    *seen = g_events;
    pthread_mutex_unlock(&g_mtx);
}

void marvin_handover_kick(void)
{
    lock();
    g_events++;
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_mtx);
}

int marvin_handover_pending(void)
{
    lock();
    int n = g_pending;
    pthread_mutex_unlock(&g_mtx);
    return n;
}

int marvin_handover_wait_all(int timeout_ms)
{
    long long end = marvin_cond_mono_ns() + (long long)(timeout_ms > 0 ? timeout_ms : 0) * 1000000LL;
    lock();
    while (g_pending > 0) {
        if (timeout_ms < 0) {
            marvin_cond_timedwait_ms(&g_cond, &g_mtx, 1000);
            continue;
        }
        long long left = end - marvin_cond_mono_ns();
        if (left <= 0)
            break;
        marvin_cond_timedwait_ms(&g_cond, &g_mtx, (long)(left / 1000000LL) + 1);
    }
    int n = g_pending;
    pthread_mutex_unlock(&g_mtx);
    return n;
}

void marvin_handover_failed(const char *id, double now)
{
    lock();
    slot_t *s = find(id, 1);
    if (s) {
        if (s->failures > 0 && now - s->last_fail >= MARVIN_HANDOVER_FORGET_S)
            s->failures = 0;
        s->failures++;
        s->last_fail = now;
    }
    pthread_mutex_unlock(&g_mtx);
}

void marvin_handover_succeeded(const char *id)
{
    lock();
    slot_t *s = find(id, 0);
    if (s)
        s->failures = 0;
    pthread_mutex_unlock(&g_mtx);
}

double marvin_handover_backoff_s(const char *id, double now)
{
    lock();
    slot_t *s = find(id, 0);
    double wait = 0;
    if (s && s->failures > 0 && now - s->last_fail < MARVIN_HANDOVER_FORGET_S) {
        int n = s->failures > 16 ? 16 : s->failures;
        double delay = ldexp(1.0, n - 1);
        if (delay > MARVIN_HANDOVER_MAX_DELAY_S)
            delay = MARVIN_HANDOVER_MAX_DELAY_S;
        wait = delay - (now - s->last_fail);
        if (wait < 0)
            wait = 0;
    }
    pthread_mutex_unlock(&g_mtx);
    return wait;
}

void marvin_handover_reset(void)
{
    lock();
    for (int i = 0; i < SLOTS; i++)
        g_slots[i].failures = 0;
    pthread_mutex_unlock(&g_mtx);
}
