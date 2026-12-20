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

/* pin_acapout (the capture outputs of fw-acap-capture), hardware-free: synthetic acap / araw
 * records go through pin_acap (as on the device: uncoded, then coded with the reference encoder,
 * records lost) into the writers, and the files are checked byte for byte: the .u8 Y first with
 * the records held before the phase was known, lost records filled with the last pair, the WAV
 * continuous with silence for the lost samples; the never-known phase, decimated records, the
 * record tally, the register lists and BASE.txt.
 *
 * test_pin_acapout --records FILE [--raw-pairs N]: a record file of MarvinFpgaTool fw-stream --out
 * (u8 stream, u8 type, u16 LE length, payload) through pin_acap + the tally, summary printed. */

#include "pin_acap.h"
#include "pin_acapout.h"
#include "pin_codec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, msg, #cond); \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)
#define CHECKEQ(a, b, msg)                                                                      \
    do {                                                                                        \
        long long _a = (long long)(a), _b = (long long)(b);                                     \
        if (_a != _b) {                                                                         \
            printf("FAIL %s:%d: %s: %s = %lld, want %lld\n", __FILE__, __LINE__, msg, #a, _a, _b); \
            g_failures++;                                                                       \
        }                                                                                       \
    } while (0)

static uint32_t g_rng = 99;
static uint32_t rnd(void)
{
    g_rng = g_rng * 1103515245u + 12345u;
    return g_rng >> 8;
}

static uint8_t *slurp(FILE *f, long *len)
{
    fflush(f);
    fseek(f, 0, SEEK_END);
    *len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)*len + 1);
    if (b && fread(b, 1, (size_t)*len, f) != (size_t)*len)
        *len = -1;
    return b;
}

static unsigned rd32(const uint8_t *p)
{
    return (unsigned)p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16 | (unsigned)p[3] << 24;
}

/* ------------------------------------------------------------------ WAV */

static void test_wav(void)
{
    FILE *f = tmpfile();
    pin_wav_t w;
    CHECKEQ(pin_wav_open(&w, f, 48000, 2), 0, "wav open");
    int16_t a[6] = { 1, -1, 0x1234, -0x1234, 32767, -32768 };
    CHECKEQ(pin_wav_write(&w, a, 3), 0, "wav write");
    static int16_t big[2 * 5000];
    for (unsigned i = 0; i < 2 * 5000; i++)
        big[i] = (int16_t)(i * 7);
    CHECKEQ(pin_wav_write(&w, big, 5000), 0, "wav write big");
    CHECKEQ(pin_wav_close(&w), 0, "wav close");
    long len = 0;
    uint8_t *b = slurp(f, &len);
    CHECKEQ(len, 44 + 4 * 5003, "wav size");
    CHECK(!memcmp(b, "RIFF", 4) && !memcmp(b + 8, "WAVEfmt ", 8) && !memcmp(b + 36, "data", 4), "wav tags");
    CHECKEQ(rd32(b + 4), 36 + 4 * 5003, "wav RIFF size");
    CHECKEQ(rd32(b + 40), 4 * 5003, "wav data size");
    CHECKEQ(rd32(b + 24), 48000, "wav rate");
    CHECKEQ(b[22], 2, "wav channels");
    CHECKEQ(b[44 + 4], 0x34, "wav LE low");
    CHECKEQ(b[44 + 5], 0x12, "wav LE high");
    CHECKEQ(b[44 + 10], 0x00, "wav -32768 low");
    CHECKEQ(b[44 + 11], 0x80, "wav -32768 high");
    CHECKEQ(b[44 + 12 + 4 * 4999 + 2], (uint8_t)(9999 * 7), "wav big last");
    free(b);
    fclose(f);
}

static void test_swap(void)
{
    uint8_t s[5] = { 1, 2, 3, 4, 5 }, d[5];
    pin_acapout_swap_pairs(d, s, 5);
    CHECK(d[0] == 2 && d[1] == 1 && d[2] == 4 && d[3] == 3 && d[4] == 5, "swap pairs");
    pin_acapout_swap_pairs(s, s, 4);
    CHECK(s[0] == 2 && s[1] == 1 && s[2] == 4 && s[3] == 3, "swap pairs in place");
}

/* ------------------------------------------------------------------ raw pipeline */

enum { R = 432, L = 864, NREC = 240 };
static uint8_t g_st[(size_t)NREC * R * 2];   /* the stream as on VPO */

