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

/*
 * pout_runner without a device: the session (realtime, serve mode, the dv-pal fixture) runs on the
 * producer thread into a fake output that blocks once (back-pressure) for at least 300 ms and until
 * the pump has run 20 times meanwhile; a fake pump plays the link:
 *  - the pump keeps running while the producer is blocked (the block ends only after 20 pumps in it,
 *    so a pump held by the blocked producer shows as a block that never ends: it gives up after
 *    10 s, a failure). Counted, not timed: a loaded machine (a full parallel ctest) runs the pump
 *    late, it does not stop it;
 *  - the link lock is exclusive: the producer's hooks that take it (tx_changed, period_end, as the
 *    tool's IT start / register polls) never overlap a pump;
 *  - the deck lock is exclusive: the pump's AV/C answers (pout_avc_handle: STATUS queries and a
 *    PLAY) never overlap the session's own deck and tape use; the PLAY sent over the "link" makes the
 *    session send frames;
 *  - a pump failure ends the run through the session's failed hook (POUT_EXIT_DEVICE, the reason).
 */

#include "pout_avc.h"
#include "pout_runner.h"
#include "pout_session.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: FAIL %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

#define STALL_MS 300.0
#define STALL_PUMPS 20ul        /* the block lasts until this many pumps ran in it */
#define STALL_GIVE_UP_MS 10000.0

typedef struct {
    pout_runner_t *r;
    pout_session_t *s;
    pout_avc_t avc;
    double t0;                  /* ms */
    double stop_after_ms;
    double fail_after_ms;       /* > 0: the pump fails then */

    /* lock checks (each counter only changes while its lock is held) */
    int deck_holders, deck_overlaps;
    int producer_in_link, link_overlaps;

    /* the output */
    pthread_mutex_t mu;
    unsigned long packets;
    double first_packet_ms;
    double stall_from, stall_to;    /* the 300 ms block, ms since t0 */
    int stalled;
    int tx_starts;

    /* the pump */
    unsigned long pumps, pumps_in_stall;
    double last_pump, max_gap_in_stall;
    int play_sent, play_answer;
    unsigned long avc_answers;
    unsigned long periods;
} ctx_t;

/* Both threads have a deadline: raised on Windows while the runner runs (marvin_thread_serve_begin). */
#ifdef _WIN32
static int prio(void) { return GetThreadPriority(GetCurrentThread()); }
#define RAISED THREAD_PRIORITY_HIGHEST
#else
static int prio(void) { return 0; }
#define RAISED 0
#endif
static int g_pump_prio = -99, g_producer_prio = -99;

static double now_ms(void) { return pout_wall_seconds() * 1000.0; }

/* the deck lock as the session and the pump see it: the runner's, with an overlap check */
static void deck_lock(void *u)
{
    ctx_t *c = (ctx_t *)u;
    pout_runner_deck_enter(c->r);
    if (++c->deck_holders != 1)
        c->deck_overlaps++;
}

static void deck_unlock(void *u)
{
    ctx_t *c = (ctx_t *)u;
    c->deck_holders--;
    pout_runner_deck_leave(c->r);
}

/* ---- the fake output: blocks once for STALL_MS, as the device's back-pressure would ---- */

static int out_start(pout_out_t *o) { ctx_t *c = (ctx_t *)o->priv; c->tx_starts++; g_producer_prio = prio(); return 0; }
static void out_stop(pout_out_t *o) { (void)o; }
static void out_destroy(pout_out_t *o) { (void)o; }

static int out_packet(pout_out_t *o, const uint8_t *pkt, unsigned len)
{
    ctx_t *c = (ctx_t *)o->priv;
    (void)pkt;
    (void)len;
    double t = now_ms() - c->t0;
    pthread_mutex_lock(&c->mu);
    c->packets++;
    if (!c->first_packet_ms)
        c->first_packet_ms = t;
    int stall = !c->stalled && t >= 200.0;
    if (stall) {
        c->stalled = 1;
        c->stall_from = t;
    }
    pthread_mutex_unlock(&c->mu);
    if (stall) {
        /* no lock held, as fdo_on_chunk: at least STALL_MS, and until the pump ran STALL_PUMPS times */
        for (;;) {
            pout_sleep_seconds(0.005);
            double held = now_ms() - c->t0 - c->stall_from;
            pthread_mutex_lock(&c->mu);
            unsigned long in = c->pumps_in_stall;
            pthread_mutex_unlock(&c->mu);
            if ((held >= STALL_MS && in >= STALL_PUMPS) || held >= STALL_GIVE_UP_MS)
                break;
        }
        pthread_mutex_lock(&c->mu);
        c->stall_to = now_ms() - c->t0;
        pthread_mutex_unlock(&c->mu);
    }
    /* the bus takes one packet per cycle (8000 a second) after a prefill of 2000: wait for room */
    double ahead = (double)c->packets - 2000.0 - t * 8.0;
    if (ahead > 0)
        pout_sleep_seconds(ahead / 8000.0);
    return 0;
}

