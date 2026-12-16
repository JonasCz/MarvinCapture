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

#include "pin_rawsrc.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "pin_cond.h"
#include "pin_log.h"
#include "pin_thread_boost.h"
#include "pinnacle_rawcap.h"
#include "rawcap_stream.h"

#define RING_BYTES   ((size_t)64 << 20)   /* 2.4 s at 27.6 MB/s */
#define CHUNK_BYTES  ((size_t)RAWCAP_PACKET * 512)
#define FRAME_PAIRS  540000.0              /* PAL: 625 x 864 */
#define PAIRS_PER_AUDIO_FRAME 281.25       /* 13.5 MHz / 48 kHz */
#define AUDIO_HOLD_MAX 400                 /* blocks held for the video (~1 s) before they go anyway */

typedef struct audio_blk {
    uint64_t ts;
    unsigned frames;
    int16_t pcm[RAWCAP_AUDIO_FRAMES * 2];
} audio_blk_t;

struct pin_rawsrc {
    pinnacle_rawcap_t rc;
    const pin_swdec_t *lib;
    mcd_decoder_t *dec;
    pin_rawsrc_opts_t opts;
    int gain_now;
    int audio_gain_now;

    /* USB -> delivery */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint8_t *ring;
    size_t head, tail;   /* byte counters; head - tail bytes waiting */
    int done;
    uint64_t overflows;
    volatile int halt;

    /* delivery thread */
    const pinnacle_capture_sink_t *sink;
    volatile int *stop;
    rawcap_parser_t parser;
    uint8_t last[2];
    int have_last;
    uint64_t pairs_pushed;
    uint32_t out_index;
    uint16_t audio_seq;
    int have_first;
    double first_pos;      /* pair position of the first frame delivered */
    double video_end;      /* pair position the delivered video reaches */
    uint64_t ts_hi;        /* audio stamp unwrapping */
    uint32_t ts_last;
    int have_ts;
    audio_blk_t *aq;       /* ring of held audio blocks */
    unsigned aq_head, aq_n;
    uint64_t frames, audio_blocks;
    int cb_stop;
};

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

pin_rawsrc_t *pin_rawsrc_open(pinnacle_device_t *dev, const char *bitstream, const pin_swdec_t *lib,
                              const pin_rawsrc_opts_t *opts, pinnacle_status_t *err)
{
    pin_rawsrc_t *r = calloc(1, sizeof(*r));
    if (!r) {
        *err = PINNACLE_ERR_NOT_READY;
        return NULL;
    }
    r->lib = lib;
    r->opts = *opts;
    pinnacle_rawcap_config_t cfg;
    pinnacle_rawcap_config_defaults(&cfg);
    cfg.analog.input = opts->svideo ? PINNACLE_INPUT_SVIDEO : PINNACLE_INPUT_COMPOSITE;
    cfg.analog.standard = PINNACLE_STD_PAL;
    cfg.analog.fixed_field_rate = 1;
    cfg.analog.picture.video_agc = 0;
    cfg.analog.picture.video_gain = opts->gain_db10;
    cfg.video = 1;
    cfg.audio = 1;
    cfg.bits = 8;
    cfg.free_run = 0;   /* line-locked: the decoder's PLL keeps the lines close, the software does the rest */
    *err = pinnacle_rawcap_open(&r->rc, dev, bitstream, &cfg);
    if (*err != PINNACLE_OK) {
        free(r);
        return NULL;
    }
    r->gain_now = opts->gain_db10;
    pinnacle_rawcap_set_audio_gain(&r->rc, opts->audio_gain_db10);
    r->audio_gain_now = opts->audio_gain_db10;
    mcd_config_t dc = opts->dec;
    dc.size = sizeof(dc);
    dc.standard = 0;
    dc.input = opts->svideo ? 1 : 0;
    dc.y_phase = -1;
    r->dec = lib->create(&dc);
    r->ring = malloc(RING_BYTES);
    r->aq = malloc(sizeof(audio_blk_t) * AUDIO_HOLD_MAX);
    if (!r->dec || !r->ring || !r->aq) {
        if (r->dec)
            lib->destroy(r->dec);
        free(r->ring);
        free(r->aq);
        free(r);
        *err = PINNACLE_ERR_NOT_READY;
        return NULL;
    }
    pthread_mutex_init(&r->mu, NULL);
    pin_cond_init_timed(&r->cv);
    return r;
}

