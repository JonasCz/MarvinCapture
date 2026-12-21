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
 * Dropped frames by cause, for the log: the session counts each dropped frame here beside
 * frames_dropped / write_dropped, logs a line per drop with the cause and a hint at what is
 * wrong (pin_session.c log_drop()), and one summary line when a capture ends. The counters
 * themselves are in pin_api.h ("frames_dropped"); this only says why. Pure, no state.
 */

#ifndef PIN_DROP_LOG_H
#define PIN_DROP_LOG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PIN_DROP_TRANSIT = 0,  /* DV / HDV: whole frames that never arrived (the DBC / DIF numbering) */
    PIN_DROP_EMPTY,        /* DV: a frame with >= 90 % of its blocks missing, written zero-padded */
    PIN_DROP_UNPARSED,     /* DV: a unit of neither 10 nor 12 DIF sequences, no file takes it */
    PIN_DROP_HDV_GATE,     /* HDV: a picture before a file's first sequence header, after a format change */
    PIN_DROP_ANALOG_SHORT, /* analog: a frame that came short (records lost on USB / in the FPGA), repeated */
    PIN_DROP_ANALOG_LOST,  /* analog: no frame for the slot, records / packets were lost on the way meanwhile */
    PIN_DROP_ANALOG_MISSING, /* analog: the decoder made no frame (the counter ran on), repeated */
    PIN_DROP_ANALOG_SIGNAL,  /* analog: the same, where the source's sync changed (pin_signal_gap.h) */
    PIN_DROP_ANALOG_DAMAGED, /* analog: too many rows missing / bad at the source (no transport loss), repeated */
    PIN_DROP_CAUSES
} pin_drop_cause_t;

typedef struct {
    uint64_t n[PIN_DROP_CAUSES];
    uint64_t mended;       /* PIN_DROP_TRANSIT frames a retry re-read: in the file after all */
    uint64_t write_queue;  /* video units the full disk writer queue refused (write_dropped) */
    uint64_t file_repeat;  /* HDV MOV / MKV, DV H.264 / HEVC: frames the file repeated for a lost one */
} pin_drop_counts_t;

/* What happened, short: "lost in transit", "arrived nearly empty", ... Never NULL. */
const char *pin_drop_cause_text(pin_drop_cause_t cause);

/* What is likely wrong, one sentence ending in '.'. prev_tape_err (DV transit losses): the
 * frame just before the hole had tape errors (STA / audio errors), which points at the tape
 * rather than the FireWire / USB link; ignored for the other causes. Never NULL. */
const char *pin_drop_hint(pin_drop_cause_t cause, int prev_tape_err);

/* The frames still counted as dropped: all causes, less the mended ones. */
uint64_t pin_drop_total(const pin_drop_counts_t *c);

/* One line without a newline: "12 dropped: 5 lost in transit (2 re-read by retry), 1 arrived
 * nearly empty, 4 refused by the full disk queue". Only the causes that happened. "" (and 0)
 * when there was nothing at all, mended ones included. Returns pin_drop_total(). */
uint64_t pin_drop_summary(const pin_drop_counts_t *c, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
