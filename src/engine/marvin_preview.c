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

#include "marvin_preview.h"
#include "marvin_thread_boost.h"

#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/pixfmt.h>

#include "../core/marvin_log.h"
#include "../sinks/marvin_sink.h"
#include "hdv_aux.h"
#include "marvin_pace.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#endif

typedef enum { PV_IN_NONE = 0, PV_IN_ANALOG, PV_IN_DV, PV_IN_HDV } pv_in_kind_t;

typedef struct {
    uint8_t *y, *u, *v;
    size_t y_cap, u_cap, v_cap;
    int w, h;
    int stride[3];
    int shift_x, shift_y;
    marvin_matrix_t matrix;
    int full_range;
    int dar_num, dar_den;
    int interlaced, tff;
    int valid;
    int queued;           /* decoded, not yet handed out by a lock */
    uint64_t seq;
    double present_time;  /* marvin_previewer_clock() time to show it at, see marvin_pace.h */
} pv_buf_t;

/* Decoded frames waiting to be shown. A few more than the largest jitter
 * delay needs (MARVIN_PACE_DELAY_MAX at 30 fps is 6 frames), so a burst of HDV
 * pictures still fits, and the sound lag (2 frames). Slot memory is only
 * allocated once a slot is used. */
#define PV_NBUF 12
#define PV_LAG_STEP 0.002 /* most the sound lag changes by per frame, so no frame is held visibly */

/* HDV pictures build on the ones before, so they wait in order instead of replacing each other:
 * enough to ride out a slow I picture or a burst from the bus (about a quarter of a second). */
#define PV_HDV_QUEUE 8

typedef struct {
    uint8_t *buf;
    size_t len, cap;
    int video_pid;
} pv_hdv_pic_t;

struct marvin_preview {
    pthread_t thread;
    int started;
    volatile int stop;
    int enabled;

    pthread_mutex_t in_mtx;
    pthread_cond_t in_cond;
    pv_in_kind_t pending_kind;
    uint8_t *pending_buf;
    size_t pending_len, pending_cap;
    unsigned pending_w, pending_h;
    int pending_is_pal;
    pv_hdv_pic_t hdv_q[PV_HDV_QUEUE];
    int hdv_q_head, hdv_q_n;
    int hdv_resync;        /* pictures were lost: the decoder starts again at the next sequence header */
    int pending_skipped;   /* pushes the drop-if-busy slot discarded since the decoder last took one */

    pthread_mutex_t out_mtx;
    pthread_cond_t out_cond;
    pv_buf_t bufs[PV_NBUF];
    int ready_idx;   /* -1 or the newest fully-decoded buffer */
    int locked_idx;  /* -1 or the buffer currently on loan via marvin_previewer_lock */
    uint64_t seq;

    marvin_pace_t pace;   /* the jitter buffer, see marvin_pace.h */
    double lag, lag_want; /* marvin_previewer_set_sound_lag(): now, and where it is going */
    int out_skipped;      /* source frames dropped before the next decoded one */

    marvin_aspect_t aspect_override;
    int analog_bff;

    const AVCodec *dv_codec, *hdv_codec;
    AVCodecContext *dv_ctx, *hdv_ctx;
    uint8_t *hdv_es;
    size_t hdv_es_cap;
    int hdv_have_seq;   /* a sequence header (00 00 01 B3) has gone into the HDV decoder since
                         * it was opened or last flushed */
};

marvin_preview_t *marvin_previewer_create(void)
{
    marvin_sink_av_log_install();
    marvin_preview_t *p = calloc(1, sizeof(*p));
    if (!p)
        return NULL;
    pthread_mutex_init(&p->in_mtx, NULL);
    pthread_cond_init(&p->in_cond, NULL);
    pthread_mutex_init(&p->out_mtx, NULL);
    pthread_cond_init(&p->out_cond, NULL);
    p->ready_idx = -1;
    p->locked_idx = -1;
    p->enabled = 1;
    p->aspect_override = MARVIN_ASPECT_AUTO;
    return p;
}

