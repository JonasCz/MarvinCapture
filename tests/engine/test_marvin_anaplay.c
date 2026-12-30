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

/* marvin_anaplay (aplay playout feed, docs/reference/analog-engine.md) through marvin_aplay's model of
 * the FPGA's OUT path: every timeline line once, in order, with exactly A(TL) .. A(TL + 1) - 1
 * of the PCM and, on content lines, the right row of the right frame (PAL, NTSC field order);
 * production gating and underruns (repeated / black frames, silence whose samples are skipped
 * later so the audio stays in place); status counter extension; the flash-and-beep clip and its
 * checker, alone and in a loopback: aplay feed -> FPGA model -> (wire, with a delay) -> acap
 * record stream -> marvin_anacap -> checker. */

#include "marvin_anacap.h"
#include "marvin_anaplay.h"
#include "anacap_synth.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)
#define CHECKEQ(a, b, msg)                                                                   \
    do {                                                                                     \
        long long _a = (long long)(a), _b = (long long)(b);                                  \
        if (_a != _b) {                                                                      \
            printf("FAIL %s:%d: %s: %lld != %lld\n", __FILE__, __LINE__, msg, _a, _b);       \
            g_failures++;                                                                    \
        }                                                                                    \
    } while (0)

/* ------------------------------------------------------------------ FPGA model side */

typedef struct {
    marvin_aplay_model_t m;
    int ntsc;
    uint64_t next_tl;          /* expected */
    int other_order;   /* marvin_anaplay_set_field_order: not the standard's own */
    int order_ok;
    uint64_t lines;
    uint64_t sample;           /* next sample index expected */
    int samples_ok;
    int pix_ok;
    uint64_t content_lines;
    /* per frame: the luma of the first content pixel, for the loopback */
    uint8_t luma[4096];
    int16_t *pcm;              /* every sample played */
    size_t pcm_cap;
    int check_values;          /* samples = sample_value(k), pixels = pix_value(frame, row) */
    uint64_t check_from_tl;    /* ... from this line on */
    marvin_anaplay_config_t cfg;
} model_t;

static int16_t sample_value(uint64_t k)
{
    return (int16_t)(1 + k % 30011);
}

static void frame_content(int64_t f, unsigned w, unsigned h, uint8_t *d)
{
    for (unsigned r = 0; r < h; r++) {
        uint8_t *p = d + (size_t)r * w * 2;
        for (unsigned i = 0; i < w * 2; i++)
            p[i] = (uint8_t)(16 + (unsigned)(f * 5 + r + i) % 200);
        p[0] = (uint8_t)(f + 1);
        p[1] = (uint8_t)(r % 200 + 1);   /* never 0x00 / 0xff (the FPGA clips those) */
        p[2] = (uint8_t)(r / 200 + 1);
    }
}

/* the row a frame line maps to (same rule as marvin_anaplay, written out again) */
static int row_of(const marvin_anaplay_config_t *c, unsigned L)
{
    for (unsigned fi = 0; fi < 2; fi++)
        if (L >= c->win.first[fi] && L <= c->win.last[fi]) {
            unsigned idx = L - c->win.first[fi];
            return (int)(fi == c->top_field ? 2 * idx : 2 * idx + 1);
        }
    return -1;
}

