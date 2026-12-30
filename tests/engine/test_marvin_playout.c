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

/* The analog playout API (marvin_playout_*, marvin_aplayout.c) against a model of an aplay unit: the
 * set-up order and its interlocks (SAA7113 VPO off and read back before PIXOE, the codec out of
 * reset with the AC-link off, the ADV7179 set-up for both outputs), the OUT chunks (16 KiB,
 * alternating EP 0x02 / 0x06, line records parsed back), a file (an uncompressed AVI as the analog
 * capture writes) to its end or for a number of seconds, looped, its last frame held, a NUT stream on
 * stdin, a sender that pauses or stops sending, the image's colour bars, the encoder and codec settings, a file of another size or the wrong
 * standard refused with the reason, stop, the end state (outputs dark, streams off), and
 * MarvinPlayoutAnalog's command line (marvin_playout_parse_args). */

#include "marvin_aplayout.h"
#include "marvin_aplay.h"
#include "marvin_fpkt.h"
#include "../core/avi_writer.h"
#include "../core/marvin_hw_fpkt.h"

#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libusb-1.0/libusb.h>

#include <fcntl.h>
#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int failures;
#define CHECK(c, msg)                                                               \
    do {                                                                            \
        if (!(c)) {                                                                 \
            printf("FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, msg, #c);           \
            failures++;                                                             \
        }                                                                           \
    } while (0)

typedef struct {
    pthread_mutex_t mu;
    uint8_t regs[256], saa[256], adv[256];
    int pixoe_with_vpo;           /* PIXOE set while SAA 0x11 bit 3 was on: never */
    int codec_released_with_ac;   /* codec reset released while 20 b4 was set: never */
    int enc_reset;
    unsigned chunks, wrong_ep, wrong_len, line_records;
    int next_ep;                  /* the endpoint the next chunk must come on */
    uint32_t last_tl;
    /* the image's TL in its status: 0 = the last line received + 1 (it plays what it gets at once);
     * 1 = paced: the timeline runs at the line rate from streams on, as the real image's does */
    int paced;
    double paced_t0;              /* when streams went on (s) */
    double line_rate;
    long long lead_min_late;      /* paced: its minimum from 0.5 s on */
    long long lead_max_seen;      /* paced: max of (TL received - the image's TL) at each chunk */
    int tl_order_bad;
    unsigned fail_after;          /* out_queue fails from this chunk on (0: never) */
    int fail_gone;                /* out_failure says: the unit is gone */
} model_t;

static model_t M;

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
static uint32_t model_tl(void)
{
    if (M.paced)
        return M.paced_t0 > 0 ? (uint32_t)((now_s() - M.paced_t0) * M.line_rate) : 0;
    return M.last_tl == UINT32_MAX ? 0 : M.last_tl + 1;
}

/* parses the record stream across chunks (marvin_aplay's format: A5, flags, seq8, length lo,
 * tag << 4 | length hi, payload; records run on across packets and chunks) */
static struct {
    unsigned hn;          /* header bytes collected */
    uint8_t h[5];
    unsigned left;        /* payload bytes still to skip */
    unsigned pn;          /* payload bytes seen of this record */
    unsigned tag;
    uint8_t tl[4];
    uint8_t seq;
    int bad;
} P;


static void model_reset(void)
{
    memset(&M, 0, sizeof(M));
    pthread_mutex_init(&M.mu, NULL);
    M.regs[0] = MARVIN_FPKT_MAGIC;
    M.regs[1] = MARVIN_FPKT_DESIGN_APLAY;
    M.saa[0x11] = 0x0c;   /* VPO on, as the decoder's set-up leaves it */
    M.next_ep = MARVIN_APLAY_EP_A;
    M.last_tl = UINT32_MAX;
    memset(&P, 0, sizeof(P));
}

static int m_setup(void *u) { (void)u; return 0; }
static int m_wr(void *u, uint8_t r, uint8_t v)
{
    (void)u;
    if (r == MARVIN_APLAY_REG_CTRL && (v & MARVIN_APLAY_CTRL_PIXOE) && (M.saa[0x11] & 0x08))
        M.pixoe_with_vpo = 1;
    M.regs[r] = v;
    if (r == 0x04 && (v & 1) && M.paced_t0 == 0)
        M.paced_t0 = now_s();      /* streams on: the timeline runs */
    return 0;
}
static int m_rd(void *u, uint8_t r, uint8_t *v, unsigned n)
{
    (void)u;
    for (unsigned i = 0; i < n; i++)
        v[i] = M.regs[(uint8_t)(r + i)];
    if (r == MARVIN_APLAY_REG_STATUS && n >= 1)
        v[0] = 1;   /* status block version 1 */
    if (r == MARVIN_APLAY_REG_STATUS && n >= 8) {
        pthread_mutex_lock(&M.mu);
        uint32_t tl = model_tl() & 0xffffff;
        pthread_mutex_unlock(&M.mu);
        v[4] = (uint8_t)tl; v[5] = (uint8_t)(tl >> 8); v[6] = (uint8_t)(tl >> 16); v[7] = 0;
    }
    return 0;
}
static int m_i2c_wr(void *u, uint8_t a, const uint8_t *b, unsigned n)
{
    (void)u;
    uint8_t *t = a == 0x4a ? M.saa : M.adv;
    for (unsigned i = 1; i < n; i++)
        t[(uint8_t)(b[0] + i - 1)] = b[i];
    return 0;
}
static int m_i2c_rd(void *u, uint8_t a, uint8_t r, uint8_t *v)
{
    (void)u;
    *v = (a == 0x4a ? M.saa : M.adv)[r];
    return 0;
}
static int m_line(void *u, unsigned line, int high)
{
    (void)u;
    if (line == MARVIN_APLAYOUT_LINE_CODEC_RST && high && (M.regs[MARVIN_APLAY_REG_CTRL] & MARVIN_APLAY_CTRL_AC))
        M.codec_released_with_ac = 1;
    if (line == MARVIN_APLAYOUT_LINE_ENC_RST && !high)
        M.enc_reset = 1;
    return 0;
}
static int m_out_start(void *u, unsigned t, size_t c) { (void)u; (void)t; (void)c; return 0; }

static void parse_byte(uint8_t b)
{
    if (P.left) {
        if (P.tag == MARVIN_APLAY_TAG_LINE && P.pn < 4)
            P.tl[P.pn] = b;
        P.pn++;
        if (--P.left == 0 && P.tag == MARVIN_APLAY_TAG_LINE) {
            uint32_t tl = P.tl[0] | P.tl[1] << 8 | P.tl[2] << 16 | (uint32_t)P.tl[3] << 24;
            if (M.last_tl != UINT32_MAX && tl != M.last_tl + 1)
                M.tl_order_bad++;
            M.last_tl = tl;
            M.line_records++;
        }
        return;
    }
    P.h[P.hn++] = b;
    if (P.hn == 1 && b != MARVIN_APLAY_MAGIC) { P.bad++; P.hn = 0; return; }
    if (P.hn < 5)
        return;
    P.hn = 0;
    if (P.h[2] != P.seq) P.bad++;
    P.seq = (uint8_t)(P.h[2] + 1);
    P.tag = P.h[4] >> 4;
    P.left = P.h[3] | (P.h[4] & 0x0fu) << 8;
    P.pn = 0;
    if (!P.left && P.tag == MARVIN_APLAY_TAG_LINE)
        M.line_records++;
}

static int m_out_queue(void *u, int ep, const uint8_t *d, size_t len)
{
    (void)u;
    pthread_mutex_lock(&M.mu);
    if (M.fail_after && M.chunks >= M.fail_after) {
        pthread_mutex_unlock(&M.mu);
        return -1;
    }
    M.chunks++;
    if (ep != M.next_ep)
        M.wrong_ep++;
    M.next_ep = ep == MARVIN_APLAY_EP_A ? MARVIN_APLAY_EP_B : MARVIN_APLAY_EP_A;
    if (len != (size_t)MARVIN_APLAY_DEF_CHUNK * MARVIN_APLAY_PACKET)
        M.wrong_len++;
    for (size_t i = 0; i < len; i++)
        parse_byte(d[i]);
    if (M.paced && M.last_tl != UINT32_MAX) {
        long long lead = (long long)M.last_tl - (long long)model_tl();
        if (lead > M.lead_max_seen)
            M.lead_max_seen = lead;
        if (now_s() - M.paced_t0 > 0.5 && lead < M.lead_min_late)
            M.lead_min_late = lead;
    }
    pthread_mutex_unlock(&M.mu);
    return 0;
}
static unsigned m_inflight(void *u) { (void)u; return 8; }   /* never runs low: no underrun stand-ins */
static void m_out_stop(void *u) { (void)u; }
static void m_sleep(void *u, unsigned ms)
{
    (void)u;
    struct timespec ts = { 0, (long)(ms ? 1 : 0) * 200000L };
    nanosleep(&ts, NULL);
}
static void m_free(void *u) { (void)u; }
static int m_failure(void *u, char *why, size_t cap)
{
    (void)u;
    snprintf(why, cap, "%s", M.fail_gone ? "the unit was disconnected" : "a USB transfer failed");
    return M.fail_gone;
}

static int make_hw(const marvin_playout_opts_t *o, marvin_aplayout_hw_t *hw)
{
    (void)o;
    memset(hw, 0, sizeof(*hw));
    hw->setup = m_setup;
    hw->reg_write = m_wr;
    hw->reg_read = m_rd;
    hw->i2c_write = m_i2c_wr;
    hw->i2c_read = m_i2c_rd;
    hw->line = m_line;
    hw->out_start = m_out_start;
    hw->out_queue = m_out_queue;
    hw->out_inflight = m_inflight;
    hw->out_stop = m_out_stop;
    hw->sleep_ms = m_sleep;
    hw->free = m_free;
    hw->out_failure = m_failure;
    return 0;
}

static marvin_playout_status_t wait_end(marvin_playout_t *p, int ms)
{
    marvin_playout_status_t st;
    for (int i = 0; i < ms / 10; i++) {
        memset(&st, 0, sizeof(st));
        st.size = sizeof(st);
        marvin_playout_get_status(p, &st);
        if (st.state == MARVIN_PLAYOUT_ENDED || st.state == MARVIN_PLAYOUT_FAILED)
            break;
        struct timespec ts = { 0, 10000000 };
        nanosleep(&ts, NULL);
    }
    return st;
}

/* an uncompressed AVI as the analog capture writes: frames flat grey (frame f: Y 16 + 10 f), the audio a
 * level per frame */
static int write_avi(const char *path, int ntsc, int frames, int video_first)
{
    const unsigned h = ntsc ? 480 : 576, spf = ntsc ? 1602 : 1920;
    avi_writer_t *w = ntsc ? avi_open_titled(path, 720, h, 30000, 1001, 4, 3, 48000, 2, NULL, NULL)
                           : avi_open_titled(path, 720, h, 25, 1, 4, 3, 48000, 2, NULL, NULL);
    if (!w)
        return -1;
    static uint8_t frame[720 * 576 * 2];
    static int16_t pcm[1920 * 2];
    for (int f = 0; f < frames; f++) {
        for (size_t i = 0; i < (size_t)720 * h * 2; i += 2) {
            frame[i] = (uint8_t)(16 + (f % 20) * 10);   /* YUY2: Y first */
            frame[i + 1] = 128;
        }
        for (unsigned i = 0; i < spf * 2; i++)
            pcm[i] = (int16_t)(f * 100);
        if (video_first) {
            avi_write_video(w, frame, (size_t)720 * h * 2);
            avi_write_audio(w, (const uint8_t *)pcm, spf * 4);
        } else {
            avi_write_audio(w, (const uint8_t *)pcm, spf * 4);
            avi_write_video(w, frame, (size_t)720 * h * 2);
        }
    }
    avi_close(w);
    return 0;
}

static void file_opts(marvin_playout_opts_t *o, const char *path)
{
    memset(o, 0, sizeof(*o));
    o->size = sizeof(*o);
    o->source = MARVIN_PLAYOUT_FILE;
    snprintf(o->path, sizeof(o->path), "%s", path);
}

/* a file of 2 s played to its end: the set-up, the chunks, the records, the end state */
static void test_play(int ntsc)
{
    const char *path = "test_marvin_playout_2s.avi";
    unsigned want = ntsc ? 60 : 50;
    CHECK(write_avi(path, ntsc, (int)want, 0) == 0, "AVI written");
    model_reset();
    marvin_playout_opts_t o;
    file_opts(&o, path);
    marvin_playout_t *p = NULL;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_OK && p, "start (2 s file)");
    marvin_playout_status_t st = wait_end(p, 20000);
    if (st.state != MARVIN_PLAYOUT_ENDED)
        printf("play: state %d: %s\n", (int)st.state, st.error_text);
    CHECK(st.state == MARVIN_PLAYOUT_ENDED, "ended");
    CHECK(st.frames >= want && st.frames <= want + 1, "2 s of frames");
    CHECK(st.frames_repeated == 0 && st.frames_black == 0, "no underrun stand-ins");
    CHECK(st.ntsc == ntsc && st.std == (ntsc ? MARVIN_STD_NTSC : MARVIN_STD_PAL), "standard from the file's size");
    CHECK(!M.pixoe_with_vpo, "PIXOE never while the decoder's VPO is on");
    CHECK(!M.codec_released_with_ac, "codec reset released with the AC-link off");
    CHECK((M.saa[0x11] & 0x08) == 0, "SAA7113 VPO off");
    CHECK(M.enc_reset, "ADV7179 reset");
    CHECK(M.adv[0x01] == 0x10 && M.adv[0x03] == 0x08 && M.adv[0x07] == 0x08, "ADV7179: all DACs, Y / CVBS / C, TR0");
    CHECK(M.adv[0x00] == (ntsc ? 0x00 : 0x05), "ADV7179 MR0 standard");
    CHECK(M.adv[0x04] == (ntsc ? 0x10 : 0x00), "ADV7179 MR4: the NTSC pedestal");
    CHECK(M.adv[0x16] == 0 && M.adv[0x0d] == 0, "no WSS / CGMS, subcarrier phase 0");
    CHECK(M.regs[MARVIN_APLAY_REG_SRC] == 0x00, "the host's picture and sound");
    CHECK(M.chunks > 0 && M.wrong_ep == 0 && M.wrong_len == 0, "16 KiB chunks alternating EP 0x02 / 0x06");
    unsigned lpf = ntsc ? 525 : 625;
    CHECK(M.line_records >= want * lpf, "a line record per timeline line");
    CHECK(M.tl_order_bad == 0, "timeline lines in order");
    CHECK(P.bad == 0, "the record stream parses (magic, seq8)");
    CHECK(M.regs[MARVIN_APLAY_REG_CTRL] == 0 && M.regs[0x04] == 0, "outputs dark, streams off at the end");
    marvin_playout_stop(p);
    remove(path);
}

/* The host's lead is bounded in time (the aplay row's queued_ms, 250 ms), whatever the bytes per
 * line: flat frames code ~10x smaller than raw, and the byte-sized pool alone let the host run
 * seconds ahead, past the 2 s transfer timeout (700, 2026-12-20). The model plays at the line rate.
 * A one-frame file, looped. */
static void test_lead_bounded(int ntsc)
{
    const char *path = "test_marvin_playout_1f.avi";
    CHECK(write_avi(path, ntsc, 1, 0) == 0, "AVI written");
    model_reset();
    M.paced = 1;
    M.line_rate = ntsc ? 525.0 * 30000.0 / 1001.0 : 15625.0;
    marvin_playout_opts_t o;
    file_opts(&o, path);
    o.loop = 1;
    o.seconds = 1.5;
    marvin_playout_t *p = NULL;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_OK && p, "start (paced)");
    marvin_playout_status_t st = wait_end(p, 20000);
    CHECK(st.state == MARVIN_PLAYOUT_ENDED, "ended (paced)");
    CHECK(st.video_bytes_sent * 3 < st.video_bytes_raw, "the picture is coded");
    CHECK(st.loops >= 30, "the one-frame file looped");
    /* 250 ms of lines, + one chunk's worth and a production batch of slack */
    double ms = M.lead_max_seen * 1000.0 / M.line_rate;
    printf("  lead bound %s: max lead %lld lines (%.0f ms)\n", ntsc ? "NTSC" : "PAL", M.lead_max_seen, ms);
    CHECK(ms < 400.0, "the host's lead stays near queued_ms (not seconds)");
    marvin_playout_stop(p);
    remove(path);
}

static void test_stop(void)
{
    const char *path = "test_marvin_playout_1f.avi";
    CHECK(write_avi(path, 0, 1, 0) == 0, "AVI written");
    model_reset();
    marvin_playout_opts_t o;
    file_opts(&o, path);
    o.loop = 1;   /* until stopped */
    marvin_playout_t *p = NULL;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_OK, "start");
    marvin_playout_status_t st;
    for (int i = 0; i < 500; i++) {
        memset(&st, 0, sizeof(st));
        st.size = sizeof(st);
        marvin_playout_get_status(p, &st);
        if (st.state == MARVIN_PLAYOUT_PLAYING && st.frames > 5)
            break;
        struct timespec ts = { 0, 10000000 };
        nanosleep(&ts, NULL);
    }
    CHECK(st.state == MARVIN_PLAYOUT_PLAYING, "playing");
    marvin_playout_stop(p);
    CHECK(M.regs[MARVIN_APLAY_REG_CTRL] == 0, "stopped: outputs dark");
    remove(path);
}