static void free_buf(pv_buf_t *b)
{
    free(b->y); free(b->u); free(b->v);
    memset(b, 0, sizeof(*b));
}

static void *pv_thread(void *arg);

static marvin_status_t ensure_started(marvin_preview_t *p)
{
    if (p->started)
        return MARVIN_OK;
    p->stop = 0;
    if (marvin_thread_create_normal(&p->thread, pv_thread, p) != 0)
        return MARVIN_ERR_INTERNAL;
    p->started = 1;
    return MARVIN_OK;
}

void marvin_previewer_destroy(marvin_preview_t *p)
{
    if (!p)
        return;
    if (p->started) {
        pthread_mutex_lock(&p->in_mtx);
        p->stop = 1;
        pthread_cond_signal(&p->in_cond);
        pthread_mutex_unlock(&p->in_mtx);
        pthread_join(p->thread, NULL);
    }
    if (p->dv_ctx) avcodec_free_context(&p->dv_ctx);
    if (p->hdv_ctx) avcodec_free_context(&p->hdv_ctx);
    free(p->pending_buf);
    for (int i = 0; i < PV_HDV_QUEUE; i++)
        free(p->hdv_q[i].buf);
    free(p->hdv_es);
    for (int i = 0; i < PV_NBUF; i++)
        free_buf(&p->bufs[i]);
    pthread_mutex_destroy(&p->in_mtx);
    pthread_cond_destroy(&p->in_cond);
    pthread_mutex_destroy(&p->out_mtx);
    pthread_cond_destroy(&p->out_cond);
    free(p);
}

void marvin_previewer_enable(marvin_preview_t *p, int enabled)
{
    if (!p)
        return;
    pthread_mutex_lock(&p->in_mtx);
    if (p->enabled && !enabled) {
        /* what is pushed from here on is lost: nothing waiting is worth decoding later, and the
         * HDV decoder's reference pictures will not fit what comes next */
        p->pending_kind = PV_IN_NONE;
        p->pending_skipped = 0;
        p->hdv_q_n = 0;
        p->hdv_resync = 1;
    }
    p->enabled = enabled != 0;
    pthread_mutex_unlock(&p->in_mtx);
}

void marvin_previewer_set_analog_bff(marvin_preview_t *p, int bff)
{
    if (!p)
        return;
    pthread_mutex_lock(&p->out_mtx);
    p->analog_bff = bff;
    pthread_mutex_unlock(&p->out_mtx);
}

void marvin_previewer_set_aspect_override(marvin_preview_t *p, marvin_aspect_t aspect)
{
    if (!p)
        return;
    pthread_mutex_lock(&p->out_mtx);
    p->aspect_override = aspect;
    pthread_mutex_unlock(&p->out_mtx);
}

static int ensure_cap(uint8_t **buf, size_t *cap, size_t need)
{
    if (*cap >= need)
        return 1;
    uint8_t *nb = realloc(*buf, need);
    if (!nb)
        return 0;
    *buf = nb;
    *cap = need;
    return 1;
}

static void push_pending(marvin_preview_t *p, pv_in_kind_t kind, const uint8_t *data, size_t len,
                          unsigned w, unsigned h, int is_pal)
{
    if (ensure_started(p) != MARVIN_OK)
        return;
    pthread_mutex_lock(&p->in_mtx);
    if (!p->enabled) {
        pthread_mutex_unlock(&p->in_mtx);
        return;
    }
    if (len > p->pending_cap) {
        uint8_t *nb = realloc(p->pending_buf, len);
        if (!nb) {
            pthread_mutex_unlock(&p->in_mtx);
            return;
        }
        p->pending_buf = nb;
        p->pending_cap = len;
    }
    if (p->pending_kind != PV_IN_NONE)
        p->pending_skipped++;
    memcpy(p->pending_buf, data, len);
    p->pending_len = len;
    p->pending_kind = kind;
    p->pending_w = w;
    p->pending_h = h;
    p->pending_is_pal = is_pal;
    pthread_cond_signal(&p->in_cond);
    pthread_mutex_unlock(&p->in_mtx);
}

