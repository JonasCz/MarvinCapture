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

/* Analog playout on the aplay image (marvin_aplayout.h). */

#include "marvin_aplayout.h"
#include "marvin_images.h"

#include "marvin_anaplay.h"
#include "marvin_aplay.h"
#include "marvin_audio_resample.h"
#include "marvin_devsel.h"
#include "marvin_session.h"

#include "../core/marvin_fs.h"
#include "../core/marvin_cond.h"
#include "../core/marvin_log.h"
#include "../core/marvin_hw_bringup.h"
#include "../core/marvin_hw_fpkt.h"
#include "../core/marvin_hw_lock.h"
#include "../core/marvin_hw_mode.h"
#include "../core/marvin_hw_winusb.h"
#include "../core/marvin_thread_boost.h"
#include "../sinks/marvin_sink.h"
#include "fx2fw_proto.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libusb-1.0/libusb.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <errno.h>
#include <poll.h>
#include <unistd.h>
#endif

#define SAA_I2C 0x4a
#define ADV_I2C 0x54
/* The OUT queue per endpoint: the mode table's aplay row (marvin_session_usbq: 250 ms of the stream over
 * both endpoints, ~165 x 16 KiB each; settings [USB] aplay_queued_ms). It was 8 (~12 ms of lead, on
 * the guess that the producer running ahead in marvin_anaplay's queues was enough): on a loaded machine
 * (Linux, 6 cores busy with other jobs, 2026-12-19) the playout thread, which then also decoded the file,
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

int marvin_aplayout_std_525(marvin_std_t std)
{
    return std == MARVIN_STD_NTSC || std == MARVIN_STD_NTSC_J || std == MARVIN_STD_PAL_60 || std == MARVIN_STD_NTSC_443 ||
           std == MARVIN_STD_PAL_M;
}

const char *marvin_aplayout_std_name(marvin_std_t std)
{
    static const char *const names[MARVIN_STD_COUNT] = {
        "auto", "PAL", "NTSC", "PAL-M", "PAL-N", "PAL-60", "NTSC 4.43", "NTSC-J", "SECAM",
    };
    return (unsigned)std < MARVIN_STD_COUNT ? names[std] : "?";
}

/* the subcarrier (FSC3..0 as one word): the data sheet's NTSC / PAL values, the vendor's for the others */
static uint32_t adv_fsc(marvin_std_t std)
{
    switch (std) {
    case MARVIN_STD_NTSC:
    case MARVIN_STD_NTSC_J: return 0x21F07C1Eu;
    case MARVIN_STD_NTSC_443: return 0x2A098AC6u;
    case MARVIN_STD_PAL_N: return 0x21F69446u;
    default: return 0x2A098ACBu;   /* PAL B/D/G/H/I, PAL-60 */
    }
}

size_t marvin_aplayout_adv_regs_for(const marvin_playout_opts_t *o, marvin_std_t std, uint8_t (*out)[2], size_t cap)
{
    static const marvin_playout_opts_t none;
    if (!o)
        o = &none;
    if (std == MARVIN_STD_AUTO)
        std = MARVIN_STD_PAL;
    const int is525 = marvin_aplayout_std_525(std);
    /* MR0: the standard (0 NTSC / 525-line timing, 1 PAL B/D/G/H/I and N), the luma filter (default: the
     * standard's low-pass: PAL's for PAL, PAL-N and PAL-60, as the data sheet's tables), the chroma filter */
    const uint8_t stdbits = is525 ? 0 : 1;
    const int lf = o->luma_filter > 0 ? o->luma_filter - 1
                   : (std == MARVIN_STD_PAL || std == MARVIN_STD_PAL_N || std == MARVIN_STD_PAL_60) ? 1 : 0;
    /* MR1: MR14 must be 1; DAC A = Y, B = CVBS, C = C: composite only powers A and C down, S-Video only B */
    uint8_t mr1 = 0x10;
    if (o->output == 1)
        mr1 |= 0x40 | 0x08;
    else if (o->output == 2)
        mr1 |= 0x20;
    /* MR4: the 7.5 IRE pedestal (525-line only: "invalid in PAL mode"), the active video filter */
    const int ped = is525 && (o->pedestal == 1 || (o->pedestal == 0 && std == MARVIN_STD_NTSC));
    const uint32_t fsc = adv_fsc(std);
    const uint8_t v[][2] = {
        { 0x00, (uint8_t)(stdbits | (lf & 7) << 2 | (o->chroma_filter & 7) << 5) },
        { 0x01, mr1 },
        { 0x02, (uint8_t)((o->narrow_line ? 0x08 : 0) | (o->mono ? 0x10 : 0) | (o->no_burst ? 0x20 : 0) |
                          (o->low_power ? 0x40 : 0)) },
        { 0x03, (uint8_t)(0x08 | (o->black_zero ? 0x80 : 0)) },          /* MR33: DAC A = Y */
        { 0x04, (uint8_t)((ped ? 0x10 : 0) | (o->active_video_filter ? 0x20 : 0)) },
        { 0x07, marvin_aplayout_adv_tr0(o) },                             /* subordinate mode 0, BLANK off */
        { 0x08, 0x00 },
        { 0x09, (uint8_t)fsc }, { 0x0a, (uint8_t)(fsc >> 8) }, { 0x0b, (uint8_t)(fsc >> 16) },
        { 0x0c, (uint8_t)(fsc >> 24) },
    };
    size_t n = 0;
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]) && n < cap; i++, n++) {
        out[n][0] = v[i][0];
        out[n][1] = v[i][1];
    }
    /* after a reset the rest are 0: written only when set */
    if (o->sch_phase && n < cap) {
        out[n][0] = 0x0d;
        out[n++][1] = (uint8_t)o->sch_phase;
    }
    int cw = !is525 && o->wss_on ? o->wss : is525 && o->cgms_on ? o->cgms : -1;
    if (cw >= 0 && n + 3 <= cap) {
        out[n][0] = 0x17;
        out[n++][1] = (uint8_t)((cw >> 8) & 0x3f);    /* W8..W13 / C8..C13 */
        out[n][0] = 0x18;
        out[n++][1] = (uint8_t)cw;                    /* W0..W7 / C0..C7 */
        out[n][0] = 0x16;                             /* WSS on; CGMS on both fields, its CRC by the encoder */
        out[n++][1] = is525 ? 0x70 : 0x80;
    }
    return n;
}

uint8_t marvin_aplayout_adv_tr0(const marvin_playout_opts_t *o)
{
    return (uint8_t)(0x08 | ((o ? o->luma_delay : 0) & 3) << 4);
}

size_t marvin_aplayout_adv_regs(int ntsc, uint8_t (*out)[2], size_t cap)
{
    return marvin_aplayout_adv_regs_for(NULL, ntsc ? MARVIN_STD_NTSC : MARVIN_STD_PAL, out, cap);
}

int marvin_aplayout_opts_check(const marvin_playout_opts_t *o, char *why, size_t cap)
{
#define BAD(...) do { if (why && cap) snprintf(why, cap, __VA_ARGS__); return -1; } while (0)
    if (why && cap)
        why[0] = 0;
    if (!o || o->size < sizeof(*o))
        BAD("no options");
    if ((unsigned)o->field_order > 2)
        BAD("unknown field order");
    if ((unsigned)o->source > MARVIN_PLAYOUT_BARS)
        BAD("unknown source");
    if (o->source == MARVIN_PLAYOUT_FILE && !o->path[0])
        BAD("no file to play");
    if ((unsigned)o->std >= MARVIN_STD_COUNT)
        BAD("unknown standard");
    if (o->std == MARVIN_STD_PAL_M)
        BAD("PAL-M: the video encoder (ADV7179) cannot make it");
    if (o->std == MARVIN_STD_SECAM)
        BAD("SECAM: the video encoder cannot make it");
    if (o->seconds < 0 || o->seconds > 1e6)
        BAD("the duration is out of range");
    if (o->loop && (o->source != MARVIN_PLAYOUT_FILE || !strcmp(o->path, "-")))
        BAD("looping needs a file (not stdin, not the colour bars)");
    if (o->output < 0 || o->output > 2 || o->pedestal < 0 || o->pedestal > 2 || o->luma_filter < 0 ||
        o->luma_filter > 7 || o->chroma_filter < 0 || o->chroma_filter > 6 || o->chroma_filter == 4 ||
        o->luma_delay < 0 || o->luma_delay > 3 || o->sch_phase < 0 || o->sch_phase > 255)
        BAD("a video encoder setting is out of range");
    if ((o->wss_on && (o->wss < 0 || o->wss > 0x3fff)) || (o->cgms_on && (o->cgms < 0 || o->cgms > 0x3fff)))
        BAD("WSS and CGMS-A take 14 bits");
    if (o->wss_on && o->cgms_on)
        BAD("WSS is for 625-line standards, CGMS-A for 525-line ones: not both");
    if (o->volume_steps < 0 || o->volume_steps > 31)
        BAD("the volume is 0 to -46.5 dB");
    if (o->std != MARVIN_STD_AUTO)
        return marvin_aplayout_std_check(o, o->std, why, cap);
    return 0;
#undef BAD
}