/* --hold: after the file's 10 frames its last one again with silence, for 0.4 s (10 frames) */
static void test_hold(void)
{
    const char *path = "test_marvin_playout_hold.avi";
    CHECK(write_avi(path, 0, 10, 0) == 0, "AVI written");
    model_reset();
    marvin_playout_opts_t o;
    file_opts(&o, path);
    o.hold = 0.4;
    marvin_playout_t *p = NULL;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_OK, "start (hold)");
    marvin_playout_status_t st = wait_end(p, 20000);
    CHECK(st.state == MARVIN_PLAYOUT_ENDED, "ended after the hold");
    CHECK(st.frames == 20, "10 frames + 10 held");
    CHECK(st.samples_silence == 0, "the held frames' silence came from the host (no stand-ins)");
    marvin_playout_stop(p);
    /* -1: until stopped */
    model_reset();
    o.hold = -1;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_OK, "start (hold until stopped)");
    for (int i = 0; i < 500; i++) {
        memset(&st, 0, sizeof(st));
        st.size = sizeof(st);
        marvin_playout_get_status(p, &st);
        if (st.holding && st.frames > 30)
            break;
        struct timespec ts = { 0, 10000000 };
        nanosleep(&ts, NULL);
    }
    CHECK(st.state == MARVIN_PLAYOUT_PLAYING && st.holding, "holding the last frame");
    marvin_playout_stop(p);
    remove(path);
}

