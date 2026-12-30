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

#include "marvin_playback.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
#include <libavutil/pixdesc.h>
#include <libavutil/rational.h>

#include "../core/marvin_log.h"
#include "../sinks/marvin_sink.h"
#include "marvin_audio_resample.h"
#include "marvin_preview.h"
#include "marvin_thread_boost.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PB_RATE 48000
#define PB_NBUF 6                 /* decoded pictures held ahead of the clock */
#define PB_RING_FRAMES (PB_RATE * 3)
#define PB_AUDIO_AHEAD 1.5        /* seconds of decoded sound kept ahead */
#define PB_PKT_BYTES (48u << 20)  /* demuxed but not decoded: at most this much ... */
#define PB_PKT_SECONDS 4.0        /* ... and this many seconds of pictures */
#define PB_PREROLL_AUDIO 0.12     /* sound decoded before the clock starts */
#define PB_SYNC_TOLERANCE 0.04    /* the sound may be this far off the picture */

/* ---- packet queue ----------------------------------------------------------------------- */

typedef struct {
    AVPacket **pkt;
    int cap, head, n;
    size_t bytes;
} pb_queue_t;

static int q_push(pb_queue_t *q, AVPacket *p)
{
    if (q->n == q->cap) {
        int nc = q->cap ? q->cap * 2 : 64;
        AVPacket **np = malloc(sizeof(*np) * (size_t)nc);
        if (!np)
            return 0;
        for (int i = 0; i < q->n; i++)
            np[i] = q->pkt[(q->head + i) % q->cap];
        free(q->pkt);
        q->pkt = np;
        q->cap = nc;
        q->head = 0;
    }
    q->pkt[(q->head + q->n) % q->cap] = p;
    q->n++;
    q->bytes += (size_t)p->size;
    return 1;
}

static AVPacket *q_pop(pb_queue_t *q)
{
    if (!q->n)
        return NULL;
    AVPacket *p = q->pkt[q->head];
    q->head = (q->head + 1) % q->cap;
    q->n--;
    q->bytes -= (size_t)p->size;
    return p;
}

static void q_clear(pb_queue_t *q)
{
    AVPacket *p;
    while ((p = q_pop(q)))
        av_packet_free(&p);
}

static void q_free(pb_queue_t *q)
{
    q_clear(q);
    free(q->pkt);
    memset(q, 0, sizeof(*q));
}

/* ---- the player ------------------------------------------------------------------------- */

typedef struct {
    uint8_t *plane[3];
    size_t cap[3];
    int w, h, stride[3], shift_x, shift_y;
    marvin_matrix_t matrix;
    int full_range, dar_num, dar_den, interlaced, tff;
    int queued, reserved, show_now;
    uint64_t seq;
    double pts;
} pb_buf_t;

struct marvin_player {
    /* decode thread only (and open / close) */
    AVFormatContext *fmt;
    int vidx, aidx;
    AVCodecContext *vdec, *adec;
    int raw_yuyv;                 /* uncompressed YUY2: the packets are the pictures */
    double t0;                    /* the file's start time: timestamps are made relative to it */
    double vtb, atb;              /* stream time bases in seconds */
    double frame_dur;
    pb_queue_t vq, aq;
    AVFrame *vframe, *aframe;
    int vframe_pending;           /* vframe decoded, waiting for a free picture slot */
    int v_flushed, a_flushed, v_done, a_done, demux_eof;
    double next_vpts, next_apts;
    marvin_resampler_t rs;
    int16_t *conv, *rsbuf;
    size_t conv_cap, rsbuf_cap;
    int late_skipping;

    marvin_media_info_t info;

    pthread_t thread;
    int started;
    pthread_mutex_t mu;
    pthread_cond_t cv;            /* wakes the decode thread */
    pthread_cond_t out_cv;        /* wakes marvin_player_wait() */

    /* guarded by mu */
    int stop;
    int playing, ended;
    marvin_status_t error;
    int seek_pending;
    double seek_target;
    int seeking;                  /* the seek's (or open's) picture is not out yet */
    int preroll;                  /* the clock waits for the first picture / sound */
    int pics_since_seek;
    double discard_until;         /* frames ending before this are not wanted (a seek's target) */
    int clock_running;
    double anchor_wall, anchor_media, hold_pos;
    double end_pts;               /* the latest end of a picture or sound decoded */
    int all_done;                 /* every stream decoded to its end */
    pb_buf_t bufs[PB_NBUF];
    int locked_idx;
    uint64_t seq;
    int16_t *ring;                /* PB_RING_FRAMES stereo frames */
    size_t ring_r, ring_n;
    double ring_pts;              /* media time of the ring's first frame */
    int ring_valid;
};

static double tb_sec(AVRational r) { return r.den ? (double)r.num / r.den : 0; }

/* ---- opening ---------------------------------------------------------------------------- */

