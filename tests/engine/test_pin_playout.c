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

/* The analog playout API (pin_playout_*, pin_aplayout.c) against a model of an aplay unit: the
 * set-up order and its interlocks (SAA7113 VPO off and read back before PIXOE, the codec out of
 * reset with the AC-link off, the ADV7179 set-up for both outputs), the OUT chunks (16 KiB,
 * alternating EP 0x02 / 0x06, line records parsed back), the test clip for a number of seconds,
 * a file (an uncompressed AVI as the analog capture writes) to its end, a file of another size
 * refused with the reason, stop, and the end state (outputs dark, streams off). */

#include "pin_aplayout.h"
#include "pin_aplay.h"
#include "pin_fpkt.h"
#include "../core/avi_writer.h"
#include "../core/pinnacle_fpkt.h"

#include <libusb-1.0/libusb.h>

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

/* parses the record stream across chunks (pin_aplay's format: A5, flags, seq8, length lo,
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
    M.regs[0] = PIN_FPKT_MAGIC;
    M.regs[1] = PIN_FPKT_DESIGN_APLAY;
    M.saa[0x11] = 0x0c;   /* VPO on, as the decoder's set-up leaves it */
    M.next_ep = PIN_APLAY_EP_A;
    M.last_tl = UINT32_MAX;
    memset(&P, 0, sizeof(P));
}