/* the image's colour bars: no stream, register 21 = bars + silence */
static void test_bars(void)
{
    model_reset();
    M.paced = 1;
    M.line_rate = 15625.0;
    marvin_playout_opts_t o;
    memset(&o, 0, sizeof(o));
    o.size = sizeof(o);
    o.source = MARVIN_PLAYOUT_BARS;
    o.seconds = 0.5;
    marvin_playout_t *p = NULL;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_OK, "start (bars)");
    marvin_playout_status_t st = wait_end(p, 20000);
    CHECK(st.state == MARVIN_PLAYOUT_ENDED, "bars: ended after 0.5 s");
    CHECK(st.source == MARVIN_PLAYOUT_BARS && st.std == MARVIN_STD_PAL && !st.ntsc, "bars: PAL");
    CHECK(st.frames >= 12 && st.frames <= 20, "bars: about 0.5 s counted from the image's timeline");
    CHECK(M.regs[MARVIN_APLAY_REG_SRC] == 0x31, "bars: register 21 = colour bars + silence");
    CHECK(M.chunks == 0, "bars: no stream from the host");
    CHECK(!M.pixoe_with_vpo, "bars: PIXOE never while the decoder's VPO is on");
    CHECK(M.regs[MARVIN_APLAY_REG_CTRL] == 0 && M.regs[0x04] == 0, "bars: outputs dark at the end");
    char line[512];
    st.state = MARVIN_PLAYOUT_PLAYING;
    marvin_format_playout_status(&st, line, sizeof(line));
    CHECK(strncmp(line, "BARS  00:00  colour bars PAL", 28) == 0, "bars: the status line");
    marvin_playout_stop(p);
}