static void model_line(void *user, uint32_t tl, const int16_t *lr, size_t n, const uint8_t *pix, size_t npix)
{
    model_t *m = user;
    if (tl != (uint32_t)m->next_tl)
        m->order_ok = 0;
    uint64_t T = m->next_tl++;
    m->lines++;
    uint64_t a0 = marvin_aplay_sample_index(m->ntsc, T), a1 = marvin_aplay_sample_index(m->ntsc, T + 1);
    if (a0 != m->sample || n != a1 - a0)
        m->samples_ok = 0;
    for (size_t i = 0; i < n; i++) {
        uint64_t k = a0 + i;
        if (m->check_values && T >= m->check_from_tl && (lr[2 * i] != sample_value(k) || lr[2 * i + 1] != (int16_t)-sample_value(k)))
            m->samples_ok = 0;
        if (m->pcm && k < m->pcm_cap) {
            m->pcm[2 * k] = lr[2 * i];
            m->pcm[2 * k + 1] = lr[2 * i + 1];
        }
    }
    m->sample = a1;
    unsigned lpf = marvin_aplay_lpf(m->ntsc);
    uint64_t f = T / lpf;
    unsigned L = (unsigned)(T % lpf) + 1;
    int row = row_of(&m->cfg, L);
    uint64_t shown = f;   /* the frame this line's picture is from */
    if (m->other_order && f && L >= m->cfg.win.first[0] && L <= m->cfg.win.last[0])
        shown = f - 1;
    if (row < 0) {
        if (npix)
            m->pix_ok = 0;
        return;
    }
    m->content_lines++;
    if (npix != 1440) {
        m->pix_ok = 0;
        return;
    }
    if (f < 4096 && row == 0)
        m->luma[f] = pix[2 * 100 + 1];
    if (m->check_values && T >= m->check_from_tl) {
        /* frame_content clipped like the FPGA (no 0x00 / 0xff there anyway) */
        if (pix[0] != (uint8_t)(shown + 1) || pix[1] != (uint8_t)(row % 200 + 1) || pix[2] != (uint8_t)(row / 200 + 1))
            m->pix_ok = 0;
    }
}

static void to_model(void *user, int ep, const uint8_t *data, size_t len)
{
    model_t *m = user;
    marvin_aplay_model_feed(&m->m, ep, data, len);
}

static void model_init(model_t *m, int ntsc)
{
    memset(m, 0, sizeof(*m));
    m->ntsc = ntsc;
    m->order_ok = m->samples_ok = m->pix_ok = 1;
    marvin_aplay_model_config_t mc;
    memset(&mc, 0, sizeof(mc));
    mc.on_line = model_line;
    mc.user = m;
    marvin_aplay_model_init(&m->m, &mc);
}

static marvin_anaplay_t *mk_play(model_t *m, int ntsc)
{
    marvin_anaplay_config_default(&m->cfg, ntsc);
    m->cfg.writer.on_chunk = to_model;
    m->cfg.writer.user = m;
    return marvin_anaplay_new(&m->cfg);
}

static void push_frame_and_audio(marvin_anaplay_t *p, int ntsc, uint64_t f)
{
    static uint8_t fr[720 * 2 * 576];
    static int16_t pcm[2 * 1920];
    unsigned h = ntsc ? 480 : 576;
    frame_content((int64_t)f, 720, h, fr);
    CHECKEQ(marvin_anaplay_push_frame(p, fr, 1440), 0, "push frame");
    uint64_t s0 = marvin_anaplay_frame_sample(ntsc, f), s1 = marvin_anaplay_frame_sample(ntsc, f + 1);
    for (uint64_t k = s0; k < s1; k++) {
        pcm[2 * (k - s0)] = sample_value(k);
        pcm[2 * (k - s0) + 1] = (int16_t)-sample_value(k);
    }
    CHECKEQ(marvin_anaplay_push_audio(p, pcm, (unsigned)(s1 - s0)), s1 - s0, "push audio");
}

/* ------------------------------------------------------------------ tests */

