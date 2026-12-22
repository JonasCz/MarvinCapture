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

/* DV / HDV playout and the virtual deck over our own FPGA image "dvout" (docs/reference/fpga-dv.md#the-dvout-image;
 * section 10 is the start / stop sequence). One implementation for the developer tool (MarvinFpgaTool
 * fw-dv-out) and the app (pin_api.h pin_dvplay_*, MarvinPlayoutDV): the caller opens the unit
 * with our firmware and loads the dvout image (a callback), this runs the link, the virtual deck, the
 * OUT stream and the IT engine until the end, and reports through two callbacks (text lines, progress).
 *
 * Behaviour (owner decisions 2026-12-19):
 *   - FCP batching on: up to 5 tunnel queue-port entries per I2C write (an AV/C answer ~63 ms instead of
 *     ~92 ms, none over the 100 ms budget on hardware); fcp_unbatched turns it off (developer A/B).
 *   - A bus reset stops the stream (IEC 61883-1: the connection is made again by its owner); the virtual
 *     deck keeps running meanwhile, like a real deck whose tape keeps moving: what played during the
 *     interruption is not sent (counted: frames_skipped_resets).
 *   - Root hold-off: link_init's bus reset sets our PHY's RHB, so our node is root (cycle master): an IT
 *     context only fetches with cycle starts (round 13 step 4: the capturing box was root, its link not
 *     yet up, and the IT never ran).
 *   - The producer thread (deck, tape, packetizer, OUT records) never waits for the link lock while it
 *     streams: the link state it needs (connection, bus resets) is published by the pump thread, and the
 *     per-second IT status is read there too. (Round 13: the producer blocked behind the FCP answer of an
 *     AV/C STOP for ~60 ms, longer than the ~49 ms of DV queued ahead, and the image sent ~90 underruns.) */

#ifndef PIN_DVOUT_H
#define PIN_DVOUT_H

#include "pinnacle_device.h"
#include "pinnacle_fx2fw.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PIN_DVOUT_DESIGN     5     /* dvout's design id (register 01; PIN_ITREC_DESIGN_DVOUT) */
#define PIN_DVOUT_MAX_FILES  64

/* exit codes (MarvinFpgaTool's) */
enum {
    PIN_DVOUT_EXIT_OK = 0,
    PIN_DVOUT_EXIT_USAGE = 1,    /* the files (tape) cannot be used */
    PIN_DVOUT_EXIT_DEVICE = 2,   /* set-up or a fatal device error */
    PIN_DVOUT_EXIT_CHECK = 4,    /* ran, but a check failed (framing, underruns while frames were queued, ...) */
    PIN_DVOUT_EXIT_NODATA = 5,   /* nothing was transmitted (no controller connected oPCR[0]) */
};

typedef struct {
    const char *files[PIN_DVOUT_MAX_FILES];
    int nfiles;
    double secs;                 /* > 0: stop this long after the first PLAY (or after the serving began) */
    int play;                    /* the virtual deck's PLAY as soon as the stream runs */
    int channel;                 /* -1: wait for a controller to connect oPCR[0]; else a local broadcast connection */
    unsigned speed;              /* OHCI spd code: 0 S100, 1 S200, 2 S400 */
    unsigned stall_ms;           /* > 0: the OUT writer pauses this long once a second (forced underruns) */
    unsigned queue_ms;           /* OUT data queued on the host, ms; 0 = the core's table (500), short with stall_ms */
    int zero_len, no_debt, no_cycle_match;
    int fcp_unbatched;           /* 1: one queue-port entry per I2C write (developer A/B; default batched) */
} pin_dvout_opts_t;

void pin_dvout_opts_default(pin_dvout_opts_t *o);

typedef enum {
    PIN_DVOUT_ST_PREPARING = 0,  /* tape, image, link */
    PIN_DVOUT_ST_SERVING,        /* the virtual deck is on the bus, nothing transmitted (no connection) */
    PIN_DVOUT_ST_TRANSMITTING,   /* the IT context runs */
    PIN_DVOUT_ST_ENDED,
} pin_dvout_state_t;

typedef struct {
    pin_dvout_state_t state;
    char deck[160];              /* the deck's status: "PLAY  00:10:07:19  file 1/1 a.dv  frames sent 194 ..." */
    unsigned long frames_sent;   /* tape frames (repeats too) put on the stream */
    int controller;              /* node of the AV/C controller, -1 none yet */
    unsigned channel;            /* while transmitting */
    unsigned bus_resets;
    uint64_t frames_skipped_resets; /* frames the deck played while a bus reset kept the stream off */
    unsigned long fcp_commands, fcp_over_budget;
    unsigned fcp_max_ms, fcp_avg_ms;
    uint64_t underruns;          /* the image sent an empty packet for a cycle the host had not filled */
    uint64_t underruns_frames;   /* ... while tape frames (data packets) were queued: a real shortfall */
    int unplugged;               /* the OUT stream's USB events failed with "no device" */
} pin_dvout_progress_t;

typedef struct {
    pinnacle_device_t *dev;      /* open, our firmware answering */
    pinnacle_fx2fw_t *c;
    int (*load_image)(void *user);   /* loads dvout (manifest identity, IFCLK / PRST# per image): an exit code */
    void *load_user;
    volatile int *stop;          /* nonzero: end now (Ctrl-C, pin_dvplay_stop) */
    /* every line of the run's report, with its newline (NULL: none); status 1: a line of the per-second
     * status, 0: the rest (steps, events, summary, RESULT). From any of the run's threads. */
    void (*print)(void *user, int status, const char *line);
    /* the state and counters, about once a second and at changes (NULL: none). From the run's threads. */
    void (*progress)(void *user, const pin_dvout_progress_t *p);
    void *user;
} pin_dvout_host_t;

/* Runs until the files end (after a PLAY), secs, *stop, or a fatal error. Returns PIN_DVOUT_EXIT_*. The
 * report's last line is "RESULT: ..." (OK / FAIL (why) / NO DATA / FAILED (set-up)). why (may be NULL):
 * the reason of a failure, one line. */
int pin_dvout_run(const pin_dvout_host_t *h, const pin_dvout_opts_t *o, char *why, size_t why_cap);

#ifdef __cplusplus
}
#endif

#endif /* PIN_DVOUT_H */
