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

/* pin_acap against a generator of the acap image's record stream (format version 2,
 * docs/reference/fpga-acap.md#what-it-does, #record-format): a BT.656 raster (PAL 625 x 864 pairs or NTSC 525 x 858)
 * with the image's test pattern, one record per line period (video lines with payload, VBI stubs,
 * VDROP stubs, synthetic lines during sync loss with RESYNC after), each carrying the samples whose
 * LLC pair (floor(k * 281.25) + phase) falls in its period; or raw records every raw_pairs pairs.
 * Cut into 512-byte packets (records spanning packets, 1 ms padding, drop counts) and fed through
 * pin_fpkt into pin_acap, with lost packets, whole-record drops, flagged lines and video gaps.
 *
 * With a path argument: reads a packet file as the HDL simulation writes it ("P <ep 2|6> <cycle>
 * <1024 hex digits>" per line, "N" = new stream session) and prints what pin_acap reconstructs.
 * Options before the path: --ntsc, --line-len N, --max-bad N, --raw-pairs N, --line-pairs N
 * (2-D reference distance of coded raw records), --raw-out FILE (every raw record, decoded: "rec
 * flags hex"). Coded raw records are also re-encoded with the reference encoder
 * (pin_acap_code_raw, from the decoded bytes and the decoder's own reference) and compared with
 * the FPGA's bytes: any difference is an error (bit-exactness of the HDL coder). --trace-out FILE:
 * the reference encoder's per-sample values of each coded record ("R", then "lane x p k z" per
 * sample, lane 0 first), as tb_acap's +ctrace writes them from the HDL (compare_ctrace.py). */

#include "pin_acap.h"
#include "pin_acapdiag.h"
#include "pin_codec.h"
#include "pin_fpkt.h"

#include "acap_comp_slice.h"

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
        unsigned long long _a = (unsigned long long)(a), _b = (unsigned long long)(b);       \
        if (_a != _b) {                                                                      \
            printf("FAIL %s:%d: %s: %llu != %llu\n", __FILE__, __LINE__, msg, _a, _b);       \
            g_failures++;                                                                    \
        }                                                                                    \
    } while (0)

static uint32_t g_rng = 4242;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

/* ------------------------------------------------------------------ raster and pattern */

typedef struct {
    unsigned total_lines, ppl;
    unsigned fchg[2];          /* frame line whose EAV makes F = 0 / F = 1 */
} raster_t;

static const raster_t PAL = { 625, 864, { 1, 313 } };
static const raster_t NTSC = { 525, 858, { 4, 266 } };

/* F of frame line L (1-based) */
static unsigned raster_f(const raster_t *r, unsigned L)
{
    return (L >= r->fchg[0] && L < r->fchg[1]) ? 0 : 1;
}

/* the image's generator: byte s of the active part of frame line fl (1-based) in frame fc */
static uint8_t pattern(uint64_t fc, unsigned fl, unsigned s)
{
    return (uint8_t)(1 + (fc + 3u * (fl - 1) + s) % 254);
}

/* frame line of row r under the geometry */
static unsigned row_line(const pin_acap_config_t *c, const raster_t *r, unsigned row)
{
    unsigned F = (row & 1) ? (c->top_f ^ 1) : c->top_f;
    unsigned li = c->field_first[F] + row / 2;
    return li + r->fchg[F];
}

static int16_t sample_l(uint64_t i)
{
    return (int16_t)(1 + i % 30000);
}

static int16_t sample_r(uint64_t i)
{
    return (int16_t)-(int)(1 + i % 20000);
}

static uint8_t raw_byte(uint64_t rec, unsigned i)
{
    return (uint8_t)(rec * 7 + i);
}

/* ------------------------------------------------------------------ generator */

#define MAXEV 16
#define PHASE 37               /* LLC pair of sample 0 */
#define G_START (-25)          /* the stream starts at the EAV of this line (frame 0 line 1 = 0) */

typedef struct {
    int64_t g;
    unsigned flags;
} gline_ev_t;

typedef struct {
    /* settings */
    raster_t r;
    pin_acap_config_t acfg;    /* geometry the image sends (window = active lines) */
    int raw;                   /* raw mode */
    int raw_dec;
    unsigned raw_pairs;
    int64_t end_pairs;         /* stream length */
    unsigned frames;           /* video in frames 0..frames-1 (else stubs: video off) */
    unsigned off_from, off_to; /* video off for frames in [off_from, off_to) */
    int64_t sl_from, sl_to;    /* sync loss: no EAV for lines in [sl_from, sl_to) */
    int64_t vd_from, vd_to;    /* VDROP for lines in [vd_from, vd_to) */
    int64_t rd_from, rd_to;    /* records of lines (raw: record numbers) in [rd_from, rd_to) dropped */
    gline_ev_t flag_ev[MAXEV];
    unsigned nflag;
    int64_t drop_rec[MAXEV];   /* more records of lines dropped whole */
    unsigned ndrop_rec;
    unsigned loss_pcm;         /* packets lost per 100000 */
    int64_t loss_until;        /* no random loss after this pair */
    unsigned burst_from, burst_len;
    FILE *out;
    pin_fpkt_t *f;
    /* state */
    uint8_t buf[PIN_FPKT_PAYLOAD];
    unsigned n;
    int boundary;
    uint32_t seq;
    unsigned dropped;
    int64_t since;
    uint64_t npk;
    uint64_t knext;            /* next sample */
    /* results */
    uint64_t packets_lost, records, records_dropped, samples_dropped, window_vdrop, synth;
} gen_t;

static void gen_init(gen_t *g, const raster_t *r, const pin_acap_config_t *acfg)
{
    memset(g, 0, sizeof(*g));
    g->r = *r;
    g->acfg = *acfg;
    g->raw_pairs = 432;
    g->loss_until = INT64_MAX;
    g->boundary = -1;
    g->off_from = g->off_to = 0;
    g->sl_from = g->sl_to = g->vd_from = g->vd_to = g->rd_from = g->rd_to = -1000000;
}

static void gen_packet(gen_t *g, int64_t now)
{
    pin_fpkt_header_t h;
    memset(&h, 0, sizeof(h));
    h.stream = PIN_FPKT_ST_VIDEO;
    h.design = PIN_FPKT_DESIGN_ACAP;
    h.version = PIN_FPKT_VERSION;
    h.seq = g->seq++;
    h.offset = g->boundary < 0 ? PIN_FPKT_NO_BOUNDARY : (unsigned)g->boundary;
    h.dropped = g->dropped > 63 ? 63 : g->dropped;
    h.flags = (h.dropped ? PIN_FPKT_FLAG_DROPPED : 0) | (g->npk == 0 ? PIN_FPKT_FLAG_START : 0);
    g->dropped = 0;
    uint8_t pkt[PIN_FPKT_SIZE];
    pin_fpkt_build(pkt, &h, g->buf);
    unsigned ep = (unsigned)(g->npk & 1);
    int lost = 0;
    if (g->npk > 0 && now < g->loss_until && rnd() % 100000 < g->loss_pcm)
        lost = 1;
    if (g->burst_len && g->npk >= g->burst_from && g->npk < (uint64_t)g->burst_from + g->burst_len)
        lost = 1;
    g->npk++;
    g->n = 0;
    g->boundary = -1;
    if (lost) {
        g->packets_lost++;
        return;
    }
    if (g->f)
        pin_fpkt_feed(g->f, ep, pkt, PIN_FPKT_SIZE, (uint64_t)(now / 13500));
    if (g->out) {
        fprintf(g->out, "P %u %llu ", ep ? 6u : 2u, (unsigned long long)(now * 20 / 9));
        for (unsigned i = 0; i < PIN_FPKT_SIZE; i++)
            fprintf(g->out, "%02x", pkt[i]);
        fputc('\n', g->out);
    }
}

static void gen_byte(gen_t *g, uint8_t b, int boundary, int64_t now)
{
    if (g->n == 0)
        g->since = now;
    if (boundary && g->boundary < 0)
        g->boundary = (int)g->n;
    g->buf[g->n++] = b;
    if (g->n == PIN_FPKT_PAYLOAD)
        gen_packet(g, now);
}

static void gen_pad(gen_t *g, int64_t now)
{
    while (g->n)
        gen_byte(g, 0, 1, now);
}

static int64_t sample_pair(uint64_t k)
{
    return (int64_t)(k * 1125 / 4) + PHASE;
}

/* Closes the record [.., end): header h[0..6] (byte 3-5 filled here), payload, the samples. */
static void gen_record(gen_t *g, uint8_t *h, const uint8_t *payload, unsigned plen, int64_t end, int drop)
{
    uint64_t k0 = g->knext;
    unsigned n = 0;
    while (sample_pair(g->knext) < end) {
        g->knext++;
        n++;
    }
    if (n > 7) {
        printf("generator: %u samples in one record\n", n);
        exit(1);
    }
    g->records++;
    if (drop) {
        g->records_dropped++;
        g->samples_dropped += n;
        g->dropped++;
        return;
    }
    h[3] = (uint8_t)k0;
    h[4] = (uint8_t)(k0 >> 8);
    h[5] = (uint8_t)n;
    unsigned len = PIN_ACAP_HEADER + plen + 4 * n;
    gen_byte(g, (uint8_t)(PIN_ACAP_REC_LINE << 4 | len >> 8), 1, end);
    gen_byte(g, (uint8_t)len, 0, end);
    for (unsigned i = 0; i < PIN_ACAP_HEADER; i++)
        gen_byte(g, h[i], 0, end);
    for (unsigned i = 0; i < plen; i++)
        gen_byte(g, payload[i], 0, end);
    for (unsigned i = 0; i < n; i++) {
        int16_t l = sample_l(k0 + i), r = sample_r(k0 + i);
        gen_byte(g, (uint8_t)l, 0, end);
        gen_byte(g, (uint8_t)((uint16_t)l >> 8), 0, end);
        gen_byte(g, (uint8_t)r, 0, end);
        gen_byte(g, (uint8_t)((uint16_t)r >> 8), 0, end);
    }
    if (g->n && end - g->since >= 13500)
        gen_pad(g, end);
}

static int in_range(int64_t v, int64_t from, int64_t to)
{
    return v >= from && v < to;
}

static int64_t floordiv64(int64_t a, int64_t b)
{
    int64_t q = a / b;
    if ((a % b) != 0 && ((a < 0) != (b < 0)))
        q--;
    return q;
}

static void gen_run_raw(gen_t *g)
{
    static uint8_t payload[2048];
    unsigned plen = g->raw_dec ? g->raw_pairs : 2 * g->raw_pairs;
    for (uint64_t j = 0;; j++) {
        int64_t end = (int64_t)(j + 1) * g->raw_pairs;
        uint8_t h[7] = { PIN_ACAP_H_RAW | PIN_ACAP_H_PAYLOAD, (uint8_t)j, (uint8_t)(j >> 8), 0, 0, 0, 0 };
        for (unsigned i = 0; i < plen; i++)
            payload[i] = raw_byte(j, i);
        int drop = in_range((int64_t)j, g->rd_from, g->rd_to);
        for (unsigned i = 0; i < g->ndrop_rec; i++)
            if (g->drop_rec[i] == (int64_t)j)
                drop = 1;
        gen_record(g, h, payload, plen, end, drop);
        if (end >= g->end_pairs)
            break;
    }
    gen_pad(g, g->end_pairs);
}

/* The BT.656 stream: one record per line period (real or synthetic). */
static void gen_run(gen_t *g)
{
    if (g->raw) {
        gen_run_raw(g);
        return;
    }
    const raster_t *r = &g->r;
    const pin_acap_config_t *c = &g->acfg;
    static uint8_t payload[2048];
    int64_t ppl = r->ppl;
    /* the open record */
    int64_t b = 0;             /* its start (pair) */
    int64_t gl = G_START;      /* its real line (last real line for a synthetic one) */
    int synth = 0;
    int known = 0;
    unsigned F = raster_f(r, (unsigned)((G_START % (int64_t)r->total_lines + r->total_lines) % r->total_lines) + 1);
    unsigned li = 0x7ff, fc = 0;
    int fstart = 0, resync = 0;
    for (;;) {
        /* the next boundary */
        int64_t gn = gl + 1;
        if (in_range(gn, g->sl_from, g->sl_to))
            gn = g->sl_to;
        int64_t te = (gn - G_START) * ppl, tsyn = b + ppl + 32;
        int is_synth = te > tsyn;
        int64_t end = is_synth ? tsyn : te;

        /* close the open record */
        uint8_t h[7] = { 0 };
        unsigned plen = 0;
        int drop = 0;
        int64_t k = floordiv64(gl, r->total_lines);
        unsigned L = (unsigned)(gl - k * r->total_lines) + 1;
        if (synth) {
            h[0] = (uint8_t)(F | PIN_ACAP_H_SYNTH);
            g->synth++;
        } else {
            int window = li != 0x7ff && li >= c->field_first[F] && li < c->field_first[F] + c->field_lines[F];
            int von = k >= 0 && k < (int64_t)g->frames && !(k >= g->off_from && k < g->off_to);
            h[0] = (uint8_t)(F | (window ? 0 : PIN_ACAP_H_V) | (fstart ? PIN_ACAP_H_FSTART : 0) |
                             (resync ? PIN_ACAP_H_RESYNC : 0));
            if (window && von) {
                if (in_range(gl, g->vd_from, g->vd_to)) {
                    h[0] |= PIN_ACAP_H_VDROP;
                    g->window_vdrop++;
                } else {
                    unsigned flags = 0;
                    for (unsigned i = 0; i < g->nflag; i++)
                        if (g->flag_ev[i].g == gl)
                            flags = g->flag_ev[i].flags;
                    for (unsigned s = 0; s < c->line_len; s++)
                        payload[s] = pattern((uint64_t)k, L, s);
                    if (flags & (PIN_ACAP_LINE_SHORT | PIN_ACAP_LINE_TIMEOUT | PIN_ACAP_LINE_LOST |
                                 PIN_ACAP_LINE_NOEAV))
                        memset(payload + c->line_len / 2, 0, c->line_len - c->line_len / 2);
                    h[0] |= PIN_ACAP_H_PAYLOAD;
                    h[6] = (uint8_t)flags;
                    plen = c->line_len;
                }
            }
            drop = in_range(gl, g->rd_from, g->rd_to);
            for (unsigned i = 0; i < g->ndrop_rec; i++)
                if (g->drop_rec[i] == gl)
                    drop = 1;
        }
        unsigned w = li | (fc & 31) << 11;
        h[1] = (uint8_t)w;
        h[2] = (uint8_t)(w >> 8);
        gen_record(g, h, payload, plen, end, drop);
        if (end >= g->end_pairs)
            break;

        /* open the next one */
        b = end;
        resync = 0;
        fstart = 0;
        if (is_synth) {
            if (li != 0x7ff && li < 0x7fe)
                li++;
            synth = 1;
        } else {
            resync = synth;
            synth = 0;
            gl = gn;
            int64_t kn = floordiv64(gn, r->total_lines);
            unsigned Ln = (unsigned)(gn - kn * r->total_lines) + 1;
            unsigned Fn = raster_f(r, Ln);
            if (Fn != F) {
                if (known)
                    fc++;
                known = 1;
                fstart = 1;
                li = 0;
            } else if (li != 0x7ff && li < 0x7fe) {
                li++;
            }
            F = Fn;
        }
    }
    gen_pad(g, g->end_pairs);
}