void pin_rawsrc_close(pin_rawsrc_t *r)
{
    if (!r)
        return;
    r->lib->destroy(r->dec);
    pthread_mutex_destroy(&r->mu);
    pthread_cond_destroy(&r->cv);
    free(r->ring);
    free(r->aq);
    free(r);
}

/* ---- delivery thread ---- */

static void push_video(pin_rawsrc_t *r, const uint8_t *s, size_t n);

static void release_audio(pin_rawsrc_t *r, int all)
{
    while (r->aq_n && !r->cb_stop) {
        audio_blk_t *b = &r->aq[r->aq_head];
        double end = (double)b->ts + b->frames * PAIRS_PER_AUDIO_FRAME;
        if (!all && r->aq_n < AUDIO_HOLD_MAX && (!r->have_first || (double)b->ts >= r->video_end))
            break;
        if (r->have_first && end > r->first_pos) {
            pinnacle_audio_block_t ab = { .pcm = (const uint8_t *)b->pcm, .samples = b->frames,
                                          .seq = r->audio_seq++, .device_time = b->ts };
            r->audio_blocks++;
            if (r->sink->audio && r->sink->audio(&ab, r->sink->user))
                r->cb_stop = 1;
        }
        r->aq_head = (r->aq_head + 1) % AUDIO_HOLD_MAX;
        r->aq_n--;
    }
}

static void pull_frames(pin_rawsrc_t *r)
{
    mcd_frame_t f;
    memset(&f, 0, sizeof(f));
    f.size = sizeof(f);
    while (!r->cb_stop && r->lib->pull_frame(r->dec, &f) == 1) {
        if (!r->have_first) {
            r->have_first = 1;
            r->first_pos = (double)f.pair_pos;
        }
        double end = r->first_pos + ((double)f.index + 1.0) * FRAME_PAIRS;
        if (end > r->video_end)
            r->video_end = end;
        int rep = (f.flags & MCD_FRAME_REPEATED) != 0;
        pinnacle_video_frame_t vf = {
            .yuyv = f.yuyv, .width = (unsigned)f.width, .height = (unsigned)f.height,
            .index = r->out_index++, .seq = (uint16_t)f.index, .device_time = f.pair_pos,
            .repeated = rep, .same_as_previous = rep,
            .received = rep ? 0 : (size_t)f.width * f.height * 2,
        };
        r->frames++;
        if (r->sink->video && r->sink->video(&vf, r->sink->user))
            r->cb_stop = 1;
        release_audio(r, 0);
    }
}

static void push_video(pin_rawsrc_t *r, const uint8_t *s, size_t n)
{
    r->lib->push(r->dec, s, n);
    r->pairs_pushed += n / 2;
    if (n >= 2) {
        r->last[0] = s[n - 2];
        r->last[1] = s[n - 1];
        r->have_last = 1;
    }
    pull_frames(r);
}

static void push_fill(pin_rawsrc_t *r, uint64_t pairs)
{
    uint8_t fill[8192];
    for (size_t i = 0; i < sizeof(fill); i += 2) {
        fill[i] = r->have_last ? r->last[0] : 0x80;
        fill[i + 1] = r->have_last ? r->last[1] : 0x80;
    }
    while (pairs && !r->cb_stop) {
        size_t k = pairs * 2 < sizeof(fill) ? (size_t)pairs * 2 : sizeof(fill);
        push_video(r, fill, k);
        pairs -= k / 2;
    }
}

static void on_video(void *user, const uint8_t *s, size_t n)
{
    push_video(user, s, n);
}

static void on_gap(void *user, uint64_t pairs, int saturated)
{
    pin_rawsrc_t *r = user;
    pin_logf(PIN_LOG_WARN, "rawsrc: the FPGA dropped %llu sample pairs%s (USB too slow); filled in\n",
             (unsigned long long)pairs, saturated ? " or more" : "");
    push_fill(r, pairs);
}

