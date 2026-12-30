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

/* marvin_acapout (the capture outputs of fw-acap-capture), hardware-free: synthetic acap / araw
 * records go through marvin_acap (as on the device: uncoded, then coded with the reference encoder,
 * records lost) into the writers, and the files are checked byte for byte: the .u8 Y first with
 * the records held before the phase was known, lost records filled with the last pair, the WAV
 * continuous with silence for the lost samples; the never-known phase, decimated records, and the
 * input check (a capture without a picture never reports OK). */

#include "acap_inline.h"
#include "marvin_acap.h"
#include "marvin_acapout.h"
#include "marvin_codec.h"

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
    marvin_acapout_raw_t *raw;
    marvin_wav_t wav;
} sink_t;

static void sink_audio(void *user, uint64_t first, const int16_t *pcm, unsigned n)
{
    (void)first;
    sink_t *s = user;
    marvin_wav_write(&s->wav, pcm, n);
}

static void sink_raw(void *user, uint64_t rec, unsigned flags, const uint8_t *data, unsigned len)
{
    sink_t *s = user;
    marvin_acapout_raw_record(s->raw, rec, flags, data, len);
}

static int16_t smp(uint64_t i, unsigned ch)
{
    return (int16_t)(1000 + (i * 13 + ch * 7) % 20000);
}