static void copy_name(char *dst, size_t cap, const char *src)
{
    if (!src)
        src = "";
    size_t n = strlen(src);
    if (n >= cap)
        n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

static int is_yuyv_raw(const AVCodecParameters *cp)
{
    return cp->codec_id == AV_CODEC_ID_RAWVIDEO &&
           (cp->format == AV_PIX_FMT_YUYV422 || cp->codec_tag == MKTAG('Y', 'U', 'Y', '2'));
}

/* DAR from a sample aspect ratio, or a guess from the picture size when there is none. */
static void dar_of(int w, int h, AVRational sar, int *num, int *den)
{
    if (w <= 0 || h <= 0) {
        *num = 4; *den = 3;
        return;
    }
    if (sar.num > 0 && sar.den > 0) {
        av_reduce(num, den, (int64_t)w * sar.num, (int64_t)h * sar.den, 1 << 16);
        if (*num > 0 && *den > 0)
            return;
    }
    if ((w == 720 || w == 704) && (h == 576 || h == 480)) { *num = 4; *den = 3; return; }
    if (w == 1440 && h == 1080) { *num = 16; *den = 9; return; }
    av_reduce(num, den, w, h, 1 << 16);
}

static marvin_status_t open_input(const char *path, AVFormatContext **out_fmt, marvin_media_info_t *info,
                                  int *vidx, int *aidx)
{
    marvin_sink_av_log_install();
    AVFormatContext *fmt = NULL;
    if (!path || !*path || avformat_open_input(&fmt, path, NULL, NULL) < 0)
        return MARVIN_ERR_IO;
    if (avformat_find_stream_info(fmt, NULL) < 0) {
        avformat_close_input(&fmt);
        return MARVIN_ERR_IO;
    }
    int v = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    int a = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, v >= 0 ? v : -1, NULL, 0);
    if (v < 0 && a < 0) {
        avformat_close_input(&fmt);
        return MARVIN_ERR_IO;
    }
    memset(info, 0, sizeof(*info));
    info->size = sizeof(*info);
    copy_name(info->container, sizeof(info->container), fmt->iformat ? fmt->iformat->name : "");
    if (fmt->duration > 0)
        info->duration = fmt->duration / (double)AV_TIME_BASE;
    int v_ok = 0, a_ok = 0;
    if (v >= 0) {
        AVStream *st = fmt->streams[v];
        AVCodecParameters *cp = st->codecpar;
        info->has_video = 1;
        info->width = cp->width;
        info->height = cp->height;
        dar_of(cp->width, cp->height, av_guess_sample_aspect_ratio(fmt, st, NULL), &info->dar_num, &info->dar_den);
        AVRational fr = st->avg_frame_rate.num > 0 ? st->avg_frame_rate : st->r_frame_rate;
        info->frame_rate = fr.num > 0 && fr.den > 0 ? (double)fr.num / fr.den : 0;
        info->interlaced = cp->field_order != AV_FIELD_PROGRESSIVE && cp->field_order != AV_FIELD_UNKNOWN;
        copy_name(info->video_codec, sizeof(info->video_codec), avcodec_get_name(cp->codec_id));
        v_ok = is_yuyv_raw(cp) || avcodec_find_decoder(cp->codec_id) != NULL;
        if (info->duration <= 0 && st->duration > 0)
            info->duration = st->duration * tb_sec(st->time_base);
    }
    if (a >= 0) {
        AVCodecParameters *cp = fmt->streams[a]->codecpar;
        info->has_audio = 1;
        info->audio_rate = cp->sample_rate;
        info->audio_channels = cp->ch_layout.nb_channels;
        copy_name(info->audio_codec, sizeof(info->audio_codec), avcodec_get_name(cp->codec_id));
        a_ok = avcodec_find_decoder(cp->codec_id) != NULL;
    }
    info->playable = v >= 0 ? v_ok : a_ok;
    *out_fmt = fmt;
    if (vidx) *vidx = v;
    if (aidx) *aidx = a;
    return MARVIN_OK;
}

static AVCodecContext *open_decoder(AVStream *st, int threads)
{
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec)
        return NULL;
    AVCodecContext *c = avcodec_alloc_context3(codec);
    if (!c)
        return NULL;
    if (avcodec_parameters_to_context(c, st->codecpar) < 0) {
        avcodec_free_context(&c);
        return NULL;
    }
    c->pkt_timebase = st->time_base;
    if (threads) {
        c->thread_count = 0;   /* as many as there are cores */
        c->thread_type = FF_THREAD_SLICE | FF_THREAD_FRAME;
    }
    if (avcodec_open2(c, codec, NULL) < 0) {
        avcodec_free_context(&c);
        return NULL;
    }
    return c;
}

marvin_status_t marvin_playback_probe(const char *path, marvin_media_info_t *out)
{
    if (!out)
        return MARVIN_ERR_ARG;
    marvin_media_info_t info;
    AVFormatContext *fmt = NULL;
    marvin_status_t st = open_input(path, &fmt, &info, NULL, NULL);
    if (st != MARVIN_OK)
        return st;
    avformat_close_input(&fmt);
    *out = info;
    return MARVIN_OK;
}

/* ---- pictures ---------------------------------------------------------------------------- */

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

static marvin_matrix_t matrix_of(const AVFrame *f)
{
    if (f->colorspace == AVCOL_SPC_BT709)
        return MARVIN_MATRIX_BT709;
    if (f->colorspace == AVCOL_SPC_BT470BG || f->colorspace == AVCOL_SPC_SMPTE170M)
        return MARVIN_MATRIX_BT601;
    return f->height >= 720 ? MARVIN_MATRIX_BT709 : MARVIN_MATRIX_BT601;
}

/* Fills b from a decoded picture; 0 for a format the renderers do not take. */
static int fill_from_avframe(pb_buf_t *b, const AVFrame *f)
{
    int sx, sy, full = 0;
    switch (f->format) {
    case AV_PIX_FMT_YUVJ420P: full = 1; /* fall through */
    case AV_PIX_FMT_YUV420P: sx = 1; sy = 1; break;
    case AV_PIX_FMT_YUVJ422P: full = 1; /* fall through */
    case AV_PIX_FMT_YUV422P: sx = 1; sy = 0; break;
    case AV_PIX_FMT_YUV411P: sx = 2; sy = 0; break;
    case AV_PIX_FMT_YUVJ444P: full = 1; /* fall through */
    case AV_PIX_FMT_YUV444P: sx = 0; sy = 0; break;
    default: return 0;
    }
    int w = f->width, h = f->height, cw = w >> sx, ch = h >> sy;
    if (w <= 0 || h <= 0 || cw <= 0 || ch <= 0)
        return 0;
    int dims[3][2] = { { w, h }, { cw, ch }, { cw, ch } };
    for (int i = 0; i < 3; i++) {
        if (!ensure_cap(&b->plane[i], &b->cap[i], (size_t)dims[i][0] * dims[i][1]))
            return 0;
        for (int row = 0; row < dims[i][1]; row++)
            memcpy(b->plane[i] + (size_t)row * dims[i][0], f->data[i] + (size_t)row * f->linesize[i],
                   (size_t)dims[i][0]);
        b->stride[i] = dims[i][0];
    }
    b->w = w; b->h = h;
    b->shift_x = sx; b->shift_y = sy;
    b->matrix = matrix_of(f);
    b->full_range = full || f->color_range == AVCOL_RANGE_JPEG;
    b->interlaced = (f->flags & AV_FRAME_FLAG_INTERLACED) != 0;
    b->tff = (f->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) != 0;
    return 1;
}

