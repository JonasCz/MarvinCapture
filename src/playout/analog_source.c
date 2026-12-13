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

#include "analog_source.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif

#define AUDIO_MAX_FRAME 2048   /* samples per video frame at most (48 kHz / 25 = 1920) */
#define PENDING_MAX 16         /* frames held back waiting for their audio */

typedef struct {
    uint8_t *yuyv;
    int16_t *pcm;
    unsigned samples;
} item_t;

struct analog_source {
    AVFormatContext *fmt;
    AVIOContext *avio;      /* stdin only */
    int vidx, aidx;
    int is_stdin;
    analog_source_info_t info;
    int pix_fmt;            /* AVPixelFormat of the packets */
    int interlaced;         /* chroma of 4:2:0 input is per field */
    pinnacle_render_config_t rc;
    size_t pic_bytes;
    int loop;

    pthread_t thread;
    int thread_started;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    item_t *ring;
    unsigned ring_n, head, count;   /* head: next to deliver */
    int held;                       /* the consumer holds the item at head (delivered last) */
    int eof, stop;
    char error[256];
    unsigned long delivered;

    /* reader state */
    int16_t *afifo;                 /* stereo s16 */
    size_t afifo_len, afifo_cap;    /* in sample frames */
    uint64_t vframes;               /* frames emitted (audio slicing index) */
    int64_t first_vpts, first_apts; /* AV_NOPTS_VALUE until seen */
    int aligned;                    /* the audio start was aligned to the video start */
    uint8_t *pending[PENDING_MAX];  /* converted video waiting for its audio, a FIFO */
    unsigned pend_head, have_pending;
};

/* ---- conversions (pure) ---- */

static uint8_t full_to_limited_y(uint8_t v) { return (uint8_t)(16 + (v * 219 + 127) / 255); }
static uint8_t full_to_limited_c(uint8_t v) { return (uint8_t)(16 + (v * 224 + 127) / 255); }

int analog_convert_video(int av_pix_fmt, const uint8_t *src, size_t src_len, unsigned w, unsigned h,
                         int interlaced, uint8_t *out)
{
    enum AVPixelFormat f = (enum AVPixelFormat)av_pix_fmt;
    int need = av_image_get_buffer_size(f, (int)w, (int)h, 1);
    if (need < 0 || src_len < (size_t)need)
        return -1;
    size_t n = (size_t)w * h;
    int full = f == AV_PIX_FMT_YUVJ420P || f == AV_PIX_FMT_YUVJ422P || f == AV_PIX_FMT_YUVJ444P;
    switch (f) {
    case AV_PIX_FMT_YUYV422:
        memcpy(out, src, n * 2);
        return 0;
    case AV_PIX_FMT_UYVY422:
        for (size_t i = 0; i < n * 2; i += 2) {
            out[i] = src[i + 1];
            out[i + 1] = src[i];
        }
        return 0;
    case AV_PIX_FMT_YVYU422:
        for (size_t i = 0; i < n * 2; i += 4) {
            out[i] = src[i];
            out[i + 1] = src[i + 3];
            out[i + 2] = src[i + 2];
            out[i + 3] = src[i + 1];
        }
        return 0;
    case AV_PIX_FMT_GRAY8:
        for (size_t i = 0; i < n; i++) {
            out[2 * i] = src[i];
            out[2 * i + 1] = 0x80;
        }
        return 0;
    case AV_PIX_FMT_YUV422P: case AV_PIX_FMT_YUVJ422P:
    case AV_PIX_FMT_YUV420P: case AV_PIX_FMT_YUVJ420P:
    case AV_PIX_FMT_YUV411P: case AV_PIX_FMT_YUV444P: case AV_PIX_FMT_YUVJ444P: {
        const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f);
        unsigned cw = (unsigned)AV_CEIL_RSHIFT((int)w, d->log2_chroma_w);
        unsigned ch = (unsigned)AV_CEIL_RSHIFT((int)h, d->log2_chroma_h);
        const uint8_t *Y = src, *U = src + n, *V = U + (size_t)cw * ch;
        for (unsigned y = 0; y < h; y++) {
            unsigned cy;
            if (d->log2_chroma_h == 0)
                cy = y;
            else if (interlaced)
                cy = ((y >> 2) << 1) | (y & 1);   /* 4:2:0 chroma lines alternate by field */
            else
                cy = y >> 1;
            if (cy >= ch)
                cy = ch - 1;
            const uint8_t *yl = Y + (size_t)y * w, *ul = U + (size_t)cy * cw, *vl = V + (size_t)cy * cw;
            uint8_t *o = out + (size_t)y * w * 2;
            for (unsigned x = 0; x < w; x += 2) {
                unsigned cx = x >> d->log2_chroma_w;
                uint8_t u = ul[cx], v = vl[cx];
                if (d->log2_chroma_w == 0) {   /* 4:4:4: average the pair */
                    u = (uint8_t)((ul[x] + ul[x + 1 < w ? x + 1 : x] + 1) / 2);
                    v = (uint8_t)((vl[x] + vl[x + 1 < w ? x + 1 : x] + 1) / 2);
                }
                uint8_t y0 = yl[x], y1 = yl[x + 1 < w ? x + 1 : x];
                if (full) {
                    y0 = full_to_limited_y(y0);
                    y1 = full_to_limited_y(y1);
                    u = full_to_limited_c(u);
                    v = full_to_limited_c(v);
                }
                o[0] = y0;
                o[1] = u;
                o[2] = y1;
                o[3] = v;
                o += 4;
            }
        }
        return 0;
    }
    default:
        return -1;
    }
}