/* the encoder and codec settings reach the chips; a standard the file does not have is refused */
static void test_settings(void)
{
    const char *path = "test_marvin_playout_set.avi";
    CHECK(write_avi(path, 1, 3, 0) == 0, "AVI written");
    model_reset();
    marvin_playout_opts_t o;
    file_opts(&o, path);
    o.std = MARVIN_STD_NTSC_J;
    o.output = 1;
    o.chroma_filter = 3;
    o.luma_filter = 5;    /* ssaf */
    o.luma_delay = 2;
    o.mono = 1;
    o.narrow_line = 1;
    o.black_zero = 1;
    o.active_video_filter = 1;
    o.sch_phase = 0x40;
    o.cgms_on = 1;
    o.cgms = 0x0c0;
    marvin_playout_t *p = NULL;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_OK, "start (settings)");
    marvin_playout_status_t st = wait_end(p, 20000);
    CHECK(st.state == MARVIN_PLAYOUT_ENDED && st.std == MARVIN_STD_NTSC_J, "NTSC-J played");
    CHECK(M.adv[0x00] == (0x00 | 4 << 2 | 3 << 5), "MR0: NTSC, ssaf, 2.0 MHz chroma");
    CHECK(M.adv[0x01] == (0x10 | 0x40 | 0x08), "MR1: composite only (DAC A and C off)");
    CHECK(M.adv[0x02] == (0x08 | 0x10), "MR2: narrow line, colour kill");
    CHECK(M.adv[0x03] == (0x08 | 0x80), "MR3: Y on DAC A, black for code 0");
    CHECK(M.adv[0x04] == 0x20, "MR4: NTSC-J: no pedestal; the active video filter");
    CHECK(M.adv[0x07] == (0x08 | 2 << 4), "TR0: the luma delay (after the timing reset)");
    CHECK(M.adv[0x0d] == 0x40, "the subcarrier phase");
    CHECK(M.adv[0x16] == 0x70 && M.adv[0x17] == 0x00 && M.adv[0x18] == 0xc0, "CGMS-A copy never, both fields, CRC");
    marvin_playout_stop(p);
    /* PAL with WSS 16:9, the PAL-N subcarrier */
    uint8_t r[16][2];
    marvin_playout_opts_t w;
    memset(&w, 0, sizeof(w));
    w.size = sizeof(w);
    w.wss_on = 1;
    w.wss = 0x7;
    size_t n = marvin_aplayout_adv_regs_for(&w, MARVIN_STD_PAL_N, r, 16);
    CHECK(n == 14 && r[11][0] == 0x17 && r[12][0] == 0x18 && r[12][1] == 0x07 && r[13][0] == 0x16 && r[13][1] == 0x80,
          "WSS 16:9 on PAL-N");
    CHECK(r[7][1] == 0x46 && r[8][1] == 0x94 && r[9][1] == 0xf6 && r[10][1] == 0x21, "the PAL-N subcarrier");
    CHECK(r[0][1] == 0x05 && r[4][1] == 0x00, "PAL-N: PAL mode, lp-pal, no pedestal");
    n = marvin_aplayout_adv_regs_for(NULL, MARVIN_STD_PAL_60, r, 16);
    CHECK(n == 11 && r[0][1] == 0x04 && r[7][1] == 0xcb && r[10][1] == 0x2a, "PAL-60: 525 lines, lp-pal, PAL subcarrier");
    uint8_t d[16][2];
    n = marvin_aplayout_adv_regs(1, d, 16);
    CHECK(n == 11 && marvin_aplayout_adv_regs_for(NULL, MARVIN_STD_NTSC, r, 16) == 11 && !memcmp(r, d, sizeof(d[0]) * 11),
          "the defaults are the NTSC set-up");
    /* the codec: the volume, muted */
    model_reset();
    file_opts(&o, path);
    o.volume_steps = 4;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_OK, "start (volume)");
    st = wait_end(p, 20000);
    CHECK(st.state == MARVIN_PLAYOUT_ENDED, "played (volume)");
    CHECK(M.regs[MARVIN_APLAY_REG_AC_CMD] == 0x02 && M.regs[MARVIN_APLAY_REG_AC_WLO] == 4 && M.regs[MARVIN_APLAY_REG_AC_WHI] == 4,
          "AC'97 master: -6 dB (the last codec write)");
    marvin_playout_stop(p);
    /* the standard the file has not got: refused at the start of the thread */
    model_reset();
    file_opts(&o, path);
    o.std = MARVIN_STD_PAL;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_OK, "start (PAL for a 480-line file)");
    st = wait_end(p, 10000);
    CHECK(st.state == MARVIN_PLAYOUT_FAILED && st.error == MARVIN_ERR_ARG && strstr(st.error_text, "480"),
          "a 480-line picture as PAL refused");
    CHECK(marvin_playout_exit_code(&st, 0) == 1, "exit code 1");
    marvin_playout_stop(p);
    /* WSS on a file that turns out to be NTSC */
    model_reset();
    file_opts(&o, path);
    o.wss_on = 1;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_OK, "start (WSS, NTSC file)");
    st = wait_end(p, 10000);
    CHECK(st.state == MARVIN_PLAYOUT_FAILED && strstr(st.error_text, "WSS"), "WSS on NTSC refused");
    marvin_playout_stop(p);
    remove(path);
}