static void test_round_trip(int ntsc, int other_order)
{
    model_t m;
    model_init(&m, ntsc);
    m.check_values = 1;
    marvin_anaplay_t *p = mk_play(&m, ntsc);
    CHECK(p != NULL, "new");
    m.other_order = other_order;
    marvin_anaplay_set_field_order(p, other_order ? !ntsc : ntsc);
    unsigned lpf = ntsc ? 525 : 625, frames = 20;
    for (uint64_t f = 0; f < frames; f++) {
        if (f % 4 == 0)
            for (uint64_t g = f; g < f + 4 && g < frames; g++)
                push_frame_and_audio(p, ntsc, g);
        marvin_anaplay_produce(p, 100000, 0);
    }
    CHECKEQ(marvin_anaplay_produce(p, 100000, 0), 0, "nothing more without frames");
    marvin_anaplay_flush(p);
    const marvin_anaplay_stats_t *s = marvin_anaplay_stats(p);
    CHECKEQ(s->tl, frames * lpf, "TL after the frames");
    CHECKEQ(m.lines, frames * lpf, "every line reached the FPGA model");
    CHECK(m.order_ok, "lines in TL order");
    CHECK(m.samples_ok, "each line carries exactly A(TL) .. A(TL+1)-1, values as pushed");
    CHECK(m.pix_ok, "content lines carry their frame's row; others no video");
    CHECKEQ(m.content_lines, frames * (ntsc ? 480 : 576), "content lines");
    CHECKEQ(m.sample, marvin_anaplay_frame_sample(ntsc, frames), "samples = frames x spf");
    CHECKEQ(s->samples_silence + s->frames_repeated + s->frames_black, 0, "no underrun");
    CHECKEQ(m.m.err, 0, "no framing error in the model");
    /* video coding is on (lossless: pix_ok above compares every byte after the model's decoder) */
    CHECKEQ(s->video_bytes_raw, (uint64_t)frames * (ntsc ? 480 : 576) * 1440, "video bytes counted");
    CHECK(s->video_bytes_sent < s->video_bytes_raw, "video coded smaller");
    CHECK(m.m.lines_coded > 0, "coded lines decoded by the model");
    printf("  round trip %s: video %.2fx (lines raw %llu, 1-D %llu, 2-D %llu)\n", ntsc ? "NTSC" : "PAL",
           (double)s->video_bytes_raw / (double)s->video_bytes_sent, (unsigned long long)s->video_lines_raw,
           (unsigned long long)s->video_lines_1d, (unsigned long long)s->video_lines_2d);
    marvin_anaplay_free(p);
    marvin_aplay_model_free(&m.m);
}

static void test_underrun(void)
{
    model_t m;
    model_init(&m, 0);
    m.check_values = 0;
    marvin_anaplay_t *p = mk_play(&m, 0);
    push_frame_and_audio(p, 0, 0);
    push_frame_and_audio(p, 0, 1);
    CHECKEQ(marvin_anaplay_produce(p, 100000, 0), 2 * 625, "two frames made, then it waits");
    /* frame 2 missing, its audio half there: underrun allowed */
    static int16_t pcm[2 * 1920];
    for (unsigned i = 0; i < 960; i++) {
        pcm[2 * i] = sample_value(3840 + i);
        pcm[2 * i + 1] = (int16_t)-sample_value(3840 + i);
    }
    marvin_anaplay_push_audio(p, pcm, 960);
    CHECKEQ(marvin_anaplay_produce(p, 625, 1), 625, "frame 2 made as an underrun");
    const marvin_anaplay_stats_t *s = marvin_anaplay_stats(p);
    CHECKEQ(s->frames_repeated, 1, "frame 2 = frame 1 again");
    CHECKEQ(s->samples_silence, 960, "960 samples of silence");
    /* the app catches up: frame 2's late audio half is skipped, frame 3 plays its own samples */
    for (unsigned i = 0; i < 960; i++) {
        pcm[2 * i] = sample_value(3840 + 960 + i);
        pcm[2 * i + 1] = (int16_t)-sample_value(3840 + 960 + i);
    }
    CHECKEQ(marvin_anaplay_push_audio(p, pcm, 960), 960, "taken (skipped)");
    CHECKEQ(s->samples_dropped, 960, "skipped after the silence");
    push_frame_and_audio(p, 0, 3);
    m.check_values = 1;
    m.check_from_tl = 3 * 625;   /* the model gets whole chunks: frame 2's tail comes with frame 3 */
    CHECKEQ(marvin_anaplay_produce(p, 100000, 0), 625, "frame 3");
    CHECK(m.samples_ok, "frame 3's samples in place after the underrun");
    CHECK(m.order_ok, "order");
    /* black on underrun before any frame */
    marvin_anaplay_start(p);
    marvin_aplay_model_reset(&m.m);
    m.next_tl = 0;
    m.sample = 0;
    m.check_values = 0;
    CHECKEQ(marvin_anaplay_produce(p, 625, 1), 625, "underrun from the start");
    CHECKEQ(marvin_anaplay_stats(p)->frames_black, 1, "black frame");
    /* queue limits */
    static uint8_t fr[720 * 2 * 576];
    unsigned ok = 0;
    for (unsigned i = 0; i < 10; i++)
        ok += marvin_anaplay_push_frame(p, fr, 1440) == 0;
    CHECKEQ(ok, 8, "frames_max 8");
    CHECKEQ(marvin_anaplay_stats(p)->frames_dropped, 2, "2 refused");
    marvin_anaplay_free(p);
    marvin_aplay_model_free(&m.m);
}

