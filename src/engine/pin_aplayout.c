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

/* Analog playout on the aplay image (pin_aplayout.h). */

#include "pin_aplayout.h"
#include "pin_images.h"

#include "pin_anaplay.h"
#include "pin_aplay.h"
#include "pin_audio_resample.h"
#include "pin_devsel.h"
#include "pin_session.h"

#include "../core/pin_log.h"
#include "../core/pinnacle_bringup.h"
#include "../core/pinnacle_fpkt.h"
#include "../core/pinnacle_lock.h"
#include "../core/pinnacle_mode.h"
#include "../core/pinnacle_winusb.h"
#include "../core/pin_thread_boost.h"
#include "../sinks/pin_sink.h"
#include "fx2fw_proto.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libusb-1.0/libusb.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <windows.h>
#endif

#define SAA_I2C 0x4a
#define ADV_I2C 0x54
/* The OUT queue per endpoint: the mode table's aplay row (pin_session_usbq: 250 ms of the stream over
 * both endpoints, ~165 x 16 KiB each; settings [USB] aplay_queued_ms). It was 8 (~12 ms of lead, on
 * the guess that the producer running ahead in pin_anaplay's queues was enough): on a loaded machine
 * (Linux, 6 cores busy with other jobs, 2026-12-19) the playout thread, which also decodes the file,
 * was off the CPU for longer than that and the image counted ~4000 late lines in 40 s. */

static void msleep(unsigned ms)
{
#if defined(_WIN32)
    Sleep(ms);
#else
    struct timespec ts = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

static uint64_t mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ------------------------------------------------------------------ ADV7179 */

size_t pin_aplayout_adv_regs(int ntsc, uint8_t (*out)[2], size_t cap)
{
    /* MR0 standard + luma filter, MR1 0x10 (all three DACs on), MR2 0, MR3 0x08 (DAC A = Y, B = CVBS,
     * C = C: S-Video and composite at once), MR4; TR0 0x08 (subordinate mode 0: EAV / SAV, BLANK
     * input off), TR1 0; the subcarrier (FSC 0-3). docs/reference/fpga-aplay.md#encoder-set-up, round13-lib.sh. */
    const uint8_t pal[] = { 0x05, 0x10, 0x00, 0x08, 0x00, 0x08, 0x00, 0xcb, 0x8a, 0x09, 0x2a };
    const uint8_t nts[] = { 0x00, 0x10, 0x00, 0x08, 0x10, 0x08, 0x00, 0x1e, 0x7c, 0xf0, 0x21 };
    const uint8_t regs[] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c };
    size_t n = 0;
    for (size_t i = 0; i < sizeof(regs) && n < cap; i++, n++) {
        out[n][0] = regs[i];
        out[n][1] = ntsc ? nts[i] : pal[i];
    }
    return n;
}

/* ------------------------------------------------------------------ the unit (our firmware) */

typedef struct ohw ohw_t;
typedef struct {
    ohw_t *h;
    struct libusb_transfer *t;
    uint8_t *buf;
    int busy;
} oxfer_t;

struct ohw {
    pinnacle_bringup_t *bu;
    pthread_mutex_t mu;
    oxfer_t *x[2];
    unsigned nx;
    size_t chunk;
    unsigned inflight;
    int failed;
    int gone;                     /* a transfer or the event handling said LIBUSB_*_NO_DEVICE */
    int ev_rc;                    /* libusb_handle_events*'s error that stopped the event thread, 0 none */
    int xfer_status;              /* the first failed transfer's status (LIBUSB_TRANSFER_*), 0 none */
    pthread_t ev;
    volatile int ev_stop;
    int ev_running;
};

static int od_setup(void *u)
{
    ohw_t *h = u;
    if (libusb_set_interface_alt_setting(h->bu->dev->handle, PINNACLE_INTERFACE_NUM, 2) != 0)
        return -1;
    /* Windows: the driver's own timeout on the OUT pipes, so a killed process does not leave the unit
     * "in use" until a replug (vendor era: pinnacle_render.c, 3000 ms; after the last alt change) */
    const uint8_t outs[2] = { PIN_APLAY_EP_A, PIN_APLAY_EP_B };
    pinnacle_winusb_pipe_timeout(h->bu->dev, outs, 2, 3000);
    return pinnacle_fx2fw_line(&h->bu->fw, FX2FW_LINE_FPGA_BLK, FX2FW_LEVEL_LOW, NULL) == PINNACLE_FX2FW_OK ? 0 : -1;
}

static int od_wr(void *u, uint8_t reg, uint8_t v)
{
    ohw_t *h = u;
    return pinnacle_bringup_reg_write(h->bu, reg, &v, 1);
}

static int od_rd(void *u, uint8_t reg, uint8_t *v, unsigned n)
{
    ohw_t *h = u;
    return pinnacle_bringup_reg_read(h->bu, reg, v, n);
}

static int od_i2c_wr(void *u, uint8_t addr, const uint8_t *b, unsigned n)
{
    ohw_t *h = u;
    int acked = 0;
    return pinnacle_fx2fw_i2c_write(&h->bu->fw, addr, b, (int)n, &acked) == PINNACLE_FX2FW_OK && acked == (int)n ? 0 : -1;
}

static int od_i2c_rd(void *u, uint8_t addr, uint8_t reg, uint8_t *v)
{
    ohw_t *h = u;
    return pinnacle_fx2fw_i2c_read(&h->bu->fw, addr, &reg, 1, v, 1) == PINNACLE_FX2FW_OK ? 0 : -1;
}

static int od_line(void *u, unsigned line, int high)
{
    ohw_t *h = u;
    return pinnacle_fx2fw_line(&h->bu->fw, (uint8_t)line, high ? FX2FW_LEVEL_HIGH : FX2FW_LEVEL_LOW, NULL) ==
                   PINNACLE_FX2FW_OK ? 0 : -1;
}

static void LIBUSB_CALL od_cb(struct libusb_transfer *t)
{
    oxfer_t *x = t->user_data;
    ohw_t *h = x->h;
    pthread_mutex_lock(&h->mu);
    x->busy = 0;
    h->inflight--;
    if (t->status != LIBUSB_TRANSFER_COMPLETED || t->actual_length != t->length) {
        if (!h->ev_stop && !h->failed)
            pin_logf(PIN_LOG_WARN, "playout: EP %02x: transfer %s (%d of %d bytes)\n", t->endpoint,
                     t->status == LIBUSB_TRANSFER_NO_DEVICE ? "failed: the unit is gone (unplugged or powered off)"
                     : t->status == LIBUSB_TRANSFER_TIMED_OUT ? "timed out" : "failed", t->actual_length, t->length);
        if (!h->xfer_status && t->status != LIBUSB_TRANSFER_CANCELLED)
            h->xfer_status = t->status == LIBUSB_TRANSFER_COMPLETED ? -1 : (int)t->status;   /* -1: short */
        if (t->status == LIBUSB_TRANSFER_NO_DEVICE)
            h->gone = 1;
        h->failed = 1;
    }
    pthread_mutex_unlock(&h->mu);
}