/* stdin: a NUT stream (rawvideo yuyv422 + PCM, what ffmpeg ... -f nut - sends), here from a file put
 * on fd 0 */
static int write_nut(const char *path, int frames, uint32_t tag, int planar420)
{
    AVFormatContext *oc = NULL;
    if (avformat_alloc_output_context2(&oc, NULL, "nut", path) < 0 || !oc)
        return -1;
    AVStream *vs = avformat_new_stream(oc, NULL), *as = avformat_new_stream(oc, NULL);
    vs->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    vs->codecpar->codec_id = AV_CODEC_ID_RAWVIDEO;
    vs->codecpar->codec_tag = tag;
    vs->codecpar->format = planar420 ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_YUYV422;
    vs->codecpar->width = 720;
    vs->codecpar->height = 576;
    vs->time_base = (AVRational){ 1, 25 };
    vs->avg_frame_rate = (AVRational){ 25, 1 };
    vs->r_frame_rate = (AVRational){ 25, 1 };
    as->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    as->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
    as->codecpar->sample_rate = 48000;
    as->codecpar->format = AV_SAMPLE_FMT_S16;
    av_channel_layout_default(&as->codecpar->ch_layout, 2);
    as->codecpar->block_align = 4;
    as->codecpar->bits_per_coded_sample = 16;
    as->time_base = (AVRational){ 1, 48000 };
    if (avio_open(&oc->pb, path, AVIO_FLAG_WRITE) < 0 || avformat_write_header(oc, NULL) < 0) {
        avformat_free_context(oc);
        return -1;
    }
    const int vsize = planar420 ? 720 * 576 * 3 / 2 : 720 * 576 * 2;
    AVPacket *pk = av_packet_alloc();
    for (int f = 0; f < frames; f++) {
        av_new_packet(pk, 1920 * 4);
        memset(pk->data, 0, 1920 * 4);
        pk->stream_index = 1;
        pk->pts = pk->dts = (int64_t)f * 1920;
        pk->duration = 1920;
        pk->flags |= AV_PKT_FLAG_KEY;
        av_packet_rescale_ts(pk, (AVRational){ 1, 48000 }, as->time_base);
        av_interleaved_write_frame(oc, pk);
        av_new_packet(pk, vsize);
        memset(pk->data, 0x80, (size_t)vsize);
        pk->stream_index = 0;
        pk->pts = pk->dts = f;
        pk->duration = 1;
        pk->flags |= AV_PKT_FLAG_KEY;
        av_packet_rescale_ts(pk, (AVRational){ 1, 25 }, vs->time_base);
        av_interleaved_write_frame(oc, pk);
    }
    av_packet_free(&pk);
    av_write_trailer(oc);
    avio_closep(&oc->pb);
    avformat_free_context(oc);
    return 0;
}

static void test_stdin(void)
{
    const char *path = "test_marvin_playout.nut";
    CHECK(write_nut(path, 15, MKTAG('Y', 'U', 'Y', '2'), 0) == 0, "NUT written");
#if defined(_WIN32)
    int fd = _open(path, _O_RDONLY | _O_BINARY);
#else
    int fd = open(path, O_RDONLY);
#endif
    CHECK(fd >= 0, "NUT opened");
    if (fd < 0)
        return;
    int saved = dup(0);
    dup2(fd, 0);
    close(fd);
    model_reset();
    marvin_playout_opts_t o;
    file_opts(&o, "-");
    marvin_playout_t *p = NULL;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_OK, "start (stdin)");
    marvin_playout_status_t st = wait_end(p, 20000);
    if (st.state != MARVIN_PLAYOUT_ENDED)
        printf("stdin: state %d: %s\n", (int)st.state, st.error_text);
    CHECK(st.state == MARVIN_PLAYOUT_ENDED, "stdin: played to its end");
    CHECK(st.frames >= 15 && st.frames <= 16 && !st.ntsc, "stdin: its 15 PAL frames");
    CHECK(st.samples_silence == 0, "stdin: its sound");
    marvin_playout_stop(p);
    dup2(saved, 0);
    close(saved);
    /* --loop is refused on stdin */
    o.loop = 1;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_ERR_ARG, "stdin: no --loop");
    remove(path);

    /* uncompressed yuv420p (fourcc I420) from a file */
    CHECK(write_nut(path, 5, MKTAG('I', '4', '2', '0'), 1) == 0, "NUT (I420) written");
    model_reset();
    file_opts(&o, path);
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_OK, "start (I420)");
    st = wait_end(p, 20000);
    if (st.state != MARVIN_PLAYOUT_ENDED)
        printf("I420: state %d: %s\n", (int)st.state, st.error_text);
    CHECK(st.state == MARVIN_PLAYOUT_ENDED && st.frames >= 5 && st.frames <= 6, "yuv420p: played");
    marvin_playout_stop(p);
    remove(path);
}