void marvin_previewer_push_analog(marvin_preview_t *p, const uint8_t *yuyv, unsigned width,
                              unsigned height, int is_pal)
{
    if (!p) return;
    push_pending(p, PV_IN_ANALOG, yuyv, (size_t)width * height * 2, width, height, is_pal);
}

void marvin_previewer_push_dv(marvin_preview_t *p, const uint8_t *frame, size_t len, int is_pal)
{
    if (!p) return;
    push_pending(p, PV_IN_DV, frame, len, 0, 0, is_pal);
}

void marvin_previewer_push_hdv(marvin_preview_t *p, const uint8_t *ts_packets, size_t n_packets,
                           int video_pid)
{
    if (!p || ensure_started(p) != MARVIN_OK)
        return;
    size_t len = n_packets * 188;
    pthread_mutex_lock(&p->in_mtx);
    if (!p->enabled) {
        pthread_mutex_unlock(&p->in_mtx);
        return;
    }
    if (p->hdv_q_n == PV_HDV_QUEUE) {
        /* the decoder cannot keep up: skip to the newest rather than fall behind */
        p->hdv_q_n = 0;
        p->hdv_resync = 1;
    }
    pv_hdv_pic_t *q = &p->hdv_q[(p->hdv_q_head + p->hdv_q_n) % PV_HDV_QUEUE];
    if (ensure_cap(&q->buf, &q->cap, len)) {
        memcpy(q->buf, ts_packets, len);
        q->len = len;
        q->video_pid = video_pid;
        p->hdv_q_n++;
        pthread_cond_signal(&p->in_cond);
    } else {
        p->hdv_resync = 1;
    }
    pthread_mutex_unlock(&p->in_mtx);
}

/* --- output side ----------------------------------------------------------
 * A small queue of decoded frames, each with the time it should be shown
 * at. The decode thread writes into a slot that is neither queued, nor
 * `ready_idx` (the newest, what marvin_previewer_lock() hands out), nor
 * `locked_idx` (the one a caller currently holds), so a lock never blocks
 * the decoder and the decoder never overwrites what a caller is reading.
 * If every slot is taken the oldest queued frame is dropped. */

double marvin_previewer_clock(void)
{
#ifdef _WIN32
    /* QueryPerformanceCounter, so a Windows renderer can compare it with
     * DXGI / DWM timestamps without converting between clocks */
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (!freq.QuadPart)
        QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)freq.QuadPart;
#else
    struct timespec ts;
#if defined(__APPLE__)
    /* CLOCK_MONOTONIC keeps counting while the Mac sleeps; mach_absolute_time
     * (== CLOCK_UPTIME_RAW) does not, and it is the clock CADisplayLink /
     * CVDisplayLink / CACurrentMediaTime timestamps are on. Using it lets a
     * macOS renderer compare them with present_time directly, like QPC on
     * Windows. */
    clock_gettime(CLOCK_UPTIME_RAW, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
#endif
}

static int pick_write_slot(marvin_preview_t *p)
{
    int oldest = -1;
    for (int i = 0; i < PV_NBUF; i++) {
        if (i == p->ready_idx || i == p->locked_idx)
            continue;
        if (!p->bufs[i].queued)
            return i;
        if (oldest < 0 || p->bufs[i].seq < p->bufs[oldest].seq)
            oldest = i;
    }
    return oldest; /* never -1: at most 2 of PV_NBUF slots are reserved */
}

