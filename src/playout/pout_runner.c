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

#include "pout_runner.h"

#include "pout_script.h"
#include "../core/marvin_thread_boost.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#include <timeapi.h>
#endif

struct pout_runner {
    pout_runner_cfg_t cfg;

    pthread_mutex_t deck;

    /* the link lock: a ticket lock (first come, first served) */
    pthread_mutex_t lm;
    pthread_cond_t lc;
    unsigned long next_ticket, serving;

    /* the run */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pout_session_t *sess;
    int done;                   /* the producer returned */
    int code;
    char err[400];
    int failed;
    char why[200];
    pout_runner_stats_t st;
};

int pout_runner_create(pout_runner_t **out, const pout_runner_cfg_t *cfg)
{
    if (!out || !cfg || !cfg->pump)
        return -1;
    pout_runner_t *r = (pout_runner_t *)calloc(1, sizeof(*r));
    if (!r)
        return -1;
    r->cfg = *cfg;
    if (!r->cfg.pump_gap_us)
        r->cfg.pump_gap_us = 1000;
    pthread_mutex_init(&r->deck, NULL);
    pthread_mutex_init(&r->lm, NULL);
    pthread_cond_init(&r->lc, NULL);
    pthread_mutex_init(&r->mu, NULL);
    pthread_cond_init(&r->cv, NULL);
    *out = r;
    return 0;
}

void pout_runner_destroy(pout_runner_t *r)
{
    if (!r)
        return;
    pthread_cond_destroy(&r->cv);
    pthread_mutex_destroy(&r->mu);
    pthread_cond_destroy(&r->lc);
    pthread_mutex_destroy(&r->lm);
    pthread_mutex_destroy(&r->deck);
    free(r);
}

/* ---- locks ------------------------------------------------------------------------------ */

void pout_runner_deck_enter(pout_runner_t *r) { pthread_mutex_lock(&r->deck); }
void pout_runner_deck_leave(pout_runner_t *r) { pthread_mutex_unlock(&r->deck); }

static void deck_lock_cb(void *u) { pout_runner_deck_enter((pout_runner_t *)u); }
static void deck_unlock_cb(void *u) { pout_runner_deck_leave((pout_runner_t *)u); }

pout_lock_t pout_runner_deck_lock(pout_runner_t *r)
{
    pout_lock_t l;
    l.lock = deck_lock_cb;
    l.unlock = deck_unlock_cb;
    l.user = r;
    return l;
}

void pout_runner_link_enter(pout_runner_t *r)
{
    pthread_mutex_lock(&r->lm);
    unsigned long mine = r->next_ticket++;
    while (r->serving != mine)
        pthread_cond_wait(&r->lc, &r->lm);
    pthread_mutex_unlock(&r->lm);
}

void pout_runner_link_leave(pout_runner_t *r)
{
    pthread_mutex_lock(&r->lm);
    r->serving++;
    pthread_cond_broadcast(&r->lc);
    pthread_mutex_unlock(&r->lm);
}

/* ---- the run ----------------------------------------------------------------------------- */

static double mono_ms(void)
{
    return pout_wall_seconds() * 1000.0;
}

static void abs_time_us(struct timespec *ts, unsigned us)
{
    struct timeval now;
    gettimeofday(&now, NULL);
    long ns = (long)now.tv_usec * 1000L + (long)us * 1000L;
    ts->tv_sec = now.tv_sec + (time_t)(ns / 1000000000L);
    ts->tv_nsec = ns % 1000000000L;
}

static void *producer_main(void *arg)
{
    pout_runner_t *r = (pout_runner_t *)arg;
    char err[sizeof(r->err)];
    err[0] = 0;
    /* it feeds the OUT queue (~250 ms) and shares the link lock with the pump; the thread ends here */
    marvin_thread_serve_t serve = { 0 };
    marvin_thread_serve_begin(&serve);
    int code = pout_session_run(r->sess, err, sizeof(err));
    pthread_mutex_lock(&r->mu);
    r->code = code;
    snprintf(r->err, sizeof(r->err), "%s", err);
    r->done = 1;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
    return NULL;
}