/* ---- producer hooks ---- */

/* a hook's own link use (the tool: IT reset / start, register polls) */
static void producer_link_use(ctx_t *c, double hold_s)
{
    pout_runner_link_enter(c->r);
    c->producer_in_link = 1;
    pout_sleep_seconds(hold_s);
    c->producer_in_link = 0;
    pout_runner_link_leave(c->r);
}

/* the run's end: after stop_after_ms, once the block is over and the pump got AV/C answers (a loaded
 * machine needs longer for them, so the end waits for them; 30 s at most) */
static int hk_interrupted(void *u)
{
    ctx_t *c = (ctx_t *)u;
    double t = now_ms() - c->t0;
    if (t >= 30000.0)
        return 1;
    pthread_mutex_lock(&c->mu);
    int done = c->stall_to > 0 && c->avc_answers > 5;
    pthread_mutex_unlock(&c->mu);
    return t >= c->stop_after_ms && (done || c->fail_after_ms > 0);
}

static int hk_failed(void *u, char *msg, size_t cap)
{
    ctx_t *c = (ctx_t *)u;
    return pout_runner_pump_failed(c->r, msg, cap);
}

static void hk_tx_changed(void *u, int on, pout_cip_t *cip)
{
    (void)cip;
    if (on)
        producer_link_use((ctx_t *)u, 0.020);
}

static void hk_period_end(void *u)
{
    ctx_t *c = (ctx_t *)u;
    if (++c->periods % 5 == 0)
        producer_link_use(c, 0.001);
}

/* while transmitting the output paces the loop: return at once (the tool's hk_between) */
static void hk_between(void *u, double deadline, int tx)
{
    ctx_t *c = (ctx_t *)u;
    if (!tx)
        pout_sleep_seconds(deadline - pout_session_time(c->s));
}

/* ---- the pump (link lock held) ---- */

static int avc(ctx_t *c, const uint8_t *cmd, unsigned len)
{
    uint8_t resp[64];
    int n = 0;
    deck_lock(c);
    if (pout_session_deck_ready(c->s))
        n = pout_avc_handle(&c->avc, pout_session_deck(c->s), pout_session_time(c->s), cmd, len, resp, sizeof resp);
    deck_unlock(c);
    if (n > 0) {
        pthread_mutex_lock(&c->mu);
        c->avc_answers++;
        pthread_mutex_unlock(&c->mu);
    }
    return n > 0 ? resp[0] : -1;
}

static int pump(void *u, unsigned timeout_ms, char *why, size_t cap)
{
    ctx_t *c = (ctx_t *)u;
    (void)timeout_ms;
    g_pump_prio = prio();
    if (c->producer_in_link)
        c->link_overlaps++;
    double t = now_ms() - c->t0;
    c->pumps++;
    pthread_mutex_lock(&c->mu);
    int in_stall = c->stalled && !c->stall_to;
    pthread_mutex_unlock(&c->mu);
    if (in_stall) {
        pthread_mutex_lock(&c->mu);
        c->pumps_in_stall++;
        pthread_mutex_unlock(&c->mu);
        if (c->last_pump > 0 && t - c->last_pump > c->max_gap_in_stall)
            c->max_gap_in_stall = t - c->last_pump;
    }
    c->last_pump = t;
    if (c->fail_after_ms > 0 && t >= c->fail_after_ms) {
        snprintf(why, cap, "boom (test)");
        return -1;
    }
    /* AV/C as a controller would send it: transport state queries, one PLAY */
    if (c->pumps % 10 == 0) {
        static const uint8_t state[] = { 0x01, 0x20, 0xd0, 0x7f };   /* STATUS, tape, TRANSPORT STATE */
        avc(c, state, sizeof state);
    }
    if (!c->play_sent && t >= 20.0) {
        static const uint8_t play[] = { 0x00, 0x20, 0xc3, 0x75 };    /* CONTROL, tape, PLAY forward */
        int a = avc(c, play, sizeof play);
        if (a >= 0) {
            c->play_sent = 1;
            c->play_answer = a;
        }
    }
    /* the producer's link use must wait for this pump to end */
    if (c->producer_in_link)
        c->link_overlaps++;
    return 0;
}

/* ---- one run ---- */

