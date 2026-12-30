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
 * Analog: whether a frame the decoder never made (the assembler repeated the one before for it)
 * fell where the source's sync changed (a player stopping or starting, the signal lost or
 * regained) or elsewhere. At a sync change the decoder makes no frame for a moment (its vertical
 * loop waits for the new sync, a field slips, docs/reference/analog.md "Signal changes"). Both are dropped
 * frames; this only picks the cause the log gives, so a signal change is not blamed on an
 * unstable source or on USB.
 *
 * Such a frame is a signal gap when the decoder was unlocked or not interlaced at the last status
 * poll, or the lock / interlace bits changed within MARVIN_SIGGAP_AFTER_S before it. The poll runs
 * every 250 ms, so a gap often arrives before the poll that sees the change: a frame outside
 * those cases waits up to MARVIN_SIGGAP_BEFORE_S for a change, and is not a signal gap if none comes.
 * Pure: the caller passes the time, and holds whatever lock guards it.
 */

#ifndef MARVIN_SIGNAL_GAP_H
#define MARVIN_SIGNAL_GAP_H

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_SIGGAP_AFTER_S  1.0 /* a missing frame this soon after a change is a signal gap */
#define MARVIN_SIGGAP_BEFORE_S 0.6 /* ...and one this soon before it (two polls and a bit) */
#define MARVIN_SIGGAP_PENDING  64  /* frames waiting for a change; more are decided at once */

typedef struct {
    int polled;             /* a status poll was seen */
    int locked, interlaced; /* as last polled */
    double change_s;        /* when the lock or interlace bits last changed; < 0 never */
    int npend;
    double pend_s[MARVIN_SIGGAP_PENDING];
} marvin_siggap_t;

void marvin_siggap_init(marvin_siggap_t *g);

/* A decoder status poll at time now. Returns how many waiting frames turned out to be signal
 * gaps (the bits changed within MARVIN_SIGGAP_BEFORE_S after them). */
int marvin_siggap_status(marvin_siggap_t *g, double now, int locked, int interlaced);

/* A frame the decoder never made, at time now: 1 a signal gap, 0 it waits (see
 * marvin_siggap_expire()). With the waiting list full, -1: not a signal gap, decided now. */
int marvin_siggap_missing(marvin_siggap_t *g, double now);

/* Waiting frames older than MARVIN_SIGGAP_BEFORE_S with no change after them: removed and returned,
 * as frames that are not signal gaps. */
int marvin_siggap_expire(marvin_siggap_t *g, double now);

/* Everything waiting, removed and returned as not signal gaps (the capture ends, the input changes). */
int marvin_siggap_flush(marvin_siggap_t *g);

#ifdef __cplusplus
}
#endif

#endif