/* Frame numbers are unique in the process, not per previewer: a GUI's render thread keeps the
 * last seq it drew and waits for a newer one, and after a device switch it may still hold the
 * old session's (its thread drew that session's last frame after the GUI had reset it). With a
 * per-session count starting at 1 the new session's preview stayed blank until it had sent as
 * many frames as the old one (a decoder free-running without a signal sends 25 a second, so
 * that could be minutes). Every previewer's numbers start above all earlier ones instead. */
static uint64_t g_preview_seq;

uint64_t marvin_previewer_next_seq(void)
{
    return __atomic_add_fetch(&g_preview_seq, 1, __ATOMIC_RELAXED);
}

/* Makes slot idx (filled by the caller under out_mtx) the newest queued frame. */
static void publish_slot(marvin_preview_t *p, int idx, double period)
{
    pv_buf_t *b = &p->bufs[idx];
    b->valid = 1;
    b->queued = 1;
    b->seq = p->seq = marvin_previewer_next_seq();
    b->present_time = marvin_pace_frame(&p->pace, marvin_previewer_clock(), period, 1 + p->out_skipped);
    double dl = p->lag_want - p->lag;
    p->lag += dl > PV_LAG_STEP ? PV_LAG_STEP : dl < -PV_LAG_STEP ? -PV_LAG_STEP : dl;
    if (period > 0)
        b->present_time += p->lag;
    p->out_skipped = 0;
    p->ready_idx = idx;
    pthread_cond_broadcast(&p->out_cond);
}

/* nominal frame period of a 50 / 60 Hz analog or DV source */
static double source_period(int is_pal) { return is_pal ? 1.0 / 25 : 1001.0 / 30000; }

static void publish_from_avframe(marvin_preview_t *p, const AVFrame *f, marvin_matrix_t matrix,
                                  int dar_num, int dar_den, int interlaced, int tff,
                                  double period)
{
    int shift_x = 1, shift_y = 1;
    if (f->format == AV_PIX_FMT_YUV411P) { shift_x = 2; shift_y = 0; }
    else if (f->format == AV_PIX_FMT_YUV422P) { shift_x = 1; shift_y = 0; }
    else if (f->format == AV_PIX_FMT_YUV420P) { shift_x = 1; shift_y = 1; }
    else return; /* unsupported output format from the decoder: drop this frame */

    pthread_mutex_lock(&p->out_mtx);
    int idx = pick_write_slot(p);
    pv_buf_t *b = &p->bufs[idx];
    int cw = f->width >> shift_x, ch = f->height >> shift_y;
    if (!ensure_cap(&b->y, &b->y_cap, (size_t)f->width * f->height) ||
        !ensure_cap(&b->u, &b->u_cap, (size_t)cw * ch) ||
        !ensure_cap(&b->v, &b->v_cap, (size_t)cw * ch)) {
        pthread_mutex_unlock(&p->out_mtx);
        return;
    }
    for (int row = 0; row < f->height; row++)
        memcpy(b->y + (size_t)row * f->width, f->data[0] + (size_t)row * f->linesize[0], (size_t)f->width);
    for (int row = 0; row < ch; row++) {
        memcpy(b->u + (size_t)row * cw, f->data[1] + (size_t)row * f->linesize[1], (size_t)cw);
        memcpy(b->v + (size_t)row * cw, f->data[2] + (size_t)row * f->linesize[2], (size_t)cw);
    }
    b->w = f->width; b->h = f->height;
    b->stride[0] = f->width; b->stride[1] = cw; b->stride[2] = cw;
    b->shift_x = shift_x; b->shift_y = shift_y;
    b->matrix = matrix;
    b->full_range = 0;
    b->dar_num = dar_num; b->dar_den = dar_den;
    b->interlaced = interlaced; b->tff = tff;
    publish_slot(p, idx, period);
    pthread_mutex_unlock(&p->out_mtx);
}