/* S-Video-like: Y (with a 60-sample sync tip per line) in byte `yb` of each pair, C around 128 */
static void gen_stream(unsigned yb, int composite)
{
    for (size_t i = 0; i < (size_t)NREC * R; i++) {
        unsigned x = (unsigned)(i % L);
        uint8_t y = (uint8_t)(x < 60 ? 20 + rnd() % 4 : 70 + (x * 3 + i / L) % 150);
        uint8_t c = (uint8_t)(128 + (int)((i * 37) % 61) - 30);
        g_st[2 * i + yb] = y;
        g_st[2 * i + (yb ^ 1)] = composite ? y : c;
    }
}

typedef struct {
    pin_acapout_raw_t *raw;
    pin_wav_t wav;
} sink_t;

static void sink_audio(void *user, uint64_t first, const int16_t *pcm, unsigned n)
{
    (void)first;
    sink_t *s = user;
    pin_wav_write(&s->wav, pcm, n);
}

static void sink_raw(void *user, uint64_t rec, unsigned flags, const uint8_t *data, unsigned len)
{
    sink_t *s = user;
    pin_acapout_raw_record(s->raw, rec, flags, data, len);
}

static int16_t smp(uint64_t i, unsigned ch)
{
    return (int16_t)(1000 + (i * 13 + ch * 7) % 20000);
}

/* raw record k: payload (coded with cfg when given), samples [s0, s0 + n) */
static void feed(pin_acap_t *a, unsigned k, const uint8_t *payload, unsigned plen, const pin_acap_code_cfg_t *cfg,
                 uint64_t s0, unsigned n, unsigned dec)
{
    static uint8_t rec[7 + 4 * PIN_CODEC_MAX_N + 64];
    size_t len = plen;
    rec[0] = (uint8_t)(PIN_ACAP_H_RAW | PIN_ACAP_H_PAYLOAD | (dec ? 1 : 0));
    if (cfg) {
        int rc = pin_acap_code_raw(cfg, payload, plen, NULL, rec + 7, sizeof rec - 7 - 32, &len);
        CHECKEQ(rc, 0, "reference encoder");
        rec[0] |= PIN_ACAP_H_CODED;
    } else {
        memcpy(rec + 7, payload, plen);
    }
    rec[1] = (uint8_t)k;
    rec[2] = (uint8_t)(k >> 8);
    rec[3] = (uint8_t)s0;
    rec[4] = (uint8_t)(s0 >> 8);
    rec[5] = (uint8_t)n;
    rec[6] = 0;
    for (unsigned j = 0; j < n; j++)
        for (unsigned ch = 0; ch < 2; ch++) {
            int16_t v = smp(s0 + j, ch);
            rec[7 + len + 4 * j + 2 * ch] = (uint8_t)v;
            rec[7 + len + 4 * j + 2 * ch + 1] = (uint8_t)((uint16_t)v >> 8);
        }
    pin_acap_on_record(a, 3, PIN_ACAP_REC_LINE, rec, (unsigned)(7 + len + 4 * n));
}

/* samples per record: 3 or 4 (as 3.072 per line, 1.536 per half line: here a simple pattern) */
static unsigned nsamp(unsigned k)
{
    return 1 + (k % 3 == 0);
}