/* An uncompressed YUY2 picture into planes; 0 if the packet is too short. */
static int fill_from_yuyv(pb_buf_t *b, const uint8_t *src, size_t len, int w, int h)
{
    if (w <= 1 || h <= 0 || len < (size_t)w * h * 2)
        return 0;
    int cw = w / 2;
    if (!ensure_cap(&b->plane[0], &b->cap[0], (size_t)w * h) ||
        !ensure_cap(&b->plane[1], &b->cap[1], (size_t)cw * h) ||
        !ensure_cap(&b->plane[2], &b->cap[2], (size_t)cw * h))
        return 0;
    for (int row = 0; row < h; row++) {
        const uint8_t *s = src + (size_t)row * w * 2;
        uint8_t *yd = b->plane[0] + (size_t)row * w, *ud = b->plane[1] + (size_t)row * cw,
                *vd = b->plane[2] + (size_t)row * cw;
        for (int x = 0; x < cw; x++) {
            yd[2 * x] = s[4 * x];
            ud[x] = s[4 * x + 1];
            yd[2 * x + 1] = s[4 * x + 2];
            vd[x] = s[4 * x + 3];
        }
    }
    b->w = w; b->h = h;
    b->stride[0] = w; b->stride[1] = cw; b->stride[2] = cw;
    b->shift_x = 1; b->shift_y = 0;
    b->matrix = MARVIN_MATRIX_BT601;
    b->full_range = 0;
    b->interlaced = 1;
    b->tff = 1;
    return 1;
}

/* ---- the clock (mu held) ------------------------------------------------------------------ */

static double media_now(const marvin_player_t *p, double now)
{
    if (!p->clock_running)
        return p->hold_pos;
    double t = p->anchor_media + (now - p->anchor_wall);
    return t > p->anchor_media ? t : p->anchor_media;
}

static void start_clock(marvin_player_t *p, double now)
{
    p->clock_running = 1;
    p->anchor_wall = now;
    p->anchor_media = p->hold_pos;
    pthread_cond_broadcast(&p->out_cv);
}

static int any_queued(const marvin_player_t *p)
{
    for (int i = 0; i < PB_NBUF; i++)
        if (p->bufs[i].queued)
            return 1;
    return 0;
}

/* The preroll is over once the first picture is out (or there is no picture to wait for) and a
 * little sound is decoded (or the sound cannot get ahead: its stream ended, or every picture
 * slot is full and the decoder cannot go on without the clock). */
static void check_preroll(marvin_player_t *p, double now)
{
    if (!p->preroll || p->seek_pending)
        return;
    int pic = p->vidx < 0 || p->pics_since_seek > 0 || p->v_done;
    int full = 1;
    for (int i = 0; i < PB_NBUF; i++)
        if (!p->bufs[i].queued && !p->bufs[i].reserved && i != p->locked_idx)
            full = 0;
    int snd = !p->adec || p->a_done || p->ring_n >= (size_t)(PB_PREROLL_AUDIO * PB_RATE) || full;
    if (!(pic && snd) && !p->all_done)
        return;
    p->preroll = 0;
    if (p->playing && !p->clock_running)
        start_clock(p, now);
}

/* Ends playback once everything is decoded and the clock has passed the last picture / sound. */
static void check_end(marvin_player_t *p, double now)
{
    if (!p->playing || !p->all_done || p->preroll || p->seek_pending)
        return;
    if (any_queued(p))   /* a picture still to show */
        return;
    if (media_now(p, now) + 1e-3 < p->end_pts && p->clock_running)
        return;
    p->hold_pos = p->end_pts > 0 ? p->end_pts : media_now(p, now);
    p->clock_running = 0;
    p->playing = 0;
    p->ended = 1;
    pthread_cond_broadcast(&p->out_cv);
}

static double clamp_target(const marvin_player_t *p, double t)
{
    if (!(t > 0))
        return 0;
    double dur = p->info.duration > p->end_pts ? p->info.duration : p->end_pts;
    if (dur > 0) {
        double last = dur - (p->frame_dur > 0 ? p->frame_dur : 0.04);
        if (t > last)
            t = last > 0 ? last : 0;
    }
    return t;
}

static void request_seek(marvin_player_t *p, double t)
{
    p->seek_pending = 1;
    p->seek_target = t;
    p->seeking = 1;
    p->preroll = 1;
    p->hold_pos = t;
    p->clock_running = 0;
    p->ended = 0;
    for (int i = 0; i < PB_NBUF; i++)
        p->bufs[i].queued = 0;
    pthread_cond_broadcast(&p->cv);
}

/* ---- audio into the ring ---------------------------------------------------------------- */

static int ensure_pcm(int16_t **buf, size_t *cap, size_t frames)
{
    if (*cap >= frames)
        return 1;
    int16_t *nb = realloc(*buf, frames * 4);
    if (!nb)
        return 0;
    *buf = nb;
    *cap = frames;
    return 1;
}

