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

#include "dv_error.h"
#include "dv_subcode.h"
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

/* A clean frame: valid block IDs, STA 0, audio with distinct samples. */
static uint8_t *make_frame(unsigned nseq)
{
    uint8_t *f = calloc(nseq, DV_SEQ_SIZE);
    for (unsigned si = 0; si < nseq; si++) {
        unsigned vdbn = 0, adbn = 0;
        for (unsigned b = 0; b < 150; b++) {
            uint8_t *p = f + si * DV_SEQ_SIZE + b * 80;
            unsigned sct, dbn;
            if (b == 0) { sct = 0; dbn = 0; }
            else if (b < 3) { sct = 1; dbn = b - 1; }
            else if (b < 6) { sct = 2; dbn = b - 3; }
            else if ((b - 6) % 16 == 0) { sct = 3; dbn = adbn++; }
            else { sct = 4; dbn = vdbn++; }
            p[0] = (uint8_t)((sct << 5) | 0x1F);
            p[1] = (uint8_t)((si << 4) | 7);
            p[2] = (uint8_t)dbn;
            if (sct == 3)
                for (int i = 0; i < 36; i++) {
                    p[8 + 2 * i] = (uint8_t)(si + 1);
                    p[9 + 2 * i] = (uint8_t)(i * 3 + dbn + 1);
                }
        }
    }
    return f;
}

static uint8_t *blk(uint8_t *f, unsigned si, unsigned b) { return f + si * DV_SEQ_SIZE + b * 80; }

static void test_synthetic(unsigned nseq)
{
    size_t len = nseq * DV_SEQ_SIZE;
    uint8_t *f = make_frame(nseq);
    dv_frame_errors_t e;
    CHECK(dv_error_analyze(f, len, &e) == 0, "analyze ok");
    CHECK(e.blocks == nseq * 150 && !e.frame_error && !e.frame_dropped, "clean frame");
    CHECK(e.video_blocks == nseq * 135 && e.audio_blocks == nseq * 9, "block counts");
    CHECK(dv_error_analyze(f, len - 1, &e) == -1, "bad length rejected");

    blk(f, 2, 20)[3] = 0x70; /* STA 7: error */
    dv_error_analyze(f, len, &e);
    CHECK(e.frame_error && e.video_err == 1 && e.video_concealed == 0, "STA 7");
    CHECK(e.video_error && !e.audio_error, "STA 7 is a video error");
    blk(f, 2, 20)[3] = 0x00;
    blk(f, 3, 30)[3] = 0x20; /* STA 2: concealed */
    dv_error_analyze(f, len, &e);
    CHECK(e.frame_error && e.video_concealed == 1 && e.video_err == 0, "STA 2");
    blk(f, 3, 30)[3] = 0x0F; /* QNO nibble must not count */
    dv_error_analyze(f, len, &e);
    CHECK(!e.frame_error, "QNO nibble ignored");

    for (int i = 0; i < 36; i++) { blk(f, 1, 6)[8 + 2 * i] = 0x80; blk(f, 1, 6)[9 + 2 * i] = 0; }
    dv_error_analyze(f, len, &e);
    CHECK(e.frame_error && e.audio_err == 1, "0x8000 audio error fill");
    CHECK(e.audio_error && !e.video_error, "the error fill is an audio error");
    free(f);

    /* a constant non-zero block (DC offset, 0xFFFF) is real audio */
    f = make_frame(nseq);
    memset(blk(f, 1, 6) + 8, 0xFF, 72);
    dv_error_analyze(f, len, &e);
    CHECK(!e.frame_error && e.audio_err == 0, "constant 0xFFFF audio is not an error");
    free(f);

    /* 12-bit mode (AAUX source pack QU = 1, 32 kHz): error code 0x800 = bytes 80 80 00 */
    f = make_frame(nseq);
    {
        uint8_t *a = blk(f, 0, 6);
        a[3] = 0x50; a[4] = 0; a[5] = 0; a[6] = 0; a[7] = (2 << 3) | 1;
        uint8_t *x = blk(f, 1, 22);
        for (int i = 0; i < 72; i++) x[8 + i] = (i % 3 == 2) ? 0x00 : 0x80;
    }
    dv_error_analyze(f, len, &e);
    CHECK(e.frame_error && e.audio_err == 1, "12-bit 0x800 error code");
    /* the 16-bit code is not an error code in 12-bit mode */
    for (int i = 0; i < 72; i++) blk(f, 1, 22)[8 + i] = (i & 1) ? 0x00 : 0x80;
    dv_error_analyze(f, len, &e);
    CHECK(!e.frame_error && e.audio_err == 0, "16-bit code ignored in 12-bit mode");
    /* in 16-bit mode the 12-bit code is not one either */
    blk(f, 0, 6)[7] = 0; /* QU 0, 48 kHz */
    for (int i = 0; i < 72; i++) blk(f, 1, 22)[8 + i] = (i % 3 == 2) ? 0x00 : 0x80;
    dv_error_analyze(f, len, &e);
    CHECK(!e.frame_error && e.audio_err == 0, "12-bit code ignored in 16-bit mode");
    free(f);

    /* a lost (zero-padded) sequence */
    f = make_frame(nseq);
    memset(f + 4 * DV_SEQ_SIZE, 0, DV_SEQ_SIZE);
    dv_error_analyze(f, len, &e);
    CHECK(e.frame_error && e.missing_blocks == 150 && !e.frame_dropped, "zero-padded sequence");
    CHECK(e.missing_audio == 9 && e.video_error && e.audio_error, "a lost sequence is both kinds");
    memset(f, 0, len); /* everything lost = dropped */
    dv_error_analyze(f, len, &e);
    CHECK(e.frame_error && e.frame_dropped, "all zero = dropped");
    free(f);

    /* mute quirk: some, not all, first-pair audio blocks all zero */
    f = make_frame(nseq);
    memset(blk(f, 0, 6) + 8, 0, 72);
    dv_error_analyze(f, len, &e);
    CHECK(e.frame_error && e.audio_mute == 1, "partial mute");
    CHECK(e.audio_error && !e.video_error, "a mute is an audio error");
    free(f);
    /* an all-zero first pair is silence */
    f = make_frame(nseq);
    for (unsigned si = 0; si < nseq; si++)
        for (unsigned j = 0; j < 9; j++)
            memset(blk(f, si, 6 + 16 * j) + 8, 0, 72);
    dv_error_analyze(f, len, &e);
    CHECK(!e.frame_error, "all-silent audio is not an error");
    free(f);
    /* zeros in the second channel pair (4-channel 32 kHz) are normal */
    f = make_frame(nseq);
    for (unsigned si = nseq / 2; si < nseq; si++)
        for (unsigned j = 0; j < 9; j += 2)
            memset(blk(f, si, 6 + 16 * j) + 8, 0, 72);
    dv_error_analyze(f, len, &e);
    CHECK(!e.frame_error, "zeros in the second channel pair are not an error");
    free(f);

    /* per drum head: even sequences head A, odd ones head B; missing blocks in neither */
    f = make_frame(nseq);
    blk(f, 2, 7)[3] = 0x70;
    blk(f, 3, 7)[3] = 0xA0;
    blk(f, 5, 8)[3] = 0x20;
    for (int i = 0; i < 36; i++) {      /* the 16-bit error code */
        blk(f, 1, 6)[8 + 2 * i] = 0x80;
        blk(f, 1, 6)[9 + 2 * i] = 0x00;
    }
    memset(blk(f, 0, 6) + 8, 0, 72);    /* a partial mute */
    memset(blk(f, 4, 9), 0, 80);        /* a missing video block */
    dv_error_analyze(f, len, &e);
    CHECK(e.head_bad[0][0] == 1 && e.head_bad[0][1] == 2, "video blocks per head");
    CHECK(e.head_bad[1][0] == 1 && e.head_bad[1][1] == 1, "audio blocks per head");
    CHECK(e.head_blocks[0][0] == nseq / 2 * 135 - 1 && e.head_blocks[0][1] == nseq / 2 * 135 &&
          e.head_blocks[1][0] == nseq / 2 * 9 && e.head_blocks[1][1] == nseq / 2 * 9, "blocks per head");
    free(f);

    /* Samsung-style full re-encode: every video block STA 14 */
    f = make_frame(nseq);
    for (unsigned si = 0; si < nseq; si++)
        for (unsigned b = 0; b < 150; b++)
            if (blk(f, si, b)[0] >> 5 == 4) blk(f, si, b)[3] = 0xE0;
    dv_error_analyze(f, len, &e);
    CHECK(e.frame_error && e.reencoded, "STA 14 re-encode flagged");
    CHECK(e.video_error && !e.audio_error, "a re-encoded frame is a video error");
    free(f);
}