static int16_t sample_s16(int id, const uint8_t *p)
{
    switch (id) {
    case AV_CODEC_ID_PCM_S16LE: return (int16_t)(p[0] | (p[1] << 8));
    case AV_CODEC_ID_PCM_S16BE: return (int16_t)(p[1] | (p[0] << 8));
    case AV_CODEC_ID_PCM_S24LE: return (int16_t)(p[1] | (p[2] << 8));
    case AV_CODEC_ID_PCM_S32LE: return (int16_t)(p[2] | (p[3] << 8));
    case AV_CODEC_ID_PCM_F32LE: {
        float f;
        uint32_t u = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        memcpy(&f, &u, 4);
        float s = f * 32768.0f;
        if (s > 32767.0f) s = 32767.0f;
        if (s < -32768.0f) s = -32768.0f;
        return (int16_t)(s < 0 ? s - 0.5f : s + 0.5f);
    }
    case AV_CODEC_ID_PCM_U8: return (int16_t)((p[0] - 128) << 8);
    default: return 0;
    }
}

static int sample_bytes(int id)
{
    switch (id) {
    case AV_CODEC_ID_PCM_S16LE: case AV_CODEC_ID_PCM_S16BE: return 2;
    case AV_CODEC_ID_PCM_S24LE: return 3;
    case AV_CODEC_ID_PCM_S32LE: case AV_CODEC_ID_PCM_F32LE: return 4;
    case AV_CODEC_ID_PCM_U8: return 1;
    default: return 0;
    }
}

size_t analog_convert_audio(int id, int channels, const uint8_t *src, size_t len, int16_t *st,
                            size_t max_frames)
{
    int b = sample_bytes(id);
    if (!b || channels < 1)
        return 0;
    size_t fb = (size_t)b * channels, frames = len / fb;
    if (frames > max_frames)
        frames = max_frames;
    for (size_t i = 0; i < frames; i++) {
        const uint8_t *p = src + i * fb;
        int16_t l = sample_s16(id, p), r = channels > 1 ? sample_s16(id, p + b) : l;
        st[2 * i] = l;
        st[2 * i + 1] = r;
    }
    return frames;
}

/* ---- opening ---- */

static int stdin_read(void *opaque, uint8_t *buf, int size)
{
    (void)opaque;
    size_t n = fread(buf, 1, (size_t)size, stdin);
    if (n == 0)
        return AVERROR_EOF;
    return (int)n;
}

/* rawvideo's pixel format: the demuxer's, else from the stream's FourCC (FFmpeg's raw tag
 * table, which NUT and Matroska/AVI use) */
static int raw_pix_fmt(const AVCodecParameters *p)
{
    if (p->format != AV_PIX_FMT_NONE && p->format >= 0)
        return p->format;
    if (!p->codec_tag)
        return AV_PIX_FMT_NONE;
    for (const AVPixFmtDescriptor *d = av_pix_fmt_desc_next(NULL); d; d = av_pix_fmt_desc_next(d)) {
        enum AVPixelFormat f = av_pix_fmt_desc_get_id(d);
        if (avcodec_pix_fmt_to_codec_tag(f) == p->codec_tag)
            return f;
    }
    return AV_PIX_FMT_NONE;
}