/* yb: Y's byte on VPO; lost records [lost_from, lost_from + lost_n); coded from record coded_from */
static void test_raw_pipeline(unsigned yb, unsigned lost_from, unsigned lost_n, unsigned coded_from)
{
    char what[80];
    snprintf(what, sizeof what, "raw Y byte %u, lost %u+%u, coded from %u", yb, lost_from, lost_n, coded_from);
    gen_stream(yb, 0);
    FILE *fu = tmpfile(), *fw = tmpfile();
    sink_t s;
    s.raw = pin_acapout_raw_new(fu, 0);
    pin_wav_open(&s.wav, fw, 48000, 2);
    pin_acap_config_t cfg;
    pin_acap_config_pal(&cfg);
    cfg.on_raw = sink_raw;
    cfg.on_audio = sink_audio;
    cfg.user = &s;
    pin_acap_t *a = pin_acap_new(&cfg);
    pin_acap_code_cfg_t cc = { 0, 4, 1, 0, yb, 0 };   /* LEFT on Y, LS4 PAL on C, 32-sample blocks */
    uint64_t s0 = 0;
    for (unsigned k = 0; k < NREC; k++) {
        unsigned n = nsamp(k);
        if (k < lost_from || k >= lost_from + lost_n)
            feed(a, k, g_st + (size_t)k * 2 * R, 2 * R, k >= coded_from ? &cc : NULL, s0, n, 0);
        s0 += n;
    }
    pin_acap_flush(a);
    CHECKEQ(pin_acapout_raw_finish(s.raw), 0, what);
    CHECKEQ(pin_wav_close(&s.wav), 0, what);
    const pin_acapout_raw_stats_t *rs = pin_acapout_raw_stats(s.raw);
    const pin_acap_stats_t *as = pin_acap_stats(a);
    CHECKEQ(rs->phase, (int)yb, what);
    CHECKEQ(rs->records, NREC - lost_n, what);
    CHECKEQ(rs->fill_records, lost_n, what);
    CHECKEQ(rs->unknown, 0, what);
    CHECKEQ(rs->badcode, 0, what);
    CHECKEQ(rs->bytes, (uint64_t)NREC * 2 * R, what);
    CHECK(rs->held >= 7 && rs->held <= 9, what);   /* the phase is known after 4 lines = 8 records */
    if (coded_from < NREC)
        CHECKEQ(as->raw_coded, NREC - coded_from - (lost_from >= coded_from ? lost_n : 0), what);

    /* the .u8: Y first everywhere; the lost records = the last pair before them, repeated */
    long len = 0;
    uint8_t *u = slurp(fu, &len);
    CHECKEQ(len, (long)NREC * 2 * R, what);
    unsigned bad = 0;
    for (unsigned k = 0; k < NREC && len == (long)NREC * 2 * R; k++) {
        int lost = k >= lost_from && k < lost_from + lost_n;
        for (unsigned i = 0; i < R; i++) {
            size_t src = lost ? (size_t)lost_from * R - 1 : (size_t)k * R + i;
            uint8_t y = g_st[2 * src + yb], c = g_st[2 * src + (yb ^ 1)];
            size_t o = ((size_t)k * R + i) * 2;
            if (u[o] != y || u[o + 1] != c)
                bad++;
        }
    }
    CHECKEQ(bad, 0, what);
    free(u);

    /* the WAV: every sample index, the lost ones as silence */
    uint8_t *w = slurp(fw, &len);
    CHECKEQ(len, 44 + 4 * (long)s0, what);
    uint64_t lost_s0 = 0, lost_s1 = 0, sx = 0;
    for (unsigned k = 0; k < NREC; k++) {
        if (k == lost_from)
            lost_s0 = sx;
        sx += nsamp(k);
        if (k + 1 == lost_from + lost_n)
            lost_s1 = sx;
    }
    unsigned abad = 0;
    for (uint64_t i = 0; i < s0 && len == 44 + 4 * (long)s0; i++)
        for (unsigned ch = 0; ch < 2; ch++) {
            int16_t v = (int16_t)(w[44 + 4 * i + 2 * ch] | w[44 + 4 * i + 2 * ch + 1] << 8);
            int16_t want = lost_n && i >= lost_s0 && i < lost_s1 ? 0 : smp(i, ch);
            abad += v != want;
        }
    CHECKEQ(abad, 0, what);
    CHECKEQ(as->audio_fill, lost_n ? lost_s1 - lost_s0 : 0, what);
    free(w);

    /* BASE.txt */
    FILE *ft = tmpfile();
    pin_acapout_txt_t t;
    memset(&t, 0, sizeof t);
    t.base = "cap";
    t.svideo = 1;
    t.raw_pairs = R;
    t.coder_reg = pin_acap_coder_reg(2, 0, (int)yb);
    t.coded = as->raw_coded;
    t.coded_bytes = as->raw_coded_bytes;
    t.coded_raw_bytes = as->raw_coded * 2 * R;
    t.audio_frames = s.wav.frames;
    t.pairs_per_sample = 281.25;
    CHECKEQ(pin_acapout_write_txt(ft, &t, rs), 0, what);
    char *txt = (char *)slurp(ft, &len);
    txt[len] = 0;
    CHECK(strstr(txt, "y_phase: even (Y first in every record") != NULL, what);
    CHECK(strstr(txt, "video_file: cap.u8") && strstr(txt, "audio_file: cap.wav"), what);
    CHECK(strstr(txt, "sample_rate_hz: 27000000") != NULL, what);
    CHECK(strstr(txt, coded_from < NREC ? "line_coder: register 2a = " : "line_coder: register") != NULL, what);
    free(txt);
    fclose(ft);

    printf("  %s: %llu records (%llu held), %llu filled, %llu coded (%.2fx), audio fill %llu\n", what,
           (unsigned long long)rs->records, (unsigned long long)rs->held, (unsigned long long)rs->fill_records,
           (unsigned long long)as->raw_coded,
           as->raw_coded_bytes ? (double)as->raw_coded * 2 * R / (double)as->raw_coded_bytes : 0.0,
           (unsigned long long)as->audio_fill);
    pin_acap_free(a);
    pin_acapout_raw_free(s.raw);
    fclose(fu);
    fclose(fw);
}

