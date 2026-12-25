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

#ifndef PIN_FOLDLOG_H
#define PIN_FOLDLOG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PIN_FOLD_EVERY_MS 60000u
#define PIN_FOLD_KINDS 16       /* kinds told apart; the rest are counted together as "other" */
#define PIN_FOLD_KEY 4          /* bytes of an answer that tell its kind */
#define PIN_FOLD_LINE 1024      /* bytes that hold every line made here */

typedef struct {
    uint8_t key[PIN_FOLD_KEY];
    unsigned len;
    unsigned n, min_ms, max_ms;
    unsigned long long sum_ms;
} pin_fold_kind_t;

/* Zeroed: empty. */
typedef struct {
    pin_fold_kind_t kind[PIN_FOLD_KINDS + 1];   /* the last one: other */
    int kinds;
    unsigned long long t0_ms;   /* the first one of this stretch */
    unsigned n;
} pin_fold_times_t;

/* One answer; key: its first bytes (len 0: no kinds, just times). */
void pin_fold_time(pin_fold_times_t *f, unsigned long long now_ms, const uint8_t *key, unsigned len, unsigned ms);
/* The stretch is over (PIN_FOLD_EVERY_MS since its first one). */
int pin_fold_due(const pin_fold_times_t *f, unsigned long long now_ms);
/* "0c 20 c3 75 x59 31/47/94 ms, 0c 20 51 71 x3 47/47/62 ms", and starts afresh. 0 (out "") when there was none. */
int pin_fold_take(pin_fold_times_t *f, char *out, size_t cap);

#define PIN_FOLD_MSGS 16

typedef struct {
    struct {
        const void *id;
        unsigned long long t_ms;    /* when it was last let through */
        unsigned more;
    } m[PIN_FOLD_MSGS];
} pin_fold_msgs_t;

/* A message (id: what it is, whatever its numbers say): 1 to log it, with *more how many like it were not since the
 * last one that was; 0 to leave it out. One of a kind per PIN_FOLD_EVERY_MS. */
int pin_fold_msg(pin_fold_msgs_t *f, unsigned long long now_ms, const void *id, unsigned *more);

#ifdef __cplusplus
}
#endif

#endif /* PIN_FOLDLOG_H */
