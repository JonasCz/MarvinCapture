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
 * Hand-over of a device between holders in this process, and the back-off after failed
 * bring-ups. Hardware-free (pure C + pthreads); the caller does the actual lock calls.
 *
 * Releasing: a holder that is letting a device go without the caller waiting for it (a
 * session closed with marvin_close_async(), marvin_enumerate()'s short GUID probe) registers the
 * device id for that time. A marvin_open() of the same device then does not fail with "in use":
 * its worker waits for the release instead (marvin_handover_wait()), so no thread of the GUI
 * waits for USB.
 *
 * Back-off: a device whose bring-up failed is not brought up again at once by the next
 * session: after n failures in a row the next bring-up waits min(2^(n-1), 30) s, as long as
 * the last failure is less than MARVIN_HANDOVER_FORGET_S ago. A bring-up that worked clears it.
 */

#ifndef MARVIN_HANDOVER_H
#define MARVIN_HANDOVER_H

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_HANDOVER_MAX_DELAY_S 30.0
#define MARVIN_HANDOVER_FORGET_S 120.0

/* The holder of device id starts / stops letting it go. Nested begin/end pairs count. */
void marvin_handover_begin(const char *id);
void marvin_handover_end(const char *id);

/* 1 while some holder in this process is letting device id go. */
int marvin_handover_releasing(const char *id);

/* Runs try_fn(id, user) with the registry locked, so a holder cannot end its release between
 * the attempt and the check: returns try_fn's result, and sets *releasing to whether the
 * device is being released right now (only meaningful when the attempt failed). */
int marvin_handover_try(const char *id, int (*try_fn)(const char *id, void *user), void *user,
                        int *releasing);

/* Waits up to ms for any marvin_handover_end() (or a marvin_handover_kick()); returns at once
 * if one happened since *seen, and updates *seen. Start with *seen = 0. */
void marvin_handover_wait(unsigned *seen, int ms);

/* Wakes every marvin_handover_wait(), e.g. so a waiting worker sees its stop flag. */
void marvin_handover_kick(void);

/* Number of releases still going on (marvin_close_async() closes and probes). */
int marvin_handover_pending(void);

/* Waits up to timeout_ms (< 0: forever) until marvin_handover_pending() is 0; returns the
 * number still pending. */
int marvin_handover_wait_all(int timeout_ms);

/* Bring-up outcomes of device id at time now (seconds, any monotonic clock). */
void marvin_handover_failed(const char *id, double now);
void marvin_handover_succeeded(const char *id);

/* Seconds the next bring-up of device id should wait at time now, measured from the last
 * failure; 0 for none. */
double marvin_handover_backoff_s(const char *id, double now);

/* Test hook: forgets every failure. */
void marvin_handover_reset(void);

#ifdef __cplusplus
}
#endif

#endif