static void on_audio(void *user, const int16_t *lr, size_t frames, uint32_t ts)
{
    pin_rawsrc_t *r = user;
    if (r->have_ts && ts < r->ts_last && r->ts_last - ts > 0x80000000u)
        r->ts_hi += (uint64_t)1 << 32;
    r->ts_last = ts;
    r->have_ts = 1;
    if (frames > RAWCAP_AUDIO_FRAMES)
        frames = RAWCAP_AUDIO_FRAMES;
    if (r->aq_n == AUDIO_HOLD_MAX)
        release_audio(r, 0);
    if (r->aq_n == AUDIO_HOLD_MAX)
        return;
    audio_blk_t *b = &r->aq[(r->aq_head + r->aq_n) % AUDIO_HOLD_MAX];
    b->ts = r->ts_hi | ts;
    b->frames = (unsigned)frames;
    memcpy(b->pcm, lr, frames * 4);
    r->aq_n++;
}

static void on_seq_gap(void *user, uint32_t expected, uint32_t got)
{
    pin_rawsrc_t *r = user;
    uint32_t lost = got - expected;
    pin_logf(PIN_LOG_WARN, "rawsrc: %u packets lost on the way; video filled in\n", (unsigned)lost);
    /* nearly all packets are video (audio is 0.7 % of the stream): keep the time base */
    push_fill(r, (uint64_t)lost * (RAWCAP_PAYLOAD / 2));
}

static void *delivery_main(void *arg)
{
    pin_rawsrc_t *r = arg;
    uint8_t *chunk = malloc(CHUNK_BYTES);
    double last_tick = now_s();
    for (;;) {
        pthread_mutex_lock(&r->mu);
        if (r->head == r->tail && !r->done) {
            pin_cond_timedwait_ms(&r->cv, &r->mu, 20);
        }
        size_t avail = r->head - r->tail;
        int done = r->done;
        size_t n = 0;
        if (chunk && avail >= RAWCAP_PACKET) {
            n = avail < CHUNK_BYTES ? avail : CHUNK_BYTES;
            n -= n % RAWCAP_PACKET;
            size_t pos = r->tail % RING_BYTES, first = RING_BYTES - pos < n ? RING_BYTES - pos : n;
            memcpy(chunk, r->ring + pos, first);
            if (first < n)
                memcpy(chunk + first, r->ring, n - first);
        }
        pthread_mutex_unlock(&r->mu);
        if (done && !n)
            break;
        for (size_t o = 0; o + RAWCAP_PACKET <= n && !r->cb_stop; o += RAWCAP_PACKET)
            rawcap_parse_packet(&r->parser, chunk + o);
        if (n) {
            pthread_mutex_lock(&r->mu);
            r->tail += n;
            pthread_mutex_unlock(&r->mu);
        }
        double t = now_s();
        if (t - last_tick >= 0.02 || !n) {
            last_tick = t;
            if (r->sink->tick && r->sink->tick(r->sink->user))
                r->cb_stop = 1;
        }
        if (r->cb_stop || (r->stop && *r->stop))
            r->halt = 1;
        if (r->cb_stop || !chunk)
            break;
    }
    r->halt = 1;
    free(chunk);
    return NULL;
}

/* ---- USB side ---- */

static int on_data(void *user, const uint8_t *data, size_t len)
{
    pin_rawsrc_t *r = user;
    pthread_mutex_lock(&r->mu);
    if (r->head - r->tail + len > RING_BYTES) {
        r->overflows += len / RAWCAP_PACKET;
    } else {
        size_t pos = r->head % RING_BYTES, first = RING_BYTES - pos < len ? RING_BYTES - pos : len;
        memcpy(r->ring + pos, data, first);
        if (first < len)
            memcpy(r->ring, data + first, len - first);
        r->head += len;
        pthread_cond_signal(&r->cv);
    }
    pthread_mutex_unlock(&r->mu);
    return r->halt || (r->stop && *r->stop);
}