/* ------------------------------------------------------------------ receiver */

#define MAXSLOTS 4096
typedef struct {
    const pin_acap_config_t *cfg;
    const raster_t *r;
    int check_pattern;         /* frames map to slot = frame index */
    uint64_t nslots;
    unsigned flags[MAXSLOTS];
    int64_t src[MAXSLOTS];     /* frame index shown, -1 black */
    unsigned rows_flagged[MAXSLOTS], rows_missing[MAXSLOTS];
    int pos_exact[MAXSLOTS];
    uint8_t *lastpix, *black;
    int have_last;
    int64_t last_src;
    unsigned bad_content, bad_order, flagged_rows_seen;
    uint64_t audio_n, audio_zero, audio_bad, audio_noncontig;
    uint64_t raw_records, raw_bad, raw_bytes;
    uint64_t raw_last;
} recv_t;

static void on_frame(void *user, uint64_t slot, const uint8_t *frame, unsigned line_len, unsigned h,
                     unsigned flags, const pin_acap_frame_info_t *info)
{
    recv_t *rv = user;
    if (slot != rv->nslots)
        rv->bad_order++;
    rv->nslots++;
    size_t fsize = (size_t)line_len * h;
    if (!rv->lastpix)
        rv->lastpix = malloc(fsize);
    int64_t src = -1;
    if (flags & PIN_ACAP_FRAME_BLACK) {
        if (info || (rv->have_last && !(flags & PIN_ACAP_FRAME_NOVIDEO)))
            rv->bad_content++;
        if (!rv->black) {
            rv->black = malloc(fsize);
            for (size_t i = 0; i < fsize; i++)
                rv->black[i] = (i & 1) ? 0x10 : 0x80;
        }
        if (memcmp(frame, rv->black, fsize))
            rv->bad_content++;
    } else if (flags & PIN_ACAP_FRAME_REPEATED) {
        if (!rv->have_last || memcmp(frame, rv->lastpix, fsize))
            rv->bad_content++;
        src = rv->last_src;
    } else {
        src = (int64_t)slot;
        for (unsigned row = 0; row < h; row++) {
            const uint8_t *p = frame + (size_t)row * line_len;
            unsigned st = info->row_status[row];
            if (st == PIN_ACAP_ROW_FLAGGED) {
                rv->flagged_rows_seen++;
                continue;
            }
            if (st == PIN_ACAP_ROW_MISSING) {
                if (rv->have_last && memcmp(p, rv->lastpix + (size_t)row * line_len, line_len))
                    rv->bad_content++;
                continue;
            }
            if (rv->check_pattern) {
                unsigned fl = row_line(rv->cfg, rv->r, row);
                for (unsigned s = 0; s < line_len; s++)
                    if (p[s] != pattern(slot, fl, s)) {
                        rv->bad_content++;
                        break;
                    }
            }
        }
        if (!!(flags & PIN_ACAP_FRAME_DAMAGED) != (info->rows_missing + info->rows_flagged > 0))
            rv->bad_content++;
        memcpy(rv->lastpix, frame, fsize);
        rv->have_last = 1;
        rv->last_src = src;
    }
    if (slot < MAXSLOTS) {
        rv->flags[slot] = flags;
        rv->src[slot] = src;
        rv->rows_flagged[slot] = info ? info->rows_flagged : 0;
        rv->rows_missing[slot] = info ? info->rows_missing : 0;
        rv->pos_exact[slot] = info ? info->pos_exact : 0;
    }
}

static void on_audio(void *user, uint64_t first, const int16_t *pcm, unsigned n)
{
    recv_t *rv = user;
    if (first != rv->audio_n)
        rv->audio_noncontig++;
    for (unsigned i = 0; i < n; i++) {
        uint64_t pos = first + i;
        int16_t l = pcm[2 * i], r = pcm[2 * i + 1];
        if (l == 0 && r == 0)
            rv->audio_zero++;
        else if (l != sample_l(pos) || r != sample_r(pos))
            rv->audio_bad++;
    }
    rv->audio_n = first + n;
}

static void on_raw(void *user, uint64_t rec, unsigned flags, const uint8_t *data, unsigned len)
{
    (void)flags;
    recv_t *rv = user;
    if (rv->raw_records && rec <= rv->raw_last)
        rv->raw_bad++;
    rv->raw_last = rec;
    rv->raw_records++;
    rv->raw_bytes += len;
    for (unsigned i = 0; i < len; i++)
        if (data[i] != raw_byte(rec, i)) {
            rv->raw_bad++;
            break;
        }
}

/* ------------------------------------------------------------------ harness */

typedef struct {
    gen_t g;
    pin_acap_config_t cfg;
    recv_t rv;
    pin_acap_t *a;
    pin_fpkt_t *f;
} run_t;

static void run_setup(run_t *t, int ntsc)
{
    memset(t, 0, sizeof(*t));
    if (ntsc)
        pin_acap_config_ntsc(&t->cfg);
    else
        pin_acap_config_pal(&t->cfg);
    /* these tests check the grid itself from sample 0 (all audio delivered, slot k from k x spf);
     * the aligned start (slot 0 = the first frame start) is tested in test_pin_anacap (edges) */
    t->cfg.align = 0;
    gen_init(&t->g, ntsc ? &NTSC : &PAL, &t->cfg);
    t->rv.cfg = &t->cfg;
    t->rv.r = ntsc ? &NTSC : &PAL;
    t->rv.check_pattern = 1;
}

/* frames of video, a stream long enough for `slots` whole slots (plus a bit) */
static void run_go(run_t *t, unsigned frames, unsigned slots)
{
    t->g.frames = frames;
    uint64_t samples = (uint64_t)slots * t->cfg.spf_num / t->cfg.spf_den + 50;
    t->g.end_pairs = sample_pair(samples);
    t->g.acfg = t->cfg;
    t->cfg.on_frame = on_frame;
    t->cfg.on_audio = on_audio;
    t->cfg.on_raw = on_raw;
    t->cfg.user = &t->rv;
    t->a = pin_acap_new(&t->cfg);
    pin_fpkt_config_t fc = { PIN_FPKT_DESIGN_ACAP, 2, 4096, 1000, pin_acap_on_record, t->a };
    t->f = pin_fpkt_new(&fc);
    t->g.f = t->f;
    gen_run(&t->g);
    pin_fpkt_flush(t->f);
    pin_acap_flush(t->a);
}

static void run_free(run_t *t)
{
    pin_acap_free(t->a);
    pin_fpkt_free(t->f);
    free(t->rv.lastpix);
    free(t->rv.black);
}

static void check_common(const char *what, run_t *t)
{
    const pin_acap_stats_t *s = pin_acap_stats(t->a);
    char m[256];
    uint64_t total = t->g.knext;
    snprintf(m, sizeof(m), "%s: slots = audio / samples per slot", what);
    CHECKEQ(s->slots, total * t->cfg.spf_den / t->cfg.spf_num, m);
    CHECKEQ(t->rv.nslots, s->slots, m);
    snprintf(m, sizeof(m), "%s: slot order", what);
    CHECKEQ(t->rv.bad_order, 0, m);
    snprintf(m, sizeof(m), "%s: frame content", what);
    CHECKEQ(t->rv.bad_content, 0, m);
    snprintf(m, sizeof(m), "%s: audio continuous and exact", what);
    CHECKEQ(t->rv.audio_noncontig, 0, m);
    CHECKEQ(t->rv.audio_bad, 0, m);
    CHECKEQ(t->rv.audio_zero, s->audio_fill, m);
    CHECKEQ(t->rv.audio_n, total, m);
    CHECKEQ(s->audio_samples, total, m);
    CHECKEQ(s->audio_received + s->audio_fill, total, m);
    snprintf(m, sizeof(m), "%s: malformed", what);
    CHECKEQ(s->malformed, 0, m);
    CHECKEQ(s->unknown, 0, m);
    CHECKEQ(s->audio_jumps, 0, m);
    CHECKEQ(s->slots, s->slots_good + s->slots_damaged + s->slots_repeated + s->slots_black, m);
    const pin_fpkt_stats_t *fs = pin_fpkt_stats(t->f);
    snprintf(m, sizeof(m), "%s: fpkt", what);
    CHECKEQ(fs->stream[3].framing_errors, 0, m);
    CHECKEQ(fs->stream[3].lost, t->g.packets_lost, m);
    CHECKEQ(fs->stream[3].dropped, t->g.records_dropped, m);
    if (!t->g.packets_lost) {
        snprintf(m, sizeof(m), "%s: records", what);
        CHECKEQ(s->records, t->g.records - t->g.records_dropped, m);
        CHECKEQ(s->audio_fill, t->g.samples_dropped, m);
    }
}

/* ------------------------------------------------------------------ tests */

static void test_clean(const char *what, int ntsc, unsigned frames)
{
    run_t t;
    run_setup(&t, ntsc);
    run_go(&t, frames, frames + 3);
    check_common(what, &t);
    const pin_acap_stats_t *s = pin_acap_stats(t.a);
    char m[200];
    snprintf(m, sizeof(m), "%s: slots", what);
    CHECKEQ(s->slots, frames + 3, m);
    CHECKEQ(s->slots_good, frames, m);
    CHECKEQ(s->slots_repeated, 3, m);
    unsigned wrong = 0;
    for (unsigned k = 0; k < frames; k++)
        if (t.rv.flags[k] != 0 || t.rv.src[k] != k || !t.rv.pos_exact[k])
            wrong++;
    for (unsigned k = frames; k < frames + 3; k++)
        if (t.rv.flags[k] != PIN_ACAP_FRAME_REPEATED || t.rv.src[k] != frames - 1)
            wrong++;
    CHECKEQ(wrong, 0, m);
    snprintf(m, sizeof(m), "%s: lines", what);
    unsigned h = pin_acap_height(t.a);
    CHECKEQ(s->lines_ok, (uint64_t)frames * h, m);
    CHECKEQ(s->lines_flagged + s->lines_outside + s->lines_unplaced + s->lines_late + s->lines_vdrop, 0, m);
    CHECKEQ(s->records_missing + s->fields_inferred + s->synth, 0, m);
    CHECK(s->stubs > 0 && s->field_starts >= 2u * frames, m);
    CHECKEQ(s->frames_good, frames, m);
    CHECKEQ(s->frames, s->frames_good + s->frames_incomplete, m);   /* the rest: fields of stubs */
    CHECKEQ(s->frames_extra + s->frames_late + s->frames_unplaced + s->frames_unemitted, 0, m);
    CHECKEQ(s->audio_fill, 0, m);
    const pin_fpkt_stats_t *fs = pin_fpkt_stats(t.f);
    CHECK(fs->stream[3].pad_bytes > 0, "padding was exercised");
    run_free(&t);
}

static void test_loss(const char *what, unsigned loss, unsigned burst_from, unsigned burst_len)
{
    run_t t;
    run_setup(&t, 0);
    t.g.loss_pcm = loss;
    t.g.burst_from = burst_from;
    t.g.burst_len = burst_len;
    t.g.loss_until = (int64_t)(12 * 1920) * 1125 / 4;
    run_go(&t, 12, 13);
    check_common(what, &t);
    const pin_acap_stats_t *s = pin_acap_stats(t.a);
    char m[200];
    snprintf(m, sizeof(m), "%s: losses", what);
    CHECK(t.g.packets_lost > 0, m);
    CHECK(s->audio_gaps > 0 && s->audio_fill > 0, m);
    unsigned not_shown = 0;
    for (unsigned k = 0; k < 12; k++) {
        not_shown += t.rv.src[k] != k;
        CHECK(t.rv.src[k] == k || (t.rv.flags[k] & (PIN_ACAP_FRAME_REPEATED | PIN_ACAP_FRAME_BLACK)), m);
    }
    CHECK(not_shown > 0 && s->slots_repeated + s->slots_black == not_shown + 1, m);
    printf("  %s: packets lost %llu, slots good %llu, repeated %llu, black %llu, records missing %llu, "
           "audio fill %llu\n",
           what, (unsigned long long)t.g.packets_lost, (unsigned long long)s->slots_good,
           (unsigned long long)s->slots_repeated, (unsigned long long)s->slots_black,
           (unsigned long long)s->records_missing, (unsigned long long)s->audio_fill);
    run_free(&t);
}

static void test_vdrop(void)
{
    run_t t;
    run_setup(&t, 0);
    t.g.vd_from = 2 * 625 + 50;    /* frame 2 lines 51..200 */
    t.g.vd_to = 2 * 625 + 200;
    run_go(&t, 8, 9);
    check_common("vdrop", &t);
    const pin_acap_stats_t *s = pin_acap_stats(t.a);
    CHECKEQ(t.g.window_vdrop, 150, "vdrop: generator");
    CHECKEQ(s->lines_vdrop, 150, "vdrop: counted");
    CHECKEQ(s->audio_fill, 0, "vdrop: audio untouched");
    CHECK(t.rv.flags[2] == PIN_ACAP_FRAME_REPEATED && t.rv.src[2] == 1, "vdrop: slot 2 repeats 1");
    CHECKEQ(s->slots_good, 7, "vdrop: good");
    run_free(&t);
}

static void test_record_drops(void)
{
    run_t t;
    run_setup(&t, 0);
    t.g.rd_from = 3 * 625 + 100;   /* 10 records of frame 3 */
    t.g.rd_to = 3 * 625 + 110;
    t.g.drop_rec[t.g.ndrop_rec++] = 5 * 625;        /* FSTART of frame 5 (F = 0) */
    t.g.drop_rec[t.g.ndrop_rec++] = 6 * 625 + 312;  /* FSTART of frame 6's F = 1 field */
    run_go(&t, 8, 9);
    check_common("record drops", &t);
    const pin_acap_stats_t *s = pin_acap_stats(t.a);
    CHECKEQ(s->records_missing, 12, "record drops: line gaps");
    CHECKEQ(s->audio_gaps, 3, "record drops: audio gaps");
    CHECK(s->audio_fill == t.g.samples_dropped && s->audio_fill > 30, "record drops: fill exact");
    CHECKEQ(s->fields_inferred, 2, "record drops: fields inferred");
    CHECK(t.rv.flags[3] == PIN_ACAP_FRAME_REPEATED && t.rv.src[3] == 2, "record drops: slot 3 repeats 2");
    CHECK(t.rv.flags[5] == 0 && t.rv.src[5] == 5 && !t.rv.pos_exact[5], "record drops: frame 5 placed by estimate");
    CHECK(t.rv.flags[6] == 0 && t.rv.src[6] == 6 && t.rv.pos_exact[6], "record drops: frame 6 good");
    CHECKEQ(s->slots_good, 7, "record drops: good");
    run_free(&t);
}

