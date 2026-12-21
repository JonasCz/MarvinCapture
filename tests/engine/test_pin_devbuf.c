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

/* pin_devbuf: the unit's buffer fill over the last 5 minutes of frames, from what the unit reports
 * (docs/reference/device-buffers.md): an analog stream polled once a second (25 frames per poll) with a
 * CDC high-water rise, a VDROP burst and dropped records, each leaving the window 7,500 frames later; a
 * new stream (counters back at 0); a dv stream's FW3226 overflows; the texts. */

#include "pin_devbuf.h"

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

static pin_devbuf_obs_t win(const pin_devbuf_t *b, int i, uint64_t *span)
{
    pin_devbuf_obs_t o[PIN_DEVBUF_COUNT];
    pin_devbuf_window(b, o, span);
    return o[i];
}

static const char *txt(pin_devbuf_obs_t o)
{
    static char s[96];
    pin_devbuf_peak_text(&o, s, sizeof(s));
    return s;
}

static void test_analog(void)
{
    static pin_devbuf_t b;
    pin_devbuf_reset(&b, pin_devbuf_window_frames(0));
    CHECK(b.window == 7500, "PAL window");
    CHECK(pin_devbuf_window_frames(1) == 8991, "NTSC window");
    int vp = pin_devbuf_vdrop_pct(1440);
    CHECK(vp == 60, "acap admission threshold ~60 %");
    CHECK(pin_devbuf_vdrop_pct(864) == 74, "araw admission threshold ~74 %");

    uint64_t pos = 0, vdrop = 0, dropped = 0;
    int cdc = 0;
    uint64_t span = 0;
    /* nothing yet */
    CHECK(win(&b, PIN_DEVBUF_REC, &span).lo == -1 && span == 0, "empty");
    /* 60 s quiet, CDC at 30 words from the first poll */
    for (int s = 0; s < 60; s++) {
        pos += 25;
        cdc = 30;
        pin_devbuf_feed_analog(&b, pos, cdc, vdrop, dropped, vp);
    }
    pin_devbuf_obs_t r = win(&b, PIN_DEVBUF_REC, &span), c = win(&b, PIN_DEVBUF_CDC, NULL);
    CHECK(r.lo == 0 && r.hi == 99 && r.full == 0, "record FIFO: never full");
    CHECK(!strcmp(txt(r), "never full"), "text never full");
    CHECK(c.lo == 11 && c.hi == 11, "CDC: 30 words = 11 % exact (the rise is in the window)");
    CHECK(!strcmp(txt(c), "peak 11 %"), "text exact");
    CHECK(span == 60 * 25 - 25, "span so far");
    /* a stall at 60 s: 12 VDROP lines, then 3 dropped records and a CDC high of 64 words */
    pos += 25; vdrop += 12;
    pin_devbuf_feed_analog(&b, pos, cdc, vdrop, dropped, vp);
    r = win(&b, PIN_DEVBUF_REC, NULL);
    CHECK(r.lo == 60 && r.hi == 100 && r.full == 0, "VDROP: at least the threshold");
    CHECK(!strcmp(txt(r), "peak at least 60 %"), "text at least");
    pos += 25; dropped += 3; cdc = 64;
    pin_devbuf_feed_analog(&b, pos, cdc, vdrop, dropped, vp);
    r = win(&b, PIN_DEVBUF_REC, NULL);
    c = win(&b, PIN_DEVBUF_CDC, NULL);
    CHECK(r.lo == 100 && r.hi == 100 && r.full == 3, "dropped records: full 3 times");
    CHECK(!strcmp(txt(r), "peak 100 %, full 3 times"), "text full");
    CHECK(c.lo == 25 && c.hi == 25, "CDC: the new high");
    CHECK(b.since_start[PIN_DEVBUF_CDC] == 25, "CDC since start");
    /* 5 minutes later (7,500 frames after the stall) the events have left the window */
    uint64_t stall_end = pos;
    while (pos < stall_end + 7500) {
        pos += 25;
        pin_devbuf_feed_analog(&b, pos, cdc, vdrop, dropped, vp);
        if (pos == stall_end + 7475) {
            r = win(&b, PIN_DEVBUF_REC, NULL);
            CHECK(r.full == 3, "still in the window just before 5 minutes");
        }
    }
    r = win(&b, PIN_DEVBUF_REC, &span);
    c = win(&b, PIN_DEVBUF_CDC, NULL);
    CHECK(r.lo == 0 && r.hi == 99 && r.full == 0, "the stall left the window");
    CHECK(c.lo == 0 && c.hi == 25, "CDC: no new high in the window: at most the high so far");
    CHECK(!strcmp(txt(c), "peak at most 25 %"), "text at most");
    CHECK(span == 7500, "span = the window");
    CHECK(b.since_start[PIN_DEVBUF_CDC] == 25, "since start kept");
    /* the window does not move while no frames arrive: the polls merge into one interval */
    unsigned n = b.n;
    for (int s = 0; s < 1000; s++)
        pin_devbuf_feed_analog(&b, pos, cdc, vdrop, dropped, vp);
    CHECK(b.n == n, "same position: merged");
    /* a full CDC (248) */
    pos += 25; cdc = 250;
    pin_devbuf_feed_analog(&b, pos, cdc, vdrop, dropped, vp);
    c = win(&b, PIN_DEVBUF_CDC, NULL);
    CHECK(c.lo == 100 && c.full == 1, "CDC full");
    /* a new stream (input switch): totals and register 34 back at 0; the window keeps the old ones */
    pos += 25;
    pin_devbuf_feed_analog(&b, pos, 5, 0, 0, vp);
    c = win(&b, PIN_DEVBUF_CDC, NULL);
    r = win(&b, PIN_DEVBUF_REC, NULL);
    CHECK(c.lo == 100 && c.full == 1, "the window keeps the old stream's CDC");
    CHECK(r.full == 0, "no false drops from the counters going back");
    pos += 25;
    pin_devbuf_feed_analog(&b, pos, 5, 0, 2, vp);
    CHECK(win(&b, PIN_DEVBUF_REC, NULL).full == 2, "the new stream's drops count from 0");
    /* register 34 not read: the CDC is not observed in that interval */
    static pin_devbuf_t b2;
    pin_devbuf_reset(&b2, 7500);
    pin_devbuf_feed_analog(&b2, 25, -1, 0, 0, vp);
    CHECK(win(&b2, PIN_DEVBUF_CDC, NULL).lo == -1, "CDC not read: not known");
    CHECK(!strcmp(txt(win(&b2, PIN_DEVBUF_CDC, NULL)), "not known"), "text not known");
    CHECK(win(&b2, PIN_DEVBUF_FX2, NULL).lo == -1, "FX2 never known (no source yet)");
}