/* composite-like (tips in both bytes): the phase is never known; a small hold is written as it came */
static void test_raw_unknown(void)
{
    gen_stream(0, 1);
    FILE *fu = tmpfile();
    sink_t s;
    s.raw = pin_acapout_raw_new(fu, 10 * 2 * R);   /* holds 10 records */
    memset(&s.wav, 0, sizeof s.wav);
    pin_acap_config_t cfg;
    pin_acap_config_pal(&cfg);
    cfg.on_raw = sink_raw;
    cfg.user = &s;
    pin_acap_t *a = pin_acap_new(&cfg);
    for (unsigned k = 0; k < 25; k++)
        feed(a, k, g_st + (size_t)k * 2 * R, 2 * R, NULL, 0, 0, 0);
    pin_acap_flush(a);
    pin_acapout_raw_finish(s.raw);
    const pin_acapout_raw_stats_t *rs = pin_acapout_raw_stats(s.raw);
    CHECKEQ(rs->phase, -1, "unknown phase");
    CHECKEQ(rs->unknown, 25, "unknown: every record as it came");
    CHECKEQ(rs->held, 0, "unknown: none held then known");
    long len = 0;
    uint8_t *u = slurp(fu, &len);
    CHECKEQ(len, 25L * 2 * R, "unknown: size");
    CHECK(len == 25L * 2 * R && !memcmp(u, g_st, (size_t)len), "unknown: bytes as they came");
    free(u);
    FILE *ft = tmpfile();
    pin_acapout_txt_t t;
    memset(&t, 0, sizeof t);
    t.base = "x";
    t.raw_pairs = R;
    pin_acapout_write_txt(ft, &t, rs);
    char *txt = (char *)slurp(ft, &len);
    txt[len] = 0;
    CHECK(strstr(txt, "layout: two bytes per ADC sample period") != NULL, "unknown: txt layout");
    CHECK(strstr(txt, "y_phase: unknown") != NULL, "unknown: txt phase");
    CHECK(strstr(txt, "line_coder: off") != NULL, "unknown: txt coder");
    free(txt);
    fclose(ft);
    pin_acap_free(a);
    pin_acapout_raw_free(s.raw);
    fclose(fu);
}

/* the phase learnt, then lost (no signal: pin_acap delivers bytes as they came): still Y first */
static void test_raw_phase_lost(void)
{
    gen_stream(1, 0);
    for (size_t i = (size_t)40 * R; i < (size_t)80 * R; i++)
        g_st[2 * i] = g_st[2 * i + 1] = 0x80;   /* flat: no evidence, pin_acap goes unknown */
    FILE *fu = tmpfile();
    sink_t s;
    s.raw = pin_acapout_raw_new(fu, 0);
    pin_acap_config_t cfg;
    pin_acap_config_pal(&cfg);
    cfg.on_raw = sink_raw;
    cfg.user = &s;
    pin_acap_t *a = pin_acap_new(&cfg);
    for (unsigned k = 0; k < 120; k++)
        feed(a, k, g_st + (size_t)k * 2 * R, 2 * R, NULL, 0, 0, 0);
    pin_acap_flush(a);
    pin_acapout_raw_finish(s.raw);
    const pin_acapout_raw_stats_t *rs = pin_acapout_raw_stats(s.raw);
    CHECKEQ(rs->phase, 1, "phase lost: learnt");
    CHECKEQ(rs->unknown, 0, "phase lost: nothing as it came");
    CHECKEQ(rs->conflicts, 0, "phase lost: no conflict");
    CHECK(pin_acap_stats(a)->raw_phase_unknown > 7 + 8, "phase lost: pin_acap had unknown records after");
    long len = 0;
    uint8_t *u = slurp(fu, &len);
    unsigned bad = 0;
    for (size_t i = 0; len == 120L * 2 * R && i < (size_t)120 * R; i++)
        bad += u[2 * i] != g_st[2 * i + 1] || u[2 * i + 1] != g_st[2 * i];
    CHECKEQ(bad, 0, "phase lost: Y first everywhere");
    free(u);
    pin_acap_free(a);
    pin_acapout_raw_free(s.raw);
    fclose(fu);
}