analog_source_t *analog_source_open(const char *path, analog_source_info_t *info, char *err,
                                    size_t err_cap)
{
    analog_source_t *s = calloc(1, sizeof(*s));
    if (!s) {
        snprintf(err, err_cap, "out of memory");
        return NULL;
    }
    s->vidx = s->aidx = -1;
    s->first_vpts = s->first_apts = AV_NOPTS_VALUE;
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->cond, NULL);
    av_log_set_level(AV_LOG_ERROR);

    int rc;
    if (!strcmp(path, "-")) {
#if defined(_WIN32)
        _setmode(_fileno(stdin), _O_BINARY);
#endif
        s->is_stdin = 1;
        unsigned char *buf = av_malloc(1 << 20);
        s->avio = buf ? avio_alloc_context(buf, 1 << 20, 0, NULL, stdin_read, NULL, NULL) : NULL;
        s->fmt = avformat_alloc_context();
        if (!s->avio || !s->fmt) {
            snprintf(err, err_cap, "out of memory");
            goto fail;
        }
        s->avio->seekable = 0;
        s->fmt->pb = s->avio;
        s->fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
        rc = avformat_open_input(&s->fmt, NULL, NULL, NULL);
    } else {
        rc = avformat_open_input(&s->fmt, path, NULL, NULL);
    }
    if (rc < 0) {
        char e[128];
        av_strerror(rc, e, sizeof(e));
        snprintf(err, err_cap, "cannot read '%s': %s (NUT, Matroska, AVI and MOV are understood)",
                 path, e);
        goto fail;
    }
    avformat_find_stream_info(s->fmt, NULL);

    for (unsigned i = 0; i < s->fmt->nb_streams; i++) {
        AVCodecParameters *p = s->fmt->streams[i]->codecpar;
        if (p->codec_type == AVMEDIA_TYPE_VIDEO && s->vidx < 0)
            s->vidx = (int)i;
        else if (p->codec_type == AVMEDIA_TYPE_AUDIO && s->aidx < 0)
            s->aidx = (int)i;
    }
    if (s->vidx < 0) {
        snprintf(err, err_cap, "'%s' has no video stream", path);
        goto fail;
    }
    AVStream *vs = s->fmt->streams[s->vidx];
    AVCodecParameters *vp = vs->codecpar;
    if (vp->codec_id != AV_CODEC_ID_RAWVIDEO) {
        snprintf(err, err_cap, "the video is %s; only uncompressed video (rawvideo) is played. "
                 "Convert it, e.g. ffmpeg -i IN -c:v rawvideo -pix_fmt yuyv422 -c:a pcm_s16le "
                 "-f nut - | MarvinPlayoutAnalog -", avcodec_get_name(vp->codec_id));
        goto fail;
    }
    s->pix_fmt = raw_pix_fmt(vp);
    switch (s->pix_fmt) {
    case AV_PIX_FMT_YUYV422: case AV_PIX_FMT_UYVY422: case AV_PIX_FMT_YVYU422:
    case AV_PIX_FMT_GRAY8: case AV_PIX_FMT_YUV422P: case AV_PIX_FMT_YUVJ422P:
    case AV_PIX_FMT_YUV420P: case AV_PIX_FMT_YUVJ420P: case AV_PIX_FMT_YUV411P:
    case AV_PIX_FMT_YUV444P: case AV_PIX_FMT_YUVJ444P:
        break;
    default: {
        const char *n = av_get_pix_fmt_name((enum AVPixelFormat)s->pix_fmt);
        snprintf(err, err_cap, "pixel format %s is not supported (yuyv422, uyvy422, yuv422p, "
                 "yuv420p, yuv411p, yuv444p, gray)", n ? n : "unknown");
        goto fail;
    }
    }
    memset(info, 0, sizeof(*info));
    info->width = (unsigned)vp->width;
    info->height = (unsigned)vp->height;
    switch (vp->field_order) {
    case AV_FIELD_PROGRESSIVE: info->field_order = 0; break;
    case AV_FIELD_TT: case AV_FIELD_TB: info->field_order = 1; break;
    case AV_FIELD_BB: case AV_FIELD_BT: info->field_order = 2; break;
    default: info->field_order = -1; break;
    }
    AVRational fr = vs->avg_frame_rate.num ? vs->avg_frame_rate : vs->r_frame_rate;
    info->fps_num = fr.num;
    info->fps_den = fr.den;
    info->pix_fmt = av_get_pix_fmt_name((enum AVPixelFormat)s->pix_fmt);
    info->container = s->fmt->iformat ? s->fmt->iformat->name : "?";
    if (s->fmt->duration > 0)
        info->duration_s = s->fmt->duration / (double)AV_TIME_BASE;
    if (s->aidx >= 0) {
        AVCodecParameters *ap = s->fmt->streams[s->aidx]->codecpar;
        if (!sample_bytes(ap->codec_id)) {
            snprintf(err, err_cap, "the audio is %s; only PCM is played (pcm_s16le, s16be, s24le, "
                     "s32le, f32le, u8)", avcodec_get_name(ap->codec_id));
            goto fail;
        }
        info->has_audio = 1;
        info->audio_rate = (unsigned)ap->sample_rate;
        info->audio_channels = ap->ch_layout.nb_channels;
        info->audio_fmt = avcodec_get_name(ap->codec_id);
        if (info->audio_rate != 32000 && info->audio_rate != 44100 && info->audio_rate != 48000) {
            snprintf(err, err_cap, "the audio is %u Hz; the device plays 32000, 44100 or 48000 "
                     "(resample, e.g. ffmpeg ... -ar 48000)", info->audio_rate);
            goto fail;
        }
    }
    s->info = *info;
    return s;