static void test_status(void)
{
    model_t m;
    model_init(&m, 0);
    marvin_anaplay_t *p = mk_play(&m, 0);
    for (int f = 0; f < 4; f++)
        push_frame_and_audio(p, 0, (uint64_t)f);
    marvin_anaplay_produce(p, 100000, 0);
    marvin_aplay_status_t st;
    memset(&st, 0, sizeof(st));
    st.tl = 1000;
    st.lines_played = 990;
    st.lines_underrun = 10;
    marvin_anaplay_status(p, &st);
    const marvin_anaplay_stats_t *s = marvin_anaplay_stats(p);
    CHECKEQ(s->fpga_tl, 1000, "TL");
    CHECKEQ(s->lead_lines, 2500 - 1000, "lead");
    /* counters wrap: TL 24 bits, the event counters 16 */
    uint64_t tl = 1000, played = 990;
    for (int i = 0; i < 300; i++) {
        tl += 60000;
        played += 60000;
        st.tl = (uint32_t)(tl & 0xffffff);
        st.lines_played = (uint32_t)(played & 0xffff);
        st.lines_underrun = 10;
        marvin_anaplay_status(p, &st);
    }
    CHECKEQ(s->fpga_tl, tl, "TL extended over 24-bit wraps");
    CHECKEQ(s->fpga_played, played, "played extended over 16-bit wraps");
    CHECKEQ(s->fpga_underrun, 10, "underrun unchanged");
    marvin_anaplay_free(p);
    marvin_aplay_model_free(&m.m);
}

/* ---- the A/V sync clip (flash and beep): the checker's stimulus here (the playout no longer plays it;
 * the image's own flash-and-beep source, register 21 = 0x23, is what a bench checks) ----
 *
 * Every `period` frames one white frame (Y 235) and, starting at exactly its first sample, a
 * 1 kHz sine (amplitude `amp`) for `beep_frames` frames' worth of samples; else black and
 * silence. Through aplay -> cable -> acap the offset between the beep's onset and the flash
 * frame's start is the A/V offset of the chain (+ the codec's DAC / ADC delay, ~1 ms (guess)). */

typedef struct {
    int ntsc;
    unsigned period;           /* frames (50) */
    unsigned first;            /* first flash frame (10) */
    unsigned beep_frames;      /* 1 */
    int amp;                   /* 8192 (-12 dBFS) */
    unsigned width, height;
} marvin_avsync_gen_t;


static void marvin_avsync_gen_default(marvin_avsync_gen_t *g, int ntsc)
{
    memset(g, 0, sizeof(*g));
    g->ntsc = ntsc ? 1 : 0;
    g->period = 50;
    g->first = 10;
    g->beep_frames = 1;
    g->amp = 8192;
    g->width = 720;
    g->height = ntsc ? 480 : 576;
}

static int marvin_avsync_is_flash(const marvin_avsync_gen_t *g, uint64_t f)
{
    return f >= g->first && g->period && (f - g->first) % g->period == 0;
}

