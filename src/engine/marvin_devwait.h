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
 * Timing of a device lookup that may meet other processes doing the same. Hardware-free.
 *
 * Finding a unit by its serial (the 1394 GUID) means opening each free unit for a moment to
 * read it: the GUID is not in a USB string descriptor, it takes a vendor transfer on the
 * claimed interface. Several processes started at the same moment for different units (two
 * MarvinCaptureCLI -d <serial>) then each find the others' units briefly held. So:
 *
 *   - Start delay: a lookup by serial first waits a short time derived from the serial asked
 *     for (marvin_devwait_start_delay_ms()), so lookups for different units mostly probe at
 *     different times. Deterministic: the same serial always gets the same slot.
 *   - Retry: a unit held by someone else that has not said who it is (no GUID in its lock
 *     record yet: another process probing it, or a session just starting on it) is asked
 *     again after MARVIN_DEVWAIT_STEP_MS, until a time limit (marvin_devwait_again()). After that,
 *     the lookup ends with a clear "in use" instead of waiting on.
 */

#ifndef MARVIN_DEVWAIT_H
#define MARVIN_DEVWAIT_H

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_DEVWAIT_SLOTS 6       /* start delay slots 0 .. SLOTS-1 */
#define MARVIN_DEVWAIT_SLOT_MS 200   /* worst case (SLOTS-1) * SLOT_MS = 1 s */
#define MARVIN_DEVWAIT_STEP_MS 100   /* between two attempts */
#define MARVIN_DEVWAIT_LOOKUP_S 4.0  /* a serial lookup waits this long for busy units */
#define MARVIN_DEVWAIT_LOCK_S 1.5    /* marvin_open() waits this long for a briefly held lock */

/* The start delay slot of a lookup for want (0 .. MARVIN_DEVWAIT_SLOTS-1): a hash of the
 * string, letter case ignored (serials match case-insensitively). 0 for NULL, "" and "first":
 * no specific unit asked for, nothing to wait for. */
unsigned marvin_devwait_slot(const char *want);

/* marvin_devwait_slot(want) * MARVIN_DEVWAIT_SLOT_MS. */
unsigned marvin_devwait_start_delay_ms(const char *want);

/* 1 to try again: something was busy in the last attempt and elapsed_s (since the first
 * attempt) is still below limit_s. 0 to give up (nothing busy: the answer is final). */
int marvin_devwait_again(double elapsed_s, double limit_s, int busy);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_DEVWAIT_H */
