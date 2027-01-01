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

/* What the rewind before a capture tells about how the deck winds: the deck's answers (TIME CODE, ABSOLUTE TRACK NUMBER) are collected while it rewinds,
 * and turned into the speed of REW, how it gets up to it and how it slows down towards the tape's start (marvin_deckmodel.h), so that the first retry
 * knows them. Not in it: how far the deck runs on after PLAY (this wind ends at the tape's start).
 *
 * Only speeds are taken from it, each between two answers that follow each other; where the numbers jump (another recording) or stand still (blank
 * tape) there is a gap. Track numbers are taken if there are enough: they count tape, whatever speed it was recorded at. TIME CODE is taken for
 * that of an SP tape. Pure logic, no I/O. */
#ifndef MARVIN_REWLEARN_H
#define MARVIN_REWLEARN_H

#include "marvin_deckmodel.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_REWLEARN_MAX 1024    /* answers kept of each kind: more than 10 min of them */

typedef struct {
    double t[MARVIN_REWLEARN_MAX], x[MARVIN_REWLEARN_MAX];  /* when, and s of tape (track numbers: of SP tape) */
    uint8_t bf[MARVIN_REWLEARN_MAX];
    int n;
} marvin_rewlearn_list_t;

typedef struct {
    int active;
    double cmd_t;               /* the command to rewind */
    marvin_rewlearn_list_t tc, atn;
} marvin_rewlearn_t;

typedef struct {
    int speeds;                 /* so many were measured, 0: nothing was learned */
    int by_track;               /* from track numbers, else TIME CODE */
    double full;                /* the fastest it kept up, x real time, SP tape */
    double full_s;              /* ... for so long */
    double start;               /* s from the command until the tape moved, < 0 not seen */
} marvin_rewlearn_result_t;

/* REW goes out. */
void marvin_rewlearn_begin(marvin_rewlearn_t *r, double now);
/* Answers that came at `now`; nothing when not active. tc_s: the timecode in seconds; atn signed (dv_subcode_track_signed()). */
void marvin_rewlearn_tc(marvin_rewlearn_t *r, double now, double tc_s);
void marvin_rewlearn_track(marvin_rewlearn_t *r, double now, int32_t atn, int bf);
/* The tape is at its start: what it told goes into l. Ends it. */
marvin_rewlearn_result_t marvin_rewlearn_end(marvin_rewlearn_t *r, double now, marvin_dm_learned_t *l);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_REWLEARN_H */