fail:
    analog_source_close(s);
    return NULL;
}

/* ---- the reader ---- */

static int afifo_push(analog_source_t *s, const int16_t *st, size_t frames)
{
    if (s->afifo_len + frames > s->afifo_cap) {
        size_t cap = (s->afifo_len + frames) * 2 + 4096;
        int16_t *n = realloc(s->afifo, cap * 4);
        if (!n)
            return -1;
        s->afifo = n;
        s->afifo_cap = cap;
    }
    if (st)
        memcpy(s->afifo + 2 * s->afifo_len, st, frames * 4);
    else
        memset(s->afifo + 2 * s->afifo_len, 0, frames * 4);
    s->afifo_len += frames;
    return 0;
}

static void afifo_drop(analog_source_t *s, size_t frames)
{
    if (frames > s->afifo_len)
        frames = s->afifo_len;
    memmove(s->afifo, s->afifo + 2 * frames, (s->afifo_len - frames) * 4);
    s->afifo_len -= frames;
}

/* Puts the oldest pending frame and its audio into the ring (waits for room). 0 done, 1 its
 * audio is not there yet (only when !audio_final), -1 stop. */
static int emit(analog_source_t *s, int audio_final)
{
    unsigned want = pinnacle_render_audio_samples(&s->rc, s->vframes);
    if (s->aidx >= 0 && s->afifo_len < want && !audio_final)
        return 1;   /* wait for more audio */
    pthread_mutex_lock(&s->lock);
    while (!s->stop && s->count + (s->held ? 1 : 0) >= s->ring_n)
        pthread_cond_wait(&s->cond, &s->lock);
    if (s->stop) {
        pthread_mutex_unlock(&s->lock);
        return -1;
    }
    unsigned slot = (s->head + (s->held ? 1 : 0) + s->count) % s->ring_n;
    pthread_mutex_unlock(&s->lock);

    item_t *it = &s->ring[slot];
    memcpy(it->yuyv, s->pending[s->pend_head], s->pic_bytes);
    it->samples = 0;
    if (s->aidx >= 0) {
        unsigned n = want <= s->afifo_len ? want : (unsigned)s->afifo_len;
        memcpy(it->pcm, s->afifo, (size_t)n * 4);
        if (n < want)
            memset(it->pcm + 2 * n, 0, (size_t)(want - n) * 4);
        afifo_drop(s, n);
        it->samples = want;
    }
    s->vframes++;
    s->pend_head = (s->pend_head + 1) % PENDING_MAX;
    s->have_pending--;

    pthread_mutex_lock(&s->lock);
    s->count++;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
    return 0;
}