int marvin_aplayout_std_check(const marvin_playout_opts_t *o, marvin_std_t std, char *why, size_t cap)
{
    const int is525 = marvin_aplayout_std_525(std);
    const char *name = marvin_aplayout_std_name(std);
    if (o->pedestal == 1 && !is525) {
        snprintf(why, cap, "the 7.5 IRE pedestal is for 525-line standards (NTSC), not %s", name);
        return -1;
    }
    if (o->wss_on && is525) {
        snprintf(why, cap, "WSS is for 625-line standards (PAL); %s takes CGMS-A", name);
        return -1;
    }
    if (o->cgms_on && !is525) {
        snprintf(why, cap, "CGMS-A is for 525-line standards (NTSC); %s takes WSS", name);
        return -1;
    }
    return 0;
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
    marvin_hw_bringup_t *bu;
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
    if (libusb_set_interface_alt_setting(h->bu->dev->handle, MARVIN_HW_INTERFACE_NUM, 2) != 0)
        return -1;
    /* Windows: the driver's own timeout on the OUT pipes, so a killed process does not leave the unit
     * "in use" until a replug (vendor era: pinnacle_render.c, 3000 ms; after the last alt change) */
    const uint8_t outs[2] = { MARVIN_APLAY_EP_A, MARVIN_APLAY_EP_B };
    marvin_hw_winusb_pipe_timeout(h->bu->dev, outs, 2, 3000);
    return marvin_hw_fx2fw_line(&h->bu->fw, FX2FW_LINE_FPGA_BLK, FX2FW_LEVEL_LOW, NULL) == MARVIN_HW_FX2FW_OK ? 0 : -1;
}

static int od_wr(void *u, uint8_t reg, uint8_t v)
{
    ohw_t *h = u;
    return marvin_hw_bringup_reg_write(h->bu, reg, &v, 1);
}

static int od_rd(void *u, uint8_t reg, uint8_t *v, unsigned n)
{
    ohw_t *h = u;
    return marvin_hw_bringup_reg_read(h->bu, reg, v, n);
}

static int od_i2c_wr(void *u, uint8_t addr, const uint8_t *b, unsigned n)
{
    ohw_t *h = u;
    int acked = 0;
    return marvin_hw_fx2fw_i2c_write(&h->bu->fw, addr, b, (int)n, &acked) == MARVIN_HW_FX2FW_OK && acked == (int)n ? 0 : -1;
}

static int od_i2c_rd(void *u, uint8_t addr, uint8_t reg, uint8_t *v)
{
    ohw_t *h = u;
    return marvin_hw_fx2fw_i2c_read(&h->bu->fw, addr, &reg, 1, v, 1) == MARVIN_HW_FX2FW_OK ? 0 : -1;
}

