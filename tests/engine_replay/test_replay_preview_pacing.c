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
 * ctest: the preview's jitter buffer end to end. The replay device delivers
 * DV in real time, with whatever jitter the OS's sleep has (~16 ms steps on
 * Windows); the frames must come with present_times on an even grid, and
 * marvin_preview_lock_due() must not hand a frame out before its time. The frames
 * handed out are the PAL DV picture: 720x576 4:2:0 with a (1,1) chroma shift and a
 * 4:3 DAR, planes set.
 *
 * Usage: test_replay_preview_pacing <trace_file>
 */

#include "replay_test_util.h"

#include <math.h>

#ifdef _WIN32
#include <windows.h>
static void sleep_s(double s) { Sleep((DWORD)(s * 1000 + 0.5)); }
#else
#include <time.h>
static void sleep_s(double s)
{
    struct timespec ts = { (time_t)s, (long)((s - (time_t)s) * 1e9) };
    nanosleep(&ts, NULL);
}
#endif

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    const char *trace_path = argv[1];
    marvin_test_require_fixture(trace_path);

    marvin_session_t *s = marvin_test_open_replay(trace_path);
    marvin_test_prepare_dv(s);

    enum { N = 75, SETTLED = 25 };
    double t[N];
    uint64_t q[N];
    int got = 0, early_refused = 0;
    uint64_t seq = 0;
    while (got < N) {
        CHECK(marvin_preview_wait(s, seq, 2000) == 1);
        double due;
        if (!marvin_preview_next_time(s, &due))
            continue;
        marvin_frame_t f;
        memset(&f, 0, sizeof(f));
        f.size = sizeof(f);
        double now = marvin_clock_now();
        if (due > now + 0.001) {
            CHECK(marvin_preview_lock_due(s, now, &f) == MARVIN_ERR_STATE);
            early_refused++;
            sleep_s(due - now);
        }
        while (marvin_preview_lock_due(s, marvin_clock_now(), &f) != MARVIN_OK)
            sleep_s(0.001);
        CHECK(f.present_time <= marvin_clock_now());
        CHECK(f.seq > seq);
        CHECK_EQ_I(f.width, 720);
        CHECK_EQ_I(f.height, 576);
        CHECK_EQ_I(f.chroma_shift_x, 1);
        CHECK_EQ_I(f.chroma_shift_y, 1);
        CHECK_EQ_I(f.dar_num, 4);
        CHECK_EQ_I(f.dar_den, 3);
        CHECK(f.plane[0] && f.plane[1] && f.plane[2]);
        seq = f.seq;
        q[got] = f.seq;
        t[got++] = f.present_time;
        marvin_preview_unlock(s);
    }
    marvin_close(s);

    /* once the rate is learnt every step is the frame period, to well under a
     * display refresh (a frame this loop was too slow for, and lock_due()
     * dropped, makes a step of two periods). Loose, because the replay's own
     * rate wanders with the OS's sleep; test_marvin_pace checks the smoothing
     * itself against exact synthetic arrivals. */
    double mean = (t[N - 1] - t[SETTLED - 1]) / (double)(q[N - 1] - q[SETTLED - 1]);
    double worst = 0;
    for (int i = SETTLED; i < N; i++) {
        double err = fabs(t[i] - t[i - 1] - mean * (double)(q[i] - q[i - 1]));
        if (err > worst) worst = err;
    }
    printf("period %.2f ms, worst step error %.3f ms, %d early locks refused\n",
           mean * 1000, worst * 1000, early_refused);
    CHECK(mean > 0.030 && mean < 0.045);
    CHECK(worst < 0.004);
    CHECK(early_refused > 0);
    printf("OK\n");
    return 0;
}