/* The USB thread of the playout: events only (od_cb is bookkeeping), boosted as the capture read
 * loop (vendor era: pout_hw_link.c it_sender, pin_thread_boost) */
static void *od_events(void *arg)
{
    ohw_t *h = arg;
    pin_thread_boost_t b;
    pin_thread_boost(&b);
    pin_logf(PIN_LOG_INFO, "playout: USB thread priority %s\n", pin_thread_boost_desc(&b));
    while (!h->ev_stop) {
        struct timeval tv = { 0, 20000 };
        int rc = libusb_handle_events_timeout_completed(h->bu->dev->usb_ctx, &tv, NULL);
        int gone = 0;
        if (!pinnacle_usb_events_failed(rc, &gone))
            continue;
        /* the output cannot go on: nothing completes any more. Marked failed, so the producer's
         * next out_queue stops it with the reason (out_failure); out_stop's bounded wait then leaves
         * the transfers still in flight to libusb (od_free) */
        pthread_mutex_lock(&h->mu);
        h->failed = 1;
        h->ev_rc = rc;
        if (gone)
            h->gone = 1;
        pthread_mutex_unlock(&h->mu);
        pin_logf(PIN_LOG_ERROR, "playout: USB event handling failed: %s (%d): the output stops\n",
                 libusb_error_name(rc), rc);
        break;
    }
    pin_thread_unboost(&b);
    return NULL;
}

static int od_failure(void *u, char *why, size_t cap)
{
    ohw_t *h = u;
    pthread_mutex_lock(&h->mu);
    int gone = h->gone, ev_rc = h->ev_rc, xs = h->xfer_status;
    pthread_mutex_unlock(&h->mu);
    if (gone)
        snprintf(why, cap, "the unit was disconnected");
    else if (ev_rc)
        snprintf(why, cap, "USB event handling failed: %s", libusb_error_name(ev_rc));
    else if (xs > 0)
        snprintf(why, cap, "a USB transfer %s", xs == LIBUSB_TRANSFER_TIMED_OUT ? "timed out" : "failed");
    else if (xs < 0)
        snprintf(why, cap, "a USB transfer was cut short");
    else
        snprintf(why, cap, "a USB transfer could not be submitted");
    return gone;
}

static int od_out_start(void *u, unsigned transfers, size_t chunk)
{
    ohw_t *h = u;
    h->nx = transfers < 2 ? 2 : transfers > 8192 ? 8192 : transfers;
    h->chunk = chunk;
    for (int e = 0; e < 2; e++) {
        h->x[e] = calloc(h->nx, sizeof(oxfer_t));
        if (!h->x[e])
            return -1;
    }
    for (int e = 0; e < 2; e++)
        for (unsigned k = 0; k < h->nx; k++) {
            oxfer_t *x = &h->x[e][k];
            x->h = h;
            x->t = libusb_alloc_transfer(0);
            x->buf = malloc(chunk);
            if (!x->t || !x->buf)
                return -1;
        }
    h->ev_stop = 0;
    if (pthread_create(&h->ev, NULL, od_events, h) != 0)
        return -1;
    h->ev_running = 1;
    return 0;
}

static int od_out_queue(void *u, int ep, const uint8_t *data, size_t len)
{
    ohw_t *h = u;
    int e = ep == PIN_APLAY_EP_B;
    pthread_mutex_lock(&h->mu);
    if (h->failed) {
        pthread_mutex_unlock(&h->mu);
        return -1;
    }
    oxfer_t *x = NULL;
    for (unsigned k = 0; k < h->nx && !x; k++)
        if (!h->x[e][k].busy)
            x = &h->x[e][k];
    if (!x || len > h->chunk) {
        pthread_mutex_unlock(&h->mu);
        return x ? -1 : 1;
    }
    memcpy(x->buf, data, len);
    libusb_fill_bulk_transfer(x->t, h->bu->dev->handle, (unsigned char)ep, x->buf, (int)len, od_cb, x, 2000);
    x->busy = 1;
    h->inflight++;
    int rc = libusb_submit_transfer(x->t);
    if (rc != 0) {
        x->busy = 0;
        h->inflight--;
        h->failed = 1;
        if (rc == LIBUSB_ERROR_NO_DEVICE)
            h->gone = 1;
    }
    pthread_mutex_unlock(&h->mu);
    return rc ? -1 : 0;
}

static unsigned od_inflight(void *u)
{
    ohw_t *h = u;
    pthread_mutex_lock(&h->mu);
    unsigned n = h->inflight;
    pthread_mutex_unlock(&h->mu);
    return n;
}

static void od_out_stop(void *u)
{
    ohw_t *h = u;
    if (!h->ev_running)
        return;
    uint64_t t0 = mono_ms();
    while (od_inflight(h) && mono_ms() - t0 < 1000)
        msleep(5);
    pthread_mutex_lock(&h->mu);
    for (int e = 0; e < 2; e++)
        for (unsigned k = 0; k < h->nx; k++)
            if (h->x[e][k].busy)
                libusb_cancel_transfer(h->x[e][k].t);
    pthread_mutex_unlock(&h->mu);
    t0 = mono_ms();
    while (od_inflight(h) && mono_ms() - t0 < 2000)
        msleep(5);
    h->ev_stop = 1;
    pthread_join(h->ev, NULL);
    h->ev_running = 0;
}

static void od_sleep(void *u, unsigned ms)
{
    (void)u;
    msleep(ms);
}

static void od_free(void *u)
{
    ohw_t *h = u;
    od_out_stop(h);
    int stuck = od_inflight(h) != 0;
    for (int e = 0; e < 2; e++)
        for (unsigned k = 0; h->x[e] && k < h->nx; k++) {
            if (stuck && h->x[e][k].busy)
                continue;   /* never completed: left to libusb rather than freed under it */
            if (h->x[e][k].t)
                libusb_free_transfer(h->x[e][k].t);
            free(h->x[e][k].buf);
        }
    pthread_mutex_destroy(&h->mu);
    if (!stuck) {
        free(h->x[0]);
        free(h->x[1]);
        free(h);
    }
}

static int hw_device(pinnacle_bringup_t *bu, pin_aplayout_hw_t *hw)
{
    memset(hw, 0, sizeof(*hw));
    ohw_t *h = calloc(1, sizeof(*h));
    if (!h)
        return -1;
    h->bu = bu;
    pthread_mutex_init(&h->mu, NULL);
    hw->user = h;
    hw->setup = od_setup;
    hw->reg_write = od_wr;
    hw->reg_read = od_rd;
    hw->i2c_write = od_i2c_wr;
    hw->i2c_read = od_i2c_rd;
    hw->line = od_line;
    hw->out_start = od_out_start;
    hw->out_queue = od_out_queue;
    hw->out_failure = od_failure;
    hw->out_inflight = od_inflight;
    hw->out_stop = od_out_stop;
    hw->sleep_ms = od_sleep;
    hw->free = od_free;
    return 0;
}