static void test_sync_loss(void)
{
    run_t t;
    run_setup(&t, 0);
    t.g.sl_from = 3 * 625 + 100;   /* frame 3 line 101 .. frame 4 line 400 */
    t.g.sl_to = 4 * 625 + 400;
    run_go(&t, 9, 10);
    check_common("sync loss", &t);
    const pin_acap_stats_t *s = pin_acap_stats(t.a);
    CHECK(s->synth > 0 && s->synth == t.g.synth, "sync loss: synthetic lines");
    CHECKEQ(s->resyncs, 1, "sync loss: resync");
    CHECKEQ(s->audio_fill, 0, "sync loss: audio continuous without fill");
    CHECK(t.rv.flags[3] == (PIN_ACAP_FRAME_BLACK | PIN_ACAP_FRAME_NOVIDEO), "sync loss: slot 3 no video");
    CHECK(t.rv.flags[4] == (PIN_ACAP_FRAME_BLACK | PIN_ACAP_FRAME_NOVIDEO), "sync loss: slot 4 no video");
    for (unsigned k = 5; k < 9; k++)
        CHECK(t.rv.flags[k] == 0 && t.rv.src[k] == k, "sync loss: video back");
    CHECKEQ(s->slots_novideo, 2, "sync loss: novideo slots");
    run_free(&t);

    /* the same with repeats instead of black */
    run_setup(&t, 0);
    t.cfg.novideo_black = 0;
    t.g.sl_from = 3 * 625 + 100;
    t.g.sl_to = 4 * 625 + 400;
    run_go(&t, 9, 10);
    check_common("sync loss, repeat", &t);
    CHECK(t.rv.flags[3] == PIN_ACAP_FRAME_REPEATED && t.rv.src[4] == 2, "sync loss: repeats");
    run_free(&t);
}

static void test_flags(unsigned max_bad)
{
    static const unsigned fl[6] = { PIN_ACAP_LINE_SHORT, PIN_ACAP_LINE_LONG, PIN_ACAP_LINE_NOEAV,
                                    PIN_ACAP_LINE_TIMEOUT, PIN_ACAP_LINE_LOST,
                                    PIN_ACAP_LINE_PROT | PIN_ACAP_LINE_FVCHG };
    run_t t;
    run_setup(&t, 0);
    t.cfg.max_bad_rows = max_bad;
    t.cfg.long_ok = 0;              /* every flag rejects (long_ok: test_long_ok) */
    for (unsigned i = 0; i < 6; i++)
        t.g.flag_ev[t.g.nflag++] = (gline_ev_t){ (int64_t)(1 + i) * 625 + 49 + 100 * i, fl[i] };
    run_go(&t, 8, 9);
    check_common(max_bad ? "flags, tolerated" : "flags", &t);
    const pin_acap_stats_t *s = pin_acap_stats(t.a);
    CHECKEQ(s->lines_flagged, 6, "flags: lines");
    CHECKEQ(s->lines_ok, 8 * 576 - 6, "flags: good lines");
    static const unsigned bitcount[8] = { 1, 1, 1, 1, 1, 1, 1, 0 };
    for (int b = 0; b < 8; b++)
        CHECKEQ(s->line_flag[b], bitcount[b], "flags: per bit");
    CHECKEQ(s->frames_flagged, 6, "flags: frames complete with flagged lines");
    for (unsigned k = 1; k <= 6; k++) {
        if (max_bad)
            CHECK(t.rv.flags[k] == PIN_ACAP_FRAME_DAMAGED && t.rv.src[k] == k && t.rv.rows_flagged[k] == 1 &&
                      t.rv.rows_missing[k] == 0,
                  "flags: damaged frame accepted");
        else
            CHECK(t.rv.flags[k] == PIN_ACAP_FRAME_REPEATED && t.rv.src[k] == 0, "flags: repeated");
    }
    if (max_bad) {
        CHECKEQ(s->slots_damaged, 6, "flags: damaged slots");
        CHECKEQ(t.rv.flagged_rows_seen, 6, "flags: row status");
    } else {
        CHECKEQ(s->frames_rejected, 6 + s->frames_incomplete, "flags: rejected (+ the stub-only frames)");
    }
    run_free(&t);
}

/* hardware 2026-12-18 (composite): LONG lines (truncated at line_len) made whole frames repeat;
 * with long_ok (default) a LONG-only row is a good row, counted in lines_truncated */
static void test_long_ok(void)
{
    run_t t;
    run_setup(&t, 0);
    t.g.flag_ev[t.g.nflag++] = (gline_ev_t){ 2 * 625 + 149, PIN_ACAP_LINE_LONG };
    t.g.flag_ev[t.g.nflag++] = (gline_ev_t){ 3 * 625 + 149, PIN_ACAP_LINE_LONG | PIN_ACAP_LINE_SHORT };
    run_go(&t, 6, 7);
    check_common("long ok", &t);
    const pin_acap_stats_t *s = pin_acap_stats(t.a);
    CHECKEQ(s->lines_truncated, 1, "long ok: truncated line used");
    CHECKEQ(s->line_flag[1], 2, "long ok: LONG still counted per bit");
    CHECK(t.rv.flags[2] == 0 && t.rv.src[2] == 2, "long ok: frame with a LONG line is good");
    CHECK(t.rv.flags[3] == PIN_ACAP_FRAME_REPEATED, "long ok: LONG + SHORT still rejects");
    run_free(&t);
}

static void test_video_off(void)
{
    run_t t;
    run_setup(&t, 0);
    t.g.off_from = 3;
    t.g.off_to = 7;
    run_go(&t, 10, 12);
    check_common("video off", &t);
    const pin_acap_stats_t *s = pin_acap_stats(t.a);
    for (unsigned k = 3; k < 7; k++)
        CHECK(t.rv.flags[k] == PIN_ACAP_FRAME_REPEATED && t.rv.src[k] == 2, "video off: repeats frame 2");
    for (unsigned k = 7; k < 10; k++)
        CHECK(t.rv.flags[k] == 0 && t.rv.src[k] == k, "video off: video back");
    CHECKEQ(s->slots_good, 6, "video off: good");
    CHECKEQ(s->slots_novideo, 0, "video off: not sync loss");
    run_free(&t);

    run_setup(&t, 0);
    t.g.off_from = 0;
    t.g.off_to = 2;
    run_go(&t, 5, 6);
    check_common("video late", &t);
    s = pin_acap_stats(t.a);
    CHECK(t.rv.flags[0] == PIN_ACAP_FRAME_BLACK && t.rv.flags[1] == PIN_ACAP_FRAME_BLACK, "video late: black");
    CHECK(t.rv.flags[2] == 0 && t.rv.src[2] == 2, "video late: first frame");
    run_free(&t);

    run_setup(&t, 1);
    run_go(&t, 0, 3001);
    check_common("ntsc, no video, many slots", &t);
    s = pin_acap_stats(t.a);
    CHECKEQ(s->slots_black, s->slots, "no video: black");
    CHECKEQ(s->slots, 3001, "ntsc: 3001 slots of 1601.6");
    CHECKEQ(pin_acap_slot_start(t.a, 5), 8008, "ntsc: slot 5");
    CHECKEQ(pin_acap_slot_start(t.a, 7), 11211, "ntsc: slot 7");
    run_free(&t);
}

static void test_raw(int dec)
{
    run_t t;
    run_setup(&t, 0);
    t.g.raw = 1;
    t.g.raw_dec = dec;
    t.g.rd_from = 100;
    t.g.rd_to = 103;
    t.g.drop_rec[t.g.ndrop_rec++] = 500;
    t.rv.check_pattern = 0;
    run_go(&t, 0, 30);
    const char *what = dec ? "raw decimated" : "raw";
    check_common(what, &t);
    const pin_acap_stats_t *s = pin_acap_stats(t.a);
    uint64_t sent = t.g.records - t.g.records_dropped;
    CHECKEQ(s->raw_records, sent, what);
    CHECKEQ(t.rv.raw_records, sent, what);
    CHECKEQ(t.rv.raw_bad, 0, what);
    CHECKEQ(s->raw_gaps, 2, what);
    CHECKEQ(s->raw_lost, 4, what);
    CHECKEQ(s->raw_next, t.g.records, what);
    CHECKEQ(s->raw_decimated, dec ? sent : 0, what);
    CHECKEQ(t.rv.raw_bytes, sent * (dec ? 432 : 864), what);
    CHECKEQ(s->audio_gaps, 2, what);
    CHECKEQ(s->slots_black, s->slots, what);
    run_free(&t);

    /* with packet loss */
    run_setup(&t, 0);
    t.g.raw = 1;
    t.g.raw_dec = dec;
    t.g.loss_pcm = 500;
    t.g.loss_until = 25 * 1920 * 1125 / 4;
    t.rv.check_pattern = 0;
    run_go(&t, 0, 30);
    check_common(what, &t);
    s = pin_acap_stats(t.a);
    CHECKEQ(t.rv.raw_bad, 0, what);
    CHECKEQ(s->raw_records + s->raw_lost, t.g.records, what);
    CHECK(s->raw_lost > 0, what);
    run_free(&t);
}

/* direct records: the 16-bit counters wrap */
static void test_counter_wrap(void)
{
    pin_acap_config_t c;
    pin_acap_config_pal(&c);
    c.raw_pairs = 0;
    recv_t rv;
    memset(&rv, 0, sizeof(rv));
    c.on_audio = on_audio;
    c.on_raw = on_raw;
    c.user = &rv;
    pin_acap_t *a = pin_acap_new(&c);
    uint8_t rec[7 + 4 + 28];
    uint64_t k = 0;
    for (uint64_t j = 0; j < 70000; j++) {
        if (j == 66000) {
            j += 5;     /* 5 records lost: their samples too */
            k += 5 * 3;
        }
        rec[0] = PIN_ACAP_H_RAW | PIN_ACAP_H_PAYLOAD;
        rec[1] = (uint8_t)j;
        rec[2] = (uint8_t)(j >> 8);
        rec[3] = (uint8_t)k;
        rec[4] = (uint8_t)(k >> 8);
        rec[5] = 3;
        rec[6] = 0;
        rec[7] = raw_byte(j, 0);
        rec[8] = raw_byte(j, 1);
        for (unsigned i = 0; i < 3; i++) {
            int16_t l = sample_l(k + i), r = sample_r(k + i);
            rec[9 + 4 * i] = (uint8_t)l;
            rec[10 + 4 * i] = (uint8_t)((uint16_t)l >> 8);
            rec[11 + 4 * i] = (uint8_t)r;
            rec[12 + 4 * i] = (uint8_t)((uint16_t)r >> 8);
        }
        pin_acap_on_record(a, 3, PIN_ACAP_REC_LINE, rec, 9 + 12);
        k += 3;
    }
    pin_acap_flush(a);
    const pin_acap_stats_t *s = pin_acap_stats(a);
    CHECKEQ(s->raw_records, 70000 - 5, "wrap: records");
    CHECKEQ(s->raw_lost, 5, "wrap: lost");
    CHECKEQ(s->raw_next, 70000, "wrap: next");
    CHECKEQ(rv.raw_bad, 0, "wrap: content and order");
    CHECKEQ(s->audio_fill, 15, "wrap: audio fill");
    CHECKEQ(rv.audio_n, 70000 * 3, "wrap: audio length");
    CHECKEQ(rv.audio_bad + rv.audio_noncontig, 0, "wrap: audio exact");
    CHECKEQ(s->malformed, 0, "wrap: malformed");
    pin_acap_free(a);
    free(rv.lastpix);
    free(rv.black);
}

/* CLK records (line flag b7, the _pll images) are records, not malformed; the acap_diag trailer (byte 5
 * b6) is stripped and handed to on_diag */
static unsigned dg_calls, dg_len;
static uint8_t dg_tr[PIN_ACAP_DIAG_TRAILER];
static void on_diag_t(void *user, const uint8_t *rec, unsigned len, const uint8_t *tr)
{
    (void)user;
    (void)rec;
    dg_calls++;
    dg_len = len;
    memcpy(dg_tr, tr, sizeof dg_tr);
}

static void test_clk_diag(void)
{
    pin_acap_config_t c;
    pin_acap_config_pal(&c);
    c.raw_pairs = 432;
    c.on_diag = on_diag_t;
    pin_acap_t *a = pin_acap_new(&c);
    static uint8_t buf[2048];
    memset(buf, 0, sizeof buf);
    buf[1] = 0xff;
    buf[2] = 0x07;                                              /* line unknown */
    buf[6] = PIN_ACAP_LINE_CLK;
    pin_acap_on_record(a, 3, 1, buf, 7);                       /* BT.656 stub after an LLC restart */
    buf[0] = PIN_ACAP_H_RAW | PIN_ACAP_H_PAYLOAD;
    buf[1] = buf[2] = 0;
    pin_acap_on_record(a, 3, 1, buf, 7 + 864);                 /* raw record with CLK */
    const pin_acap_stats_t *s = pin_acap_stats(a);
    CHECKEQ(s->malformed, 0, "clk: CLK records are not malformed");
    CHECKEQ(s->clk_records, 2, "clk: counted");
    CHECKEQ(s->raw_line_flag[7], 1, "clk: raw flag counted");
    CHECKEQ(s->stubs, 1, "clk: the BT.656 stub taken");
    /* a stub with one sample and a diag trailer */
    memset(buf, 0, sizeof buf);
    buf[1] = 0xff;
    buf[2] = 0x07;
    buf[3] = 3;                                                 /* first sample index 3 */
    buf[5] = PIN_ACAP_A_DIAG | 1;
    buf[7] = 0x11;
    for (unsigned i = 0; i < PIN_ACAP_DIAG_TRAILER; i++)
        buf[11 + i] = (uint8_t)(0xa0 + i);
    pin_acap_on_record(a, 3, 1, buf, 7 + 4 + PIN_ACAP_DIAG_TRAILER);
    CHECKEQ(s->malformed, 0, "diag: record accepted");
    CHECKEQ(s->diag_records, 1, "diag: counted");
    CHECKEQ(dg_calls, 1, "diag: on_diag called");
    CHECKEQ(dg_len, 11, "diag: record length without the trailer");
    CHECKEQ(dg_tr[0], 0xa0, "diag: trailer first byte");
    CHECKEQ(dg_tr[11], 0xab, "diag: trailer last byte");
    CHECKEQ(s->audio_received, 1, "diag: the sample taken, not the trailer");
    pin_acap_free(a);
}