/* decimated records (one byte per pair), one lost: filled with the last byte */
static void test_raw_decimated(void)
{
    static uint8_t d[R * 6];
    for (unsigned i = 0; i < sizeof d; i++)
        d[i] = (uint8_t)(i * 5 + 3);
    FILE *fu = tmpfile();
    sink_t s;
    s.raw = pin_acapout_raw_new(fu, 0);
    pin_acap_config_t cfg;
    pin_acap_config_pal(&cfg);
    cfg.on_raw = sink_raw;
    cfg.user = &s;
    pin_acap_t *a = pin_acap_new(&cfg);
    for (unsigned k = 0; k < 6; k++)
        if (k != 3)
            feed(a, k, d + k * R, R, NULL, 0, 0, 1);
    pin_acap_flush(a);
    pin_acapout_raw_finish(s.raw);
    const pin_acapout_raw_stats_t *rs = pin_acapout_raw_stats(s.raw);
    CHECKEQ(rs->decimated, 5, "decimated: records");
    CHECKEQ(rs->fill_records, 1, "decimated: filled");
    long len = 0;
    uint8_t *u = slurp(fu, &len);
    CHECKEQ(len, 6L * R, "decimated: size");
    unsigned bad = 0;
    for (unsigned i = 0; len == 6L * R && i < 6 * R; i++)
        bad += u[i] != (i / R == 3 ? d[3 * R - 1] : d[i]);
    CHECKEQ(bad, 0, "decimated: bytes");
    free(u);
    FILE *ft = tmpfile();
    pin_acapout_txt_t t;
    memset(&t, 0, sizeof t);
    t.base = "x";
    pin_acapout_write_txt(ft, &t, rs);
    char *txt = (char *)slurp(ft, &len);
    txt[len] = 0;
    CHECK(strstr(txt, "sample_rate_hz: 13500000") && strstr(txt, "one ADC phase per sample") &&
          !strstr(txt, "y_phase"), "decimated: txt");
    free(txt);
    fclose(ft);
    pin_acap_free(a);
    pin_acapout_raw_free(s.raw);
    fclose(fu);
}

/* a two-byte record lost before the phase is known: filled into the hold, swapped with it */
static void test_raw_early_loss(void)
{
    test_raw_pipeline(1, 2, 3, NREC);
}

/* ------------------------------------------------------------------ tally */

static void line_rec(pin_acapout_tally_t *t, unsigned F, int fstart, unsigned flags0, unsigned n)
{
    uint8_t r[7 + 28] = { 0 };
    r[0] = (uint8_t)(F | (fstart ? PIN_ACAP_H_FSTART : 0) | flags0);
    r[5] = (uint8_t)n;
    pin_acapout_tally(t, r, 7 + 4 * n);
}

static void test_tally(void)
{
    pin_acapout_tally_t t;
    pin_acapout_tally_init(&t);
    for (unsigned i = 0; i < 5; i++)          /* before the first field start: not counted */
        line_rec(&t, 1, 0, 0, 3);
    for (unsigned fld = 0; fld < 6; fld++) {
        unsigned F = (fld + 1) & 1, nl = F ? 313 : 312;
        for (unsigned l = 0; l < nl; l++)
            line_rec(&t, F, l == 0, l >= 22 && l < 310 ? PIN_ACAP_H_PAYLOAD : 0, l % 4 == 0 ? 4 : 3);
    }
    line_rec(&t, 1, 1, PIN_ACAP_H_SYNTH, 3);
    line_rec(&t, 1, 0, PIN_ACAP_H_VDROP, 0);
    CHECKEQ(t.field_starts, 7, "tally field starts");
    CHECKEQ(t.fl_min[0], 312, "tally F0 min");
    CHECKEQ(t.fl_max[0], 312, "tally F0 max");
    CHECKEQ(t.fl_min[1], 313, "tally F1 min");
    CHECKEQ(t.fl_max[1], 313, "tally F1 max");
    CHECKEQ(t.fields_counted[0] + t.fields_counted[1], 6, "tally fields");
    CHECKEQ(t.payload, 6 * 288, "tally payload");
    CHECKEQ(t.synth, 1, "tally synth");
    CHECKEQ(t.vdrop, 1, "tally vdrop");
    CHECKEQ(t.by_samples[0], 1, "tally 0 samples");
    CHECKEQ(t.records, 5 + 3 * 625 + 2, "tally records");
}

/* ------------------------------------------------------------------ registers */

static int reg_of(uint8_t (*r)[2], size_t n, uint8_t reg)
{
    int v = -1;
    for (size_t i = 0; i < n; i++)
        if (r[i][0] == reg)
            v = r[i][1];
    return v;
}

