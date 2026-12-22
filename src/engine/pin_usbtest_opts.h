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

/* MarvinUSBtest, hardware-free: the command line, what each step programs into the image, how much of
 * a forced stall the queued reads cover, and the end-of-step accounting. The device run is
 * pin_usbtest_run.h. */
#ifndef PIN_USBTEST_OPTS_H
#define PIN_USBTEST_OPTS_H

#include "pin_fpkt.h"
#include "pin_usbtest.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PIN_USBTEST_MAX_STEPS      32u
#define PIN_USBTEST_SOAK_MBS       23.0
#define PIN_USBTEST_STALL_EVERY_MS 1000u
#define PIN_USBTEST_AUDIO_HZ       48000u
#define PIN_USBTEST_FLAT_MBS       45.0     /* assumed for "flat out" where a rate is needed up front */
#define PIN_USBTEST_FIFO_BYTES     5632u    /* the image's video FIFO (acap_fifo, BIG = 1) */

enum { PIN_USBTEST_ROUTE_AUTO = 0, PIN_USBTEST_ROUTE_CPU, PIN_USBTEST_ROUTE_DIRECT };

typedef struct {
    double rates[PIN_USBTEST_MAX_STEPS];    /* MB/s on the wire, 0: flat out */
    unsigned nrates;                        /* 0: the default steps */
    unsigned step_ms;                       /* --time, 0: PIN_USBTEST_STEP_MS */
    unsigned soak_ms;                       /* --soak, 0: none */
    int burst;
    unsigned pattern;
    int route;
    int no_audio;
    unsigned audio_hz;
    unsigned stall_ms, stall_every_ms;      /* 0: no forced stall */
    unsigned queue_ms, transfer_bytes;      /* 0: the acap queue policy */
    int i2c_load, stop_on_error, debug, help;
    const char *json, *save_bad, *device;   /* NULL: none */
} pin_usbtest_opts_t;

/* "90", "90s", "5m", "1.5h" -> milliseconds (1 ms .. 24 days). 0, or -1. */
int pin_usbtest_parse_time(const char *s, unsigned *ms);
/* "9,23,max": MB/s above 0 up to 48, "max" / "flat" / "0" for flat out. The count, or -1. */
int pin_usbtest_parse_rates(const char *s, double *out, unsigned max);
/* argv[1..]. 0, or -1 with the reason in err (a usage error). --help sets o->help and stops there. */
int pin_usbtest_opts_parse(int argc, char **argv, pin_usbtest_opts_t *o, char *err, size_t cap);

typedef struct {
    pin_usbtest_gen_cfg_t gen;      /* registers 20-2a */
    double wire_mbs;                /* 0: flat out */
    const char *stands_for;         /* "" for a rate that is none of the default steps */
    unsigned duration_ms;
} pin_usbtest_plan_t;

/* The steps the options ask for, into out[PIN_USBTEST_MAX_STEPS]; returns their number. */
size_t pin_usbtest_plan(const pin_usbtest_opts_t *o, pin_usbtest_plan_t *out);

/* Milliseconds of the stream the queued reads hold: the video reads (bytes, both endpoints together) at
 * wire_mbs (0: PIN_USBTEST_FLAT_MBS), and the audio reads' audio_reads_ms (0: no audio reads); the
 * smaller of the two. */
double pin_usbtest_cover_ms(uint64_t video_bytes, double wire_mbs, double audio_reads_ms);
/* What the audio reads hold, ms: CPU route `transfers` reads of one packet each, direct route of
 * eight. hz 0: no audio. */
double pin_usbtest_audio_reads_ms(int direct, unsigned transfers, unsigned hz);
/* "forced stall 500 ms: the queue covers 420 ms (84 %)" (with a warning when it covers all of it),
 * as snprintf. */
int pin_usbtest_stall_text(unsigned stall_ms, double cover_ms, char *buf, size_t cap);

/* ---- the unit's counters over one step ---- */

typedef struct {
    int have_start, have_end;               /* have_end: the mark was read */
    uint32_t dropped_start, dropped_end;    /* registers 10-13, at the start and the mark */
    uint32_t cut, records, samples;         /* 34-3f at the mark: the image starts them at 0 with the generator */
    unsigned fifo_high_water;               /* 30-31, the most of all reads */
    unsigned wait_ticks;                    /* 32-33, the most of all reads */
    int have_ring;                          /* AUDIO STATUS was read */
    unsigned ring_max, ring_size;           /* packets */
} pin_usbtest_unit_t;

/* Registers 30-33 as read (reading clears them). */
void pin_usbtest_unit_peaks(pin_usbtest_unit_t *u, const uint8_t r30[4]);
/* Registers 34-3f as read: cut, records, samples. */
void pin_usbtest_unit_counters(const uint8_t r34[12], uint32_t *cut, uint32_t *records, uint32_t *samples);

/* The end of a step: the generator goes on until the verifier has passed the mark. */
enum { PIN_USBTEST_DRAIN_WAIT = 0, PIN_USBTEST_DRAIN_DONE, PIN_USBTEST_DRAIN_QUIET, PIN_USBTEST_DRAIN_TIMEOUT };
/* Whether to go on waiting: passed (pin_usbtest_passed), quiet_ms since the last data, elapsed_ms since
 * the mark. After QUIET or TIMEOUT what is missing up to the mark is lost. */
int pin_usbtest_drain(int passed, uint64_t quiet_ms, uint64_t elapsed_ms, unsigned stall_ms);
/* pin_fpkt's time limit for a missing packet: above a forced stall. */
unsigned pin_usbtest_packet_timeout_ms(unsigned stall_ms);

/* ---- did the generator make what was asked ---- */

typedef struct {
    const pin_usbtest_gen_cfg_t *gen;       /* gen->audio: audio was on */
    double ms;                              /* from the 04 = 3 write to the mark */
    double slack_ms;                        /* what the two register accesses leave open of ms */
    uint32_t cut, records, samples;         /* registers 34-3f at the mark */
    uint32_t cut_max;                       /* register 34 again after it: each counter is latched when its
                                             * own low byte is read, so cut is older than records */
    const pin_usbtest_stats_t *got;         /* the verifier, finished against the mark */
    int past_mark;                          /* pin_usbtest_t.past_mark */
} pin_usbtest_made_t;

/* Records and samples the settings give in ms (records: paced only, else 0). */
double pin_usbtest_expected_records(const pin_usbtest_gen_cfg_t *g, double ms);
double pin_usbtest_expected_samples(const pin_usbtest_gen_cfg_t *g, double ms);
/* 0 and why "", or -1 and what is wrong: nothing made, counters below what arrived, CUT records that do
 * not agree with register 34, records not within 2 % (paced) or samples not within 1 % of rate x time
 * (plus 20 ms and slack_ms). */
int pin_usbtest_made(const pin_usbtest_made_t *m, char *why, size_t cap);

/* The verifier's, the transport's and the unit's counts into the result (after pin_usbtest_finish and
 * pin_fpkt_flush). */
void pin_usbtest_account(pin_usbtest_result_t *r, const pin_usbtest_stats_t *v, const pin_fpkt_stats_t *f,
                         const pin_usbtest_unit_t *u);
/* Counts a USB / device error; the first text is kept. */
void pin_usbtest_usb_error(pin_usbtest_result_t *r, const char *text);

#ifdef __cplusplus
}
#endif

#endif /* PIN_USBTEST_OPTS_H */