/* stdin as a pipe whose sender pauses: the bytes up to frame `first` at once, then pause_ms, then the rest */
typedef struct {
    const char *path;
    int fd;
    size_t first;
    int pause_ms;
} feed_t;

static void *feed_main(void *arg)
{
    feed_t *f = arg;
    static uint8_t buf[65536];
    FILE *in = fopen(f->path, "rb");
    size_t sent = 0, n;
    int paused = 0;
    while (in && (n = fread(buf, 1, sizeof(buf), in)) > 0) {
        for (size_t at = 0; at < n;) {
#if defined(_WIN32)
            int k = _write(f->fd, buf + at, (unsigned)(n - at));
#else
            ssize_t k = write(f->fd, buf + at, n - at);
#endif
            if (k <= 0)
                goto end;
            at += (size_t)k;
        }
        sent += n;
        if (!paused && sent >= f->first && f->pause_ms) {
            paused = 1;
            struct timespec ts = { f->pause_ms / 1000, (f->pause_ms % 1000) * 1000000L };
            nanosleep(&ts, NULL);
        }
    }
end:
    if (in)
        fclose(in);
    return NULL;
}

/* The decode thread runs ahead of the playout: a source that stands still for 1.2 s does not reach the
 * lines. stop: the sender sends no more and keeps the pipe open; a stop must not wait for it. */
static void test_slow_source(int stop)
{
    const char *path = "test_marvin_playout_slow.nut";
    const int frames = stop ? 20 : 45;
    CHECK(write_nut(path, frames, MKTAG('Y', 'U', 'Y', '2'), 0) == 0, "NUT written");
    int fds[2];
#if defined(_WIN32)
    int r = _pipe(fds, 65536, _O_BINARY | _O_NOINHERIT);
#else
    int r = pipe(fds);
#endif
    CHECK(r == 0, "pipe");
    if (r != 0)
        return;
    int saved = dup(0);
    dup2(fds[0], 0);
    close(fds[0]);
    feed_t f = { path, fds[1], (size_t)36 * 720 * 576 * 2, stop ? 0 : 1200 };
    pthread_t th;
    CHECK(pthread_create(&th, NULL, feed_main, &f) == 0, "sender");
    model_reset();
    M.paced = 1;
    M.line_rate = 15625.0;
    M.lead_min_late = 1 << 30;
    marvin_playout_opts_t o;
    file_opts(&o, "-");
    marvin_playout_t *p = NULL;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_OK, "start (slow source)");
    if (stop) {
        pthread_join(th, NULL);           /* everything is sent; the pipe stays open */
        struct timespec ts = { 0, 300000000 };
        nanosleep(&ts, NULL);
        double t0 = now_s();
        marvin_playout_stop(p);
        CHECK(now_s() - t0 < 5.0, "the stop does not wait for the sender");
        CHECK(M.regs[MARVIN_APLAY_REG_CTRL] == 0, "outputs dark");
        close(fds[1]);
    } else {
        pthread_join(th, NULL);
        close(fds[1]);
        marvin_playout_status_t st = wait_end(p, 20000);
        CHECK(st.state == MARVIN_PLAYOUT_ENDED, "slow source: played to its end");
        CHECK(st.frames >= 45 && st.frames <= 46, "slow source: its frames");
        printf("  slow source: lowest lead %lld lines\n", M.lead_min_late);
        CHECK(M.lead_min_late > 0, "the pause did not reach the lines");
        marvin_playout_stop(p);
    }
    dup2(saved, 0);
    close(saved);
    remove(path);
}

static void test_file(int video_first, double seconds)
{
    const char *path = "test_marvin_playout.avi";
    CHECK(write_avi(path, 0, 12, video_first) == 0, "AVI written");
    static uint8_t frame[720 * 576 * 2];
    avi_writer_t *w;

    model_reset();
    marvin_playout_opts_t o;
    memset(&o, 0, sizeof(o));
    o.size = sizeof(o);
    o.source = MARVIN_PLAYOUT_FILE;
    snprintf(o.path, sizeof(o.path), "%s", path);
    o.seconds = seconds;   /* 0.32 s: cut after frame 8 (--duration), the rest of the file unread */
    marvin_playout_t *p = NULL;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_OK, "start (file)");
    marvin_playout_status_t st = wait_end(p, 20000);
    if (st.state != MARVIN_PLAYOUT_ENDED)
        printf("file: state %d: %s\n", (int)st.state, st.error_text);
    CHECK(st.state == MARVIN_PLAYOUT_ENDED, "the file played to its end");
    if (seconds > 0)
        CHECK(st.frames == 8, "8 frames for 0.32 s");
    else
        CHECK(st.frames >= 12 && st.frames <= 13, "its 12 frames");
    CHECK(!st.ntsc, "PAL from the file's size");
    /* every frame's audio was there when its lines were made: no silence stand-ins, also when a
     * frame's audio chunk comes after its picture (it had none for frame 0 before: silence there,
     * the audio a frame early from then on) */
    if (st.samples_silence)
        printf("file (%s first%s): %llu samples of silence\n", video_first ? "video" : "audio",
               seconds > 0 ? ", cut" : "", (unsigned long long)st.samples_silence);
    CHECK(st.samples_silence == 0, "no silence stand-ins");
    marvin_playout_stop(p);
    remove(path);
    if (video_first || seconds > 0)
        return;

    /* another size: refused with the reason */
    w = avi_open_titled(path, 640, 480, 25, 1, 4, 3, 48000, 2, NULL, NULL);
    if (w) {
        avi_write_video(w, frame, 640 * 480 * 2);
        avi_close(w);
    }
    model_reset();
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_OK, "start (wrong size)");
    st = wait_end(p, 10000);
    CHECK(st.state == MARVIN_PLAYOUT_FAILED && st.error == MARVIN_ERR_CODEC, "refused");
    CHECK(strstr(st.error_text, "640 x 480") != NULL, "says why");
    marvin_playout_stop(p);
    remove(path);
}