static void decode_analog(marvin_preview_t *p, const uint8_t *yuyv, unsigned w, unsigned h, int is_pal)
{
    pthread_mutex_lock(&p->out_mtx);
    int idx = pick_write_slot(p);
    pv_buf_t *b = &p->bufs[idx];
    size_t cw = w / 2, ch = h;
    if (!ensure_cap(&b->y, &b->y_cap, (size_t)w * h) ||
        !ensure_cap(&b->u, &b->u_cap, cw * ch) ||
        !ensure_cap(&b->v, &b->v_cap, cw * ch)) {
        pthread_mutex_unlock(&p->out_mtx);
        return;
    }
    for (unsigned row = 0; row < h; row++) {
        const uint8_t *src = yuyv + (size_t)row * w * 2;
        uint8_t *yd = b->y + (size_t)row * w;
        uint8_t *ud = b->u + (size_t)row * cw;
        uint8_t *vd = b->v + (size_t)row * cw;
        for (unsigned x = 0; x < w / 2; x++) {
            yd[2 * x]     = src[4 * x + 0];
            ud[x]         = src[4 * x + 1];
            yd[2 * x + 1] = src[4 * x + 2];
            vd[x]         = src[4 * x + 3];
        }
    }
    b->w = (int)w; b->h = (int)h;
    b->stride[0] = (int)w; b->stride[1] = (int)cw; b->stride[2] = (int)cw;
    b->shift_x = 1; b->shift_y = 0;
    b->matrix = MARVIN_MATRIX_BT601;
    b->full_range = 0;
    marvin_aspect_t asp = p->aspect_override;
    if (asp == MARVIN_ASPECT_16_9) { b->dar_num = 16; b->dar_den = 9; }
    else { b->dar_num = 4; b->dar_den = 3; }
    if (w > 720) {   /* whole frames: the picture in them keeps its shape */
        b->dar_num *= (int)w * (is_pal ? 576 : 480);
        b->dar_den *= 720 * (int)h;
    }
    b->interlaced = 1; b->tff = !p->analog_bff;
    publish_slot(p, idx, source_period(is_pal));
    pthread_mutex_unlock(&p->out_mtx);
}

static void decode_dv(marvin_preview_t *p, const uint8_t *data, size_t len, int is_pal)
{
    if (!p->dv_ctx) {
        p->dv_codec = avcodec_find_decoder(AV_CODEC_ID_DVVIDEO);
        if (!p->dv_codec)
            return;
        p->dv_ctx = avcodec_alloc_context3(p->dv_codec);
        if (!p->dv_ctx || avcodec_open2(p->dv_ctx, p->dv_codec, NULL) < 0)
            return;
    }
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    if (!pkt || !frame)
        goto out;
    pkt->data = (uint8_t *)data;
    pkt->size = (int)len;
    if (avcodec_send_packet(p->dv_ctx, pkt) == 0) {
        if (avcodec_receive_frame(p->dv_ctx, frame) == 0) {
            marvin_aspect_t asp = p->aspect_override;
            int dn = 4, dd = 3;
            if (asp == MARVIN_ASPECT_16_9) { dn = 16; dd = 9; }
            publish_from_avframe(p, frame, MARVIN_MATRIX_BT601, dn, dd, 0, 0, source_period(is_pal));
        }
    }
out:
    av_frame_free(&frame);
    av_packet_free(&pkt);
}

/* Minimal TS -> PID elementary-stream extraction, preview-only (see
 * marvin_preview.h header comment for why this doesn't share hdv_aux.c's
 * private, metadata-focused helpers). Strips the 4-byte TS header and any
 * adaptation field; on the packet carrying payload_unit_start_indicator it
 * also strips the PES header (9 fixed bytes + PES_header_data_length more).
 * Best-effort: garbage in yields no decoded frame out, never a crash. */