static int16_t sample_s16(const AVFrame *f, int ch, int i)
{
    int chans = f->ch_layout.nb_channels;
    if (ch >= chans)
        ch = chans - 1;
    enum AVSampleFormat fmt = (enum AVSampleFormat)f->format;
    int planar = av_sample_fmt_is_planar(fmt);
    const uint8_t *base = planar ? f->extended_data[ch] : f->extended_data[0];
    int idx = planar ? i : i * chans + ch;
    switch (av_get_packed_sample_fmt(fmt)) {
    case AV_SAMPLE_FMT_U8: return (int16_t)((((const uint8_t *)base)[idx] - 128) << 8);
    case AV_SAMPLE_FMT_S16: return ((const int16_t *)base)[idx];
    case AV_SAMPLE_FMT_S32: return (int16_t)(((const int32_t *)base)[idx] >> 16);
    case AV_SAMPLE_FMT_FLT: {
        float v = ((const float *)base)[idx] * 32767.0f;
        return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    case AV_SAMPLE_FMT_DBL: {
        double v = ((const double *)base)[idx] * 32767.0;
        return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    default: return 0;
    }
}

/* Appends frames of 48 kHz stereo to the ring (mu held), its media time `pts`. */
static void ring_append(marvin_player_t *p, const int16_t *pcm, size_t n, double pts)
{
    if (!p->ring_valid) {
        p->ring_valid = 1;
        p->ring_pts = pts;
        p->ring_n = 0;
        p->ring_r = 0;
    } else {
        double end = p->ring_pts + (double)p->ring_n / PB_RATE;
        if (pts > end + 0.1) {   /* a gap in the sound: silence, so what follows keeps its time */
            size_t gap = (size_t)((pts - end) * PB_RATE);
            while (gap > 0 && p->ring_n < PB_RING_FRAMES) {
                size_t w = (p->ring_r + p->ring_n) % PB_RING_FRAMES;
                p->ring[2 * w] = p->ring[2 * w + 1] = 0;
                p->ring_n++;
                gap--;
            }
        }
    }
    for (size_t i = 0; i < n && p->ring_n < PB_RING_FRAMES; i++) {
        size_t w = (p->ring_r + p->ring_n) % PB_RING_FRAMES;
        p->ring[2 * w] = pcm[2 * i];
        p->ring[2 * w + 1] = pcm[2 * i + 1];
        p->ring_n++;
    }
    double end = p->ring_pts + (double)p->ring_n / PB_RATE;
    if (end > p->end_pts)
        p->end_pts = end;
}

static void handle_audio(marvin_player_t *p, const AVFrame *f)
{
    int n = f->nb_samples, rate = f->sample_rate > 0 ? f->sample_rate : PB_RATE;
    if (n <= 0 || f->ch_layout.nb_channels <= 0)
        return;
    double pts = f->best_effort_timestamp != AV_NOPTS_VALUE ? f->best_effort_timestamp * p->atb - p->t0
                                                             : p->next_apts;
    p->next_apts = pts + (double)n / rate;
    if (!ensure_pcm(&p->conv, &p->conv_cap, (size_t)n))
        return;
    for (int i = 0; i < n; i++) {
        p->conv[2 * i] = sample_s16(f, 0, i);
        p->conv[2 * i + 1] = sample_s16(f, 1, i);
    }
    size_t out_cap = (size_t)n * PB_RATE / rate + 16;
    if (!ensure_pcm(&p->rsbuf, &p->rsbuf_cap, out_cap))
        return;
    size_t got = marvin_resample_s16_stereo(&p->rs, p->conv, (size_t)n, rate, p->rsbuf, out_cap, PB_RATE);
    const int16_t *pcm = p->rsbuf;
    pthread_mutex_lock(&p->mu);
    if (!p->seek_pending) {
        double cut = p->discard_until - pts;   /* a seek's target inside this piece: from there */
        if (cut > 0) {
            size_t skip = (size_t)(cut * PB_RATE);
            if (skip >= got)
                got = 0;
            else {
                pcm += 2 * skip;
                got -= skip;
                pts += (double)skip / PB_RATE;
            }
        }
        if (got > 0)
            ring_append(p, pcm, got, pts);
        check_preroll(p, marvin_previewer_clock());
    }
    pthread_mutex_unlock(&p->mu);
}

/* ---- pictures into the slots ------------------------------------------------------------- */

static int free_slot(marvin_player_t *p)
{
    for (int i = 0; i < PB_NBUF; i++)
        if (!p->bufs[i].queued && !p->bufs[i].reserved && i != p->locked_idx)
            return i;
    return -1;
}

/* Publishes a picture with timestamp pts: from a decoded frame (f) or a YUY2 packet (raw).
 * Returns 0 when there is no free slot yet (try again later), 1 when done with it (published
 * or not wanted). */
static int handle_picture(marvin_player_t *p, const AVFrame *f, const AVPacket *raw, double pts)
{
    double dur = p->frame_dur > 0 ? p->frame_dur : 0.04;
    pthread_mutex_lock(&p->mu);
    if (p->seek_pending || p->stop) {
        pthread_mutex_unlock(&p->mu);
        return 1;
    }
    if (pts + dur * 0.999 <= p->discard_until) {   /* before the seek's target */
        pthread_mutex_unlock(&p->mu);
        return 1;
    }
    double now = marvin_previewer_clock();
    if (p->clock_running && !p->seeking && pts + dur < media_now(p, now) - 0.1) {
        /* too late to be shown: drop it, and skip the pictures nothing refers to until caught up */
        if (p->vdec && !p->late_skipping) {
            p->vdec->skip_frame = AVDISCARD_NONREF;
            p->late_skipping = 1;
        }
        pthread_mutex_unlock(&p->mu);
        return 1;
    }
    if (p->late_skipping && p->vdec) {
        p->vdec->skip_frame = AVDISCARD_DEFAULT;
        p->late_skipping = 0;
    }
    int idx = free_slot(p);
    if (idx < 0) {
        pthread_mutex_unlock(&p->mu);
        return 0;
    }
    pb_buf_t *b = &p->bufs[idx];
    b->reserved = 1;
    pthread_mutex_unlock(&p->mu);

    int ok = f ? fill_from_avframe(b, f)
               : fill_from_yuyv(b, raw->data, (size_t)raw->size, p->info.width, p->info.height);
    if (ok) {
        /* the container's aspect if it has one (Matroska, MOV), else the picture's (DV flags
         * 16:9 per frame) */
        AVRational sar = av_guess_sample_aspect_ratio(p->fmt, p->fmt->streams[p->vidx], (AVFrame *)f);
        dar_of(b->w, b->h, sar, &b->dar_num, &b->dar_den);
    }

    pthread_mutex_lock(&p->mu);
    b->reserved = 0;
    if (ok && !p->seek_pending && !p->stop) {
        b->pts = pts;
        b->queued = 1;
        b->seq = ++p->seq;
        b->show_now = p->seeking;   /* a seek's picture is shown even while paused */
        p->seeking = 0;
        p->pics_since_seek++;
        if (pts + dur > p->end_pts)
            p->end_pts = pts + dur;
        check_preroll(p, marvin_previewer_clock());
        pthread_cond_broadcast(&p->out_cv);
    }
    pthread_mutex_unlock(&p->mu);
    return 1;
}

static double frame_pts(marvin_player_t *p, int64_t ts)
{
    double dur = p->frame_dur > 0 ? p->frame_dur : 0.04;
    double pts = ts != AV_NOPTS_VALUE ? ts * p->vtb - p->t0 : p->next_vpts;
    p->next_vpts = pts + dur;
    return pts;
}

/* ---- the decode thread -------------------------------------------------------------------- */

static void do_seek(marvin_player_t *p, double target)
{
    int64_t ts = (int64_t)((target + p->t0) * AV_TIME_BASE);
    if (av_seek_frame(p->fmt, -1, ts, AVSEEK_FLAG_BACKWARD) < 0 &&
        avformat_seek_file(p->fmt, -1, INT64_MIN, ts, ts, 0) < 0) {
        /* no index to seek with: from the start, discarding up to the target */
        avio_seek(p->fmt->pb, 0, SEEK_SET);
        avformat_flush(p->fmt);
    }
    q_clear(&p->vq);
    q_clear(&p->aq);
    if (p->vdec) {
        avcodec_flush_buffers(p->vdec);
        p->vdec->skip_frame = AVDISCARD_DEFAULT;
    }
    if (p->adec)
        avcodec_flush_buffers(p->adec);
    p->late_skipping = 0;
    if (p->vframe_pending) {
        av_frame_unref(p->vframe);
        p->vframe_pending = 0;
    }
    p->v_flushed = p->a_flushed = 0;
    p->v_done = p->vidx < 0;
    p->a_done = !p->adec;
    p->demux_eof = 0;
    p->next_vpts = p->next_apts = target;
    marvin_resampler_reset(&p->rs);
}

/* Reads one packet into its queue. 0 at the end of the file. */
static int demux_one(marvin_player_t *p)
{
    AVPacket *pkt = av_packet_alloc();
    if (!pkt)
        return 0;
    int r = av_read_frame(p->fmt, pkt);
    if (r < 0) {
        av_packet_free(&pkt);
        return 0;
    }
    if (pkt->stream_index == p->vidx && !p->v_done) {
        if (q_push(&p->vq, pkt))
            return 1;
    } else if (pkt->stream_index == p->aidx && p->adec && !p->a_done) {
        if (q_push(&p->aq, pkt))
            return 1;
    }
    av_packet_free(&pkt);
    return 1;
}

/* One step of video decoding: 1 if it did something, 0 if it needs a free slot or a packet. */
static int video_step(marvin_player_t *p)
{
    if (p->v_done)
        return 0;
    if (p->raw_yuyv) {
        AVPacket *pkt = p->vq.n ? p->vq.pkt[p->vq.head] : NULL;
        if (!pkt) {
            if (p->demux_eof) { p->v_done = 1; return 1; }
            return 0;
        }
        double pts = frame_pts(p, pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts);
        if (!handle_picture(p, NULL, pkt, pts)) {
            p->next_vpts = pts;   /* the same picture again later */
            return 0;
        }
        pkt = q_pop(&p->vq);
        av_packet_free(&pkt);
        return 1;
    }
    if (p->vframe_pending) {
        double pts = frame_pts(p, p->vframe->best_effort_timestamp);
        if (!handle_picture(p, p->vframe, NULL, pts)) {
            p->next_vpts = pts;
            return 0;
        }
        av_frame_unref(p->vframe);
        p->vframe_pending = 0;
        return 1;
    }
    int r = avcodec_receive_frame(p->vdec, p->vframe);
    if (r == 0) {
        p->vframe_pending = 1;
        return 1;
    }
    if (r == AVERROR_EOF) {
        p->v_done = 1;
        return 1;
    }
    /* EAGAIN: the decoder wants a packet */
    AVPacket *pkt = q_pop(&p->vq);
    if (pkt) {
        avcodec_send_packet(p->vdec, pkt);   /* a damaged packet is skipped */
        av_packet_free(&pkt);
        return 1;
    }
    if (p->demux_eof && !p->v_flushed) {
        avcodec_send_packet(p->vdec, NULL);
        p->v_flushed = 1;
        return 1;
    }
    return 0;
}

static int audio_room(marvin_player_t *p)
{
    pthread_mutex_lock(&p->mu);
    double ahead = p->ring_valid ? (double)p->ring_n / PB_RATE : 0;
    int room = p->ring_n + PB_RATE / 2 < PB_RING_FRAMES && ahead < PB_AUDIO_AHEAD;
    pthread_mutex_unlock(&p->mu);
    return room;
}

static int audio_step(marvin_player_t *p)
{
    if (p->a_done || !audio_room(p))
        return 0;
    int r = avcodec_receive_frame(p->adec, p->aframe);
    if (r == 0) {
        handle_audio(p, p->aframe);
        av_frame_unref(p->aframe);
        return 1;
    }
    if (r == AVERROR_EOF) {
        p->a_done = 1;
        return 1;
    }
    AVPacket *pkt = q_pop(&p->aq);
    if (pkt) {
        avcodec_send_packet(p->adec, pkt);
        av_packet_free(&pkt);
        return 1;
    }
    if (p->demux_eof && !p->a_flushed) {
        avcodec_send_packet(p->adec, NULL);
        p->a_flushed = 1;
        return 1;
    }
    return 0;
}

static int queues_full(const marvin_player_t *p)
{
    if (p->vq.bytes + p->aq.bytes >= PB_PKT_BYTES)
        return 1;
    double fd = p->frame_dur > 0 ? p->frame_dur : 0.04;
    return p->vidx >= 0 && p->vq.n * fd >= PB_PKT_SECONDS;
}

static void *pb_thread(void *arg)
{
    marvin_player_t *p = arg;
    for (;;) {
        pthread_mutex_lock(&p->mu);
        if (p->stop) {
            pthread_mutex_unlock(&p->mu);
            break;
        }
        if (p->seek_pending) {
            double target = p->seek_target;
            p->seek_pending = 0;
            pthread_mutex_unlock(&p->mu);
            do_seek(p, target);
            pthread_mutex_lock(&p->mu);
            if (!p->seek_pending) {
                for (int i = 0; i < PB_NBUF; i++)
                    p->bufs[i].queued = 0;
                p->ring_n = 0;
                p->ring_r = 0;
                p->ring_valid = 0;
                p->discard_until = target;
                p->pics_since_seek = 0;
                p->all_done = 0;
            }
            pthread_mutex_unlock(&p->mu);
            continue;
        }
        pthread_mutex_unlock(&p->mu);

        int did = 0;
        if (p->adec)
            did |= audio_step(p);
        if (p->vidx >= 0)
            did |= video_step(p);
        if (!did && !p->demux_eof && !queues_full(p)) {
            if (!demux_one(p))
                p->demux_eof = 1;
            did = 1;
        }

        pthread_mutex_lock(&p->mu);
        int done = p->demux_eof && p->v_done && p->a_done;
        if (done && !p->all_done) {
            p->all_done = 1;
            if (p->seeking) {   /* a seek past the last picture: nothing to show */
                p->seeking = 0;
            }
            check_preroll(p, marvin_previewer_clock());
            pthread_cond_broadcast(&p->out_cv);
        }
        if (!did && !p->stop && !p->seek_pending) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 20 * 1000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&p->cv, &p->mu, &ts);
        }
        pthread_mutex_unlock(&p->mu);
    }
    return NULL;
}

