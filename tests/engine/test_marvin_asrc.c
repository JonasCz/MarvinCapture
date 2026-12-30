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

/* The session's analog source on acap / araw (marvin_asrc_anacap.c) against a model of the unit: the
 * open sequence of fw-acap-capture (identity, SAA7113 CE + set-up, image registers, the codec
 * without a reset when it runs, AC'97), the run (a synthetic acap / araw stream from
 * anacap_synth.h through the USB reader thread, the ring, marvin_anacap, the slots as YUYV + PCM),
 * the controls, the araw coder register, and the image choice (marvin_asrc_use_raw). */

#include "marvin_aplayout.h"
#include "marvin_asrc_anacap.h"
#include "../../src/core/marvin_log.h"
#include "marvin_keepup.h"
#include "marvin_rawsamples.h"
#include "marvin_swdec.h"

#include "anacap_synth.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../src/core/marvin_fs.h"

static int failures;
#define CHECK(c, msg)                                                               \
    do {                                                                            \
        if (!(c)) {                                                                 \
            printf("FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, msg, #c);           \
            failures++;                                                             \
        }                                                                           \
    } while (0)
#define CHECKEQ(a, b, msg)                                                          \
    do {                                                                            \
        long long a_ = (long long)(a), b_ = (long long)(b);                         \
        if (a_ != b_) {                                                             \
            printf("FAIL %s:%d: %s: %lld != %lld\n", __FILE__, __LINE__, msg, a_, b_); \
            failures++;                                                             \
        }                                                                           \
    } while (0)

/* ------------------------------------------------------------------ the unit's model */

typedef struct {
    uint8_t regs[256], saa[256];
    uint16_t ac97[128];
    int design;
    /* the audio route: what happened in which order ("A" / "a" AUDIO on / off, "R" / "r" reader start /
     * stop, "S" / "s" streams on / off) */
    int no_cpu_audio;             /* the unit has no AUDIO op (Deluxe) */
    int audio_reply_lost;         /* AUDIO on works, but its reply does not come */
    int audio_on, direct;         /* now; the reader's route */
    char ev[64];
    unsigned nev;
    unsigned saa_writes, reg_writes, ce_pulses, codec_resets;
    int ce_low;
    int has_enc;                  /* the unit has a video encoder (hw.enc_write) */
    uint8_t enc[256];             /* its registers */
    unsigned enc_writes, enc_resets;
    int enc_rst_low;              /* PD1 as last set (1 = held in reset) */
    uint8_t enc_tr0[4];           /* the last TR0 (07) writes, oldest first */
    uint8_t last_ctrl;            /* register 04 */
    int coder_touched;            /* register 2a was written at all */
    int coder_written;            /* register 2a got a non-zero value */
    /* the stream */
    uint8_t *pk;                  /* packets (ep in pk_ep) */
    uint8_t *pk_ep;
    unsigned *pk_len;
    uint64_t *pk_ms;              /* the packet's time in the stream (live pacing) */
    size_t npk, cap;
    int live;                     /* a unit at its own pace: packets at their stream time, the ring never waits */
    uint64_t vclock;              /* live: the model's stream time (ms, from VCLOCK0), the source's clock
                                   * (marvin_asrc_hw_t.now_ms): the stream time of the packet sent last */
    pthread_t th;
    int running;
    volatile int stop;
    marvin_asrc_data_fn data;
    void *cb;
    int ended;
    volatile int *stop_at_end;    /* set once everything was sent (the model's clock stands still then) */
} model_t;

static model_t M;

static void ev(char c)
{
    if (M.nev + 1 < sizeof(M.ev))
        M.ev[M.nev++] = c;
}

static void collect(void *user, unsigned ep, const uint8_t *pkt, unsigned len, uint64_t now_ms)
{
    (void)user;
    if (M.npk == M.cap) {
        M.cap = M.cap ? M.cap * 2 : 4096;
        M.pk = realloc(M.pk, M.cap * MARVIN_FPKT_SIZE);
        M.pk_ep = realloc(M.pk_ep, M.cap);
        M.pk_ms = realloc(M.pk_ms, M.cap * sizeof(uint64_t));
        M.pk_len = realloc(M.pk_len, M.cap * sizeof(unsigned));
    }
    memcpy(M.pk + M.npk * MARVIN_FPKT_SIZE, pkt, len);
    M.pk_len[M.npk] = len;
    M.pk_ms[M.npk] = now_ms;
    M.pk_ep[M.npk++] = (uint8_t)ep;
}

static int m_setup(void *u) { (void)u; return 0; }
static int m_wr(void *u, uint8_t r, uint8_t v)
{
    (void)u;
    M.regs[r] = v;
    M.reg_writes++;
    if (r == 0x04) {
        if ((v ^ M.last_ctrl) & 1)
            ev(v & 1 ? 'S' : 's');
        M.last_ctrl = v;
    }
    if (r == 0x2a) {
        M.coder_touched = 1;
        M.coder_written |= v != 0;
    }
    if (r == 0x2f && v == 1) {   /* AC'97 write strobe */
        M.ac97[M.regs[0x2c] & 0x7f] = (uint16_t)(M.regs[0x2d] | M.regs[0x2e] << 8);
    }
    return 0;
}
static int m_rd(void *u, uint8_t r, uint8_t *v, unsigned n)
{
    (void)u;
    for (unsigned i = 0; i < n; i++)
        v[i] = M.regs[(uint8_t)(r + i)];
    return 0;
}
static int m_saa_wr(void *u, uint8_t r, uint8_t v) { (void)u; M.saa[r] = v; M.saa_writes++; return 0; }
static int m_saa_rd(void *u, uint8_t r, uint8_t *v) { (void)u; *v = r == 0x1f ? 0x81 : M.saa[r]; return 0; }
static int m_line(void *u, unsigned line, int high)
{
    (void)u;
    if (line == MARVIN_ASRC_LINE_SAA_CE) {
        if (!high) M.ce_low = 1;
        else if (M.ce_low) { M.ce_pulses++; M.ce_low = 0; }
    }
    if (line == MARVIN_ASRC_LINE_CODEC_RST && !high)
        M.codec_resets++;
    if (line == MARVIN_ASRC_LINE_ENC_RST) {
        if (!high) { M.enc_resets++; memset(M.enc, 0, sizeof(M.enc)); }
        M.enc_rst_low = !high;
    }
    return 0;
}
static int m_enc_wr(void *u, uint8_t r, uint8_t v)
{
    (void)u;
    if (M.enc_rst_low)
        return -1;   /* held in reset: no acknowledge */
    M.enc[r] = v;
    M.enc_writes++;
    if (r == 0x07) {
        memmove(M.enc_tr0, M.enc_tr0 + 1, 3);
        M.enc_tr0[3] = v;
    }
    return 0;
}
static int m_fifo(void *u) { (void)u; return 0; }
static int m_audio(void *u, int on, unsigned *max)
{
    (void)u;
    if (on < 2) {
        M.audio_on = on;
        ev(on ? 'A' : 'a');
    }
    if (max)
        *max = 3;
    return on == 1 && M.audio_reply_lost ? -1 : 0;
}

static uint64_t now_ms_(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* The model's clock: what the source times the stream by (its ring stamps, ticks, lag, verdicts), and
 * what the fake decoder's speed and stalls are measured in. So the keep-up verdicts follow the modelled
 * stream, not how busy the test machine is (a full parallel ctest delayed this thread, and the 1.5 s
 * stall showed less lag than it caused). */
#define VCLOCK0 1000u
static uint64_t vnow(void) { return __atomic_load_n(&M.vclock, __ATOMIC_ACQUIRE); }
static uint64_t m_now(void *u) { (void)u; return vnow(); }

static void *m_main(void *a)
{
    (void)a;
    /* the image sends once register 04 says so */
    while (!M.stop && !(M.last_ctrl & 1)) {
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
    uint64_t t0 = now_ms_();
    for (size_t i = 0; i < M.npk && !M.stop; i++) {
        while (M.live && !M.stop && now_ms_() - t0 < M.pk_ms[i]) {
            struct timespec ts = { 0, 1000000 };
            nanosleep(&ts, NULL);
        }
        if (M.live)
            __atomic_store_n(&M.vclock, VCLOCK0 + M.pk_ms[i], __ATOMIC_RELEASE);
        M.data(M.cb, M.pk_ep[i], M.pk + i * MARVIN_FPKT_SIZE, M.pk_len[i]);
    }
    M.ended = 1;
    if (M.stop_at_end)
        *M.stop_at_end = 1;
    return NULL;
}

static int m_reader_start(void *u, unsigned transfers, unsigned bytes, int direct, marvin_asrc_data_fn data, void *cb)
{
    (void)u;
    M.direct = direct;
    ev('R');
    (void)transfers;
    (void)bytes;
    M.data = data;
    M.cb = cb;
    M.stop = 0;
    M.ended = 0;
    M.running = pthread_create(&M.th, NULL, m_main, NULL) == 0;
    return M.running ? 0 : -1;
}
static void m_reader_stop(void *u)
{
    (void)u;
    if (!M.running)
        return;
    M.stop = 1;
    pthread_join(M.th, NULL);
    M.running = 0;
    ev('r');
}
static int m_reader_state(void *u) { (void)u; return 0; }   /* a live unit: never "ended" */
static void m_sleep(void *u, unsigned ms) { (void)u; (void)ms; }
static void m_free(void *u) { (void)u; m_reader_stop(NULL); }

static int make_hw(const marvin_asrc_open_t *o, marvin_asrc_hw_t *hw, char *why, size_t cap)
{
    (void)o;
    (void)why;
    (void)cap;
    memset(hw, 0, sizeof(*hw));
    hw->stream_setup = m_setup;
    hw->reg_write = m_wr;
    hw->reg_read = m_rd;
    hw->saa_write = m_saa_wr;
    hw->saa_read = m_saa_rd;
    hw->enc_write = M.has_enc ? m_enc_wr : NULL;
    hw->line = m_line;
    hw->fifo_reset = m_fifo;
    hw->audio = M.no_cpu_audio ? NULL : m_audio;
    hw->reader_start = m_reader_start;
    hw->reader_stop = m_reader_stop;
    hw->reader_state = m_reader_state;
    hw->sleep_ms = m_sleep;
    hw->free = m_free;
    hw->replay = !M.live;   /* the model sends faster than a unit: the ring waits for room (and the run paces) */
    hw->now_ms = M.live ? m_now : NULL;
    return 0;
}

static void model_reset(int design)
{
    free(M.pk);
    free(M.pk_ep);
    free(M.pk_ms);
    free(M.pk_len);
    memset(&M, 0, sizeof(M));
    M.design = design;
    M.regs[0] = MARVIN_FPKT_MAGIC;
    M.regs[1] = (uint8_t)design;
    M.regs[2] = MARVIN_FPKT_VERSION_ANALOG;
    M.regs[3] = 8;
    M.regs[0x33] = design == MARVIN_FPKT_DESIGN_ARAW ? 0x88 : 0x8b;
    M.regs[0x3e] = design == MARVIN_FPKT_DESIGN_ARAW ? 1 : 2;
    M.regs[0x30] = 0x0d;   /* codec ready, BIT_CLK and LLC running: the codec needs no reset */
    M.vclock = VCLOCK0;
}

/* ------------------------------------------------------------------ the sink */

typedef struct {
    unsigned frames, fresh, black, repeated, damaged, wrong_no;
    uint64_t samples, filled_blocks;
    unsigned stop_after;
    volatile int *stop;
    unsigned ticks;
    int raw;
    int have_t0;
    uint64_t video_t0, audio_t0;   /* device time (sample position) of the first video / audio slot */
    unsigned time_mismatch;        /* a slot whose video and audio device times differ */
    uint64_t last_video_t;
} sink_t;

static int on_video(const marvin_asrc_frame_t *f, void *user)
{
    sink_t *k = user;
    if (!k->frames)
        k->video_t0 = f->device_time;
    k->last_video_t = f->device_time;
    k->frames++;
    if (f->repeated) k->repeated++;
    else if (f->black) k->black++;
    else {
        k->fresh++;
        if (f->damaged) k->damaged++;
        if (!k->raw) {
            /* anacap_synth's rows start with the frame number (UYVY bytes 0-3): YUYV swaps the pairs */
            int64_t no = f->yuyv[1] | f->yuyv[0] << 8 | f->yuyv[3] << 16 | (int64_t)f->yuyv[2] << 24;
            if (no != (int64_t)f->index)
                k->wrong_no++;
        }
    }
    if (k->stop_after && k->frames >= k->stop_after)
        *k->stop = 1;
    return 0;
}

static int on_audio(const marvin_asrc_audio_t *a, void *user)
{
    sink_t *k = user;
    if (!k->have_t0) {
        k->have_t0 = 1;
        k->audio_t0 = a->device_time;
    }
    if (a->device_time != k->last_video_t)
        k->time_mismatch++;
    k->samples += a->samples;
    if (a->padded) k->filled_blocks++;
    return 0;
}

static int on_tick(void *user)
{
    sink_t *k = user;
    k->ticks++;
    return 0;
}

/* ------------------------------------------------------------------ tests */

static void test_choice(void)
{
    char why[256];
    CHECKEQ(marvin_asrc_use_raw(0, 1, 1, 1, 0, why, sizeof(why)), 0, "hardware chosen: acap");
    CHECK(why[0] == 0, "no reason when not chosen");
    CHECKEQ(marvin_asrc_use_raw(1, 1, 1, 1, 0, why, sizeof(why)), 1, "software, S-Video PAL: araw");
    CHECKEQ(marvin_asrc_use_raw(1, 0, 1, 1, 0, why, sizeof(why)), 0, "not offered (phones): acap");
    CHECK(strstr(why, "not offered") != NULL, "says why (platform)");
    CHECKEQ(marvin_asrc_use_raw(1, 1, 0, 1, 0, why, sizeof(why)), 0, "no decoder library: acap");
    CHECK(strstr(why, "not installed") != NULL, "says why (library)");
    CHECKEQ(marvin_asrc_use_raw(1, 1, 1, 0, MARVIN_HW_STD_NTSC, why, sizeof(why)), 1, "software, composite NTSC: araw");
    CHECK(why[0] == 0, "no reason when araw is used");
    static const int other[] = { MARVIN_HW_STD_PAL_M, MARVIN_HW_STD_PAL_N, MARVIN_HW_STD_NTSC_J, MARVIN_HW_STD_SECAM };
    for (size_t i = 0; i < sizeof(other) / sizeof(other[0]); i++) {
        CHECKEQ(marvin_asrc_use_raw(1, 1, 1, 0, other[i], why, sizeof(why)), 0, "other standards: acap");
        CHECK(strstr(why, "PAL-60 only") != NULL, "says why (standard)");
        CHECKEQ(marvin_asrc_raw_standard(other[i]), 0, "not a raw standard");
    }
    CHECKEQ(marvin_asrc_raw_standard(MARVIN_HW_STD_PAL), 1, "PAL raw");
    CHECKEQ(marvin_asrc_raw_standard(MARVIN_HW_STD_NTSC), 1, "NTSC raw");
    CHECKEQ(marvin_asrc_raw_standard(MARVIN_HW_STD_NTSC_443), 1, "NTSC 4.43 raw");
    CHECKEQ(marvin_asrc_raw_standard(MARVIN_HW_STD_PAL_60), 1, "PAL-60 raw");
}

/* ---- what ends or spoils a live run */

static int g_noclock;
static void sink_log(marvin_log_level_t level, const char *msg, void *user)
{
    (void)level;
    (void)user;
    g_noclock += strstr(msg, "clock stands still") != NULL;
}

static uint64_t g_video_until;   /* collect_until: no video packet from this stream time on */
static void collect_until(void *user, unsigned ep, const uint8_t *pkt, unsigned len, uint64_t now_ms)
{
    int audio = ep == MARVIN_AJOIN_EP_AUDIO || (ep == 1 && marvin_ajoin_is_audio(pkt));
    if (audio || now_ms < g_video_until)
        collect(user, ep, pkt, len, now_ms);
}

static marvin_hw_status_t live_run(double secs, double video_secs, int direct, int no_clock, sink_t *k)
{
    model_reset(MARVIN_FPKT_DESIGN_ACAP);
    M.live = 1;
    M.no_cpu_audio = direct;
    asyn_t s;
    asyn_init(&s, 0, 0);
    s.direct = direct;
    if (no_clock)
        s.phase = INT64_MAX / 4;   /* no sample ever comes: the index stays 0 */
    g_video_until = (uint64_t)(video_secs * 1000);
    s.on_packet = collect_until;
    asyn_start(&s);
    asyn_run(&s, (int64_t)(secs * 13500000));
    asyn_pad(&s);
    marvin_asrc_anacap_set_hw_factory(make_hw);
    const marvin_asrc_ops_t *ops = marvin_asrc_anacap_ops();
    marvin_hw_analog_config_t cfg;
    marvin_hw_analog_config_defaults(&cfg);
    cfg.input = MARVIN_HW_INPUT_COMPOSITE;
    cfg.standard = MARVIN_HW_STD_PAL;
    marvin_asrc_open_t o;
    memset(&o, 0, sizeof(o));
    o.cfg = &cfg;
    marvin_anacap_policy_default(&o.policy);
    void *ctx = NULL;
    char why[256] = "";
    memset(k, 0, sizeof(*k));
    CHECKEQ(ops->open(&ctx, &o, why, sizeof(why)), MARVIN_HW_OK, "open (live)");
    if (!ctx)
        return MARVIN_HW_OK;
    volatile int stop = 0;
    k->stop = &stop;
    M.stop_at_end = &stop;   /* reached only if the run does not end by itself */
    marvin_asrc_sink_t sink = { on_video, on_audio, on_tick, k };
    marvin_asrc_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    g_noclock = 0;
    marvin_log_set_sink(sink_log, NULL);
    marvin_hw_status_t st = ops->run(ctx, &sink, &stats, &stop);
    marvin_log_set_sink(NULL, NULL);
    ops->close(ctx);
    marvin_asrc_anacap_set_hw_factory(NULL);
    M.live = 0;
    M.stop_at_end = NULL;
    return st;
}

/* the video stops while the audio goes on: the run ends with the error after 2 s, it does not stand still */
static void test_video_stops(int direct)
{
    sink_t k;
    marvin_hw_status_t st = live_run(4.5, 1.0, direct, 0, &k);
    printf("video stops after 1 s (%s route): status %d at %llu ms, %u frames\n", direct ? "direct" : "CPU", (int)st,
           (unsigned long long)(vnow() - VCLOCK0), k.frames);
    CHECKEQ(st, MARVIN_HW_ERR_USB_TRANSFER, "audio alone: the stream stopped");
    CHECK(vnow() - VCLOCK0 >= 2900 && vnow() - VCLOCK0 < 4000, "... noticed after 2 s");
    CHECK(k.frames >= 15, "the frames before it");
    st = live_run(2.6, 100, direct, 0, &k);
    CHECKEQ(st, MARVIN_HW_OK, "video all the time: no error");
    CHECKEQ(g_noclock, 0, "... and no clock warning");
}

/* the codec's clock is missing: records come, their index stands still: said once */
static void test_no_clock(void)
{
    sink_t k;
    marvin_hw_status_t st = live_run(3.2, 100, 0, 1, &k);
    printf("no audio clock: status %d, %u frames, warnings %d\n", (int)st, k.frames, g_noclock);
    CHECKEQ(st, MARVIN_HW_OK, "no audio clock: the stream runs");
    CHECKEQ(k.frames, 0, "... without frames");
    CHECKEQ(g_noclock, 1, "... and that is said, once");
}

/* AUDIO on whose reply is lost: the start fails, AUDIO goes off all the same */
static void test_audio_reply_lost(void)
{
    model_reset(MARVIN_FPKT_DESIGN_ACAP);
    M.audio_reply_lost = 1;
    marvin_asrc_anacap_set_hw_factory(make_hw);
    const marvin_asrc_ops_t *ops = marvin_asrc_anacap_ops();
    marvin_hw_analog_config_t cfg;
    marvin_hw_analog_config_defaults(&cfg);
    marvin_asrc_open_t o;
    memset(&o, 0, sizeof(o));
    o.cfg = &cfg;
    marvin_anacap_policy_default(&o.policy);
    void *ctx = NULL;
    char why[256] = "";
    M.regs[2] = 1;
    CHECK(ops->open(&ctx, &o, why, sizeof(why)) != MARVIN_HW_OK && strstr(why, "format version 1"),
          "an image of another format version: refused, says why");
    M.regs[2] = MARVIN_FPKT_VERSION_ANALOG;
    CHECKEQ(ops->open(&ctx, &o, why, sizeof(why)), MARVIN_HW_OK, "open");
    if (!ctx)
        return;
    volatile int stop = 0;
    sink_t k;
    memset(&k, 0, sizeof(k));
    k.stop = &stop;
    marvin_asrc_sink_t sink = { on_video, on_audio, on_tick, &k };
    marvin_asrc_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    CHECKEQ(ops->run(ctx, &sink, &stats, &stop), MARVIN_HW_ERR_USB_TRANSFER, "AUDIO on without a reply: no start");
    M.ev[M.nev] = 0;
    CHECK(!M.audio_on && !strcmp(M.ev, "Aa"), "... AUDIO off sent, nothing else started");
    ops->close(ctx);
    marvin_asrc_anacap_set_hw_factory(NULL);
}

/* a dump of another format version: known as an analog dump, refused with a reason */
static void test_old_dump(void)
{
    const char *path = "test_asrc_old_dump.bin";
    for (unsigned version = 1; version <= 2; version++) {
        uint8_t pay[MARVIN_FPKT_PAYLOAD] = { 0 }, pkt[MARVIN_FPKT_SIZE];
        marvin_fpkt_header_t h = { MARVIN_FPKT_ST_VIDEO, MARVIN_FPKT_FLAG_START, MARVIN_FPKT_DESIGN_ARAW, version, 0, 0, 0 };
        marvin_fpkt_build(pkt, &h, pay);
        FILE *f = marvin_fs_fopen(path, "wb");
        CHECK(f != NULL, "dump file");
        if (!f)
            return;
        uint8_t ap[MARVIN_AJOIN_PACKET] = { MARVIN_AJOIN_MARK };
        if (version == 2)
            for (unsigned i = 0; i < 100; i++)
                asyn_dump_packet(f, MARVIN_AJOIN_EP_AUDIO, ap, sizeof(ap), 0);  /* audio first */
        asyn_dump_packet(f, 1, pkt, MARVIN_FPKT_SIZE, 0);
        fclose(f);
        char why[400] = "";
        marvin_asrc_hw_t hw;
        CHECKEQ(marvin_asrc_dump_design(path), MARVIN_FPKT_DESIGN_ARAW, "an analog dump");
        int rc = marvin_asrc_hw_replay(path, &hw, why, sizeof(why));
        if (version == 1) {
            CHECKEQ(rc, -1, "old dump: refused");
            CHECK(strstr(why, "another version") && strstr(why, "record it again"), "... says why");
        } else {
            CHECKEQ(rc, 0, "a dump of this version");
            CHECK(hw.audio == NULL, "a replay has no AUDIO op");
            if (rc == 0)
                hw.free(hw.user);
        }
    }
    marvin_fs_remove(path);
}

/* route: 0 the CPU route, 1 the direct one asked for, 2 a unit without the AUDIO op (Deluxe) */
static void test_acap(int route)
{
    printf("acap, audio route case %d\n", route);
    model_reset(MARVIN_FPKT_DESIGN_ACAP);
    M.no_cpu_audio = route == 2;
    asyn_t s;
    asyn_init(&s, 0, 0);
    s.direct = route != 0;
    s.on_packet = collect;
    asyn_start(&s);
    asyn_run(&s, (int64_t)(40.2 * 625 * 864));
    asyn_pad(&s);

    marvin_asrc_anacap_set_hw_factory(make_hw);
    const marvin_asrc_ops_t *ops = marvin_asrc_anacap_ops();
    marvin_hw_analog_config_t cfg;
    marvin_hw_analog_config_defaults(&cfg);
    cfg.input = MARVIN_HW_INPUT_COMPOSITE;
    cfg.standard = MARVIN_HW_STD_PAL;
    marvin_asrc_open_t o;
    memset(&o, 0, sizeof(o));
    o.cfg = &cfg;
    o.usb_transfers = 16;
    o.usb_transfer_bytes = 8192;
    marvin_anacap_policy_default(&o.policy);
    o.audio_direct = route == 1;
    void *ctx = NULL;
    char why[256] = "";
    CHECKEQ(ops->open(&ctx, &o, why, sizeof(why)), MARVIN_HW_OK, "open (acap)");
    if (!ctx) {
        printf("open: %s\n", why);
        return;
    }
    /* the open sequence of fw-acap-capture */
    CHECKEQ(M.ce_pulses, 1, "SAA7113 CE pulsed once");
    CHECK(M.saa_writes >= 20, "SAA7113 set up");
    CHECKEQ(M.saa[0x02], 0xc0, "composite input (02 = c0)");
    CHECKEQ(M.codec_resets, 0, "a running codec is not reset");
    CHECK(M.regs[0x20] & 0x40, "AC-link gate open");
    CHECKEQ(M.ac97[0x18], 0x8000, "AC'97 set-up (PCM out muted)");
    CHECKEQ(M.ac97[0x10], 0x0808, "line in 0 dB");
    CHECK(!M.audio_on, "AUDIO only while streaming");
    unsigned w = 0, h = 0;
    ops->geometry(ctx, &w, &h);
    CHECK(w == 720 && h == 576, "PAL geometry");

    /* another colour system: 60 Hz ones among themselves only */
    CHECKEQ(ops->set_colour_standard(ctx, MARVIN_HW_STD_NTSC_443), MARVIN_HW_ERR_NOT_READY, "not from PAL");
    CHECKEQ(ops->set_standard(ctx, MARVIN_HW_STD_NTSC), MARVIN_HW_OK, "NTSC");
    uint8_t r08 = M.saa[0x08];
    CHECKEQ(ops->set_colour_standard(ctx, MARVIN_HW_STD_NTSC_443), MARVIN_HW_OK, "NTSC -> NTSC 4.43");
    CHECKEQ(M.saa[0x0e] & 0x70, 0x20, "CSTD 010");
    CHECKEQ(ops->set_colour_standard(ctx, MARVIN_HW_STD_PAL_60), MARVIN_HW_OK, "-> PAL-60");
    CHECKEQ(M.saa[0x0e] & 0x70, 0x10, "CSTD 001");
    CHECKEQ(M.saa[0x08], r08, "the field rate stays");
    marvin_hw_analog_status_t ast;
    CHECKEQ(ops->get_status(ctx, &ast), MARVIN_HW_OK, "status");
    CHECK(ast.colour && ast.sw_std == -1, "RDCAP; no software decoder");
    CHECKEQ(ops->set_standard(ctx, MARVIN_HW_STD_PAL), MARVIN_HW_OK, "back to PAL");

    /* controls */
    CHECKEQ(ops->set_audio_gain(ctx, -60), MARVIN_HW_OK, "audio gain");
    CHECKEQ(M.ac97[0x10], 0x0c0c, "line in -6 dB = 12 steps");
    CHECKEQ(ops->set_input(ctx, MARVIN_HW_INPUT_SVIDEO), MARVIN_HW_OK, "S-Video");
    CHECKEQ(M.saa[0x02], 0xc9, "S-Video input (02 = c9)");
    CHECK(M.regs[0x20] & 0x40, "AC-link gate still open after the image registers");
    marvin_hw_analog_status_t st;
    CHECKEQ(ops->get_status(ctx, &st), MARVIN_HW_OK, "status");
    CHECK(st.locked && !st.is_60hz, "status: locked, 50 Hz");

    /* the run: 30 frames, then stop */
    volatile int stop = 0;
    sink_t k;
    memset(&k, 0, sizeof(k));
    k.stop_after = 30;
    k.stop = &stop;
    marvin_asrc_sink_t sink = { on_video, on_audio, on_tick, &k };
    marvin_asrc_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    CHECKEQ(ops->run(ctx, &sink, &stats, &stop), MARVIN_HW_OK, "run");
    CHECK(k.frames >= 30, "30 frames at least (the held ones come at the end)");
    CHECKEQ(k.repeated + k.damaged + k.wrong_no, 0, "clean: slot k shows frame k");
    CHECKEQ(k.samples, (uint64_t)k.frames * 1920, "1920 samples per PAL frame");
    CHECKEQ(k.filled_blocks, 0, "no audio filled");
    /* AUDIO on before the streams, its reads queued too; at the stop AUDIO off before the streams, the
     * reads (which bring the replies) last */
    M.ev[M.nev] = 0;
    if (strcmp(M.ev, route == 0 ? "ARSasr" : "RSsr"))
        printf("  order: %s\n", M.ev);
    CHECK(!strcmp(M.ev, route == 0 ? "ARSasr" : "RSsr"), "order of start and stop");
    CHECKEQ(M.regs[0x05], route ? MARVIN_FPKT_FX2_EP2_ONLY : 0, "register 05: the audio route");
    CHECKEQ(M.direct, route != 0, "the reader's route");
    CHECK(!M.coder_touched, "acap: register 2a never written (its lines are always coded)");
    int cdc = 0, fq = 0;
    unsigned fifo = 0;
    CHECKEQ(ops->dev_fifo(ctx, &cdc, &fq, &fifo), 0, "device FIFO");
    CHECKEQ(fifo, 5632, "register 33: 11 x 512 bytes");
    CHECK(k.ticks > 0, "ticks");
    CHECKEQ(M.last_ctrl, 0, "streams off after the run");
    CHECKEQ(stats.frames, k.frames, "stats: frames");
    marvin_anacap_stats_t cs;
    int raw = -1;
    CHECKEQ(ops->counters(ctx, &cs, &raw), 0, "counters");
    CHECKEQ(raw, 0, "acap");
    int lg = 0;
    CHECKEQ(ops->live_gain(ctx, &lg), -1, "acap: no automatic gain to show");
    CHECKEQ(cs.slots, k.frames, "counters: slots");
    CHECKEQ(cs.packets_lost, 0, "no packets lost");
    ops->close(ctx);
    marvin_asrc_anacap_set_hw_factory(NULL);
}

/* araw: a fake software decoder (a frame at every 625 x 864 pairs from fd_f0, two bytes per pair) */
static uint64_t fd_bytes, fd_next, fd_f0;
static uint64_t fd_pos;
static unsigned fd_bpp = 2;          /* bytes a pair: 2 S-Video, 1 composite (decimated) */
static double fd_speed;              /* > 0: decodes at this multiple of real time (model time) */
static uint64_t fd_stall_at;         /* > 0: once at this many bytes, stalls fd_stall_ms (a host stall) */
static unsigned fd_stall_ms;
static double fd_busy_until;         /* fd_speed: the model time its work so far takes it to */

/* The decoder busy until model time t: waits for the model's stream to get there (not once the
 * stream is over or stopped: nothing moves the clock then). */
static void fd_wait_model(double t)
{
    while ((double)vnow() < t && !M.stop && !M.ended) {
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
}
static uint8_t fd_frame[720 * 2 * 576];
static mcd_decoder_t *fd_create(const mcd_config_t *c) { (void)c; fd_bytes = 0; fd_next = 1; fd_busy_until = 0; return (mcd_decoder_t *)(uintptr_t)0x10; }
static void fd_destroy(mcd_decoder_t *d) { (void)d; }
/* the first bytes pushed (the raw-sample files must hold the same) */
static uint8_t fd_head[1 << 16];
static size_t fd_head_n;
static int fd_push(mcd_decoder_t *d, const uint8_t *p, size_t n)
{
    (void)d;
    if (fd_head_n < sizeof(fd_head)) {
        size_t k = n < sizeof(fd_head) - fd_head_n ? n : sizeof(fd_head) - fd_head_n;
        memcpy(fd_head + fd_head_n, p, k);
        fd_head_n += k;
    }
    if (fd_stall_at && fd_bytes < fd_stall_at && fd_bytes + n >= fd_stall_at)
        fd_wait_model((double)vnow() + fd_stall_ms);   /* stalls while the stream goes on */
    fd_bytes += n;
    if (fd_speed > 0) {
        /* n bytes take it n / (13.5 M pairs a second * speed), from when it is free: when its last
         * work ended, unless it was idle (waited for data) for longer than a wait overshoots (a
         * coarse sleep must not slow it) */
        double t = (double)vnow();
        double from = fd_busy_until > t - 50 ? fd_busy_until : t;
        fd_busy_until = from + (double)n / fd_bpp / 13500.0 / fd_speed;
        if (fd_busy_until - t >= 5)
            fd_wait_model(fd_busy_until);
    }
    return 0;
}
static int fd_pull(mcd_decoder_t *d, mcd_frame_t *out)
{
    (void)d;
    uint64_t fp = 625u * 864u;
    if (fd_bytes / fd_bpp < fd_f0 + (fd_next + 1) * fp)
        return 0;
    fd_pos = fd_f0 + fd_next * fp;
    fd_next++;
    memset(fd_frame, 0x80, sizeof(fd_frame));
    out->width = 720;
    out->height = 576;
    out->flags = 0;
    out->yuyv = fd_frame;
    out->pair_pos = fd_pos;
    return 1;
}
static int fd_setcfg(mcd_decoder_t *d, const mcd_config_t *c) { (void)d; (void)c; return 0; }

static void test_araw(void)
{
    model_reset(MARVIN_FPKT_DESIGN_ARAW);
    asyn_t s;
    asyn_init(&s, 0, 1);
    s.on_packet = collect;
    asyn_start(&s);
    asyn_run(&s, (int64_t)(20.2 * 625 * 864));
    asyn_pad(&s);
    /* the decoder's frames start where the stream's do (frame 0 begins asyn_raw_frame0 pairs in) */
    fd_f0 = (uint64_t)asyn_raw_frame0(&s);
    uint64_t want_t0 = 0;
    while (asyn_sample_pair(&s, want_t0) < (int64_t)(fd_f0 + 625u * 864u))
        want_t0++;

    marvin_swdec_t lib;
    memset(&lib, 0, sizeof(lib));
    lib.create = fd_create;
    lib.destroy = fd_destroy;
    lib.push = fd_push;
    lib.pull_frame = fd_pull;
    lib.set_config = fd_setcfg;
    mcd_config_t mc;
    memset(&mc, 0, sizeof(mc));
    mc.size = sizeof(mc);

    marvin_asrc_anacap_set_hw_factory(make_hw);
    const marvin_asrc_ops_t *ops = marvin_asrc_anacap_ops();
    marvin_hw_analog_config_t cfg;
    marvin_hw_analog_config_defaults(&cfg);
    cfg.input = MARVIN_HW_INPUT_SVIDEO;
    cfg.standard = MARVIN_HW_STD_PAL;
    marvin_asrc_open_t o;
    memset(&o, 0, sizeof(o));
    o.cfg = &cfg;
    o.raw = 1;
    marvin_anacap_policy_default(&o.policy);
    void *ctx = NULL;
    char why[256] = "";
    CHECK(ops->open(&ctx, &o, why, sizeof(why)) != MARVIN_HW_OK, "araw without the decoder: refused");
    CHECK(strstr(why, "software decoder") != NULL, "says why");
    o.swdec = &lib;
    o.swdec_cfg = &mc;
    o.swdec_auto_gain = 1;
    /* --write-raw-samples: the bytes the decoder gets, split into Y and C */
    const char *rbase = "test_asrc_rawsamples";
    char ry[256], rc[256];
    marvin_rawsamples_paths(rbase, 1, 0, ry, rc, sizeof(ry));
    marvin_fs_remove(ry);
    marvin_fs_remove(rc);
    marvin_rawsamples_t *rs = marvin_rawsamples_new(rbase);
    o.raw_samples = rs;
    fd_head_n = 0;
    CHECKEQ(ops->open(&ctx, &o, why, sizeof(why)), MARVIN_HW_OK, "open (araw)");
    if (!ctx) {
        printf("open: %s\n", why);
        marvin_rawsamples_close(rs);
        return;
    }
    CHECKEQ(M.saa[0x11] & 0x0a, 0x0a, "ADC bypass (0x11 VIPB + OEYC)");
    CHECKEQ(M.saa[0x13], 0, "0x13 = 0");
    CHECKEQ(M.saa[0x03] & 0x04, 0x04, "fixed front-end gain (GAFIX)");
    CHECKEQ(ops->set_input(ctx, MARVIN_HW_INPUT_COMPOSITE), MARVIN_HW_OK, "araw S-Video -> composite");
    CHECKEQ(M.saa[0x02], 0xc0, "composite input (02 = c0)");
    CHECKEQ(M.saa[0x11] & 0x0a, 0x0a, "still ADC bypass");
    CHECKEQ(M.regs[0x20] & 0x08, 0x08, "araw composite: decimated records (20 b3)");
    ops->set_input(ctx, MARVIN_HW_INPUT_SVIDEO);
    CHECKEQ(ops->set_standard(ctx, MARVIN_HW_STD_NTSC), MARVIN_HW_OK, "araw + NTSC: taken (decoder ABI 3)");
    CHECKEQ(ops->set_standard(ctx, MARVIN_HW_STD_PAL_M), MARVIN_HW_ERR_NOT_READY, "araw + PAL-M: refused");
    ops->set_standard(ctx, MARVIN_HW_STD_PAL);

    volatile int stop = 0;
    sink_t k;
    memset(&k, 0, sizeof(k));
    k.stop_after = 12;
    k.stop = &stop;
    k.raw = 1;
    marvin_asrc_sink_t sink = { on_video, on_audio, on_tick, &k };
    marvin_asrc_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    CHECKEQ(ops->run(ctx, &sink, &stats, &stop), MARVIN_HW_OK, "run (araw)");
    CHECK(k.frames >= 12, "12 slots at least");
    CHECK(k.fresh >= 8, "decoded frames reach the slots");
    CHECKEQ(k.samples, (uint64_t)k.frames * 1920, "1920 samples per slot");
    /* the slot grid starts at the decoder's first frame (its frame 1 here: fd_next starts at 1), not
     * at the stream start, so the audio of each slot starts with its picture */
    CHECK(k.video_t0 + 1 >= want_t0 && k.video_t0 <= want_t0 + 1, "slot 0 at the first decoded frame's start");
    CHECKEQ(k.audio_t0, k.video_t0, "the first audio block starts with slot 0");
    CHECKEQ(k.time_mismatch, 0, "every slot's audio and picture at the same device time");
    CHECK(M.coder_written, "the coder register (2a) switched on once the Y / C phase was known");
    marvin_anacap_stats_t cs;
    int raw = 0;
    CHECKEQ(ops->counters(ctx, &cs, &raw), 0, "counters");
    CHECKEQ(raw, 1, "araw");
    CHECK(cs.raw_records > 0 && cs.dec_frames > 0, "raw records, decoder frames");
    /* the automatic gain's value now, for the gain slider while it is disabled (it starts at -3 dB) */
    int live = 99;
    CHECKEQ(ops->live_gain(ctx, &live), 0, "araw + auto gain: a live gain");
    CHECK(live >= -30 && live <= 60, "the live gain is in the slider's range");
    ops->close(ctx);
    marvin_asrc_anacap_set_hw_factory(NULL);

    const marvin_rawsamples_stats_t *rst = marvin_rawsamples_stats(rs);
    CHECK(rst->started && rst->svideo && !rst->ntsc, "raw samples: PAL S-Video");
    CHECKEQ(rst->runs, 1, "raw samples: one run");
    CHECKEQ(rst->samples * 2, fd_bytes, "raw samples: every byte the decoder got");
    CHECKEQ(marvin_rawsamples_close(rs), 0, "raw samples written");
    CHECKEQ(marvin_fs_size(ry), (long long)fd_bytes / 2, "Y file");
    CHECKEQ(marvin_fs_size(rc), (long long)fd_bytes / 2, "C file");
    FILE *fy = marvin_fs_fopen(ry, "rb"), *fc = marvin_fs_fopen(rc, "rb");
    int same = fy && fc;
    for (size_t i = 0; same && i + 1 < fd_head_n; i += 2)
        same = fgetc(fy) == fd_head[i] && fgetc(fc) == fd_head[i + 1];
    CHECK(same, "the files hold the decoder's bytes, Y even, C odd");
    if (fy)
        fclose(fy);
    if (fc)
        fclose(fc);
    marvin_fs_remove(ry);
    marvin_fs_remove(rc);
}

/* araw composite from a unit at its own pace (live: the ring never waits) into a decoder that is
 * slower than real time, or that stalls once (a host stall): the host buffer's verdict
 * (marvin_keepup.h) through the source's hostbuf, the slots. */
typedef struct {
    const marvin_asrc_ops_t *ops;
    void *ctx;
    volatile int *stop;
    sink_t *k;
    int cannot, behind;
    uint64_t t0, cannot_ms;
    marvin_asrc_hostbuf_t at_cannot, last;
} ku_sink_t;

static int ku_tick(void *user)
{
    ku_sink_t *u = user;
    u->k->ticks++;
    marvin_asrc_hostbuf_t hb;
    if (u->ops->hostbuf(u->ctx, &hb) != 0)
        return 0;
    u->last = hb;
    if (hb.state == MARVIN_KEEPUP_BEHIND)
        u->behind = 1;
    if (hb.state == MARVIN_KEEPUP_CANNOT && !u->cannot) {
        u->cannot = 1;
        u->cannot_ms = vnow() - u->t0;   /* stream time */
        u->at_cannot = hb;
        *u->stop = 1;   /* what the session does: the capture ends */
    }
    return 0;
}

static int ku_video(const marvin_asrc_frame_t *f, void *user)
{
    ku_sink_t *u = user;
    return on_video(f, u->k);
}

static int ku_audio(const marvin_asrc_audio_t *a, void *user)
{
    ku_sink_t *u = user;
    return on_audio(a, u->k);
}

static void keepup_run(double seconds, size_t ring, double speed, uint64_t stall_at, unsigned stall_ms, ku_sink_t *u,
                       sink_t *k)
{
    model_reset(MARVIN_FPKT_DESIGN_ARAW);
    M.live = 1;
    asyn_t s;
    asyn_init(&s, 0, 1);
    s.decimated = 1;
    s.on_packet = collect;
    asyn_start(&s);
    asyn_run(&s, (int64_t)(seconds * 25 * 625 * 864));
    asyn_pad(&s);

    marvin_swdec_t lib;
    memset(&lib, 0, sizeof(lib));
    lib.create = fd_create;
    lib.destroy = fd_destroy;
    lib.push = fd_push;
    lib.pull_frame = fd_pull;
    lib.set_config = fd_setcfg;
    mcd_config_t mc;
    memset(&mc, 0, sizeof(mc));
    mc.size = sizeof(mc);
    fd_bpp = 1;
    fd_speed = speed;
    fd_stall_at = stall_at;
    fd_stall_ms = stall_ms;

    marvin_asrc_anacap_set_hw_factory(make_hw);
    const marvin_asrc_ops_t *ops = marvin_asrc_anacap_ops();
    marvin_hw_analog_config_t cfg;
    marvin_hw_analog_config_defaults(&cfg);
    cfg.input = MARVIN_HW_INPUT_COMPOSITE;
    cfg.standard = MARVIN_HW_STD_PAL;
    marvin_asrc_open_t o;
    memset(&o, 0, sizeof(o));
    o.cfg = &cfg;
    o.raw = 1;
    o.swdec = &lib;
    o.swdec_cfg = &mc;
    o.ring_bytes = ring;
    marvin_anacap_policy_default(&o.policy);
    void *ctx = NULL;
    char why[256] = "";
    CHECKEQ(ops->open(&ctx, &o, why, sizeof(why)), MARVIN_HW_OK, "open (araw, live)");
    if (!ctx)
        return;
    volatile int stop = 0;
    memset(k, 0, sizeof(*k));
    k->raw = 1;
    k->stop = &stop;
    k->stop_after = (unsigned)(seconds * 25) - 10;   /* the end of the stream (live: no end of a dump) */
    memset(u, 0, sizeof(*u));
    u->ops = ops;
    u->ctx = ctx;
    u->stop = &stop;
    u->k = k;
    u->t0 = vnow();
    marvin_asrc_sink_t sink = { ku_video, ku_audio, ku_tick, u };
    marvin_asrc_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    CHECKEQ(ops->run(ctx, &sink, &stats, &stop), MARVIN_HW_OK, "run (araw, live)");
    ops->close(ctx);
    marvin_asrc_anacap_set_hw_factory(NULL);
    fd_bpp = 2;
    fd_speed = 0;
    fd_stall_at = 0;
    M.live = 0;
}

static void test_keepup(void)
{
    ku_sink_t u;
    sink_t k;
    /* a decoder at half real time, a 16 MB host buffer (1.1 s of composite): it cannot keep up,
     * said before anything was thrown away, and no slot was repeated up to there */
    keepup_run(2.5, 16u << 20, 0.5, 0, 0, &u, &k);
    printf("slow decoder: cannot keep up after %llu ms: %s; %u slots, %u repeated\n",
           (unsigned long long)u.cannot_ms, u.at_cannot.why, k.frames, k.repeated);
    CHECK(u.cannot, "a decoder at 0.5x: cannot keep up");
    CHECK(u.cannot_ms > 1500 && u.cannot_ms < 2500, "...within ~2 s of stream time (80 % of 16 MB at ~7 MB/s)");
    CHECK(u.at_cannot.lost == 0, "...before a transfer was thrown away");
    CHECK(strstr(u.at_cannot.why, "host buffer") != NULL, "...says why");
    CHECK(k.repeated == 0, "no slot repeated up to the stop");

    /* a fast decoder that stalls 1.5 s (of the model's stream time) once after 0.4 s of input (a host
     * stall), a 32 MB buffer
     * (2.2 s of composite): behind, caught up, every slot a fresh frame, nothing lost */
    keepup_run(2.4, 32u << 20, 0, (uint64_t)(0.4 * 25 * 625 * 864), 1500, &u, &k);
    printf("1.5 s stall: behind %u ms at most, buffer %zu of %zu KiB at most; %u slots, %u fresh, %u repeated, "
           "lost %llu, state at the end %d\n", u.last.max_lag_ms, u.last.max_used >> 10, u.last.cap >> 10,
           k.frames, k.fresh, k.repeated, (unsigned long long)u.last.lost, u.last.state);
    CHECK(!u.cannot, "1.5 s stall: absorbed (never 'cannot')");
    /* the decoder took its last data before the stall and the stream ran on 1.5 s (model time)
     * meanwhile: the first tick after it sees at least that (the tick reads the clock itself and the
     * ring's own fill, so a stall in the tick's own work counts too) */
    CHECK(u.behind && u.last.max_lag_ms >= 1500 && u.last.max_lag_ms < 1800, "1.5 s stall: behind for a while");
    CHECK(u.last.lost == 0, "1.5 s stall: nothing thrown away");
    CHECK(k.repeated == 0 && k.frames >= 48, "1.5 s stall: every slot fresh");
    CHECK(u.last.state == MARVIN_KEEPUP_OK, "1.5 s stall: caught up again");

    /* a stall longer than the host buffer (16 MB: 1.1 s of composite; stalled 1.5 s of stream time):
     * the ring overflows, transfers are thrown away: cannot keep up, said with the loss */
    keepup_run(2.2, 16u << 20, 0, (uint64_t)(0.3 * 25 * 625 * 864), 1500, &u, &k);
    printf("1.5 s stall, 16 MB buffer: cannot after %llu ms: %s, lost %llu\n", (unsigned long long)u.cannot_ms,
           u.at_cannot.why, (unsigned long long)u.at_cannot.lost);
    CHECK(u.cannot, "a stall longer than the buffer: cannot keep up");
    CHECK(u.at_cannot.lost > 0 && strstr(u.at_cannot.why, "host buffer") != NULL, "...transfers lost, says why");
}

/* loop-through (settings [Analog] loop_through): the ADV717x set up as aplay does on acap with a unit
 * that has one, held in reset otherwise and at close */
static void open_enc(int design, int has_enc, int loop, marvin_hw_std_t std, void **ctx)
{
    model_reset(design);
    M.has_enc = has_enc;
    marvin_asrc_anacap_set_hw_factory(make_hw);
    const marvin_asrc_ops_t *ops = marvin_asrc_anacap_ops();
    static marvin_hw_analog_config_t cfg;
    marvin_hw_analog_config_defaults(&cfg);
    cfg.input = MARVIN_HW_INPUT_COMPOSITE;
    cfg.standard = std;
    marvin_asrc_open_t o;
    memset(&o, 0, sizeof(o));
    o.cfg = &cfg;
    o.raw = design == MARVIN_FPKT_DESIGN_ARAW;
    o.loop_through = loop;
    o.usb_transfers = 16;
    o.usb_transfer_bytes = 8192;
    marvin_anacap_policy_default(&o.policy);
    static const marvin_swdec_t dummy;  /* araw needs a decoder library to open; never run here */
    static mcd_config_t mcd;
    o.swdec = o.raw ? &dummy : NULL;
    o.swdec_cfg = o.raw ? &mcd : NULL;
    char why[256] = "";
    *ctx = NULL;
    CHECKEQ(ops->open(ctx, &o, why, sizeof(why)), MARVIN_HW_OK, "open");
    if (!*ctx)
        printf("open: %s\n", why);
}

static void test_loop_through(void)
{
    const marvin_asrc_ops_t *ops = marvin_asrc_anacap_ops();
    uint8_t pal[16][2], nts[16][2];
    size_t np = marvin_aplayout_adv_regs(0, pal, 16), nn = marvin_aplayout_adv_regs(1, nts, 16);
    void *ctx;

    /* a 700: acap, on */
    open_enc(MARVIN_FPKT_DESIGN_ACAP, 1, 1, MARVIN_HW_STD_PAL, &ctx);
    if (ctx) {
        CHECKEQ(M.enc_resets, 1, "encoder reset pulsed");
        CHECKEQ(M.enc_rst_low, 0, "encoder out of reset");
        for (size_t i = 0; i < np; i++)
            if (pal[i][0] != 0x07)
                CHECKEQ(M.enc[pal[i][0]], pal[i][1], "PAL register as aplay's");
        CHECKEQ(M.enc[0x01], 0x10, "MR1: DACs on");
        CHECKEQ(M.enc_tr0[2], 0x88, "TR0 toggle: 88");
        CHECKEQ(M.enc_tr0[3], 0x08, "TR0 toggle: then 08");
        CHECKEQ(ops->set_standard(ctx, MARVIN_HW_STD_NTSC), MARVIN_HW_OK, "to NTSC");
        for (size_t i = 0; i < nn; i++)
            if (nts[i][0] != 0x07)
                CHECKEQ(M.enc[nts[i][0]], nts[i][1], "NTSC register as aplay's");
        ops->close(ctx);
        CHECKEQ(M.enc_rst_low, 1, "close: encoder held in reset (outputs dark)");
    }
    /* the setting off: held in reset, never written */
    open_enc(MARVIN_FPKT_DESIGN_ACAP, 1, 0, MARVIN_HW_STD_PAL, &ctx);
    if (ctx) {
        CHECKEQ(M.enc_rst_low, 1, "off: held in reset");
        CHECKEQ(M.enc_writes, 0, "off: no encoder writes");
        ops->close(ctx);
    }
    /* a 500 (no encoder): the line is never touched */
    open_enc(MARVIN_FPKT_DESIGN_ACAP, 0, 1, MARVIN_HW_STD_PAL, &ctx);
    if (ctx) {
        CHECKEQ(M.enc_resets, 0, "no encoder: PD1 untouched");
        ops->close(ctx);
        CHECKEQ(M.enc_resets, 0, "no encoder: PD1 untouched at close");
    }
    /* araw: the bus carries raw samples, so the encoder is held in reset */
    open_enc(MARVIN_FPKT_DESIGN_ARAW, 1, 1, MARVIN_HW_STD_PAL, &ctx);
    if (ctx) {
        CHECKEQ(M.enc_rst_low, 1, "araw: held in reset");
        CHECKEQ(M.enc_writes, 0, "araw: no encoder writes");
        ops->close(ctx);
    }
}

int main(void)
{
    test_choice();
    test_loop_through();
    test_old_dump();
    test_acap(0);
    test_acap(1);
    test_acap(2);
    test_araw();
    test_audio_reply_lost();
    test_video_stops(0);
    test_video_stops(1);
    test_no_clock();
    test_keepup();
    free(M.pk);
    free(M.pk_ep);
    free(M.pk_ms);
    free(M.pk_len);
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("test_marvin_asrc: all passed\n");
    return 0;
}