static void test_dv(void)
{
    static pin_devbuf_t b;
    pin_devbuf_reset(&b, pin_devbuf_window_frames(1));
    uint64_t pos = 0;
    /* the first poll sees 4 overflows from before: not in the window */
    pin_devbuf_feed_dv(&b, pos += 30, 4);
    pin_devbuf_obs_t o = win(&b, PIN_DEVBUF_IR, NULL);
    CHECK(o.lo == 0 && o.hi == 99 && o.full == 0, "earlier overflows not counted");
    pin_devbuf_feed_dv(&b, pos += 30, 6);
    o = win(&b, PIN_DEVBUF_IR, NULL);
    CHECK(o.lo == 100 && o.full == 2, "two overflows");
    CHECK(win(&b, PIN_DEVBUF_REC, NULL).lo == -1, "dv: the record FIFO not observed");
    for (int s = 0; s < 300; s++)
        pin_devbuf_feed_dv(&b, pos += 30, 6);
    o = win(&b, PIN_DEVBUF_IR, NULL);
    CHECK(o.lo == 0 && o.full == 0, "left the 8,991-frame window");
    /* the ring holds 512 intervals: 2,000 polls at the same rate keep the window right */
    for (int s = 0; s < 2000; s++)
        pin_devbuf_feed_dv(&b, pos += 1, s == 1990 ? 7 : 6);
    o = win(&b, PIN_DEVBUF_IR, NULL);
    CHECK(o.full == 1, "the latest overflow is in the window");
    CHECK(b.n <= PIN_DEVBUF_SLOTS, "ring bounded");
}

int main(void)
{
    test_analog();
    test_dv();
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("test_pin_devbuf: all passed\n");
    return 0;
}
