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
 * ctest: dv_blank.c, black picture + no sound = no signal.
 *   - synthetic frames: the DC thresholds, missing blocks, the audio threshold;
 *   - the gate: a short black run goes on in order, a long one is dropped, the frame
 *     after it is "back";
 *   - the generated fixtures (tests/data/README.md): dv-black.dv (black, noise at about
 *     -57 dBFS, as a real camera's) is blank in every frame; dv-black-tone.dv (the same
 *     picture with a tone), dv-pal.dv and dv-ntsc.dv (test pattern) in none.
 */

#include "dv_blank.h"
#include "dv_subcode.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);   \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

#define PAL_LEN ((size_t)DV_SEQ_COUNT_PAL * DV_SEQ_SIZE)

static void put_dc(uint8_t *p, int dc)
{
    unsigned v = (unsigned)dc & 0x1FF;
    p[0] = (uint8_t)(v >> 1);
    p[1] = (uint8_t)((p[1] & 0x7F) | ((v & 1) << 7));
}

/* A PAL frame whose video blocks all have luma DC y and chroma DC c (no audio blocks). */
static void make_frame(uint8_t *f, int y, int c)
{
    memset(f, 0, PAL_LEN);
    for (size_t seq = 0; seq < DV_SEQ_COUNT_PAL; seq++) {
        uint8_t *s = f + seq * DV_SEQ_SIZE;
        for (int i = 0; i < 9; i++) {
            for (int v = 0; v < 15; v++) {
                uint8_t *b = s + (size_t)(7 + 16 * i + v) * DV_BLOCK_SIZE;
                b[0] = 0x90;   /* SCT 4 (video) */
                uint8_t *p = b + 4;
                for (int k = 0; k < 6; k++) {
                    put_dc(p, k < 4 ? y : c);
                    p += k < 4 ? 14 : 10;
                }
            }
        }
    }
}

static void test_synthetic(uint8_t *f)
{
    dv_blank_info_t in;
    make_frame(f, -216, 1);                    /* Y 20, neutral: the real one's values */
    CHECK(dv_blank_check(f, PAL_LEN, &in) == 1, "black frame, no audio: blank");
    CHECK(in.video_blocks == 12 * 135, "every video block seen");
    CHECK(in.luma_dc_max == -216 && in.chroma_dc_max == 1, "DC values read back");
    CHECK(dv_blank_check_video(f, PAL_LEN, 103, NULL) == 1, "peak 103 (-50 dBFS) is silent");
    CHECK(dv_blank_check_video(f, PAL_LEN, 104, &in) == 0 && in.black && !in.silent, "peak 104 is sound");
    make_frame(f, -192, -16);
    CHECK(dv_blank_check(f, PAL_LEN, NULL) == 1, "Y 32, chroma -8: still black");
    make_frame(f, -190, 0);
    CHECK(dv_blank_check(f, PAL_LEN, NULL) == 0, "Y 33: not black");
    make_frame(f, -216, 18);
    CHECK(dv_blank_check(f, PAL_LEN, NULL) == 0, "coloured: not black");
    make_frame(f, -216, 0);
    put_dc(f + 7 * DV_BLOCK_SIZE + 4 + 14, 0); /* one mid-grey block */
    CHECK(dv_blank_check(f, PAL_LEN, NULL) == 0, "one bright block: not black");
    make_frame(f, -216, 0);
    memset(f, 0, PAL_LEN / 5);                 /* a fifth of the frame lost in transit */
    CHECK(dv_blank_check(f, PAL_LEN, &in) == 0 && !in.black, "too many blocks missing: not black");
    CHECK(dv_blank_check(f, 1000, NULL) == 0, "malformed length");
}

/* ---- gate ---- */

static int g_passed[64];
static int g_npassed;

static void pass_cb(void *user, const uint8_t *data, size_t len)
{
    (void)user;
    (void)len;
    if (g_npassed < 64)
        g_passed[g_npassed++] = data[0];
}