static size_t extract_es(marvin_preview_t *p, const uint8_t *ts, size_t n_packets, int pid)
{
    size_t out_len = 0;
    int seen_start = 0;
    for (size_t i = 0; i < n_packets; i++) {
        const uint8_t *pkt = ts + i * 188;
        if (pkt[0] != 0x47)
            continue;
        int this_pid = ((pkt[1] & 0x1f) << 8) | pkt[2];
        if (this_pid != pid)
            continue;
        int pusi = (pkt[1] & 0x40) != 0;
        int afc = (pkt[3] >> 4) & 0x3;
        const uint8_t *payload = pkt + 4;
        int avail = 184;
        if (afc == 2) { continue; }               /* adaptation field only, no payload */
        if (afc == 3) {
            int af_len = payload[0];
            payload += 1 + af_len;
            avail -= 1 + af_len;
        }
        if (avail <= 0)
            continue;
        if (pusi) {
            seen_start = 1;
            if (avail >= 9 && payload[0] == 0 && payload[1] == 0 && payload[2] == 1) {
                int hdr_data_len = payload[8];
                int skip = 9 + hdr_data_len;
                if (skip < avail) {
                    payload += skip;
                    avail -= skip;
                } else {
                    avail = 0;
                }
            }
        }
        if (!seen_start || avail <= 0)
            continue;
        if (!ensure_cap(&p->hdv_es, &p->hdv_es_cap, out_len + (size_t)avail + 4096))
            break;
        memcpy(p->hdv_es + out_len, payload, (size_t)avail);
        out_len += (size_t)avail;
    }
    return out_len;
}

static void decode_hdv(marvin_preview_t *p, const uint8_t *ts_packets, size_t len, int video_pid)
{
    if (video_pid <= 0)
        return;
    if (!p->hdv_ctx) {
        p->hdv_codec = avcodec_find_decoder(AV_CODEC_ID_MPEG2VIDEO);
        if (!p->hdv_codec)
            return;
        p->hdv_ctx = avcodec_alloc_context3(p->hdv_codec);
        if (p->hdv_ctx) {
            /* one thread per core, on the slices of one picture (HDV has one per macroblock
             * row): 1440x1080 is too much for one core of a slower or busy computer. Frame
             * threads would add a picture of delay per thread. */
            p->hdv_ctx->thread_count = 0;
            p->hdv_ctx->thread_type = FF_THREAD_SLICE;
        }
        if (!p->hdv_ctx || avcodec_open2(p->hdv_ctx, p->hdv_codec, NULL) < 0)
            return;
    }
    size_t n_packets = len / 188;
    size_t es_len = extract_es(p, ts_packets, n_packets, video_pid);
    if (es_len == 0)
        return;
    /* The decoder cannot know the picture size before the first sequence header: what
     * arrives earlier (the ring is already running when a capture joins it) would only
     * make it complain ("Invalid frame dimensions 0x0"). Start at the first header. */
    uint8_t *es = p->hdv_es;
    if (!p->hdv_have_seq) {
        size_t at = hdv_find_sequence_header(es, es_len);
        if (at == (size_t)-1)
            return;
        p->hdv_have_seq = 1;
        es += at;
        es_len -= at;
    }

    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    if (!pkt || !frame)
        goto out;
    pkt->data = es;
    pkt->size = (int)es_len;
    if (avcodec_send_packet(p->hdv_ctx, pkt) == 0) {
        while (avcodec_receive_frame(p->hdv_ctx, frame) == 0) {
            marvin_aspect_t asp = p->aspect_override;
            int dn = 16, dd = 9;
            if (asp == MARVIN_ASPECT_4_3) { dn = 4; dd = 3; }
            /* BT.709, 1080i top-field-first, per the plan. */
            /* the rate from the sequence header: 25 or 29.97 for 1080i, up to 60 for 720p */
            AVRational fr = p->hdv_ctx->framerate;
            double period = fr.num > 0 && fr.den > 0 ? (double)fr.den / fr.num : 0;
            publish_from_avframe(p, frame, MARVIN_MATRIX_BT709, dn, dd, 1, 1, period);
        }
    }
out:
    av_frame_free(&frame);
    av_packet_free(&pkt);
}

