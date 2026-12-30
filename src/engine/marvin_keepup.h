/* Pinnacle Studio 500-USB open driver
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

/* Whether the analog capture's host side keeps up with the unit (pure, no threads, no clock of its
 * own). The USB thread puts every transfer into a byte ring (marvin_usbring.h) and never waits; the
 * run thread takes them, parses them and runs the decoder (araw: the software decoder, the
 * expensive part). The ring is sized to ride out a host stall of MARVIN_KEEPUP_STALL_S seconds at the
 * stream's highest rate (marvin_keepup_ring_bytes); afterwards a decoder faster than real time
 * catches the backlog up. What it cannot absorb is a decoder slower than real time: the backlog
 * then only grows, and once the ring is full transfers are thrown away and frames repeated. This
 * says so before that happens, from what the run thread sees each tick:
 *
 *   lag     how old the record it took last is (now - its arrival time): how far behind it is
 *   used    the ring's fill
 *   drained it found the ring empty since the last tick (it caught up)
 *   lost    transfers thrown away so far (no room)
 *
 *   CANNOT  the ring is MARVIN_KEEPUP_FULL_PCT full and no emptier than a second before (not
 *           catching up: the next second or stall loses data), or MARVIN_KEEPUP_LOSS_PCT full, any
 *           transfer was thrown away (a stall longer than the ring holds, or a slow decoder), or the
 *           lag grew by MARVIN_KEEPUP_GROW_MS or more in each of MARVIN_KEEPUP_WINDOWS windows of
 *           MARVIN_KEEPUP_WINDOW_MS in a row without the ring ever running empty (the decoder is
 *           slower than real time: at 0.975 x and below; slower still is caught by the fill).
 *           Latched until the run thread catches up (drained) with nothing thrown away since.
 *   BEHIND  lag of MARVIN_KEEPUP_BEHIND_MS or more, or a window in which it grew: catching up after a
 *           stall, or the start of a CANNOT (for the status).
 *   OK      else.
 *
 * A stall the ring absorbs (say 3 s, then a decoder at 1.5 x catches up in 6 s) grows the lag in
 * one window and shrinks it in the next: never CANNOT. The session ends a capture on CANNOT
 * (MARVIN_STOP_DECODE_SLOW) with the file closed and complete up to there. */

#ifndef MARVIN_KEEPUP_H
#define MARVIN_KEEPUP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_KEEPUP_STALL_S  3u      /* host stall the ring absorbs at the stream's highest rate */
#define MARVIN_KEEPUP_FULL_PCT 80u  /* and not shrinking: the rest is 0.6 s (S-Video uncoded) to 1.2 s
                                       (composite) more, and ticks are far apart when the decoder is slow */
#define MARVIN_KEEPUP_LOSS_PCT  95u  /* whatever it does: a loss is next */
#define MARVIN_KEEPUP_WINDOW_MS 10000u
#define MARVIN_KEEPUP_GROW_MS   250u
#define MARVIN_KEEPUP_WINDOWS   2u
#define MARVIN_KEEPUP_BEHIND_MS 1000u

/* the USB streams' highest rates, kB/s (1000 bytes), 512-byte packets with their headers: acap
 * (coded lines on uniform noise, 1552 of 1440 bytes, + audio; tape and DVD 7-10 MB/s), araw composite (one byte a sample, 13.5 MB/s:
 * 14.3 MB/s measured on the 500), araw S-Video uncoded (two bytes a sample: 28.7 MB/s; coded
 * ~9 MB/s measured, but noise codes badly and the coder is off until the Y / C phase is known) */
#define MARVIN_KEEPUP_RATE_ACAP_KBPS 23300u
#define MARVIN_KEEPUP_RATE_ARAW_KBPS 29000u

typedef enum {
    MARVIN_KEEPUP_OK = 0,
    MARVIN_KEEPUP_BEHIND = 1,
    MARVIN_KEEPUP_CANNOT = 2,
} marvin_keepup_state_t;

typedef struct {
    size_t cap;                /* the ring's bytes */
    /* state */
    int started;
    uint64_t win_t0;
    unsigned win_lag0;
    int win_drained;
    unsigned grew;             /* windows in a row the lag grew */
    uint64_t lost0;
    uint64_t chk_t;            /* fill checkpoints a second apart: now (younger than 1 s) and before */
    size_t chk_used, chk_prev;
    int have_prev;
    uint64_t last_t;           /* the tick before */
    marvin_keepup_state_t state;
    /* what the status shows */
    size_t used, max_used;
    unsigned lag_ms, max_lag_ms;
    uint64_t lost;             /* transfers thrown away (no room) since init */
    int why;                   /* CANNOT: 1 full, 2 data thrown away, 3 lag grew steadily */
} marvin_keepup_t;

/* The ring for a stall of MARVIN_KEEPUP_STALL_S at the mode's rate (raw: araw), not below min_bytes
 * (the session's USB queue twice: what the host may fall behind by anyway); phones: max_bytes. */
size_t marvin_keepup_ring_bytes(int raw, size_t min_bytes, size_t max_bytes);

void marvin_keepup_init(marvin_keepup_t *k, size_t cap);

/* Once a tick (run thread). lost: the ring's overflow count so far. */
marvin_keepup_state_t marvin_keepup_update(marvin_keepup_t *k, uint64_t now_ms, size_t used, unsigned lag_ms, int drained,
                                           uint64_t lost);

/* "the ring is 92 % full (2.9 s behind)" etc. for a log line / stop text; "" while OK. */
void marvin_keepup_why(const marvin_keepup_t *k, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_KEEPUP_H */
