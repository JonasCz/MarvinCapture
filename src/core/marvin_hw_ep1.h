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

/* EP 0x81 with two users (docs/reference/core-runtime.md#usb-threads). Our FX2 firmware answers the EP1 commands
 * there, and while an acap / araw stream runs on the CPU audio route it also sends the audio packets there
 * (first byte 0x71). Normally a command reads its reply itself (a synchronous transfer). While the read loop
 * (marvin_hw_fpkt.c) keeps reads queued on EP 0x81 no one else may read: the loop hands every packet that is no
 * audio to marvin_hw_ep1_put, and the command waits for it in marvin_hw_ep1_in.
 *
 * No reply is lost at the hand-over, whatever the timing:
 *   - begin waits until no synchronous read is under way (one could take the first packet for itself, or give
 *     up while its reply goes to the loop);
 *   - what the loop's last (cancelled) reads brought stays queued here after end, and marvin_hw_ep1_in looks
 *     there first; a command that waits when the loop ends goes on with a synchronous read for the rest of
 *     its time. So a loop that dies (unplugged, transfer error) never strands a command: the synchronous read
 *     then says what is wrong.
 *
 * Locking: one mutex, held for the queue only, never across a libusb call, never while another lock is
 * taken. marvin_hw_ep1_put runs under the read loop's own mutex (order: loop, then this one).
 *
 * One command at a time (the EP1 client is not thread-safe); put, begin and end from any thread. No libusb
 * here: the transfers are the caller's. */

#ifndef MARVIN_HW_EP1_H
#define MARVIN_HW_EP1_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct marvin_hw_ep1 marvin_hw_ep1_t;

/* One reference. NULL when out of memory. */
marvin_hw_ep1_t *marvin_hw_ep1_new(void);
marvin_hw_ep1_t *marvin_hw_ep1_ref(marvin_hw_ep1_t *e);
void marvin_hw_ep1_unref(marvin_hw_ep1_t *e);

/* The transfers of marvin_hw_ep1_in. read: one packet from EP 0x81, synchronous: 0 a packet, 1 timeout, -1
 * error. pump: handles USB events for about ms (needed when the command comes from the read loop's own thread,
 * its tick: nobody else would complete the reads). */
typedef struct {
    int (*read)(void *user, unsigned char *buf, int cap, int *got, unsigned timeout_ms);
    void (*pump)(void *user, unsigned ms);
    void *user;
} marvin_hw_ep1_io_t;

/* The next packet that is no audio packet of the loop's: 0 with *got, 1 timeout, -1 error (read's). With no
 * loop running it may be an audio packet too (one left over: the caller skips it). */
int marvin_hw_ep1_in(marvin_hw_ep1_t *e, const marvin_hw_ep1_io_t *io, unsigned char *buf, int cap, int *got,
                     unsigned timeout_ms);

/* The read loop: before its first read on EP 0x81 is submitted, on the thread that handles its events; and
 * after the last one completed. left: reads that never came back and may still take a packet (it is handed
 * over with marvin_hw_ep1_put when they do): from then on marvin_hw_ep1_in looks for that while it reads. */
void marvin_hw_ep1_begin(marvin_hw_ep1_t *e);
void marvin_hw_ep1_end(marvin_hw_ep1_t *e, unsigned left);
/* A packet of EP 0x81 that is no audio (longer than 64 bytes: cut). Never waits; the oldest of 32 is dropped
 * when nobody takes them. */
void marvin_hw_ep1_put(marvin_hw_ep1_t *e, const unsigned char *data, int len);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_HW_EP1_H */