static void test_garbage(void)
{
    pin_acap_config_t c;
    pin_acap_config_pal(&c);
    c.max_audio_gap = 64;
    recv_t rv;
    memset(&rv, 0, sizeof(rv));
    rv.cfg = &c;
    rv.r = &PAL;
    c.on_frame = on_frame;
    c.user = &rv;
    pin_acap_t *a = pin_acap_new(&c);
    static uint8_t buf[4096];
    memset(buf, 0, sizeof(buf));
    pin_acap_on_record(a, 3, 1, buf, 6);                       /* short */
    buf[5] = 0x80;
    pin_acap_on_record(a, 3, 1, buf, 7);                       /* reserved bit in byte 5 */
    buf[5] = 0x40;
    pin_acap_on_record(a, 3, 1, buf, 7 + 11);                  /* diag trailer (12 bytes) cut short */
    buf[5] = 0;
    buf[5] = 3;
    pin_acap_on_record(a, 3, 1, buf, 7 + 8);                   /* 3 samples, 2 there */
    buf[5] = 0;
    buf[0] = PIN_ACAP_H_PAYLOAD;
    pin_acap_on_record(a, 3, 1, buf, 7 + 1000);                /* wrong line_len */
    buf[0] = PIN_ACAP_H_PAYLOAD | PIN_ACAP_H_SYNTH;
    pin_acap_on_record(a, 3, 1, buf, 7 + 1440);                /* video on a synthetic line */
    buf[0] = 0;
    pin_acap_on_record(a, 3, 1, buf, 7 + 4);                   /* stub with stray bytes */
    buf[0] = PIN_ACAP_H_RAW | PIN_ACAP_H_PAYLOAD;
    pin_acap_on_record(a, 3, 1, buf, 7 + 100);                 /* raw, not raw_pairs */
    buf[0] = PIN_ACAP_H_RAW;
    pin_acap_on_record(a, 3, 1, buf, 7);                       /* raw without payload */
    pin_acap_on_record(a, 3, 1, NULL, 0);
    pin_acap_on_record(a, 3, 2, buf, 100);
    pin_acap_on_record(a, 4, 1, buf, 100);
    const pin_acap_stats_t *s = pin_acap_stats(a);
    CHECKEQ(s->malformed, 10, "garbage: crafted malformed");
    CHECKEQ(s->clk_records, 0, "garbage: no CLK record");
    CHECKEQ(s->unknown, 2, "garbage: unknown");
    CHECKEQ(s->audio_samples, 0, "garbage: no audio from malformed records");
    for (unsigned i = 0; i < 100000; i++) {
        unsigned len = rnd() % 8 ? rnd() % 40 : rnd() % 2100;
        for (unsigned j = 0; j < len; j++)
            buf[j] = (uint8_t)rnd();
        if (len > 7 && rnd() % 2) {
            buf[5] &= 0x3f;
            buf[6] &= 0x7f;
            unsigned n = buf[5] & 7;
            unsigned r = rnd() % 3;
            buf[0] = (uint8_t)((buf[0] & ~(PIN_ACAP_H_PAYLOAD | PIN_ACAP_H_RAW)) |
                               (r == 0 ? PIN_ACAP_H_PAYLOAD : r == 1 ? PIN_ACAP_H_RAW | PIN_ACAP_H_PAYLOAD : 0));
            if (r == 0)
                buf[0] &= (uint8_t)~(PIN_ACAP_H_SYNTH | PIN_ACAP_H_VDROP);
            len = 7 + 4 * n + (r == 0 ? 1440 : r == 1 ? 864 : 0);
        }
        pin_acap_on_record(a, 3, rnd() % 50 ? 1 : rnd() % 16, buf, len);
        if (i % 1000 == 0)
            pin_acap_poll(a);
    }
    pin_acap_flush(a);
    CHECK(s->malformed > 1000, "garbage: random malformed counted");
    CHECK(s->lines_ok + s->lines_flagged > 1000, "garbage: plausible records parsed");
    CHECKEQ(rv.bad_order, 0, "garbage: slots in order");
    printf("  garbage: records %llu, malformed %llu, lines %llu, slots %llu, audio jumps %llu\n",
           (unsigned long long)s->records, (unsigned long long)s->malformed,
           (unsigned long long)(s->lines_ok + s->lines_flagged), (unsigned long long)s->slots,
           (unsigned long long)s->audio_jumps);
    pin_acap_free(a);
    free(rv.lastpix);
    free(rv.black);

    pin_acap_config_pal(&c);
    c.field_lines[1] = 280;
    CHECK(pin_acap_new(&c) == NULL, "geometry: unequal fields refused");
    pin_acap_config_pal(&c);
    c.line_len = 0;
    CHECK(pin_acap_new(&c) == NULL, "geometry: line_len 0 refused");
}


/* ------------------------------------------------------------------ coded raw records */

typedef struct {
    uint64_t n, bad, wrong, noref, coded;
    const uint8_t *expect; /* raw payload of each record: expect + rec * plen */
    unsigned plen, nexp;
    uint64_t first_bad;
} coded_recv_t;

static void coded_on_raw(void *user, uint64_t rec, unsigned flags, const uint8_t *data, unsigned len)
{
    coded_recv_t *r = user;
    r->n++;
    r->coded += (flags & PIN_ACAP_RAW_CODED) != 0;
    if (flags & PIN_ACAP_RAW_BADCODE) {
        if (!r->bad)
            r->first_bad = rec;
        r->bad++;
        return;
    }
    if (len != r->plen || memcmp(data, r->expect + (rec % r->nexp) * r->plen, len) != 0)
        r->wrong++;
}

/* a raw S-Video-like stream: Y smooth along and across lines of `lp` pairs, C a ~4.43 MHz carrier */
static void gen_sv(uint8_t *b, size_t pairs, unsigned lp, unsigned yodd)
{
    for (size_t i = 0; i < pairs; i++) {
        unsigned x = (unsigned)(i % lp), ln = (unsigned)(i / lp);
        int y = 60 + (int)((x * 3 + ln) % 120) + (int)(rnd() % 5);
        int ph = (int)((i * 1773) % 4096);
        int c = 128 + (ph < 2048 ? (ph - 1024) / 24 : (3072 - ph) / 24) + (int)(rnd() % 3);
        b[2 * i + yodd] = (uint8_t)y;
        b[2 * i + (yodd ^ 1)] = (uint8_t)c;
    }
}

/* builds record k (raw mode, CODED, counter k) from the reference encoder and feeds it */
static void feed_coded(pin_acap_t *a, const pin_acap_code_cfg_t *c, const uint8_t *raw, unsigned plen,
                       const uint8_t *prev0, unsigned k, unsigned dec, int corrupt)
{
    static uint8_t rec[4 * PIN_CODEC_MAX_N];
    size_t len = 0;
    int rc = pin_acap_code_raw(c, raw, plen, prev0, rec + 7, sizeof rec - 7, &len);
    CHECKEQ(rc, 0, "coded: reference encoder");
    rec[0] = (uint8_t)(PIN_ACAP_H_RAW | PIN_ACAP_H_PAYLOAD | PIN_ACAP_H_CODED | (dec ? 1 : 0));
    rec[1] = (uint8_t)k;
    rec[2] = (uint8_t)(k >> 8);
    rec[3] = (uint8_t)(k * 2);
    rec[4] = (uint8_t)((k * 2) >> 8);
    rec[5] = 2;
    rec[6] = 0;
    memset(rec + 7 + len, 0x11, 8);
    if (corrupt) {
        unsigned nflip = 1 + rnd() % 4;
        for (unsigned i = 0; i < nflip; i++)
            rec[7 + rnd() % len] ^= (uint8_t)(1u << (rnd() % 8));
    }
    pin_acap_on_record(a, 3, PIN_ACAP_REC_LINE, rec, (unsigned)(7 + len + 8));
}

/* ---- one-lane (decimated composite) coded records (docs/reference/fpga-acap.md#composite-coding) ---- */
/* a synthetic PAL composite stream at 13.5 MS/s, 864 samples per line (line-locked): sync tip, burst,
 * a luma ramp with steps and a subcarrier (4.43361875 MHz: 283.7516 cycles per line) whose V
 * component switches sign each line, plus a little noise */
