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

#include "dv_blank.h"
#include "dv_audio.h"
#include "dv_subcode.h"

#include <stdlib.h>
#include <string.h>

/* A video DIF block (IEC 61834-2): 3 ID bytes, STA/QNO, then six DCT blocks, four luma of
 * 14 bytes and two chroma of 10; each starts with its 9-bit signed DC coefficient. */
#define DIF_SCT_VIDEO 4

static int dc9(const uint8_t *p)
{
    int v = (p[0] << 1) | (p[1] >> 7);
    return (v & 0x100) ? v - 0x200 : v;
}

static int frame_ok(size_t len)
{
    return len == (size_t)DV_SEQ_COUNT_PAL * DV_SEQ_SIZE || len == (size_t)DV_SEQ_COUNT_NTSC * DV_SEQ_SIZE;
}

int dv_blank_check_video(const uint8_t *frame, size_t len, int audio_peak, dv_blank_info_t *info)
{
    dv_blank_info_t in;
    memset(&in, 0, sizeof(in));
    in.luma_dc_max = -256;
    in.audio_peak = audio_peak > 0 ? audio_peak : 0;
    if (!frame || !frame_ok(len)) {
        if (info) *info = in;
        return 0;
    }
    for (size_t off = 0; off + DV_BLOCK_SIZE <= len; off += DV_BLOCK_SIZE) {
        const uint8_t *b = frame + off;
        if ((b[0] >> 5) != DIF_SCT_VIDEO)
            continue;   /* not video, or a block lost in transit (zero-padded) */
        in.video_blocks++;
        const uint8_t *p = b + 4;
        for (int k = 0; k < 6; k++) {
            int dc = dc9(p);
            if (k < 4) {
                if (dc > in.luma_dc_max) in.luma_dc_max = dc;
                p += 14;
            } else {
                int a = dc < 0 ? -dc : dc;
                if (a > in.chroma_dc_max) in.chroma_dc_max = a;
                p += 10;
            }
        }
    }
    /* 135 video blocks per sequence: most of the frame must be there to call it black */
    int expected = (int)(len / DV_SEQ_SIZE) * 135;
    in.black = in.video_blocks * 10 >= expected * 9 && in.luma_dc_max <= DV_BLANK_LUMA_DC_MAX &&
               in.chroma_dc_max <= DV_BLANK_CHROMA_DC_MAX;
    in.silent = in.audio_peak <= DV_BLANK_AUDIO_PEAK;
    if (info) *info = in;
    return in.black && in.silent;
}

int dv_blank_check(const uint8_t *frame, size_t len, dv_blank_info_t *info)
{
    /* the picture first: most frames are not black, and that needs no audio */
    dv_blank_info_t v;
    if (!dv_blank_check_video(frame, len, 0, &v)) {
        if (info) *info = v;
        return 0;
    }
    int peak = 0;
    dv_audio_pcm_t *pcm = malloc(sizeof(*pcm));
    if (pcm && dv_audio_extract(frame, len, pcm) == 0 && pcm->valid) {
        for (int i = 0; i < pcm->pair1_samples * 2; i++) {
            int a = pcm->pair1[i] < 0 ? -(int)pcm->pair1[i] : pcm->pair1[i];
            if (a > peak) peak = a;
        }
    }
    free(pcm);
    return dv_blank_check_video(frame, len, peak, info);
}

void dv_blank_gate_init(dv_blank_gate_t *g)
{
    memset(g, 0, sizeof(*g));
}

void dv_blank_gate_free(dv_blank_gate_t *g)
{
    for (int i = 0; i < DV_BLANK_CONFIRM_FRAMES; i++)
        free(g->buf[i]);
    memset(g, 0, sizeof(*g));
}

void dv_blank_gate_flush(dv_blank_gate_t *g, dv_blank_pass_fn pass, void *user)
{
    int n = g->held;
    g->held = 0;
    for (int i = 0; i < n; i++)
        if (pass)
            pass(user, g->buf[i], g->len[i]);
}

void dv_blank_gate_reset(dv_blank_gate_t *g)
{
    g->held = 0;
    g->blank = 0;
}

dv_blank_verdict_t dv_blank_gate_feed(dv_blank_gate_t *g, const uint8_t *data, size_t len,
                                      int is_blank, dv_blank_pass_fn pass, void *user)
{
    if (!is_blank) {
        dv_blank_gate_flush(g, pass, user);
        if (g->blank) {
            g->blank = 0;
            return DV_BLANK_BACK;
        }
        return DV_BLANK_GO;
    }
    if (g->blank)
        return DV_BLANK_DROPPED;
    if (g->held + 1 >= DV_BLANK_CONFIRM_FRAMES) {
        g->held = 0;
        g->blank = 1;
        return DV_BLANK_ENTERED;
    }
    int i = g->held;
    if (g->cap[i] < len) {
        uint8_t *nb = realloc(g->buf[i], len);
        if (!nb) {
            /* cannot hold it: what is held goes on, and so does this one */
            dv_blank_gate_flush(g, pass, user);
            return DV_BLANK_GO;
        }
        g->buf[i] = nb;
        g->cap[i] = len;
    }
    memcpy(g->buf[i], data, len);
    g->len[i] = len;
    g->held++;
    return DV_BLANK_HELD;
}
