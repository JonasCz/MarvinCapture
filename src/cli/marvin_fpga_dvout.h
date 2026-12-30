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
/* MarvinFpgaTool fw-dv-out: the developer front of the dvout playout (src/engine/marvin_dvout.c, which the
 * app's marvin_dvplay_* uses too): its options, the checks before the unit is opened, and the run with the
 * report on stdout. marvin_fpga.c runs the image gates, opens the unit (our firmware) and loads the image. */

#ifndef MARVIN_FPGA_DVOUT_H
#define MARVIN_FPGA_DVOUT_H

#include "marvin_dvout.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FW_DV_OUT_DESIGN       MARVIN_DVOUT_DESIGN
#define FW_DV_OUT_DEF_IMAGE    "fpga/dvout/out/dvout.rbf"
#define FW_DV_OUT_MAX_FILES    MARVIN_DVOUT_MAX_FILES

typedef struct {
    marvin_dvout_opts_t run;
    const char *image;           /* the dvout bitstream (default FW_DV_OUT_DEF_IMAGE) */
    int dev_image;               /* an image the manifest does not list (its .lint must pass) */
} fw_dv_out_opts_t;

/* Parses the arguments after "fw-dv-out" (FILE... and options; -d / --debug already removed).
 * 0, or 1 (usage error, message printed). */
int fw_dv_out_parse(int argc, char **argv, fw_dv_out_opts_t *o);

/* Checks before the unit is opened: the files and the image exist, the image's .lint passes and its
 * pad lists are within the dv image's (dvout = dv's PCI pads, FD as input only). 0, or 1 (message
 * printed). The manifest identity gate is the tool's (marvin_fpga.c), run after this. */
int fw_dv_out_check(const fw_dv_out_opts_t *o);

/* Runs the command on the open unit (h->print NULL: stdout). Returns the tool's exit code (0 ok,
 * 2 device, 4 check failed, 5 nothing was transmitted). */
int cmd_fw_dv_out(const marvin_dvout_host_t *h, const fw_dv_out_opts_t *o);

#ifdef __cplusplus
}
#endif

#endif
