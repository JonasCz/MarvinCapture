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

/* marvin_devbuf: the unit's buffer fill over the last 5 minutes of frames, from what the unit reports
 * (docs/reference/device-buffers.md): an analog stream polled once a second (25 frames per poll) with a
 * CDC high-water rise, a VDROP burst and dropped records, each leaving the window 7,500 frames later; a
 * new stream (counters back at 0); a dv stream's FW3226 overflows; the texts. */

#include "marvin_devbuf.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c, msg)                                                         \
    do {                                                                      \
        if (!(c)) {                                                           \
            printf("FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, msg, #c);     \
            failures++;                                                       \
        }                                                                     \
    } while (0)

static marvin_devbuf_obs_t win(const marvin_devbuf_t *b, int i, uint64_t *span)
{
    marvin_devbuf_obs_t o[MARVIN_DEVBUF_COUNT];
    marvin_devbuf_window(b, o, span);
    return o[i];
}

static const char *txt(marvin_devbuf_obs_t o)
{
    static char s[96];
    marvin_devbuf_peak_text(&o, s, sizeof(s));
    return s;
}

static void test_analog(void)
{
    static marvin_devbuf_t b;
    marvin_devbuf_reset(&b, marvin_devbuf_window_frames(0));
    CHECK(b.window == 7500, "PAL window");
    CHECK(marvin_devbuf_window_frames(1) == 8991, "NTSC window");
    CHECK(marvin_devbuf_fifo_bytes(0x8b) == 5632 && marvin_devbuf_fifo_bytes(0x88) == 4096, "register 33: 512-byte units");
    CHECK(marvin_devbuf_fifo_bytes(0) == 4096, "a replay: 4 KB");
    int vp = marvin_devbuf_vdrop_pct(5632);
    CHECK(vp == 98 && marvin_devbuf_vdrop_pct(4096) == 98, "a line is cut with 64 bytes left: 98 %");

    uint64_t pos = 0, vdrop = 0, dropped = 0;
    int cdc = 0;
    uint64_t span = 0;
    /* nothing yet */
    CHECK(win(&b, MARVIN_DEVBUF_REC, &span).lo == -1 && span == 0, "empty");
    /* 60 s quiet, CDC at 30 words from the first poll */
    for (int s = 0; s < 60; s++) {
        pos += 25;
        cdc = 30;
        marvin_devbuf_feed_analog(&b, pos, cdc, vdrop, dropped, vp, NULL);
    }
    marvin_devbuf_obs_t r = win(&b, MARVIN_DEVBUF_REC, &span), c = win(&b, MARVIN_DEVBUF_CDC, NULL);
    CHECK(r.lo == 0 && r.hi == 99 && r.full == 0, "record FIFO: never full");
    CHECK(!strcmp(txt(r), "never full"), "text never full");
    CHECK(c.lo == 11 && c.hi == 11, "CDC: 30 words = 11 % exact (the rise is in the window)");
    CHECK(!strcmp(txt(c), "peak 11 %"), "text exact");
    CHECK(span == 60 * 25 - 25, "span so far");
    /* a stall at 60 s: 12 VDROP lines, then 3 dropped records and a CDC high of 64 words */
    pos += 25; vdrop += 12;
    marvin_devbuf_feed_analog(&b, pos, cdc, vdrop, dropped, vp, NULL);
    r = win(&b, MARVIN_DEVBUF_REC, NULL);
    CHECK(r.lo == 98 && r.hi == 100 && r.full == 0, "VDROP: at least the threshold");
    CHECK(!strcmp(txt(r), "peak at least 98 %"), "text at least");
    pos += 25; dropped += 3; cdc = 64;
    marvin_devbuf_feed_analog(&b, pos, cdc, vdrop, dropped, vp, NULL);
    r = win(&b, MARVIN_DEVBUF_REC, NULL);
    c = win(&b, MARVIN_DEVBUF_CDC, NULL);
    CHECK(r.lo == 100 && r.hi == 100 && r.full == 3, "dropped records: full 3 times");
    CHECK(!strcmp(txt(r), "peak 100 %, full 3 times"), "text full");
    CHECK(c.lo == 25 && c.hi == 25, "CDC: the new high");
    CHECK(b.since_start[MARVIN_DEVBUF_CDC] == 25, "CDC since start");
    /* 5 minutes later (7,500 frames after the stall) the events have left the window */
    uint64_t stall_end = pos;
    while (pos < stall_end + 7500) {
        pos += 25;
        marvin_devbuf_feed_analog(&b, pos, cdc, vdrop, dropped, vp, NULL);
        if (pos == stall_end + 7475) {
            r = win(&b, MARVIN_DEVBUF_REC, NULL);
            CHECK(r.full == 3, "still in the window just before 5 minutes");
        }
    }
    r = win(&b, MARVIN_DEVBUF_REC, &span);
    c = win(&b, MARVIN_DEVBUF_CDC, NULL);
    CHECK(r.lo == 0 && r.hi == 99 && r.full == 0, "the stall left the window");
    CHECK(c.lo == 0 && c.hi == 25, "CDC: no new high in the window: at most the high so far");
    CHECK(!strcmp(txt(c), "peak at most 25 %"), "text at most");
    CHECK(span == 7500, "span = the window");
    CHECK(b.since_start[MARVIN_DEVBUF_CDC] == 25, "since start kept");
    /* the window does not move while no frames arrive: the polls merge into one interval */
    unsigned n = b.n;
    for (int s = 0; s < 1000; s++)
        marvin_devbuf_feed_analog(&b, pos, cdc, vdrop, dropped, vp, NULL);
    CHECK(b.n == n, "same position: merged");
    /* a full CDC (248) */
    pos += 25; cdc = 250;
    marvin_devbuf_feed_analog(&b, pos, cdc, vdrop, dropped, vp, NULL);
    c = win(&b, MARVIN_DEVBUF_CDC, NULL);
    CHECK(c.lo == 100 && c.full == 1, "CDC full");
    /* a new stream (input switch): totals and register 34 back at 0; the window keeps the old ones */
    pos += 25;
    marvin_devbuf_feed_analog(&b, pos, 5, 0, 0, vp, NULL);
    c = win(&b, MARVIN_DEVBUF_CDC, NULL);
    r = win(&b, MARVIN_DEVBUF_REC, NULL);
    CHECK(c.lo == 100 && c.full == 1, "the window keeps the old stream's CDC");
    CHECK(r.full == 0, "no false drops from the counters going back");
    pos += 25;
    marvin_devbuf_feed_analog(&b, pos, 5, 0, 2, vp, NULL);
    CHECK(win(&b, MARVIN_DEVBUF_REC, NULL).full == 2, "the new stream's drops count from 0");
    /* register 34 not read: the CDC is not observed in that interval */
    static marvin_devbuf_t b2;
    marvin_devbuf_reset(&b2, 7500);
    marvin_devbuf_feed_analog(&b2, 25, -1, 0, 0, vp, NULL);
    CHECK(win(&b2, MARVIN_DEVBUF_CDC, NULL).lo == -1, "CDC not read: not known");
    CHECK(!strcmp(txt(win(&b2, MARVIN_DEVBUF_CDC, NULL)), "not known"), "text not known");
    CHECK(win(&b2, MARVIN_DEVBUF_FX2, NULL).lo == -1, "FX2 never known (no source yet)");
}

static void test_dv(void)
{
    static marvin_devbuf_t b;
    marvin_devbuf_reset(&b, marvin_devbuf_window_frames(1));
    uint64_t pos = 0;
    /* the first poll sees 4 overflows from before: not in the window */
    marvin_devbuf_feed_dv(&b, pos += 30, 4, NULL, -1);
    marvin_devbuf_obs_t o = win(&b, MARVIN_DEVBUF_IR, NULL);
    CHECK(o.lo == 0 && o.hi == 99 && o.full == 0, "earlier overflows not counted");
    marvin_devbuf_feed_dv(&b, pos += 30, 6, NULL, -1);
    o = win(&b, MARVIN_DEVBUF_IR, NULL);
    CHECK(o.lo == 100 && o.full == 2, "two overflows");
    CHECK(win(&b, MARVIN_DEVBUF_REC, NULL).lo == 100, "dv: the stream FIFO was full (back-pressure) when the FW3226 overflowed");
    for (int s = 0; s < 300; s++)
        marvin_devbuf_feed_dv(&b, pos += 30, 6, NULL, -1);
    o = win(&b, MARVIN_DEVBUF_IR, NULL);
    CHECK(o.lo == 0 && o.full == 0, "left the 8,991-frame window");
    /* the ring holds 512 intervals: 2,000 polls at the same rate keep the window right */
    for (int s = 0; s < 2000; s++)
        marvin_devbuf_feed_dv(&b, pos += 1, s == 1990 ? 7 : 6, NULL, -1);
    o = win(&b, MARVIN_DEVBUF_IR, NULL);
    CHECK(o.full == 1, "the latest overflow is in the window");
    CHECK(b.n <= MARVIN_DEVBUF_SLOTS, "ring bounded");
}

/* acap / araw HDL rev 7: the fill quartile in every packet header (peak and average) */
static void test_analog_quartiles(void)
{
    static marvin_devbuf_t b;
    marvin_devbuf_reset(&b, 7500);
    uint64_t q[4] = { 0, 0, 0, 0 }, pos = 0;
    int vp = marvin_devbuf_vdrop_pct(5632);
    /* 100 s at rate: every packet starts with the FIFO below a quarter */
    for (int s = 0; s < 100; s++) {
        q[0] += 1000;
        marvin_devbuf_feed_analog(&b, pos += 25, -1, 0, 0, vp, q);
    }
    marvin_devbuf_obs_t t = win(&b, MARVIN_DEVBUF_TOTAL, NULL);
    CHECK(t.est == 12 && marvin_devbuf_avg(&t) == 12, "quiet: 12 % peak, 12 % average");
    /* a stall: 300 packets at 3/4+, 700 at 1/2+ */
    q[3] += 300; q[2] += 700;
    marvin_devbuf_feed_analog(&b, pos += 25, -1, 0, 0, vp, q);
    t = win(&b, MARVIN_DEVBUF_TOTAL, NULL);
    marvin_devbuf_obs_t r = win(&b, MARVIN_DEVBUF_REC, NULL);
    CHECK(t.est == 87, "the stall's peak quartile");
    /* (100000 x 12 + 300 x 87 + 700 x 62) / 101000 = 12.58 */
    CHECK(marvin_devbuf_avg(&t) == 13, "the average over every packet");
    CHECK(r.lo == 75 && r.hi == 99, "record FIFO: at least 75 %, nothing dropped");
    /* dropped records: 100 % */
    q[3] += 10;
    marvin_devbuf_feed_analog(&b, pos += 25, -1, 0, 4, vp, q);
    t = win(&b, MARVIN_DEVBUF_TOTAL, NULL);
    CHECK(t.est == 100 && t.full == 4, "drops: 100 %, full 4 times");
    /* VDROP between the samples lifts the estimate to the admission threshold */
    static marvin_devbuf_t b2;
    marvin_devbuf_reset(&b2, 7500);
    uint64_t q2[4] = { 500, 0, 0, 0 };
    marvin_devbuf_feed_analog(&b2, 25, -1, 3, 0, vp, q2);
    CHECK(win(&b2, MARVIN_DEVBUF_TOTAL, NULL).est == vp, "VDROP: the threshold");
    /* an image without quartiles: no estimate, no average */
    static marvin_devbuf_t b3;
    marvin_devbuf_reset(&b3, 7500);
    marvin_devbuf_feed_analog(&b3, 25, -1, 0, 0, vp, NULL);
    t = win(&b3, MARVIN_DEVBUF_TOTAL, NULL);
    CHECK(t.est == -1 && marvin_devbuf_avg(&t) == -1, "old image: not known");
}

/* dv HDL rev 8: the stream FIFO's quartiles and the Retry run (9c) add up to one 9 KB device buffer */
static void test_dv_combined(void)
{
    static marvin_devbuf_t b;
    marvin_devbuf_reset(&b, 7500);
    uint64_t q[4] = { 7, 0, 0, 0 }, pos = 0;
    marvin_devbuf_feed_dv(&b, pos += 25, 0, q, 0);  /* the first poll: the baseline */
    q[0] += 7000;
    marvin_devbuf_feed_dv(&b, pos += 25, 0, q, 1);  /* 1 tick: noise, no back-pressure */
    marvin_devbuf_obs_t t = win(&b, MARVIN_DEVBUF_TOTAL, NULL), w = win(&b, MARVIN_DEVBUF_IR, NULL);
    CHECK(t.est == 7 && marvin_devbuf_avg(&t) == 7, "quiet: 5/9 of the FPGA FIFO's 12 %");
    CHECK(w.est == 0, "FW3226: nothing held");
    /* a host stall: the FPGA FIFO full, Retry for 20 ticks (20 x 123 = 2460 bytes in the FW3226) */
    q[3] += 5; q[0] += 6000;
    marvin_devbuf_feed_dv(&b, pos += 25, 0, q, 20);
    t = win(&b, MARVIN_DEVBUF_TOTAL, NULL);
    w = win(&b, MARVIN_DEVBUF_IR, NULL);
    marvin_devbuf_obs_t r = win(&b, MARVIN_DEVBUF_REC, NULL);
    CHECK(r.est == 100, "the FPGA FIFO full while Retrying");
    CHECK(w.est == 60, "FW3226: 2460 of 4096 bytes");
    CHECK(t.est == (5120 + 2460) * 100 / 9216, "device buffer: 5120 + 2460 of 9216 bytes");
    /* an overflow (9b) */
    marvin_devbuf_feed_dv(&b, pos += 25, 1, q, 255);
    t = win(&b, MARVIN_DEVBUF_TOTAL, NULL);
    CHECK(t.est == 100 && t.full == 1, "overflow: 100 %, full once");
    /* a long run saturates the FW3226 estimate at its size */
    static marvin_devbuf_t b2;
    marvin_devbuf_reset(&b2, 7500);
    marvin_devbuf_feed_dv(&b2, 25, 0, q, 0);
    marvin_devbuf_feed_dv(&b2, 50, 0, q, 200);
    CHECK(win(&b2, MARVIN_DEVBUF_IR, NULL).est == 99 && win(&b2, MARVIN_DEVBUF_TOTAL, NULL).est == 100,
          "no overflow counted: the FW3226 at most 99 %, the sum at 100 %");
}

int main(void)
{
    test_analog();
    test_dv();
    test_analog_quartiles();
    test_dv_combined();
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("test_marvin_devbuf: all passed\n");
    return 0;
}