static void marvin_avsync_frame(const marvin_avsync_gen_t *g, uint64_t f, uint8_t *uyvy, unsigned stride)
{
    uint8_t y = marvin_avsync_is_flash(g, f) ? 235 : 16;
    for (unsigned r = 0; r < g->height; r++) {
        uint8_t *d = uyvy + (size_t)r * stride;
        for (unsigned i = 0; i < g->width; i++) {
            d[2 * i] = 0x80;
            d[2 * i + 1] = y;
        }
        /* a frame counter in the top-left corner (8 x 2-pixel cells, binary), not part of the
         * mean luma test in practice (16 pixels of 720 x 576) */
        if (r < 8)
            for (unsigned b = 0; b < 8 && 2 * b + 1 < g->width; b++) {
                uint8_t v = ((f >> b) & 1) ? 180 : 40;
                d[4 * b + 1] = v;
                d[4 * b + 3] = v;
            }
    }
}

static unsigned marvin_avsync_audio(const marvin_avsync_gen_t *g, uint64_t f, int16_t *pcm, unsigned cap)
{
    uint64_t s0 = marvin_anaplay_frame_sample(g->ntsc, f), s1 = marvin_anaplay_frame_sample(g->ntsc, f + 1);
    unsigned n = (unsigned)(s1 - s0);
    if (n > cap)
        n = cap;
    /* the last flash frame at or before f */
    int64_t fl = -1;
    if (g->period && f >= g->first)
        fl = (int64_t)(f - (f - g->first) % g->period);
    uint64_t b0 = fl >= 0 ? marvin_anaplay_frame_sample(g->ntsc, (uint64_t)fl) : 0;
    uint64_t b1 = fl >= 0 ? marvin_anaplay_frame_sample(g->ntsc, (uint64_t)fl + g->beep_frames) : 0;
    for (unsigned i = 0; i < n; i++) {
        uint64_t s = s0 + i;
        int16_t v = 0;
        if (fl >= 0 && s >= b0 && s < b1)
            v = (int16_t)lrint(g->amp * sin(2.0 * 3.14159265358979323846 * (double)(s - b0) / 48.0));
        pcm[2 * i] = v;
        pcm[2 * i + 1] = v;
    }
    return n;
}

static void test_avsync_direct(int ntsc)
{
    marvin_avsync_gen_t g;
    marvin_avsync_gen_default(&g, ntsc);
    marvin_avsync_check_t c;
    marvin_avsync_check_init(&c);
    static uint8_t fr[720 * 2 * 576];
    static int16_t pcm[2 * 1920];
    unsigned frames = 260;
    for (uint64_t f = 0; f < frames; f++) {
        marvin_avsync_frame(&g, f, fr, 1440);
        marvin_avsync_check_frame(&c, fr, 720, g.height, 1440, (int64_t)marvin_anaplay_frame_sample(ntsc, f));
        unsigned n = marvin_avsync_audio(&g, f, pcm, 1920);
        marvin_avsync_check_audio(&c, marvin_anaplay_frame_sample(ntsc, f), pcm, n);
    }
    marvin_avsync_result_t r;
    marvin_avsync_check_result(&c, &r);
    CHECKEQ(r.flashes, 5, "flashes 10, 60, 110, 160, 210");
    CHECKEQ(r.pairs, 5, "all paired");
    CHECK(r.min == 0 && r.max == 0, "offset 0");
    printf("  avsync direct %s: %u pairs, offset %.2f samples (%.3f ms)\n", ntsc ? "NTSC" : "PAL", r.pairs, r.mean,
           r.mean_ms);
}

/* ---- the bench's failure modes (round 13, 2026-12-19: aplay source 23 through composite + audio
 * into a 500, acap): the old checker counted 25 beeps for 15 flashes and paired single full-scale
 * spikes with flashes up to 0.8 s away (mean -47.7 ms, min -38781, max +32587 samples). The real
 * capture: the beep on R only (L silent; crossed / one-sided cables), a 1 kHz square of +-2950 with
 * the ADC filter's pre-ringing (35, -200, then 2376, 3361, ~2950), one frame long; noise +-30; a
 * capture that starts inside a beep; "black" frames that are a counter pattern of mean luma 89-128.
 * Here also: a continuous tone on the other channel, beeps longer than a frame, a missing beep and
 * a stray one. ---- */