/* raw record k: payload (coded with cfg when given), samples [s0, s0 + n) */
static void feed(marvin_acap_t *a, unsigned k, const uint8_t *payload, unsigned plen, const marvin_acap_code_cfg_t *cfg,
                 uint64_t s0, unsigned n, unsigned dec)
{
    static uint8_t rec[7 + 4 * MARVIN_CODEC_MAX_N + 64];
    size_t len = plen;
    rec[0] = (uint8_t)(MARVIN_ACAP_H_RAW | MARVIN_ACAP_H_PAYLOAD | (dec ? 1 : 0));
    if (cfg) {
        int rc = marvin_acap_code_raw(cfg, payload, plen, NULL, rec + 7, sizeof rec - 7 - 32, &len);
        CHECKEQ(rc, 0, "reference encoder");
        rec[0] |= MARVIN_ACAP_H_CODED;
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
    acap_inline(a, rec, (unsigned)(7 + len + 4 * n));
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
    s.raw = marvin_acapout_raw_new(fu, 0);
    marvin_wav_open(&s.wav, fw, 48000, 2);
    marvin_acap_config_t cfg;
    marvin_acap_config_pal(&cfg);
    cfg.on_raw = sink_raw;
    cfg.on_audio = sink_audio;
    cfg.audio_plain_fill = 1;   /* the WAV checked sample by sample: the lost samples as zeros */
    cfg.user = &s;
    marvin_acap_t *a = marvin_acap_new(&cfg);
    marvin_acap_code_cfg_t cc = { 0, 4, 1, 0, yb, 0 };  /* LEFT on Y, LS4 PAL on C, 32-sample blocks */
    uint64_t s0 = 0;
    for (unsigned k = 0; k < NREC; k++) {
        unsigned n = nsamp(k);
        if (k < lost_from || k >= lost_from + lost_n)
            feed(a, k, g_st + (size_t)k * 2 * R, 2 * R, k >= coded_from ? &cc : NULL, s0, n, 0);
        s0 += n;
    }
    marvin_acap_flush(a);
    CHECKEQ(marvin_acapout_raw_finish(s.raw), 0, what);
    CHECKEQ(marvin_wav_close(&s.wav), 0, what);
    const marvin_acapout_raw_stats_t *rs = marvin_acapout_raw_stats(s.raw);
    const marvin_acap_stats_t *as = marvin_acap_stats(a);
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
    marvin_acapout_txt_t t;
    memset(&t, 0, sizeof t);
    t.base = "cap";
    t.svideo = 1;
    t.raw_pairs = R;
    t.coder_reg = marvin_acap_coder_reg(2, 0, (int)yb);
    t.coded = as->raw_coded;
    t.coded_bytes = as->raw_coded_bytes;
    t.coded_raw_bytes = as->raw_coded * 2 * R;
    t.audio_frames = s.wav.frames;
    t.pairs_per_sample = 281.25;
    CHECKEQ(marvin_acapout_write_txt(ft, &t, rs), 0, what);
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
    marvin_acap_free(a);
    marvin_acapout_raw_free(s.raw);
    fclose(fu);
    fclose(fw);
}

/* composite-like (tips in both bytes): the phase is never known; a small hold is written as it came */
static void test_raw_unknown(void)
{
    gen_stream(0, 1);
    FILE *fu = tmpfile();
    sink_t s;
    s.raw = marvin_acapout_raw_new(fu, 10 * 2 * R);  /* holds 10 records */
    memset(&s.wav, 0, sizeof s.wav);
    marvin_acap_config_t cfg;
    marvin_acap_config_pal(&cfg);
    cfg.on_raw = sink_raw;
    cfg.user = &s;
    marvin_acap_t *a = marvin_acap_new(&cfg);
    for (unsigned k = 0; k < 25; k++)
        feed(a, k, g_st + (size_t)k * 2 * R, 2 * R, NULL, 0, 0, 0);
    marvin_acap_flush(a);
    marvin_acapout_raw_finish(s.raw);
    const marvin_acapout_raw_stats_t *rs = marvin_acapout_raw_stats(s.raw);
    CHECKEQ(rs->phase, -1, "unknown phase");
    CHECKEQ(rs->unknown, 25, "unknown: every record as it came");
    CHECKEQ(rs->held, 0, "unknown: none held then known");
    long len = 0;
    uint8_t *u = slurp(fu, &len);
    CHECKEQ(len, 25L * 2 * R, "unknown: size");
    CHECK(len == 25L * 2 * R && !memcmp(u, g_st, (size_t)len), "unknown: bytes as they came");
    free(u);
    FILE *ft = tmpfile();
    marvin_acapout_txt_t t;
    memset(&t, 0, sizeof t);
    t.base = "x";
    t.raw_pairs = R;
    marvin_acapout_write_txt(ft, &t, rs);
    char *txt = (char *)slurp(ft, &len);
    txt[len] = 0;
    CHECK(strstr(txt, "layout: two bytes per ADC sample period") != NULL, "unknown: txt layout");
    CHECK(strstr(txt, "y_phase: unknown") != NULL, "unknown: txt phase");
    CHECK(strstr(txt, "line_coder: off") != NULL, "unknown: txt coder");
    free(txt);
    fclose(ft);
    marvin_acap_free(a);
    marvin_acapout_raw_free(s.raw);
    fclose(fu);
}

/* the phase learnt, then lost (no signal: marvin_acap delivers bytes as they came): still Y first */
static void test_raw_phase_lost(void)
{
    gen_stream(1, 0);
    for (size_t i = (size_t)40 * R; i < (size_t)80 * R; i++)
        g_st[2 * i] = g_st[2 * i + 1] = 0x80;   /* flat: no evidence, marvin_acap goes unknown */
    FILE *fu = tmpfile();
    sink_t s;
    s.raw = marvin_acapout_raw_new(fu, 0);
    marvin_acap_config_t cfg;
    marvin_acap_config_pal(&cfg);
    cfg.on_raw = sink_raw;
    cfg.user = &s;
    marvin_acap_t *a = marvin_acap_new(&cfg);
    for (unsigned k = 0; k < 120; k++)
        feed(a, k, g_st + (size_t)k * 2 * R, 2 * R, NULL, 0, 0, 0);
    marvin_acap_flush(a);
    marvin_acapout_raw_finish(s.raw);
    const marvin_acapout_raw_stats_t *rs = marvin_acapout_raw_stats(s.raw);
    CHECKEQ(rs->phase, 1, "phase lost: learnt");
    CHECKEQ(rs->unknown, 0, "phase lost: nothing as it came");
    CHECKEQ(rs->conflicts, 0, "phase lost: no conflict");
    CHECK(marvin_acap_stats(a)->raw_phase_unknown > 7 + 8, "phase lost: marvin_acap had unknown records after");
    long len = 0;
    uint8_t *u = slurp(fu, &len);
    unsigned bad = 0;
    for (size_t i = 0; len == 120L * 2 * R && i < (size_t)120 * R; i++)
        bad += u[2 * i] != g_st[2 * i + 1] || u[2 * i + 1] != g_st[2 * i];
    CHECKEQ(bad, 0, "phase lost: Y first everywhere");
    free(u);
    marvin_acap_free(a);
    marvin_acapout_raw_free(s.raw);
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
    s.raw = marvin_acapout_raw_new(fu, 0);
    marvin_acap_config_t cfg;
    marvin_acap_config_pal(&cfg);
    cfg.on_raw = sink_raw;
    cfg.user = &s;
    marvin_acap_t *a = marvin_acap_new(&cfg);
    for (unsigned k = 0; k < 6; k++)
        if (k != 3)
            feed(a, k, d + k * R, R, NULL, 0, 0, 1);
    marvin_acap_flush(a);
    marvin_acapout_raw_finish(s.raw);
    const marvin_acapout_raw_stats_t *rs = marvin_acapout_raw_stats(s.raw);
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
    marvin_acapout_txt_t t;
    memset(&t, 0, sizeof t);
    t.base = "x";
    marvin_acapout_write_txt(ft, &t, rs);
    char *txt = (char *)slurp(ft, &len);
    txt[len] = 0;
    CHECK(strstr(txt, "sample_rate_hz: 13500000") && strstr(txt, "one ADC phase per sample") &&
          !strstr(txt, "y_phase"), "decimated: txt");
    free(txt);
    fclose(ft);
    marvin_acap_free(a);
    marvin_acapout_raw_free(s.raw);
    fclose(fu);
}

/* a two-byte record lost before the phase is known: filled into the hold, swapped with it */
static void test_raw_early_loss(void)
{
    test_raw_pipeline(1, 2, 3, NREC);
}

/* a no-input capture never reports OK: araw without sync tips (round 13's dead composite input,
 * every sample 56-83), acap with the SAA7113 not locked */
typedef struct {
    marvin_acapout_level_t lv;
} level_sink_t;

static void level_raw(void *user, uint64_t rec, unsigned flags, const uint8_t *data, unsigned len)
{
    (void)rec;
    marvin_acapout_level_feed(&((level_sink_t *)user)->lv, flags, data, len);
}

static void level_run(level_sink_t *ls, int tips, int dec)
{
    static uint8_t d[2 * R];
    marvin_acapout_level_init(&ls->lv, 0x30);
    marvin_acap_config_t cfg;
    marvin_acap_config_pal(&cfg);
    cfg.on_raw = level_raw;
    cfg.user = ls;
    marvin_acap_t *a = marvin_acap_new(&cfg);
    unsigned n = dec ? R : 2 * R;
    for (unsigned k = 0; k < 40; k++) {
        for (unsigned i = 0; i < n; i++)
            d[i] = (uint8_t)(56 + (rnd() % 28));      /* flat: 56..83 */
        if (tips && (k & 1) == 0)
            for (unsigned i = 0; i < 60; i++)
                d[dec ? i : 2 * i] = 16;               /* a sync tip (Y, 1st byte of each pair) */
        feed(a, k, d, n, NULL, 0, 0, dec);
    }
    marvin_acap_flush(a);
    marvin_acap_free(a);
}

static void test_input(void)
{
    char why[200];
    level_sink_t ls;
    /* araw composite, no picture: CHECK */
    level_run(&ls, 0, 1);
    CHECKEQ(ls.lv.records, 40, "input: records seen");
    CHECK(ls.lv.min >= 56 && ls.lv.max <= 83 && ls.lv.tip_samples == 0 && ls.lv.tip_records == 0, "input: flat range");
    CHECK(!marvin_acapout_input_ok(1, 0, &ls.lv, 0x01, 0x01, why, sizeof why) && strstr(why, "no sync tips"),
          "input: araw without sync tips is not OK (the SAA7113 lock does not save it)");
    /* araw S-Video, no picture: CHECK */
    level_run(&ls, 0, 0);
    CHECK(!marvin_acapout_input_ok(1, 0, &ls.lv, -1, -1, why, sizeof why), "input: araw S-Video without tips");
    /* with sync tips: OK, whatever the SAA7113 says in bypass */
    level_run(&ls, 1, 1);
    CHECKEQ(ls.lv.tip_records, 20, "input: composite records with a tip");
    CHECK(ls.lv.min == 16 && marvin_acapout_input_ok(1, 0, &ls.lv, 0x40, 0x40, why, sizeof why), "input: composite tips");
    level_run(&ls, 1, 0);
    CHECK(ls.lv.tip_records == 20 && marvin_acapout_input_ok(1, 0, &ls.lv, -1, -1, why, sizeof why), "input: S-Video tips");
    /* nothing at all */
    marvin_acapout_level_init(&ls.lv, 0);
    CHECK(!marvin_acapout_input_ok(1, 0, &ls.lv, 0x01, 0x01, why, sizeof why), "input: araw without samples");
    /* undecodable records are filler: not counted */
    uint8_t f[8] = { 0 };
    marvin_acapout_level_feed(&ls.lv, MARVIN_ACAP_RAW_BADCODE, f, sizeof f);
    CHECKEQ(ls.lv.records, 0, "input: BADCODE skipped");
    /* acap: the SAA7113's lock (0x1f b6 HLVLN = 1: not locked) at both ends */
    CHECK(marvin_acapout_input_ok(0, 0, NULL, 0x81, 0x89, why, sizeof why), "input: acap locked");
    CHECK(!marvin_acapout_input_ok(0, 0, NULL, 0xc1, 0x81, why, sizeof why) && strstr(why, "start"), "input: acap start");
    CHECK(!marvin_acapout_input_ok(0, 0, NULL, 0x81, 0x40, why, sizeof why) && strstr(why, "end"), "input: acap end");
    CHECK(!marvin_acapout_input_ok(0, 0, NULL, -1, -1, why, sizeof why), "input: acap status not read");
    CHECK(marvin_acapout_input_ok(0, 1, NULL, 0x40, 0x40, why, sizeof why), "input: acap test pattern needs none");
    marvin_acapout_saa_text(0xc1, why, sizeof why);
    CHECK(strstr(why, "1f = c1") && strstr(why, "NOT LOCKED"), "input: status text");
    marvin_acapout_saa_text(-1, why, sizeof why);
    CHECK(!strcmp(why, "1f not read"), "input: status not read text");
}

int main(void)
{
    test_raw_pipeline(0, 50, 3, NREC);     /* Y first on VPO, uncoded */
    test_raw_pipeline(1, 50, 3, NREC);     /* Y second: swapped, held records swapped too */
    test_raw_pipeline(1, 120, 2, 20);      /* coded from record 20 (LEFT + LS4, lane 0 = Y), loss while coded */
    test_raw_pipeline(0, 0, 0, 0);         /* coded from the start */
    test_raw_early_loss();
    test_raw_unknown();
    test_raw_phase_lost();
    test_raw_decimated();
    test_input();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("OK: marvin_acapout\n");
    return 0;
}
