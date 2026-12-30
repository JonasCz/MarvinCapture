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
 * Log lines that would come again and again, folded into one: response times by what was answered
 * (count, shortest / mean / longest) over a stretch of time, and messages that repeat (the first, then how
 * many more). No clock and no output of its own; not thread-safe, one per writer or under its lock.
 */

#ifndef MARVIN_FOLDLOG_H
#define MARVIN_FOLDLOG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_FOLD_EVERY_MS 60000u
#define MARVIN_FOLD_KINDS 16    /* kinds told apart; the rest are counted together as "other" */
#define MARVIN_FOLD_KEY 4       /* bytes of an answer that tell its kind */
#define MARVIN_FOLD_LINE 1024   /* bytes that hold every line made here */

typedef struct {
    uint8_t key[MARVIN_FOLD_KEY];
    unsigned len;
    unsigned n, min_ms, max_ms;
    unsigned long long sum_ms;
} marvin_fold_kind_t;

/* Zeroed: empty. */
typedef struct {
    marvin_fold_kind_t kind[MARVIN_FOLD_KINDS + 1];  /* the last one: other */
    int kinds;
    unsigned long long t0_ms;   /* the first one of this stretch */
    unsigned n;
} marvin_fold_times_t;

/* One answer; key: its first bytes (len 0: no kinds, just times). */
void marvin_fold_time(marvin_fold_times_t *f, unsigned long long now_ms, const uint8_t *key, unsigned len, unsigned ms);
/* The stretch is over (MARVIN_FOLD_EVERY_MS since its first one). */
int marvin_fold_due(const marvin_fold_times_t *f, unsigned long long now_ms);
/* "0c 20 c3 75 x59 31/47/94 ms, 0c 20 51 71 x3 47/47/62 ms", and starts afresh. 0 (out "") when there was none. */
int marvin_fold_take(marvin_fold_times_t *f, char *out, size_t cap);

#define MARVIN_FOLD_MSGS 16

typedef struct {
    struct {
        const void *id;
        unsigned long long t_ms;    /* when it was last let through */
        unsigned more;
    } m[MARVIN_FOLD_MSGS];
} marvin_fold_msgs_t;

/* A message (id: what it is, whatever its numbers say): 1 to log it, with *more how many like it were not since the
 * last one that was; 0 to leave it out. One of a kind per MARVIN_FOLD_EVERY_MS. */
int marvin_fold_msg(marvin_fold_msgs_t *f, unsigned long long now_ms, const void *id, unsigned *more);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_FOLDLOG_H */
