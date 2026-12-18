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

/* MarvinPlayoutAnalog's command line (docs/playout-analog.md). Pure: no device, no FFmpeg. */

#ifndef POUT_ANALOG_OPTS_H
#define POUT_ANALOG_OPTS_H

#include "pinnacle_render.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    pinnacle_render_config_t rc;
    int std_given;          /* --std given; else from the input's frame height */
    int field_order_given;  /* --field-order given; else from the input */
    const char *input;      /* file, "-" = stdin; NULL with --bars */
    const char *device;     /* -d: a device id (usb:2-1) or a serial (label digits or 16 hex); NULL = the first free
                             * device with analog outputs */
    int loop;               /* play the file over and over */
    double hold_s;          /* after the end, keep the last frame up this long (-1 = until Ctrl-C) */
    double duration_s;      /* stop after this much output (0 = no limit) */
    unsigned queue;         /* video transfers at the device; parse sets the default (below) */
    unsigned prebuffer;     /* frames read ahead before starting */
    int debug, quiet, help, version;
    int list_devices;       /* --list-devices: print the device list and exit (no INPUT needed) */
} pout_analog_opts_t;

/* --queue defaults: a file or --bars, stdin */
#define POUT_ANALOG_QUEUE_FILE 8
#define POUT_ANALOG_QUEUE_STDIN 4

void pout_analog_opts_defaults(pout_analog_opts_t *o);

/* argv without the program name. 0 ok, -1 with err filled. */
int pout_analog_opts_parse(pout_analog_opts_t *o, int argc, const char *const *argv, char *err,
                           size_t err_cap);

/* --std / --wss names, also used in messages */
int pout_analog_parse_std(const char *s, pinnacle_std_t *out);
const char *pout_analog_help_text(void);

#ifdef __cplusplus
}
#endif

#endif /* POUT_ANALOG_OPTS_H */
