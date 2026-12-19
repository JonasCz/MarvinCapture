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

/* MarvinFpgaTool fw-dv-out: DV / HDV playout and the virtual deck over our own FPGA image "dvout"
 * (docs/handoff/phase3-dv-playout.md, section 10 is the start / stop sequence). The command lives in
 * marvin_fpga_dvout.c; marvin_fpga.c parses nothing of it, runs the image gates and opens the unit
 * (our firmware), then calls cmd_fw_dv_out with the open unit and a callback for the image load. */

#ifndef MARVIN_FPGA_DVOUT_H
#define MARVIN_FPGA_DVOUT_H

#include "pinnacle_device.h"
#include "pinnacle_fx2fw.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FW_DV_OUT_DESIGN       5     /* dvout's design id (register 01; PIN_ITREC_DESIGN_DVOUT) */
#define FW_DV_OUT_DEF_IMAGE    "fpga/dvout/out/dvout.rbf"
#define FW_DV_OUT_MAX_FILES    64

typedef struct {
    const char *files[FW_DV_OUT_MAX_FILES];
    int nfiles;
    double secs;                 /* > 0: stop after this many seconds of transmitting */
    int play;                    /* --play: the virtual deck's PLAY as soon as the stream runs */
    int channel;                 /* -1: wait for a controller to connect oPCR[0]; else a local broadcast connection */
    unsigned speed;              /* OHCI spd code: 0 S100, 1 S200, 2 S400 */
    unsigned stall_ms;           /* > 0: the OUT writer pauses this long once a second */
    int zero_len, no_debt, no_cycle_match;
    int fcp_batch;               /* --fcp-batch: queue-port entries batched per I2C write (hardware A/B; default off) */
    const char *image;           /* the dvout bitstream (default FW_DV_OUT_DEF_IMAGE) */
    int dev_image;               /* an image the manifest does not list (its .lint must pass) */
} fw_dv_out_opts_t;

/* What marvin_fpga.c hands in: the open unit (our firmware answering), and the image load with the
 * tool's load path (manifest identity, IFCLK / PRST# per image, progress; returns the tool's exit code). */
typedef struct {
    pinnacle_device_t *dev;
    pinnacle_fx2fw_t *c;
    int (*load_image)(void *user, const fw_dv_out_opts_t *o);
    void *load_user;
    volatile int *stop;          /* set by the tool's SIGINT / SIGTERM handler */
} fw_dv_out_host_t;

/* Parses the arguments after "fw-dv-out" (FILE... and options; -d / --debug already removed).
 * 0, or 1 (usage error, message printed). */
int fw_dv_out_parse(int argc, char **argv, fw_dv_out_opts_t *o);

/* Checks before the unit is opened: the files and the image exist, the image's .lint passes and its
 * pad lists are within the dv image's (dvout = dv's PCI pads, FD as input only). 0, or 1 (message
 * printed). The manifest identity gate is the tool's (marvin_fpga.c), run after this. */
int fw_dv_out_check(const fw_dv_out_opts_t *o);

/* Runs the command on the open unit. Returns the tool's exit code (0 ok, 2 device, 4 check failed,
 * 5 nothing was transmitted). */
int cmd_fw_dv_out(const fw_dv_out_host_t *h, const fw_dv_out_opts_t *o);

#ifdef __cplusplus
}
#endif

#endif