static int run(const char *dv, ctx_t *c, char *err, size_t cap)
{
    const char *files[1] = { dv };
    pout_tape_t *tape = NULL;
    char perr[256] = "";
    if (pout_tape_open(&tape, files, 1, perr, sizeof perr) != 0) {
        fprintf(stderr, "tape: %s\n", perr);
        failures++;
        return -1;
    }
    pout_script_t sc;
    memset(&sc, 0, sizeof sc);
    sc.channel = 63;
    sc.speed = 100;
    sc.virtual_deck = 1;
    pout_deck_timing_defaults(&sc.timing);
    sc.timing.play_delay = 0.05;

    pthread_mutex_init(&c->mu, NULL);
    pout_avc_init(&c->avc, POUT_AVC_DV_625);
    pout_runner_cfg_t rc;
    memset(&rc, 0, sizeof rc);
    rc.pump = pump;
    rc.user = c;
    CHECK(pout_runner_create(&c->r, &rc) == 0);

    pout_out_t out;
    memset(&out, 0, sizeof out);
    out.start = out_start;
    out.packet = out_packet;
    out.stop = out_stop;
    out.destroy = out_destroy;
    out.priv = c;

    pout_session_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.tape = tape;
    cfg.sc = &sc;
    cfg.out = &out;
    cfg.realtime = 1;
    cfg.serve = 1;
    cfg.user = c;
    cfg.hooks.interrupted = hk_interrupted;
    cfg.hooks.failed = hk_failed;
    cfg.hooks.tx_changed = hk_tx_changed;
    cfg.hooks.period_end = hk_period_end;
    cfg.hooks.between = hk_between;
    cfg.deck_lock.lock = deck_lock;
    cfg.deck_lock.unlock = deck_unlock;
    cfg.deck_lock.user = c;
    c->s = pout_session_create(&cfg, perr, sizeof perr);
    CHECK(c->s != NULL);
    int code = -1;
    if (c->s) {
        c->t0 = now_ms();
        code = pout_runner_run(c->r, c->s, err, cap);
        pout_session_destroy(c->s);
    }
    pout_runner_destroy(c->r);
    pthread_mutex_destroy(&c->mu);
    pout_tape_close(tape);
    return code;
}

int main(void)
{
    const char *dir = getenv("MARVIN_TEST_DATA");
    char pal[1024];
    if (!dir)
        return 77;
    snprintf(pal, sizeof pal, "%s/dv-pal.dv", dir);
    FILE *f = fopen(pal, "rb");
    if (!f)
        return 77;
    fclose(f);

    /* 1. the pump runs on while the producer is blocked; both locks exclusive; AV/C PLAY plays */
    {
        ctx_t *c = (ctx_t *)calloc(1, sizeof *c);
        c->stop_after_ms = 900;
        char err[256] = "";
        int code = run(pal, c, err, sizeof err);
        CHECK(code == POUT_EXIT_CANCELLED);
        CHECK(g_pump_prio == RAISED);
        CHECK(g_producer_prio == RAISED);
        CHECK(prio() == 0);          /* the caller has its own priority back */
        CHECK(c->tx_starts == 1);
        CHECK(c->stalled && c->stall_to - c->stall_from >= STALL_MS - 1);
        /* the block ended because the pump ran in it, not by giving up (the gap between two pumps is
         * printed, not checked: it is the machine's scheduling) */
        CHECK(c->pumps_in_stall >= STALL_PUMPS);
        CHECK(c->stall_to - c->stall_from < STALL_GIVE_UP_MS);
        CHECK(c->link_overlaps == 0);
        CHECK(c->deck_overlaps == 0);
        CHECK(c->play_sent && c->play_answer == POUT_AVC_ACCEPTED);
        CHECK(c->avc_answers > 5);
        CHECK(c->packets > 0);
        fprintf(stderr, "runner: %lu pumps (%lu in the %.0f ms block, longest gap there %.1f ms), %lu AV/C answers, "
                "%lu packets, %lu periods\n", c->pumps, c->pumps_in_stall, c->stall_to - c->stall_from,
                c->max_gap_in_stall, c->avc_answers, c->packets, c->periods);
        free(c);
    }

    /* 2. a pump failure ends the run through the failed hook */
    {
        ctx_t *c = (ctx_t *)calloc(1, sizeof *c);
        c->stop_after_ms = 20000;   /* the run would end CANCELLED then: DEVICE says the failure ended it */
        c->fail_after_ms = 100;
        char err[256] = "";
        int code = run(pal, c, err, sizeof err);
        CHECK(code == POUT_EXIT_DEVICE);
        CHECK(strstr(err, "boom") != NULL);
        free(c);
    }

    if (failures)
        fprintf(stderr, "test_pout_runner: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