static void gen_cvbs(uint8_t *b, size_t n)
{
    const double fsc = 4433618.75 / 13500000.0;
    for (size_t i = 0; i < n; i++) {
        unsigned x = (unsigned)(i % 864), ln = (unsigned)(i / 864);
        double ph = 6.283185307179586 * fsc * (double)i, v;
        int vs = (ln & 1) ? -1 : 1;
        if (x < 64)
            v = 16;                                            /* sync tip */
        else if (x < 140)
            v = 60 + (x >= 76 && x < 110 ? 20 * sin(ph + 2.356 * vs) : 0);   /* burst */
        else {
            double y = 70 + (double)((x - 140) / 90) * 18 + (ln % 7);
            double u = 25 * cos(0.01 * x), w = 20 * sin(0.013 * x + 0.1 * ln);
            v = y + u * sin(ph) + vs * w * cos(ph);
        }
        v += (double)(rnd() % 3) - 1;
        b[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    }
}

/* an independent model of the coded length of a one-lane record (docs/reference/codec.md#lane-line-format, #adaptive-state-and-entropy-coder,
 * acap block 32): LEFT (1-D) or MED with the previous line, adaptive Rice, per-block raw escape */
static size_t model_len_one_lane(const uint8_t *x, unsigned n, const uint8_t *prev)
{
    unsigned A = 512, bits = 0, bc = 0, m = 0;
    for (unsigned i = 0; i < n; i++) {
        int x1 = i ? x[i - 1] : (prev ? prev[0] : 128), p;
        if (prev) {
            int a0 = prev[i], aL = prev[i ? i - 1 : 0];
            int mx = x1 > a0 ? x1 : a0, mn = x1 > a0 ? a0 : x1;
            p = aL >= mx ? mn : aL <= mn ? mx : x1 + a0 - aL;
        } else {
            p = x1;
        }
        int e = ((x[i] - p + 128) & 255) - 128;
        unsigned z = e >= 0 ? (unsigned)(2 * e) : (unsigned)(-2 * e - 1), k = 0;
        while (k < 7 && (2u << k) <= (A >> 7))
            k++;
        bc += (z >> k) < 12 ? (z >> k) + 1 + k : 20;
        A += 16 * z - (A >> 3);
        if (++m == 32 || i + 1 == n) {
            bits += 1 + (bc > 8 * m ? 8 * m : bc);
            bc = m = 0;
        }
    }
    return PIN_ACAP_LANESET_HDR + (bits + 7) / 8;
}

static void test_coded_composite(void)
{
    enum { R = 432, L = 864, NSYN = 96 };
    static uint8_t syn[(size_t)NSYN * R];
    g_rng = 4433;
    gen_cvbs(syn, sizeof syn);
    struct {
        const char *name;
        const uint8_t *d;
        unsigned nrec, level;
        unsigned long long want_bytes; /* golden: total coded bytes (the format must not drift) */
        uint32_t want_hash;            /* golden: FNV-1a of every coded lane set */
    } src[] = {
        { "round-13 araw composite (hardware, no picture: flat level)", g_comp_slice, (unsigned)(sizeof g_comp_slice / R), 3, 918, 0xf816020du },
        { "synthetic PAL composite, MED", syn, NSYN, 3, 31142, 0xecfb1d64u },
        { "synthetic PAL composite, LEFT", syn, NSYN, 2, 34609, 0x4dd3fe82u },
    };
    for (unsigned v = 0; v < sizeof src / sizeof src[0]; v++) {
        coded_recv_t r = {0};
        r.expect = src[v].d;
        r.plen = R;
        r.nexp = src[v].nrec;
        pin_acap_config_t cfg;
        pin_acap_config_pal(&cfg);
        cfg.on_raw = coded_on_raw;
        cfg.user = &r;
        cfg.raw_pairs = R;
        pin_acap_t *a = pin_acap_new(&cfg);
        unsigned long long total = 0, model_bad = 0;
        uint32_t h = 2166136261u;
        for (unsigned k = 0; k < src[v].nrec; k++) {
            /* the FPGA (one lane): pred 1 (MED) where the L samples before the record were coded without
             * a gap and not in the first records after every 64th, else 0 (LEFT); lane 1 none */
            pin_acap_code_cfg_t c = {src[v].level == 3 ? 1u : 0u, PIN_ACAP_LANE_NONE, 1, 0, 0, 0};
            if (k < L / R || k % 64 < L / R)
                c.pred0 = 0;
            const uint8_t *x = src[v].d + (size_t)k * R, *prev0 = c.pred0 ? x - L : NULL;
            uint8_t out[PIN_ACAP_LANESET_HDR + R + 64];
            size_t len = 0;
            CHECKEQ(pin_acap_code_raw(&c, x, R, prev0, out, sizeof out, &len), 0, src[v].name);
            if (len != model_len_one_lane(x, R, prev0))
                model_bad++;
            CHECKEQ(out[0], c.pred0 | PIN_ACAP_LANE_NONE << 4, "one lane: lane-set byte 0");
            CHECKEQ(out[2] | out[3] << 8, R | 3u << 13, "one lane: n, version 3, no swap");
            for (size_t i = 0; i < len; i++)
                h = (h ^ out[i]) * 16777619u;
            total += len;
            feed_coded(a, &c, x, R, prev0, k, 1, 0);
        }
        const pin_acap_stats_t *s = pin_acap_stats(a);
        CHECKEQ(s->malformed, 0, src[v].name);
        CHECKEQ(r.wrong, 0, src[v].name);
        CHECKEQ(r.bad, 0, src[v].name);
        CHECKEQ(s->raw_coded, src[v].nrec, src[v].name);
        CHECKEQ(s->raw_decimated, src[v].nrec, src[v].name);
        CHECKEQ(s->raw_coded_raw, (unsigned long long)src[v].nrec * R, src[v].name);
        CHECKEQ(s->raw_coded_bytes, total, src[v].name);
        CHECKEQ(model_bad, 0, "the coded length equals the independent model's");
        printf("  %s: %u records, %llu coded bytes for %u (%.3fx), hash %08x\n", src[v].name, src[v].nrec, total,
               src[v].nrec * R, (double)src[v].nrec * R / (double)total, (unsigned)h);
        if (src[v].want_bytes) {
            CHECKEQ(total, src[v].want_bytes, "golden coded size");
            CHECKEQ(h, src[v].want_hash, "golden coded bytes");
        }
        pin_acap_free(a);
    }
}

static void test_coded_raw(void)
{
    enum { R = 432, L = 864, NREC = 120 };
    static uint8_t raw[(size_t)NREC * R * 2];
    for (unsigned variant = 0; variant < 6; variant++) {
        /* 0: two lanes 2-D, 1: swapped, 2: 1-D, 3: escape only, 4: one lane (decimated) 2-D,
         * 5: two lanes 2-D with a record lost in transport (the host must flag noref, then recover) */
        unsigned dec = variant == 4, swap = variant == 1, plen = dec ? R : 2 * R;
        g_rng = 77 + variant;
        if (dec) {
            for (size_t i = 0; i < (size_t)NREC * R; i++)
                raw[i] = (uint8_t)(100 + (int)((i % L) * 7 % 50) + (int)(rnd() % 4));
        } else {
            gen_sv(raw, (size_t)NREC * R, L, swap);
        }
        coded_recv_t r = {0};
        r.expect = raw;
        r.plen = plen;
        r.nexp = NREC;
        pin_acap_config_t cfg;
        pin_acap_config_pal(&cfg);
        cfg.on_raw = coded_on_raw;
        cfg.user = &r;
        cfg.raw_pairs = R;
        pin_acap_t *a = pin_acap_new(&cfg);
        unsigned lost = variant == 5 ? 40 : ~0u;
        for (unsigned k = 0; k < NREC; k++) {
            pin_acap_code_cfg_t c = {variant == 2 || variant == 3 ? 0u : 1u, dec ? PIN_ACAP_LANE_NONE : 4u, 1, 0,
                                     swap, variant == 3};
            /* the FPGA's rule: 2-D once L samples of lane 0 precede without a gap; every 64 records 1-D */
            if (k < L / R || k % 64 < L / R)
                c.pred0 = 0;
            const uint8_t *prev0 = NULL;
            uint8_t ref[R];
            if (c.pred0 == 1) {
                for (unsigned i = 0; i < R; i++) {
                    size_t pos = (size_t)k * R - L + i;
                    ref[i] = dec ? raw[pos] : raw[2 * pos + swap];
                }
                prev0 = ref;
            }
            if (k == lost)
                continue;
            feed_coded(a, &c, raw + (size_t)k * plen, plen, prev0, k, dec, 0);
        }
        const pin_acap_stats_t *s = pin_acap_stats(a);
        char what[64];
        snprintf(what, sizeof what, "coded raw variant %u", variant);
        CHECKEQ(s->malformed, 0, what);
        CHECKEQ(r.wrong, 0, what);
        CHECKEQ(s->raw_coded, variant == 5 ? NREC - 1 : NREC, what);
        if (variant == 5) {
            /* record k references record k - 2: 42 cannot be decoded, nor 44, 46, ... 62 (each needs
             * the one before it); the odd ones go on; at 64 the FPGA restarts 1-D */
            CHECKEQ(r.bad, 11, what);
            CHECKEQ(s->raw_noref, 11, what);
            CHECKEQ(r.first_bad, 42, what);
            CHECKEQ(s->raw_lost, 1, what);
        } else {
            CHECKEQ(r.bad, 0, what);
        }
        if (variant != 3)
            CHECK(s->raw_coded_bytes * 10 < s->raw_bytes * 8, what); /* it compresses */
        else
            CHECK(s->raw_coded_bytes > s->raw_bytes, what);     /* escape only: raw + a little */
        printf("  %s: %llu coded records, %llu coded bytes for %llu raw, %llu 2-D\n", what,
               (unsigned long long)s->raw_coded, (unsigned long long)s->raw_coded_bytes,
               (unsigned long long)s->raw_bytes, (unsigned long long)s->raw_coded_2d);
        pin_acap_free(a);
    }

    /* incompressible: every block raw, the bound holds, chunks used for both lanes */
    {
        uint8_t b[2 * R], out[4 * R], back[2 * R];
        for (unsigned i = 0; i < 2 * R; i++)
            b[i] = (uint8_t)rnd();
        pin_acap_code_cfg_t c = {0, 5, 1, 0, 0, 0};
        size_t len;
        CHECKEQ(pin_acap_code_raw(&c, b, 2 * R, NULL, out, sizeof out, &len), 0, "noise");
        CHECK(len == PIN_ACAP_LANESET_HDR + pin_codec_ilv_bound(2, R, 1), "noise: every block raw, the bound");
        unsigned got;
        CHECKEQ(pin_acap_decode_raw(out, (unsigned)len, NULL, 0, back, sizeof back, &got), 0, "noise: decode");
        CHECK(got == 2 * R && memcmp(back, b, 2 * R) == 0, "noise: round trip");
        CHECKEQ(out[2] | out[3] << 8, R | 3u << 13, "noise: n, version 3, no swap");
        /* lane 0 block 0 = flag 1 + the 32 even bytes, then lane 1 block 0 = flag 1 + 32 odd bytes */
        CHECKEQ(out[4], 0x80 | b[0] >> 1, "noise: lane 0 block 0 first");
        /* bit 256: the last bit of lane 0's sample 31, bit 257: lane 1's flag, then its sample 0 */
        CHECKEQ(out[4 + 32], (b[2 * 31] & 1) << 7 | 0x40 | b[1] >> 2, "noise: lane 1 block 0 at bit 257");
    }

    /* corrupted coded records: flagged or decoded, never a crash or an overrun */
    {
        static uint8_t sv[(size_t)8 * R * 2];
        gen_sv(sv, (size_t)8 * R, L, 0);
        coded_recv_t r = {0};
        r.expect = sv;
        r.plen = 2 * R;
        r.nexp = 8;
        pin_acap_config_t cfg;
        pin_acap_config_pal(&cfg);
        cfg.on_raw = coded_on_raw;
        cfg.user = &r;
        pin_acap_t *a = pin_acap_new(&cfg);
        for (unsigned t = 0; t < 4000; t++) {
            pin_acap_code_cfg_t c = {0, 4, 1, 0, 0, 0};
            feed_coded(a, &c, sv + (size_t)(t % 8) * 2 * R, 2 * R, NULL, t % 8, 0, 1);
        }
        const pin_acap_stats_t *s = pin_acap_stats(a);
        CHECK(s->raw_badcode + s->malformed > 1000, "corrupt coded: most flagged");
        printf("  corrupt coded records: 4000 fed, %llu malformed, %llu not decodable, %llu decoded "
               "(silently wrong is possible: the packets carry a CRC)\n",
               (unsigned long long)s->malformed, (unsigned long long)s->raw_badcode,
               (unsigned long long)(r.n - r.bad));
        pin_acap_free(a);
    }
}


/* ------------------------------------------------------------------ Y / C phase */

typedef struct {
    uint64_t n, swapped, unknown, ok, bad;
    int yfirst_check;
    unsigned thr;
} phase_recv_t;

static void phase_on_raw(void *user, uint64_t rec, unsigned flags, const uint8_t *data, unsigned len)
{
    (void)rec;
    phase_recv_t *r = user;
    r->n++;
    r->swapped += (flags & PIN_ACAP_RAW_SWAPPED) != 0;
    r->unknown += (flags & PIN_ACAP_RAW_PHASE_UNKNOWN) != 0;
    if (r->yfirst_check && !(flags & PIN_ACAP_RAW_PHASE_UNKNOWN)) {
        unsigned c1 = 0;
        for (unsigned i = 0; i + 1 < len; i += 2)
            c1 += data[i + 1] < r->thr;
        if (c1 > 0)
            r->bad++; /* a sync tip in the 2nd byte: Y is not first */
        else
            r->ok++;
    }
}

/* raw record k (counter k) from pairs, uncoded */
static void feed_raw(pin_acap_t *a, const uint8_t *pairs, unsigned n, unsigned k)
{
    static uint8_t rec[7 + 2 * 1024 + 8];
    rec[0] = PIN_ACAP_H_RAW | PIN_ACAP_H_PAYLOAD;
    rec[1] = (uint8_t)k;
    rec[2] = (uint8_t)(k >> 8);
    rec[3] = rec[4] = 0;
    rec[5] = 0;
    rec[6] = 0;
    memcpy(rec + 7, pairs, 2 * n);
    pin_acap_on_record(a, 3, PIN_ACAP_REC_LINE, rec, 7 + 2 * n);
}

static void test_phase(void)
{
    enum { R = 432, L = 864, NREC = 200 };
    static uint8_t st[(size_t)(NREC + 1) * R * 2 + 1];
    /* S-Video-like: Y with a 60-sample sync tip (code 20) per line, C a carrier around 128 */
    for (size_t i = 0; i < (size_t)(NREC + 1) * R; i++) {
        unsigned x = (unsigned)(i % L);
        st[2 * i] = (uint8_t)(x < 60 ? 20 + rnd() % 4 : 70 + (x * 3) % 150);
        st[2 * i + 1] = (uint8_t)(128 + (int)((i * 37) % 61) - 30);
    }
    for (int v = 0; v < 5; v++) {
        /* 0: Y first; 1: Y second (stream shifted by a byte); 2: no signal (flat) then Y second;
         * 3: composite-like (tips in both bytes): stays unknown; 4: Y first, then a byte lost */
        phase_recv_t r = {0};
        r.yfirst_check = 1;
        r.thr = 0x30;
        pin_acap_config_t cfg;
        pin_acap_config_pal(&cfg);
        cfg.on_raw = phase_on_raw;
        cfg.user = &r;
        pin_acap_t *a = pin_acap_new(&cfg);
        static uint8_t buf[2 * R];
        int first_known = -1;
        for (unsigned k = 0; k < NREC; k++) {
            const uint8_t *src = st + (size_t)k * 2 * R + (v == 1 || v == 2 || (v == 4 && k >= 100));
            memcpy(buf, src, 2 * R);
            if (v == 2 && k < 40)
                memset(buf, 0x80, sizeof buf);
            if (v == 3)
                for (unsigned i = 0; i < R; i++)
                    buf[2 * i + 1] = buf[2 * i];
            feed_raw(a, buf, R, k);
            if (first_known < 0 && pin_acap_raw_phase(a) >= 0)
                first_known = (int)k;
        }
        const pin_acap_stats_t *s = pin_acap_stats(a);
        char what[48];
        snprintf(what, sizeof what, "phase variant %d", v);
        int ph = pin_acap_raw_phase(a);
        /* a flip (v 4) shows only at the end of the line that has it: up to 2 records before */
        CHECK(r.bad <= (v == 4 ? 2u : 0u), what);
        switch (v) {
        case 0: CHECKEQ(ph, 0, what); CHECKEQ(first_known, 7, what); CHECKEQ(r.swapped, 0, what); break;
        case 1: CHECKEQ(ph, 1, what); CHECKEQ(r.swapped, NREC - 7, what); break;
        case 2: CHECKEQ(ph, 1, what); CHECKEQ(first_known, 47, what); break;
        case 3: CHECKEQ(ph, -1, what); CHECKEQ(r.unknown, NREC, what); break;
        default: CHECKEQ(ph, 1, what); CHECKEQ(s->raw_phase_changes, 2, what); break;
        }
        CHECKEQ(pin_acap_coder_reg(3, 0, ph), ph == 1 ? 0x0b : 0x03, what);
        printf("  %s: phase %d, known from record %d, swapped %llu, unknown %llu, changes %llu\n", what, ph,
               first_known, (unsigned long long)r.swapped, (unsigned long long)r.unknown,
               (unsigned long long)s->raw_phase_changes);
        pin_acap_free(a);
    }
}

/* --u8 FILE OFFSET [RECORDS] [--line-pairs N]: a rawcap capture cut into 432-pair raw records from
 * OFFSET (bytes; its parity is the pair phase) through pin_acap: the phase it finds */
static int run_u8(const char *path, long long off, unsigned nrec, unsigned lp)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        return 2;
    }
    if (fseeko(f, (off_t)off, SEEK_SET) != 0) {
        fclose(f);
        return 2;
    }
    phase_recv_t r = {0};
    r.yfirst_check = 1;
    r.thr = 0x30;
    pin_acap_config_t cfg;
    pin_acap_config_pal(&cfg);
    cfg.pairs_per_line = lp;
    cfg.on_raw = phase_on_raw;
    cfg.user = &r;
    pin_acap_t *a = pin_acap_new(&cfg);
    static uint8_t buf[2 * 432];
    int first = -1;
    unsigned k = 0;
    for (; k < nrec && fread(buf, 1, sizeof buf, f) == sizeof buf; k++) {
        feed_raw(a, buf, 432, k);
        if (first < 0 && pin_acap_raw_phase(a) >= 0)
            first = (int)k;
    }
    fclose(f);
    const pin_acap_stats_t *s = pin_acap_stats(a);
    printf("%s @ %lld: %u records, phase %d (%s), known from record %d, swapped %llu, unknown %llu, "
           "changes %llu, Y-first check ok %llu bad %llu\n", path, off, k, pin_acap_raw_phase(a),
           pin_acap_raw_phase(a) < 0 ? "unknown" : pin_acap_raw_phase(a) ? "Y 2nd byte on VPO" : "Y 1st byte",
           first, (unsigned long long)r.swapped, (unsigned long long)r.unknown,
           (unsigned long long)s->raw_phase_changes, (unsigned long long)r.ok, (unsigned long long)r.bad);
    pin_acap_free(a);
    return r.bad ? 1 : 0;
}

/* ------------------------------------------------------------------ packet file mode */

#define FH_SIZE 8192
static FILE *g_trace_out; /* --trace-out: per-sample encoder trace of every coded record */
static unsigned g_design = PIN_FPKT_DESIGN_ACAP; /* --design: 2 acap, 4 araw */
typedef struct {
    pin_acap_config_t cfg;
    const raster_t *r;
    unsigned frames_pattern, frames_checked;
    uint64_t audio_zero;
    pin_acap_t *a;
    /* coded raw records: the record being parsed, our own lane-0 history, results */
    const uint8_t *rec;
    unsigned rec_len;
    uint8_t yh[FH_SIZE];
    uint64_t yh_from, yh_end;
    FILE *raw_out, *trace_out;
    unsigned trace_lane;
    uint64_t forced, coded, coded_2d, coded_bytes, coded_raw_bytes, exact, mismatch, badcode, blocks, raw_blocks;
} file_recv_t;

static void file_on_record(void *user, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len)
{
    file_recv_t *fr = user;
    fr->rec = p;
    fr->rec_len = len;
    pin_acap_on_record(fr->a, stream, rtype, p, len);
}

/* counts raw blocks of a lane body: re-decoding is not needed, the encoder trace says it */
static void blk_cb(void *user, const pin_codec_trace *t)
{
    file_recv_t *fr = user;
    if (fr->trace_out)
        fprintf(fr->trace_out, "%u %u %d %u %u\n", fr->trace_lane, t->x, t->p, t->k, t->z);
    if (t->i % 32 == 0) {
        fr->blocks++;
        fr->raw_blocks += (unsigned)t->block_raw;
    }
}

