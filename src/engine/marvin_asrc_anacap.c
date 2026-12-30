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

/* The analog source on our acap / araw images (marvin_asrc_anacap.h). */

#include "marvin_asrc_anacap.h"
#include "marvin_images.h"

#include "marvin_acapout.h"
#include "marvin_anacap_swdec.h"
#include "marvin_aplayout.h"
#include "marvin_devbuf.h"
#include "marvin_fpkt.h"
#include "marvin_keepup.h"
#include "marvin_rawsamples.h"
#include "marvin_swdec.h"

#include "../core/marvin_fs.h"
#include "../core/marvin_log.h"
#include "../core/marvin_usbring.h"
#include "../core/marvin_hw_fpkt.h"
#include "../core/marvin_hw_mode.h"
#include "fx2fw_proto.h"

#include <libusb-1.0/libusb.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

#define TICK_MS        20u      /* the session's tick and the poll of marvin_anacap */
#define STALL_END_MS   2000u    /* no video record for this long while live: the stream stopped */
#define NO_CLOCK_MS    2000u    /* records, but their sample index stands still for this long: no audio clock */
#define REG_CODER      0x2a     /* araw: the line coder */
#define REG_AC_STAT    0x30     /* b0 codec ready, b1 AC'97 busy, b2 BIT_CLK, b3 LLC */
#define REG_FIFO_SIZE  0x33     /* the record FIFO: b7, 512-byte units (marvin_devbuf_fifo_bytes) */
#define REG_CDC_MAX    0x34     /* the LLC-to-IFCLK FIFO's highest fill this stream, words (248 = full) */
#define CDC_POLL_MS    1000u    /* register 34 read this often while live (docs/reference/device-buffers.md) */

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void sleep_ms_(unsigned ms)
{
#if defined(_WIN32)
    Sleep(ms);
#else
    struct timespec ts = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

static void say(char *why, size_t cap, const char *fmt, const char *arg)
{
    if (why && cap)
        snprintf(why, cap, fmt, arg ? arg : "");
}

/* ------------------------------------------------------------------ the image choice (pure) */

int marvin_asrc_raw_standard(int standard)
{
    return standard == MARVIN_HW_STD_PAL || standard == MARVIN_HW_STD_NTSC || standard == MARVIN_HW_STD_NTSC_443 ||
           standard == MARVIN_HW_STD_PAL_60;
}

/* mcd_config_t.standard / mcd_status_t.standard */
static int mcd_std(marvin_hw_std_t std)
{
    return std == MARVIN_HW_STD_NTSC ? 1 : std == MARVIN_HW_STD_NTSC_443 ? 2 : std == MARVIN_HW_STD_PAL_60 ? 3 : 0;
}

static marvin_hw_std_t std_of_mcd(int std)
{
    return std == 1 ? MARVIN_HW_STD_NTSC : std == 2 ? MARVIN_HW_STD_NTSC_443 : std == 3 ? MARVIN_HW_STD_PAL_60
                                                                                      : MARVIN_HW_STD_PAL;
}

int marvin_asrc_use_raw(int software_chosen, int araw_offered, int decoder_loaded, int svideo, int standard, char *why,
                        size_t cap)
{
    (void)svideo;   /* S-Video and composite both decode */
    if (why && cap)
        why[0] = 0;
    if (!software_chosen)
        return 0;
    const char *r = !araw_offered ? "the raw capture image (araw) is not offered on this platform"
                    : !decoder_loaded ? "the software decoder library is not installed"
                    : !marvin_asrc_raw_standard(standard) ? "the software decoder does PAL (B/G/D/H/I), NTSC (M), NTSC 4.43 and PAL-60 only"
                    : NULL;
    if (r) {
        say(why, cap, "%s: the hardware decoder (acap) is used", r);
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ hardware: our firmware */

typedef struct {
    marvin_hw_bringup_t *bu;
    marvin_hw_fpkt_t fp;
    pthread_t th;
    int thread_running;
    volatile int stop;
    volatile int done;
    marvin_hw_status_t st;
    marvin_hw_fpkt_loop_cfg_t lc;
    marvin_hw_fpkt_loop_stats_t ls;
    marvin_asrc_data_fn data;
    void *cb;
} hwdev_t;

static int dev_stream_setup(void *u)
{
    hwdev_t *h = u;
    marvin_hw_device_t *dev = h->bu->dev;
    if (libusb_set_interface_alt_setting(dev->handle, MARVIN_HW_INTERFACE_NUM, MARVIN_HW_ALT_SETTING_CAPTURE) != 0)
        return -1;
    return marvin_hw_fx2fw_line(&h->bu->fw, FX2FW_LINE_FPGA_BLK, FX2FW_LEVEL_LOW, NULL) == MARVIN_HW_FX2FW_OK ? 0 : -1;
}

static int dev_reg_write(void *u, uint8_t reg, uint8_t v)
{
    hwdev_t *h = u;
    return marvin_hw_bringup_reg_write(h->bu, reg, &v, 1);
}

static int dev_reg_read(void *u, uint8_t reg, uint8_t *v, unsigned n)
{
    hwdev_t *h = u;
    return marvin_hw_bringup_reg_read(h->bu, reg, v, n);
}

static int dev_saa_write(void *u, uint8_t reg, uint8_t v)
{
    hwdev_t *h = u;
    uint8_t b[2] = { reg, v };
    int acked = 0;
    return marvin_hw_fx2fw_i2c_write(&h->bu->fw, 0x4a, b, 2, &acked) == MARVIN_HW_FX2FW_OK && acked == 2 ? 0 : -1;
}

static int dev_saa_read(void *u, uint8_t reg, uint8_t *v)
{
    hwdev_t *h = u;
    return marvin_hw_fx2fw_i2c_read(&h->bu->fw, 0x4a, &reg, 1, v, 1) == MARVIN_HW_FX2FW_OK ? 0 : -1;
}

static int dev_enc_write(void *u, uint8_t reg, uint8_t v)
{
    hwdev_t *h = u;
    uint8_t b[2] = { reg, v };
    int acked = 0;
    return marvin_hw_fx2fw_i2c_write(&h->bu->fw, 0x54, b, 2, &acked) == MARVIN_HW_FX2FW_OK && acked == 2 ? 0 : -1;
}

static int dev_line(void *u, unsigned line, int high)
{
    hwdev_t *h = u;
    return marvin_hw_fx2fw_line(&h->bu->fw, (uint8_t)line, high ? FX2FW_LEVEL_HIGH : FX2FW_LEVEL_LOW, NULL) ==
                   MARVIN_HW_FX2FW_OK ? 0 : -1;
}

static int dev_fifo_reset(void *u)
{
    hwdev_t *h = u;
    return marvin_hw_fx2fw_fifo_reset(&h->bu->fw) == MARVIN_HW_FX2FW_OK ? 0 : -1;
}

static int dev_audio(void *u, int on, unsigned *max)
{
    hwdev_t *h = u;
    marvin_hw_fx2fw_audio_t st;
    uint8_t arg = on == 1 ? FX2FW_AUDIO_ON : on == 0 ? FX2FW_AUDIO_OFF : FX2FW_AUDIO_STATUS;
    if (marvin_hw_fx2fw_audio(&h->bu->fw, arg, &st) != MARVIN_HW_FX2FW_OK)
        return -1;
    if (max)
        *max = st.max;
    return 0;
}

static int dev_reader_data(void *u, unsigned ep, const uint8_t *data, size_t len)
{
    hwdev_t *h = u;
    h->data(h->cb, ep, data, len);
    return 0;
}

static void *dev_reader_main(void *arg)
{
    hwdev_t *h = arg;
    h->st = marvin_hw_fpkt_read_loop(&h->fp, &h->lc, dev_reader_data, h, &h->stop, &h->ls);
    if (h->st != MARVIN_HW_OK && !h->stop)
        marvin_logf(MARVIN_LOG_WARN, "analog: the USB reader stopped (%s)\n", marvin_hw_strerror(h->st));
    h->done = 1;
    return NULL;
}

static int dev_reader_start(void *u, unsigned transfers, unsigned bytes, int direct, marvin_asrc_data_fn data, void *cb)
{
    hwdev_t *h = u;
    memset(&h->lc, 0, sizeof(h->lc));
    memset(&h->ls, 0, sizeof(h->ls));
    h->lc.transfers = transfers;
    h->lc.transfer_bytes = (bytes + 511u) / 512u * 512u;
    if (direct) {
        /* the video on EP 0x82 alone: both endpoints' reads there (the same time). EP 0x86: 400 USB packets
         * of audio a second, one read each (no wait for a big read to fill), 0.3 s of them */
        h->lc.transfers = transfers * 2;
        h->lc.ep6_transfers = 128;
        h->lc.ep6_transfer_bytes = 512;
    } else {
        marvin_hw_usbq_t q;
        marvin_hw_mode_usbq(h->bu->mode == MARVIN_HW_MODE_ARAW ? MARVIN_HW_MODE_ARAW : MARVIN_HW_MODE_ACAP,
                            marvin_hw_platform_build(), 0, 0, &q);
        h->lc.audio_transfers = q.audio_transfers;
    }
    h->fp.dev = h->bu->dev;
    h->fp.magic = h->bu->ident[0];
    h->fp.design = h->bu->ident[1];
    h->fp.version = h->bu->ident[2];
    h->fp.revision = h->bu->ident[3];
    h->data = data;
    h->cb = cb;
    h->stop = 0;
    h->done = 0;
    h->st = MARVIN_HW_OK;
    if (pthread_create(&h->th, NULL, dev_reader_main, h) != 0)
        return -1;
    h->thread_running = 1;
    return 0;
}

static void dev_reader_stop(void *u)
{
    hwdev_t *h = u;
    if (!h->thread_running)
        return;
    h->stop = 1;
    /* the read loop returns within ~2 s of the stop even with stuck transfers */
    pthread_join(h->th, NULL);
    h->thread_running = 0;
    marvin_logf(MARVIN_LOG_INFO, "analog: USB reads of %u B, queued at the start: EP 0x82 %u, EP 0x86 %u, EP 0x81 %u; "
                "longest with none queued: %u / %u / %u ms; transfers %llu / %llu, bytes %llu / %llu\n",
                h->lc.transfer_bytes, h->ls.queued_at_start[0], h->ls.queued_at_start[1], h->ls.queued_at_start[2],
                h->ls.max_queue_empty_ms[0], h->ls.max_queue_empty_ms[1], h->ls.max_queue_empty_ms[2],
                (unsigned long long)h->ls.transfers[0],
                (unsigned long long)h->ls.transfers[1], (unsigned long long)h->ls.bytes[0],
                (unsigned long long)h->ls.bytes[1]);
    char th[700];
    marvin_logf(MARVIN_LOG_INFO, "analog: %s\n", marvin_hw_fpkt_loop_summary(&h->ls, th, sizeof(th)));
}

static int dev_reader_state(void *u)
{
    hwdev_t *h = u;
    return h->thread_running && h->done ? -1 : 0;
}

static void dev_sleep(void *u, unsigned ms)
{
    (void)u;
    sleep_ms_(ms);
}

static void dev_free(void *u)
{
    hwdev_t *h = u;
    dev_reader_stop(h);
    if (h->bu && h->bu->open)
        marvin_hw_bringup_quiesce(h->bu);
    free(h);
}

int marvin_asrc_hw_device(marvin_hw_bringup_t *bu, marvin_asrc_hw_t *hw, char *why, size_t cap)
{
    memset(hw, 0, sizeof(*hw));
    if (!bu || !bu->open || !bu->dev || !bu->dev->handle) {
        say(why, cap, "no device%s", NULL);
        return -1;
    }
    hwdev_t *h = calloc(1, sizeof(*h));
    if (!h) {
        say(why, cap, "out of memory%s", NULL);
        return -1;
    }
    h->bu = bu;
    hw->user = h;
    hw->stream_setup = dev_stream_setup;
    hw->reg_write = dev_reg_write;
    hw->reg_read = dev_reg_read;
    hw->saa_write = dev_saa_write;
    hw->saa_read = dev_saa_read;
    if (bu->dev->model && bu->dev->model->analog_out)
        hw->enc_write = dev_enc_write;
    hw->line = dev_line;
    hw->fifo_reset = dev_fifo_reset;
    if (marvin_hw_fx2fw_has_audio(&bu->fw))
        hw->audio = dev_audio;
    hw->reader_start = dev_reader_start;
    hw->reader_stop = dev_reader_stop;
    hw->reader_state = dev_reader_state;
    hw->sleep_ms = dev_sleep;
    hw->free = dev_free;
    return 0;
}

/* ------------------------------------------------------------------ hardware: a replayed dump */

typedef struct {
    char path[1024];
    uint8_t regs[256];
    pthread_t th;
    int thread_running;
    volatile int stop;
    volatile int state;            /* 0 running, 1 end of the dump */
    marvin_asrc_data_fn data;
    void *cb;
} hwrep_t;

/* the endpoint byte of a dump's transfer: 0 = EP 0x82, 1 = 0x86, MARVIN_AJOIN_EP_AUDIO = 0x81, -1 none */
static int dump_ep(uint8_t b)
{
    return b == 0x82 ? 0 : b == 0x86 ? 1 : b == 0x81 ? (int)MARVIN_AJOIN_EP_AUDIO : -1;
}

/* design of the first good video packet, 0: no analog dump; *old: of a format version no longer read */
static int dump_scan(const char *path, int *old)
{
    *old = 0;
    FILE *f = marvin_fs_fopen(path, "rb");
    if (!f)
        return 0;
    uint8_t h[8];
    int design = 0;
    unsigned transfers = 0;
    static uint8_t buf[64 * 1024];
    while (!design && transfers < 64 && fread(h, 1, 8, f) == 8) {
        uint32_t len = h[4] | h[5] << 8 | h[6] << 16 | (uint32_t)h[7] << 24;
        if (dump_ep(h[0]) < 0 || h[1] || h[2] || h[3] || len > (64u << 20))
            break;
        transfers += h[0] != 0x81;
        size_t k = len < sizeof(buf) ? len : sizeof(buf);
        if (fread(buf, 1, k, f) != k)
            break;
        for (size_t o = 0; o + MARVIN_FPKT_SIZE <= k && !design; o += MARVIN_FPKT_SIZE) {
            marvin_fpkt_header_t ph;
            int r = marvin_fpkt_parse_header(buf + o, 0, &ph);
            *old = r == MARVIN_FPKT_BAD_VERSION;
            if ((r == MARVIN_FPKT_OK || *old) &&
                (ph.design == MARVIN_FPKT_DESIGN_ACAP || ph.design == MARVIN_FPKT_DESIGN_ARAW))
                design = (int)ph.design;
        }
        if (len > k && fseek(f, (long)(len - k), SEEK_CUR) != 0)
            break;
    }
    fclose(f);
    return design;
}

int marvin_asrc_dump_design(const char *path)
{
    int old;
    return path ? dump_scan(path, &old) : 0;
}

static int rep_stream_setup(void *u) { (void)u; return 0; }

static int rep_reg_write(void *u, uint8_t reg, uint8_t v)
{
    hwrep_t *h = u;
    h->regs[reg] = v;
    return 0;
}

static int rep_reg_read(void *u, uint8_t reg, uint8_t *v, unsigned n)
{
    hwrep_t *h = u;
    for (unsigned i = 0; i < n; i++)
        v[i] = h->regs[(uint8_t)(reg + i)];
    return 0;
}

static int rep_saa_write(void *u, uint8_t reg, uint8_t v) { (void)u; (void)reg; (void)v; return 0; }
static int rep_saa_read(void *u, uint8_t reg, uint8_t *v) { (void)u; (void)reg; *v = 0; return 0; }
static int rep_line(void *u, unsigned line, int high) { (void)u; (void)line; (void)high; return 0; }
static int rep_fifo_reset(void *u) { (void)u; return 0; }

static void *rep_main(void *arg)
{
    hwrep_t *h = arg;
    FILE *f = marvin_fs_fopen(h->path, "rb");
    uint8_t hd[8];
    uint8_t *buf = NULL;
    size_t cap = 0;
    while (f && !h->stop && fread(hd, 1, 8, f) == 8) {
        uint32_t len = hd[4] | hd[5] << 8 | hd[6] << 16 | (uint32_t)hd[7] << 24;
        int ep = dump_ep(hd[0]);
        if (ep < 0 || len > (64u << 20))
            break;
        if (len > cap) {
            uint8_t *nb = realloc(buf, len);
            if (!nb)
                break;
            buf = nb;
            cap = len;
        }
        if (fread(buf, 1, len, f) != len)
            break;
        h->data(h->cb, (unsigned)ep, buf, len);   /* blocks while the ring is full (replay) */
    }
    if (f)
        fclose(f);
    free(buf);
    h->state = 1;
    return NULL;
}

static int rep_reader_start(void *u, unsigned transfers, unsigned bytes, int direct, marvin_asrc_data_fn data, void *cb)
{
    hwrep_t *h = u;
    (void)direct;
    (void)transfers;
    (void)bytes;
    h->data = data;
    h->cb = cb;
    h->stop = 0;
    h->state = 0;
    if (pthread_create(&h->th, NULL, rep_main, h) != 0)
        return -1;
    h->thread_running = 1;
    return 0;
}

static void rep_reader_stop(void *u)
{
    hwrep_t *h = u;
    if (!h->thread_running)
        return;
    h->stop = 1;
    pthread_join(h->th, NULL);
    h->thread_running = 0;
}

static int rep_reader_state(void *u)
{
    hwrep_t *h = u;
    return h->state;
}

static void rep_free(void *u)
{
    rep_reader_stop(u);
    free(u);
}

int marvin_asrc_hw_replay(const char *path, marvin_asrc_hw_t *hw, char *why, size_t cap)
{
    memset(hw, 0, sizeof(*hw));
    int old = 0, design = path ? dump_scan(path, &old) : 0;
    if (!design) {
        say(why, cap, "%s is no analog capture dump (MarvinFpgaTool fw-acap-capture --raw)", path);
        return -1;
    }
    if (old) {
        say(why, cap, "%s was recorded by another version of MarvinCapture, whose format this one does not read: "
            "record it again (MarvinFpgaTool fw-acap-capture --raw)", path);
        return -1;
    }
    hwrep_t *h = calloc(1, sizeof(*h));
    if (!h) {
        say(why, cap, "out of memory%s", NULL);
        return -1;
    }
    snprintf(h->path, sizeof(h->path), "%s", path);
    /* the identity registers as the image would answer */
    h->regs[0] = MARVIN_FPKT_MAGIC;
    h->regs[1] = (uint8_t)design;
    h->regs[2] = MARVIN_FPKT_VERSION_ANALOG;
    h->regs[REG_AC_STAT] = 0x0d;   /* codec ready, BIT_CLK and LLC running, AC'97 idle */
    hw->user = h;
    hw->stream_setup = rep_stream_setup;
    hw->reg_write = rep_reg_write;
    hw->reg_read = rep_reg_read;
    hw->saa_write = rep_saa_write;
    hw->saa_read = rep_saa_read;
    hw->line = rep_line;
    hw->fifo_reset = rep_fifo_reset;
    hw->reader_start = rep_reader_start;
    hw->reader_stop = rep_reader_stop;
    hw->reader_state = rep_reader_state;
    hw->sleep_ms = dev_sleep;
    hw->free = rep_free;
    hw->replay = 1;
    hw->no_status = 1;
    return 0;
}

/* ------------------------------------------------------------------ the source */


typedef struct {
    marvin_asrc_hw_t hw;
    int raw;                       /* araw */
    int bff;                       /* frames start with the bottom field */
    marvin_hw_analog_config_t cfg;
    int gain_db10;                 /* line-in */
    unsigned transfers, transfer_bytes;
    marvin_anacap_policy_t policy;
    unsigned rawdec_threads;
    /* araw: the software decoder */
    const marvin_swdec_t *swdec;
    mcd_config_t mcd;
    int sw_auto_gain;
    marvin_anacap_swdec_t sd;
    int sd_open;
    int sd_std;                    /* what it decodes now (mcd_status_t.standard), -1 = no picture yet */
    marvin_rawsamples_t *raw_samples;  /* --write-raw-samples (the session's), NULL = none */
    /* hardware state */
    uint8_t r20;                   /* register 20 as the image registers left it (gate closed) */
    int codec_ok;
    int loop_through;              /* the encoder shows the input (acap, a unit with one) */
    uint8_t coder_id;              /* register 3e */
    int direct;                    /* the audio route: 1 EP 0x86 (register 05 b4), 0 the CPU route (EP 0x81) */
    int audio_on;                  /* the CPU route's AUDIO op is on */
    unsigned fifo_bytes;           /* the record FIFO's size (register 33) */
    unsigned audio_ring_max;       /* the FX2's audio ring: most packets held in this run */
    uint8_t r3d;                   /* register 3d: b5 the coder codes one-lane (composite) records */
    /* the run */
    marvin_usbring_t *ring;        /* the reader thread -> the run thread (core, marvin_usbring.h) */
    marvin_anacap_t *ac;
    const marvin_asrc_sink_t *sink;
    marvin_asrc_stats_t *stats;
    int cb_stop;
    uint8_t *frame;                /* the slot's picture as YUYV */
    size_t frame_cap;
    uint32_t out_index;            /* frames delivered since open */
    int have_fresh;                /* a fresh frame was delivered (repeats show it) */
    int last_novideo;              /* the last slot saw a sync loss */
    uint64_t audio_delivered;      /* samples in slots this run (replay pacing) */
    /* keeping up (marvin_keepup.h; the run thread; live only) */
    marvin_keepup_t ku;
    uint64_t taken_t;              /* arrival time of the record taken last (0 none yet) */
    int drained;                   /* the ring was found empty since the last tick */
    int ku_logged;                 /* the state last logged */
    marvin_asrc_hostbuf_t hb;      /* for any thread (cmu) */
    int live_gain, live_gain_valid; /* the automatic video gain now, dB * 10 (cmu; counters_update) */
    int sd_peak_now, sd_peak_recent;       /* the decoder's last levels (run thread; swdec_poll) */
    int live_peak_now, live_peak_recent;   /* the same for other threads (cmu; counters_update) */
    int cdc_max;                   /* register 34 at the last poll, -1 not read this stream (cmu) */
    unsigned hdl_rev;              /* the running image's HDL revision (register 03; 0 replay) */
    /* counters for any thread */
    pthread_mutex_t cmu;
    marvin_anacap_stats_t counters;
    int have_counters;
    char swhy[256];
} src_t;

static int (*g_hw_factory)(const marvin_asrc_open_t *o, marvin_asrc_hw_t *hw, char *why, size_t cap);

void marvin_asrc_anacap_set_hw_factory(int (*make)(const marvin_asrc_open_t *o, marvin_asrc_hw_t *hw, char *why, size_t cap))
{
    g_hw_factory = make;
}

/* The stream's clock (marvin_asrc_hw_t.now_ms): the monotonic one unless the hardware has its own. */
static uint64_t src_now(const src_t *c)
{
    return c->hw.now_ms ? c->hw.now_ms(c->hw.user) : mono_ms();
}

/* the reader's data callback: on the USB thread, so only the copy into the ring (never waits there;
 * a replay ring waits for room, its reader is no USB thread) */
static void ring_put(void *user, unsigned ep, const uint8_t *data, size_t len)
{
    src_t *c = user;
    marvin_usbring_put(c->ring, ep, data, len, src_now(c));
}

static int wr(src_t *c, uint8_t reg, uint8_t v)
{
    if (c->hw.reg_write(c->hw.user, reg, v) != 0) {
        marvin_logf(MARVIN_LOG_WARN, "analog: image register %02x = %02x: I2C write failed\n", reg, v);
        return -1;
    }
    return 0;
}

static int saa(src_t *c, uint8_t reg, uint8_t v)
{
    if (c->hw.saa_write(c->hw.user, reg, v) != 0) {
        marvin_logf(MARVIN_LOG_WARN, "analog: SAA7113 register %02x = %02x: not acknowledged\n", reg, v);
        return -1;
    }
    return 0;
}

/* AC'97 register write through 2c-2f, then wait for 30 b1 (busy) to clear */
static int ac97(src_t *c, uint8_t reg, uint16_t val)
{
    if (wr(c, 0x2c, reg) || wr(c, 0x2d, (uint8_t)val) || wr(c, 0x2e, (uint8_t)(val >> 8)) || wr(c, 0x2f, 0x01))
        return -1;
    for (int i = 0; i < 20; i++) {
        uint8_t s = 0;
        if (c->hw.reg_read(c->hw.user, REG_AC_STAT, &s, 1) != 0)
            return -1;
        if (!(s & 0x02))
            return 0;
        c->hw.sleep_ms(c->hw.user, 1);
    }
    marvin_logf(MARVIN_LOG_WARN, "analog: AC'97 write %02x = %04x: still busy\n", reg, val);
    return -1;
}

/* the picture the decoder gets: araw runs the SAA7113 in ADC bypass with a fixed front-end gain
 * (the AGC clipped the sync tips at 0 there and ramped after every start: docs/reference/fpga-acap.md#host-capture-sequence) */
static marvin_hw_analog_config_t eff_cfg(const src_t *c)
{
    marvin_hw_analog_config_t a = c->cfg;
    if (c->raw) {
        a.picture.video_agc = 0;   /* the gain: video_gain (src_open: -3 dB to start with) */
        a.picture.luma_delay = 0;  /* the software decoder shifts the chroma itself */
    }
    return a;
}

static int saa_setup(src_t *c, int reset)
{
    if (reset) {
        if (c->hw.line(c->hw.user, MARVIN_ASRC_LINE_SAA_CE, 0) != 0)
            return -1;
        c->hw.sleep_ms(c->hw.user, 5);
        if (c->hw.line(c->hw.user, MARVIN_ASRC_LINE_SAA_CE, 1) != 0)
            return -1;
        c->hw.sleep_ms(c->hw.user, 60);
    }
    marvin_hw_analog_config_t a = eff_cfg(c);
    uint8_t regs[MARVIN_HW_SAA7113_SETUP_MAX][2];
    size_t nr = marvin_hw_analog_decoder_regs(&a, regs, MARVIN_HW_SAA7113_SETUP_MAX);
    for (size_t i = 0; i < nr; i++)
        if (saa(c, regs[i][0], regs[i][1]))
            return -1;
    if (c->raw && (saa(c, 0x11, (uint8_t)(marvin_hw_saa7113_reg(&a, 0x11) | 0x0a)) || saa(c, 0x13, 0x00)))
        return -1;
    return 0;
}

/* The video encoder: loop-through resets it and sets it up for the standard (aplay's set-up: subordinate
 * mode 0 on the EAV / SAV codes of the decoder's BT.656, both outputs on; the TR0 toggle takes the
 * timing); otherwise it is held in reset (outputs dark). Nothing without one. */
static int enc_setup(src_t *c)
{
    if (!c->hw.enc_write)
        return 0;
    if (c->hw.line(c->hw.user, MARVIN_ASRC_LINE_ENC_RST, 0) != 0)
        return -1;
    if (!c->loop_through)
        return 0;
    c->hw.sleep_ms(c->hw.user, 10);
    if (c->hw.line(c->hw.user, MARVIN_ASRC_LINE_ENC_RST, 1) != 0)
        return -1;
    c->hw.sleep_ms(c->hw.user, 50);
    uint8_t adv[16][2];
    size_t na = marvin_aplayout_adv_regs(marvin_hw_std_is_60hz(c->cfg.standard), adv, 16);
    for (size_t i = 0; i < na; i++)
        if (c->hw.enc_write(c->hw.user, adv[i][0], adv[i][1]) != 0)
            return -1;
    return c->hw.enc_write(c->hw.user, 0x07, 0x88) != 0 || c->hw.enc_write(c->hw.user, 0x07, 0x08) != 0 ? -1 : 0;
}

/* the image registers (streams off), the AC-link gate opened again when the codec runs */
static int image_setup(src_t *c)
{
    marvin_acapout_mode_t m;
    memset(&m, 0, sizeof(m));
    m.raw = c->raw;
    m.ntsc = marvin_hw_std_is_60hz(c->cfg.standard);
    m.decimate = c->raw && c->cfg.input != MARVIN_HW_INPUT_SVIDEO;
    uint8_t ir[MARVIN_ACAPOUT_REGS_MAX][2];
    size_t ni = marvin_acapout_image_regs(&m, ir, MARVIN_ACAPOUT_REGS_MAX);
    for (size_t i = 0; i < ni; i++)
        if (wr(c, ir[i][0], ir[i][1]))
            return -1;
    c->r20 = ni ? ir[0][1] : 0;
    if (c->codec_ok && wr(c, 0x20, (uint8_t)(c->r20 | MARVIN_ACAPOUT_R20_ACLINK)))
        return -1;
    return 0;
}

static uint16_t line_in_reg(int db10)
{
    /* AC'97 Line In Volume (0x10): 5 bits per channel, +12 dB (0) .. -34.5 dB (31) in 1.5 dB */
    int g = (120 - db10) / 15;
    if (g < 0) g = 0;
    if (g > 31) g = 31;
    return (uint16_t)(g << 8 | g);
}

static int codec_setup(src_t *c)
{
    uint8_t r30 = 0;
    marvin_acapout_codec_t cs;
    marvin_acapout_codec_init(&cs);
    for (;;) {
        marvin_acapout_codec_step_t st = cs.step;
        if (st == MARVIN_ACAPOUT_CODEC_DONE || st == MARVIN_ACAPOUT_CODEC_FAIL)
            break;
        unsigned poll = 0;
        if (st == MARVIN_ACAPOUT_CODEC_RESET) {
            if (wr(c, 0x20, c->r20) || c->hw.line(c->hw.user, MARVIN_ASRC_LINE_CODEC_RST, 0) != 0)
                return -1;
            c->hw.sleep_ms(c->hw.user, 5);
            if (c->hw.line(c->hw.user, MARVIN_ASRC_LINE_CODEC_RST, 1) != 0)
                return -1;
        } else if (st == MARVIN_ACAPOUT_CODEC_OPEN) {
            if (wr(c, 0x20, (uint8_t)(c->r20 | MARVIN_ACAPOUT_R20_ACLINK)))
                return -1;
        } else if (st != MARVIN_ACAPOUT_CODEC_CHECK) {
            poll = 10;
            c->hw.sleep_ms(c->hw.user, poll);
        }
        if (c->hw.reg_read(c->hw.user, REG_AC_STAT, &r30, 1) != 0)
            return -1;
        marvin_acapout_codec_next(&cs, r30, poll);
    }
    c->codec_ok = cs.step == MARVIN_ACAPOUT_CODEC_DONE;
    marvin_logf(c->codec_ok ? MARVIN_LOG_DEBUG : MARVIN_LOG_WARN, "analog: register 30 = %02x: codec %s (%s)\n", r30,
                c->codec_ok ? "ready" : "NOT READY: no audio",
                !c->codec_ok ? "bring-up failed" : cs.skipped_reset ? "it was running: no reset" :
                cs.resets > 1 ? "two resets" : "after a reset");
    if (!c->codec_ok)
        return 0;   /* goes on: with BIT_CLK running the samples (and so the frames' slots) are counted, silent;
                     * without it nothing comes out, and the run says so (NO_CLOCK_MS) */
    for (unsigned i = 0; i < marvin_acapout_ac97_init_n; i++)
        if (ac97(c, (uint8_t)marvin_acapout_ac97_init[i][0], marvin_acapout_ac97_init[i][1]))
            return -1;
    return ac97(c, 0x10, line_in_reg(c->gain_db10));
}

static void sd_close(src_t *c)
{
    if (c->sd_open)
        marvin_anacap_swdec_close(&c->sd);
    c->sd_open = 0;
}

static void src_free(src_t *c)
{
    if (!c)
        return;
    sd_close(c);
    if (c->hw.free)
        c->hw.free(c->hw.user);
    marvin_usbring_free(c->ring);
    free(c->frame);
    pthread_mutex_destroy(&c->cmu);
    free(c);
}

static marvin_hw_status_t src_open(void **ctx, const marvin_asrc_open_t *o, char *why, size_t cap)
{
    *ctx = NULL;
    if (why && cap)
        why[0] = 0;
    src_t *c = calloc(1, sizeof(*c));
    if (!c)
        return MARVIN_HW_ERR_NOT_READY;
    pthread_mutex_init(&c->cmu, NULL);
    c->cdc_max = -1;
    c->raw = o->raw != 0;
    c->bff = o->bff != 0;
    c->cfg = *o->cfg;
    c->policy = o->policy;
    c->rawdec_threads = o->rawdec_threads;
    c->swdec = o->swdec;
    c->sw_auto_gain = o->swdec_auto_gain;
    c->raw_samples = o->raw_samples;
    if (o->swdec_cfg)
        memcpy(&c->mcd, o->swdec_cfg, sizeof(c->mcd));
    if (c->raw && c->sw_auto_gain)
        c->cfg.picture.video_gain = MARVIN_ACAPOUT_BYPASS_GAIN_DB10;  /* the decoder steers it from there */
    /* the queue: the session's (session_usbq), else the core's policy */
    marvin_hw_usbq_t q;
    marvin_hw_mode_usbq(c->raw ? MARVIN_HW_MODE_ARAW : MARVIN_HW_MODE_ACAP, marvin_hw_platform_build(),
                        o->usb_transfer_bytes, 0, &q);
    c->transfers = o->usb_transfers ? o->usb_transfers : q.transfers;
    c->transfer_bytes = o->usb_transfer_bytes ? o->usb_transfer_bytes : q.transfer_bytes;
    int rc;
    if (g_hw_factory)
        rc = g_hw_factory(o, &c->hw, why, cap);
    else if (o->bu)
        rc = marvin_asrc_hw_device(o->bu, &c->hw, why, cap);
    else
        rc = marvin_asrc_hw_replay(o->replay_path, &c->hw, why, cap);
    if (rc != 0) {
        src_free(c);
        return MARVIN_HW_ERR_NOT_READY;
    }
    /* the ring: a host stall of MARVIN_KEEPUP_STALL_S at the stream's highest rate (marvin_keepup.h:
     * araw ~87 MB, acap ~65 MB), at least twice the queued reads and 8 MB; phones 8 MB (at most
     * 16 MB in all, usbfs and this together; no araw there) */
    size_t qbytes = (size_t)c->transfers * c->transfer_bytes * 2;
    size_t rmin = qbytes * 2 < (8u << 20) ? (8u << 20) : qbytes * 2;
    int phone = marvin_hw_platform_build() == MARVIN_HW_PLATFORM_PHONE;
    size_t rcap = o->ring_bytes ? o->ring_bytes
                  : phone ? (rmin < (8u << 20) ? rmin : (8u << 20)) : marvin_keepup_ring_bytes(c->raw, rmin, 0);
    c->ring = marvin_usbring_new(rcap, c->hw.replay);
    if (!c->ring) {
        src_free(c);
        return MARVIN_HW_ERR_NOT_READY;
    }
    if (c->raw && (!c->swdec || !o->swdec_cfg)) {
        say(why, cap, "the raw capture (araw) needs the software decoder library%s", NULL);
        src_free(c);
        return MARVIN_HW_ERR_NOT_READY;
    }

    /* the streaming set-up and the image's identity */
    uint8_t id[4] = { 0 };
    if (c->hw.stream_setup(c->hw.user) != 0) {
        say(why, cap, "the unit refused its capture setting (SET_INTERFACE 3 / PA3)%s", NULL);
        src_free(c);
        return MARVIN_HW_ERR_USB_TRANSFER;
    }
    unsigned want = c->raw ? MARVIN_FPKT_DESIGN_ARAW : MARVIN_FPKT_DESIGN_ACAP;
    int id_ok = c->hw.reg_read(c->hw.user, 0x00, id, 4) == 0;
    char m[200];
    if (marvin_image_running_check(-1, id_ok, id, want, m, sizeof(m)) != MARVIN_RUNNING_OK) {
        say(why, cap, "the analog capture cannot start: %s", m);
        src_free(c);
        return MARVIN_HW_ERR_USB_TRANSFER;
    }
    if (id[2] != MARVIN_FPKT_VERSION_ANALOG) {
        snprintf(m, sizeof(m), "format version %u, this version of MarvinCapture reads %u", id[2], MARVIN_FPKT_VERSION_ANALOG);
        say(why, cap, "the analog capture cannot start: the FPGA image that runs sends %s: they do not belong "
            "together, reinstall MarvinCapture", m);
        src_free(c);
        return MARVIN_HW_ERR_USB_TRANSFER;
    }
    c->hdl_rev = c->hw.replay ? 0 : id[3];
    c->hw.reg_read(c->hw.user, 0x3e, &c->coder_id, 1);
    uint8_t r33 = 0;
    c->hw.reg_read(c->hw.user, REG_FIFO_SIZE, &r33, 1);
    c->fifo_bytes = marvin_devbuf_fifo_bytes(r33);
    const char *env = getenv("MARVIN_AUDIO_DIRECT");  /* developer switch */
    c->direct = !c->hw.audio || o->audio_direct || (env && !strcmp(env, "1"));
    c->loop_through = o->loop_through && !c->raw && c->hw.enc_write;
    c->hw.reg_read(c->hw.user, 0x3d, &c->r3d, 1);
    if (wr(c, MARVIN_FPKT_REG_CTRL, 0) || saa_setup(c, 1) || image_setup(c) || codec_setup(c)) {
        say(why, cap, "the analog set-up failed (I2C)%s", NULL);
        src_free(c);
        return MARVIN_HW_ERR_USB_TRANSFER;
    }
    if (enc_setup(c) != 0) {   /* the capture still runs: only the video outputs stay dark */
        marvin_logf(MARVIN_LOG_WARN, "analog: the video encoder did not take its set-up: no loop-through\n");
        c->loop_through = 0;
    }
    marvin_logf(MARVIN_LOG_INFO, "analog: %s image (design %u, HDL revision %u), %s, %s%s; audio %s; USB %u x %u B per endpoint\n",
                c->raw ? "araw" : "acap", id[1], id[3], c->cfg.input == MARVIN_HW_INPUT_SVIDEO ? "S-Video" : "composite",
                marvin_hw_std_name(c->cfg.standard), c->hw.replay ? ", replay" : "",
                c->hw.replay ? "from the dump" : c->direct ? "on EP 0x86 (direct)" : "through the FX2 (EP 0x81)",
                c->transfers, c->transfer_bytes);
    if (c->hw.enc_write)
        marvin_logf(MARVIN_LOG_INFO, "analog: video out %s\n", c->loop_through ? "shows the input (loop-through)" : "off");
    *ctx = c;
    return MARVIN_HW_OK;
}

static marvin_hw_status_t src_set_input(void *ctx, marvin_hw_input_t input)
{
    src_t *c = ctx;
    c->cfg.input = input;
    /* araw: S-Video <-> composite changes the record format (image_setup: decimated for
     * composite) and the decoder, which the next run makes for the input (run_new) */
    return saa_setup(c, 0) == 0 && image_setup(c) == 0 ? MARVIN_HW_OK : MARVIN_HW_ERR_USB_TRANSFER;
}

static marvin_hw_status_t src_set_standard(void *ctx, marvin_hw_std_t std)
{
    src_t *c = ctx;
    c->cfg.standard = std;
    /* araw: the next run makes the decoder for the standard (run_new); one it does not do is
     * refused (the session brings the source up again with acap) */
    if (c->raw && !marvin_asrc_raw_standard(std))
        return MARVIN_HW_ERR_NOT_READY;
    if (saa_setup(c, 0) != 0 || image_setup(c) != 0)
        return MARVIN_HW_ERR_USB_TRANSFER;
    if (c->loop_through && enc_setup(c) != 0)
        marvin_logf(MARVIN_LOG_WARN, "analog: the video encoder did not take the new standard\n");
    return MARVIN_HW_OK;
}

static marvin_hw_status_t src_set_colour_standard(void *ctx, marvin_hw_std_t std)
{
    src_t *c = ctx;
    if (c->raw || marvin_hw_std_is_60hz(std) != marvin_hw_std_is_60hz(c->cfg.standard))
        return MARVIN_HW_ERR_NOT_READY;
    c->cfg.standard = std;
    /* what depends on the colour system: 0e / 0f chroma, 0a / 0b levels */
    static const uint8_t regs[] = { 0x0a, 0x0b, 0x0e, 0x0f };
    marvin_hw_analog_config_t a = eff_cfg(c);
    for (size_t i = 0; i < sizeof(regs); i++)
        if (saa(c, regs[i], marvin_hw_saa7113_reg(&a, regs[i])))
            return MARVIN_HW_ERR_USB_TRANSFER;
    return MARVIN_HW_OK;
}

/* the registers a picture control touches (marvin_hw_analog.h: 03-05 gain, 08 sync, 09-11) */
static marvin_hw_status_t saa_picture(src_t *c)
{
    static const uint8_t regs[] = { 0x03, 0x04, 0x05, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11 };
    marvin_hw_analog_config_t a = eff_cfg(c);
    for (size_t i = 0; i < sizeof(regs); i++) {
        uint8_t v = marvin_hw_saa7113_reg(&a, regs[i]);
        if (regs[i] == 0x11 && c->raw)
            v |= 0x0a;
        if (saa(c, regs[i], v))
            return MARVIN_HW_ERR_USB_TRANSFER;
    }
    return MARVIN_HW_OK;
}

static marvin_hw_status_t src_set_picture(void *ctx, const marvin_hw_picture_t *p)
{
    src_t *c = ctx;
    int gain = c->cfg.picture.video_gain;
    c->cfg.picture = *p;
    if (c->raw && c->sw_auto_gain)
        c->cfg.picture.video_gain = gain;   /* the decoder steers it */
    if (c->raw && c->sd_open) {
        /* the software decoder's picture options follow the controls (contrast 64 = 1, ...) */
        c->mcd.contrast = (float)p->contrast / 64.0f;
        c->mcd.saturation = (float)p->saturation / 64.0f;
        c->mcd.brightness = (float)(p->brightness - 128);
        c->swdec->set_config(c->sd.d, &c->mcd);
    }
    return saa_picture(c);
}

static marvin_hw_status_t src_set_swdec(void *ctx, const void *swdec_cfg, int auto_gain)
{
    src_t *c = ctx;
    const mcd_config_t *m = swdec_cfg;
    if (!m)
        return MARVIN_HW_OK;
    c->sw_auto_gain = auto_gain != 0;
    c->mcd.chroma_delay = m->chroma_delay;
    c->mcd.h_offset = m->h_offset;
    c->mcd.flags = (m->flags & ~MCD_FULL_FRAME) | (c->mcd.flags & MCD_FULL_FRAME);   /* the frame size: as opened */
    if (c->raw && c->sd_open)
        c->swdec->set_config(c->sd.d, &c->mcd);
    return MARVIN_HW_OK;
}

static marvin_hw_status_t src_set_fixed_field_rate(void *ctx, int fixed)
{
    src_t *c = ctx;
    c->cfg.fixed_field_rate = fixed != 0;
    marvin_hw_analog_config_t a = eff_cfg(c);
    return saa(c, 0x08, marvin_hw_saa7113_reg(&a, 0x08)) == 0 ? MARVIN_HW_OK : MARVIN_HW_ERR_USB_TRANSFER;
}

static marvin_hw_status_t src_set_audio_gain(void *ctx, int32_t db10)
{
    src_t *c = ctx;
    c->gain_db10 = db10;
    if (!c->codec_ok)
        return MARVIN_HW_OK;
    return ac97(c, 0x10, line_in_reg(db10)) == 0 ? MARVIN_HW_OK : MARVIN_HW_ERR_USB_TRANSFER;
}

static marvin_hw_status_t src_get_status(void *ctx, marvin_hw_analog_status_t *st)
{
    src_t *c = ctx;
    memset(st, 0, sizeof(*st));
    if (c->hw.no_status) {
        /* a replay: what the stream says (a sync loss = no signal), at the chosen standard */
        st->locked = !c->last_novideo;
        st->is_60hz = marvin_hw_std_is_60hz(c->cfg.standard);
        st->interlaced = 1;
        st->colour = st->locked;
        st->sw_std = c->raw && c->sd_open && c->sd_std >= 0 ? (int)std_of_mcd(c->sd_std) : -1;
        st->raw = (uint8_t)(0x81 | (st->locked ? 0 : 0x40) | (st->is_60hz ? 0x20 : 0));
        return MARVIN_HW_OK;
    }
    uint8_t r = 0;
    if (c->hw.saa_read(c->hw.user, 0x1f, &r) != 0)
        return MARVIN_HW_ERR_USB_TRANSFER;
    /* SAA7113 0x1f: b7 INTL, b6 HLVLN (not locked), b5 FIDT (60 Hz), b0 RDCAP. In ADC bypass (araw)
     * the chip's sync processing still runs (guess: check on hardware) */
    st->raw = r;
    st->locked = !(r & 0x40);
    st->is_60hz = (r & 0x20) != 0;
    st->interlaced = (r & 0x80) != 0;
    st->colour = !c->raw && (r & 0x01) != 0;
    st->sw_std = c->raw && c->sd_open && c->sd_std >= 0 ? (int)std_of_mcd(c->sd_std) : -1;
    /* the decoder's own lock: its slots while not locked are V_UNLOCKED (not counted good; the
     * unlocked policy). acap only: in ADC bypass (araw) the software decoder says it (NO_VLOCK) */
    if (c->ac && !c->raw)
        marvin_anacap_set_decoder_lock(c->ac, st->locked);
    return MARVIN_HW_OK;
}

static void src_geometry(void *ctx, unsigned *w, unsigned *h)
{
    src_t *c = ctx;
    int ntsc = marvin_hw_std_is_60hz(c->cfg.standard);
    if (c->raw && (c->mcd.flags & MCD_FULL_FRAME)) {
        *w = MCD_FULL_WIDTH;
        *h = ntsc ? MCD_FULL_HEIGHT_525 : MCD_FULL_HEIGHT_625;
        return;
    }
    *w = 720;
    *h = ntsc ? 480 : 576;
}

static void src_set_policy(void *ctx, const marvin_anacap_policy_t *p)
{
    src_t *c = ctx;
    c->policy = *p;
    if (c->ac)   /* a running stream: from its next slot on (the same thread: the session's tick) */
        marvin_anacap_set_policy(c->ac, p);
}

static int src_counters(void *ctx, marvin_anacap_stats_t *out, int *raw)
{
    src_t *c = ctx;
    pthread_mutex_lock(&c->cmu);
    int have = c->have_counters;
    if (have)
        *out = c->counters;
    pthread_mutex_unlock(&c->cmu);
    if (raw)
        *raw = c->raw;
    return have ? 0 : -1;
}

/* one slot to the session (on the run thread, inside marvin_anacap) */
/* araw: the bytes the decoder gets, also into the raw-sample files */
static void on_raw(void *user, const uint8_t *data, size_t len)
{
    src_t *c = user;
    marvin_rawsamples_write(c->raw_samples, data, len);
}

static void on_slot(void *user, const marvin_anacap_slot_t *s)
{
    src_t *c = user;
    if (c->cb_stop)
        return;
    const marvin_asrc_sink_t *k = c->sink;
    c->last_novideo = (s->flags & MARVIN_ANACAP_V_NOVIDEO) != 0;
    if (s->video) {
        size_t n = (size_t)s->width * s->height * 2;
        if (n > c->frame_cap) {
            uint8_t *nb = realloc(c->frame, n);
            if (!nb) {
                c->cb_stop = 1;
                return;
            }
            c->frame = nb;
            c->frame_cap = n;
        }
        for (unsigned y = 0; y < s->height; y++)   /* UYVY -> YUYV (the session's and the AVI's order) */
            marvin_acapout_swap_pairs(c->frame + (size_t)y * s->width * 2, s->video + (size_t)y * s->stride,
                                      (size_t)s->width * 2);
        marvin_asrc_frame_t f;
        memset(&f, 0, sizeof(f));
        f.yuyv = c->frame;
        f.width = s->width;
        f.height = s->height;
        f.index = c->out_index++;
        f.seq = (uint16_t)s->slot;
        f.device_time = s->first_sample;
        f.lost_in_transport = s->transport_loss;
        f.unlocked = (s->flags & MARVIN_ANACAP_V_UNLOCKED) != 0;
        int repeated = (s->flags & MARVIN_ANACAP_V_REPEATED) != 0;
        int black = (s->flags & MARVIN_ANACAP_V_BLACK) != 0;
        if (repeated) {
            /* no usable frame for the slot: the frame before again (a dropped frame) */
            f.repeated = 1;
            f.same_as_previous = c->have_fresh;
            f.black = !c->have_fresh;
            f.received = s->rows ? (size_t)(s->height - (s->rows_missing < s->height ? s->rows_missing : s->height)) *
                                       s->width * 2 : 0;
        } else if (black) {
            /* no signal (sync loss) or before the first frame: black, as the decoder shows it, not a
             * lost frame */
            f.black = 1;
            f.received = n;
        } else {
            f.received = n;
            f.damaged = (s->flags & MARVIN_ANACAP_V_DAMAGED) != 0;
            f.rows_patched = s->rows_patched;
            c->have_fresh = 1;
        }
        if (c->stats) {
            c->stats->frames++;
            if (repeated && !f.received) c->stats->frames_missing++;
            if (black) c->stats->frames_black++;
            if (repeated && f.received) c->stats->frames_truncated++;
        }
        if (k->video && k->video(&f, k->user))
            c->cb_stop = 1;
    }
    if (s->nsamples && !c->cb_stop) {
        marvin_asrc_audio_t a;
        memset(&a, 0, sizeof(a));
        a.pcm = (const uint8_t *)s->pcm;
        a.samples = s->nsamples;
        a.seq = (uint16_t)s->slot;
        a.device_time = s->first_sample;
        a.padded = (s->flags & MARVIN_ANACAP_A_FILLED) != 0;
        if (c->stats) {
            c->stats->audio_blocks++;
            if (a.padded) c->stats->audio_short++;
        }
        c->audio_delivered += s->nsamples;
        if (k->audio && k->audio(&a, k->user))
            c->cb_stop = 1;
    }
}

static int src_hostbuf(void *ctx, marvin_asrc_hostbuf_t *out)
{
    src_t *c = ctx;
    pthread_mutex_lock(&c->cmu);
    *out = c->hb;
    pthread_mutex_unlock(&c->cmu);
    return out->valid ? 0 : -1;
}

static int src_dev_fifo(void *ctx, int *cdc_max, int *fillq_ok, unsigned *fifo_bytes)
{
    src_t *c = ctx;
    *fifo_bytes = c->fifo_bytes;
    *fillq_ok = c->hdl_rev >= 7;   /* acap / araw HDL rev 7: the fill quartile in every packet header */
    pthread_mutex_lock(&c->cmu);
    *cdc_max = c->cdc_max;
    pthread_mutex_unlock(&c->cmu);
    return 0;
}

/* Register 34 lives in the LLC domain and is read without synchronisation (fpga-acap.md): two equal
 * reads in a row, else not read this time. */
static void cdc_poll(src_t *c)
{
    uint8_t a = 0, b = 1;
    if (!c->hw.reg_read || c->hw.reg_read(c->hw.user, REG_CDC_MAX, &a, 1) != 0 ||
        c->hw.reg_read(c->hw.user, REG_CDC_MAX, &b, 1) != 0 || a != b)
        return;
    pthread_mutex_lock(&c->cmu);
    c->cdc_max = a;
    pthread_mutex_unlock(&c->cmu);
}

static int src_live_gain(void *ctx, int *db10)
{
    src_t *c = ctx;
    pthread_mutex_lock(&c->cmu);
    int ok = c->live_gain_valid;
    *db10 = c->live_gain;
    pthread_mutex_unlock(&c->cmu);
    return ok ? 0 : -1;
}

static int src_live_peaks(void *ctx, int *now, int *recent)
{
    src_t *c = ctx;
    pthread_mutex_lock(&c->cmu);
    *now = c->live_peak_now;
    *recent = c->live_peak_recent;
    pthread_mutex_unlock(&c->cmu);
    return *now > 0 ? 0 : -1;
}

static void counters_update(src_t *c)
{
    const marvin_anacap_stats_t *st = marvin_anacap_stats(c->ac);
    pthread_mutex_lock(&c->cmu);
    c->live_gain_valid = c->raw && c->sw_auto_gain;
    c->live_gain = c->cfg.picture.video_gain;
    c->live_peak_now = c->sd_peak_now;
    c->live_peak_recent = c->sd_peak_recent;
    c->counters = *st;
    c->have_counters = 1;
    pthread_mutex_unlock(&c->cmu);
}

static marvin_anacap_t *run_new(src_t *c)
{
    int ntsc = marvin_hw_std_is_60hz(c->cfg.standard);
    marvin_anacap_config_t cfg;
    marvin_anacap_config_default(&cfg, c->raw ? MARVIN_ANACAP_ARAW : MARVIN_ANACAP_ACAP, ntsc);
    cfg.acap.first_f = cfg.acap.top_f ^ (unsigned)c->bff;
    cfg.policy = c->policy;
    cfg.rawdec.threads = c->rawdec_threads;
    /* marvin_fpkt's reorder window: more packets than the reads queued on one endpoint */
    unsigned pk = c->transfers * (c->transfer_bytes / 512u) * 2u, win = 4096;
    while (win < pk && win < (1u << 20))
        win <<= 1;
    cfg.fpkt.window = win;
    if (c->direct && !c->hw.replay)
        cfg.fpkt.endpoints = 1;   /* (a replay: found out from its data) */
    cfg.on_slot = on_slot;
    cfg.user = c;
    if (c->raw) {
        sd_close(c);
        int sv = c->cfg.input == MARVIN_HW_INPUT_SVIDEO;
        c->mcd.standard = mcd_std(c->cfg.standard);   /* (also for set_config while it runs) */
        c->sd_std = -1;
        mcd_config_t mc = c->mcd;
        mc.input = sv ? 1 : 0;   /* composite: decimated, one byte a sample */
        mc.y_phase = sv ? 0 : -1;   /* S-Video: marvin_anacap delivers Y first once the phase is known */
        if (marvin_anacap_swdec_open(&c->sd, c->swdec, &mc) != 0) {
            marvin_logf(MARVIN_LOG_WARN, "analog: the software decoder could not be made\n");
            return NULL;
        }
        c->sd_open = 1;
        cfg.decoder = marvin_anacap_swdec_decoder(&c->sd);
        src_geometry(c, &cfg.width, &cfg.height);
        if (mc.flags & MCD_FULL_FRAME)
            cfg.full_y = ntsc ? MCD_FULL_Y_525 : MCD_FULL_Y_625;
        if (c->raw_samples) {
            char why[300];
            int w = marvin_rawsamples_start(c->raw_samples, sv, ntsc, why, sizeof(why));
            if (w == 1)
                cfg.on_raw = on_raw;
            if (w != 1 || why[0])
                marvin_logf(MARVIN_LOG_WARN, "analog: raw samples: %s\n", w < 0 ? "a write failed: no more are written" : why);
        }
    }
    marvin_anacap_t *ac = marvin_anacap_new(&cfg);
    if (ac && c->raw)   /* composite is decimated: one lane, coded if the image says so (3d b5) */
        marvin_anacap_coder_lanes(ac, marvin_acap_coder_lanes(c->cfg.input == MARVIN_HW_INPUT_SVIDEO, c->r3d));
    if (ac && c->raw && c->coder_id != 1)
        marvin_logf(MARVIN_LOG_WARN, "analog: register 3e = %u, not the line coder (1)\n", c->coder_id);
    return ac;
}

static int streams_on(src_t *c)
{
    marvin_usbring_reset(c->ring);
    c->audio_ring_max = 0;
    if (!c->direct) {
        /* after the open's SET_INTERFACE, before the streams (04 b0); its packets need the reader below */
        c->audio_on = 1;   /* before the call: if only its reply is lost, streams_off still switches it off */
        if (c->hw.audio(c->hw.user, 1, NULL) != 0) {
            marvin_logf(MARVIN_LOG_WARN, "analog: the FX2 firmware did not take AUDIO on\n");
            return -1;
        }
    }
    if (wr(c, MARVIN_FPKT_REG_FX2, c->direct ? MARVIN_FPKT_FX2_EP2_ONLY : 0) != 0)
        return -1;
    if (c->hw.reader_start(c->hw.user, c->transfers, c->transfer_bytes, c->direct, ring_put, c) != 0)
        return -1;
    c->hw.sleep_ms(c->hw.user, 100);   /* the reads queued before the first packets come */
    if (wr(c, MARVIN_FPKT_REG_CTRL, 0) || c->hw.fifo_reset(c->hw.user) != 0 ||
        wr(c, MARVIN_FPKT_REG_CTRL, MARVIN_FPKT_CTRL_STREAMS))
        return -1;
    return 0;
}

/* AUDIO off first: a stream that stops while the FX2's CPU reads a packet off the bus leaves garbage behind
 * a good header (hardware 2026-12-22). Then the streams, then the reads, which were there for all of it:
 * they bring the replies. Also after an error: the calls fail fast when the unit is gone. */
static void streams_off(src_t *c)
{
    if (c->audio_on) {
        unsigned m = 0;
        if (c->hw.audio(c->hw.user, 0, &m) != 0)
            marvin_logf(MARVIN_LOG_WARN, "analog: AUDIO off: no answer\n");
        else if (m > c->audio_ring_max)
            c->audio_ring_max = m;
        c->audio_on = 0;
        marvin_logf(MARVIN_LOG_INFO, "analog: the FX2's audio ring held %u of %u packets at most (%.1f ms)\n",
                    c->audio_ring_max, FX2FW_AUDIO_RING, c->audio_ring_max * 15 / 48.0);
    }
    wr(c, MARVIN_FPKT_REG_CTRL, 0);
    c->hw.sleep_ms(c->hw.user, 30);
    marvin_usbring_close(c->ring);  /* a replay reader waiting for room lets go (a live one never waits) */
    c->hw.reader_stop(c->hw.user);
}

/* everything queued into marvin_anacap (the run thread); returns the bytes fed */
static size_t drain(src_t *c, uint8_t **tmp, size_t *tmp_cap, unsigned wait_ms, uint64_t max_bytes)
{
    size_t fed = 0;
    unsigned ep = 0;
    size_t n;
    uint64_t t = 0, t0 = src_now(c);
    /* at most a tick's worth: a slow decoder must not hold off the tick (keepup_tick, commands) */
    while (!c->cb_stop && fed < max_bytes && (!fed || src_now(c) - t0 < TICK_MS)) {
        n = marvin_usbring_take(c->ring, tmp, tmp_cap, &ep, &t, fed ? 0 : wait_ms);
        if (!n) {
            c->drained = 1;   /* nothing waiting: caught up */
            break;
        }
        c->taken_t = t;
        marvin_anacap_feed(c->ac, ep, *tmp, n, src_now(c));
        fed += n;
    }
    return fed;
}

/* how the run thread keeps up (a tick; live runs only): marvin_keepup, the status, a log line per
 * change. now: taken right here (the tick's own work, the decoder fed held records, may have stalled
 * since the loop read the clock). The lag: how long ago the last data the decoding took arrived, while
 * data waits in the ring; "the ring ran empty" (drained) may be from before such a stall, so the ring
 * itself says whether anything waits: that missed a 1.5 s stall in the tick (lag 0, and by the next
 * tick a fast decoder had half the backlog done). */
static void keepup_tick(src_t *c, uint64_t now)
{
    marvin_usbring_stats_t rs;
    marvin_usbring_stats(c->ring, &rs);
    unsigned lag = !rs.used || !c->taken_t || now < c->taken_t ? 0 : (unsigned)(now - c->taken_t);
    marvin_keepup_state_t st = marvin_keepup_update(&c->ku, now, rs.used, lag, c->drained, rs.overflows);
    c->drained = 0;
    pthread_mutex_lock(&c->cmu);
    c->hb.used = c->ku.used;
    c->hb.cap = c->ku.cap;
    c->hb.max_used = c->ku.max_used;
    c->hb.lag_ms = c->ku.lag_ms;
    c->hb.max_lag_ms = c->ku.max_lag_ms;
    c->hb.lost = c->ku.lost;
    c->hb.state = (int)st;
    c->hb.valid = 1;
    marvin_keepup_why(&c->ku, c->hb.why, sizeof(c->hb.why));
    pthread_mutex_unlock(&c->cmu);
    if ((int)st != c->ku_logged) {
        if (st == MARVIN_KEEPUP_CANNOT)
            marvin_logf(MARVIN_LOG_WARN, "analog: the host does not keep up with the %s stream: %s\n",
                        c->raw ? "raw (software decoder)" : "analog", c->hb.why);
        else if (st == MARVIN_KEEPUP_BEHIND && c->ku_logged == MARVIN_KEEPUP_OK)
            marvin_logf(MARVIN_LOG_INFO, "analog: the run thread is %s\n", c->hb.why);
        else if (st == MARVIN_KEEPUP_OK)
            marvin_logf(MARVIN_LOG_INFO, "analog: the run thread caught up (it was %.1f s behind at most, host buffer "
                        "%zu of %zu KiB at most)\n", c->ku.max_lag_ms / 1000.0, c->ku.max_used >> 10, c->ku.cap >> 10);
        c->ku_logged = (int)st;
    }
}

/* What the software decoder reports: the standard it found, the gain it asks for. */
static void swdec_poll(src_t *c)
{
    if (!c->raw || !c->sd_open || !c->swdec->get_status)
        return;
    mcd_status_t ms;
    memset(&ms, 0, sizeof(ms));
    ms.size = sizeof(ms);
    if (c->swdec->get_status(c->sd.d, &ms) != 0)
        return;
    c->sd_std = ms.v_locked && ms.colour ? ms.standard : c->sd_std;
    c->sd_peak_now = ms.peak_now;
    c->sd_peak_recent = ms.peak_recent;
    if (!c->sw_auto_gain || !ms.gain_step_db10)
        return;
    int g = c->cfg.picture.video_gain + ms.gain_step_db10;
    g = g < -30 ? -30 : g > 60 ? 60 : g;
    if (g == c->cfg.picture.video_gain)
        return;
    c->cfg.picture.video_gain = g;
    if (saa_picture(c) == MARVIN_HW_OK && c->swdec->gain_changed)
        c->swdec->gain_changed(c->sd.d);
}

static marvin_hw_status_t src_run(void *ctx, const marvin_asrc_sink_t *sink, marvin_asrc_stats_t *stats, volatile int *stop)
{
    src_t *c = ctx;
    c->sink = sink;
    c->stats = stats;
    c->cb_stop = 0;
    c->last_novideo = 0;
    c->audio_delivered = 0;
    marvin_hw_status_t result = MARVIN_HW_OK;
    uint8_t *tmp = NULL;
    size_t tmp_cap = 0;
    int passes = 0;

    for (;;) {   /* one pass per run; a replay loops at the end of its dump */
        c->ac = run_new(c);
        if (!c->ac) {
            result = MARVIN_HW_ERR_NOT_READY;
            break;
        }
        if (streams_on(c) != 0) {
            marvin_logf(MARVIN_LOG_WARN, "analog: the streams did not start\n");
            streams_off(c);
            marvin_anacap_free(c->ac);
            c->ac = NULL;
            result = MARVIN_HW_ERR_USB_TRANSFER;
            break;
        }
        uint64_t t0 = src_now(c), last_tick = 0, last_rec = t0, last_cdc = t0;
        uint64_t recs = 0, index = 0, index_t = t0, index_recs = 0;
        int no_clock = 0;
        pthread_mutex_lock(&c->cmu);
        c->cdc_max = -1;
        pthread_mutex_unlock(&c->cmu);
        {
            marvin_usbring_stats_t rs0;
            marvin_usbring_stats(c->ring, &rs0);
            marvin_keepup_init(&c->ku, rs0.cap);
        }
        c->taken_t = 0;
        c->drained = 0;
        c->ku_logged = MARVIN_KEEPUP_OK;
        uint64_t audio0 = c->audio_delivered;
        int ended = 0;
        while (!*stop && !c->cb_stop) {
            uint64_t now = src_now(c);
            /* a replay plays in real time: the audio delivered is the stream's clock */
            int ahead = c->hw.replay && !getenv("MARVIN_REPLAY_ANALOG_FAST") &&  /* env: test-only, no pacing */
                        (double)(c->audio_delivered - audio0) / 48.0 > (double)(now - t0) + 100.0;
            size_t fed = ahead ? 0 : drain(c, &tmp, &tmp_cap, 10, 1u << 20);
            if (ahead)
                c->hw.sleep_ms(c->hw.user, 5);
            now = src_now(c);
            /* the video records, not the bytes: audio packets have their own way and may go on alone */
            uint64_t r = marvin_anacap_fpkt_stats(c->ac)->stream[MARVIN_FPKT_ST_VIDEO].records;
            if (r != recs) {
                recs = r;
                last_rec = now;
            }
            const marvin_ajoin_stats_t *js = marvin_anacap_join_stats(c->ac);
            if (js->rec_index != index) {
                index = js->rec_index;
                index_t = now;
                index_recs = js->records;
            } else if (!no_clock && now - index_t >= NO_CLOCK_MS && js->records - index_recs >= 1000) {
                no_clock = 1;
                marvin_logf(MARVIN_LOG_WARN, "analog: video arrives, but the audio codec's clock stands still (register 30 b2 "
                            "BIT_CLK): the frames are timed by it, so there is no picture either. Unplug the unit and "
                            "plug it in again\n");
            }
            if (now - last_tick >= TICK_MS) {
                last_tick = now;
                marvin_anacap_poll(c->ac, now);
                uint8_t reg;
                double t = (now - t0) / 1000.0;
                if (marvin_anacap_coder_poll(c->ac, t, &reg) && wr(c, REG_CODER, reg) == 0) {
                    marvin_anacap_coder_written(c->ac, reg, t);
                    marvin_logf(MARVIN_LOG_DEBUG, "analog: coder register 2a = %02x at %.2f s (Y / C phase %d)\n", reg, t,
                                marvin_anacap_raw_phase(c->ac));
                }
                swdec_poll(c);
                counters_update(c);
                if (!c->hw.replay)
                    keepup_tick(c, src_now(c));
                if (!c->hw.replay && now - last_cdc >= CDC_POLL_MS) {
                    last_cdc = now;
                    cdc_poll(c);
                    unsigned m = 0;
                    if (c->audio_on && c->hw.audio(c->hw.user, 2, &m) == 0 && m > c->audio_ring_max)
                        c->audio_ring_max = m;
                }
                if (sink->tick && sink->tick(sink->user)) {
                    c->cb_stop = 1;
                    break;
                }
            }
            int rs = c->hw.reader_state(c->hw.user);
            size_t queued = marvin_usbring_used(c->ring);
            if (rs > 0 && !queued) {   /* the dump's end: everything in it was fed */
                ended = 1;
                break;
            }
            if (rs < 0) {
                result = MARVIN_HW_ERR_USB_TRANSFER;
                break;
            }
            if (!c->hw.replay && now - last_rec >= STALL_END_MS) {
                /* the image sends synthetic lines without a signal: no record means the video stream
                 * itself stopped (round 6: no records after 3.6 s, no error) */
                marvin_logf(MARVIN_LOG_WARN, "analog: no video records from the unit for %u ms%s: the stream stopped\n",
                            STALL_END_MS, fed ? " (other data still comes)" : "");
                result = MARVIN_HW_ERR_USB_TRANSFER;
                break;
            }
        }
        streams_off(c);
        if (!ended) {
            /* what arrived before the streams went off; a backlog the decoder cannot finish within
             * 2 s is left (the capture ended before the stop: nothing waits for those frames) */
            uint64_t td = src_now(c);
            while (drain(c, &tmp, &tmp_cap, 0, UINT64_MAX) > 0 && src_now(c) - td < 2000)
                ;
            size_t left = marvin_usbring_used(c->ring);
            if (left)
                marvin_logf(MARVIN_LOG_INFO, "analog: %zu KiB not decoded at the stop (the run thread was behind)\n",
                            left >> 10);
        }
        marvin_anacap_finish(c->ac);
        counters_update(c);
        char sum[1400];
        marvin_anacap_summary(c->ac, sum, sizeof(sum));
        marvin_usbring_stats_t rs;
        marvin_usbring_stats(c->ring, &rs);
        marvin_logf(MARVIN_LOG_INFO, "analog: %s\n", sum);
        marvin_logf(rs.overflows ? MARVIN_LOG_WARN : MARVIN_LOG_INFO, "analog: host ring %zu KiB, most held %zu KiB; %llu "
                    "transfer(s) (%llu bytes) thrown away: ring full (the run thread fell behind); longest put %u us, "
                    "of it waiting for the ring's lock %u us; the run thread %.1f s behind at most%s\n", rs.cap >> 10,
                    rs.max_used >> 10, (unsigned long long)rs.overflows, (unsigned long long)rs.overflow_bytes,
                    rs.max_put_us, rs.max_put_wait_us, c->ku.max_lag_ms / 1000.0,
                    c->hw.replay ? " (a replay: paced, the ring waits)" : "");
        marvin_anacap_free(c->ac);
        c->ac = NULL;
        passes++;
        if (!ended || *stop || c->cb_stop)
            break;
        marvin_logf(MARVIN_LOG_DEBUG, "analog: end of the replayed dump: from its start again\n");
    }
    free(tmp);
    sd_close(c);
    c->sink = NULL;
    c->stats = NULL;
    (void)passes;
    return result;
}

static void src_close(void *ctx)
{
    src_t *c = ctx;
    if (!c)
        return;
    if (!c->hw.replay && c->hw.reg_write) {
        wr(c, MARVIN_FPKT_REG_CTRL, 0);
        if (c->raw)
            wr(c, REG_CODER, 0);
    }
    if (c->loop_through)
        c->hw.line(c->hw.user, MARVIN_ASRC_LINE_ENC_RST, 0);  /* the outputs go dark */
    src_free(c);
}

static const marvin_asrc_ops_t g_ops = {
    .name = "acap / araw",
    .open = src_open,
    .set_input = src_set_input,
    .set_standard = src_set_standard,
    .set_picture = src_set_picture,
    .set_fixed_field_rate = src_set_fixed_field_rate,
    .set_audio_gain = src_set_audio_gain,
    .get_status = src_get_status,
    .geometry = src_geometry,
    .run = src_run,
    .set_policy = src_set_policy,
    .counters = src_counters,
    .close = src_close,
    .set_swdec = src_set_swdec,
    .hostbuf = src_hostbuf,
    .live_gain = src_live_gain,
    .live_peaks = src_live_peaks,
    .dev_fifo = src_dev_fifo,
    .set_colour_standard = src_set_colour_standard,
};

const marvin_asrc_ops_t *marvin_asrc_anacap_ops(void)
{
    return &g_ops;
}