static void *pv_thread(void *arg)
{
    marvin_preview_t *p = arg;
    uint8_t *work = NULL;
    size_t work_cap = 0;

    for (;;) {
        pthread_mutex_lock(&p->in_mtx);
        while (!p->stop && ((p->pending_kind == PV_IN_NONE && !p->hdv_q_n) || !p->enabled)) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 100000000L; /* 100 ms: also re-checks `enabled` promptly */
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&p->in_cond, &p->in_mtx, &ts);
        }
        if (p->stop) {
            pthread_mutex_unlock(&p->in_mtx);
            break;
        }
        pv_in_kind_t kind = p->pending_kind;
        const uint8_t *src = p->pending_buf;
        size_t len = p->pending_len;
        unsigned w = p->pending_w, h = p->pending_h;
        int is_pal = p->pending_is_pal, pid = 0, resync = 0;
        if (p->hdv_q_n) {
            const pv_hdv_pic_t *q = &p->hdv_q[p->hdv_q_head];
            kind = PV_IN_HDV;
            src = q->buf;
            len = q->len;
            pid = q->video_pid;
            resync = p->hdv_resync;
            p->hdv_resync = 0;
        }
        /* The decoders may read a few bytes past the end of their input (FFmpeg's contract), so the
         * copy has zeroed padding. A failed allocation skips this picture. */
        int have_copy = 0;
        if (len + AV_INPUT_BUFFER_PADDING_SIZE > work_cap) {
            uint8_t *nb = realloc(work, len + AV_INPUT_BUFFER_PADDING_SIZE);
            if (nb) { work = nb; work_cap = len + AV_INPUT_BUFFER_PADDING_SIZE; }
        }
        if (work && len + AV_INPUT_BUFFER_PADDING_SIZE <= work_cap) {
            memcpy(work, src, len);
            memset(work + len, 0, AV_INPUT_BUFFER_PADDING_SIZE);
            have_copy = 1;
        }
        int skipped = 0;
        if (kind == PV_IN_HDV) {
            p->hdv_q_head = (p->hdv_q_head + 1) % PV_HDV_QUEUE;
            p->hdv_q_n--;
            if (!have_copy)
                p->hdv_resync = 1;
        } else {
            p->pending_kind = PV_IN_NONE; /* consumed: drop-if-busy applies to the NEXT push */
            skipped = p->pending_skipped;
            p->pending_skipped = 0;
        }
        pthread_mutex_unlock(&p->in_mtx);

        /* The pictures the decoder holds do not fit what follows: forget them. Nothing new is
         * shown (the last frame stays up) until a sequence header starts the next GOP. */
        if (resync && p->hdv_ctx) {
            avcodec_flush_buffers(p->hdv_ctx);
            p->hdv_have_seq = 0;
        }

        /* one analog / DV push is one source frame; an HDV push is not one picture */
        if (skipped) {
            pthread_mutex_lock(&p->out_mtx);
            p->out_skipped += skipped;
            pthread_mutex_unlock(&p->out_mtx);
        }

        if (!have_copy)
            continue;
        switch (kind) {
        case PV_IN_ANALOG: decode_analog(p, work, w, h, is_pal); break;
        case PV_IN_DV:      decode_dv(p, work, len, is_pal); break;
        case PV_IN_HDV:      decode_hdv(p, work, len, pid); break;
        default: break;
        }
    }
    free(work);
    return NULL;
}

int marvin_previewer_wait(marvin_preview_t *p, uint64_t after_seq, int timeout_ms)
{
    if (!p)
        return -1;
    pthread_mutex_lock(&p->out_mtx);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    int rc = 0;
    while (p->seq <= after_seq) {
        int w = pthread_cond_timedwait(&p->out_cond, &p->out_mtx, &ts);
        if (w != 0) { rc = 0; goto done; }
    }
    rc = 1;
done:
    pthread_mutex_unlock(&p->out_mtx);
    return rc;
}