typedef struct {
    int64_t d;                 /* beep onset - flash start (samples) */
    unsigned beep_len;         /* samples */
    int other_tone;            /* L: a continuous 1 kHz tone (else silence + noise) */
    int drop_beep;             /* this flash (index) has no beep (-1: none) */
    int64_t stray;             /* a beep at this sample with no flash (0: none) */
} real_t;

static uint32_t g_lcg = 12345;
static int noise(int a)
{
    g_lcg = g_lcg * 1103515245u + 12345u;
    return (int)((g_lcg >> 16) % (unsigned)(2 * a + 1)) - a;
}

/* the beep's sample k (0 = onset: the last sample before the step) */
static int beep_sample(int64_t k)
{
    if (k == -1)
        return 35;
    if (k == 0)
        return -200;
    if (k == 1)
        return 2376;
    if (k == 2)
        return 3361;
    return ((k - 1) / 24) % 2 ? -2950 : 2950;
}

static void test_avsync_real(const real_t *t, const char *name)
{
    marvin_avsync_check_t *c = malloc(sizeof(*c));
    marvin_avsync_check_init(c);
    static uint8_t fr[720 * 2 * 576];
    static int16_t pcm[2 * 1920];
    const unsigned frames = 760, first_flash = 49, period = 50;
    const int64_t base = 678;  /* capture sample of frame 0's start */
    /* single-sample spikes, some within the pairing window of a flash (they made today's wild
     * pairs), one in each channel */
    static const int64_t spike_at[] = { 20000, 94758 - 5000, 94758 + 9000, 379517, 799346, 978745, 1065771,
                                        1111978, 1131995, 1223586, 1267752, 1402948 };
    unsigned nspike = (unsigned)(sizeof(spike_at) / sizeof(spike_at[0]));
    unsigned nflash = 0, nbeep_expect = 0;
    for (unsigned f = 0; f < frames; f++) {
        int flash = f >= first_flash && (f - first_flash) % period == 0;
        /* video: a counter pattern whose brightness changes every frame (top half 60..165, bottom 150),
         * or the white flash */
        for (unsigned r = 0; r < 576; r++) {
            uint8_t y = flash ? 235 : (uint8_t)(r < 288 ? 60 + (f % 8) * 15 : 150);
            uint8_t *d = fr + (size_t)r * 1440;
            for (unsigned i = 0; i < 720; i++) {
                d[2 * i] = 0x80;
                d[2 * i + 1] = y;
            }
        }
        int64_t pos = base + (int64_t)f * 1920;
        marvin_avsync_check_frame(c, fr, 720, 576, 1440, pos);
        nflash += flash;
        /* audio of this frame */
        for (unsigned i = 0; i < 1920; i++) {
            int64_t s = pos + i;
            int l = noise(9), r = noise(30);
            if (t->other_tone)
                l = (int)(3000 * sin(2.0 * 3.14159265358979323846 * (double)s / 48.0));
            /* the beeps: the last flash at or before (s - d) */
            for (int64_t k = 0; k <= (int64_t)(frames / period) + 1; k++) {
                int64_t fl = (int64_t)first_flash + (k - 1) * (int64_t)period;   /* k = 0: before the capture */
                int64_t on = base + fl * 1920 + t->d;
                if (k > 0 && (int)(k - 1) == t->drop_beep)
                    continue;
                if (s >= on - 1 && s < on + (int64_t)t->beep_len)
                    r = beep_sample(s - on);
            }
            if (t->stray && s >= t->stray - 1 && s < t->stray + 1920)
                r = beep_sample(s - t->stray);
            for (unsigned k = 0; k < nspike; k++)
                if (s == spike_at[k]) {
                    r = (k % 4) ? 32767 : 16385;
                    if (k == 3 || k == 7)
                        l = 32767;
                }
            pcm[2 * i] = (int16_t)l;
            pcm[2 * i + 1] = (int16_t)r;
        }
        /* fed in two uneven pieces (the checker runs across calls) */
        marvin_avsync_check_audio(c, (uint64_t)pos, pcm, 700);
        marvin_avsync_check_audio(c, (uint64_t)pos + 700, pcm + 2 * 700, 1220);
    }
    nbeep_expect = nflash - (t->drop_beep >= 0) + (t->stray != 0);
    marvin_avsync_result_t r;
    marvin_avsync_check_result(c, &r);
    printf("  avsync %s: %u flashes, %u beeps (L %u R %u, spikes %u + %u), %u pairs, unpaired %u / %u, "
           "offset %.2f .. %.2f, beep %d / %.0f samples\n", name, r.flashes, r.onsets, r.ch_onsets[0],
           r.ch_onsets[1], r.ch_spikes[0], r.ch_spikes[1], r.pairs, r.unpaired_flashes, r.unpaired_onsets, r.min,
           r.max, r.beep_peak, r.beep_len);
    CHECKEQ(r.flashes, nflash, "every flash, none from the counter's brightness changes");
    CHECKEQ(r.channel, 1, "the beeps found on R");
    CHECKEQ(r.onsets, nbeep_expect, "one beep per beep: spikes and the cut beep at the start are not beeps");
    CHECKEQ(r.ch_spikes[0] + r.ch_spikes[1], t->other_tone ? nspike : nspike + 2, "the spikes counted as such");
    CHECKEQ(r.pairs, nflash - (t->drop_beep >= 0), "each flash with its own beep");
    CHECKEQ(r.unpaired_flashes, t->drop_beep >= 0 ? 1u : 0u, "the flash without a beep reported");
    CHECKEQ(r.unpaired_onsets, t->stray ? 1u : 0u, "the stray beep reported");
    CHECK(r.min == (double)t->d && r.max == (double)t->d, "offset exact, to the sample");
    CHECK(r.beep_len >= t->beep_len - 2 && r.beep_len <= t->beep_len + 2, "beep length");
    free(c);
}