static int od_line(void *u, unsigned line, int high)
{
    ohw_t *h = u;
    return marvin_hw_fx2fw_line(&h->bu->fw, (uint8_t)line, high ? FX2FW_LEVEL_HIGH : FX2FW_LEVEL_LOW, NULL) ==
                   MARVIN_HW_FX2FW_OK ? 0 : -1;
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
            marvin_logf(MARVIN_LOG_WARN, "playout: EP %02x: transfer %s (%d of %d bytes)\n", t->endpoint,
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
 * loop (vendor era: pout_hw_link.c it_sender, marvin_thread_boost) */
static void *od_events(void *arg)
{
    ohw_t *h = arg;
    marvin_thread_boost_t b;
    marvin_thread_boost(&b);
    marvin_logf(MARVIN_LOG_INFO, "playout: USB thread priority %s\n", marvin_thread_boost_desc(&b));
    while (!h->ev_stop) {
        struct timeval tv = { 0, 20000 };
        int rc = libusb_handle_events_timeout_completed(h->bu->dev->usb_ctx, &tv, NULL);
        int gone = 0;
        if (!marvin_hw_usb_events_failed(rc, &gone))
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
        marvin_logf(MARVIN_LOG_ERROR, "playout: USB event handling failed: %s (%d): the output stops\n",
                    libusb_error_name(rc), rc);
        break;
    }
    marvin_thread_unboost(&b);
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
    int e = ep == MARVIN_APLAY_EP_B;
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

static int hw_device(marvin_hw_bringup_t *bu, marvin_aplayout_hw_t *hw)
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
    AVFormatContext *fmt;
    AVIOContext *stdin_io;         /* path "-": our reader on stdin (a stream: no seeking) */
    volatile int *quit;            /* set: stop reading (a wait on stdin included) */
    AVCodecContext *vdec, *adec;
    int vi, ai;
    int raw_fmt;                   /* uncompressed video (AV_PIX_FMT_*, -1 none): the packets are the frames */
    AVPacket *pkt;
    AVFrame *fr;
    int eof;
    unsigned loops;
    marvin_resampler_t rs;
    int16_t *pcm, *rsb;
    size_t pcm_cap, rsb_cap;
    /* what is ready to push */
    uint8_t *uyvy;                 /* one frame (the last one stays: --hold) */
    int have_frame;
    int bff;                       /* the file's field order: 0 top first, 1 bottom first, -1 unknown */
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

/* a picture (planes as AVFrame's: 4:2:0 / 4:1:1 / 4:2:2 planar, YUYV / UYVY packed) into UYVY w x h;
 * 0 / -1 */
static int to_uyvy(uint8_t *const data[], const int linesize[], int fw, int fh, int format, uint8_t *dst, int w,
                   int h)
{
    if (fw != w || fh != h)
        return -1;
    int cw = 0, chs = 0;   /* chroma subsampling: horizontal shift, vertical shift */
    switch (format) {
    case AV_PIX_FMT_YUV420P: cw = 1; chs = 1; break;
    case AV_PIX_FMT_YUV411P: cw = 2; chs = 0; break;
    case AV_PIX_FMT_YUV422P: cw = 1; chs = 0; break;
    case AV_PIX_FMT_YUYV422:
    case AV_PIX_FMT_UYVY422:
        for (int y = 0; y < h; y++) {
            const uint8_t *s = data[0] + (size_t)y * linesize[0];
            uint8_t *d = dst + (size_t)y * w * 2;
            if (format == AV_PIX_FMT_UYVY422) {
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
        const uint8_t *py = data[0] + (size_t)y * linesize[0];
        /* 4:2:0 interlaced: the chroma line of the same field (rows y and y +- 2 share one) */
        int cy = chs ? ((y >> 2) << 1) + (y & 1) : y;
        if (chs && cy >= (h >> 1))
            cy = (h >> 1) - 1;
        const uint8_t *pu = data[1] + (size_t)cy * linesize[1];
        const uint8_t *pv = data[2] + (size_t)cy * linesize[2];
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

/* Uncompressed video: the pixel format from the stream, else from its fourcc (our FFmpeg has no rawvideo
 * decoder, which is what would fill it in), one of those to_uyvy takes; -1 another */
static int raw_format(const AVCodecParameters *cp)
{
    if (cp->codec_id != AV_CODEC_ID_RAWVIDEO)
        return -1;
    int f = cp->format;
    if (f == AV_PIX_FMT_NONE) {
        static const struct { uint32_t tag; int fmt; } t[] = {
            { MKTAG('Y', 'U', 'Y', '2'), AV_PIX_FMT_YUYV422 }, { MKTAG('Y', 'U', 'Y', 'V'), AV_PIX_FMT_YUYV422 },
            { MKTAG('Y', '4', '2', '2'), AV_PIX_FMT_YUYV422 }, { MKTAG('V', '4', '2', '2'), AV_PIX_FMT_YUYV422 },
            { MKTAG('Y', 'U', 'N', 'V'), AV_PIX_FMT_YUYV422 }, { MKTAG('U', 'Y', 'V', 'Y'), AV_PIX_FMT_UYVY422 },
            { MKTAG('H', 'D', 'Y', 'C'), AV_PIX_FMT_UYVY422 }, { MKTAG('U', 'Y', 'N', 'V'), AV_PIX_FMT_UYVY422 },
            { MKTAG('U', 'Y', 'N', 'Y'), AV_PIX_FMT_UYVY422 }, { MKTAG('2', 'v', 'u', 'y'), AV_PIX_FMT_UYVY422 },
            { MKTAG('2', 'V', 'u', 'y'), AV_PIX_FMT_UYVY422 }, { MKTAG('I', '4', '2', '0'), AV_PIX_FMT_YUV420P },
            { MKTAG('I', 'Y', 'U', 'V'), AV_PIX_FMT_YUV420P }, { MKTAG('Y', '4', '2', 'B'), AV_PIX_FMT_YUV422P },
            { MKTAG('P', '4', '2', '2'), AV_PIX_FMT_YUV422P }, { MKTAG('4', '2', '2', 'P'), AV_PIX_FMT_YUV422P },
            { MKTAG('I', '4', '2', '2'), AV_PIX_FMT_YUV422P }, { MKTAG('Y', '4', '1', 'B'), AV_PIX_FMT_YUV411P },
            { MKTAG('4', '1', '1', 'P'), AV_PIX_FMT_YUV411P }, { MKTAG('I', '4', '1', '1'), AV_PIX_FMT_YUV411P },
        };
        for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
            if (cp->codec_tag == t[i].tag)
                f = t[i].fmt;
    }
    switch (f) {
    case AV_PIX_FMT_YUYV422: case AV_PIX_FMT_UYVY422: case AV_PIX_FMT_YUV420P: case AV_PIX_FMT_YUV422P:
    case AV_PIX_FMT_YUV411P:
        return f;
    default:
        return -1;
    }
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

/* stdin as the demuxer's input (binary; a pipe, so no seeking) */
static int stdin_read(void *opaque, uint8_t *buf, int n)
{
    source_t *s = opaque;
    if (*s->quit)
        return AVERROR_EOF;
#if defined(_WIN32)
    int got = _read(0, buf, (unsigned)n);
#else
    /* a sender that pauses must not hold up the stop (Windows: decoder_stop cancels the read) */
    struct pollfd pf = { .fd = 0, .events = POLLIN };
    int pr;
    while ((pr = poll(&pf, 1, 100)) == 0 || (pr < 0 && errno == EINTR))
        if (*s->quit)
            return AVERROR_EOF;
    ssize_t got;
    do
        got = read(0, buf, (size_t)n);
    while (got < 0 && errno == EINTR);
#endif
    return got > 0 ? (int)got : AVERROR_EOF;
}

static void file_close(source_t *s)
{
    avcodec_free_context(&s->vdec);
    avcodec_free_context(&s->adec);
    if (s->fmt)
        avformat_close_input(&s->fmt);
    if (s->stdin_io) {
        av_freep(&s->stdin_io->buffer);
        avio_context_free(&s->stdin_io);
    }
    av_packet_free(&s->pkt);
    av_frame_free(&s->fr);
}

/* The field order an AVI's OpenDML vprp box says (VideoYValidStartLine of its two fields; our
 * captures): 0 top first, 1 bottom first, -1 none. FFmpeg's demuxer does not read it. */
static int avi_vprp_order(const char *path)
{
    FILE *f = marvin_fs_fopen(path, "rb");
    if (!f)
        return -1;
    static const size_t CAP = 1u << 16;
    uint8_t *b = malloc(CAP);
    size_t n = b ? fread(b, 1, CAP, f) : 0;
    fclose(f);
    int order = -1;
    for (size_t i = 0; n > 12 && !memcmp(b, "RIFF", 4) && i + 8 + 36 + 2 * 32 <= n; i += 2) {
        if (memcmp(b + i, "vprp", 4))
            continue;
        const uint8_t *d = b + i + 8;
        if (d[32] == 2) {   /* nbFieldPerFrame; each field: 8 values, VideoYValidStartLine last */
            uint32_t a = (uint32_t)d[36 + 28] | (uint32_t)d[36 + 29] << 8;
            uint32_t c = (uint32_t)d[36 + 60] | (uint32_t)d[36 + 61] << 8;
            order = a < c ? 0 : a > c ? 1 : -1;
        }
        break;
    }
    free(b);
    return order;
}

/* opens a file ("-": stdin); *ntsc from its size. 0, or -1 with why */
static int file_open(source_t *s, const char *path, int *ntsc, char *why, size_t cap)
{
    marvin_sink_av_log_install();
    const int is_stdin = !strcmp(path, "-");
    const char *name = is_stdin ? "stdin" : path;
    if (is_stdin) {
#if defined(_WIN32)
        _setmode(0, _O_BINARY);
#endif
        unsigned char *buf = av_malloc(65536);
        s->fmt = avformat_alloc_context();
        s->stdin_io = buf ? avio_alloc_context(buf, 65536, 0, s, stdin_read, NULL, NULL) : NULL;
        if (!s->fmt || !s->stdin_io) {
            if (!s->stdin_io)
                av_free(buf);
            snprintf(why, cap, "out of memory");
            return -1;
        }
        s->stdin_io->seekable = 0;
        s->fmt->pb = s->stdin_io;
        s->fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    }
    if (avformat_open_input(&s->fmt, is_stdin ? "" : path, NULL, NULL) < 0) {
        snprintf(why, cap, "%.150s cannot be read as a media file%s", name,
                 is_stdin ? " (send NUT, Matroska, AVI, MOV, MPEG-TS or raw DV: ffmpeg ... -f nut -)" : "");
        return -1;
    }
    if (avformat_find_stream_info(s->fmt, NULL) < 0) {
        snprintf(why, cap, "%.200s cannot be read as a media file", name);
        return -1;
    }
    s->vi = av_find_best_stream(s->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    s->ai = av_find_best_stream(s->fmt, AVMEDIA_TYPE_AUDIO, -1, s->vi, NULL, 0);
    if (s->vi < 0) {
        snprintf(why, cap, "%.200s has no picture", name);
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
                 "at 29.97 fps (no scaling; ffmpeg can convert: -vf scale=720:576 -r 25)", w, h, rate);
        return -1;
    }
    switch (vs->codecpar->field_order) {   /* by what is shown first */
    case AV_FIELD_TT:
    case AV_FIELD_BT: s->bff = 0; break;
    case AV_FIELD_BB:
    case AV_FIELD_TB: s->bff = 1; break;
    default:          s->bff = is_stdin ? -1 : avi_vprp_order(path); break;
    }
    s->raw_fmt = raw_format(vs->codecpar);
    if (s->raw_fmt < 0 && vs->codecpar->codec_id == AV_CODEC_ID_RAWVIDEO) {
        snprintf(why, cap, "uncompressed video in this pixel format cannot be played: send yuyv422, uyvy422, "
                 "yuv422p, yuv420p or yuv411p");
        return -1;
    }
    s->vdec = s->raw_fmt >= 0 ? NULL : open_dec(vs);
    if (!s->vdec && s->raw_fmt < 0) {
        snprintf(why, cap, "the picture's codec (%s) cannot be decoded here (uncompressed, DV, MPEG-2 and FFV1 can)",
                 avcodec_get_name(vs->codecpar->codec_id));
        return -1;
    }
    if (s->ai >= 0) {
        s->adec = open_dec(s->fmt->streams[s->ai]);
        if (!s->adec)
            marvin_logf(MARVIN_LOG_WARN, "playout: the sound's codec (%s) cannot be decoded here: played silent\n",
                        avcodec_get_name(s->fmt->streams[s->ai]->codecpar->codec_id));
    }
    s->pkt = av_packet_alloc();
    s->fr = av_frame_alloc();
    if (!s->pkt || !s->fr) {
        snprintf(why, cap, "out of memory");
        return -1;
    }
    return 0;
}

/* --loop: back to the file's start; 0, -1 when it cannot seek */
static int file_rewind(source_t *s)
{
    if (s->stdin_io || av_seek_frame(s->fmt, -1, 0, AVSEEK_FLAG_BACKWARD) < 0)
        return -1;
    if (s->vdec)
        avcodec_flush_buffers(s->vdec);
    if (s->adec)
        avcodec_flush_buffers(s->adec);
    s->eof = 0;
    s->loops++;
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
    size_t got = marvin_resample_s16_stereo(&s->rs, s->pcm, (size_t)n, rate, s->rsb, out_cap, 48000);
    aq_add(s, s->rsb, got);
}

/* decodes until a picture is ready (s->have_frame) or the end; 0, 1 at the end or told to quit */
static int file_next(source_t *s, int w, int h)
{
    while (!s->have_frame) {
        if (s->eof || *s->quit)
            return 1;
        int r = av_read_frame(s->fmt, s->pkt);
        if (r < 0) {
            s->eof = 1;
            if (s->vdec)
                avcodec_send_packet(s->vdec, NULL);
        } else if (s->raw_fmt >= 0 && s->pkt->stream_index == s->vi) {
            /* uncompressed: the packet is the picture as stored */
            uint8_t *data[4];
            int ls[4];
            if (s->pkt->size >= av_image_get_buffer_size(s->raw_fmt, w, h, 1) &&
                av_image_fill_arrays(data, ls, s->pkt->data, s->raw_fmt, w, h, 1) >= 0 &&
                to_uyvy(data, ls, w, h, s->raw_fmt, s->uyvy, w, h) == 0)
                s->have_frame = 1;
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
            if (s->fr->flags & AV_FRAME_FLAG_INTERLACED)   /* the picture's own word over the header's */
                s->bff = !(s->fr->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST);
            if (to_uyvy(s->fr->data, s->fr->linesize, s->fr->width, s->fr->height, s->fr->format, s->uyvy, w, h) == 0)
                s->have_frame = 1;
            av_frame_unref(s->fr);
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ the decode thread */

/* Reading and decoding run on a thread of their own, at normal priority, DECODED_S ahead of the playout
 * thread: a slow disk or a heavy picture does not hold up the lines for the USB queue (250 ms), and the
 * playout thread, which is raised, does only short work. */
#if defined(__ANDROID__)
#define DECODED_S 1.0              /* 21 MB */
#else
#define DECODED_S 4.0              /* 83 MB */
#endif

/* a picture with the audio that goes with it, or only the audio still missing at the file's end */
typedef struct {
    int picture;
    uint8_t *uyvy;
    int16_t *pcm;                  /* stereo frames */
    size_t n, cap;
    uint64_t silence;              /* samples of silence after pcm (a held frame's) */
    int bff;                       /* the source's field order so far (source_t) */
    int holding;                   /* the last frame again, after the file's end */
    unsigned loops;
} decoded_t;

typedef struct {
    /* fixed while the thread runs */
    source_t *src;                 /* the thread's own until decoder_stop */
    int w, h, ntsc, loop, hold;
    uint64_t frames_max, hold_frames;
    pthread_t th;
    int started;
    volatile int quit;
    /* the queue (mu) */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    decoded_t *slot;
    unsigned cap, head, n;
    int done;                      /* the thread queues nothing more */
} decoder_t;

/* The next free slot, emptied; waits for one. NULL: told to quit. */
static decoded_t *decoder_slot(decoder_t *d)
{
    pthread_mutex_lock(&d->mu);
    while (!d->quit && d->n == d->cap)
        pthread_cond_wait(&d->cv, &d->mu);
    decoded_t *it = d->quit ? NULL : &d->slot[(d->head + d->n) % d->cap];
    pthread_mutex_unlock(&d->mu);
    if (it) {
        it->picture = 0;
        it->n = 0;
        it->silence = 0;
        it->holding = 0;
        it->bff = d->src->bff;
        it->loops = d->src->loops;
    }
    return it;
}

static void decoder_put(decoder_t *d)
{
    pthread_mutex_lock(&d->mu);
    d->n++;
    pthread_cond_broadcast(&d->cv);
    pthread_mutex_unlock(&d->mu);
}

/* The file's audio waiting in s->aq into the slot, up to the end of frame `frames` (exclusive)
 * counted from the playout's start; the rest stays for the next frame. Not one frame's worth per frame:
 * a file whose audio of a frame comes after its picture (an AVI with the video chunk first) had
 * none for frame 0, and that shortfall was never made up (each frame took at most its own count),
 * so the image played silence for it and the audio ran early from there on. silence: what the file
 * has not got is filled with silence (the held last frame after the end). */
static void take_audio(source_t *s, decoded_t *it, int ntsc, uint64_t frames, uint64_t *taken, int silence)
{
    uint64_t want = marvin_anaplay_frame_sample(ntsc, frames);
    want = want > *taken ? want - *taken : 0;
    size_t n = s->aq_n < want ? s->aq_n : (size_t)want;
    if (n > it->cap) {
        int16_t *nb = realloc(it->pcm, n * 4);
        if (!nb)
            return;                /* it stays in s->aq: with the next frame */
        it->pcm = nb;
        it->cap = n;
    }
    if (n) {
        memcpy(it->pcm, s->aq, n * 4);
        memmove(s->aq, s->aq + 2 * n, (s->aq_n - n) * 4);
        s->aq_n -= n;
    }
    it->n = n;
    if (silence)
        it->silence = want - n;    /* a count: all of a file without sound can be due here */
    *taken += it->n + it->silence;
}

static void *decoder_main(void *arg)
{
    decoder_t *d = arg;
    source_t *s = d->src;
    uint64_t made = 0, audio = 0, held = 0;
    uint64_t loop_mark = 0;        /* made when the file last started again: a loop that gave no frame ends */
    int holding = 0;
    decoded_t *it;
    while (!d->quit && (!d->frames_max || made < d->frames_max)) {
        if (holding) {
            if (d->hold_frames && held >= d->hold_frames)
                break;
            held++;
        } else if (file_next(s, d->w, d->h) != 0) {
            if (d->quit)
                break;
            if (d->loop && made > loop_mark && file_rewind(s) == 0) {
                loop_mark = made;
                marvin_logf(MARVIN_LOG_DEBUG, "playout: the file from its start again (%u)\n", s->loops);
                continue;
            }
            if (!(it = decoder_slot(d)))
                break;
            take_audio(s, it, d->ntsc, made, &audio, 0);   /* the last frame's */
            decoder_put(d);
            if (!d->hold)
                break;
            holding = 1;
            marvin_logf(MARVIN_LOG_INFO, "playout: the file has ended: holding its last frame\n");
            continue;
        }
        if (!(it = decoder_slot(d)))
            break;
        memcpy(it->uyvy, s->uyvy, (size_t)d->w * d->h * 2);   /* s->uyvy stays: hold */
        s->have_frame = 0;
        it->picture = 1;
        it->holding = holding;
        take_audio(s, it, d->ntsc, made + 1, &audio, holding);
        decoder_put(d);
        made++;
    }
    if (!d->quit && !holding && d->frames_max && made >= d->frames_max) {
        /* cut: the last frame's audio may come after its picture in the file (our own AVIs: video
         * first): read on to the next picture for it */
        file_next(s, d->w, d->h);
        if ((it = decoder_slot(d))) {
            take_audio(s, it, d->ntsc, made, &audio, 0);
            decoder_put(d);
        }
    }
    pthread_mutex_lock(&d->mu);
    d->done = 1;
    pthread_cond_broadcast(&d->cv);
    pthread_mutex_unlock(&d->mu);
    return NULL;
}

/* 0, -1 out of memory / no thread (decoder_stop frees what there is) */
static int decoder_start(decoder_t *d, double fps)
{
    unsigned want = (unsigned)(DECODED_S * fps + 0.5);
    d->slot = calloc(want, sizeof(*d->slot));
    while (d->slot && d->cap < want && (d->slot[d->cap].uyvy = malloc((size_t)d->w * d->h * 2)))
        d->cap++;
    if (d->cap < 2)
        return -1;
    pthread_mutex_init(&d->mu, NULL);
    marvin_cond_init_timed(&d->cv);
    d->src->quit = &d->quit;
    if (marvin_thread_create_normal(&d->th, decoder_main, d) != 0) {
        pthread_cond_destroy(&d->cv);
        pthread_mutex_destroy(&d->mu);
        return -1;
    }
    d->started = 1;
    return 0;
}

static void decoder_stop(decoder_t *d)
{
    if (d->started) {
        pthread_mutex_lock(&d->mu);
        d->quit = 1;
        pthread_cond_broadcast(&d->cv);
#if defined(_WIN32)
        /* a read that waits for a sender on stdin does not see quit: cancelled (again, if it was just
         * about to begin) */
        while (!d->done) {
            if (marvin_cond_timedwait_ms(&d->cv, &d->mu, 20) == 0 || d->done || !d->src->stdin_io)
                continue;
            pthread_mutex_unlock(&d->mu);
            CancelSynchronousIo((HANDLE)pthread_gethandle(d->th));
            pthread_mutex_lock(&d->mu);
        }
#endif
        pthread_mutex_unlock(&d->mu);
        pthread_join(d->th, NULL);
        pthread_cond_destroy(&d->cv);
        pthread_mutex_destroy(&d->mu);
        d->started = 0;
    }
    for (unsigned i = 0; i < d->cap; i++) {
        free(d->slot[i].uyvy);
        free(d->slot[i].pcm);
    }
    free(d->slot);
    d->slot = NULL;
    d->cap = 0;
}

/* the playout thread's side */
typedef struct {
    uint64_t pushed;               /* pictures into marvin_anaplay */
    int holding;
    unsigned loops;
    unsigned lowest;               /* fewest decoded frames waiting since the queue was first full */
    int was_full;
} taken_t;

enum { TAKE_EMPTY, TAKE_FULL, TAKE_ENDED };

/* Decoded frames into marvin_anaplay's queues: until they are full, none is waiting, or all were taken. */
static int decoder_take(decoder_t *d, marvin_anaplay_t *ap, int field_order, taken_t *t)
{
    for (;;) {
        pthread_mutex_lock(&d->mu);
        unsigned n = d->n;
        int done = d->done;
        pthread_mutex_unlock(&d->mu);
        if (n == d->cap && !t->was_full) {
            t->was_full = 1;
            t->lowest = n;
        }
        if (t->was_full && !done && n < t->lowest)
            t->lowest = n;
        if (!n)
            return done ? TAKE_ENDED : TAKE_EMPTY;
        const decoded_t *it = &d->slot[d->head];   /* head: only this thread moves it */
        if (it->picture) {
            if (!t->pushed) {   /* the first picture is decoded: its order is known */
                const int bff = field_order ? field_order == 2 : it->bff >= 0 ? it->bff : d->ntsc;
                marvin_anaplay_set_field_order(ap, bff);
            }
            if (marvin_anaplay_push_frame(ap, it->uyvy, (unsigned)d->w * 2) != 0)
                return TAKE_FULL;
            if (!t->pushed)
                marvin_logf(MARVIN_LOG_INFO, "playout: %s field first (%s)\n",
                            (field_order ? field_order == 2 : it->bff >= 0 ? it->bff : d->ntsc) ? "bottom" : "top",
                            field_order ? "--field-order" : it->bff >= 0 ? "the file's" : "the file does not say");
            t->pushed++;
            t->holding = it->holding;
            t->loops = it->loops;
        }
        /* never more than the queued frames' audio (and what silence was sent for): it fits */
        if (it->n)
            marvin_anaplay_push_audio(ap, it->pcm, (unsigned)it->n);
        for (uint64_t left = it->silence; left;) {
            static const int16_t zero[2 * 512];
            unsigned k = left > 512 ? 512u : (unsigned)left;
            if (marvin_anaplay_push_audio(ap, zero, k) < k)
                break;
            left -= k;
        }
        pthread_mutex_lock(&d->mu);
        d->head = (d->head + 1) % d->cap;
        d->n--;
        pthread_cond_broadcast(&d->cv);
        pthread_mutex_unlock(&d->mu);
    }
}

/* waits up to ms for a decoded frame (or the end) */
static void decoder_wait(decoder_t *d, long ms)
{
    pthread_mutex_lock(&d->mu);
    if (!d->n && !d->done)
        marvin_cond_timedwait_ms(&d->cv, &d->mu, ms);
    pthread_mutex_unlock(&d->mu);
}

/* ------------------------------------------------------------------ the playout */

typedef struct chunk {
    struct chunk *next;
    int ep;
    size_t len;
    uint8_t data[];
} chunk_t;

struct marvin_playout {
    marvin_playout_opts_t o;
    char device_id[MARVIN_PATH_MAX];
    pthread_t th;
    volatile int stop;
    pthread_mutex_t mu;
    marvin_playout_status_t st;
    /* thread state */
    marvin_aplayout_hw_t hw;
    marvin_hw_lock_t *lock;
    marvin_hw_device_t dev;
    int dev_open;
    marvin_hw_bringup_t bu;
    chunk_t *cq, *cq_tail;   /* chunks made, not queued on the USB yet */
    unsigned cq_n;
    int oom;
};

static int (*g_make_hw)(const marvin_playout_opts_t *o, marvin_aplayout_hw_t *hw);

void marvin_aplayout_set_hw_factory(int (*make)(const marvin_playout_opts_t *o, marvin_aplayout_hw_t *hw))
{
    g_make_hw = make;
}

static void fail(marvin_playout_t *p, marvin_status_t e, const char *fmt, const char *arg)
{
    pthread_mutex_lock(&p->mu);
    p->st.state = MARVIN_PLAYOUT_FAILED;
    p->st.error = e;
    snprintf(p->st.error_text, sizeof(p->st.error_text), fmt, arg ? arg : "");
    pthread_mutex_unlock(&p->mu);
    marvin_logf(MARVIN_LOG_WARN, "playout: %s\n", p->st.error_text);
}

static void on_chunk(void *user, int ep, const uint8_t *data, size_t len)
{
    marvin_playout_t *p = user;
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
static int push_chunks(marvin_playout_t *p)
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

static int wr(marvin_playout_t *p, uint8_t reg, uint8_t v)
{
    return p->hw.reg_write(p->hw.user, reg, v);
}

static int guard_saa11(void *user, uint8_t *v)
{
    marvin_playout_t *p = user;
    return p->hw.i2c_read(p->hw.user, SAA_I2C, 0x11, v);
}

static int guard_ctrl20(void *user, uint8_t *v)
{
    marvin_playout_t *p = user;
    return p->hw.reg_read(p->hw.user, MARVIN_APLAY_REG_CTRL, v, 1);
}

static int ac97(marvin_playout_t *p, uint8_t reg, uint16_t val)
{
    if (wr(p, MARVIN_APLAY_REG_AC_CMD, reg) || wr(p, MARVIN_APLAY_REG_AC_WLO, (uint8_t)val) ||
        wr(p, MARVIN_APLAY_REG_AC_WHI, (uint8_t)(val >> 8)) || wr(p, MARVIN_APLAY_REG_CMD, MARVIN_APLAY_CMD_AC))
        return -1;
    for (int i = 0; i < 20; i++) {
        uint8_t s = 0;
        if (p->hw.reg_read(p->hw.user, MARVIN_APLAY_REG_AC_STAT, &s, 1) != 0)
            return -1;
        if (!(s & MARVIN_APLAY_AC_BUSY))
            return 0;
        p->hw.sleep_ms(p->hw.user, 1);
    }
    return -1;
}

/* the device set-up of marvin_aplayout.h for the standard std; src: register 21 (0 the host's picture and
 * sound, 0x31 the image's colour bars with silence); 0, or -1 with the failure set */
static int device_setup(marvin_playout_t *p, marvin_std_t std, uint8_t src)
{
    const int ntsc = marvin_aplayout_std_525(std);
    marvin_aplayout_hw_t *hw = &p->hw;
    char why[256] = "";
    marvin_aplay_guard_io_t gio = { guard_saa11, guard_ctrl20, p };
    if (hw->setup(hw->user) != 0) {
        fail(p, MARVIN_ERR_USB, "the unit refused its playout setting (SET_INTERFACE 2 / PA3)%s", NULL);
        return -1;
    }
    uint8_t id[4] = { 0 };
    int id_ok = hw->reg_read(hw->user, 0x00, id, 4) == 0;
    char idwhy[200];
    if (marvin_image_running_check(-1, id_ok, id, MARVIN_FPKT_DESIGN_APLAY, idwhy, sizeof(idwhy)) != MARVIN_RUNNING_OK) {
        fail(p, MARVIN_ERR_FIRMWARE, "the playout cannot start: %s", idwhy);
        return -1;
    }
    if (wr(p, MARVIN_FPKT_REG_CTRL, 0) || wr(p, MARVIN_APLAY_REG_CTRL, 0))
        goto i2c;
    /* SAA7113: out of reset (LLC is the raster clock), set up, VPO off and checked */
    if (hw->line(hw->user, MARVIN_APLAYOUT_LINE_SAA_CE, 0) != 0)
        goto i2c;
    hw->sleep_ms(hw->user, 5);
    if (hw->line(hw->user, MARVIN_APLAYOUT_LINE_SAA_CE, 1) != 0)
        goto i2c;
    hw->sleep_ms(hw->user, 60);
    marvin_hw_analog_config_t acfg;
    marvin_hw_analog_config_defaults(&acfg);
    acfg.standard = ntsc ? MARVIN_HW_STD_NTSC : MARVIN_HW_STD_PAL;
    acfg.fixed_field_rate = 1;
    uint8_t regs[MARVIN_HW_SAA7113_SETUP_MAX][2];
    size_t nr = marvin_hw_analog_decoder_regs(&acfg, regs, MARVIN_HW_SAA7113_SETUP_MAX);
    for (size_t i = 0; i < nr; i++) {
        uint8_t b[2] = { regs[i][0], regs[i][1] };
        if (b[0] == MARVIN_APLAY_SAA_REG_OUTCTL)
            b[1] = 0x04;   /* VPO off: the ADV7179 takes the pixel bus from the FPGA */
        if (marvin_aplay_guard_saa_write(b[0], b + 1, 1, &gio, why, sizeof(why)) != MARVIN_APLAY_GUARD_OK) {
            fail(p, MARVIN_ERR_STATE, "%s", why);
            return -1;
        }
        if (hw->i2c_write(hw->user, SAA_I2C, b, 2) != 0)
            goto i2c;
    }
    uint8_t b11[2] = { MARVIN_APLAY_SAA_REG_OUTCTL, 0x04 };
    uint8_t r11 = 0xff;
    if (hw->i2c_write(hw->user, SAA_I2C, b11, 2) != 0 || hw->i2c_read(hw->user, SAA_I2C, 0x11, &r11) != 0)
        goto i2c;
    if (!marvin_aplay_pixoe_allowed(r11)) {
        fail(p, MARVIN_ERR_STATE, "the decoder's video output did not turn off (SAA7113 0x11 reads %s): playout refused",
             r11 & 0x08 ? "bit 3 set" : "?");
        return -1;
    }
    /* ADV7179: reset, both outputs */
    if (hw->line(hw->user, MARVIN_APLAYOUT_LINE_ENC_RST, 0) != 0)
        goto i2c;
    hw->sleep_ms(hw->user, 10);
    if (hw->line(hw->user, MARVIN_APLAYOUT_LINE_ENC_RST, 1) != 0)
        goto i2c;
    hw->sleep_ms(hw->user, 50);
    uint8_t adv[16][2];
    size_t na = marvin_aplayout_adv_regs_for(&p->o, std, adv, 16);
    for (size_t i = 0; i < na; i++)
        if (hw->i2c_write(hw->user, ADV_I2C, adv[i], 2) != 0)
            goto i2c;
    /* the codec out of reset while the AC-link is off (reg 20 b4 = 0: the interlock) */
    if (marvin_aplay_guard_codec_reset(&gio, why, sizeof(why)) != MARVIN_APLAY_GUARD_OK) {
        fail(p, MARVIN_ERR_STATE, "%s", why);
        return -1;
    }
    if (hw->line(hw->user, MARVIN_APLAYOUT_LINE_CODEC_RST, 1) != 0)
        goto i2c;
    hw->sleep_ms(hw->user, 50);
    /* the OUT parser: both endpoints, the chunk size, reset; the host's picture and sound */
    if (wr(p, MARVIN_APLAY_REG_FX2OUT, 0) || wr(p, MARVIN_APLAY_REG_CHUNK, MARVIN_APLAY_DEF_CHUNK - 1) ||
        wr(p, MARVIN_APLAY_REG_CMD, MARVIN_APLAY_CMD_RESET) || wr(p, MARVIN_APLAY_REG_SRC, src))
        goto i2c;
    uint8_t ctrl = (uint8_t)(MARVIN_APLAY_CTRL_RUN | MARVIN_APLAY_CTRL_PIXOE | MARVIN_APLAY_CTRL_AC | (ntsc ? MARVIN_APLAY_CTRL_NTSC : 0));
    if (marvin_aplay_guard_fpga_write(MARVIN_APLAY_REG_CTRL, &ctrl, 1, &gio, why, sizeof(why)) != MARVIN_APLAY_GUARD_OK) {
        fail(p, MARVIN_ERR_STATE, "%s", why);
        return -1;
    }
    if (wr(p, MARVIN_APLAY_REG_CTRL, ctrl))
        goto i2c;
    /* AC'97: VRA off, PCM out unmuted, master 0 dB or the volume / muted (a codec that does not answer: no
     * sound) */
    uint16_t master = p->o.mute_audio ? 0x8000 : (uint16_t)(p->o.volume_steps << 8 | p->o.volume_steps);
    if (ac97(p, 0x2a, 0x0000) || ac97(p, 0x18, 0x0808) || ac97(p, 0x02, master))
        marvin_logf(MARVIN_LOG_WARN, "playout: the codec did not take its set-up: no sound\n");
    /* the encoder takes the timing (TR0 toggle) */
    const uint8_t tr0 = marvin_aplayout_adv_tr0(&p->o);
    uint8_t t1[2] = { 0x07, (uint8_t)(tr0 | 0x80) }, t2[2] = { 0x07, tr0 };
    if (hw->i2c_write(hw->user, ADV_I2C, t1, 2) != 0 || hw->i2c_write(hw->user, ADV_I2C, t2, 2) != 0)
        goto i2c;
    return 0;
i2c:
    fail(p, MARVIN_ERR_USB, "the playout set-up failed (I2C)%s", NULL);
    return -1;
}

static void device_off(marvin_playout_t *p)
{
    wr(p, MARVIN_APLAY_REG_CTRL, 0);  /* RUN, PIXOE, AC-link off: the outputs go dark */
    wr(p, MARVIN_FPKT_REG_CTRL, 0);
}

/* 1 when the image's status (its TL) was read */
static int status_poll(marvin_playout_t *p, marvin_anaplay_t *ap)
{
    uint8_t blk[MARVIN_APLAY_STATUS_BYTES];
    marvin_aplay_status_t st;
    if (wr(p, MARVIN_APLAY_REG_CMD, MARVIN_APLAY_CMD_LATCH) != 0 ||
        p->hw.reg_read(p->hw.user, MARVIN_APLAY_REG_STATUS, blk, sizeof(blk)) != 0 ||
        marvin_aplay_status_decode(&st, blk, sizeof(blk)) != 0)
        return 0;
    marvin_anaplay_status(ap, &st);
    return 1;
}

static void publish(marvin_playout_t *p, const marvin_anaplay_stats_t *a, marvin_std_t std, int holding, unsigned loops)
{
    const int ntsc = marvin_aplayout_std_525(std);
    /* the colour bars: no frames made, the image's timeline is the count */
    const uint64_t frames = p->o.source == MARVIN_PLAYOUT_BARS ? a->fpga_tl / marvin_aplay_lpf(ntsc) : a->frames;
    pthread_mutex_lock(&p->mu);
    p->st.ntsc = ntsc;
    p->st.std = std;
    p->st.source = p->o.source;
    p->st.holding = holding;
    p->st.loops = loops;
    p->st.frames = frames;
    p->st.seconds = ntsc ? frames * 1001.0 / 30000.0 : frames / 25.0;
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

static void set_playing(marvin_playout_t *p, marvin_std_t std)
{
    pthread_mutex_lock(&p->mu);
    p->st.state = MARVIN_PLAYOUT_PLAYING;
    p->st.ntsc = marvin_aplayout_std_525(std);
    p->st.std = std;
    pthread_mutex_unlock(&p->mu);
}

/* The image's own colour bars (register 21 = 0x31, silence): no stream from the host, the status polled
 * until stopped or o.seconds (docs/reference/fpga-aplay.md#device-set-up-sequence: the bench set-up). */
static void play_bars(marvin_playout_t *p, marvin_std_t std, marvin_anaplay_t *ap)
{
    const int ntsc = marvin_aplayout_std_525(std);
    if (device_setup(p, std, 0x31) != 0)
        return;
    if (wr(p, MARVIN_FPKT_REG_CTRL, MARVIN_FPKT_CTRL_STREAMS) != 0) {
        fail(p, MARVIN_ERR_USB, "the playout did not start%s", NULL);
        device_off(p);
        return;
    }
    set_playing(p, std);
    marvin_logf(MARVIN_LOG_INFO, "playout: the image's colour bars, %s\n", marvin_aplayout_std_name(std));
    const uint64_t t0 = mono_ms();
    while (!p->stop) {
        status_poll(p, ap);
        publish(p, marvin_anaplay_stats(ap), std, 0, 0);
        if (p->o.seconds > 0 && marvin_anaplay_stats(ap)->have_status &&
            marvin_anaplay_stats(ap)->fpga_tl >= (uint64_t)(p->o.seconds * (ntsc ? 525.0 * 30000.0 / 1001.0 : 15625.0)))
            break;
        if (p->o.seconds > 0 && mono_ms() - t0 > (uint64_t)(p->o.seconds * 1000.0) + 2000)
            break;   /* no status to count by: the clock */
        for (int i = 0; i < 20 && !p->stop; i++)
            p->hw.sleep_ms(p->hw.user, 10);
    }
    status_poll(p, ap);
    publish(p, marvin_anaplay_stats(ap), std, 0, 0);
    device_off(p);
    pthread_mutex_lock(&p->mu);
    if (p->st.state == MARVIN_PLAYOUT_PLAYING)
        p->st.state = MARVIN_PLAYOUT_ENDED;
    pthread_mutex_unlock(&p->mu);
}

static void play(marvin_playout_t *p)
{
    source_t src;
    memset(&src, 0, sizeof(src));
    src.raw_fmt = -1;
    src.bff = -1;
    src.quit = &p->stop;
    decoder_t dec;
    memset(&dec, 0, sizeof(dec));
    marvin_std_t std = p->o.std;
    int ntsc = marvin_aplayout_std_525(std);
    char why[MARVIN_TEXT_MAX] = "";
    if (p->o.source == MARVIN_PLAYOUT_FILE) {
        if (file_open(&src, p->o.path, &ntsc, why, sizeof(why)) != 0) {
            fail(p, MARVIN_ERR_CODEC, "%s", why);
            file_close(&src);
            return;
        }
        if (std == MARVIN_STD_AUTO) {
            std = ntsc ? MARVIN_STD_NTSC : MARVIN_STD_PAL;
        } else if (marvin_aplayout_std_525(std) != ntsc) {
            snprintf(why, sizeof(why), "the picture has %d lines, %s takes %d", ntsc ? 480 : 576,
                     marvin_aplayout_std_name(std), ntsc ? 576 : 480);
            fail(p, MARVIN_ERR_ARG, "%s", why);
            file_close(&src);
            return;
        }
    } else if (std == MARVIN_STD_AUTO) {
        std = MARVIN_STD_PAL;
    }
    if (marvin_aplayout_std_check(&p->o, std, why, sizeof(why)) != 0) {
        fail(p, MARVIN_ERR_ARG, "%s", why);
        file_close(&src);
        return;
    }
    const int w = 720, h = ntsc ? 480 : 576;
    src.uyvy = malloc((size_t)w * h * 2);
    for (size_t i = 0; src.uyvy && i < (size_t)w * h * 2; i += 2) {
        src.uyvy[i] = 0x80;   /* black until the first picture */
        src.uyvy[i + 1] = 0x10;
    }
    marvin_anaplay_config_t cfg;
    marvin_anaplay_config_default(&cfg, ntsc);
    cfg.writer.on_chunk = on_chunk;
    cfg.writer.user = p;
    marvin_anaplay_t *ap = src.uyvy ? marvin_anaplay_new(&cfg) : NULL;
    size_t chunk = (size_t)MARVIN_APLAY_DEF_CHUNK * MARVIN_APLAY_PACKET;
    if (!ap) {
        fail(p, MARVIN_ERR_NOMEM, "out of memory%s", NULL);
        goto out;
    }
    if (p->o.source == MARVIN_PLAYOUT_BARS) {
        play_bars(p, std, ap);
        goto out;
    }
    if (device_setup(p, std, 0x00) != 0)
        goto out;
    marvin_hw_usbq_t q;
    memset(&q, 0, sizeof(q));
    marvin_session_usbq(MARVIN_HW_MODE_APLAY, &q);
    /* the chunk is the image's (register 23): the queue's depth in bytes at that size */
    uint64_t qbytes = (uint64_t)q.transfers * q.transfer_bytes;
    unsigned out_transfers = (unsigned)((qbytes + chunk - 1) / chunk);
    if (p->hw.out_start(p->hw.user, out_transfers, chunk) != 0) {
        fail(p, MARVIN_ERR_USB, "the USB output could not be set up%s", NULL);
        device_off(p);
        goto out;
    }
    const double fps = ntsc ? 30000.0 / 1001.0 : 25.0;
    const uint64_t frames_max = p->o.seconds > 0 ? (uint64_t)(p->o.seconds * fps + 0.5) : 0;
    dec.src = &src;
    dec.w = w;
    dec.h = h;
    dec.ntsc = ntsc;
    dec.loop = p->o.loop;
    dec.hold = p->o.hold != 0;
    /* --hold: after the file's end the last frame again, with silence, for hold_frames (0: until stopped) */
    dec.hold_frames = p->o.hold > 0 ? (uint64_t)(p->o.hold * fps + 0.5) : 0;
    dec.frames_max = frames_max;
    if (decoder_start(&dec, fps) != 0) {
        fail(p, MARVIN_ERR_NOMEM, "out of memory%s", NULL);
        p->hw.out_stop(p->hw.user);
        device_off(p);
        goto out;
    }
    marvin_anaplay_start(ap);
    /* The streams (the image's timeline) start below only when the decode thread has filled
     * marvin_anaplay's queues: the first frames of a file take a while (the file read from disk, the
     * decoder's first GOP), and with the timeline already running the image counted those
     * milliseconds as underruns (701 lines at the start of a file on the 700, 2026-12-20). */
    int streaming = 0;

    taken_t got;
    memset(&got, 0, sizeof(got));
    uint64_t last_poll = 0;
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
    /* a held playout thread: the longest pass of this loop and what it spent its time on (the frames:
     * the copies from the decode thread; the lines + USB submits; the status poll: two control transfers;
     * the sleep), logged when a pass takes longer than HELD_WARN_MS, and the maxima at the end */
    enum { T_SRC, T_LINES, T_STATUS, T_SLEEP, T_N };
    static const char *const t_name[T_N] = { "frames", "lines + USB", "status poll", "sleep" };
    uint64_t t_max[T_N] = { 0 }, pass_max = 0, pass_max_at = 0;
    unsigned held = 0;
    const unsigned HELD_WARN_MS = 100;
    while (!p->stop) {
        uint64_t t[T_N + 1];
        t[0] = mono_us();
        /* decoded frames into marvin_anaplay's queues */
        const int take = decoder_take(&dec, ap, p->o.field_order, &got);
        const int source_end = take == TAKE_ENDED;
        /* no frame comes any more (its last audio may, until source_end) */
        const int last_frame = source_end || (frames_max && got.pushed >= frames_max);
        if (!streaming) {
            if (take == TAKE_EMPTY) {
                decoder_wait(&dec, 20);
                continue;
            }
            if (wr(p, MARVIN_FPKT_REG_CTRL, MARVIN_FPKT_CTRL_STREAMS) != 0) {
                fail(p, MARVIN_ERR_USB, "the streams did not start%s", NULL);
                break;
            }
            streaming = 1;
            if (status_poll(p, ap)) {   /* the image's TL from the start: the lead bound needs it */
                status_ok = 1;
                status_ms = last_poll = mono_ms();
            }
            set_playing(p, std);
            marvin_logf(MARVIN_LOG_INFO, "playout: %s, %s\n", strcmp(p->o.path, "-") ? p->o.path : "stdin",
                        marvin_aplayout_std_name(std));
        }
        t[1] = mono_us();
        /* lines while the USB queue takes them; underruns only when it runs low */
        if (push_chunks(p) != 0) {
            char why[160] = "USB";
            int gone = p->hw.out_failure ? p->hw.out_failure(p->hw.user, why, sizeof(why)) : 0;
            fail(p, gone ? MARVIN_ERR_UNPLUGGED : MARVIN_ERR_USB, "the unit stopped taking the stream (%s)", why);
            break;
        }
        if (p->oom) {
            fail(p, MARVIN_ERR_NOMEM, "out of memory%s", NULL);
            break;
        }
        int made = 0;
        int lead_ok = 1;
        {
            const marvin_anaplay_stats_t *ls = marvin_anaplay_stats(ap);
            if (status_ok && ls->have_status) {
                uint64_t fpga = ls->fpga_tl + (uint64_t)((double)(mono_ms() - status_ms) * line_rate / 1000.0);
                lead_ok = ls->tl < fpga + lead_max;
            }
        }
        if (p->cq_n < 2 && lead_ok) {
            int low = p->hw.out_inflight(p->hw.user) < 2;
            unsigned max = 64;
            if (last_frame) {
                /* up to the last frame's last line, not into a stand-in after it */
                uint64_t end = got.pushed * marvin_aplay_lpf(ntsc), done = marvin_anaplay_stats(ap)->lines;
                max = end > done ? (end - done < 64 ? (unsigned)(end - done) : 64) : 0;
            }
            made = max ? (int)marvin_anaplay_produce(ap, max, low || source_end) : 0;
            push_chunks(p);
        }
        const marvin_anaplay_stats_t *as = marvin_anaplay_stats(ap);
        if (last_frame && as->lines >= got.pushed * marvin_aplay_lpf(ntsc))
            break;   /* every frame's lines made: the end (flushed below) */
        t[2] = mono_us();
        uint64_t now = mono_ms();
        if (now - last_poll >= 200) {
            last_poll = now;
            if (status_poll(p, ap)) {
                status_ok = 1;
                status_ms = now;
            }
            publish(p, marvin_anaplay_stats(ap), std, got.holding, got.loops);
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
            marvin_logf(MARVIN_LOG_WARN, "playout: the playout thread was held %llu ms (frames %llu, lines + USB %llu, "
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
        marvin_logf(held ? MARVIN_LOG_WARN : MARVIN_LOG_INFO, "playout: longest pass of the playout thread %llu ms at %s "
                    "(%u over %u ms); longest %s %llu ms, %s %llu ms, %s %llu ms, %s %llu ms\n",
                    (unsigned long long)(pass_max / 1000), at, held, HELD_WARN_MS, t_name[0],
                    (unsigned long long)(t_max[0] / 1000), t_name[1], (unsigned long long)(t_max[1] / 1000), t_name[2],
                    (unsigned long long)(t_max[2] / 1000), t_name[3], (unsigned long long)(t_max[3] / 1000));
    }
    if (got.was_full)
        marvin_logf(MARVIN_LOG_INFO, "playout: decoded ahead: %u frames, at the lowest %u\n", dec.cap, got.lowest);
    marvin_anaplay_flush(ap);
    {
        uint64_t t0 = mono_ms();
        while (p->cq && mono_ms() - t0 < 1000 && push_chunks(p) == 0)
            p->hw.sleep_ms(p->hw.user, 2);
    }
    status_poll(p, ap);
    publish(p, marvin_anaplay_stats(ap), std, got.holding, got.loops);
    {
        const marvin_anaplay_stats_t *as = marvin_anaplay_stats(ap);
        marvin_logf(MARVIN_LOG_INFO,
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
    if (p->st.state == MARVIN_PLAYOUT_PLAYING || p->st.state == MARVIN_PLAYOUT_PREPARING)
        p->st.state = MARVIN_PLAYOUT_ENDED;
    pthread_mutex_unlock(&p->mu);
out:
    while (p->cq) {
        chunk_t *c = p->cq;
        p->cq = c->next;
        free(c);
    }
    p->cq_tail = NULL;
    p->cq_n = 0;
    decoder_stop(&dec);   /* after the outputs went dark: a slow read may hold it up */
    marvin_anaplay_free(ap);
    file_close(&src);
    free(src.uyvy);
    free(src.aq);
    free(src.pcm);
    free(src.rsb);
}

static void *thread_main(void *arg)
{
    marvin_playout_t *p = arg;
    /* line build into the 250 ms OUT queue (decoding has its own thread): late = black lines on the tape.
     * The thread ends here. */
    marvin_thread_serve_t serve = { 0 };
    marvin_thread_serve_begin(&serve);
    if (g_make_hw) {
        if (g_make_hw(&p->o, &p->hw) != 0) {
            fail(p, MARVIN_ERR_USB, "no hardware%s", NULL);
            return NULL;
        }
    } else {
        marvin_hw_status_t st = marvin_hw_lock_acquire(p->device_id, &p->lock);
        if (st != MARVIN_HW_OK) {
            fail(p, st == MARVIN_HW_ERR_BUSY ? MARVIN_ERR_BUSY : MARVIN_ERR_USB, "the unit %.200s is in use", p->device_id);
            return NULL;
        }
        if ((st = marvin_hw_open_by_id(&p->dev, p->device_id)) != MARVIN_HW_OK) {
            fail(p, MARVIN_ERR_USB, "cannot open the unit: %s", marvin_hw_strerror(st));
            return NULL;
        }
        p->dev_open = 1;
        p->dev.cancel = &p->stop;
        marvin_session_bringup_init(&p->bu, &p->dev, p->lock);
        st = marvin_hw_bringup_open(&p->bu);
        if (st == MARVIN_HW_OK)
            st = marvin_session_load_image(&p->bu, MARVIN_HW_MODE_APLAY);
        if (st != MARVIN_HW_OK) {
            fail(p, st == MARVIN_HW_ERR_BITSTREAM_READ ? MARVIN_ERR_FIRMWARE : MARVIN_ERR_USB, "%.255s",
                 p->bu.msg[0] ? p->bu.msg : marvin_hw_strerror(st));
            return NULL;
        }
        if (hw_device(&p->bu, &p->hw) != 0) {
            fail(p, MARVIN_ERR_NOMEM, "out of memory%s", NULL);
            return NULL;
        }
    }
    play(p);
    return NULL;
}

int marvin_aplayout_available(const char *device_id, char *why, size_t cap)
{
    if (why && cap)
        why[0] = 0;
    char id[MARVIN_HW_ENUM_ID_MAX], err[512];
    marvin_device_info_t info;
    if (marvin_devsel_choose(MARVIN_HW_OUT_ANALOG, device_id, id, sizeof(id), &info, err, sizeof(err)) != 0) {
        if (why && cap)
            snprintf(why, cap, "%s", err);
        return 0;
    }
    return 1;
}

marvin_status_t marvin_aplayout_start(const char *device_id, const marvin_playout_opts_t *o, marvin_playout_t **out)
{
    if (!out)
        return MARVIN_ERR_ARG;
    *out = NULL;
    char why[256];
    if (marvin_aplayout_opts_check(o, why, sizeof(why)) != 0) {
        marvin_logf(MARVIN_LOG_WARN, "playout: %s\n", why);
        return MARVIN_ERR_ARG;
    }
    marvin_playout_t *p = calloc(1, sizeof(*p));
    if (!p)
        return MARVIN_ERR_NOMEM;
    p->o = *o;
    pthread_mutex_init(&p->mu, NULL);
    p->st.size = sizeof(p->st);
    p->st.state = MARVIN_PLAYOUT_PREPARING;
    p->st.source = o->source;
    p->st.std = o->std;
    p->st.ntsc = marvin_aplayout_std_525(o->std);
    if (!g_make_hw) {
        char err[512];
        marvin_device_info_t info;
        if (marvin_devsel_choose(MARVIN_HW_OUT_ANALOG, device_id, p->device_id, sizeof(p->device_id), &info, err,
                                 sizeof(err)) != 0) {
            marvin_logf(MARVIN_LOG_WARN, "playout: %s\n", err);
            pthread_mutex_destroy(&p->mu);
            free(p);
            return MARVIN_ERR_NOT_FOUND;
        }
    }
    if (pthread_create(&p->th, NULL, thread_main, p) != 0) {
        pthread_mutex_destroy(&p->mu);
        free(p);
        return MARVIN_ERR_NOMEM;
    }
    *out = p;
    return MARVIN_OK;
}

marvin_status_t marvin_aplayout_status(marvin_playout_t *p, marvin_playout_status_t *out)
{
    if (!p || !out || out->size < sizeof(*out))
        return MARVIN_ERR_ARG;
    pthread_mutex_lock(&p->mu);
    *out = p->st;
    pthread_mutex_unlock(&p->mu);
    out->size = sizeof(*out);
    return MARVIN_OK;
}

void marvin_aplayout_stop(marvin_playout_t *p)
{
    if (!p)
        return;
    p->stop = 1;
    pthread_join(p->th, NULL);
    if (p->hw.free)
        p->hw.free(p->hw.user);
    if (p->bu.open)
        marvin_hw_bringup_quiesce(&p->bu);
    if (p->dev_open)
        marvin_hw_close(&p->dev);
    if (p->lock)
        marvin_hw_lock_release(p->lock);
    pthread_mutex_destroy(&p->mu);
    free(p);
}