static void set_error(analog_source_t *s, const char *msg)
{
    pthread_mutex_lock(&s->lock);
    if (!s->error[0])
        snprintf(s->error, sizeof(s->error), "%s", msg);
    pthread_mutex_unlock(&s->lock);
}

static void *reader(void *arg)
{
    analog_source_t *s = arg;
    AVPacket *pkt = av_packet_alloc();
    int16_t *conv = malloc((size_t)1 << 22);
    AVStream *vs = s->fmt->streams[s->vidx];
    AVStream *as = s->aidx >= 0 ? s->fmt->streams[s->aidx] : NULL;
    unsigned rate = s->info.audio_rate;
    if (!pkt || !conv) {
        set_error(s, "out of memory");
        goto done;
    }
    for (;;) {
        int r = av_read_frame(s->fmt, pkt);
        if (r < 0) {
            if (r != AVERROR_EOF) {
                char e[128];
                av_strerror(r, e, sizeof(e));
                fprintf(stderr, "input: read error: %s; ending\n", e);
            }
            /* flush what is pending, with the audio there is */
            while (s->have_pending) {
                if (emit(s, 1) < 0)
                    goto done;
            }
            if (s->loop && !s->is_stdin &&
                av_seek_frame(s->fmt, -1, 0, AVSEEK_FLAG_BACKWARD) >= 0) {
                s->first_vpts = s->first_apts = AV_NOPTS_VALUE;
                s->aligned = 0;
                s->afifo_len = 0;
                continue;
            }
            break;
        }
        if (pkt->stream_index == s->vidx) {
            /* frames wait for their audio, but at most PENDING_MAX of them (a stream whose audio
             * is far behind, or missing, still plays: with silence) */
            if (s->have_pending == PENDING_MAX && emit(s, 1) < 0) {
                av_packet_unref(pkt);
                goto done;
            }
            if (s->first_vpts == AV_NOPTS_VALUE)
                s->first_vpts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : 0;
            unsigned slot = (s->pend_head + s->have_pending) % PENDING_MAX;
            if (analog_convert_video(s->pix_fmt, pkt->data, (size_t)pkt->size, s->rc.width,
                                     s->rc.height, s->interlaced, s->pending[slot]) != 0) {
                fprintf(stderr, "input: a video packet of %d bytes is not a whole %ux%u %s frame; "
                        "skipped\n", pkt->size, s->rc.width, s->rc.height, s->info.pix_fmt);
            } else {
                s->have_pending++;
                int e;
                while (s->have_pending && (e = emit(s, 0)) == 0)
                    ;
                if (s->have_pending && e < 0) {
                    av_packet_unref(pkt);
                    goto done;
                }
            }
        } else if (as && pkt->stream_index == s->aidx) {
            size_t n = analog_convert_audio(as->codecpar->codec_id, s->info.audio_channels,
                                            pkt->data, (size_t)pkt->size, conv, (size_t)1 << 20);
            if (!s->aligned && pkt->pts != AV_NOPTS_VALUE) {
                /* the audio's start against the video's: silence before it, or cut */
                s->first_apts = pkt->pts;
                if (s->first_vpts != AV_NOPTS_VALUE || s->vframes == 0) {
                    int64_t v0 = s->first_vpts != AV_NOPTS_VALUE
                                     ? av_rescale_q(s->first_vpts, vs->time_base, as->time_base)
                                     : pkt->pts;
                    int64_t d = av_rescale_q(pkt->pts - v0, as->time_base, (AVRational){ 1, (int)rate });
                    if (d > 0 && d < (int64_t)rate * 10)
                        afifo_push(s, NULL, (size_t)d);
                    else if (d < 0) {
                        size_t cut = (size_t)-d < n ? (size_t)-d : n;
                        memmove(conv, conv + 2 * cut, (n - cut) * 4);
                        n -= cut;
                    }
                }
                s->aligned = 1;
            }
            if (afifo_push(s, conv, n) < 0) {
                set_error(s, "out of memory");
                av_packet_unref(pkt);
                goto done;
            }
            int e = 1;
            while (s->have_pending && (e = emit(s, 0)) == 0)
                ;
            if (e < 0) {
                av_packet_unref(pkt);
                goto done;
            }
        }
        av_packet_unref(pkt);
    }
done:
    av_packet_free(&pkt);
    free(conv);
    pthread_mutex_lock(&s->lock);
    s->eof = 1;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
    return NULL;
}