/* ---- loopback: aplay feed -> FPGA model -> wire -> acap stream -> marvin_anacap -> checker ---- */

typedef struct {
    model_t *m;
    int64_t k0;                /* acap sample index of the aplay's sample 0 */
    int64_t delay;             /* wire: audio later than video by this many samples */
} wire_t;

static void wire_row(void *u, int64_t f, unsigned r, uint8_t *d, unsigned n)
{
    wire_t *w = u;
    (void)r;
    uint8_t y = (f >= 0 && f < 4096) ? w->m->luma[f] : 16;
    if (y < 16)
        y = 16;
    for (unsigned i = 0; i + 1 < n; i += 2) {
        d[i] = 0x80;
        d[i + 1] = y;
    }
}

static void wire_sample(void *u, uint64_t k, int16_t *lr)
{
    wire_t *w = u;
    int64_t j = (int64_t)k - w->k0 - w->delay;
    lr[0] = lr[1] = 0;
    if (j >= 0 && (uint64_t)j < w->m->pcm_cap) {
        lr[0] = w->m->pcm[2 * j];
        lr[1] = w->m->pcm[2 * j + 1];
    }
}

typedef struct {
    marvin_avsync_check_t c;
    uint64_t slots;
} lb_t;

static void lb_slot(void *user, const marvin_anacap_slot_t *s)
{
    lb_t *l = user;
    l->slots++;
    if (s->frame_pos >= 0)
        marvin_avsync_check_frame(&l->c, s->video, s->width, s->height, s->stride, s->frame_pos);
    marvin_avsync_check_audio(&l->c, s->first_sample, s->pcm, s->nsamples);
}

static void to_anacap(void *user, const uint8_t *rec, unsigned len)
{
    marvin_anacap_on_record(user, MARVIN_FPKT_ST_VIDEO, MARVIN_ACAP_REC_LINE, rec, len);
}