/* The OUT side fails mid-stream (docs/reference/core-runtime.md#vendor-era-lessons): the producer stops with the reason;
 * an unplugged unit is MARVIN_ERR_UNPLUGGED, another USB failure MARVIN_ERR_USB. */
static void test_out_failure(int gone)
{
    const char *path = "test_marvin_playout_1f.avi";
    CHECK(write_avi(path, 0, 1, 0) == 0, "AVI written");
    model_reset();
    M.fail_after = 20;
    M.fail_gone = gone;
    marvin_playout_opts_t o;
    file_opts(&o, path);
    o.loop = 1;   /* until stopped */
    marvin_playout_t *p = NULL;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_OK, "start (failing OUT)");
    marvin_playout_status_t st = wait_end(p, 20000);
    CHECK(st.state == MARVIN_PLAYOUT_FAILED, "the playout fails");
    CHECK(st.error == (gone ? MARVIN_ERR_UNPLUGGED : MARVIN_ERR_USB), gone ? "unplugged" : "a USB error");
    CHECK(strstr(st.error_text, gone ? "disconnected" : "transfer failed") != NULL, "says why");
    CHECK(marvin_playout_exit_code(&st, 0) == 2, "exit code 2");
    marvin_playout_stop(p);
    remove(path);
}

/* the event threads' rule (marvin_hw_usb_events_failed): INTERRUPTED / TIMEOUT are no error */
static void test_events_rule(void)
{
    int gone = -1;
    CHECK(!marvin_hw_usb_events_failed(0, &gone) && gone == 0, "events: done");
    CHECK(!marvin_hw_usb_events_failed(LIBUSB_ERROR_INTERRUPTED, NULL), "events: interrupted (a signal): go on");
    CHECK(!marvin_hw_usb_events_failed(LIBUSB_ERROR_TIMEOUT, NULL), "events: timeout: go on");
    CHECK(marvin_hw_usb_events_failed(LIBUSB_ERROR_NO_DEVICE, &gone) && gone == 1, "events: no device: stop, gone");
    CHECK(marvin_hw_usb_events_failed(LIBUSB_ERROR_IO, &gone) && gone == 0, "events: I/O error: stop");
    CHECK(strcmp(marvin_strerror(MARVIN_ERR_UNPLUGGED), "?") != 0, "MARVIN_ERR_UNPLUGGED has a text");
}

static void test_args(void)
{
    marvin_playout_opts_t o;
    memset(&o, 0, sizeof(o));
    marvin_playout_t *p = NULL;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_ERR_ARG, "size not set");
    o.size = sizeof(o);
    o.source = MARVIN_PLAYOUT_FILE;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_ERR_ARG, "a file without a path");
    marvin_playout_stop(NULL);
    snprintf(o.path, sizeof(o.path), "a.avi");
    o.std = MARVIN_STD_PAL_M;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_ERR_ARG, "PAL-M refused (the ADV7179 has none)");
    o.std = MARVIN_STD_SECAM;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_ERR_ARG, "SECAM refused");
    o.std = MARVIN_STD_PAL;
    o.pedestal = 1;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_ERR_ARG, "the pedestal on PAL refused");
    o.pedestal = 0;
    o.cgms_on = 1;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_ERR_ARG, "CGMS-A on PAL refused");
    o.cgms_on = 0;
    o.chroma_filter = 4;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_ERR_ARG, "a reserved chroma filter refused");
    o.chroma_filter = 0;
    o.source = MARVIN_PLAYOUT_BARS;
    o.loop = 1;
    CHECK(marvin_playout_start(NULL, &o, &p) == MARVIN_ERR_ARG, "--loop with the bars refused");
}

/* MarvinPlayoutAnalog's command line */
static marvin_status_t parse(int argc, const char *const *argv, marvin_playout_cmdline_t *c, char *err)
{
    memset(c, 0, sizeof(*c));
    c->size = sizeof(*c);
    return marvin_playout_parse_args(argc, argv, c, err, 256);
}