static void file_on_raw(void *user, uint64_t rec, unsigned flags, const uint8_t *data, unsigned len)
{
    file_recv_t *fr = user;
    if (fr->raw_out) {
        fprintf(fr->raw_out, "%llu %x ", (unsigned long long)rec, flags);
        for (unsigned i = 0; i < len; i++)
            fprintf(fr->raw_out, "%02x", data[i]);
        fputc('\n', fr->raw_out);
    }
    if (!(flags & PIN_ACAP_RAW_CODED) || !fr->rec)
        return;
    static uint8_t vpo[2 * PIN_CODEC_MAX_N];
    if ((flags & PIN_ACAP_RAW_SWAPPED) && len <= sizeof vpo) {
        /* pin_acap put Y first: back to VPO order, as the FPGA coded it */
        for (unsigned i = 0; i + 1 < len; i += 2) {
            vpo[i] = data[i + 1];
            vpo[i + 1] = data[i];
        }
        data = vpo;
    }
    const uint8_t *cp = fr->rec + PIN_ACAP_HEADER;
    unsigned ns = fr->rec[5] & 7, clen = fr->rec_len - PIN_ACAP_HEADER - 4 * ns;
    pin_acap_code_cfg_t c;
    unsigned n, rl;
    fr->coded++;
    fr->coded_bytes += clen;
    fr->coded_raw_bytes += len;
    if (pin_acap_laneset_peek(cp, clen, &c, &n, &rl) != 0 || rl != len) {
        fr->mismatch++;
        return;
    }
    unsigned two = c.pred1 != PIN_ACAP_LANE_NONE;
    uint64_t pos = rec * n;
    const uint8_t *ref = NULL;
    static uint8_t refb[PIN_CODEC_MAX_N];
    if (pin_codec_pred_is_2d(c.pred0) == 1) {
        fr->coded_2d++;
        uint64_t st = pos - fr->cfg.pairs_per_line;
        if (pos >= fr->cfg.pairs_per_line && st >= fr->yh_from && st + n <= fr->yh_end) {
            for (unsigned i = 0; i < n; i++)
                refb[i] = fr->yh[(st + i) % FH_SIZE];
            ref = refb;
        }
    }
    if (flags & PIN_ACAP_RAW_BADCODE) {
        fr->badcode++;
    } else {
        static uint8_t out[3 * PIN_CODEC_MAX_N];
        size_t ol = 0;
        int rc = pin_acap_code_raw(&c, data, len, ref, out, sizeof out, &ol);
        if (!(rc == 0 && ol == clen && memcmp(out, cp, clen) == 0)) {
            c.force_raw = 1;   /* the escape-only step: every block raw (not in the header) */
            rc = pin_acap_code_raw(&c, data, len, ref, out, sizeof out, &ol);
            if (!(rc == 0 && ol == clen && memcmp(out, cp, clen) == 0))
                c.force_raw = 0;
        }
        if (rc == 0 && ol == clen && memcmp(out, cp, clen) == 0) {
            fr->exact++;
            fr->forced += c.force_raw;
        } else {
            if (fr->mismatch < 5) {
                size_t k = 0;
                while (k < ol && k < clen && out[k] == cp[k])
                    k++;
                printf("coded record %llu: reference %zu bytes (rc %d), FPGA %u bytes, first difference "
                       "at byte %zu (pred %u/%u)\n", (unsigned long long)rec, ol, rc, clen, k, c.pred0, c.pred1);
            }
            fr->mismatch++;
        }
        /* raw-block statistics per lane */
        uint8_t lane[PIN_CODEC_MAX_N];
        if (fr->trace_out)
            fprintf(fr->trace_out, "R\n");
        for (unsigned l = 0; l <= two; l++) {
            fr->trace_lane = l;
            for (unsigned i = 0; i < n; i++)
                lane[i] = two ? data[2 * i + (l ^ c.swap)] : data[i];
            unsigned pred = l ? c.pred1 : c.pred0;
            pin_codec_cfg cc = {(uint8_t)pred, (uint8_t)(c.force_raw ? PIN_CODEC_ENC_FORCE_RAW : 0),
                                (uint8_t)c.block_code};
            size_t bl;
            pin_codec_encode_body(&cc, lane, n, l ? NULL : ref, out, sizeof out, &bl, blk_cb, fr);
        }
    }
    /* own history (as the host's), positions in pairs */
    if (pos != fr->yh_end || (flags & PIN_ACAP_RAW_BADCODE))
        fr->yh_from = pos;
    for (unsigned i = 0; i < n; i++)
        fr->yh[(pos + i) % FH_SIZE] = two ? data[2 * i + c.swap] : data[i];
    fr->yh_end = pos + n;
    if (flags & PIN_ACAP_RAW_BADCODE)
        fr->yh_from = fr->yh_end;
}

static void file_on_frame(void *user, uint64_t slot, const uint8_t *frame, unsigned line_len, unsigned h,
                          unsigned flags, const pin_acap_frame_info_t *info)
{
    (void)info;
    (void)slot;
    file_recv_t *fr = user;
    if (flags & (PIN_ACAP_FRAME_REPEATED | PIN_ACAP_FRAME_BLACK))
        return;
    fr->frames_checked++;
    /* frame counter from row 0 byte 0, then the whole frame */
    unsigned fl0 = row_line(&fr->cfg, fr->r, 0);
    unsigned fc = (unsigned)(((int)frame[0] - 1 - 3 * (int)(fl0 - 1)) % 254 + 254 * 8) % 254;
    for (unsigned row = 0; row < h; row++) {
        unsigned fl = row_line(&fr->cfg, fr->r, row);
        for (unsigned s = 0; s < line_len; s++)
            if (frame[(size_t)row * line_len + s] != pattern(fc, fl, s))
                return;
    }
    fr->frames_pattern++;
}

static void file_on_audio(void *user, uint64_t first, const int16_t *pcm, unsigned n)
{
    (void)first;
    file_recv_t *fr = user;
    for (unsigned i = 0; i < 2 * n; i++)
        if (pcm[i] == 0)
            fr->audio_zero++;
}

static int hexval(int ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    if (ch >= 'a' && ch <= 'f')
        return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F')
        return ch - 'A' + 10;
    return -1;
}

#define U(x) ((unsigned long long)(x))

static void print_session(unsigned n, const pin_fpkt_stats_t *fs, const pin_acap_stats_t *s, const file_recv_t *fr)
{
    const pin_fpkt_stream_stats_t *v = &fs->stream[3];
    printf("session %u:\n", n);
    printf("  fpkt: packets %llu lost %llu dropped %llu records %llu pad %llu framing %llu broken %llu; "
           "crc errors %llu, bad headers %llu\n",
           U(v->packets), U(v->lost), U(v->dropped), U(v->records), U(v->pad_bytes), U(v->framing_errors),
           U(v->broken_records), U(fs->crc_errors[0] + fs->crc_errors[1]), U(fs->bad_headers));
    printf("  records %llu malformed %llu unknown %llu missing (line gaps) %llu\n", U(s->records),
           U(s->malformed), U(s->unknown), U(s->records_missing));
    printf("  lines ok %llu flagged %llu (short %llu long %llu noeav %llu prot %llu fvchg %llu timeout %llu "
           "lost %llu) vdrop %llu stubs %llu synth %llu resync %llu outside %llu unplaced %llu duplicate "
           "%llu late %llu\n",
           U(s->lines_ok), U(s->lines_flagged), U(s->line_flag[0]), U(s->line_flag[1]), U(s->line_flag[2]),
           U(s->line_flag[3]), U(s->line_flag[4]), U(s->line_flag[5]), U(s->line_flag[6]), U(s->lines_vdrop),
           U(s->stubs), U(s->synth), U(s->resyncs), U(s->lines_outside), U(s->lines_unplaced),
           U(s->lines_duplicate), U(s->lines_late));
    printf("  field starts %llu inferred %llu parity %llu\n", U(s->field_starts), U(s->fields_inferred),
           U(s->field_parity));
    printf("  frames %llu good %llu flagged %llu incomplete %llu rejected %llu extra %llu late %llu "
           "unplaced %llu unemitted %llu\n",
           U(s->frames), U(s->frames_good), U(s->frames_flagged), U(s->frames_incomplete),
           U(s->frames_rejected), U(s->frames_extra), U(s->frames_late), U(s->frames_unplaced),
           U(s->frames_unemitted));
    printf("  slots %llu good %llu damaged %llu repeated %llu black %llu (no video %llu); good frames "
           "matching the test pattern %u of %u\n",
           U(s->slots), U(s->slots_good), U(s->slots_damaged), U(s->slots_repeated), U(s->slots_black),
           U(s->slots_novideo), fr->frames_pattern, fr->frames_checked);
    printf("  audio samples %llu received %llu gaps %llu fill %llu jumps %llu sovf %llu not-ready %llu "
           "invalid %llu zero values %llu\n",
           U(s->audio_samples), U(s->audio_received), U(s->audio_gaps), U(s->audio_fill), U(s->audio_jumps),
           U(s->audio_sovf), U(s->audio_not_ready), U(s->audio_invalid), U(fr->audio_zero));
    printf("  raw records %llu bytes %llu decimated %llu gaps %llu lost %llu; Y/C phase %d (changes %llu, "
           "records while unknown %llu)\n", U(s->raw_records), U(s->raw_bytes), U(s->raw_decimated),
           U(s->raw_gaps), U(s->raw_lost), pin_acap_raw_phase(fr->a), U(s->raw_phase_changes),
           U(s->raw_phase_unknown));
    if (s->raw_coded)
        printf("  coded raw records %llu (2-D %llu, noref %llu, badcode %llu): %llu coded bytes for %llu raw "
               "(ratio %.3f, %.3f bits per sample incl. headers); re-encoded bit-exact %llu (escape-only %llu), "
               "MISMATCH %llu; blocks %llu, raw blocks %llu\n",
               U(s->raw_coded), U(s->raw_coded_2d), U(s->raw_noref), U(s->raw_badcode), U(fr->coded_bytes),
               U(fr->coded_raw_bytes), fr->coded_bytes ? (double)fr->coded_raw_bytes / (double)fr->coded_bytes : 0.0,
               fr->coded_raw_bytes ? 8.0 * (double)fr->coded_bytes / (double)fr->coded_raw_bytes : 0.0,
               U(fr->exact), U(fr->forced), U(fr->mismatch), U(fr->blocks), U(fr->raw_blocks));
}

/* Reads a packet file; returns the number of parse errors. good_slots (may be NULL) receives the
 * last session's good slots. */
static unsigned run_packets_file(FILE *fp, const pin_acap_config_t *base, const raster_t *r, int verbose,
                                 uint64_t *good_slots, FILE *raw_out)
{
    static char line[4096];
    unsigned errors = 0, session = 0, lineno = 0;
    static file_recv_t fr;
    pin_fpkt_t *f = NULL;
    for (;;) {
        int eof = !fgets(line, sizeof(line), fp);
        lineno++;
        int newsess = !eof && line[0] == 'N';
        if ((eof || newsess) && f) {
            pin_fpkt_flush(f);
            pin_acap_flush(fr.a);
            if (verbose)
                print_session(session, pin_fpkt_stats(f), pin_acap_stats(fr.a), &fr);
            if (good_slots)
                *good_slots = pin_acap_stats(fr.a)->slots_good;
            errors += (unsigned)fr.mismatch + (unsigned)pin_acap_stats(fr.a)->raw_badcode;
            pin_fpkt_free(f);
            pin_acap_free(fr.a);
            f = NULL;
            session++;
        }
        if (eof)
            break;
        if (line[0] != 'P')
            continue;
        if (!f) {
            memset(&fr, 0, sizeof(fr));
            fr.cfg = *base;
            fr.r = r;
            fr.cfg.on_frame = file_on_frame;
            fr.cfg.on_audio = file_on_audio;
            fr.cfg.on_raw = file_on_raw;
            fr.cfg.user = &fr;
            fr.raw_out = raw_out;
            fr.trace_out = g_trace_out;
            if (raw_out && session)
                fprintf(raw_out, "N\n");
            fr.a = pin_acap_new(&fr.cfg);
            if (!fr.a) {
                printf("bad geometry\n");
                return errors + 1;
            }
            pin_fpkt_config_t fc = { g_design, 2, 4096, 1000, file_on_record, &fr };
            f = pin_fpkt_new(&fc);
        }
        unsigned ep;
        unsigned long long cycle;
        int pos = 0;
        if (sscanf(line, "P %u %llu %n", &ep, &cycle, &pos) != 2 || (ep != 2 && ep != 6)) {
            printf("line %u: bad packet line\n", lineno);
            errors++;
            continue;
        }
        uint8_t pkt[PIN_FPKT_SIZE];
        const char *h = line + pos;
        int ok = 1;
        for (unsigned i = 0; i < PIN_FPKT_SIZE && ok; i++) {
            int hi = hexval(h[2 * i]), lo = hi < 0 ? -1 : hexval(h[2 * i + 1]);
            if (hi < 0 || lo < 0)
                ok = 0;
            else
                pkt[i] = (uint8_t)(hi << 4 | lo);
        }
        if (!ok) {
            printf("line %u: bad hex\n", lineno);
            errors++;
            continue;
        }
        pin_fpkt_feed(f, ep == 6, pkt, PIN_FPKT_SIZE, cycle / 30000);
    }
    return errors;
}

static void test_file_mode(void)
{
    FILE *fp = tmpfile();
    if (!fp) {
        printf("  (no tmpfile: file mode test skipped)\n");
        return;
    }
    run_t t;
    run_setup(&t, 0);
    fputs("N\n", fp);
    t.g.out = fp;
    run_go(&t, 4, 6);
    fputs("N\n", fp);
    rewind(fp);
    pin_acap_config_t c;
    pin_acap_config_pal(&c);
    uint64_t good = 0;
    unsigned err = run_packets_file(fp, &c, &PAL, 0, &good, NULL);
    CHECKEQ(err, 0, "file mode: parse errors");
    CHECKEQ(good, 4, "file mode: good slots");
    fclose(fp);
    run_free(&t);
}

/* ------------------------------------------------------------------ main */

/* file mode --diag: the acap_diag trailers into pin_acapdiag (the bench's packets) */
static pin_acapdiag_stats_t g_dg;
static int g_dg_on;
static void file_on_diag(void *user, const uint8_t *rec, unsigned len, const uint8_t *tr)
{
    (void)user;
    pin_acapdiag_feed(&g_dg, rec, len, tr);
}

/* ---- start edge: a gap in the lead-in restarts it; the first record's index is capped ---- */

/* one BT.656 stub record (no payload) of field f, line li, with n samples from index idx */
static void feed_stub(pin_acap_t *a, unsigned f, unsigned li, unsigned fstart, unsigned idx, unsigned n)
{
    uint8_t rec[7 + 4 * PIN_ACAP_MAX_SAMPLES];
    rec[0] = (uint8_t)((f & 1) | PIN_ACAP_H_V | (fstart ? PIN_ACAP_H_FSTART : 0));
    rec[1] = (uint8_t)li;
    rec[2] = (uint8_t)(li >> 8);
    rec[3] = (uint8_t)idx;
    rec[4] = (uint8_t)(idx >> 8);
    rec[5] = (uint8_t)n;
    rec[6] = 0;
    memset(rec + 7, 0x11, 4 * n);
    pin_acap_on_record(a, 3, PIN_ACAP_REC_LINE, rec, 7 + 4 * n);
}