static void to_anacap_audio(void *user, const uint8_t *pkts, unsigned len)
{
    marvin_anacap_on_audio(user, pkts, len);
}

static void test_loopback(int64_t delay)
{
    unsigned frames = 230;
    model_t m;
    model_init(&m, 0);
    m.pcm_cap = (size_t)frames * 1920;
    m.pcm = calloc(m.pcm_cap, 4);
    marvin_anaplay_t *p = mk_play(&m, 0);
    marvin_avsync_gen_t g;
    marvin_avsync_gen_default(&g, 0);
    static uint8_t fr[720 * 2 * 576];
    static int16_t pcm[2 * 1920];
    for (uint64_t f = 0; f < frames; f++) {
        marvin_avsync_frame(&g, f, fr, 1440);
        marvin_anaplay_push_frame(p, fr, 1440);
        unsigned n = marvin_avsync_audio(&g, f, pcm, 1920);
        marvin_anaplay_push_audio(p, pcm, n);
        marvin_anaplay_produce(p, 100000, 0);
    }
    marvin_anaplay_flush(p);
    CHECK(m.order_ok && m.samples_ok, "aplay side clean");

    /* the capture: the acap stream starts 25 lines before frame 0; the sample phase puts a
     * sample exactly on frame 0's start (76 x 281.25 = 21375 pairs, + 225 = 25 x 864) */
    wire_t w = { &m, 76, delay };
    lb_t l;
    memset(&l, 0, sizeof(l));
    marvin_avsync_check_init(&l.c);
    marvin_anacap_config_t cfg;
    marvin_anacap_config_default(&cfg, MARVIN_ANACAP_ACAP, 0);
    cfg.on_slot = lb_slot;
    cfg.user = &l;
    marvin_anacap_t *c = marvin_anacap_new(&cfg);
    asyn_t s;
    asyn_init(&s, 0, 0);
    s.phase = 225;
    s.row = wire_row;
    s.sample = wire_sample;
    s.cuser = &w;
    s.on_record = to_anacap;
    s.on_audio = to_anacap_audio;
    s.user = c;
    asyn_start(&s);
    asyn_run(&s, (int64_t)(frames - 1) * 625 * 864);
    marvin_anacap_finish(c);
    CHECKEQ(s.frame_pos[0] - 1, 76, "frame 0 starts at capture sample 76");
    marvin_avsync_result_t r;
    marvin_avsync_check_result(&l.c, &r);
    CHECKEQ(r.flashes, 5, "flashes seen in the capture");
    CHECKEQ(r.pairs, 5, "paired");
    CHECK(r.min == delay && r.max == delay, "offset = the wire's delay, to the sample");
    printf("  loopback, wire delay %lld: %u pairs, offset %.2f samples (%.3f ms), spread %.0f\n", (long long)delay,
           r.pairs, r.mean, r.mean_ms, r.spread);
    marvin_anacap_free(c);
    marvin_anaplay_free(p);
    marvin_aplay_model_free(&m.m);
    free(m.pcm);
}

int main(void)
{
    test_round_trip(0, 0);
    test_round_trip(0, 1);
    test_round_trip(1, 0);
    test_round_trip(1, 1);
    test_underrun();
    test_status();
    test_avsync_direct(0);
    test_avsync_direct(1);
    test_loopback(0);
    test_loopback(96);
    test_loopback(-48);
    {
        real_t t = { 24, 1920, 0, -1, 0 };
        test_avsync_real(&t, "bench 2026-12-19 (R only, spikes, counter)");
        real_t t2 = { -37, 1920, 1, -1, 0 };
        test_avsync_real(&t2, "tone on L");
        real_t t3 = { 500, 3 * 1920, 0, 4, 0 };
        test_avsync_real(&t3, "3-frame beeps, one missing");
        real_t t4 = { 0, 1920, 0, -1, 678 + 274 * 1920 };
        test_avsync_real(&t4, "a stray beep");
    }
    if (g_failures) {
        printf("test_marvin_anaplay: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_marvin_anaplay: all passed\n");
    return 0;
}
