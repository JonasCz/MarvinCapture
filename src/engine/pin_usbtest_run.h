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

/* MarvinUSBtest on a unit: the core's bring-up, this build's usbtest image, one step at a time.
 *
 * Threads: the caller's thread does every control request (EP1 commands, SET_INTERFACE, the 1 Hz polls)
 * and calls `live`; pinnacle_fpkt_read_loop runs on a thread of its own (the libusb event loop: it only
 * copies each transfer into a ring); a worker takes the ring and runs pin_fpkt and the verifier. No
 * control request is made from the event loop's thread. */
#ifndef PIN_USBTEST_RUN_H
#define PIN_USBTEST_RUN_H

#include "pin_usbtest_opts.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* what a running step shows, about once a second */
typedef struct {
    unsigned elapsed_ms, duration_ms;
    double avg_mbs, last_mbs;           /* video on the wire: since the start, since the last call */
    uint64_t video_missing, video_cut, video_corrupt, audio_missing, audio_corrupt;
    uint64_t packets_lost, crc_errors;
    unsigned fifo_high_water;
    int audio_ring_pct;                 /* -1: not known */
} pin_usbtest_live_t;

typedef struct {
    const pin_usbtest_opts_t *opts;
    volatile int *stop;                 /* Ctrl-C: ends the bring-up or the step */
    void (*progress)(void *user, const char *what, int percent);   /* the bring-up; may be NULL */
    void (*live)(void *user, const pin_usbtest_live_t *l);         /* may be NULL */
    void *user;
} pin_usbtest_run_cfg_t;

enum {
    PIN_USBTEST_RUN_OK = 0,
    PIN_USBTEST_RUN_ENDED = 1,          /* --stop-on-error: a fault ended the step */
    PIN_USBTEST_RUN_DEVICE = -1,        /* the unit, its firmware or image, or the USB failed */
    PIN_USBTEST_RUN_USAGE = -2,         /* the unit cannot do what the options ask, or a file cannot be made */
    PIN_USBTEST_RUN_CANCELLED = -3,
};

typedef struct pin_usbtest_run pin_usbtest_run_t;

/* Opens the unit opts->device names, makes sure this build's FX2 firmware runs and loads the usbtest
 * image. PIN_USBTEST_RUN_OK and *out, or a negative value with the reason in why (nothing to close). */
int pin_usbtest_run_open(pin_usbtest_run_t **out, const pin_usbtest_run_cfg_t *cfg, char *why, size_t cap);
/* The report's header; thread_boost is known after the first step. No serial numbers. */
const pin_usbtest_info_t *pin_usbtest_run_info(const pin_usbtest_run_t *h);
/* 1: the audio takes the direct route (EP 0x86). */
int pin_usbtest_run_direct(const pin_usbtest_run_t *h);
/* What the queued reads hold at wire_mbs (pin_usbtest_cover_ms), and one line about them. */
double pin_usbtest_run_cover_ms(const pin_usbtest_run_t *h, double wire_mbs);
void pin_usbtest_run_queue_text(const pin_usbtest_run_t *h, char *buf, size_t cap);
/* One step; r is filled in every case. The window that is judged ends at a mark read while the generator
 * runs (also when *stop or a fault ended the step early); without it r->incomplete. PIN_USBTEST_RUN_OK,
 * _ENDED or _DEVICE. */
int pin_usbtest_run_step(pin_usbtest_run_t *h, const pin_usbtest_plan_t *p, pin_usbtest_result_t *r);
/* 0, or -1 when writing the --save-bad file failed (flushes it). */
int pin_usbtest_run_save_check(pin_usbtest_run_t *h);
/* Outputs off (PA3 high), alt 0, the unit closed and unlocked. NULL is allowed. */
void pin_usbtest_run_close(pin_usbtest_run_t *h);

#ifdef __cplusplus
}
#endif

#endif /* PIN_USBTEST_RUN_H */