/* ---- open / close ------------------------------------------------------------------------ */

static void free_player(marvin_player_t *p)
{
    q_free(&p->vq);
    q_free(&p->aq);
    av_frame_free(&p->vframe);
    av_frame_free(&p->aframe);
    if (p->vdec) avcodec_free_context(&p->vdec);
    if (p->adec) avcodec_free_context(&p->adec);
    if (p->fmt) avformat_close_input(&p->fmt);
    for (int i = 0; i < PB_NBUF; i++)
        for (int k = 0; k < 3; k++)
            free(p->bufs[i].plane[k]);
    free(p->ring);
    free(p->conv);
    free(p->rsbuf);
    pthread_mutex_destroy(&p->mu);
    pthread_cond_destroy(&p->cv);
    pthread_cond_destroy(&p->out_cv);
    free(p);
}

marvin_status_t marvin_playback_open(const char *path, marvin_player_t **out)
{
    if (!out)
        return MARVIN_ERR_ARG;
    *out = NULL;
    marvin_player_t *p = calloc(1, sizeof(*p));
    if (!p)
        return MARVIN_ERR_NOMEM;
    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->cv, NULL);
    pthread_cond_init(&p->out_cv, NULL);
    p->locked_idx = -1;
    marvin_status_t st = open_input(path, &p->fmt, &p->info, &p->vidx, &p->aidx);
    if (st != MARVIN_OK) {
        free_player(p);
        return st;
    }
    if (!p->info.playable) {
        free_player(p);
        return MARVIN_ERR_CODEC;
    }
    p->t0 = p->fmt->start_time != AV_NOPTS_VALUE ? p->fmt->start_time / (double)AV_TIME_BASE : 0;
    if (p->vidx >= 0) {
        AVStream *vs = p->fmt->streams[p->vidx];
        p->vtb = tb_sec(vs->time_base);
        p->frame_dur = p->info.frame_rate > 0 ? 1.0 / p->info.frame_rate : 0.04;
        p->raw_yuyv = is_yuyv_raw(vs->codecpar);
        if (!p->raw_yuyv && !(p->vdec = open_decoder(vs, 1))) {
            free_player(p);
            return MARVIN_ERR_CODEC;
        }
    }
    if (p->aidx >= 0) {
        AVStream *as = p->fmt->streams[p->aidx];
        p->atb = tb_sec(as->time_base);
        p->adec = open_decoder(as, 0);   /* none: played without sound */
        if (!p->adec)
            marvin_logf(MARVIN_LOG_WARN, "playback: no decoder for the sound (%s)\n", p->info.audio_codec);
    }
    p->vframe = av_frame_alloc();
    p->aframe = av_frame_alloc();
    p->ring = malloc((size_t)PB_RING_FRAMES * 4);
    if (!p->vframe || !p->aframe || !p->ring) {
        free_player(p);
        return MARVIN_ERR_NOMEM;
    }
    p->v_done = p->vidx < 0;
    p->a_done = !p->adec;
    /* paused at the start, its first picture on its way, as after a seek to 0 */
    p->seeking = p->vidx >= 0;
    p->preroll = 1;
    marvin_resampler_reset(&p->rs);
    if (marvin_thread_create_normal(&p->thread, pb_thread, p) != 0) {
        free_player(p);
        return MARVIN_ERR_INTERNAL;
    }
    p->started = 1;
    marvin_logf(MARVIN_LOG_INFO, "playback: %s (%s, %s / %s, %.1f s)\n", path, p->info.container,
                p->info.video_codec, p->info.audio_codec, p->info.duration);
    *out = p;
    return MARVIN_OK;
}

