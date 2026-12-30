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

/* Preview frame numbers across sessions: a render thread that still holds the last seq of a
 * session with many frames (a decoder free-running without a signal sends 25 a second) must
 * see the first frame of the next session at once, not after as many frames again. */

#include "marvin_preview.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

enum { W = 720, H = 576 };

/* Pushes analog frames until one is decoded after after_seq; returns its seq (0 = none). */
static uint64_t next_frame(marvin_preview_t *p, const uint8_t *yuyv, uint64_t after_seq)
{
    for (int i = 0; i < 50; i++) {
        marvin_previewer_push_analog(p, yuyv, W, H, 1);
        if (marvin_previewer_wait(p, after_seq, 100) != 1)
            continue;
        marvin_frame_t f;
        memset(&f, 0, sizeof(f));
        f.size = sizeof(f);
        if (marvin_previewer_lock(p, &f) != MARVIN_OK)
            continue;
        uint64_t seq = f.seq;
        marvin_previewer_unlock(p);
        if (seq > after_seq)
            return seq;
    }
    return 0;
}

int main(void)
{
    uint8_t *yuyv = malloc((size_t)W * H * 2);
    if (!yuyv)
        return 1;
    for (size_t i = 0; i < (size_t)W * H * 2; i++)
        yuyv[i] = (i & 1) ? 0x80 : 0x10;   /* black */

    /* the first session: many frames */
    marvin_preview_t *a = marvin_previewer_create();
    CHECK(a != NULL, "create the first previewer");
    uint64_t last = 0;
    for (int i = 0; i < 30 && a; i++) {
        uint64_t seq = next_frame(a, yuyv, last);
        CHECK(seq > last, "the first previewer's frames rise");
        if (!seq)
            break;
        last = seq;
    }
    if (a)
        marvin_previewer_destroy(a);

    /* the next session: its first frame is newer than the old session's last */
    marvin_preview_t *b = marvin_previewer_create();
    CHECK(b != NULL, "create the second previewer");
    if (b) {
        uint64_t seq = next_frame(b, yuyv, last);
        CHECK(seq > last, "the next session's first frame shows with the old session's seq");
        marvin_previewer_destroy(b);
    }

    CHECK(marvin_previewer_next_seq() < marvin_previewer_next_seq(), "next_seq rises");

    free(yuyv);
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