static void test_gate(void)
{
    dv_blank_gate_t g;
    dv_blank_gate_init(&g);
    uint8_t fr[16];
    memset(fr, 0, sizeof(fr));
    g_npassed = 0;

    /* a short black run (a fade) inside content: held, then let go in order */
    fr[0] = 1;
    CHECK(dv_blank_gate_feed(&g, fr, sizeof(fr), 0, pass_cb, NULL) == DV_BLANK_GO, "content goes");
    for (int i = 0; i < DV_BLANK_CONFIRM_FRAMES - 1; i++) {
        fr[0] = (uint8_t)(10 + i);
        CHECK(dv_blank_gate_feed(&g, fr, sizeof(fr), 1, pass_cb, NULL) == DV_BLANK_HELD, "short run held");
    }
    CHECK(g_npassed == 0, "nothing passed while held");
    fr[0] = 2;
    CHECK(dv_blank_gate_feed(&g, fr, sizeof(fr), 0, pass_cb, NULL) == DV_BLANK_GO, "content after a short run");
    CHECK(g_npassed == DV_BLANK_CONFIRM_FRAMES - 1, "the held frames went on");
    int order = 1;
    for (int i = 0; i < g_npassed; i++)
        order &= g_passed[i] == 10 + i;
    CHECK(order, "in arrival order");

    /* a long run: confirmed, dropped, then back */
    g_npassed = 0;
    for (int i = 0; i < DV_BLANK_CONFIRM_FRAMES - 1; i++)
        dv_blank_gate_feed(&g, fr, sizeof(fr), 1, pass_cb, NULL);
    CHECK(dv_blank_gate_feed(&g, fr, sizeof(fr), 1, pass_cb, NULL) == DV_BLANK_ENTERED, "confirmed");
    CHECK(g.held == 0 && g.blank, "nothing held once confirmed");
    CHECK(dv_blank_gate_feed(&g, fr, sizeof(fr), 1, pass_cb, NULL) == DV_BLANK_DROPPED, "dropped");
    CHECK(dv_blank_gate_feed(&g, fr, sizeof(fr), 0, pass_cb, NULL) == DV_BLANK_BACK, "back");
    CHECK(g_npassed == 0, "dropped frames never pass");

    /* reset drops what is held; flush lets it go */
    dv_blank_gate_feed(&g, fr, sizeof(fr), 1, pass_cb, NULL);
    dv_blank_gate_reset(&g);
    CHECK(g.held == 0 && !g.blank, "reset");
    dv_blank_gate_feed(&g, fr, sizeof(fr), 1, pass_cb, NULL);
    dv_blank_gate_flush(&g, pass_cb, NULL);
    CHECK(g_npassed == 1 && g.held == 0, "flush");
    dv_blank_gate_free(&g);
}

/* ---- fixtures ---- */

#ifdef TEST_DATA_DIR
/* Returns the number of blank frames, or -1 if the file is not there. */
static long count_blank(const char *name, long *frames)
{
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s", TEST_DATA_DIR, name);
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        printf("SKIP: %s not present: not checked\n", path);
        return -1;
    }
    uint8_t hdr[4];
    long blank = 0;
    *frames = 0;
    if (fread(hdr, 1, 4, fp) == 4) {
        size_t fs = (hdr[3] & 0x80) ? PAL_LEN : (size_t)DV_SEQ_COUNT_NTSC * DV_SEQ_SIZE;
        fseek(fp, 0, SEEK_SET);
        uint8_t *buf = malloc(fs);
        while (buf && fread(buf, 1, fs, fp) == fs) {
            (*frames)++;
            blank += dv_blank_check(buf, fs, NULL);
        }
        free(buf);
    }
    fclose(fp);
    printf("%s: %ld of %ld frame(s) blank\n", name, blank, *frames);
    return blank;
}
#endif

int main(void)
{
    uint8_t *f = malloc(PAL_LEN);
    if (!f)
        return 1;
    test_synthetic(f);
    free(f);
    test_gate();
#ifdef TEST_DATA_DIR
    long n, b;
    if ((b = count_blank("dv-black.dv", &n)) >= 0)
        CHECK(n == 50 && b == n, "dv-black.dv: every frame blank");
    if ((b = count_blank("dv-black-tone.dv", &n)) >= 0)
        CHECK(n > 0 && b == 0, "dv-black-tone.dv: a tone is sound");
    if ((b = count_blank("dv-pal.dv", &n)) >= 0)
        CHECK(n > 0 && b == 0, "dv-pal.dv: content");
    if ((b = count_blank("dv-ntsc.dv", &n)) >= 0)
        CHECK(n > 0 && b == 0, "dv-ntsc.dv: content");
#endif
    if (g_failures) {
        fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("OK\n");
    return 0;
}