void marvin_playback_close(marvin_player_t *p)
{
    if (!p)
        return;
    if (p->started) {
        pthread_mutex_lock(&p->mu);
        p->stop = 1;
        pthread_cond_broadcast(&p->cv);
        pthread_cond_broadcast(&p->out_cv);
        pthread_mutex_unlock(&p->mu);
        pthread_join(p->thread, NULL);
    }
    free_player(p);
}

marvin_status_t marvin_playback_info(marvin_player_t *p, marvin_media_info_t *out)
{
    if (!p || !out)
        return MARVIN_ERR_ARG;
    *out = p->info;   /* written only before the thread started */
    return MARVIN_OK;
}

/* ---- control ----------------------------------------------------------------------------- */

void marvin_playback_play(marvin_player_t *p)
{
    if (!p)
        return;
    pthread_mutex_lock(&p->mu);
    double now = marvin_previewer_clock();
    if (p->ended || (p->all_done && !any_queued(p) && !p->seeking &&
                     p->hold_pos + 1e-3 >= p->end_pts && p->end_pts > 0))
        request_seek(p, 0);
    p->ended = 0;
    p->playing = 1;
    if (!p->preroll && !p->seek_pending && !p->clock_running)
        start_clock(p, now);
    pthread_cond_broadcast(&p->cv);
    pthread_cond_broadcast(&p->out_cv);
    pthread_mutex_unlock(&p->mu);
}

void marvin_playback_pause(marvin_player_t *p)
{
    if (!p)
        return;
    pthread_mutex_lock(&p->mu);
    if (p->clock_running) {
        p->hold_pos = media_now(p, marvin_previewer_clock());
        p->clock_running = 0;
    }
    p->playing = 0;
    pthread_cond_broadcast(&p->out_cv);
    pthread_mutex_unlock(&p->mu);
}

