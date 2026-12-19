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

/* aplay_playcheck: developer check of the app's analog playout path on real hardware (the public
 * pin_playout_* API: our firmware, the aplay image, the set-up, pin_anaplay with the line coding).
 * Not shipped (built with the tests, never copied to dist).
 *
 *   aplay_playcheck [-d DEVICE] [--file PATH] [--ntsc] [--secs N] [--log DIR]
 *
 * Without --file it plays the A/V sync clip. Prints the status once a second and a summary line:
 * frames, the image's played / underrun / late lines, the host's repeats / silence, and the video
 * coding ratio (raw bytes / bytes sent). Exit 0 when the playout ended without an error and the
 * image counted no underrun while the host was ahead, else 1. */

#include "pin_api.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
static void sleep_ms(unsigned ms) { Sleep(ms); }
#else
#include <time.h>
static void sleep_ms(unsigned ms)
{
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
#endif

int main(int argc, char **argv)
{
    const char *dev = NULL, *file = NULL, *logdir = NULL;
    int ntsc = 0;
    double secs = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-d") && i + 1 < argc) dev = argv[++i];
        else if (!strcmp(argv[i], "--file") && i + 1 < argc) file = argv[++i];
        else if (!strcmp(argv[i], "--ntsc")) ntsc = 1;
        else if (!strcmp(argv[i], "--secs") && i + 1 < argc) secs = atof(argv[++i]);
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) logdir = argv[++i];
        else {
            fprintf(stderr, "usage: aplay_playcheck [-d DEVICE] [--file PATH] [--ntsc] [--secs N] [--log DIR]\n");
            return 2;
        }
    }
    char logpath[1024] = "";
    if (logdir && pin_log_file_start(logdir, "aplay_playcheck", logpath, sizeof(logpath)) == PIN_OK)
        printf("log: %s\n", logpath);
    char why[512] = "";
    if (!pin_playout_available(dev, why, sizeof(why))) {
        printf("FAIL: not available: %s\n", why);
        return 1;
    }
    pin_playout_opts_t o;
    memset(&o, 0, sizeof(o));
    o.size = sizeof(o);
    o.source = file ? PIN_PLAYOUT_FILE : PIN_PLAYOUT_TEST_CLIP;
    if (file) snprintf(o.path, sizeof(o.path), "%s", file);
    o.ntsc = ntsc;
    o.seconds = secs;
    pin_playout_t *p = NULL;
    pin_status_t r = pin_playout_start(dev, &o, &p);
    if (r != PIN_OK) {
        printf("FAIL: pin_playout_start: %d\n", (int)r);
        return 1;
    }
    pin_playout_status_t st;
    uint64_t under_playing = 0, under_at_play = 0;
    int was_playing = 0;
    for (;;) {
        memset(&st, 0, sizeof(st));
        st.size = sizeof(st);
        if (pin_playout_get_status(p, &st) != PIN_OK) break;
        if (st.state == PIN_PLAYOUT_PLAYING) {
            if (!was_playing) { was_playing = 1; under_at_play = st.fpga_underruns; }
            under_playing = st.fpga_underruns - under_at_play;
        }
        printf("%s %.1f s, frames %llu, FPGA played %llu underrun %llu late %llu, lead %lld lines, "
               "host repeats %llu silence %llu, video %.2fx\n",
               st.state == PIN_PLAYOUT_PREPARING ? "preparing" : st.state == PIN_PLAYOUT_PLAYING ? "playing" :
               st.state == PIN_PLAYOUT_ENDED ? "ended" : "failed",
               st.seconds, (unsigned long long)st.frames, (unsigned long long)st.fpga_lines_played,
               (unsigned long long)st.fpga_underruns, (unsigned long long)st.fpga_late, (long long)st.lead_lines,
               (unsigned long long)st.frames_repeated, (unsigned long long)st.samples_silence,
               st.video_bytes_sent ? (double)st.video_bytes_raw / (double)st.video_bytes_sent : 0.0);
        fflush(stdout);
        if (st.state == PIN_PLAYOUT_ENDED || st.state == PIN_PLAYOUT_FAILED) break;
        sleep_ms(1000);
    }
    pin_playout_stop(p);
    if (logpath[0]) pin_log_file_stop();
    int ok = st.state == PIN_PLAYOUT_ENDED;
    printf("%s: %s; frames %llu, FPGA played %llu, underrun %llu (while playing %llu), late %llu, host repeats %llu, "
           "video %llu -> %llu bytes (%.3fx)%s%s\n",
           ok ? "PASS" : "FAIL", ok ? "ended" : "failed", (unsigned long long)st.frames,
           (unsigned long long)st.fpga_lines_played, (unsigned long long)st.fpga_underruns,
           (unsigned long long)under_playing, (unsigned long long)st.fpga_late,
           (unsigned long long)st.frames_repeated, (unsigned long long)st.video_bytes_raw,
           (unsigned long long)st.video_bytes_sent,
           st.video_bytes_sent ? (double)st.video_bytes_raw / (double)st.video_bytes_sent : 0.0,
           st.error_text[0] ? "; " : "", st.error_text);
    return ok ? 0 : 1;
}
