/* playfile: developer tool for the decoder comparison (decode/ycdecode/README.md "Comparison"):
 * plays a file out of a 700 / 710 / Deluxe through the core's analog playout API (pin_playout_*,
 * the aplay image) and prints the status once a second. Not shipped.
 *
 *   cc -O2 -o playfile playfile.c -I../../../src/api -L<dist> -lmarvin-core -Wl,-rpath,<dist>
 *   playfile DEVICE_ID FILE [SECONDS]        (DEVICE_ID as MarvinCaptureCLI --list-devices: usb:1-8)
 *
 * Copyright (C) 2026 Jonas Cz. AGPL-3.0-or-later (see LICENSE). */
#include "pin_api.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t stop;
static void on_sig(int s) { (void)s; stop = 1; }

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s DEVICE_ID FILE [SECONDS]\n", argv[0]);
        return 2;
    }
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    pin_playout_opts_t o;
    memset(&o, 0, sizeof(o));
    o.size = sizeof(o);
    o.source = PIN_PLAYOUT_FILE;
    snprintf(o.path, sizeof(o.path), "%s", argv[2]);
    o.seconds = argc > 3 ? atof(argv[3]) : 0;
    pin_playout_t *p = NULL;
    pin_status_t r = pin_playout_start(argv[1], &o, &p);
    if (r != PIN_OK || !p) {
        fprintf(stderr, "pin_playout_start: %d\n", (int)r);
        return 1;
    }
    int rc = 0, last = -1;
    for (;;) {
        pin_playout_status_t st;
        memset(&st, 0, sizeof(st));
        st.size = sizeof(st);
        pin_playout_get_status(p, &st);
        if ((int)st.state != last || st.state == PIN_PLAYOUT_PLAYING) {
            printf("state %d t %.1f frames %llu rep %llu black %llu sil %llu fpga lines %llu under %llu late %llu lead %lld %s\n",
                   (int)st.state, st.seconds, (unsigned long long)st.frames, (unsigned long long)st.frames_repeated,
                   (unsigned long long)st.frames_black, (unsigned long long)st.samples_silence,
                   (unsigned long long)st.fpga_lines_played, (unsigned long long)st.fpga_underruns,
                   (unsigned long long)st.fpga_late, (long long)st.lead_lines, st.error_text);
            fflush(stdout);
            last = (int)st.state;
        }
        if (st.state == PIN_PLAYOUT_ENDED)
            break;
        if (st.state == PIN_PLAYOUT_FAILED) {
            rc = 1;
            break;
        }
        if (stop)
            break;
        usleep(1000000);
    }
    pin_playout_stop(p);
    return rc;
}