/* ------------------------------------------------------------------ sources */

typedef struct {
    /* the test clip */
    pin_avsync_gen_t gen;
    uint64_t frame;
    /* a file */
    AVFormatContext *fmt;
    AVCodecContext *vdec, *adec;
    int vi, ai;
    int raw_yuyv;                  /* uncompressed YUY2 (the analog AVI): the packets are the frames */
    AVPacket *pkt;
    AVFrame *fr;
    int eof;
    pin_resampler_t rs;
    int16_t *pcm, *rsb;
    size_t pcm_cap, rsb_cap;
    /* what is ready to push */
    uint8_t *uyvy;                 /* one frame */
    int have_frame;
    int16_t *aq;                   /* audio waiting (stereo frames) */
    size_t aq_n, aq_cap;
} source_t;

static int aq_add(source_t *s, const int16_t *pcm, size_t n)
{
    if (s->aq_n + n > s->aq_cap) {
        size_t cap = s->aq_cap ? s->aq_cap * 2 : 16384;
        while (cap < s->aq_n + n)
            cap *= 2;
        int16_t *nb = realloc(s->aq, cap * 4);
        if (!nb)
            return -1;
        s->aq = nb;
        s->aq_cap = cap;
    }
    memcpy(s->aq + 2 * s->aq_n, pcm, n * 4);
    s->aq_n += n;
    return 0;
}

static int16_t smp(const AVFrame *f, int ch, int i)
{
    int nch = f->ch_layout.nb_channels;
    if (ch >= nch)
        ch = nch - 1;
    switch (f->format) {
    case AV_SAMPLE_FMT_S16:  return ((const int16_t *)f->data[0])[i * nch + ch];
    case AV_SAMPLE_FMT_S16P: return ((const int16_t *)f->data[ch])[i];
    case AV_SAMPLE_FMT_S32:  return (int16_t)(((const int32_t *)f->data[0])[i * nch + ch] >> 16);
    case AV_SAMPLE_FMT_S32P: return (int16_t)(((const int32_t *)f->data[ch])[i] >> 16);
    case AV_SAMPLE_FMT_FLT:
    case AV_SAMPLE_FMT_FLTP: {
        float v = f->format == AV_SAMPLE_FMT_FLT ? ((const float *)f->data[0])[i * nch + ch]
                                                 : ((const float *)f->data[ch])[i];
        v = v > 1.f ? 1.f : v < -1.f ? -1.f : v;
        return (int16_t)(v * 32767.f);
    }
    default: return 0;
    }
}

/* a decoded picture into UYVY 720 x h (4:2:0 / 4:1:1 / 4:2:2 planar, YUYV / UYVY packed); 0 / -1 */
static int to_uyvy(const AVFrame *f, uint8_t *dst, int w, int h)
{
    if (f->width != w || f->height != h)
        return -1;
    int cw = 0, chs = 0;   /* chroma subsampling: horizontal shift, vertical shift */
    switch (f->format) {
    case AV_PIX_FMT_YUV420P: cw = 1; chs = 1; break;
    case AV_PIX_FMT_YUV411P: cw = 2; chs = 0; break;
    case AV_PIX_FMT_YUV422P: cw = 1; chs = 0; break;
    case AV_PIX_FMT_YUYV422:
    case AV_PIX_FMT_UYVY422:
        for (int y = 0; y < h; y++) {
            const uint8_t *s = f->data[0] + (size_t)y * f->linesize[0];
            uint8_t *d = dst + (size_t)y * w * 2;
            if (f->format == AV_PIX_FMT_UYVY422) {
                memcpy(d, s, (size_t)w * 2);
            } else {
                for (int x = 0; x < w * 2; x += 2) {
                    d[x] = s[x + 1];
                    d[x + 1] = s[x];
                }
            }
        }
        return 0;
    default:
        return -1;
    }
    for (int y = 0; y < h; y++) {
        const uint8_t *py = f->data[0] + (size_t)y * f->linesize[0];
        /* 4:2:0 interlaced: the chroma line of the same field (rows y and y +- 2 share one) */
        int cy = chs ? ((y >> 2) << 1) + (y & 1) : y;
        if (chs && cy >= (h >> 1))
            cy = (h >> 1) - 1;
        const uint8_t *pu = f->data[1] + (size_t)cy * f->linesize[1];
        const uint8_t *pv = f->data[2] + (size_t)cy * f->linesize[2];
        uint8_t *d = dst + (size_t)y * w * 2;
        for (int x = 0; x < w; x += 2) {
            int c = x >> cw;
            d[2 * x] = pu[c];
            d[2 * x + 1] = py[x];
            d[2 * x + 2] = pv[c];
            d[2 * x + 3] = py[x + 1];
        }
    }
    return 0;
}

static AVCodecContext *open_dec(AVStream *st)
{
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec)
        return NULL;
    AVCodecContext *c = avcodec_alloc_context3(codec);
    if (!c)
        return NULL;
    if (avcodec_parameters_to_context(c, st->codecpar) < 0 || avcodec_open2(c, codec, NULL) < 0) {
        avcodec_free_context(&c);
        return NULL;
    }
    c->pkt_timebase = st->time_base;
    return c;
}

static void file_close(source_t *s)
{
    avcodec_free_context(&s->vdec);
    avcodec_free_context(&s->adec);
    if (s->fmt)
        avformat_close_input(&s->fmt);
    av_packet_free(&s->pkt);
    av_frame_free(&s->fr);
}