static int m_setup(void *u) { (void)u; return 0; }
static int m_wr(void *u, uint8_t r, uint8_t v)
{
    (void)u;
    if (r == PIN_APLAY_REG_CTRL && (v & PIN_APLAY_CTRL_PIXOE) && (M.saa[0x11] & 0x08))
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
    if (r == PIN_APLAY_REG_STATUS && n >= 1)
        v[0] = 1;   /* status block version 1 */
    if (r == PIN_APLAY_REG_STATUS && n >= 8) {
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
    if (line == PIN_APLAYOUT_LINE_CODEC_RST && high && (M.regs[PIN_APLAY_REG_CTRL] & PIN_APLAY_CTRL_AC))
        M.codec_released_with_ac = 1;
    if (line == PIN_APLAYOUT_LINE_ENC_RST && !high)
        M.enc_reset = 1;
    return 0;
}
static int m_out_start(void *u, unsigned t, size_t c) { (void)u; (void)t; (void)c; return 0; }

static void parse_byte(uint8_t b)
{
    if (P.left) {
        if (P.tag == PIN_APLAY_TAG_LINE && P.pn < 4)
            P.tl[P.pn] = b;
        P.pn++;
        if (--P.left == 0 && P.tag == PIN_APLAY_TAG_LINE) {
            uint32_t tl = P.tl[0] | P.tl[1] << 8 | P.tl[2] << 16 | (uint32_t)P.tl[3] << 24;
            if (M.last_tl != UINT32_MAX && tl != M.last_tl + 1)
                M.tl_order_bad++;
            M.last_tl = tl;
            M.line_records++;
        }
        return;
    }
    P.h[P.hn++] = b;
    if (P.hn == 1 && b != PIN_APLAY_MAGIC) { P.bad++; P.hn = 0; return; }
    if (P.hn < 5)
        return;
    P.hn = 0;
    if (P.h[2] != P.seq) P.bad++;
    P.seq = (uint8_t)(P.h[2] + 1);
    P.tag = P.h[4] >> 4;
    P.left = P.h[3] | (P.h[4] & 0x0fu) << 8;
    P.pn = 0;
    if (!P.left && P.tag == PIN_APLAY_TAG_LINE)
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
    M.next_ep = ep == PIN_APLAY_EP_A ? PIN_APLAY_EP_B : PIN_APLAY_EP_A;
    if (len != (size_t)PIN_APLAY_DEF_CHUNK * PIN_APLAY_PACKET)
        M.wrong_len++;
    for (size_t i = 0; i < len; i++)
        parse_byte(d[i]);
    if (M.paced && M.last_tl != UINT32_MAX) {
        long long lead = (long long)M.last_tl - (long long)model_tl();
        if (lead > M.lead_max_seen)
            M.lead_max_seen = lead;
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

static int make_hw(const pin_playout_opts_t *o, pin_aplayout_hw_t *hw)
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

static pin_playout_status_t wait_end(pin_playout_t *p, int ms)
{
    pin_playout_status_t st;
    for (int i = 0; i < ms / 10; i++) {
        memset(&st, 0, sizeof(st));
        st.size = sizeof(st);
        pin_playout_get_status(p, &st);
        if (st.state == PIN_PLAYOUT_ENDED || st.state == PIN_PLAYOUT_FAILED)
            break;
        struct timespec ts = { 0, 10000000 };
        nanosleep(&ts, NULL);
    }
    return st;
}

static void test_clip(int ntsc)
{
    model_reset();
    pin_playout_opts_t o;
    memset(&o, 0, sizeof(o));
    o.size = sizeof(o);
    o.source = PIN_PLAYOUT_TEST_CLIP;
    o.ntsc = ntsc;
    o.seconds = 2.0;
    pin_playout_t *p = NULL;
    CHECK(pin_playout_start(NULL, &o, &p) == PIN_OK && p, "start (test clip)");
    pin_playout_status_t st = wait_end(p, 20000);
    CHECK(st.state == PIN_PLAYOUT_ENDED, "ended");
    unsigned want = ntsc ? 60 : 50;
    CHECK(st.frames >= want && st.frames <= want + 1, "2 s of frames");
    CHECK(st.frames_repeated == 0 && st.frames_black == 0, "no underrun stand-ins");
    CHECK(st.ntsc == ntsc, "standard");
    CHECK(!M.pixoe_with_vpo, "PIXOE never while the decoder's VPO is on");
    CHECK(!M.codec_released_with_ac, "codec reset released with the AC-link off");
    CHECK((M.saa[0x11] & 0x08) == 0, "SAA7113 VPO off");
    CHECK(M.enc_reset, "ADV7179 reset");
    CHECK(M.adv[0x01] == 0x10 && M.adv[0x03] == 0x08 && M.adv[0x07] == 0x08, "ADV7179: all DACs, Y / CVBS / C, TR0");
    CHECK(M.adv[0x00] == (ntsc ? 0x00 : 0x05), "ADV7179 MR0 standard");
    CHECK(M.chunks > 0 && M.wrong_ep == 0 && M.wrong_len == 0, "16 KiB chunks alternating EP 0x02 / 0x06");
    unsigned lpf = ntsc ? 525 : 625;
    CHECK(M.line_records >= want * lpf, "a line record per timeline line");
    CHECK(M.tl_order_bad == 0, "timeline lines in order");
    CHECK(P.bad == 0, "the record stream parses (magic, seq8)");
    CHECK(M.regs[PIN_APLAY_REG_CTRL] == 0 && M.regs[0x04] == 0, "outputs dark, streams off at the end");
    pin_playout_stop(p);
}

/* The host's lead is bounded in time (the aplay row's queued_ms, 250 ms), whatever the bytes per
 * line: the coded clip is ~10x smaller than raw, and the byte-sized pool alone let the host run
 * seconds ahead, past the 2 s transfer timeout (700, 2026-12-20). The model plays at the line rate. */
static void test_lead_bounded(int ntsc)
{
    model_reset();
    M.paced = 1;
    M.line_rate = ntsc ? 525.0 * 30000.0 / 1001.0 : 15625.0;
    pin_playout_opts_t o;
    memset(&o, 0, sizeof(o));
    o.size = sizeof(o);
    o.source = PIN_PLAYOUT_TEST_CLIP;
    o.ntsc = ntsc;
    o.seconds = 1.5;
    pin_playout_t *p = NULL;
    CHECK(pin_playout_start(NULL, &o, &p) == PIN_OK && p, "start (paced)");
    pin_playout_status_t st = wait_end(p, 20000);
    CHECK(st.state == PIN_PLAYOUT_ENDED, "ended (paced)");
    CHECK(st.video_bytes_sent * 3 < st.video_bytes_raw, "the clip is coded");
    /* 250 ms of lines, + one chunk's worth and a production batch of slack */
    double ms = M.lead_max_seen * 1000.0 / M.line_rate;
    printf("  lead bound %s: max lead %lld lines (%.0f ms)\n", ntsc ? "NTSC" : "PAL", M.lead_max_seen, ms);
    CHECK(ms < 400.0, "the host's lead stays near queued_ms (not seconds)");
    pin_playout_stop(p);
}

static void test_stop(void)
{
    model_reset();
    pin_playout_opts_t o;
    memset(&o, 0, sizeof(o));
    o.size = sizeof(o);
    o.source = PIN_PLAYOUT_TEST_CLIP;   /* until stopped */
    pin_playout_t *p = NULL;
    CHECK(pin_playout_start(NULL, &o, &p) == PIN_OK, "start");
    pin_playout_status_t st;
    for (int i = 0; i < 500; i++) {
        memset(&st, 0, sizeof(st));
        st.size = sizeof(st);
        pin_playout_get_status(p, &st);
        if (st.state == PIN_PLAYOUT_PLAYING && st.frames > 5)
            break;
        struct timespec ts = { 0, 10000000 };
        nanosleep(&ts, NULL);
    }
    CHECK(st.state == PIN_PLAYOUT_PLAYING, "playing");
    pin_playout_stop(p);
    CHECK(M.regs[PIN_APLAY_REG_CTRL] == 0, "stopped: outputs dark");
}

static void test_file(int video_first, double seconds)
{
    const char *path = "test_pin_playout.avi";
    avi_writer_t *w = avi_open_titled(path, 720, 576, 25, 1, 4, 3, 48000, 2, NULL);
    CHECK(w != NULL, "AVI written");
    if (!w)
        return;
    static uint8_t frame[720 * 576 * 2];
    static int16_t pcm[1920 * 2];
    for (int f = 0; f < 12; f++) {
        for (size_t i = 0; i < sizeof(frame); i += 2) {
            frame[i] = (uint8_t)(16 + f * 10);   /* YUY2: Y first */
            frame[i + 1] = 128;
        }
        for (int i = 0; i < 1920 * 2; i++)
            pcm[i] = (int16_t)(f * 100);
        if (video_first) {
            avi_write_video(w, frame, sizeof(frame));
            avi_write_audio(w, (const uint8_t *)pcm, sizeof(pcm));
        } else {
            avi_write_audio(w, (const uint8_t *)pcm, sizeof(pcm));
            avi_write_video(w, frame, sizeof(frame));
        }
    }
    avi_close(w);

    model_reset();
    pin_playout_opts_t o;
    memset(&o, 0, sizeof(o));
    o.size = sizeof(o);
    o.source = PIN_PLAYOUT_FILE;
    snprintf(o.path, sizeof(o.path), "%s", path);
    o.seconds = seconds;   /* 0.32 s: cut after frame 8 (--playout-time), the rest of the file unread */
    pin_playout_t *p = NULL;
    CHECK(pin_playout_start(NULL, &o, &p) == PIN_OK, "start (file)");
    pin_playout_status_t st = wait_end(p, 20000);
    if (st.state != PIN_PLAYOUT_ENDED)
        printf("file: state %d: %s\n", (int)st.state, st.error_text);
    CHECK(st.state == PIN_PLAYOUT_ENDED, "the file played to its end");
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
    pin_playout_stop(p);
    remove(path);
    if (video_first || seconds > 0)
        return;

    /* another size: refused with the reason */
    w = avi_open_titled(path, 640, 480, 25, 1, 4, 3, 48000, 2, NULL);
    if (w) {
        avi_write_video(w, frame, 640 * 480 * 2);
        avi_close(w);
    }
    model_reset();
    CHECK(pin_playout_start(NULL, &o, &p) == PIN_OK, "start (wrong size)");
    st = wait_end(p, 10000);
    CHECK(st.state == PIN_PLAYOUT_FAILED && st.error == PIN_ERR_CODEC, "refused");
    CHECK(strstr(st.error_text, "640 x 480") != NULL, "says why");
    pin_playout_stop(p);
    remove(path);
}

/* The OUT side fails mid-stream (docs/reference/core-runtime.md#vendor-era-lessons): the producer stops with the reason;
 * an unplugged unit is PIN_ERR_UNPLUGGED, another USB failure PIN_ERR_USB. */
static void test_out_failure(int gone)
{
    model_reset();
    M.fail_after = 20;
    M.fail_gone = gone;
    pin_playout_opts_t o;
    memset(&o, 0, sizeof(o));
    o.size = sizeof(o);
    o.source = PIN_PLAYOUT_TEST_CLIP;   /* until stopped */
    pin_playout_t *p = NULL;
    CHECK(pin_playout_start(NULL, &o, &p) == PIN_OK, "start (failing OUT)");
    pin_playout_status_t st = wait_end(p, 20000);
    CHECK(st.state == PIN_PLAYOUT_FAILED, "the playout fails");
    CHECK(st.error == (gone ? PIN_ERR_UNPLUGGED : PIN_ERR_USB), gone ? "unplugged" : "a USB error");
    CHECK(strstr(st.error_text, gone ? "disconnected" : "transfer failed") != NULL, "says why");
    pin_playout_stop(p);
}

/* the event threads' rule (pinnacle_usb_events_failed): INTERRUPTED / TIMEOUT are no error */
static void test_events_rule(void)
{
    int gone = -1;
    CHECK(!pinnacle_usb_events_failed(0, &gone) && gone == 0, "events: done");
    CHECK(!pinnacle_usb_events_failed(LIBUSB_ERROR_INTERRUPTED, NULL), "events: interrupted (a signal): go on");
    CHECK(!pinnacle_usb_events_failed(LIBUSB_ERROR_TIMEOUT, NULL), "events: timeout: go on");
    CHECK(pinnacle_usb_events_failed(LIBUSB_ERROR_NO_DEVICE, &gone) && gone == 1, "events: no device: stop, gone");
    CHECK(pinnacle_usb_events_failed(LIBUSB_ERROR_IO, &gone) && gone == 0, "events: I/O error: stop");
    CHECK(strcmp(pin_strerror(PIN_ERR_UNPLUGGED), "?") != 0, "PIN_ERR_UNPLUGGED has a text");
}

static void test_args(void)
{
    pin_playout_opts_t o;
    memset(&o, 0, sizeof(o));
    pin_playout_t *p = NULL;
    CHECK(pin_playout_start(NULL, &o, &p) == PIN_ERR_ARG, "size not set");
    o.size = sizeof(o);
    o.source = PIN_PLAYOUT_FILE;
    CHECK(pin_playout_start(NULL, &o, &p) == PIN_ERR_ARG, "a file without a path");
    pin_playout_stop(NULL);
    uint8_t adv[16][2];
    CHECK(pin_aplayout_adv_regs(0, adv, 16) == 11, "ADV7179 set-up: 11 registers");
}

/* pin_format_playout_status: the CLI's status line */
static void test_format(void)
{
    pin_playout_status_t st;
    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    char line[512];
    pin_format_playout_status(&st, line, sizeof(line));
    CHECK(strcmp(line, "Preparing the playout") == 0, "format: preparing");
    st.state = PIN_PLAYOUT_PLAYING;
    st.seconds = 83.4;
    st.frames = 2085;
    st.fpga_lines_played = 1303125;
    st.lead_lines = 1234;
    pin_format_playout_status(&st, line, sizeof(line));
    printf("%s\n", line);
    CHECK(strncmp(line, "PLAY  01:23  2085 frames PAL, repeated 0", 40) == 0 && strstr(line, "lead 1234 lines"),
          "format: playing");
    st.state = PIN_PLAYOUT_ENDED;
    st.seconds = 3661;
    pin_format_playout_status(&st, line, sizeof(line));
    CHECK(strncmp(line, "Playout ended after 1:01:01: ", 29) == 0, "format: ended");
    st.state = PIN_PLAYOUT_FAILED;
    snprintf(st.error_text, sizeof(st.error_text), "the picture is 640 x 480");
    pin_format_playout_status(&st, line, sizeof(line));
    CHECK(strcmp(line, "Playout failed: the picture is 640 x 480") == 0, "format: failed");
    char small[8];
    pin_format_playout_status(&st, small, sizeof(small));
    CHECK(strlen(small) == 7, "format: cut to the buffer");
}

int main(void)
{
    pin_aplayout_set_hw_factory(make_hw);
    test_format();
    test_args();
    test_clip(0);
    test_clip(1);
    test_lead_bounded(0);
    test_lead_bounded(1);
    test_stop();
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
    printf("test_pin_playout: all passed\n");
    return 0;
}