pinnacle_status_t pin_rawsrc_run(pin_rawsrc_t *r, const pinnacle_capture_sink_t *sink, volatile int *stop)
{
    r->sink = sink;
    r->stop = stop;
    r->halt = 0;
    r->cb_stop = 0;
    r->done = 0;
    r->head = r->tail = 0;
    rawcap_sink_t ps = { on_video, on_gap, on_audio, on_seq_gap, r };
    rawcap_parser_init(&r->parser, &ps);
    pinnacle_status_t st = pinnacle_rawcap_start(&r->rc);
    if (st != PINNACLE_OK)
        return st;
    pthread_t th;
    if (pthread_create(&th, NULL, delivery_main, r) != 0) {
        pinnacle_rawcap_stop(&r->rc);
        return PINNACLE_ERR_NOT_READY;
    }
    /* the USB thread at the priority the hardware path's read loop gets (and, on Linux, no deep
     * CPU idle states): the FPGA's FIFO holds only a few ms at 27 MB/s */
    pin_thread_boost_t boost;
    pin_thread_boost(&boost);
    pin_logf(PIN_LOG_INFO, "rawsrc: read loop thread priority %s\n", pin_thread_boost_desc(&boost));
    st = pinnacle_rawcap_read_loop(&r->rc, 32, 256 * 1024, on_data, r, &r->halt);
    pin_thread_unboost(&boost);
    pthread_mutex_lock(&r->mu);
    r->done = 1;
    pthread_cond_signal(&r->cv);
    pthread_mutex_unlock(&r->mu);
    r->halt = 1;
    pthread_join(th, NULL);
    pinnacle_rawcap_stop(&r->rc);
    if (r->overflows)
        pin_logf(PIN_LOG_WARN, "rawsrc: %llu packets found no room (decoder too slow)\n",
                 (unsigned long long)r->overflows);
    return (r->cb_stop || (stop && *stop)) ? PINNACLE_OK : st;
}

void pin_rawsrc_set_opts(pin_rawsrc_t *r, const pin_rawsrc_opts_t *o)
{
    mcd_config_t dc = o->dec;
    dc.size = sizeof(dc);
    dc.standard = 0;
    dc.input = o->svideo ? 1 : 0;
    dc.y_phase = -1;
    r->lib->set_config(r->dec, &dc);
    if (!o->auto_gain && o->gain_db10 != r->gain_now) {
        if (pinnacle_rawcap_set_video_gain(&r->rc, 0, o->gain_db10) == PINNACLE_OK) {
            r->gain_now = o->gain_db10;
            r->lib->gain_changed(r->dec);
        }
    }
    if (o->audio_gain_db10 != r->audio_gain_now &&
        pinnacle_rawcap_set_audio_gain(&r->rc, o->audio_gain_db10) == PINNACLE_OK)
        r->audio_gain_now = o->audio_gain_db10;
    r->opts = *o;
}

void pin_rawsrc_get_status(pin_rawsrc_t *r, pin_rawsrc_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->dec.size = sizeof(out->dec);
    r->lib->get_status(r->dec, &out->dec);
    /* the decoder's gain feedback */
    if (r->opts.auto_gain && out->dec.gain_step_db10) {
        int g = r->gain_now + out->dec.gain_step_db10;
        g = g < -30 ? -30 : g > 60 ? 60 : g;
        if (g != r->gain_now && pinnacle_rawcap_set_video_gain(&r->rc, 0, g) == PINNACLE_OK) {
            pin_logf(PIN_LOG_DEBUG, "rawsrc: front-end gain %+.1f dB (sync tip %.1f, clipped %.4f / %.5f)\n",
                     g / 10.0, out->dec.sync_tip, out->dec.tip_clip, out->dec.white_clip);
            r->gain_now = g;
            r->lib->gain_changed(r->dec);
        }
    }
    out->gain_db10 = r->gain_now;
    out->fpga_dropped_pairs = r->parser.dropped_pairs;
    out->lost_packets = r->parser.lost_packets;
    pthread_mutex_lock(&r->mu);
    out->ring_overflows = r->overflows;
    pthread_mutex_unlock(&r->mu);
    out->frames = r->frames;
    out->audio_blocks = r->audio_blocks;
}