void marvin_playback_seek(marvin_player_t *p, double seconds)
{
    if (!p)
        return;
    pthread_mutex_lock(&p->mu);
    request_seek(p, clamp_target(p, seconds));
    pthread_cond_broadcast(&p->out_cv);
    pthread_mutex_unlock(&p->mu);
}

marvin_status_t marvin_playback_status(marvin_player_t *p, marvin_player_status_t *out)
{
    if (!p || !out)
        return MARVIN_ERR_ARG;
    pthread_mutex_lock(&p->mu);
    double now = marvin_previewer_clock();
    check_end(p, now);
    double dur = p->info.duration;
    if (p->all_done && p->end_pts > dur)
        dur = p->end_pts;
    double pos = p->seek_pending || p->seeking ? p->hold_pos : media_now(p, now);
    if (pos < 0) pos = 0;
    if (dur > 0 && pos > dur) pos = dur;
    out->size = sizeof(*out);
    out->position = pos;
    out->duration = dur;
    out->playing = p->playing;
    out->ended = p->ended;
    out->seeking = p->seek_pending || p->seeking;
    out->error = p->error;
    pthread_mutex_unlock(&p->mu);
    return MARVIN_OK;
}

/* ---- the renderer's side ----------------------------------------------------------------- */

/* Can slot i be shown at some point without a play / seek first? (mu held) */
static int schedulable(const marvin_player_t *p, int i)
{
    const pb_buf_t *b = &p->bufs[i];
    return b->queued && (b->show_now || p->clock_running);
}

static double present_of(const marvin_player_t *p, const pb_buf_t *b, double now)
{
    if (b->show_now)
        return now;
    return p->anchor_wall + (b->pts - p->anchor_media);
}

int marvin_playback_wait(marvin_player_t *p, uint64_t after_seq, int timeout_ms)
{
    if (!p)
        return -1;
    pthread_mutex_lock(&p->mu);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    int rc = 0;
    for (;;) {
        if (p->stop) { rc = -1; break; }
        for (int i = 0; i < PB_NBUF; i++)
            if (schedulable(p, i) && p->bufs[i].seq > after_seq)
                rc = 1;
        if (rc)
            break;
        if (pthread_cond_timedwait(&p->out_cv, &p->mu, &ts) != 0)
            break;
    }
    pthread_mutex_unlock(&p->mu);
    return rc;
}

marvin_status_t marvin_playback_lock_due(marvin_player_t *p, double now, marvin_frame_t *out)
{
    if (!p || !out)
        return MARVIN_ERR_ARG;
    pthread_mutex_lock(&p->mu);
    check_end(p, marvin_previewer_clock());
    int pick = -1;
    for (int i = 0; i < PB_NBUF; i++) {
        if (!schedulable(p, i) || present_of(p, &p->bufs[i], now) > now)
            continue;
        if (pick < 0 || p->bufs[i].seq > p->bufs[pick].seq)
            pick = i;
    }
    if (pick < 0) {
        pthread_mutex_unlock(&p->mu);
        return MARVIN_ERR_STATE;
    }
    pb_buf_t *b = &p->bufs[pick];
    for (int i = 0; i < PB_NBUF; i++)
        if (p->bufs[i].queued && p->bufs[i].seq <= b->seq)
            p->bufs[i].queued = 0;
    p->locked_idx = pick;
    out->size = sizeof(*out);
    out->seq = b->seq;
    out->width = b->w;
    out->height = b->h;
    out->chroma_shift_x = b->shift_x;
    out->chroma_shift_y = b->shift_y;
    for (int k = 0; k < 3; k++) {
        out->plane[k] = b->plane[k];
        out->stride[k] = b->stride[k];
    }
    out->matrix = b->matrix;
    out->full_range = b->full_range;
    out->dar_num = b->dar_num;
    out->dar_den = b->dar_den;
    out->interlaced = b->interlaced;
    out->top_field_first = b->tff;
    out->present_time = present_of(p, b, now);
    b->show_now = 0;
    pthread_cond_broadcast(&p->cv);   /* slots are free again */
    pthread_mutex_unlock(&p->mu);
    return MARVIN_OK;
}

void marvin_playback_unlock(marvin_player_t *p)
{
    if (!p)
        return;
    pthread_mutex_lock(&p->mu);
    p->locked_idx = -1;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mu);
}

int marvin_playback_next_time(marvin_player_t *p, double *t)
{
    if (!p || !t)
        return 0;
    pthread_mutex_lock(&p->mu);
    double now = marvin_previewer_clock();
    int found = 0;
    for (int i = 0; i < PB_NBUF; i++) {
        if (!schedulable(p, i))
            continue;
        double pt = present_of(p, &p->bufs[i], now);
        if (!found || pt < *t) {
            *t = pt;
            found = 1;
        }
    }
    pthread_mutex_unlock(&p->mu);
    return found;
}

int marvin_playback_audio_read(marvin_player_t *p, int16_t *out, int max_frames, double latency)
{
    if (!out || max_frames <= 0)
        return 0;
    memset(out, 0, (size_t)max_frames * 4);
    if (!p)
        return max_frames;
    pthread_mutex_lock(&p->mu);
    double now = marvin_previewer_clock();
    check_end(p, now);
    if (!p->clock_running || !p->ring_valid || p->seek_pending || p->preroll) {
        pthread_mutex_unlock(&p->mu);
        return max_frames;
    }
    if (!(latency >= 0 && latency < 1))
        latency = 0;
    double heard = p->anchor_media + (now + latency - p->anchor_wall);
    double err = p->ring_pts - heard;   /* > 0: the sound is early, < 0: late */
    size_t pos = 0;
    if (err > PB_SYNC_TOLERANCE) {
        size_t wait = (size_t)(err * PB_RATE);
        pos = wait < (size_t)max_frames ? wait : (size_t)max_frames;
    } else if (err < -PB_SYNC_TOLERANCE) {
        size_t skip = (size_t)(-err * PB_RATE);
        if (skip > p->ring_n)
            skip = p->ring_n;
        p->ring_r = (p->ring_r + skip) % PB_RING_FRAMES;
        p->ring_n -= skip;
        p->ring_pts += (double)skip / PB_RATE;
    }
    while (pos < (size_t)max_frames && p->ring_n > 0) {
        out[2 * pos] = p->ring[2 * p->ring_r];
        out[2 * pos + 1] = p->ring[2 * p->ring_r + 1];
        p->ring_r = (p->ring_r + 1) % PB_RING_FRAMES;
        p->ring_n--;
        p->ring_pts += 1.0 / PB_RATE;
        pos++;
    }
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mu);
    return max_frames;
}

