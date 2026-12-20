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

/* The hand-off from a USB thread to a worker (owner 2026-12-19: "the USB thread is only for USB").
 * A bounded byte ring of [len][endpoint][arrival time][data] records, one producer (the thread that
 * reaps the transfers) and one consumer (the thread that parses, writes files, logs). The producer
 * never waits: when the ring has no room the transfer's data is thrown away and counted
 * (overflows / overflow_bytes), so a slow disk or decoder shows as a counted host-side loss instead
 * of a stalled read queue. Only a replay (block = 1: a file read as fast as it goes) waits for room.
 * Used by pinnacle_fpkt_read_loop (cfg ring_bytes) and the app's analog source (pin_asrc_anacap.c).
 * docs/handoff/app-integration.md section 11. */

#ifndef PIN_USBRING_H
#define PIN_USBRING_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pin_usbring pin_usbring_t;

typedef struct {
    size_t cap;                /* bytes */
    size_t used;               /* now */
    size_t max_used;           /* the most it held (bytes, headers included) */
    uint64_t puts, put_bytes;  /* stored */
    uint64_t overflows;        /* transfers thrown away: no room (never waited for) */
    uint64_t overflow_bytes;
    /* how long the producer (the USB thread) was inside pin_usbring_put at most, and how much of that
     * was waiting for the ring's lock (the consumer held it): a held USB thread's cause */
    unsigned max_put_us, max_put_wait_us;
} pin_usbring_stats_t;

#define PIN_USBRING_HEADER 13u   /* per record: u32 len, u8 endpoint, u64 arrival ms */

/* NULL when out of memory or cap is too small for one header. block: 1 = a put waits for room
 * (replay only; never on a USB thread). */
pin_usbring_t *pin_usbring_new(size_t cap, int block);
void pin_usbring_free(pin_usbring_t *r);

/* Stores one transfer's data; 0 stored, -1 thrown away (no room; counted). Never waits unless the
 * ring blocks and is not closing. t_ms: the arrival time (the caller's monotonic clock). */
int pin_usbring_put(pin_usbring_t *r, unsigned ep, const uint8_t *data, size_t len, uint64_t t_ms);

/* Takes the oldest record into *tmp (grown with realloc as needed), waiting up to wait_ms for one.
 * Returns its length; 0 = none (or out of memory: the record stays). ep and t_ms may be NULL.
 * A zero-length record is never stored. One consumer thread only. */
size_t pin_usbring_take(pin_usbring_t *r, uint8_t **tmp, size_t *tmp_cap, unsigned *ep, uint64_t *t_ms,
                        unsigned wait_ms);

/* Empties it and clears closing (counters are kept). */
void pin_usbring_reset(pin_usbring_t *r);
/* closing = 1: a blocked put stops waiting (and drops when there is no room), a waiting take wakes. */
void pin_usbring_close(pin_usbring_t *r);
int pin_usbring_closing(pin_usbring_t *r);
/* Wakes a waiting take (e.g. the producer is done). */
void pin_usbring_wake(pin_usbring_t *r);

size_t pin_usbring_used(pin_usbring_t *r);
void pin_usbring_stats(pin_usbring_t *r, pin_usbring_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* PIN_USBRING_H */