int analog_source_start(analog_source_t *s, const pinnacle_render_config_t *rc, unsigned ring,
                        int loop, char *err, size_t err_cap)
{
    s->rc = *rc;
    s->loop = loop;
    s->pic_bytes = (size_t)rc->width * rc->height * 2;
    s->interlaced = !rc->progressive && s->info.field_order != 0;
    s->ring_n = ring < 4 ? 4 : ring;
    s->ring = calloc(s->ring_n, sizeof(item_t));
    if (!s->ring) {
        snprintf(err, err_cap, "out of memory");
        return -1;
    }
    for (unsigned i = 0; i < PENDING_MAX; i++)
        if (!(s->pending[i] = malloc(s->pic_bytes))) {
            snprintf(err, err_cap, "out of memory");
            return -1;
        }
    for (unsigned i = 0; i < s->ring_n; i++) {
        s->ring[i].yuyv = malloc(s->pic_bytes);
        s->ring[i].pcm = malloc((size_t)AUDIO_MAX_FRAME * 4);
        if (!s->ring[i].yuyv || !s->ring[i].pcm) {
            snprintf(err, err_cap, "out of memory for %u frames read ahead", s->ring_n);
            return -1;
        }
    }
    if (pthread_create(&s->thread, NULL, reader, s) != 0) {
        snprintf(err, err_cap, "cannot start the reader thread");
        return -1;
    }
    s->thread_started = 1;
    return 0;
}

void analog_source_wait(analog_source_t *s, unsigned n, volatile int *stop)
{
    if (n > s->ring_n - 1)
        n = s->ring_n - 1;
    pthread_mutex_lock(&s->lock);
    while (!s->eof && s->count < n && !(stop && *stop)) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&s->cond, &s->lock, &ts);
    }
    pthread_mutex_unlock(&s->lock);
}

int analog_source_next(analog_source_t *s, const uint8_t **yuyv, const uint8_t **pcm,
                       unsigned *samples)
{
    int r;
    pthread_mutex_lock(&s->lock);
    if (s->held) {   /* the consumer is done with the last one */
        s->held = 0;
        s->head = (s->head + 1) % s->ring_n;
        pthread_cond_broadcast(&s->cond);
    }
    if (s->count > 0) {
        item_t *it = &s->ring[s->head];
        s->count--;
        s->held = 1;
        s->delivered++;
        *yuyv = it->yuyv;
        *pcm = (const uint8_t *)it->pcm;
        *samples = it->samples;
        r = 1;
    } else {
        r = s->eof ? -1 : 0;
    }
    pthread_mutex_unlock(&s->lock);
    return r;
}

unsigned analog_source_queued(analog_source_t *s)
{
    pthread_mutex_lock(&s->lock);
    unsigned n = s->count;
    pthread_mutex_unlock(&s->lock);
    return n;
}

unsigned long analog_source_delivered(analog_source_t *s)
{
    pthread_mutex_lock(&s->lock);
    unsigned long n = s->delivered;
    pthread_mutex_unlock(&s->lock);
    return n;
}

const char *analog_source_error(analog_source_t *s)
{
    return s->error[0] ? s->error : NULL;
}

void analog_source_close(analog_source_t *s)
{
    if (!s)
        return;
    if (s->thread_started) {
        pthread_mutex_lock(&s->lock);
        s->stop = 1;
        pthread_cond_broadcast(&s->cond);
        pthread_mutex_unlock(&s->lock);
        /* a reader blocked in fread() on stdin returns at the producer's end or exit */
        pthread_join(s->thread, NULL);
    }
    if (s->fmt)
        avformat_close_input(&s->fmt);
    if (s->avio) {
        av_freep(&s->avio->buffer);
        avio_context_free(&s->avio);
    }
    if (s->ring)
        for (unsigned i = 0; i < s->ring_n; i++) {
            free(s->ring[i].yuyv);
            free(s->ring[i].pcm);
        }
    free(s->ring);
    for (unsigned i = 0; i < PENDING_MAX; i++)
        free(s->pending[i]);
    free(s->afifo);
    pthread_mutex_destroy(&s->lock);
    pthread_cond_destroy(&s->cond);
    free(s);
}