static void test_regs(void)
{
    uint8_t r[PIN_ACAPOUT_REGS_MAX][2];
    pin_acapout_mode_t m;
    memset(&m, 0, sizeof m);
    m.raw = 1;
    m.decimate = 1;
    size_t n = pin_acapout_image_regs(&m, r, PIN_ACAPOUT_REGS_MAX);
    CHECKEQ(n, 12, "regs count");
    CHECKEQ(reg_of(r, n, 0x20), 0x09, "araw composite: raw + decimate");
    CHECKEQ(reg_of(r, n, 0x21) | reg_of(r, n, 0x22) << 8, 1440, "line_len");
    CHECKEQ(reg_of(r, n, 0x23) | reg_of(r, n, 0x24) << 8, 864, "line_pairs PAL");
    CHECKEQ(reg_of(r, n, 0x27) | reg_of(r, n, 0x28) << 8, 2046, "window last");
    CHECKEQ(reg_of(r, n, 0x2a), 0, "coder off");
    CHECKEQ(reg_of(r, n, 0x2b), 108, "raw_pairs / 4");
    memset(&m, 0, sizeof m);
    m.test_pattern = 1;
    m.ntsc = 1;
    n = pin_acapout_image_regs(&m, r, PIN_ACAPOUT_REGS_MAX);
    CHECKEQ(reg_of(r, n, 0x20), 0x06, "acap generator NTSC");
    CHECKEQ(reg_of(r, n, 0x23) | reg_of(r, n, 0x24) << 8, 858, "line_pairs NTSC");
    memset(&m, 0, sizeof m);
    m.raw = 1;
    n = pin_acapout_image_regs(&m, r, PIN_ACAPOUT_REGS_MAX);
    CHECKEQ(reg_of(r, n, 0x20), 0x01, "araw S-Video: both bytes");
    CHECKEQ(pin_acapout_ac97_init_n, 8, "AC'97 table");
    CHECKEQ(pin_acapout_ac97_init[3][0], 0x1a, "AC'97 record select");
}

/* ------------------------------------------------------------------ record file mode */

static void file_frame(void *user, uint64_t slot, const uint8_t *frame, unsigned line_len, unsigned h,
                       unsigned flags, const pin_acap_frame_info_t *info)
{
    (void)user; (void)slot; (void)frame; (void)line_len; (void)h; (void)flags; (void)info;
}

typedef struct {
    pin_acap_t *a;
    pin_acapout_tally_t t;
} filectx_t;

static int run_records(const char *path, unsigned raw_pairs)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        return 2;
    }
    filectx_t c;
    pin_acap_config_t cfg;
    pin_acap_config_pal(&cfg);
    cfg.raw_pairs = raw_pairs;
    cfg.on_frame = file_frame;
    c.a = pin_acap_new(&cfg);
    pin_acapout_tally_init(&c.t);
    static uint8_t buf[70000];
    uint8_t h[4];
    while (fread(h, 1, 4, f) == 4) {
        unsigned len = h[2] | h[3] << 8;
        if (fread(buf, 1, len, f) != len)
            break;
        if (h[0] == 3 && h[1] == 1)
            pin_acapout_tally(&c.t, buf, len);
        pin_acap_on_record(c.a, h[0], h[1], buf, len);
    }
    fclose(f);
    pin_acap_flush(c.a);
    const pin_acap_stats_t *s = pin_acap_stats(c.a);
    printf("records %llu (%llu line, %llu raw), malformed %llu; fields %llu, lines per field F0 %u-%u F1 %u-%u;\n"
           "samples %llu (%.4f per record); payload %llu, stubs %llu, VDROP %llu, SYNTH %llu; audio fill %llu, "
           "jumps %llu; frames %llu good %llu\n",
           (unsigned long long)c.t.records, (unsigned long long)c.t.line_records,
           (unsigned long long)c.t.raw_records, (unsigned long long)s->malformed,
           (unsigned long long)c.t.field_starts, c.t.fl_min[0], c.t.fl_max[0], c.t.fl_min[1], c.t.fl_max[1],
           (unsigned long long)c.t.samples, c.t.records ? (double)c.t.samples / c.t.records : 0.0,
           (unsigned long long)c.t.payload, (unsigned long long)c.t.stubs, (unsigned long long)c.t.vdrop,
           (unsigned long long)c.t.synth, (unsigned long long)s->audio_fill, (unsigned long long)s->audio_jumps,
           (unsigned long long)s->frames, (unsigned long long)s->frames_good);
    pin_acap_free(c.a);
    return 0;
}