/* Lends slot idx out and drops it and every older frame from the queue. */
static void lend_slot(marvin_preview_t *p, int idx, marvin_frame_t *out)
{
    pv_buf_t *b = &p->bufs[idx];
    for (int i = 0; i < PV_NBUF; i++)
        if (p->bufs[i].queued && p->bufs[i].seq <= b->seq)
            p->bufs[i].queued = 0;
    p->locked_idx = idx;
    out->size = sizeof(*out);
    out->seq = b->seq;
    out->width = b->w; out->height = b->h;
    out->chroma_shift_x = b->shift_x; out->chroma_shift_y = b->shift_y;
    out->plane[0] = b->y; out->plane[1] = b->u; out->plane[2] = b->v;
    out->stride[0] = b->stride[0]; out->stride[1] = b->stride[1]; out->stride[2] = b->stride[2];
    out->matrix = b->matrix;
    out->full_range = b->full_range;
    out->dar_num = b->dar_num; out->dar_den = b->dar_den;
    out->interlaced = b->interlaced; out->top_field_first = b->tff;
    out->present_time = b->present_time;
}

marvin_status_t marvin_previewer_lock(marvin_preview_t *p, marvin_frame_t *out)
{
    if (!p)
        return MARVIN_ERR_STATE;
    pthread_mutex_lock(&p->out_mtx);
    if (p->ready_idx < 0 || !p->bufs[p->ready_idx].valid) {
        pthread_mutex_unlock(&p->out_mtx);
        return MARVIN_ERR_STATE;
    }
    lend_slot(p, p->ready_idx, out);
    pthread_mutex_unlock(&p->out_mtx);
    return MARVIN_OK;
}

marvin_status_t marvin_previewer_lock_due(marvin_preview_t *p, double now, marvin_frame_t *out)
{
    if (!p)
        return MARVIN_ERR_STATE;
    pthread_mutex_lock(&p->out_mtx);
    int pick = -1;
    for (int i = 0; i < PV_NBUF; i++) {
        const pv_buf_t *b = &p->bufs[i];
        if (b->queued && b->present_time <= now && (pick < 0 || b->seq > p->bufs[pick].seq))
            pick = i;
    }
    if (pick < 0) {
        pthread_mutex_unlock(&p->out_mtx);
        return MARVIN_ERR_STATE;
    }
    lend_slot(p, pick, out);
    pthread_mutex_unlock(&p->out_mtx);
    return MARVIN_OK;
}

int marvin_previewer_next_time(marvin_preview_t *p, double *t)
{
    if (!p)
        return 0;
    pthread_mutex_lock(&p->out_mtx);
    int found = 0;
    for (int i = 0; i < PV_NBUF; i++) {
        const pv_buf_t *b = &p->bufs[i];
        if (b->queued && (!found || b->present_time < *t)) {
            *t = b->present_time;
            found = 1;
        }
    }
    pthread_mutex_unlock(&p->out_mtx);
    return found;
}

double marvin_previewer_delay(marvin_preview_t *p)
{
    if (!p)
        return 0;
    pthread_mutex_lock(&p->out_mtx);
    double d = p->pace.delay;
    pthread_mutex_unlock(&p->out_mtx);
    return d;
}

void marvin_previewer_set_sound_lag(marvin_preview_t *p, double seconds)
{
    if (!p)
        return;
    pthread_mutex_lock(&p->out_mtx);
    p->lag_want = seconds;
    pthread_mutex_unlock(&p->out_mtx);
}

void marvin_previewer_unlock(marvin_preview_t *p)
{
    if (!p)
        return;
    pthread_mutex_lock(&p->out_mtx);
    p->locked_idx = -1;
    pthread_mutex_unlock(&p->out_mtx);
}