static void test_lead_in(void)
{
    pin_acap_config_t cfg;
    /* a stall of 3 slots (5,760 samples) early in the lead-in: the lead-in restarts after it and the
     * frame start that follows still aligns the grid (it used to give up: slot 0 = the stream start) */
    for (int gap = 0; gap <= 1; gap++) {
        pin_acap_config_pal(&cfg);
        pin_acap_t *a = pin_acap_new(&cfg);
        unsigned idx = 3, li = 100;
        feed_stub(a, 0, li++, 0, idx, 3);           /* the first record: index 3 = start fill, not a gap */
        idx += 3;
        for (unsigned k = 0; k < 50; k++, idx += 3)
            feed_stub(a, 0, li++, 0, idx, 3);
        if (gap)
            idx += 5760;                            /* the stall: those samples never came */
        for (unsigned k = 0; k < 100; k++, idx += 3)
            feed_stub(a, 0, li++, 0, idx, 3);
        uint64_t pos = idx;                         /* the frame start's position: start fill + samples + gap fill */
        feed_stub(a, 0, 0, 1, idx, 3);              /* F = 0, line 0: the first frame start */
        const pin_acap_stats_t *st = pin_acap_stats(a);
        CHECKEQ(st->aligned, 1, gap ? "lead-in: aligned after a 3-slot gap" : "lead-in: aligned");
        CHECKEQ(st->slot0_sample, pos, "lead-in: slot 0 at the frame start");
        CHECKEQ(st->audio_start_fill, 3, "lead-in: start fill");
        CHECKEQ(st->lead_restarts, (uint64_t)gap, "lead-in: restarted once after the gap");
        CHECKEQ(st->audio_jumps, 0, "lead-in: no jumps");
        pin_acap_free(a);
    }
    /* no frame start: the lead-in gives up after 2 slots of samples since its last restart */
    pin_acap_config_pal(&cfg);
    {
        pin_acap_t *a = pin_acap_new(&cfg);
        unsigned idx = 0;
        for (unsigned k = 0; k < 1500 && pin_acap_stats(a)->slot0_sample == 0 && !pin_acap_stats(a)->audio_samples; k++, idx += 3)
            feed_stub(a, 0, 100 + k % 200, 0, idx, 3);
        const pin_acap_stats_t *st = pin_acap_stats(a);
        CHECK(!st->aligned && st->audio_samples >= 2 * 1921 && st->audio_samples < 2 * 1921 + 4,
              "lead-in: gives up after 2 slots without a frame start");
        pin_acap_free(a);
    }
    /* gaps over and over (every 100 records): bounded, gives up at 16 x 2 slots in all */
    {
        pin_acap_t *a = pin_acap_new(&cfg);
        unsigned idx = 0, k = 0;
        for (; k < 20000 && !pin_acap_stats(a)->audio_samples; k++, idx += 3) {
            if (k && k % 100 == 0)
                idx += 1000;
            feed_stub(a, 0, 100 + k % 200, 0, idx & 0xffff, 3);
        }
        const pin_acap_stats_t *st = pin_acap_stats(a);
        CHECK(!st->aligned && st->lead_restarts > 10 && st->audio_samples >= 16 * 2 * 1921 &&
              st->audio_samples < 16 * 2 * 1921 + 1100, "lead-in: repeated gaps: bounded");
        pin_acap_free(a);
    }
    /* the first record's index: up to one slot is the start offset (silence); more is a jump, not
     * 65,535 samples of silence */
    for (unsigned first = 1920; first <= 1921; first++) {
        pin_acap_config_pal(&cfg);
        cfg.align = 0;
        pin_acap_t *a = pin_acap_new(&cfg);
        feed_stub(a, 0, 100, 0, first, 3);
        feed_stub(a, 0, 101, 0, first + 3, 3);
        const pin_acap_stats_t *st = pin_acap_stats(a);
        if (first == 1920) {
            CHECK(st->audio_start_fill == 1920 && st->audio_jumps == 0 && st->audio_samples == 1926,
                  "first index of one slot: filled");
        } else {
            CHECK(st->audio_start_fill == 0 && st->audio_jumps == 1 && st->audio_samples == 6,
                  "first index beyond one slot: a jump, not filled");
        }
        pin_acap_free(a);
    }
    {
        pin_acap_config_pal(&cfg);
        cfg.align = 0;
        pin_acap_t *a = pin_acap_new(&cfg);
        feed_stub(a, 0, 100, 0, 65000, 3);
        const pin_acap_stats_t *st = pin_acap_stats(a);
        CHECK(st->audio_start_fill == 0 && st->audio_jumps == 1 && st->audio_samples == 3, "first index 65000: a jump");
        pin_acap_free(a);
    }
}

/* ---- the click counter (docs/reference/fpga-acap.md#host-click-counter) and mid-stream AC-link error records ---- */

typedef struct {
    pin_acap_t *a;
    unsigned idx;      /* the FPGA's 16-bit sample index of the next record */
    unsigned line;
    int16_t got[4096 * 2];
    unsigned got_n;
} spk_t;

static void spk_audio(void *user, uint64_t first, const int16_t *pcm, unsigned n)
{
    spk_t *k = user;
    (void)first;
    for (unsigned i = 0; i < n && k->got_n < 4096; i++, k->got_n++) {
        k->got[2 * k->got_n] = pcm[2 * i];
        k->got[2 * k->got_n + 1] = pcm[2 * i + 1];
    }
}

/* one stub record (no video) with n stereo samples; flags = header byte 5 bits above b2:0 */
static void spk_rec(spk_t *k, const int16_t *lr, unsigned n, unsigned flags)
{
    uint8_t r[PIN_ACAP_HEADER + 4 * PIN_ACAP_MAX_SAMPLES];
    memset(r, 0, sizeof(r));
    r[0] = 0;
    r[1] = (uint8_t)(k->line & 0xff);
    r[2] = (uint8_t)((k->line >> 8) & 7);
    r[3] = (uint8_t)(k->idx & 0xff);
    r[4] = (uint8_t)(k->idx >> 8);
    r[5] = (uint8_t)(n | flags);
    for (unsigned i = 0; i < 2 * n; i++) {
        r[PIN_ACAP_HEADER + 2 * i] = (uint8_t)((uint16_t)lr[i] & 0xff);
        r[PIN_ACAP_HEADER + 2 * i + 1] = (uint8_t)((uint16_t)lr[i] >> 8);
    }
    pin_acap_on_record(k->a, 3, PIN_ACAP_REC_LINE, r, PIN_ACAP_HEADER + 4 * n);
    k->idx = (k->idx + n) & 0xffff;
    k->line = (k->line + 1) % 300;
}

/* feeds L / R in records of 3 samples; skip > 0: that many samples are left out (a gap) before
 * sample skip_at */
static void spk_feed(spk_t *k, const int16_t *l, const int16_t *r, unsigned n, unsigned skip_at, unsigned skip)
{
    for (unsigned i = 0; i < n; i += 3) {
        if (skip && i == skip_at)
            k->idx = (k->idx + skip) & 0xffff;
        int16_t lr[6];
        unsigned m = n - i < 3 ? n - i : 3;
        for (unsigned j = 0; j < m; j++) {
            lr[2 * j] = l[i + j];
            lr[2 * j + 1] = r[i + j];
        }
        spk_rec(k, lr, m, 0);
    }
}

static void spk_new(spk_t *k)
{
    memset(k, 0, sizeof(*k));
    pin_acap_config_t c;
    pin_acap_config_pal(&c);
    c.align = 0;
    c.on_audio = spk_audio;
    c.user = k;
    k->a = pin_acap_new(&c);
}

static void test_spikes(void)
{
    static int16_t l[3000], r[3000];
    spk_t k;

    /* a 1 kHz tone at +-3000 (the round-13 tone) with the slips of docs/reference/fpga-acap.md#the-slip: a small value read
     * one bit early (0x7fff), a positive one with the bit before = 1 (0x8000), a two-bit slip (0xbfff) */
    for (unsigned i = 0; i < 3000; i++) {
        l[i] = (int16_t)(3000.0 * sin(2 * 3.14159265358979 * 1000.0 * i / 48000.0));
        r[i] = (int16_t)(-l[i] / 2);
    }
    l[600] = 0x7fff;
    r[601] = (int16_t)0x8000;
    r[1488] = (int16_t)0xbfff;   /* true value ~0 (a zero crossing), as in avsync */
    r[2400] = 0x7ffe;
    l[2400] = 0x7fff;   /* L and R in the same frame (sample 379517 of avsync) */
    spk_new(&k);
    CHECK(k.a != NULL, "spikes: context");
    spk_feed(&k, l, r, 3000, 0, 0);
    pin_acap_flush(k.a);
    const pin_acap_stats_t *st = pin_acap_stats(k.a);
    CHECKEQ(st->audio_spikes[0], 2, "spikes: L clicks");
    CHECKEQ(st->audio_spikes[1], 3, "spikes: R clicks");
    CHECKEQ(st->audio_aclink_errors, 0, "spikes: no AC-link error records");
    CHECK(k.got_n == 3000 && k.got[2 * 600] == 0x7fff && k.got[2 * 1488 + 1] == (int16_t)0xbfff,
          "spikes: counted, not concealed: the samples are delivered as received");
    pin_acap_free(k.a);

    /* natural content never counts: a full-scale 12 kHz tone (0, A, 0, -A), a full-scale 1 kHz sine,
     * full-scale square waves (steps, not one-sample spikes), noise */
    for (unsigned i = 0; i < 3000; i++) {
        static const int16_t q[4] = { 0, 32767, 0, -32767 };
        l[i] = q[i % 4];
        r[i] = (int16_t)(32767.0 * sin(2 * 3.14159265358979 * 1000.0 * i / 48000.0));
    }
    spk_new(&k);
    spk_feed(&k, l, r, 3000, 0, 0);
    for (unsigned i = 0; i < 3000; i++) {
        l[i] = (i / 24) % 2 ? 32767 : -32768;
        r[i] = (int16_t)((int)(rnd() % 4001u) - 2000);
    }
    spk_feed(&k, l, r, 3000, 0, 0);
    st = pin_acap_stats(k.a);
    CHECKEQ(st->audio_spikes[0] + st->audio_spikes[1], 0, "spikes: none in 12 kHz / sine / square / noise");
    pin_acap_free(k.a);

    /* a gap (lost record): the window holds received, contiguous samples only (the silence filled in
     * next to loud samples makes no click) */
    for (unsigned i = 0; i < 3000; i++)
        l[i] = r[i] = 20000;
    spk_new(&k);
    spk_feed(&k, l, r, 3000, 1500, 30);
    st = pin_acap_stats(k.a);
    CHECKEQ(st->audio_gaps, 1, "spikes: the gap");
    CHECKEQ(st->audio_spikes[0] + st->audio_spikes[1], 0, "spikes: none at a gap's edges");
    pin_acap_free(k.a);

    /* codec not ready / invalid: the start-up records are not errors, the same after a good record are */
    spk_new(&k);
    int16_t z[6] = { 0 };
    spk_rec(&k, z, 3, PIN_ACAP_A_NOT_READY | PIN_ACAP_A_INVALID);
    spk_rec(&k, z, 3, PIN_ACAP_A_NOT_READY);
    spk_rec(&k, z, 0, 0);   /* no samples: not "good" yet */
    spk_rec(&k, z, 3, PIN_ACAP_A_INVALID);
    CHECKEQ(pin_acap_stats(k.a)->audio_aclink_errors, 0, "aclink: start-up records");
    spk_rec(&k, z, 3, 0);
    spk_rec(&k, z, 3, PIN_ACAP_A_NOT_READY | PIN_ACAP_A_INVALID);
    spk_rec(&k, z, 3, 0);
    spk_rec(&k, z, 3, PIN_ACAP_A_INVALID);
    st = pin_acap_stats(k.a);
    CHECKEQ(st->audio_aclink_errors, 2, "aclink: mid-stream NR / INV records");
    CHECKEQ(st->audio_not_ready, 3, "aclink: not-ready records all counted as before");
    pin_acap_free(k.a);
}

/* ------------------------------------------------------------------ vertical sync (b1, 2026-12-19) */

/* A field-level model of the SAA7113 on a bad tape, record by record straight into pin_acap (no
 * packets): physical fields alternate (PAL F0 313 lines with active 22..309, F1 312 with 23..310;
 * NTSC from the config), each active line carries (source field, line) in its payload. Per field:
 * the decoder's F may stop toggling (no field start; its line number runs on, saturating at 0x7fe,
 * then 0x7ff), the field may have another length (an unlocked decoder), or no V blanking at all. */
typedef struct {
    pin_acap_config_t c;
    pin_acap_t *a;
    uint64_t pairs;            /* LLC pairs so far */
    uint64_t samples;          /* samples carried so far */
    unsigned li;               /* the FPGA's line number in its field (0x7ff unknown) */
    unsigned hwF, fc;
    int started;
    /* what came out */
    unsigned nslots, good, partial, mixed, wrong_order, black, repeated, novideo, unlocked;
    int64_t last_src;          /* source frame of the last complete slot */
    int64_t first_src;         /* ... of the first */
    uint64_t seen[64];         /* source frames shown complete (bitmap, frames 0..4095) */
} vs_t;

static void vs_on_frame(void *user, uint64_t slot, const uint8_t *frame, unsigned line_len, unsigned height,
                        unsigned flags, const pin_acap_frame_info_t *info)
{
    vs_t *v = user;
    (void)slot;
    v->nslots++;
    if (flags & PIN_ACAP_FRAME_UNLOCKED)
        v->unlocked++;
    if (flags & PIN_ACAP_FRAME_NOVIDEO)
        v->novideo++;
    if (flags & PIN_ACAP_FRAME_BLACK) {
        v->black++;
        return;
    }
    if (flags & PIN_ACAP_FRAME_REPEATED) {
        v->repeated++;
        return;
    }
    if (info && info->rows_missing) {
        v->partial++;
        return;
    }
    /* every row: (source field, line); the frame = fields 2m (top_f rows... first_f) and 2m + 1 */
    int64_t m = -1;
    int ok = 1;
    for (unsigned r = 0; r < height && ok; r++) {
        const uint8_t *p = frame + (size_t)r * line_len;
        uint32_t fld = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16;
        unsigned ln = (unsigned)p[3] | (unsigned)p[4] << 8;
        unsigned par = (r & 1) ^ v->c.top_f;   /* the parity of the field on this row */
        if (m < 0)
            m = (int64_t)(fld >> 1);
        if (fld != 2 * (uint32_t)m + par || ln != r / 2)
            ok = 0;
    }
    if (!ok) {
        v->mixed++;
        return;
    }
    v->good++;
    if (v->last_src >= 0 && m <= v->last_src)
        v->wrong_order++;
    if (v->first_src < 0)
        v->first_src = m;
    v->last_src = m;
    if (m >= 0 && m < 4096)
        v->seen[m >> 6] |= 1ull << (m & 63);
}