/* codec bring-up: the gate stays closed through RESET#; a running codec is not reset */
static pin_acapout_codec_step_t codec_run(const uint8_t *r30, unsigned n, pin_acapout_codec_t *c, char *trace)
{
    pin_acapout_codec_init(c);
    unsigned i = 0;
    while (c->step != PIN_ACAPOUT_CODEC_DONE && c->step != PIN_ACAPOUT_CODEC_FAIL && i < 400) {
        pin_acapout_codec_step_t st = c->step;
        *trace++ = "CRWOYDF"[st];
        pin_acapout_codec_next(c, r30[i < n ? i : n - 1], st == PIN_ACAPOUT_CODEC_WAIT_CLK ||
                               st == PIN_ACAPOUT_CODEC_WAIT_READY ? 10 : 0);
        i++;
    }
    *trace = 0;
    return c->step;
}

static void test_codec(void)
{
    pin_acapout_codec_t c;
    char tr[512];
    /* running and ready: open, ready, no reset */
    const uint8_t run[] = { 0x0c, 0x0c, 0x0d };
    CHECKEQ(codec_run(run, 3, &c, tr), PIN_ACAPOUT_CODEC_DONE, "codec running: done");
    CHECK(c.resets == 0 && c.skipped_reset && !strcmp(tr, "COY"), "codec running: no reset");
    /* held in reset (power-up): reset, BIT_CLK after two polls, open, ready */
    const uint8_t held[] = { 0x08, 0x08, 0x08, 0x0c, 0x0c, 0x0d };
    CHECKEQ(codec_run(held, 6, &c, tr), PIN_ACAPOUT_CODEC_DONE, "codec held: done");
    CHECK(c.resets == 1 && !c.skipped_reset && !strcmp(tr, "CRWWOY"), "codec held: one reset, gate after BIT_CLK");
    /* running but never ready: one reset, then ready */
    uint8_t mute[200];
    memset(mute, 0x0c, sizeof(mute));
    for (unsigned i = 120; i < 200; i++) mute[i] = 0x0d;   /* ready some time after the reset */
    CHECKEQ(codec_run(mute, 200, &c, tr), PIN_ACAPOUT_CODEC_DONE, "codec mute: done after a reset");
    CHECK(c.resets == 1, "codec mute: one reset");
    /* BIT_CLK never starts: fail after 1 s, the gate never opened after the reset */
    const uint8_t dead[] = { 0x09 };
    CHECKEQ(codec_run(dead, 1, &c, tr), PIN_ACAPOUT_CODEC_FAIL, "codec dead: fail");
    CHECK(strchr(tr, 'O') == NULL && c.resets == 1, "codec dead: gate closed, one reset");
}

static void test_stall(void)
{
    pin_acapout_stall_t s;
    pin_acapout_stall_init(&s, 300);
    uint64_t r = 0;
    int any = 0;
    for (int i = 0; i < 36; i++) {          /* 3.6 s of records every 100 ms */
        r += 3000;
        any |= pin_acapout_stall_feed(&s, i * 0.1, r);
    }
    CHECK(!any && s.stalls == 0, "stall: none while records flow");
    CHECK(!pin_acapout_stall_feed(&s, 3.7, r) && !pin_acapout_stall_feed(&s, 3.8, r), "stall: < 300 ms is none");
    CHECK(pin_acapout_stall_feed(&s, 3.9, r) && pin_acapout_stall_feed(&s, 4.5, r), "stall: >= 300 ms");
    CHECKEQ(s.stalls, 1, "stall: counted once");
    CHECK(s.first_t > 3.49 && s.first_t < 3.51 && s.longest > 0.99, "stall: when and how long");
    CHECK(!pin_acapout_stall_feed(&s, 4.6, r + 1), "stall: over when records come again");
}

/* a no-input capture never reports OK: araw without sync tips (round 13's dead composite input,
 * every sample 56-83), acap with the SAA7113 not locked */
typedef struct {
    pin_acapout_level_t lv;
} level_sink_t;

static void level_raw(void *user, uint64_t rec, unsigned flags, const uint8_t *data, unsigned len)
{
    (void)rec;
    pin_acapout_level_feed(&((level_sink_t *)user)->lv, flags, data, len);
}