#ifdef TEST_SOURCE_DATA_DIR
/* An optional camera recording (tests/data/README.md): its frames are no error, and a damaged one is.
 * (The generated fixtures' frames count as error-free in test_replay_mixed_dv.) */
static void test_fixture(const char *dir, const char *name, unsigned long frame_len)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        printf("%s: not present (an optional recording), not checked\n", path);
        return;
    }
    uint8_t *buf = malloc(frame_len);
    int n = 0, bad = 0;
    while (fread(buf, 1, frame_len, fp) == frame_len) {
        dv_frame_errors_t e;
        dv_error_analyze(buf, frame_len, &e);
        if (e.frame_error) bad++;
        n++;
    }
    CHECK(n > 0, "fixture has frames");
    CHECK(bad == 0, "the fixture's frames are error-free");
    dv_frame_errors_t e; /* damage the last frame read: one STA nibble */
    buf[7 * 80 + 3] |= 0x70;
    dv_error_analyze(buf, frame_len, &e);
    CHECK(e.frame_error && e.video_err >= 1, "damaged fixture frame detected");
    free(buf);
    fclose(fp);
}
#endif

int main(void)
{
    test_synthetic(10);
    test_synthetic(12);
#ifdef TEST_SOURCE_DATA_DIR
    /* a camera's recording with 32 kHz 12-bit audio, when there (tests/data/README.md) */
    test_fixture(TEST_SOURCE_DATA_DIR, "dv-ntsc-32k.dv", 120000);
#endif
    if (g_failures == 0) printf("test_dv_error: ok\n");
    return g_failures;
}
