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
/* MarvinFpgaTool fw-dv-out: options and checks; the run is pin_dvout_run (src/engine/pin_dvout.c). */

#include "marvin_fpga_dvout.h"

#include "pin_fpkt.h"
#include "pin_pci.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ arguments */

int fw_dv_out_parse(int argc, char **argv, fw_dv_out_opts_t *o)
{
    memset(o, 0, sizeof(*o));
    pin_dvout_opts_default(&o->run);
    o->image = FW_DV_OUT_DEF_IMAGE;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        char *e = NULL;
        if (!strcmp(a, "--play")) {
            o->run.play = 1;
        } else if (!strcmp(a, "--zero-len")) {
            o->run.zero_len = 1;
        } else if (!strcmp(a, "--no-debt")) {
            o->run.no_debt = 1;
        } else if (!strcmp(a, "--no-cycle-match")) {
            o->run.no_cycle_match = 1;
        } else if (!strcmp(a, "--dev-image")) {
            o->dev_image = 1;
        } else if (!strcmp(a, "--fcp-batch")) {
            o->run.fcp_unbatched = 0;     /* the default since 2026-12-19; kept for old scripts */
        } else if (!strcmp(a, "--no-fcp-batch")) {
            o->run.fcp_unbatched = 1;
        } else if (!strcmp(a, "--secs") || !strcmp(a, "--channel") || !strcmp(a, "--speed") ||
                   !strcmp(a, "--stall-ms") || !strcmp(a, "--queue-ms") || !strcmp(a, "--image")) {
            if (!v) {
                fprintf(stderr, "error: %s needs a value\n", a);
                return 1;
            }
            i++;
            if (!strcmp(a, "--secs")) {
                o->run.secs = strtod(v, &e);
                if (*e || o->run.secs <= 0 || o->run.secs > 86400) {
                    fprintf(stderr, "error: --secs N (0 < N <= 86400)\n");
                    return 1;
                }
            } else if (!strcmp(a, "--channel")) {
                long ch = strtol(v, &e, 10);
                if (*e || ch < 0 || ch > 63) {
                    fprintf(stderr, "error: --channel 0..63\n");
                    return 1;
                }
                o->run.channel = (int)ch;
            } else if (!strcmp(a, "--speed")) {
                if (!strcmp(v, "s100")) o->run.speed = 0;
                else if (!strcmp(v, "s200")) o->run.speed = 1;
                else if (!strcmp(v, "s400")) o->run.speed = 2;
                else {
                    fprintf(stderr, "error: --speed s100|s200|s400\n");
                    return 1;
                }
            } else if (!strcmp(a, "--queue-ms")) {
                long ms = strtol(v, &e, 10);
                if (*e || ms < 10 || ms > 500) {
                    fprintf(stderr, "error: --queue-ms 10..500\n");
                    return 1;
                }
                o->run.queue_ms = (unsigned)ms;
            } else if (!strcmp(a, "--stall-ms")) {
                long ms = strtol(v, &e, 10);
                if (*e || ms < 1 || ms > 900) {
                    fprintf(stderr, "error: --stall-ms 1..900\n");
                    return 1;
                }
                o->run.stall_ms = (unsigned)ms;
            } else {
                o->image = v;
            }
        } else if (a[0] == '-' && a[1] == '-') {
            fprintf(stderr, "error: unknown option %s for fw-dv-out (--help)\n", a);
            return 1;
        } else {
            if (o->run.nfiles >= FW_DV_OUT_MAX_FILES) {
                fprintf(stderr, "error: fw-dv-out: at most %d files\n", FW_DV_OUT_MAX_FILES);
                return 1;
            }
            o->run.files[o->run.nfiles++] = a;
        }
    }
    if (!o->run.nfiles) {
        fprintf(stderr, "error: fw-dv-out FILE... [--secs N] [--play] [--channel N] [--speed s100|s200|s400] "
                        "[--stall-ms N] [--queue-ms N] [--zero-len] [--no-debt] [--no-cycle-match] [--no-fcp-batch] [--image PATH]\n");
        return 1;
    }
    return 0;
}

static int fdo_readable(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    fclose(f);
    return 1;
}

int fw_dv_out_check(const fw_dv_out_opts_t *o)
{
    for (int i = 0; i < o->run.nfiles; i++)
        if (!fdo_readable(o->run.files[i])) {
            fprintf(stderr, "error: fw-dv-out: cannot read %s\n", o->run.files[i]);
            return 1;
        }
    if (!fdo_readable(o->image)) {
        fprintf(stderr, "error: fw-dv-out: the dvout image %s does not exist (build fpga/dvout first, or --image "
                        "PATH)\n", o->image);
        return 1;
    }
    /* dvout drives the dv image's PCI pads and never FD (FD is an input): its pad lists must be within
     * the dv image's own (pin_pci_lint_dv_ok); --force does not apply to PCI images */
    pin_fpkt_lint_t lt;
    char why[200];
    int lr = pin_fpkt_lint_read(o->image, &lt);
    if (lr != PIN_FPKT_LINT_OK) {
        fprintf(stderr, "error: fw-dv-out: not loaded: %s (%s)\n", pin_fpkt_lint_text(lr), o->image);
        return 1;
    }
    if (!pin_pci_lint_dv_ok(&lt, why, sizeof(why))) {
        fprintf(stderr, "error: fw-dv-out: not loaded: the pad lists are not within the dv image's: %s\n", why);
        return 1;
    }
    fprintf(stderr, "Pad lists are within the dv image's own (dvout: FD input only)\n");
    return 0;
}

static void fdo_print_stdout(void *user, int status, const char *line)
{
    (void)user;
    (void)status;
    fputs(line, stdout);
}

int cmd_fw_dv_out(const pin_dvout_host_t *h, const fw_dv_out_opts_t *o)
{
    pin_dvout_host_t hh = *h;
    if (!hh.print)
        hh.print = fdo_print_stdout;
    int code = pin_dvout_run(&hh, &o->run, NULL, 0);
    fflush(stdout);
    return code;
}