/* opens a file; *ntsc from its size. 0, or -1 with why */
static int file_open(source_t *s, const char *path, int *ntsc, char *why, size_t cap)
{
    pin_sink_av_log_install();
    if (avformat_open_input(&s->fmt, path, NULL, NULL) < 0 || avformat_find_stream_info(s->fmt, NULL) < 0) {
        snprintf(why, cap, "%s cannot be read as a media file", path);
        return -1;
    }
    s->vi = av_find_best_stream(s->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    s->ai = av_find_best_stream(s->fmt, AVMEDIA_TYPE_AUDIO, -1, s->vi, NULL, 0);
    if (s->vi < 0) {
        snprintf(why, cap, "the file has no picture");
        return -1;
    }
    AVStream *vs = s->fmt->streams[s->vi];
    AVRational fr = vs->avg_frame_rate.num > 0 ? vs->avg_frame_rate : vs->r_frame_rate;
    double rate = fr.num > 0 && fr.den > 0 ? (double)fr.num / fr.den : 0;
    int w = vs->codecpar->width, h = vs->codecpar->height;
    if (w == 720 && h == 576 && rate > 24.9 && rate < 25.1) {
        *ntsc = 0;
    } else if (w == 720 && h == 480 && rate > 29.9 && rate < 30.01) {
        *ntsc = 1;
    } else {
        snprintf(why, cap, "the picture is %d x %d at %.3f fps: the playout takes 720 x 576 at 25 fps or 720 x 480 "
                 "at 29.97 fps (no scaling yet)", w, h, rate);
        return -1;
    }
    s->raw_yuyv = vs->codecpar->codec_id == AV_CODEC_ID_RAWVIDEO &&
                  (vs->codecpar->format == AV_PIX_FMT_YUYV422 || vs->codecpar->codec_tag == MKTAG('Y', 'U', 'Y', '2'));
    s->vdec = s->raw_yuyv ? NULL : open_dec(vs);
    if (!s->vdec && !s->raw_yuyv) {
        snprintf(why, cap, "the picture's codec (%s) cannot be decoded here", avcodec_get_name(vs->codecpar->codec_id));
        return -1;
    }
    if (s->ai >= 0)
        s->adec = open_dec(s->fmt->streams[s->ai]);
    s->pkt = av_packet_alloc();
    s->fr = av_frame_alloc();
    if (!s->pkt || !s->fr) {
        snprintf(why, cap, "out of memory");
        return -1;
    }
    return 0;
}

static void file_audio(source_t *s, const AVFrame *f)
{
    int n = f->nb_samples, rate = f->sample_rate > 0 ? f->sample_rate : 48000;
    if (n <= 0 || f->ch_layout.nb_channels <= 0)
        return;
    if ((size_t)n > s->pcm_cap) {
        int16_t *nb = realloc(s->pcm, (size_t)n * 4);
        if (!nb) return;
        s->pcm = nb;
        s->pcm_cap = (size_t)n;
    }
    for (int i = 0; i < n; i++) {
        s->pcm[2 * i] = smp(f, 0, i);
        s->pcm[2 * i + 1] = smp(f, 1, i);
    }
    size_t out_cap = (size_t)n * 48000 / (size_t)rate + 16;
    if (out_cap > s->rsb_cap) {
        int16_t *nb = realloc(s->rsb, out_cap * 4);
        if (!nb) return;
        s->rsb = nb;
        s->rsb_cap = out_cap;
    }
    size_t got = pin_resample_s16_stereo(&s->rs, s->pcm, (size_t)n, rate, s->rsb, out_cap, 48000);
    aq_add(s, s->rsb, got);
}

/* decodes until a picture is ready (s->have_frame) or the end; 0, 1 at the end */
static int file_next(source_t *s, int w, int h)
{
    while (!s->have_frame) {
        if (s->eof)
            return 1;
        int r = av_read_frame(s->fmt, s->pkt);
        if (r < 0) {
            s->eof = 1;
            if (s->vdec)
                avcodec_send_packet(s->vdec, NULL);
        } else if (s->raw_yuyv && s->pkt->stream_index == s->vi) {
            /* YUY2 as stored: Y Cb Y Cr -> Cb Y Cr Y */
            if (s->pkt->size == w * h * 2) {
                for (int i = 0; i < w * h * 2; i += 2) {
                    s->uyvy[i] = s->pkt->data[i + 1];
                    s->uyvy[i + 1] = s->pkt->data[i];
                }
                s->have_frame = 1;
            }
            av_packet_unref(s->pkt);
            continue;
        } else {
            AVCodecContext *dc = s->pkt->stream_index == s->vi ? s->vdec
                                 : s->pkt->stream_index == s->ai ? s->adec : NULL;
            if (dc)
                avcodec_send_packet(dc, s->pkt);
            av_packet_unref(s->pkt);
            if (dc == s->adec && dc) {
                while (avcodec_receive_frame(s->adec, s->fr) == 0) {
                    file_audio(s, s->fr);
                    av_frame_unref(s->fr);
                }
                continue;
            }
        }
        if (s->vdec && avcodec_receive_frame(s->vdec, s->fr) == 0) {
            if (to_uyvy(s->fr, s->uyvy, w, h) == 0)
                s->have_frame = 1;
            av_frame_unref(s->fr);
        }
    }
    return 0;
}

/* The file's audio waiting in s->aq into pin_anaplay, up to the end of frame `frames` (exclusive)
 * counted from the file's start; the rest stays for the next frame. Not one frame's worth per frame:
 * a file whose audio of a frame comes after its picture (an AVI with the video chunk first) had
 * none for frame 0, and that shortfall was never made up (each frame took at most its own count),
 * so the image played silence for it and the audio ran early from there on. */
static void file_push_audio(pin_anaplay_t *ap, source_t *s, int ntsc, uint64_t frames, uint64_t *pushed)
{
    uint64_t want = pin_anaplay_frame_sample(ntsc, frames);
    want = want > *pushed ? want - *pushed : 0;
    size_t n = s->aq_n < want ? s->aq_n : (size_t)want;
    unsigned took = n ? pin_anaplay_push_audio(ap, s->aq, (unsigned)n) : 0;
    memmove(s->aq, s->aq + 2 * took, (s->aq_n - took) * 4);
    s->aq_n -= took;
    *pushed += took;
}

/* ------------------------------------------------------------------ the playout */

typedef struct chunk {
    struct chunk *next;
    int ep;
    size_t len;
    uint8_t data[];
} chunk_t;

struct pin_playout {
    pin_playout_opts_t o;
    char device_id[PIN_PATH_MAX];
    pthread_t th;
    volatile int stop;
    pthread_mutex_t mu;
    pin_playout_status_t st;
    /* thread state */
    pin_aplayout_hw_t hw;
    pinnacle_lock_t *lock;
    pinnacle_device_t dev;
    int dev_open;
    pinnacle_bringup_t bu;
    chunk_t *cq, *cq_tail;   /* chunks made, not queued on the USB yet */
    unsigned cq_n;
    int oom;
};

static int (*g_make_hw)(const pin_playout_opts_t *o, pin_aplayout_hw_t *hw);

void pin_aplayout_set_hw_factory(int (*make)(const pin_playout_opts_t *o, pin_aplayout_hw_t *hw))
{
    g_make_hw = make;
}

static void fail(pin_playout_t *p, pin_status_t e, const char *fmt, const char *arg)
{
    pthread_mutex_lock(&p->mu);
    p->st.state = PIN_PLAYOUT_FAILED;
    p->st.error = e;
    snprintf(p->st.error_text, sizeof(p->st.error_text), fmt, arg ? arg : "");
    pthread_mutex_unlock(&p->mu);
    pin_logf(PIN_LOG_WARN, "playout: %s\n", p->st.error_text);
}

static void on_chunk(void *user, int ep, const uint8_t *data, size_t len)
{
    pin_playout_t *p = user;
    chunk_t *c = malloc(sizeof(*c) + len);
    if (!c) {
        p->oom = 1;
        return;
    }
    c->next = NULL;
    c->ep = ep;
    c->len = len;
    memcpy(c->data, data, len);
    if (p->cq_tail)
        p->cq_tail->next = c;
    else
        p->cq = c;
    p->cq_tail = c;
    p->cq_n++;
}

/* chunks made into the USB queue, in order, while it takes them; -1 the device failed */
static int push_chunks(pin_playout_t *p)
{
    while (p->cq) {
        chunk_t *c = p->cq;
        int r = p->hw.out_queue(p->hw.user, c->ep, c->data, c->len);
        if (r < 0)
            return -1;
        if (r > 0)
            return 0;
        p->cq = c->next;
        if (!p->cq)
            p->cq_tail = NULL;
        p->cq_n--;
        free(c);
    }
    return 0;
}

static int wr(pin_playout_t *p, uint8_t reg, uint8_t v)
{
    return p->hw.reg_write(p->hw.user, reg, v);
}

static int guard_saa11(void *user, uint8_t *v)
{
    pin_playout_t *p = user;
    return p->hw.i2c_read(p->hw.user, SAA_I2C, 0x11, v);
}

static int guard_ctrl20(void *user, uint8_t *v)
{
    pin_playout_t *p = user;
    return p->hw.reg_read(p->hw.user, PIN_APLAY_REG_CTRL, v, 1);
}

static int ac97(pin_playout_t *p, uint8_t reg, uint16_t val)
{
    if (wr(p, PIN_APLAY_REG_AC_CMD, reg) || wr(p, PIN_APLAY_REG_AC_WLO, (uint8_t)val) ||
        wr(p, PIN_APLAY_REG_AC_WHI, (uint8_t)(val >> 8)) || wr(p, PIN_APLAY_REG_CMD, PIN_APLAY_CMD_AC))
        return -1;
    for (int i = 0; i < 20; i++) {
        uint8_t s = 0;
        if (p->hw.reg_read(p->hw.user, PIN_APLAY_REG_AC_STAT, &s, 1) != 0)
            return -1;
        if (!(s & PIN_APLAY_AC_BUSY))
            return 0;
        p->hw.sleep_ms(p->hw.user, 1);
    }
    return -1;
}

/* the device set-up of pin_aplayout.h; 0, or -1 with the failure set */
static int device_setup(pin_playout_t *p, int ntsc)
{
    pin_aplayout_hw_t *hw = &p->hw;
    char why[256] = "";
    pin_aplay_guard_io_t gio = { guard_saa11, guard_ctrl20, p };
    if (hw->setup(hw->user) != 0) {
        fail(p, PIN_ERR_USB, "the unit refused its playout setting (SET_INTERFACE 2 / PA3)%s", NULL);
        return -1;
    }
    uint8_t id[4] = { 0 };
    int id_ok = hw->reg_read(hw->user, 0x00, id, 4) == 0;
    char idwhy[200];
    if (pin_image_running_check(-1, id_ok, id, PIN_FPKT_DESIGN_APLAY, idwhy, sizeof(idwhy)) != PIN_RUNNING_OK) {
        fail(p, PIN_ERR_FIRMWARE, "the playout cannot start: %s", idwhy);
        return -1;
    }
    if (wr(p, PIN_FPKT_REG_CTRL, 0) || wr(p, PIN_APLAY_REG_CTRL, 0))
        goto i2c;
    /* SAA7113: out of reset (LLC is the raster clock), set up, VPO off and checked */
    if (hw->line(hw->user, PIN_APLAYOUT_LINE_SAA_CE, 0) != 0)
        goto i2c;
    hw->sleep_ms(hw->user, 5);
    if (hw->line(hw->user, PIN_APLAYOUT_LINE_SAA_CE, 1) != 0)
        goto i2c;
    hw->sleep_ms(hw->user, 60);
    pinnacle_analog_config_t acfg;
    pinnacle_analog_config_defaults(&acfg);
    acfg.standard = ntsc ? PINNACLE_STD_NTSC : PINNACLE_STD_PAL;
    acfg.fixed_field_rate = 1;
    uint8_t regs[PINNACLE_SAA7113_SETUP_MAX][2];
    size_t nr = pinnacle_analog_decoder_regs(&acfg, regs, PINNACLE_SAA7113_SETUP_MAX);
    for (size_t i = 0; i < nr; i++) {
        uint8_t b[2] = { regs[i][0], regs[i][1] };
        if (b[0] == PIN_APLAY_SAA_REG_OUTCTL)
            b[1] = 0x04;   /* VPO off: the ADV7179 takes the pixel bus from the FPGA */
        if (pin_aplay_guard_saa_write(b[0], b + 1, 1, &gio, why, sizeof(why)) != PIN_APLAY_GUARD_OK) {
            fail(p, PIN_ERR_STATE, "%s", why);
            return -1;
        }
        if (hw->i2c_write(hw->user, SAA_I2C, b, 2) != 0)
            goto i2c;
    }
    uint8_t b11[2] = { PIN_APLAY_SAA_REG_OUTCTL, 0x04 };
    uint8_t r11 = 0xff;
    if (hw->i2c_write(hw->user, SAA_I2C, b11, 2) != 0 || hw->i2c_read(hw->user, SAA_I2C, 0x11, &r11) != 0)
        goto i2c;
    if (!pin_aplay_pixoe_allowed(r11)) {
        fail(p, PIN_ERR_STATE, "the decoder's video output did not turn off (SAA7113 0x11 reads %s): playout refused",
             r11 & 0x08 ? "bit 3 set" : "?");
        return -1;
    }
    /* ADV7179: reset, both outputs */
    if (hw->line(hw->user, PIN_APLAYOUT_LINE_ENC_RST, 0) != 0)
        goto i2c;
    hw->sleep_ms(hw->user, 10);
    if (hw->line(hw->user, PIN_APLAYOUT_LINE_ENC_RST, 1) != 0)
        goto i2c;
    hw->sleep_ms(hw->user, 50);
    uint8_t adv[16][2];
    size_t na = pin_aplayout_adv_regs(ntsc, adv, 16);
    for (size_t i = 0; i < na; i++)
        if (hw->i2c_write(hw->user, ADV_I2C, adv[i], 2) != 0)
            goto i2c;
    /* the codec out of reset while the AC-link is off (reg 20 b4 = 0: the interlock) */
    if (pin_aplay_guard_codec_reset(&gio, why, sizeof(why)) != PIN_APLAY_GUARD_OK) {
        fail(p, PIN_ERR_STATE, "%s", why);
        return -1;
    }
    if (hw->line(hw->user, PIN_APLAYOUT_LINE_CODEC_RST, 1) != 0)
        goto i2c;
    hw->sleep_ms(hw->user, 50);
    /* the OUT parser: both endpoints, the chunk size, reset; the host's picture and sound */
    if (wr(p, PIN_APLAY_REG_FX2OUT, 0) || wr(p, PIN_APLAY_REG_CHUNK, PIN_APLAY_DEF_CHUNK - 1) ||
        wr(p, PIN_APLAY_REG_CMD, PIN_APLAY_CMD_RESET) || wr(p, PIN_APLAY_REG_SRC, 0x00))
        goto i2c;
    uint8_t ctrl = (uint8_t)(PIN_APLAY_CTRL_RUN | PIN_APLAY_CTRL_PIXOE | PIN_APLAY_CTRL_AC | (ntsc ? PIN_APLAY_CTRL_NTSC : 0));
    if (pin_aplay_guard_fpga_write(PIN_APLAY_REG_CTRL, &ctrl, 1, &gio, why, sizeof(why)) != PIN_APLAY_GUARD_OK) {
        fail(p, PIN_ERR_STATE, "%s", why);
        return -1;
    }
    if (wr(p, PIN_APLAY_REG_CTRL, ctrl))
        goto i2c;
    /* AC'97: VRA off, PCM out unmuted, master 0 dB (a codec that does not answer: no sound) */
    if (ac97(p, 0x2a, 0x0000) || ac97(p, 0x18, 0x0808) || ac97(p, 0x02, 0x0000))
        pin_logf(PIN_LOG_WARN, "playout: the codec did not take its set-up: no sound\n");
    /* the encoder takes the timing (TR0 toggle) */
    uint8_t t1[2] = { 0x07, 0x88 }, t2[2] = { 0x07, 0x08 };
    if (hw->i2c_write(hw->user, ADV_I2C, t1, 2) != 0 || hw->i2c_write(hw->user, ADV_I2C, t2, 2) != 0)
        goto i2c;
    return 0;
i2c:
    fail(p, PIN_ERR_USB, "the playout set-up failed (I2C)%s", NULL);
    return -1;
}

static void device_off(pin_playout_t *p)
{
    wr(p, PIN_APLAY_REG_CTRL, 0);   /* RUN, PIXOE, AC-link off: the outputs go dark */
    wr(p, PIN_FPKT_REG_CTRL, 0);
}

/* 1 when the image's status (its TL) was read */
static int status_poll(pin_playout_t *p, pin_anaplay_t *ap)
{
    uint8_t blk[PIN_APLAY_STATUS_BYTES];
    pin_aplay_status_t st;
    if (wr(p, PIN_APLAY_REG_CMD, PIN_APLAY_CMD_LATCH) != 0 ||
        p->hw.reg_read(p->hw.user, PIN_APLAY_REG_STATUS, blk, sizeof(blk)) != 0 ||
        pin_aplay_status_decode(&st, blk, sizeof(blk)) != 0)
        return 0;
    pin_anaplay_status(ap, &st);
    return 1;
}

static void publish(pin_playout_t *p, const pin_anaplay_stats_t *a, int ntsc)
{
    pthread_mutex_lock(&p->mu);
    p->st.ntsc = ntsc;
    p->st.frames = a->frames;
    p->st.seconds = ntsc ? a->frames * 1001.0 / 30000.0 : a->frames / 25.0;
    p->st.frames_repeated = a->frames_repeated;
    p->st.frames_black = a->frames_black;
    p->st.samples_silence = a->samples_silence;
    p->st.fpga_lines_played = a->fpga_played;
    p->st.fpga_underruns = a->fpga_underrun;
    p->st.fpga_late = a->fpga_late;
    p->st.lead_lines = a->lead_lines;
    p->st.video_bytes_raw = a->video_bytes_raw;
    p->st.video_bytes_sent = a->video_bytes_sent;
    pthread_mutex_unlock(&p->mu);
}

static void play(pin_playout_t *p)
{
    source_t src;
    memset(&src, 0, sizeof(src));
    int ntsc = p->o.ntsc != 0;
    char why[PIN_TEXT_MAX] = "";
    if (p->o.source == PIN_PLAYOUT_FILE && file_open(&src, p->o.path, &ntsc, why, sizeof(why)) != 0) {
        fail(p, PIN_ERR_CODEC, "%s", why);
        file_close(&src);
        return;
    }
    int w = 720, h = ntsc ? 480 : 576;
    pin_avsync_gen_default(&src.gen, ntsc);
    src.uyvy = malloc((size_t)w * h * 2);
    pin_anaplay_config_t cfg;
    pin_anaplay_config_default(&cfg, ntsc);
    cfg.writer.on_chunk = on_chunk;
    cfg.writer.user = p;
    pin_anaplay_t *ap = src.uyvy ? pin_anaplay_new(&cfg) : NULL;
    size_t chunk = (size_t)PIN_APLAY_DEF_CHUNK * PIN_APLAY_PACKET;
    if (!ap) {
        fail(p, PIN_ERR_NOMEM, "out of memory%s", NULL);
        goto out;
    }
    if (device_setup(p, ntsc) != 0)
        goto out;
    pinnacle_usbq_t q;
    memset(&q, 0, sizeof(q));
    pin_session_usbq(PINNACLE_MODE_APLAY, &q);
    /* the chunk is the image's (register 23): the queue's depth in bytes at that size */
    uint64_t qbytes = (uint64_t)q.transfers * q.transfer_bytes;
    unsigned out_transfers = (unsigned)((qbytes + chunk - 1) / chunk);
    if (p->hw.out_start(p->hw.user, out_transfers, chunk) != 0) {
        fail(p, PIN_ERR_USB, "the USB output could not be set up%s", NULL);
        device_off(p);
        goto out;
    }
    pin_anaplay_start(ap);
    /* The streams (the image's timeline) start in the first pass below, after the source has filled
     * pin_anaplay's queues: the first frames of a file take a while (the file read from disk, the
     * decoder's first GOP), and with the timeline already running the image counted those
     * milliseconds as underruns (701 lines at the start of a file on the 700, 2026-12-20). */
    int streaming = 0;

    uint64_t frames_max = p->o.seconds > 0 ? (uint64_t)(p->o.seconds * (ntsc ? 30000.0 / 1001.0 : 25.0) + 0.5) : 0;
    uint64_t pushed = 0, last_poll = 0, audio_pushed = 0;
    /* The lead is bounded in TIME, not only in bytes. The transfer pool holds the aplay row's
     * queued_ms of the stream at its raw rate (21.6 MB/s); the image takes the stream at the
     * timeline's pace, so with the line coding (docs/reference/fpga-aplay.md#video-line-coding: 3-10x fewer bytes) the same pool
     * held seconds of timeline: the last transfers waited longer than the 2 s transfer timeout and
     * the playout failed "transfer timed out" after ~3 s (700, 2026-12-20). So lines are made only
     * while the host's TL is less than queued_ms ahead of the image's TL: the status read every
     * 200 ms, advanced by the line rate since (the image's timeline runs at that rate, underruns
     * included). Without a status (none read yet, or the reads fail) only the pool bounds it. */
    const double line_rate = ntsc ? 525.0 * 30000.0 / 1001.0 : 15625.0;   /* lines per second */
    const uint64_t lead_max = (uint64_t)((q.queued_ms ? q.queued_ms : 250u) * line_rate / 1000.0);
    uint64_t status_ms = 0;
    int status_ok = 0;
    int source_end = 0;
    unsigned spf_max = ntsc ? 1602 : 1920;
    int16_t *abuf = malloc((size_t)spf_max * 4);
    /* a held playout thread: the longest pass of this loop and what it spent its time on (the source:
     * file read + decode; the lines + USB submits; the status poll: two control transfers; the sleep),
     * logged when a pass takes longer than HELD_WARN_MS, and the maxima at the end */
    enum { T_SRC, T_LINES, T_STATUS, T_SLEEP, T_N };
    static const char *const t_name[T_N] = { "source", "lines + USB", "status poll", "sleep" };
    uint64_t t_max[T_N] = { 0 }, pass_max = 0, pass_max_at = 0;
    unsigned held = 0;
    const unsigned HELD_WARN_MS = 100;
    while (!p->stop && abuf) {
        uint64_t t[T_N + 1];
        t[0] = mono_us();
        /* the source into pin_anaplay's queues */
        while (!source_end && (!frames_max || pushed < frames_max)) {
            if (p->o.source == PIN_PLAYOUT_TEST_CLIP) {
                pin_avsync_frame(&src.gen, src.frame, src.uyvy, (unsigned)w * 2);
                unsigned n = pin_avsync_audio(&src.gen, src.frame, abuf, spf_max);
                if (pin_anaplay_push_frame(ap, src.uyvy, (unsigned)w * 2) != 0)
                    break;
                pin_anaplay_push_audio(ap, abuf, n);
                src.frame++;
            } else {
                if (file_next(&src, w, h) != 0) {
                    source_end = 1;
                    file_push_audio(ap, &src, ntsc, pushed, &audio_pushed);   /* the last frame's */
                    break;
                }
                if (pin_anaplay_push_frame(ap, src.uyvy, (unsigned)w * 2) != 0)
                    break;
                src.have_frame = 0;
                file_push_audio(ap, &src, ntsc, pushed + 1, &audio_pushed);
            }
            pushed++;
        }
        if (frames_max && pushed >= frames_max && !source_end) {
            source_end = 1;
            if (p->o.source == PIN_PLAYOUT_FILE) {
                /* the last frame's audio may come after its picture in the file (our own AVIs: video
                 * first): read on to the next picture so it is queued, then push it */
                if (!src.have_frame)
                    file_next(&src, w, h);
                file_push_audio(ap, &src, ntsc, pushed, &audio_pushed);
            }
        }
        if (!streaming) {
            if (wr(p, PIN_FPKT_REG_CTRL, PIN_FPKT_CTRL_STREAMS) != 0) {
                fail(p, PIN_ERR_USB, "the streams did not start%s", NULL);
                break;
            }
            streaming = 1;
            if (status_poll(p, ap)) {   /* the image's TL from the start: the lead bound needs it */
                status_ok = 1;
                status_ms = last_poll = mono_ms();
            }
            pthread_mutex_lock(&p->mu);
            p->st.state = PIN_PLAYOUT_PLAYING;
            p->st.ntsc = ntsc;
            pthread_mutex_unlock(&p->mu);
            pin_logf(PIN_LOG_INFO, "playout: %s, %s\n",
                     p->o.source == PIN_PLAYOUT_FILE ? p->o.path : "the A/V sync clip", ntsc ? "NTSC" : "PAL");
        }
        t[1] = mono_us();
        /* lines while the USB queue takes them; underruns only when it runs low */
        if (push_chunks(p) != 0) {
            char why[160] = "USB";
            int gone = p->hw.out_failure ? p->hw.out_failure(p->hw.user, why, sizeof(why)) : 0;
            fail(p, gone ? PIN_ERR_UNPLUGGED : PIN_ERR_USB, "the unit stopped taking the stream (%s)", why);
            break;
        }
        if (p->oom) {
            fail(p, PIN_ERR_NOMEM, "out of memory%s", NULL);
            break;
        }
        int made = 0;
        int lead_ok = 1;
        {
            const pin_anaplay_stats_t *ls = pin_anaplay_stats(ap);
            if (status_ok && ls->have_status) {
                uint64_t fpga = ls->fpga_tl + (uint64_t)((double)(mono_ms() - status_ms) * line_rate / 1000.0);
                lead_ok = ls->tl < fpga + lead_max;
            }
        }
        if (p->cq_n < 2 && lead_ok) {
            int low = p->hw.out_inflight(p->hw.user) < 2;
            unsigned max = 64;
            if (source_end) {
                /* up to the last frame's last line, not into a stand-in after it */
                uint64_t end = pushed * pin_aplay_lpf(ntsc), done = pin_anaplay_stats(ap)->lines;
                max = end > done ? (end - done < 64 ? (unsigned)(end - done) : 64) : 0;
            }
            made = max ? (int)pin_anaplay_produce(ap, max, low || source_end) : 0;
            push_chunks(p);
        }
        const pin_anaplay_stats_t *as = pin_anaplay_stats(ap);
        if (source_end && as->lines >= pushed * pin_aplay_lpf(ntsc))
            break;   /* every frame's lines made: the end (flushed below) */
        t[2] = mono_us();
        uint64_t now = mono_ms();
        if (now - last_poll >= 200) {
            last_poll = now;
            if (status_poll(p, ap)) {
                status_ok = 1;
                status_ms = now;
            }
            publish(p, pin_anaplay_stats(ap), ntsc);
        }
        t[3] = mono_us();
        if (!made)
            p->hw.sleep_ms(p->hw.user, 2);
        t[4] = mono_us();
        for (int k = 0; k < T_N; k++)
            if (t[k + 1] - t[k] > t_max[k])
                t_max[k] = t[k + 1] - t[k];
        uint64_t pass = t[4] - t[0];
        if (pass > pass_max) {
            pass_max = pass;
            pass_max_at = (uint64_t)time(NULL);
        }
        if (pass >= HELD_WARN_MS * 1000u) {
            held++;
            pin_logf(PIN_LOG_WARN, "playout: the playout thread was held %llu ms (source %llu, lines + USB %llu, "
                     "status poll %llu, sleep %llu ms); lead %lld lines, image underruns %llu\n",
                     (unsigned long long)(pass / 1000), (unsigned long long)((t[1] - t[0]) / 1000),
                     (unsigned long long)((t[2] - t[1]) / 1000), (unsigned long long)((t[3] - t[2]) / 1000),
                     (unsigned long long)((t[4] - t[3]) / 1000), (long long)as->lead_lines,
                     (unsigned long long)as->fpga_underrun);
        }
    }
    {
        char at[32] = "";
        time_t tt = (time_t)pass_max_at;
        struct tm tmv;
#if defined(_WIN32)
        localtime_s(&tmv, &tt);
#else
        localtime_r(&tt, &tmv);
#endif
        strftime(at, sizeof(at), "%H:%M:%S", &tmv);
        pin_logf(held ? PIN_LOG_WARN : PIN_LOG_INFO, "playout: longest pass of the playout thread %llu ms at %s "
                 "(%u over %u ms); longest %s %llu ms, %s %llu ms, %s %llu ms, %s %llu ms\n",
                 (unsigned long long)(pass_max / 1000), at, held, HELD_WARN_MS, t_name[0],
                 (unsigned long long)(t_max[0] / 1000), t_name[1], (unsigned long long)(t_max[1] / 1000), t_name[2],
                 (unsigned long long)(t_max[2] / 1000), t_name[3], (unsigned long long)(t_max[3] / 1000));
    }
    free(abuf);
    pin_anaplay_flush(ap);
    {
        uint64_t t0 = mono_ms();
        while (p->cq && mono_ms() - t0 < 1000 && push_chunks(p) == 0)
            p->hw.sleep_ms(p->hw.user, 2);
    }
    status_poll(p, ap);
    publish(p, pin_anaplay_stats(ap), ntsc);
    {
        const pin_anaplay_stats_t *as = pin_anaplay_stats(ap);
        pin_logf(PIN_LOG_INFO,
                 "playout: %llu frames, FPGA played %llu lines, underrun %llu, late %llu; video coded %.2fx "
                 "(%llu -> %llu bytes; lines raw %llu, 1-D %llu, 2-D %llu)\n",
                 (unsigned long long)as->frames, (unsigned long long)as->fpga_played,
                 (unsigned long long)as->fpga_underrun, (unsigned long long)as->fpga_late,
                 as->video_bytes_sent ? (double)as->video_bytes_raw / (double)as->video_bytes_sent : 0.0,
                 (unsigned long long)as->video_bytes_raw, (unsigned long long)as->video_bytes_sent,
                 (unsigned long long)as->video_lines_raw, (unsigned long long)as->video_lines_1d,
                 (unsigned long long)as->video_lines_2d);
    }
    p->hw.out_stop(p->hw.user);
    device_off(p);
    pthread_mutex_lock(&p->mu);
    if (p->st.state == PIN_PLAYOUT_PLAYING || p->st.state == PIN_PLAYOUT_PREPARING)
        p->st.state = PIN_PLAYOUT_ENDED;
    pthread_mutex_unlock(&p->mu);
out:
    while (p->cq) {
        chunk_t *c = p->cq;
        p->cq = c->next;
        free(c);
    }
    p->cq_tail = NULL;
    p->cq_n = 0;
    pin_anaplay_free(ap);
    file_close(&src);
    free(src.uyvy);
    free(src.aq);
    free(src.pcm);
    free(src.rsb);
}

static void *thread_main(void *arg)
{
    pin_playout_t *p = arg;
    if (g_make_hw) {
        if (g_make_hw(&p->o, &p->hw) != 0) {
            fail(p, PIN_ERR_USB, "no hardware%s", NULL);
            return NULL;
        }
    } else {
        pinnacle_status_t st = pinnacle_lock_acquire(p->device_id, &p->lock);
        if (st != PINNACLE_OK) {
            fail(p, st == PINNACLE_ERR_BUSY ? PIN_ERR_BUSY : PIN_ERR_USB, "the unit %s is in use", p->device_id);
            return NULL;
        }
        if ((st = pinnacle_open_by_id(&p->dev, p->device_id)) != PINNACLE_OK) {
            fail(p, PIN_ERR_USB, "cannot open the unit: %s", pinnacle_strerror(st));
            return NULL;
        }
        p->dev_open = 1;
        p->dev.cancel = &p->stop;
        pin_session_bringup_init(&p->bu, &p->dev, p->lock);
        st = pinnacle_bringup_open(&p->bu);
        if (st == PINNACLE_OK)
            st = pin_session_load_image(&p->bu, PINNACLE_MODE_APLAY);
        if (st != PINNACLE_OK) {
            fail(p, st == PINNACLE_ERR_BITSTREAM_READ ? PIN_ERR_FIRMWARE : PIN_ERR_USB, "%s",
                 p->bu.msg[0] ? p->bu.msg : pinnacle_strerror(st));
            return NULL;
        }
        if (hw_device(&p->bu, &p->hw) != 0) {
            fail(p, PIN_ERR_NOMEM, "out of memory%s", NULL);
            return NULL;
        }
    }
    play(p);
    return NULL;
}

int pin_aplayout_available(const char *device_id, char *why, size_t cap)
{
    if (why && cap)
        why[0] = 0;
    char id[PINNACLE_ENUM_ID_MAX], err[512];
    pin_device_info_t info;
    if (pin_devsel_choose(PINNACLE_OUT_ANALOG, device_id, id, sizeof(id), &info, err, sizeof(err)) != 0) {
        if (why && cap)
            snprintf(why, cap, "%s", err);
        return 0;
    }
    return 1;
}

pin_status_t pin_aplayout_start(const char *device_id, const pin_playout_opts_t *o, pin_playout_t **out)
{
    if (!o || !out || o->size < sizeof(*o) || (unsigned)o->source > PIN_PLAYOUT_FILE ||
        (o->source == PIN_PLAYOUT_FILE && !o->path[0]) || o->seconds < 0)
        return PIN_ERR_ARG;
    *out = NULL;
    pin_playout_t *p = calloc(1, sizeof(*p));
    if (!p)
        return PIN_ERR_NOMEM;
    p->o = *o;
    pthread_mutex_init(&p->mu, NULL);
    p->st.size = sizeof(p->st);
    p->st.state = PIN_PLAYOUT_PREPARING;
    p->st.ntsc = o->ntsc != 0;
    if (!g_make_hw) {
        char err[512];
        pin_device_info_t info;
        if (pin_devsel_choose(PINNACLE_OUT_ANALOG, device_id, p->device_id, sizeof(p->device_id), &info, err,
                              sizeof(err)) != 0) {
            pin_logf(PIN_LOG_WARN, "playout: %s\n", err);
            pthread_mutex_destroy(&p->mu);
            free(p);
            return PIN_ERR_NOT_FOUND;
        }
    }
    if (pthread_create(&p->th, NULL, thread_main, p) != 0) {
        pthread_mutex_destroy(&p->mu);
        free(p);
        return PIN_ERR_NOMEM;
    }
    *out = p;
    return PIN_OK;
}

pin_status_t pin_aplayout_status(pin_playout_t *p, pin_playout_status_t *out)
{
    if (!p || !out || out->size < sizeof(*out))
        return PIN_ERR_ARG;
    pthread_mutex_lock(&p->mu);
    *out = p->st;
    pthread_mutex_unlock(&p->mu);
    out->size = sizeof(*out);
    return PIN_OK;
}

void pin_aplayout_stop(pin_playout_t *p)
{
    if (!p)
        return;
    p->stop = 1;
    pthread_join(p->th, NULL);
    if (p->hw.free)
        p->hw.free(p->hw.user);
    if (p->bu.open)
        pinnacle_bringup_quiesce(&p->bu);
    if (p->dev_open)
        pinnacle_close(&p->dev);
    if (p->lock)
        pinnacle_lock_release(p->lock);
    pthread_mutex_destroy(&p->mu);
    free(p);
}