/* ---- thumbnails -------------------------------------------------------------------------- */

static uint32_t to_argb(const float m[12], int y, int u, int v)
{
    float fy = y / 255.0f, fu = u / 255.0f, fv = v / 255.0f;
    float rgb[3];
    for (int k = 0; k < 3; k++) {
        float c = m[4 * k] * fy + m[4 * k + 1] * fu + m[4 * k + 2] * fv + m[4 * k + 3];
        rgb[k] = c < 0 ? 0 : c > 1 ? 1 : c;
    }
    return 0xff000000u | ((uint32_t)(rgb[0] * 255 + 0.5f) << 16) | ((uint32_t)(rgb[1] * 255 + 0.5f) << 8) |
           (uint32_t)(rgb[2] * 255 + 0.5f);
}

/* Area-averaged downscale of the planes into argb (out_w x out_h). */
static void scale_to_argb(const pb_buf_t *b, int out_w, int out_h, uint32_t *argb)
{
    float m[12];
    marvin_yuv_to_rgb_matrix(b->matrix, b->full_range, m);
    for (int oy = 0; oy < out_h; oy++) {
        int y0 = (int)((int64_t)oy * b->h / out_h), y1 = (int)((int64_t)(oy + 1) * b->h / out_h);
        if (y1 <= y0) y1 = y0 + 1;
        for (int ox = 0; ox < out_w; ox++) {
            int x0 = (int)((int64_t)ox * b->w / out_w), x1 = (int)((int64_t)(ox + 1) * b->w / out_w);
            if (x1 <= x0) x1 = x0 + 1;
            /* at most 4 x 4 samples per output pixel: plenty for a thumbnail */
            int sy = (y1 - y0 + 3) / 4, sx = (x1 - x0 + 3) / 4;
            long ys = 0, us = 0, vs = 0, n = 0;
            for (int y = y0; y < y1; y += sy) {
                for (int x = x0; x < x1; x += sx) {
                    ys += b->plane[0][(size_t)y * b->stride[0] + x];
                    us += b->plane[1][(size_t)(y >> b->shift_y) * b->stride[1] + (x >> b->shift_x)];
                    vs += b->plane[2][(size_t)(y >> b->shift_y) * b->stride[2] + (x >> b->shift_x)];
                    n++;
                }
            }
            argb[(size_t)oy * out_w + ox] = to_argb(m, (int)(ys / n), (int)(us / n), (int)(vs / n));
        }
    }
}

marvin_status_t marvin_playback_thumbnail(const char *path, int max_w, int max_h, uint32_t *argb,
                                          int *out_w, int *out_h)
{
    if (!argb || !out_w || !out_h || max_w < 1 || max_h < 1 || max_w > 4096 || max_h > 4096)
        return MARVIN_ERR_ARG;
    marvin_media_info_t info;
    AVFormatContext *fmt = NULL;
    int vidx = -1;
    marvin_status_t st = open_input(path, &fmt, &info, &vidx, NULL);
    if (st != MARVIN_OK)
        return st;
    if (vidx < 0 || !info.playable) {
        avformat_close_input(&fmt);
        return MARVIN_ERR_CODEC;
    }
    AVStream *vs = fmt->streams[vidx];
    int raw = is_yuyv_raw(vs->codecpar);
    AVCodecContext *dec = raw ? NULL : open_decoder(vs, 0);
    AVPacket *pkt = av_packet_alloc();
    AVFrame *f = av_frame_alloc();
    pb_buf_t b;
    memset(&b, 0, sizeof(b));
    int got = 0;
    st = MARVIN_ERR_CODEC;
    if ((raw || dec) && pkt && f) {
        double t0 = fmt->start_time != AV_NOPTS_VALUE ? fmt->start_time / (double)AV_TIME_BASE : 0;
        double target = info.duration > 0 && info.duration < 2 ? info.duration / 2 : 1.0;
        double tb = tb_sec(vs->time_base);
        if (av_seek_frame(fmt, -1, (int64_t)((target + t0) * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD) < 0)
            target = 0;   /* cannot seek: the first picture will do */
        int budget = 400;   /* packets: a damaged file must not keep us here */
        while (!got && budget-- > 0) {
            int r = av_read_frame(fmt, pkt);
            if (r < 0) {
                if (dec)
                    avcodec_send_packet(dec, NULL);
            } else if (pkt->stream_index != vidx) {
                av_packet_unref(pkt);
                continue;
            } else if (raw) {
                double pts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts * tb - t0 : target;
                if (pts + 0.05 >= target && fill_from_yuyv(&b, pkt->data, (size_t)pkt->size, info.width, info.height))
                    got = 1;
                av_packet_unref(pkt);
                continue;
            } else {
                avcodec_send_packet(dec, pkt);
                av_packet_unref(pkt);
            }
            while (!got && avcodec_receive_frame(dec, f) == 0) {
                double pts = f->best_effort_timestamp != AV_NOPTS_VALUE ? f->best_effort_timestamp * tb - t0 : target;
                if ((pts + 0.05 >= target || r < 0) && fill_from_avframe(&b, f)) {
                    dar_of(b.w, b.h, av_guess_sample_aspect_ratio(fmt, vs, f), &b.dar_num, &b.dar_den);
                    got = 1;
                }
                av_frame_unref(f);
            }
            if (r < 0)
                break;
        }
        if (got && raw)
            dar_of(b.w, b.h, av_guess_sample_aspect_ratio(fmt, vs, NULL), &b.dar_num, &b.dar_den);
    }
    if (got) {
        int x, y, w, h;
        marvin_fit_rect(b.dar_num, b.dar_den, max_w, max_h, &x, &y, &w, &h);
        if (w < 1) w = 1;
        if (h < 1) h = 1;
        scale_to_argb(&b, w, h, argb);
        *out_w = w;
        *out_h = h;
        st = MARVIN_OK;
    }
    for (int k = 0; k < 3; k++)
        free(b.plane[k]);
    av_frame_free(&f);
    av_packet_free(&pkt);
    if (dec)
        avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    return st;
}
