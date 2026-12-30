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

/* The HDV preview after a pause (window minimised): pictures from the middle of a GOP must show
 * nothing (the last frame stays up), the next GOP shows again. */

#include "marvin_preview.h"

#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>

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

enum { W = 352, H = 288, GOP = 6, NPIC = 4 * GOP, VPID = 0x810 };

typedef struct { uint8_t *ts; size_t packets; int key; } pic_t;

/* One picture as TS packets: a PES header, then the elementary stream. */
static void packetise(pic_t *p, const uint8_t *es, size_t len)
{
    static const uint8_t pes[9] = { 0, 0, 1, 0xE0, 0, 0, 0x80, 0, 0 };
    size_t total = sizeof(pes) + len, at = 0, n = (total + 183) / 184;
    p->ts = malloc(n * 188);
    p->packets = n;
    for (size_t i = 0; i < n; i++) {
        uint8_t *t = p->ts + i * 188;
        size_t take = total - at < 184 ? total - at : 184, stuff = 184 - take;
        t[0] = 0x47;
        t[1] = (uint8_t)((i ? 0 : 0x40) | (VPID >> 8));
        t[2] = VPID & 0xff;
        t[3] = stuff ? 0x30 : 0x10;
        if (stuff) {
            t[4] = (uint8_t)(stuff - 1);
            if (stuff > 1) {
                t[5] = 0;
                memset(t + 6, 0xff, stuff - 2);
            }
        }
        for (size_t k = 0; k < take; k++, at++)
            t[4 + stuff + k] = at < sizeof(pes) ? pes[at] : es[at - sizeof(pes)];
    }
}

static int encode(pic_t *pics)
{
    const AVCodec *c = avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO);
    AVCodecContext *e = c ? avcodec_alloc_context3(c) : NULL;
    AVFrame *f = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    if (!e || !f || !pkt)
        return 0;
    e->width = W; e->height = H;
    e->pix_fmt = AV_PIX_FMT_YUV420P;
    e->time_base = (AVRational){ 1, 25 };
    e->framerate = (AVRational){ 25, 1 };
    e->gop_size = GOP;
    e->max_b_frames = 2;
    if (avcodec_open2(e, c, NULL) < 0)
        return 0;
    f->format = e->pix_fmt; f->width = W; f->height = H;
    if (av_frame_get_buffer(f, 0) < 0)
        return 0;
    int n = 0;
    for (int i = 0; i <= NPIC + 8 && n < NPIC; i++) {
        if (i < NPIC + 8) {
            if (av_frame_make_writable(f) < 0)
                break;
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++)
                    f->data[0][y * f->linesize[0] + x] = (uint8_t)(x + y + i * 5);
            for (int k = 1; k < 3; k++)
                memset(f->data[k], 128, (size_t)f->linesize[k] * (H / 2));
            f->pts = i;
        }
        if (avcodec_send_frame(e, i < NPIC + 8 ? f : NULL) < 0)
            break;
        while (n < NPIC && avcodec_receive_packet(e, pkt) == 0) {
            pics[n].key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
            packetise(&pics[n++], pkt->data, (size_t)pkt->size);
            av_packet_unref(pkt);
        }
    }
    av_packet_free(&pkt);
    av_frame_free(&f);
    avcodec_free_context(&e);
    return n;
}

/* Pushes pictures [from, to) one at a time; returns the newest frame's seq after them. */
static uint64_t push(marvin_preview_t *p, const pic_t *pics, int from, int to, uint64_t last)
{
    for (int i = from; i < to; i++) {
        marvin_previewer_push_hdv(p, pics[i].ts, pics[i].packets, VPID);
        if (marvin_previewer_wait(p, last, 200) != 1)
            continue;
        marvin_frame_t f;
        memset(&f, 0, sizeof(f));
        f.size = sizeof(f);
        if (marvin_previewer_lock(p, &f) == MARVIN_OK) {
            last = f.seq;
            marvin_previewer_unlock(p);
        }
    }
    return last;
}

int main(void)
{
    static pic_t pics[NPIC];
    int n = encode(pics);
    CHECK(n == NPIC, "encode the test stream");
    /* the GOP starts, in decode order */
    int key[NPIC], nkey = 0;
    for (int i = 0; i < n; i++)
        if (pics[i].key)
            key[nkey++] = i;
    CHECK(nkey >= 4, "four GOPs");

    marvin_preview_t *p = marvin_previewer_create();
    CHECK(p != NULL, "create the previewer");
    if (p && nkey >= 4) {
        uint64_t before = push(p, pics, 0, key[1] + 2, 0);
        CHECK(before > 0, "the stream shows");

        marvin_previewer_enable(p, 0);
        push(p, pics, key[1] + 2, key[2] + 1, before);   /* lost */
        marvin_previewer_enable(p, 1);
        uint64_t mid = push(p, pics, key[2] + 1, key[3], before);
        CHECK(mid == before, "nothing new from the middle of a GOP");
        uint64_t after = push(p, pics, key[3], n, mid);
        CHECK(after > mid, "the next GOP shows");
    }
    marvin_previewer_destroy(p);
    for (int i = 0; i < n; i++)
        free(pics[i].ts);

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