static void vs_init(vs_t *v, int ntsc)
{
    memset(v, 0, sizeof(*v));
    if (ntsc)
        pin_acap_config_ntsc(&v->c);
    else
        pin_acap_config_pal(&v->c);
    v->c.on_frame = vs_on_frame;
    v->c.user = v;
    v->c.max_bad_rows = 1u << 20;   /* every frame comes through: the counts say what it was */
    v->a = pin_acap_new(&v->c);
    v->li = 0x7ff;
    v->last_src = v->first_src = -1;
}

/* one line record: V, F, FSTART, payload (source field, line) or a stub */
static void vs_line(vs_t *v, unsigned F, int V, int fstart, int payload, uint32_t fld, unsigned ln)
{
    static uint8_t rec[7 + 2048 + 28];
    const pin_acap_config_t *c = &v->c;
    uint64_t pairs = v->pairs + c->pairs_per_line;
    uint64_t s_end = pairs * c->pps_den / c->pps_num;
    unsigned n = (unsigned)(s_end - v->samples);
    unsigned w = (v->li & 0x7ff) | (v->fc & 31) << 11;
    rec[0] = (uint8_t)((F & 1) | (V ? PIN_ACAP_H_V : 0) | (fstart ? PIN_ACAP_H_FSTART : 0) |
                       (payload ? PIN_ACAP_H_PAYLOAD : 0));
    rec[1] = (uint8_t)w;
    rec[2] = (uint8_t)(w >> 8);
    rec[3] = (uint8_t)v->samples;
    rec[4] = (uint8_t)(v->samples >> 8);
    rec[5] = (uint8_t)n;
    rec[6] = 0;
    unsigned len = 7;
    if (payload) {
        memset(rec + 7, 0x80, c->line_len);
        rec[7] = (uint8_t)fld;
        rec[8] = (uint8_t)(fld >> 8);
        rec[9] = (uint8_t)(fld >> 16);
        rec[10] = (uint8_t)ln;
        rec[11] = (uint8_t)(ln >> 8);
        len += c->line_len;
    }
    memset(rec + len, 0, 4 * n);
    len += 4 * n;
    pin_acap_on_record(v->a, 3, PIN_ACAP_REC_LINE, rec, len);
    v->pairs = pairs;
    v->samples = s_end;
}

enum { VS_STUCK = 1, VS_NOV = 2 };

/* physical field k: its parity alternates; total lines (0 = nominal); flags: F stuck (no field
 * start, the decoder's F and line number run on), no V blanking (every line active) */
static void vs_field(vs_t *v, uint32_t k, unsigned total, unsigned flags)
{
    const pin_acap_config_t *c = &v->c;
    unsigned p = k & 1;
    if (!total)
        total = c->field_total[p];
    unsigned first = c->field_first[p], lines = c->field_lines[p];
    int stuck = (flags & VS_STUCK) && v->started;
    if (!stuck) {
        if (v->started)
            v->fc++;
        v->hwF = p;
        v->li = 0;
        v->started = 1;
    }
    for (unsigned j = 0; j < total; j++) {
        int act = (flags & VS_NOV) || (j >= first && j < first + lines);
        unsigned ln = j >= first ? j - first : 0;
        vs_line(v, v->hwF, !act, !stuck && j == 0, act, k, ln);
        if (v->li != 0x7ff)
            v->li = v->li < 0x7fe ? v->li + 1 : 0x7ff;   /* saturates at 0x7fe, then unknown */
    }
}

static int vs_seen(const vs_t *v, int64_t m)
{
    return m >= 0 && m < 4096 && ((v->seen[m >> 6] >> (m & 63)) & 1);
}

static void vs_report(const char *what, vs_t *v)
{
    const pin_acap_stats_t *s = pin_acap_stats(v->a);
    printf("  %s: slots %u good %u partial %u mixed %u black %u repeated %u (no video %u, unlocked %u); "
           "cut %llu dead %llu unlocks %llu, vperiods bad %llu, parity by alternation %llu\n",
           what, v->nslots, v->good, v->partial, v->mixed, v->black, v->repeated, v->novideo, v->unlocked,
           (unsigned long long)s->fields_vcut, (unsigned long long)s->fields_dead, (unsigned long long)s->unlocks,
           (unsigned long long)s->vperiods_bad, (unsigned long long)s->parity_alt);
}

/* F stuck for `stuck` fields from field `from` (the line number saturates past 2046): every source
 * frame still comes whole, in order, from fields cut at V blanking */
static void test_vsync_stuck(int ntsc, unsigned from, unsigned stuck)
{
    char m[160];
    vs_t v;
    vs_init(&v, ntsc);
    CHECK(v.a != NULL, "vsync: new");
    uint32_t nf = 80;
    for (uint32_t k = 0; k < nf; k++)
        vs_field(&v, k, 0, k >= from && k < from + stuck ? VS_STUCK : 0);
    pin_acap_flush(v.a);
    snprintf(m, sizeof m, "vsync %s, F stuck for %u fields", ntsc ? "NTSC" : "PAL", stuck);
    vs_report(m, &v);
    const pin_acap_stats_t *s = pin_acap_stats(v.a);
    CHECKEQ(s->fields_vcut, stuck, m);   /* each stuck field is cut from the one before */
    CHECKEQ(v.partial + v.mixed + v.repeated + v.black + v.wrong_order, 0, m);
    CHECKEQ(s->unlocks + s->fields_dead + v.unlocked, 0, m);
    for (int64_t f = v.first_src; f <= v.last_src; f++)
        if (!vs_seen(&v, f)) {
            printf("  source frame %lld missing\n", (long long)f);
            g_failures++;
            break;
        }
    CHECK(v.last_src - v.first_src + 1 == (int64_t)v.good, m);
    CHECK(v.good >= nf / 2 - 3, m);
    pin_acap_free(v.a);
}

/* no V blanking and no field start for a while: the field is dead after dead_lines, its slots no
 * video; nothing grows; then fields come back */
static void test_vsync_dead(void)
{
    vs_t v;
    vs_init(&v, 0);
    for (uint32_t k = 0; k < 20; k++)
        vs_field(&v, k, 0, 0);
    for (uint32_t k = 20; k < 30; k++)
        vs_field(&v, k, 0, VS_STUCK | VS_NOV);
    for (uint32_t k = 30; k < 60; k++)
        vs_field(&v, k, 0, 0);
    pin_acap_flush(v.a);
    vs_report("vsync: no V blanking for 10 fields", &v);
    const pin_acap_stats_t *s = pin_acap_stats(v.a);
    CHECKEQ(s->fields_dead, 1, "dead: one dead field");
    CHECK(s->lines_dead > 2000, "dead: its lines not placed");
    CHECK(v.novideo >= 3 && v.novideo <= 6, "dead: its slots no video");
    CHECKEQ(v.mixed + v.wrong_order, 0, "dead: nothing misplaced");
    if (!(vs_seen(&v, 8) && vs_seen(&v, 16) && vs_seen(&v, 27))) {
        for (int f = 0; f < 30; f++) printf("%d", vs_seen(&v, f));
        printf("\n");
    }
    CHECK(vs_seen(&v, 8) && vs_seen(&v, 16) && vs_seen(&v, 27), "dead: frames before and after it");
    pin_acap_free(v.a);
}

/* an unlocked decoder: 6 fields of 321 lines (F toggling, as in the gap between recordings), 3 of
 * 342 (pull-in): unlocked from the first odd period until 2 good ones; the damaged spot's single
 * odd periods (305 + 320) leave it locked */
static void test_vsync_unlock(void)
{
    vs_t v;
    vs_init(&v, 0);
    uint32_t k = 0;
    for (; k < 30; k++)
        vs_field(&v, k, 0, 0);
    vs_field(&v, k++, 305, 0);
    vs_field(&v, k++, 320, 0);
    for (; k < 60; k++)
        vs_field(&v, k, 0, 0);
    const pin_acap_stats_t *s = pin_acap_stats(v.a);
    CHECKEQ(s->unlocks, 0, "unlock: two odd periods stay locked");
    for (; k < 66; k++)
        vs_field(&v, k, 321, 0);
    for (; k < 69; k++)
        vs_field(&v, k, 342, 0);
    CHECKEQ(s->unlocked, 1, "unlock: unlocked now");
    for (; k < 120; k++)
        vs_field(&v, k, 0, 0);
    pin_acap_flush(v.a);
    vs_report("vsync: unlocked for 9 fields", &v);
    CHECKEQ(s->unlocks, 1, "unlock: once");
    CHECKEQ(s->unlocked, 0, "unlock: locked again");
    CHECK(v.unlocked >= 4 && v.unlocked <= 7, "unlock: its slots (4.5 frames, +-)");
    CHECKEQ(s->fields_unlocked, 9, "unlock: its fields, not the two that relocked");
    CHECK(vs_seen(&v, 12) && vs_seen(&v, 25) && vs_seen(&v, 50) && vs_seen(&v, 58), "unlock: locked frames");
    pin_acap_free(v.a);
}

/* a 2180-line "field" (VCR snow: seven V periods 305 / 321, F stuck): bounded, counted, unlocked */
static void test_vsync_long(void)
{
    vs_t v;
    vs_init(&v, 0);
    uint32_t k = 0;
    for (; k < 20; k++)
        vs_field(&v, k, 0, 0);
    static const unsigned per[7] = { 305, 321, 305, 305, 305, 318, 321 };
    for (unsigned i = 0; i < 7; i++, k++)
        vs_field(&v, k, per[i], VS_STUCK);
    for (; k < 60; k++)
        vs_field(&v, k, 0, 0);
    pin_acap_flush(v.a);
    vs_report("vsync: a 2180-line field", &v);
    const pin_acap_stats_t *s = pin_acap_stats(v.a);
    CHECKEQ(s->fields_vcut, 7, "long: cut at each V blanking");
    CHECKEQ(s->unlocks, 1, "long: snow periods: unlocked");
    CHECKEQ(s->fields_dead, 0, "long: never dead (valid cuts)");
    CHECK(vs_seen(&v, 5) && vs_seen(&v, 27), "long: frames around it");
    pin_acap_free(v.a);
}

int main(int argc, char **argv)
{
    if (argc > 3 && !strcmp(argv[1], "--u8"))
        return run_u8(argv[2], atoll(argv[3]), argc > 4 ? (unsigned)atoi(argv[4]) : 400,
                      argc > 5 ? (unsigned)atoi(argv[5]) : 864);
    if (argc > 1) {
        pin_acap_config_t c;
        pin_acap_config_pal(&c);
        const raster_t *r = &PAL;
        FILE *raw_out = NULL;
        int i = 1;
        for (; i < argc - 1; i++) {
            if (!strcmp(argv[i], "--ntsc")) {
                unsigned ll = c.line_len, mb = c.max_bad_rows, rp = c.raw_pairs, lp = c.pairs_per_line;
                pin_acap_config_ntsc(&c);
                c.line_len = ll;
                c.max_bad_rows = mb;
                c.raw_pairs = rp;
                if (lp != 864)
                    c.pairs_per_line = lp;
                r = &NTSC;
            } else if (!strcmp(argv[i], "--line-len") && i + 1 < argc - 1) {
                c.line_len = (unsigned)atoi(argv[++i]);
            } else if (!strcmp(argv[i], "--max-bad") && i + 1 < argc - 1) {
                c.max_bad_rows = (unsigned)atoi(argv[++i]);
            } else if (!strcmp(argv[i], "--raw-pairs") && i + 1 < argc - 1) {
                c.raw_pairs = (unsigned)atoi(argv[++i]);
            } else if (!strcmp(argv[i], "--line-pairs") && i + 1 < argc - 1) {
                c.pairs_per_line = (unsigned)atoi(argv[++i]);
            } else if (!strcmp(argv[i], "--diag")) {
                g_dg_on = 1;
            } else if (!strcmp(argv[i], "--design") && i + 1 < argc - 1) {
                g_design = (unsigned)strtoul(argv[++i], NULL, 0);
            } else if (!strcmp(argv[i], "--trace-out") && i + 1 < argc - 1) {
                g_trace_out = fopen(argv[++i], "w");
                if (!g_trace_out) {
                    perror(argv[i]);
                    return 2;
                }
            } else if (!strcmp(argv[i], "--raw-out") && i + 1 < argc - 1) {
                raw_out = fopen(argv[++i], "w");
                if (!raw_out) {
                    perror(argv[i]);
                    return 2;
                }
            } else {
                fprintf(stderr, "usage: %s [--ntsc] [--line-len N] [--max-bad N] [--raw-pairs N] [--line-pairs N] [--design N] [--diag] [--raw-out FILE] [--trace-out FILE] packets.txt\n",
                        argv[0]);
                return 2;
            }
        }
        FILE *fp = fopen(argv[argc - 1], "r");
        if (!fp) {
            perror(argv[argc - 1]);
            return 2;
        }
        if (g_dg_on) {
            pin_acapdiag_config_t dc;
            pin_acapdiag_config(&dc, r == &NTSC, 48);
            pin_acapdiag_init(&g_dg, &dc);
            c.on_diag = file_on_diag;
        }
        unsigned err = run_packets_file(fp, &c, r, 1, NULL, raw_out);
        if (g_dg_on) {
            static char rep[8192];
            pin_acapdiag_report(&g_dg, 0, rep, sizeof rep);
            fputs(rep, stdout);
            printf("diag records %llu, + detections %llu, - detections %llu\n", (unsigned long long)g_dg.records,
                   (unsigned long long)g_dg.det_p, (unsigned long long)g_dg.det_n);
        }
        fclose(fp);
        if (raw_out)
            fclose(raw_out);
        if (g_trace_out)
            fclose(g_trace_out);
        printf("parse errors: %u\n", err);
        return err ? 1 : 0;
    }

    test_clean("clean PAL", 0, 8);
    test_clean("clean NTSC", 1, 120);
    test_loss("random loss", 40, 0, 0);
    test_loss("burst", 0, 3000, 150);
    test_loss("heavy loss + burst", 3000, 1500, 400);
    test_vdrop();
    test_record_drops();
    test_sync_loss();
    test_flags(0);
    test_flags(1);
    test_long_ok();
    test_video_off();
    test_raw(0);
    test_raw(1);
    test_coded_raw();
    test_coded_composite();
    test_phase();
    test_counter_wrap();
    test_garbage();
    test_spikes();
    test_clk_diag();
    test_lead_in();
    test_file_mode();
    test_vsync_stuck(0, 30, 2);
    test_vsync_stuck(0, 30, 8);     /* 2500 lines: the FPGA's line number saturates */
    test_vsync_stuck(1, 30, 9);
    test_vsync_dead();
    test_vsync_unlock();
    test_vsync_long();

    if (g_failures) {
        printf("test_pin_acap: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_pin_acap: all passed\n");
    return 0;
}