static void level_run(level_sink_t *ls, int tips, int dec)
{
    static uint8_t d[2 * R];
    pin_acapout_level_init(&ls->lv, 0x30);
    pin_acap_config_t cfg;
    pin_acap_config_pal(&cfg);
    cfg.on_raw = level_raw;
    cfg.user = ls;
    pin_acap_t *a = pin_acap_new(&cfg);
    unsigned n = dec ? R : 2 * R;
    for (unsigned k = 0; k < 40; k++) {
        for (unsigned i = 0; i < n; i++)
            d[i] = (uint8_t)(56 + (rnd() % 28));      /* flat: 56..83 */
        if (tips && (k & 1) == 0)
            for (unsigned i = 0; i < 60; i++)
                d[dec ? i : 2 * i] = 16;               /* a sync tip (Y, 1st byte of each pair) */
        feed(a, k, d, n, NULL, 0, 0, dec);
    }
    pin_acap_flush(a);
    pin_acap_free(a);
}

static void test_input(void)
{
    char why[200];
    level_sink_t ls;
    /* araw composite, no picture: CHECK */
    level_run(&ls, 0, 1);
    CHECKEQ(ls.lv.records, 40, "input: records seen");
    CHECK(ls.lv.min >= 56 && ls.lv.max <= 83 && ls.lv.tip_samples == 0 && ls.lv.tip_records == 0, "input: flat range");
    CHECK(!pin_acapout_input_ok(1, 0, &ls.lv, 0x01, 0x01, why, sizeof why) && strstr(why, "no sync tips"),
          "input: araw without sync tips is not OK (the SAA7113 lock does not save it)");
    /* araw S-Video, no picture: CHECK */
    level_run(&ls, 0, 0);
    CHECK(!pin_acapout_input_ok(1, 0, &ls.lv, -1, -1, why, sizeof why), "input: araw S-Video without tips");
    /* with sync tips: OK, whatever the SAA7113 says in bypass */
    level_run(&ls, 1, 1);
    CHECKEQ(ls.lv.tip_records, 20, "input: composite records with a tip");
    CHECK(ls.lv.min == 16 && pin_acapout_input_ok(1, 0, &ls.lv, 0x40, 0x40, why, sizeof why), "input: composite tips");
    level_run(&ls, 1, 0);
    CHECK(ls.lv.tip_records == 20 && pin_acapout_input_ok(1, 0, &ls.lv, -1, -1, why, sizeof why), "input: S-Video tips");
    /* nothing at all */
    pin_acapout_level_init(&ls.lv, 0);
    CHECK(!pin_acapout_input_ok(1, 0, &ls.lv, 0x01, 0x01, why, sizeof why), "input: araw without samples");
    /* undecodable records are filler: not counted */
    uint8_t f[8] = { 0 };
    pin_acapout_level_feed(&ls.lv, PIN_ACAP_RAW_BADCODE, f, sizeof f);
    CHECKEQ(ls.lv.records, 0, "input: BADCODE skipped");
    /* acap: the SAA7113's lock (0x1f b6 HLVLN = 1: not locked) at both ends */
    CHECK(pin_acapout_input_ok(0, 0, NULL, 0x81, 0x89, why, sizeof why), "input: acap locked");
    CHECK(!pin_acapout_input_ok(0, 0, NULL, 0xc1, 0x81, why, sizeof why) && strstr(why, "start"), "input: acap start");
    CHECK(!pin_acapout_input_ok(0, 0, NULL, 0x81, 0x40, why, sizeof why) && strstr(why, "end"), "input: acap end");
    CHECK(!pin_acapout_input_ok(0, 0, NULL, -1, -1, why, sizeof why), "input: acap status not read");
    CHECK(pin_acapout_input_ok(0, 1, NULL, 0x40, 0x40, why, sizeof why), "input: acap test pattern needs none");
    pin_acapout_saa_text(0xc1, why, sizeof why);
    CHECK(strstr(why, "1f = c1") && strstr(why, "NOT LOCKED"), "input: status text");
    pin_acapout_saa_text(-1, why, sizeof why);
    CHECK(!strcmp(why, "1f not read"), "input: status not read text");
}

int main(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "--records"))
        return run_records(argv[2], argc >= 5 && !strcmp(argv[3], "--raw-pairs") ? (unsigned)atoi(argv[4]) : 432);
    test_wav();
    test_swap();
    test_raw_pipeline(0, 50, 3, NREC);     /* Y first on VPO, uncoded */
    test_raw_pipeline(1, 50, 3, NREC);     /* Y second: swapped, held records swapped too */
    test_raw_pipeline(1, 120, 2, 20);      /* coded from record 20 (LEFT + LS4, lane 0 = Y), loss while coded */
    test_raw_pipeline(0, 0, 0, 0);         /* coded from the start */
    test_raw_early_loss();
    test_raw_unknown();
    test_raw_phase_lost();
    test_raw_decimated();
    test_tally();
    test_regs();
    test_codec();
    test_stall();
    test_input();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("OK: pin_acapout\n");
    return 0;
}