int pout_runner_run(pout_runner_t *r, pout_session_t *s, char *err, size_t err_cap)
{
    if (err && err_cap)
        err[0] = 0;
    if (!r || !s || r->sess) {
        if (err && err_cap)
            snprintf(err, err_cap, "internal error: pout_runner_run without a session, or twice");
        return POUT_EXIT_DEVICE;
    }
    r->sess = s;
#ifdef _WIN32
    /* The pump gap is ~1 ms (pump_gap_us), but Windows ends timed waits on its timer tick, 15.6 ms by
     * default: every link event (FCP request, async write, bus reset) would wait up to 16 ms longer for
     * its pump (test_pout_runner: 19 pumps in a 312 ms block, longest gap 16.0 ms). Ask for a 1 ms
     * resolution while the runner runs (per process since Windows 10 2004; undone at the end). */
    int timer_1ms = timeBeginPeriod(1) == TIMERR_NOERROR;
#endif
    pthread_t th;
    if (pthread_create(&th, NULL, producer_main, r) != 0) {
        if (err && err_cap)
            snprintf(err, err_cap, "cannot start the producer thread");
#ifdef _WIN32
        if (timer_1ms)
            timeEndPeriod(1);
#endif
        return POUT_EXIT_DEVICE;
    }

    /* the pump owes a controller its FCP answers within 100 ms */
    marvin_thread_serve_t serve = { 0 };
    marvin_thread_serve_begin(&serve);
    double last_start = -1;
    pthread_mutex_lock(&r->mu);
    while (!r->done) {
        int failed = r->failed;
        pthread_mutex_unlock(&r->mu);
        if (!failed) {
            double t0 = mono_ms();
            pout_runner_link_enter(r);
            double t1 = mono_ms();
            char why[sizeof(r->why)];
            why[0] = 0;
            int rc = r->cfg.pump(r->cfg.user, r->cfg.pump_timeout_ms, why, sizeof(why));
            pout_runner_link_leave(r);
            pthread_mutex_lock(&r->mu);
            r->st.pumps++;
            if (t1 - t0 > r->st.max_link_wait_ms)
                r->st.max_link_wait_ms = t1 - t0;
            if (last_start >= 0 && t1 - last_start > r->st.max_interval_ms)
                r->st.max_interval_ms = t1 - last_start;
            last_start = t1;
            if (rc < 0 && !r->failed) {
                r->failed = 1;
                snprintf(r->why, sizeof(r->why), "%s", why[0] ? why : "the link failed");
            }
        } else {
            pthread_mutex_lock(&r->mu);
        }
        if (r->done)
            break;
        /* the gap between pumps (the link lock is free meanwhile); after a failure only wait for the end */
#ifdef _WIN32
        /* winpthreads ends a timed wait on its 15.6 ms tick count whatever the timer resolution
         * (measured: 100 x 1 ms waits = 1.56 s, with timeBeginPeriod(1) too; Sleep(1) then takes ~2 ms):
         * the short gap is a plain sleep, unlocked (done / failed are checked right after it). */
        if (!r->failed) {
            pthread_mutex_unlock(&r->mu);
            Sleep((r->cfg.pump_gap_us + 999u) / 1000u);
            pthread_mutex_lock(&r->mu);
            continue;
        }
#endif
        struct timespec ts;
        abs_time_us(&ts, r->failed ? 20000u : r->cfg.pump_gap_us);
        pthread_cond_timedwait(&r->cv, &r->mu, &ts);
    }
    int code = r->code;
    if (err && err_cap)
        snprintf(err, err_cap, "%s", r->err);
    pthread_mutex_unlock(&r->mu);
    pthread_join(th, NULL);
    marvin_thread_serve_end(&serve);
#ifdef _WIN32
    if (timer_1ms)
        timeEndPeriod(1);
#endif
    return code;
}

int pout_runner_pump_failed(pout_runner_t *r, char *why, size_t why_cap)
{
    pthread_mutex_lock(&r->mu);
    int f = r->failed;
    if (f && why && why_cap)
        snprintf(why, why_cap, "%s", r->why);
    pthread_mutex_unlock(&r->mu);
    return f;
}

void pout_runner_stats(pout_runner_t *r, pout_runner_stats_t *out)
{
    pthread_mutex_lock(&r->mu);
    *out = r->st;
    pthread_mutex_unlock(&r->mu);
}