static void test_cli(void)
{
    marvin_playout_cmdline_t c;
    char err[256];
    const char *a1[] = { "-d", "usb:1-2", "--std", "NTSC-J", "--output", "svideo", "--pedestal", "on", "--luma-filter",
                         "notch-ntsc", "--chroma-filter", "0.65", "--luma-delay", "148", "--mono", "--no-burst",
                         "--narrow-line", "--black-zero", "--active-video-filter", "--low-power", "--sch-phase", "12",
                         "--cgms", "copy-once", "--volume", "-6", "--duration", "1m30s", "--loop", "--hold", "-1",
                         "--debug", "--quiet", "--log=x.log", "clip.avi" };
    CHECK(parse((int)(sizeof(a1) / sizeof(a1[0])), a1, &c, err) == MARVIN_OK, "parse: everything");
    if (err[0])
        printf("  %s\n", err);
    const marvin_playout_opts_t *o = &c.opts;
    CHECK(o->size == sizeof(*o) && o->source == MARVIN_PLAYOUT_FILE && !strcmp(o->path, "clip.avi") &&
          !strcmp(c.device, "usb:1-2") && !strcmp(c.log_path, "x.log") && c.debug && c.quiet, "general, input");
    CHECK(o->std == MARVIN_STD_NTSC_J && o->output == 2 && o->pedestal == 1 && o->luma_filter == 3 &&
          o->chroma_filter == 1 && o->luma_delay == 2 && o->mono && o->no_burst && o->narrow_line && o->black_zero &&
          o->active_video_filter && o->low_power && o->sch_phase == 12 && o->cgms_on && o->cgms == 0x40,
          "the video settings");
    CHECK(o->volume_steps == 4 && !o->mute_audio && o->seconds == 90 && o->loop && o->hold == -1, "audio, playing");
    const char *a2[] = { "-" };
    CHECK(parse(1, a2, &c, err) == MARVIN_OK && !strcmp(c.opts.path, "-") && c.opts.std == MARVIN_STD_AUTO &&
          c.opts.hold == 0 && c.opts.seconds == 0 && !c.device[0], "stdin, the defaults");
    const char *a3[] = { "--bars", "--std", "pal-60", "--duration=30" };
    CHECK(parse(4, a3, &c, err) == MARVIN_OK && c.opts.source == MARVIN_PLAYOUT_BARS && c.opts.std == MARVIN_STD_PAL_60 &&
          c.opts.seconds == 30, "--bars");
    const char *a4[] = { "--wss", "16:9", "--mute-audio", "a.avi" };
    CHECK(parse(4, a4, &c, err) == MARVIN_OK && c.opts.wss_on && c.opts.wss == 0x7 && c.opts.mute_audio, "--wss 16:9");
    const char *a7[] = { "--field-order", "bff", "a.avi" };
    CHECK(parse(3, a7, &c, err) == MARVIN_OK && c.opts.field_order == 2, "--field-order bff");
    CHECK(parse(0, NULL, &c, err) == MARVIN_OK && c.help, "no arguments: help");
    const char *a5[] = { "a.avi", "-h" };
    CHECK(parse(2, a5, &c, err) == MARVIN_OK && c.help, "-h");
    const char *a6[] = { "--version" };
    CHECK(parse(1, a6, &c, err) == MARVIN_OK && c.version, "--version");
    struct { int n; const char *a[5]; const char *needle; } bad[] = {
        { 1, { "--loop" }, "no INPUT" },
        { 2, { "a.avi", "b.avi" }, "one INPUT" },
        { 2, { "--bars", "a.avi" }, "--bars plays no INPUT" },
        { 2, { "--loop", "-" }, "--loop needs a file" },
        { 2, { "--loop", "--bars" }, "--loop needs a file" },
        { 3, { "--std", "pal-m", "a.avi" }, "cannot make PAL-M" },
        { 3, { "--std", "secam", "a.avi" }, "cannot make SECAM" },
        { 3, { "--std", "hd", "a.avi" }, "pal, pal-n" },
        { 5, { "--std", "pal", "--pedestal", "on", "a.avi" }, "525-line" },
        { 3, { "--bars", "--cgms", "copy-free" }, "--cgms is for 525-line" },
        { 5, { "--std", "ntsc", "--wss", "4:3", "a.avi" }, "--wss is for 625-line" },
        { 5, { "--wss", "4:3", "--cgms", "copy-free", "a.avi" }, "not both" },
        { 3, { "--luma-delay", "100", "a.avi" }, "0, 74, 148 or 222" },
        { 3, { "--volume", "3", "a.avi" }, "-46.5" },
        { 3, { "--hold", "-2", "a.avi" }, "or -1" },
        { 3, { "--duration", "soon", "a.avi" }, "--duration soon" },
        { 2, { "a.avi", "--std" }, "needs a value" },
        { 2, { "--capture", "a.avi" }, "unknown option" },
        { 3, { "--bars", "--hold", "5" }, "--hold is for an INPUT" },
        { 2, { "--mono=1", "a.avi" }, "takes no value" },
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        marvin_status_t r = parse(bad[i].n, bad[i].a, &c, err);
        if (r != MARVIN_ERR_ARG || !strstr(err, bad[i].needle))
            printf("  bad %zu: %d \"%s\" (want \"%s\")\n", i, (int)r, err, bad[i].needle);
        CHECK(r == MARVIN_ERR_ARG && strstr(err, bad[i].needle), "a usage error with its reason");
    }
    const char *h = marvin_playout_help();
    CHECK(strstr(h, "Usage: MarvinPlayoutAnalog") && strstr(h, "\nGeneral:\n") && strstr(h, "\n\nInput:\n") &&
          strstr(h, "\n\nVideo") && strstr(h, "\n\nAudio") && strstr(h, "\n\nPlaying:\n") && strstr(h, "--bars") &&
          !strstr(h, "avsync"), "the help, in sections");
    marvin_playout_status_t st;
    memset(&st, 0, sizeof(st));
    st.state = MARVIN_PLAYOUT_ENDED;
    CHECK(marvin_playout_exit_code(&st, 0) == 0 && marvin_playout_exit_code(&st, 1) == 130, "exit codes 0, 130");
    st.state = MARVIN_PLAYOUT_FAILED;
    st.error = MARVIN_ERR_CODEC;
    CHECK(marvin_playout_exit_code(&st, 1) == 1, "exit code 1: the input");
    st.error = MARVIN_ERR_BUSY;
    CHECK(marvin_playout_exit_code(&st, 0) == 2, "exit code 2: the unit");
    printf("ok the MarvinPlayoutAnalog command line\n");
}

/* marvin_format_playout_status: the CLI's status line */
static void test_format(void)
{
    marvin_playout_status_t st;
    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    char line[512];
    marvin_format_playout_status(&st, line, sizeof(line));
    CHECK(strcmp(line, "Preparing the playout") == 0, "format: preparing");
    st.state = MARVIN_PLAYOUT_PLAYING;
    st.seconds = 83.4;
    st.frames = 2085;
    st.fpga_lines_played = 1303125;
    st.lead_lines = 1234;
    marvin_format_playout_status(&st, line, sizeof(line));
    printf("%s\n", line);
    CHECK(strncmp(line, "PLAY  01:23  2085 frames PAL, repeated 0", 40) == 0 && strstr(line, "lead 1234 lines"),
          "format: playing");
    st.state = MARVIN_PLAYOUT_FAILED;
    snprintf(st.error_text, sizeof(st.error_text), "the picture is 640 x 480");
    marvin_format_playout_status(&st, line, sizeof(line));
    CHECK(strcmp(line, "Playout failed: the picture is 640 x 480") == 0, "format: failed");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    marvin_aplayout_set_hw_factory(make_hw);
    test_format();
    test_args();
    test_cli();
    test_play(0);
    test_play(1);
    test_lead_bounded(0);
    test_lead_bounded(1);
    test_stop();
    test_hold();
    test_bars();
    test_settings();
    test_stdin();
    test_slow_source(0);
    test_slow_source(1);
    test_file(0, 0);
    test_file(1, 0);
    test_file(1, 0.32);   /* the last frame's audio comes after its picture: read it before the end */
    test_file(0, 0.32);
    test_out_failure(1);
    test_out_failure(0);
    test_events_rule();
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("test_marvin_playout: all passed\n");
    return 0;
}
