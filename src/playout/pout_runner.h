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
 * Playout on a device with two threads: a producer thread runs the session (pout_session_run: deck
 * steps, tape reads, packetizing, the output, which blocks on the device's back-pressure), while the
 * calling thread keeps the link served (AV/C commands, plug locks, bus resets) at its own steady
 * rate. A controller's FCP command then waits for the next pump (a few ms), not for the producer's
 * next frame period or the end of a back-pressure wait (the AV/C deadline is 100 ms).
 * No device, no libusb: the link is whatever the pump callback serves (the dvout tool:
 * pout_tun_link_pump over the I2C tunnel).
 *
 * Two locks:
 *   - the LINK lock serializes every use of the link / transport, which is not thread-safe (the
 *     tunnel's I2C register access, p1394 calls, pout_tun_link_*). The pump loop holds it for each
 *     pump call only; the producer's hooks and output take it around each of their own link uses
 *     (pout_runner_link_enter / _leave) and never while they wait on back-pressure. It is fair
 *     (first come, first served), so neither side starves the other.
 *   - the DECK lock (deck + tape) is the session's cfg.deck_lock (pout_runner_deck_lock() gives
 *     it): the session holds it around its own deck and tape use; the AV/C callback (called from
 *     the pump, under the link lock) takes it around pout_avc_handle.
 * Order: link, then deck. Never take the link lock while holding the deck lock.
 *
 * Usage:
 *   pout_runner_create(&r, &rc);                        rc.pump = my_pump (link lock held)
 *   scfg.deck_lock = pout_runner_deck_lock(r); scfg.realtime = 1;
 *   s = pout_session_create(&scfg, ...);                scfg.hooks.failed checks pout_runner_pump_failed
 *   code = pout_runner_run(r, s, err, cap);             returns when the session returns
 *   pout_runner_destroy(r);
 */

#ifndef POUT_RUNNER_H
#define POUT_RUNNER_H

#include "pout_session.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pout_runner pout_runner_t;

/* Serves the link once (called with the link lock held, on the thread that called pout_runner_run).
 * timeout_ms: how long it may wait for traffic. Returns >= 0, or < 0 for a fatal failure (reason in
 * why): pumping stops, pout_runner_pump_failed() reports it, and the session's failed hook is
 * expected to end the run with it. */
typedef int (*pout_runner_pump_fn)(void *user, unsigned timeout_ms, char *why, size_t why_cap);

typedef struct {
    pout_runner_pump_fn pump;   /* required */
    void *user;
    unsigned pump_timeout_ms;   /* passed to pump (default 0: one look at the link) */
    unsigned pump_gap_us;       /* pause between pumps, without the link lock (0 = 1000 us) */
} pout_runner_cfg_t;

typedef struct {
    unsigned long pumps;        /* pump calls */
    double max_interval_ms;     /* longest time between the starts of two pump calls (lock wait included) */
    double max_link_wait_ms;    /* longest wait of the pump for the link lock */
} pout_runner_stats_t;

/* 0, or -1 (bad arguments, out of memory). */
int pout_runner_create(pout_runner_t **out, const pout_runner_cfg_t *cfg);
void pout_runner_destroy(pout_runner_t *r);

/* For pout_session_cfg_t.deck_lock. */
pout_lock_t pout_runner_deck_lock(pout_runner_t *r);
void pout_runner_deck_enter(pout_runner_t *r);
void pout_runner_deck_leave(pout_runner_t *r);
/* The link lock (fair; not recursive). */
void pout_runner_link_enter(pout_runner_t *r);
void pout_runner_link_leave(pout_runner_t *r);

/* Runs pout_session_run(s) on a new producer thread and the pump loop on this thread until the
 * session returns (after a pump failure: no more pumps, it waits for the session to end). Returns
 * the session's exit code (POUT_EXIT_*, message in err), or POUT_EXIT_DEVICE if the thread could not
 * be started. One run per runner. */
int pout_runner_run(pout_runner_t *r, pout_session_t *s, char *err, size_t err_cap);

/* For the session's failed hook (any thread): 1 with the pump's reason in why once a pump failed. */
int pout_runner_pump_failed(pout_runner_t *r, char *why, size_t why_cap);

void pout_runner_stats(pout_runner_t *r, pout_runner_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* POUT_RUNNER_H */
