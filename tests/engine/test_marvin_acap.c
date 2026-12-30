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

/* marvin_acap against a generator of the acap image's streams (format version 2,
 * docs/reference/fpga-acap.md#what-it-does, #record-format): a BT.656 raster (PAL 625 x 864 pairs or NTSC 525 x 858)
 * with the image's test pattern, one record per line period (video lines with payload, VBI stubs,
 * VDROP stubs, synthetic lines during sync loss with RESYNC after), each carrying the index of the first
 * sample whose LLC pair (floor(k * 281.25) + phase) falls in its period, the video coded (marvin_acapline);
 * or raw records every raw_pairs pairs. Cut into 512-byte packets (records spanning packets, 1 ms
 * padding, drop counts); the samples in 64-byte audio packets. Both go through marvin_fpkt / marvin_ajoin into
 * marvin_acap, with lost packets on either path, whole-record drops, flagged lines and video gaps.
 *
 * This file covers marvin_acap's own frame policy (reject / repeat / tolerate flagged rows, long_ok,
 * novideo_black), its line and record accounting, and the raw and coded-raw paths; the capture
 * session on top of it (slot grid, concealment, losses, sync loss) is test_marvin_anacap. The packet
 * file reader for the HDL benches is the tool acap_packets (acap_packets.c). */

#include "acap_inline.h"
#include "marvin_acap.h"
#include "marvin_acapline.h"
#include "marvin_acapdiag.h"
#include "marvin_ajoin.h"
#include "marvin_codec.h"
#include "marvin_fpkt.h"
#include "saa7113_vwin.h"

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
static unsigned row_line(const marvin_acap_config_t *c, const raster_t *r, unsigned row)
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
    marvin_acap_config_t acfg; /* geometry the image sends (window = active lines) */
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
    int64_t ad_from[4], ad_to[4];   /* audio packets whose first sample is in [from, to) are lost */
    unsigned nad;
    unsigned loss_pcm;         /* packets lost per 100000 */
    int64_t loss_until;        /* no random loss after this pair */
    unsigned burst_from, burst_len;
    marvin_fpkt_t *f;
    marvin_ajoin_t *j;
    /* state */
    uint8_t buf[MARVIN_FPKT_PAYLOAD];
    unsigned n;
    int boundary;
    uint32_t seq;
    unsigned dropped;
    int64_t since;
    uint64_t npk;
    uint64_t knext;            /* next sample */
    uint64_t apk;              /* first sample of the next audio packet */
    /* results */
    uint64_t packets_lost, records, records_dropped, samples_dropped, window_vdrop, synth;
} gen_t;

static void gen_init(gen_t *g, const raster_t *r, const marvin_acap_config_t *acfg)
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
    marvin_fpkt_header_t h;
    memset(&h, 0, sizeof(h));
    h.stream = MARVIN_FPKT_ST_VIDEO;
    h.design = MARVIN_FPKT_DESIGN_ACAP;
    h.version = MARVIN_FPKT_VERSION_ANALOG;
    h.seq = g->seq++;
    h.offset = g->boundary < 0 ? MARVIN_FPKT_NO_BOUNDARY : (unsigned)g->boundary;
    h.dropped = g->dropped > 63 ? 63 : g->dropped;
    h.flags = (h.dropped ? MARVIN_FPKT_FLAG_DROPPED : 0) | (g->npk == 0 ? MARVIN_FPKT_FLAG_START : 0);
    g->dropped = 0;
    uint8_t pkt[MARVIN_FPKT_SIZE];
    marvin_fpkt_build(pkt, &h, g->buf);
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
        marvin_ajoin_feed(g->j, g->f, ep, pkt, MARVIN_FPKT_SIZE, (uint64_t)(now / 13500));
}

static void gen_byte(gen_t *g, uint8_t b, int boundary, int64_t now)
{
    if (g->n == 0)
        g->since = now;
    if (boundary && g->boundary < 0)
        g->boundary = (int)g->n;
    g->buf[g->n++] = b;
    if (g->n == MARVIN_FPKT_PAYLOAD)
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

/* the audio packets whose samples are all there */
static void gen_audio(gen_t *g)
{
    for (; g->apk + MARVIN_AJOIN_PACKET_SAMPLES <= g->knext; g->apk += MARVIN_AJOIN_PACKET_SAMPLES) {
        uint8_t p[MARVIN_AJOIN_PACKET] = { MARVIN_AJOIN_MARK, 0, (uint8_t)g->apk, (uint8_t)(g->apk >> 8) };
        for (unsigned i = 0; i < MARVIN_AJOIN_PACKET_SAMPLES; i++) {
            uint16_t l = (uint16_t)sample_l(g->apk + i), r = (uint16_t)sample_r(g->apk + i);
            p[4 + 4 * i] = (uint8_t)l;
            p[5 + 4 * i] = (uint8_t)(l >> 8);
            p[6 + 4 * i] = (uint8_t)r;
            p[7 + 4 * i] = (uint8_t)(r >> 8);
        }
        int lost = 0;
        for (unsigned i = 0; i < g->nad; i++)
            lost |= (int64_t)g->apk >= g->ad_from[i] && (int64_t)g->apk < g->ad_to[i];
        if (lost)
            g->samples_dropped += MARVIN_AJOIN_PACKET_SAMPLES;
        else
            marvin_ajoin_feed(g->j, g->f, MARVIN_AJOIN_EP_AUDIO, p, sizeof(p), 0);
    }
}

/* Closes the record [.., end): header h[0..6] (byte 3-4 filled here), payload; the samples so far. */
static void gen_record(gen_t *g, uint8_t *h, const uint8_t *payload, unsigned plen, int64_t end, int drop)
{
    uint64_t k0 = g->knext;
    while (sample_pair(g->knext) < end)
        g->knext++;
    g->records++;
    if (drop) {
        g->records_dropped++;
        g->dropped++;
        gen_audio(g);
        return;
    }
    h[3] = (uint8_t)k0;
    h[4] = (uint8_t)(k0 >> 8);
    unsigned len = MARVIN_ACAP_HEADER + plen;
    gen_byte(g, (uint8_t)(MARVIN_ACAP_REC_LINE << 4 | len >> 8), 1, end);
    gen_byte(g, (uint8_t)len, 0, end);
    for (unsigned i = 0; i < MARVIN_ACAP_HEADER; i++)
        gen_byte(g, h[i], 0, end);
    for (unsigned i = 0; i < plen; i++)
        gen_byte(g, payload[i], 0, end);
    gen_audio(g);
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
        uint8_t h[7] = { MARVIN_ACAP_H_RAW | MARVIN_ACAP_H_PAYLOAD, (uint8_t)j, (uint8_t)(j >> 8), 0, 0, 0, 0 };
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
    const saa_vwin_t vwin = saa_vwin(g->r.total_lines == NTSC.total_lines);
    const raster_t *r = &g->r;
    const marvin_acap_config_t *c = &g->acfg;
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
            h[0] = (uint8_t)(F | MARVIN_ACAP_H_SYNTH);
            g->synth++;
        } else {
            /* video where the chip has V = 0, whatever rows the host takes */
            int window = li != 0x7ff && saa_vwin_active(&vwin, F, li);
            int von = k >= 0 && k < (int64_t)g->frames && !(k >= g->off_from && k < g->off_to);
            h[0] = (uint8_t)(F | (window ? 0 : MARVIN_ACAP_H_V) | (fstart ? MARVIN_ACAP_H_FSTART : 0) |
                             (resync ? MARVIN_ACAP_H_RESYNC : 0));
            if (window && von) {
                if (in_range(gl, g->vd_from, g->vd_to)) {
                    h[0] |= MARVIN_ACAP_H_VDROP;
                    g->window_vdrop++;
                } else {
                    unsigned flags = 0;
                    for (unsigned i = 0; i < g->nflag; i++)
                        if (g->flag_ev[i].g == gl)
                            flags = g->flag_ev[i].flags;
                    for (unsigned s = 0; s < c->line_len; s++)
                        payload[s] = pattern((uint64_t)k, L, s);
                    if (flags & (MARVIN_ACAP_LINE_SHORT | MARVIN_ACAP_LINE_TIMEOUT | MARVIN_ACAP_LINE_LOST |
                                 MARVIN_ACAP_LINE_NOEAV))
                        memset(payload + c->line_len / 2, 0, c->line_len - c->line_len / 2);
                    h[0] |= MARVIN_ACAP_H_PAYLOAD;
                    h[6] = (uint8_t)flags;
                    plen = c->line_len;
                    static uint8_t code[MARVIN_ACAPLINE_BOUND(2048)];
                    size_t cl = 0;
                    if (marvin_acapline_encode(payload, plen, code, sizeof(code), &cl) != 0 || cl > sizeof(payload)) {
                        printf("generator: line encoder\n");
                        exit(1);
                    }
                    memcpy(payload, code, cl);
                    plen = (unsigned)cl;
                    h[5] = MARVIN_ACAP_5_CODED;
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
    const marvin_acap_config_t *cfg;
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
                     unsigned flags, const marvin_acap_frame_info_t *info)
{
    recv_t *rv = user;
    if (slot != rv->nslots)
        rv->bad_order++;
    rv->nslots++;
    size_t fsize = (size_t)line_len * h;
    if (!rv->lastpix)
        rv->lastpix = malloc(fsize);
    int64_t src = -1;
    if (flags & MARVIN_ACAP_FRAME_BLACK) {
        if (info || (rv->have_last && !(flags & MARVIN_ACAP_FRAME_NOVIDEO)))
            rv->bad_content++;
        if (!rv->black) {
            rv->black = malloc(fsize);
            for (size_t i = 0; i < fsize; i++)
                rv->black[i] = (i & 1) ? 0x10 : 0x80;
        }
        if (memcmp(frame, rv->black, fsize))
            rv->bad_content++;
    } else if (flags & MARVIN_ACAP_FRAME_REPEATED) {
        if (!rv->have_last || memcmp(frame, rv->lastpix, fsize))
            rv->bad_content++;
        src = rv->last_src;
    } else {
        src = (int64_t)slot;
        for (unsigned row = 0; row < h; row++) {
            const uint8_t *p = frame + (size_t)row * line_len;
            unsigned st = info->row_status[row];
            if (st == MARVIN_ACAP_ROW_FLAGGED) {
                rv->flagged_rows_seen++;
                continue;
            }
            if (st == MARVIN_ACAP_ROW_MISSING) {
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
        if (!!(flags & MARVIN_ACAP_FRAME_DAMAGED) != (info->rows_missing + info->rows_flagged > 0))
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
    marvin_acap_config_t cfg;
    recv_t rv;
    marvin_acap_t *a;
    marvin_ajoin_t *j;
    marvin_fpkt_t *f;
} run_t;

static void run_setup(run_t *t, int ntsc)
{
    memset(t, 0, sizeof(*t));
    if (ntsc)
        marvin_acap_config_ntsc(&t->cfg);
    else
        marvin_acap_config_pal(&t->cfg);
    /* these tests check the grid itself from sample 0 (all audio delivered, slot k from k x spf);
     * the aligned start (slot 0 = the first frame start) is tested in test_marvin_anacap (edges) */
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
    t->a = marvin_acap_new(&t->cfg);
    marvin_ajoin_config_t jc = { 0, 0, 0, marvin_acap_on_record, marvin_acap_on_audio, t->a };
    t->j = t->g.j = marvin_ajoin_new(&jc);
    marvin_fpkt_config_t fc = { MARVIN_FPKT_DESIGN_ACAP, 2, 4096, 1000, marvin_ajoin_on_record, t->j };
    t->f = marvin_fpkt_new(&fc);
    t->g.f = t->f;
    gen_run(&t->g);
    marvin_fpkt_flush(t->f);
    marvin_ajoin_flush(t->j);
    marvin_acap_flush(t->a);
}

static void run_free(run_t *t)
{
    marvin_acap_free(t->a);
    marvin_ajoin_free(t->j);
    marvin_fpkt_free(t->f);
    free(t->rv.lastpix);
    free(t->rv.black);
}

static void check_common(const char *what, run_t *t)
{
    const marvin_acap_stats_t *s = marvin_acap_stats(t->a);
    char m[256];
    /* the stream's end: only whole audio packets are sent, and the last record's period is not known */
    uint64_t total = s->audio_samples;
    CHECK(total <= t->g.knext && total + MARVIN_AJOIN_PACKET_SAMPLES + 4 > t->g.knext, "all audio but the end");
    snprintf(m, sizeof(m), "%s: slots = audio / samples per slot", what);
    CHECKEQ(s->slots, total * t->cfg.spf_den / t->cfg.spf_num, m);
    CHECKEQ(t->rv.nslots, s->slots, m);
    snprintf(m, sizeof(m), "%s: slot order", what);
    CHECKEQ(t->rv.bad_order, 0, m);
    snprintf(m, sizeof(m), "%s: frame content", what);
    CHECKEQ(t->rv.bad_content, 0, m);
    snprintf(m, sizeof(m), "%s: audio continuous and exact", what);
    CHECKEQ(t->rv.audio_noncontig, 0, m);
    if (t->cfg.audio_plain_fill) {
        CHECKEQ(t->rv.audio_bad, 0, m);
        CHECKEQ(t->rv.audio_zero, s->audio_fill, m);
    } else {
        /* concealed: only the filled samples and the fade-in after a long gap may differ (a short
         * gap's line reproduces this linear test signal: often exact) */
        CHECK(t->rv.audio_bad + t->rv.audio_zero <=
                  s->audio_fill + (s->audio_gaps - s->audio_gaps_interp) * MARVIN_ACAP_FADE, m);
    }
    CHECKEQ(t->rv.audio_n, total, m);
    CHECKEQ(s->audio_samples, total, m);
    CHECKEQ(s->audio_received + s->audio_fill, total, m);
    snprintf(m, sizeof(m), "%s: malformed", what);
    CHECKEQ(s->malformed, 0, m);
    CHECKEQ(marvin_ajoin_stats(t->j)->unknown + marvin_ajoin_stats(t->j)->malformed + marvin_ajoin_stats(t->j)->stray, 0, m);
    CHECKEQ(s->audio_jumps, 0, m);
    CHECKEQ(s->slots, s->slots_good + s->slots_damaged + s->slots_repeated + s->slots_black, m);
    const marvin_fpkt_stats_t *fs = marvin_fpkt_stats(t->f);
    snprintf(m, sizeof(m), "%s: fpkt", what);
    CHECKEQ(fs->stream[3].framing_errors, 0, m);
    CHECKEQ(fs->stream[3].lost, t->g.packets_lost, m);
    CHECKEQ(fs->stream[3].dropped, t->g.records_dropped, m);
    if (!t->g.packets_lost) {
        snprintf(m, sizeof(m), "%s: records", what);
        CHECKEQ(s->records, t->g.records - t->g.records_dropped, m);
    }
    CHECKEQ(s->audio_fill, t->g.samples_dropped, m);   /* whatever happened to the video */
    CHECKEQ(marvin_ajoin_stats(t->j)->lost_samples, t->g.samples_dropped, m);
}

/* ------------------------------------------------------------------ tests */

static void test_clean(const char *what, int ntsc, unsigned frames)
{
    run_t t;
    run_setup(&t, ntsc);
    run_go(&t, frames, frames + 3);
    check_common(what, &t);
    const marvin_acap_stats_t *s = marvin_acap_stats(t.a);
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
        if (t.rv.flags[k] != MARVIN_ACAP_FRAME_REPEATED || t.rv.src[k] != frames - 1)
            wrong++;
    CHECKEQ(wrong, 0, m);
    snprintf(m, sizeof(m), "%s: lines", what);
    unsigned h = marvin_acap_height(t.a);
    /* lines with video outside the rows: NTSC 21, 22, 284 and 525 */
    unsigned out = ntsc ? 4 : 0;
    CHECKEQ(s->lines_outside, (uint64_t)frames * out, m);
    CHECKEQ(s->lines_ok, (uint64_t)frames * (h + out), m);
    CHECKEQ(s->lines_coded, (uint64_t)frames * (h + out), m);
    CHECKEQ(s->lines_badcode + s->record_gaps, 0, m);
    CHECKEQ(s->lines_flagged + s->lines_unplaced + s->lines_late + s->lines_vdrop, 0, m);
    CHECKEQ(s->records_missing + s->fields_inferred + s->synth, 0, m);
    CHECK(s->stubs > 0 && s->field_starts >= 2u * frames, m);
    CHECKEQ(s->frames_good, frames, m);
    CHECKEQ(s->frames, s->frames_good + s->frames_incomplete, m);   /* the rest: fields of stubs */
    CHECKEQ(s->frames_extra + s->frames_late + s->frames_unplaced + s->frames_unemitted, 0, m);
    CHECKEQ(s->audio_fill, 0, m);
    const marvin_fpkt_stats_t *fs = marvin_fpkt_stats(t.f);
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
    const marvin_acap_stats_t *s = marvin_acap_stats(t.a);
    char m[200];
    snprintf(m, sizeof(m), "%s: losses", what);
    CHECK(t.g.packets_lost > 0, m);
    CHECK(s->audio_gaps == 0 && s->audio_fill == 0, m);   /* the audio has its own path */
    unsigned not_shown = 0;
    for (unsigned k = 0; k < 12; k++) {
        not_shown += t.rv.src[k] != k;
        CHECK(t.rv.src[k] == k || (t.rv.flags[k] & (MARVIN_ACAP_FRAME_REPEATED | MARVIN_ACAP_FRAME_BLACK)), m);
    }
    CHECK(not_shown > 0 && s->slots_repeated + s->slots_black == not_shown + 1, m);
    printf("  %s: packets lost %llu, slots good %llu, repeated %llu, black %llu, records missing %llu, "
           "audio fill %llu\n",
           what, (unsigned long long)t.g.packets_lost, (unsigned long long)s->slots_good,
           (unsigned long long)s->slots_repeated, (unsigned long long)s->slots_black,
           (unsigned long long)s->records_missing, (unsigned long long)s->audio_fill);
    run_free(&t);
}

static void test_record_drops(int plain)
{
    run_t t;
    run_setup(&t, 0);
    t.cfg.audio_plain_fill = plain;   /* 1: the gaps as zeros, checked sample by sample */
    t.g.rd_from = 3 * 625 + 100;   /* 10 records of frame 3 */
    t.g.rd_to = 3 * 625 + 110;
    t.g.drop_rec[t.g.ndrop_rec++] = 5 * 625;        /* FSTART of frame 5 (F = 0) */
    t.g.drop_rec[t.g.ndrop_rec++] = 6 * 625 + 312;  /* FSTART of frame 6's F = 1 field */
    /* audio packets lost: one, two in a row, and 40 (600 samples: 12.5 ms) */
    static const int64_t ad[3][2] = { { 3000, 3015 }, { 6000, 6030 }, { 9000, 9600 } };
    for (unsigned i = 0; i < 3; i++) {
        t.g.ad_from[i] = ad[i][0];
        t.g.ad_to[i] = ad[i][1];
    }
    t.g.nad = 3;
    run_go(&t, 8, 9);
    check_common("record drops", &t);
    const marvin_acap_stats_t *s = marvin_acap_stats(t.a);
    CHECKEQ(s->records_missing, 12, "record drops: line gaps");
    CHECKEQ(s->audio_gaps, 3, "record drops: audio gaps");
    CHECKEQ(s->audio_fill, 645, "record drops: fill exact");
    CHECKEQ(s->audio_gaps_interp, plain ? 0 : 2, "record drops: the short gaps bridged");
    CHECKEQ(s->record_gaps, 1, "record drops: 10 records in a row show in the sample index");
    CHECKEQ(s->fields_inferred, 2, "record drops: fields inferred");
    CHECK(t.rv.flags[3] == MARVIN_ACAP_FRAME_REPEATED && t.rv.src[3] == 2, "record drops: slot 3 repeats 2");
    CHECK(t.rv.flags[5] == 0 && t.rv.src[5] == 5 && !t.rv.pos_exact[5], "record drops: frame 5 placed by estimate");
    CHECK(t.rv.flags[6] == 0 && t.rv.src[6] == 6 && t.rv.pos_exact[6], "record drops: frame 6 good");
    CHECKEQ(s->slots_good, 7, "record drops: good");
    run_free(&t);
}

/* ---- audio gap concealment: direct raw records (raw_pairs 0, 3 samples each) of a 1 kHz sine */

#define AC_AMP 20000.0
#define AC_MAX 20000

typedef struct {
    int16_t pcm[2 * AC_MAX];
    uint64_t n, noncontig;
} ac_recv_t;

static void ac_on_audio(void *user, uint64_t first, const int16_t *pcm, unsigned n)
{
    ac_recv_t *r = user;
    if (first != r->n)
        r->noncontig++;
    for (unsigned i = 0; i < n; i++, r->n++)
        if (r->n < AC_MAX) {
            r->pcm[2 * r->n] = pcm[2 * i];
            r->pcm[2 * r->n + 1] = pcm[2 * i + 1];
        }
}

static int16_t ac_sine(uint64_t i, unsigned ch)
{
    return (int16_t)lrint(AC_AMP * sin(2 * 3.14159265358979 * (double)i / 48.0 + (ch ? 1.0 : 0.0)));
}

/* Records 0..nrec-1 (3 samples each), the ones in [lost_from, lost_to) not given; record jump_at (if
 * any) and those after it have their sample index moved by 0x9000 (an index jump). */
static const marvin_acap_stats_t *ac_run(marvin_acap_t **pa, ac_recv_t *r, int plain, unsigned nrec,
                                         unsigned lost_from, unsigned lost_to, unsigned jump_at)
{
    marvin_acap_config_t c;
    marvin_acap_config_pal(&c);
    c.raw_pairs = 0;
    c.audio_plain_fill = plain;
    c.on_audio = ac_on_audio;
    c.user = r;
    memset(r, 0, sizeof(*r));
    marvin_acap_t *a = marvin_acap_new(&c);
    uint8_t rec[7 + 2 + 12];
    for (unsigned j = 0; j < nrec; j++) {
        uint64_t k = 3 * (uint64_t)j;
        if (j >= lost_from && j < lost_to)
            continue;
        unsigned idx = (unsigned)k + (jump_at && j >= jump_at ? 0x9000u : 0);
        rec[0] = MARVIN_ACAP_H_RAW | MARVIN_ACAP_H_PAYLOAD;
        rec[1] = (uint8_t)j;
        rec[2] = (uint8_t)(j >> 8);
        rec[3] = (uint8_t)idx;
        rec[4] = (uint8_t)(idx >> 8);
        rec[5] = 3;
        rec[6] = 0;
        rec[7] = 0x80;
        rec[8] = 0x10;
        for (unsigned i = 0; i < 3; i++) {
            int16_t l = ac_sine(k + i, 0), rr = ac_sine(k + i, 1);
            rec[9 + 4 * i] = (uint8_t)l;
            rec[10 + 4 * i] = (uint8_t)((uint16_t)l >> 8);
            rec[11 + 4 * i] = (uint8_t)rr;
            rec[12 + 4 * i] = (uint8_t)((uint16_t)rr >> 8);
        }
        acap_inline(a, rec, sizeof(rec));
    }
    marvin_acap_flush(a);
    *pa = a;
    return marvin_acap_stats(a);
}

/* the largest sample-to-sample step of the output in [from, to) */
static int ac_max_step(const ac_recv_t *r, uint64_t from, uint64_t to)
{
    int m = 0;
    for (uint64_t i = from ? from : 1; i < to && i < r->n; i++)
        for (unsigned ch = 0; ch < 2; ch++) {
            int d = abs(r->pcm[2 * i + ch] - r->pcm[2 * (i - 1) + ch]);
            if (d > m)
                m = d;
        }
    return m;
}

static void test_audio_conceal(void)
{
    /* the sine's own largest step: 20000 x 2 pi / 48 = 2618 */
    const int natural = (int)(AC_AMP * 2 * 3.14159265358979 / 48.0) + 2;
    const unsigned nrec = 2000;
    marvin_acap_t *a;
    static ac_recv_t r;

    /* short gap: 13 records = 39 samples (0.8 ms), interpolated: a line, no step */
    const marvin_acap_stats_t *s = ac_run(&a, &r, 0, nrec, 500, 513, 0);
    uint64_t g0 = 1500, g1 = 1539;
    CHECKEQ(r.n, 3 * nrec, "conceal short: every sample position (slot clock)");
    CHECKEQ(r.noncontig, 0, "conceal short: continuous");
    CHECKEQ(s->audio_gaps, 1, "conceal short: one gap");
    CHECKEQ(s->audio_fill, 39, "conceal short: fill = gap length");
    CHECKEQ(s->audio_gaps_interp, 1, "conceal short: interpolated");
    CHECKEQ(s->audio_samples, 3 * nrec, "conceal short: samples");
    unsigned off = 0;
    for (uint64_t i = g0; i < g1; i++)
        for (unsigned ch = 0; ch < 2; ch++) {
            double t = (double)(i - g0 + 1) / (double)(g1 - g0 + 1);
            double want = ac_sine(g0 - 1, ch) + (ac_sine(g1, ch) - ac_sine(g0 - 1, ch)) * t;
            off += fabs(r.pcm[2 * i + ch] - want) > 1.0;
        }
    CHECKEQ(off, 0, "conceal short: the gap is the line from the sample before to the one after");
    CHECK(ac_max_step(&r, 1, r.n) <= natural, "conceal short: no step anywhere");
    unsigned exact = 0;
    for (uint64_t i = 0; i < r.n; i++)
        exact += (i < g0 || i >= g1) && r.pcm[2 * i] == ac_sine(i, 0) && r.pcm[2 * i + 1] == ac_sine(i, 1);
    CHECKEQ(exact, 3 * nrec - 39, "conceal short: the received samples untouched");
    marvin_acap_free(a);

    /* long gap: 200 records = 600 samples (12.5 ms): fade out, silence, fade in */
    s = ac_run(&a, &r, 0, nrec, 500, 700, 0);
    g0 = 1500;
    g1 = 2100;
    CHECKEQ(r.n, 3 * nrec, "conceal long: every sample position (slot clock)");
    CHECKEQ(r.noncontig, 0, "conceal long: continuous");
    CHECKEQ(s->audio_gaps, 1, "conceal long: one gap");
    CHECKEQ(s->audio_fill, 600, "conceal long: fill = gap length");
    CHECKEQ(s->audio_gaps_interp, 0, "conceal long: not interpolated");
    CHECKEQ(s->audio_samples, 3 * nrec, "conceal long: samples");
    /* the edges: no step above the sine's own plus the fades' slope (20000 x pi / 2 / 145 = 217) */
    CHECK(ac_max_step(&r, g0 - 2, g0 + MARVIN_ACAP_FADE + 2) <= natural + 250, "conceal long: fade-out edge, no step");
    CHECK(ac_max_step(&r, g1 - 2, g1 + MARVIN_ACAP_FADE + 2) <= natural + 250, "conceal long: fade-in edge, no step");
    CHECK(ac_max_step(&r, 1, r.n) <= natural + 250, "conceal long: no step anywhere");
    /* envelope: the fade-out never louder than its raised cosine, which falls; silence; the fade-in
     * = the sine times a rising raised cosine; exact after it */
    unsigned env_bad = 0, sil_bad = 0, in_bad = 0, after_bad = 0;
    for (unsigned k = 0; k < MARVIN_ACAP_FADE; k++) {
        double g = 0.5 * (1.0 + cos(3.14159265358979 * (k + 1) / (MARVIN_ACAP_FADE + 1)));
        for (unsigned ch = 0; ch < 2; ch++)
            env_bad += abs(r.pcm[2 * (g0 + k) + ch]) > g * AC_AMP + 1.0;
    }
    for (uint64_t i = g0 + MARVIN_ACAP_FADE; i < g1; i++)
        sil_bad += r.pcm[2 * i] != 0 || r.pcm[2 * i + 1] != 0;
    double gprev = 0;
    for (unsigned j = 0; j < MARVIN_ACAP_FADE; j++) {
        double g = 0.5 * (1.0 - cos(3.14159265358979 * (j + 1) / (MARVIN_ACAP_FADE + 1)));
        in_bad += g < gprev;
        gprev = g;
        for (unsigned ch = 0; ch < 2; ch++)
            in_bad += fabs(r.pcm[2 * (g1 + j) + ch] - ac_sine(g1 + j, ch) * g) > 1.0;
    }
    for (uint64_t i = g1 + MARVIN_ACAP_FADE; i < r.n; i++)
        after_bad += r.pcm[2 * i] != ac_sine(i, 0) || r.pcm[2 * i + 1] != ac_sine(i, 1);
    for (uint64_t i = 0; i < g0; i++)
        after_bad += r.pcm[2 * i] != ac_sine(i, 0) || r.pcm[2 * i + 1] != ac_sine(i, 1);
    CHECKEQ(env_bad, 0, "conceal long: fade-out within its falling envelope");
    CHECKEQ(sil_bad, 0, "conceal long: silence between the fades");
    CHECKEQ(in_bad, 0, "conceal long: fade-in = the sine under a rising raised cosine");
    CHECKEQ(after_bad, 0, "conceal long: the audio before the gap and after the fade-in untouched");
    printf("  conceal long gap: largest step %d (the sine's own %d)\n", ac_max_step(&r, 1, r.n), natural);
    marvin_acap_free(a);

    /* the same gap with audio_plain_fill: zeros (a step of up to the full amplitude) */
    s = ac_run(&a, &r, 1, nrec, 500, 700, 0);
    unsigned zeros = 0;
    for (uint64_t i = 1500; i < 2100; i++)
        zeros += r.pcm[2 * i] == 0 && r.pcm[2 * i + 1] == 0;
    CHECKEQ(zeros, 600, "conceal plain: zeros");
    CHECKEQ(s->audio_fill, 600, "conceal plain: fill");
    CHECK(ac_max_step(&r, 1, r.n) > natural + 250, "conceal plain: the step concealment avoids");
    marvin_acap_free(a);

    /* an index jump (>= max_audio_gap) is still not filled */
    s = ac_run(&a, &r, 0, nrec, 0, 0, 1000);
    CHECKEQ(s->audio_jumps, 1, "conceal jump: counted");
    CHECKEQ(s->audio_gaps + s->audio_fill, 0, "conceal jump: not filled");
    CHECKEQ(r.n, 3 * nrec, "conceal jump: only the received samples");
    marvin_acap_free(a);
}

/* sync loss with novideo_black = 0 (marvin_acap's own option; marvin_anacap always marks black): the
 * no-video slots repeat the last frame. The black case, the synthetic lines and the resync are
 * asserted through the session in test_marvin_anacap (acap_sync_loss). */
static void test_sync_loss_repeat(void)
{
    run_t t;
    run_setup(&t, 0);
    t.cfg.novideo_black = 0;
    t.g.sl_from = 3 * 625 + 100;   /* frame 3 line 101 .. frame 4 line 400 */
    t.g.sl_to = 4 * 625 + 400;
    run_go(&t, 9, 10);
    check_common("sync loss, repeat", &t);
    const marvin_acap_stats_t *s = marvin_acap_stats(t.a);
    CHECK(s->synth > 0 && s->synth == t.g.synth, "sync loss: synthetic lines");
    CHECKEQ(s->resyncs, 1, "sync loss: resync");
    CHECKEQ(s->audio_fill, 0, "sync loss: audio continuous without fill");
    CHECK(t.rv.flags[3] == MARVIN_ACAP_FRAME_REPEATED && t.rv.src[4] == 2, "sync loss: repeats");
    for (unsigned k = 5; k < 9; k++)
        CHECK(t.rv.flags[k] == 0 && t.rv.src[k] == k, "sync loss: video back");
    run_free(&t);
}

static void test_flags(unsigned max_bad)
{
    static const unsigned fl[6] = { MARVIN_ACAP_LINE_SHORT, MARVIN_ACAP_LINE_LONG, MARVIN_ACAP_LINE_NOEAV,
                                    MARVIN_ACAP_LINE_TIMEOUT, MARVIN_ACAP_LINE_LOST,
                                    MARVIN_ACAP_LINE_PROT | MARVIN_ACAP_LINE_FVCHG };
    run_t t;
    run_setup(&t, 0);
    t.cfg.max_bad_rows = max_bad;
    t.cfg.long_ok = 0;              /* every flag rejects (long_ok: test_long_ok) */
    for (unsigned i = 0; i < 6; i++)
        t.g.flag_ev[t.g.nflag++] = (gline_ev_t){ (int64_t)(1 + i) * 625 + 49 + 100 * i, fl[i] };
    run_go(&t, 8, 9);
    check_common(max_bad ? "flags, tolerated" : "flags", &t);
    const marvin_acap_stats_t *s = marvin_acap_stats(t.a);
    CHECKEQ(s->lines_flagged, 6, "flags: lines");
    CHECKEQ(s->lines_ok, 8 * 576 - 6, "flags: good lines");
    static const unsigned bitcount[8] = { 1, 1, 1, 1, 1, 1, 1, 0 };
    for (int b = 0; b < 8; b++)
        CHECKEQ(s->line_flag[b], bitcount[b], "flags: per bit");
    CHECKEQ(s->frames_flagged, 6, "flags: frames complete with flagged lines");
    for (unsigned k = 1; k <= 6; k++) {
        if (max_bad)
            CHECK(t.rv.flags[k] == MARVIN_ACAP_FRAME_DAMAGED && t.rv.src[k] == k && t.rv.rows_flagged[k] == 1 &&
                      t.rv.rows_missing[k] == 0,
                  "flags: damaged frame accepted");
        else
            CHECK(t.rv.flags[k] == MARVIN_ACAP_FRAME_REPEATED && t.rv.src[k] == 0, "flags: repeated");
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
    t.g.flag_ev[t.g.nflag++] = (gline_ev_t){ 2 * 625 + 149, MARVIN_ACAP_LINE_LONG };
    t.g.flag_ev[t.g.nflag++] = (gline_ev_t){ 3 * 625 + 149, MARVIN_ACAP_LINE_LONG | MARVIN_ACAP_LINE_SHORT };
    run_go(&t, 6, 7);
    check_common("long ok", &t);
    const marvin_acap_stats_t *s = marvin_acap_stats(t.a);
    CHECKEQ(s->lines_truncated, 1, "long ok: truncated line used");
    CHECKEQ(s->line_flag[1], 2, "long ok: LONG still counted per bit");
    CHECK(t.rv.flags[2] == 0 && t.rv.src[2] == 2, "long ok: frame with a LONG line is good");
    CHECK(t.rv.flags[3] == MARVIN_ACAP_FRAME_REPEATED, "long ok: LONG + SHORT still rejects");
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
    const marvin_acap_stats_t *s = marvin_acap_stats(t.a);
    for (unsigned k = 3; k < 7; k++)
        CHECK(t.rv.flags[k] == MARVIN_ACAP_FRAME_REPEATED && t.rv.src[k] == 2, "video off: repeats frame 2");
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
    s = marvin_acap_stats(t.a);
    CHECK(t.rv.flags[0] == MARVIN_ACAP_FRAME_BLACK && t.rv.flags[1] == MARVIN_ACAP_FRAME_BLACK, "video late: black");
    CHECK(t.rv.flags[2] == 0 && t.rv.src[2] == 2, "video late: first frame");
    run_free(&t);

    run_setup(&t, 1);
    run_go(&t, 0, 3001);
    check_common("ntsc, no video, many slots", &t);
    s = marvin_acap_stats(t.a);
    CHECKEQ(s->slots_black, s->slots, "no video: black");
    CHECKEQ(s->slots, 3001, "ntsc: 3001 slots of 1601.6");
    CHECKEQ(marvin_acap_slot_start(t.a, 5), 8008, "ntsc: slot 5");
    CHECKEQ(marvin_acap_slot_start(t.a, 7), 11211, "ntsc: slot 7");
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
    const marvin_acap_stats_t *s = marvin_acap_stats(t.a);
    uint64_t sent = t.g.records - t.g.records_dropped;
    CHECKEQ(s->raw_records, sent, what);
    CHECKEQ(t.rv.raw_records, sent, what);
    CHECKEQ(t.rv.raw_bad, 0, what);
    CHECKEQ(s->raw_gaps, 2, what);
    CHECKEQ(s->raw_lost, 4, what);
    CHECKEQ(s->raw_next, t.g.records, what);
    CHECKEQ(s->raw_decimated, dec ? sent : 0, what);
    CHECKEQ(t.rv.raw_bytes, sent * (dec ? 432 : 864), what);
    CHECKEQ(s->audio_gaps, 0, what);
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
    s = marvin_acap_stats(t.a);
    CHECKEQ(t.rv.raw_bad, 0, what);
    CHECKEQ(s->raw_records + s->raw_lost, t.g.records, what);
    CHECK(s->raw_lost > 0, what);
    run_free(&t);
}

/* direct records: the 16-bit counters wrap */
static void test_counter_wrap(void)
{
    marvin_acap_config_t c;
    marvin_acap_config_pal(&c);
    c.raw_pairs = 0;
    recv_t rv;
    memset(&rv, 0, sizeof(rv));
    c.on_audio = on_audio;
    c.on_raw = on_raw;
    c.user = &rv;
    marvin_acap_t *a = marvin_acap_new(&c);
    uint8_t rec[7 + 4 + 28];
    uint64_t k = 0;
    for (uint64_t j = 0; j < 70000; j++) {
        if (j == 66000) {
            j += 5;     /* 5 records lost: their samples too */
            k += 5 * 3;
        }
        rec[0] = MARVIN_ACAP_H_RAW | MARVIN_ACAP_H_PAYLOAD;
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
        acap_inline(a, rec, 9 + 12);
        k += 3;
    }
    marvin_acap_flush(a);
    const marvin_acap_stats_t *s = marvin_acap_stats(a);
    CHECKEQ(s->raw_records, 70000 - 5, "wrap: records");
    CHECKEQ(s->raw_lost, 5, "wrap: lost");
    CHECKEQ(s->raw_next, 70000, "wrap: next");
    CHECKEQ(rv.raw_bad, 0, "wrap: content and order");
    CHECKEQ(s->audio_fill, 15, "wrap: audio fill");
    CHECKEQ(rv.audio_n, 70000 * 3, "wrap: audio length");
    CHECKEQ(rv.audio_bad + rv.audio_noncontig, 0, "wrap: audio exact");
    CHECKEQ(s->malformed, 0, "wrap: malformed");
    marvin_acap_free(a);
    free(rv.lastpix);
    free(rv.black);
}

/* CLK records (line flag b7, the _pll images) are records, not malformed; the acap_diag trailer (byte 5
 * b6) is stripped and handed to on_diag */
static unsigned dg_calls, dg_len;
static uint8_t dg_tr[MARVIN_ACAP_DIAG_TRAILER];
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
    marvin_acap_config_t c;
    marvin_acap_config_pal(&c);
    c.raw_pairs = 432;
    c.on_diag = on_diag_t;
    marvin_acap_t *a = marvin_acap_new(&c);
    static uint8_t buf[2048];
    memset(buf, 0, sizeof buf);
    buf[1] = 0xff;
    buf[2] = 0x07;                                              /* line unknown */
    buf[6] = MARVIN_ACAP_LINE_CLK;
    acap_inline(a, buf, 7);                       /* BT.656 stub after an LLC restart */
    buf[0] = MARVIN_ACAP_H_RAW | MARVIN_ACAP_H_PAYLOAD;
    buf[1] = buf[2] = 0;
    acap_inline(a, buf, 7 + 864);                 /* raw record with CLK */
    const marvin_acap_stats_t *s = marvin_acap_stats(a);
    CHECKEQ(s->malformed, 0, "clk: CLK records are not malformed");
    CHECKEQ(s->clk_records, 2, "clk: counted");
    CHECKEQ(s->raw_line_flag[7], 1, "clk: raw flag counted");
    CHECKEQ(s->stubs, 1, "clk: the BT.656 stub taken");
    /* a stub with one sample and a diag trailer */
    memset(buf, 0, sizeof buf);
    buf[1] = 0xff;
    buf[2] = 0x07;
    buf[3] = 3;                                                 /* first sample index 3 */
    buf[5] = MARVIN_ACAP_5_DIAG | 1;
    buf[7] = 0x11;
    for (unsigned i = 0; i < MARVIN_ACAP_DIAG_TRAILER; i++)
        buf[11 + i] = (uint8_t)(0xa0 + i);
    acap_inline(a, buf, 7 + 4 + MARVIN_ACAP_DIAG_TRAILER);
    CHECKEQ(s->malformed, 0, "diag: record accepted");
    CHECKEQ(s->diag_records, 1, "diag: counted");
    CHECKEQ(dg_calls, 1, "diag: on_diag called");
    CHECKEQ(dg_len, 7, "diag: record length without the trailer");
    CHECKEQ(dg_tr[0], 0xa0, "diag: trailer first byte");
    CHECKEQ(dg_tr[11], 0xab, "diag: trailer last byte");
    CHECKEQ(s->audio_received, 1, "diag: the sample taken, not the trailer");
    marvin_acap_free(a);
}

/* acap_diag has no line coder: with its trailer a line comes as its line_len bytes; every other length, and
 * any uncoded line without the trailer, is refused */
static unsigned dl_frames, dl_good;
static uint8_t dl_px[4];
static void dl_on_frame(void *user, uint64_t slot, const uint8_t *frame, unsigned line_len, unsigned h, unsigned flags,
                        const marvin_acap_frame_info_t *info)
{
    (void)user;
    (void)slot;
    (void)line_len;
    (void)h;
    dl_frames++;
    if (!(flags & (MARVIN_ACAP_FRAME_REPEATED | MARVIN_ACAP_FRAME_BLACK)) && info && info->rows_missing == 575) {
        dl_good++;
        memcpy(dl_px, frame, 4);
    }
}

static void test_diag_uncoded(void)
{
    marvin_acap_config_t c;
    marvin_acap_config_pal(&c);
    c.on_diag = on_diag_t;
    c.on_frame = dl_on_frame;
    c.max_bad_rows = 1u << 20;
    marvin_acap_t *a = marvin_acap_new(&c);
    static uint8_t b[MARVIN_ACAP_HEADER + 1440 + MARVIN_ACAP_DIAG_TRAILER + 1];
    static const int16_t pcm[2 * 1920];
    const marvin_acap_stats_t *s = marvin_acap_stats(a);
    dg_calls = 0;
    b[0] = MARVIN_ACAP_H_V | MARVIN_ACAP_H_FSTART;              /* F = 0, line 0: a frame starts */
    b[5] = MARVIN_ACAP_5_DIAG;
    marvin_acap_on_record(a, b, MARVIN_ACAP_HEADER + MARVIN_ACAP_DIAG_TRAILER, 0);
    b[0] = MARVIN_ACAP_H_PAYLOAD;
    b[1] = 22;                                                  /* the first active line */
    for (unsigned i = 0; i < 1440; i++)
        b[MARVIN_ACAP_HEADER + i] = (uint8_t)(i * 7 + 1);
    b[MARVIN_ACAP_HEADER + 1440] = 0xc3;
    marvin_acap_on_record(a, b, MARVIN_ACAP_HEADER + 1440 + MARVIN_ACAP_DIAG_TRAILER, 3);
    CHECKEQ(s->malformed, 0, "diag: an uncoded line of line_len bytes");
    CHECKEQ(dg_calls, 2, "diag: on_diag for every record");
    CHECKEQ(dg_len, MARVIN_ACAP_HEADER + 1440, "diag: the line without its trailer");
    CHECKEQ(dg_tr[0], 0xc3, "diag: the trailer");
    CHECKEQ(s->lines_ok, 1, "diag: the line taken");
    CHECKEQ(s->lines_coded + s->lines_badcode, 0, "diag: not coded");
    marvin_acap_on_record(a, b, MARVIN_ACAP_HEADER + 1439 + MARVIN_ACAP_DIAG_TRAILER, 6);
    marvin_acap_on_record(a, b, MARVIN_ACAP_HEADER + 1441 + MARVIN_ACAP_DIAG_TRAILER, 6);
    b[5] = 0;
    marvin_acap_on_record(a, b, MARVIN_ACAP_HEADER + 1440, 6);
    CHECKEQ(s->malformed, 3, "diag: another length, or no trailer: refused");
    CHECKEQ(dg_calls, 2, "diag: ... before on_diag");
    /* the picture has it: row 0 of slot 0 */
    b[0] = MARVIN_ACAP_H_V;
    b[1] = 23;
    b[5] = MARVIN_ACAP_5_DIAG;
    for (uint64_t k = 0; k < 4; k++) {
        marvin_acap_on_audio(a, k * 1920, pcm, 1920);
        marvin_acap_on_record(a, b, MARVIN_ACAP_HEADER + MARVIN_ACAP_DIAG_TRAILER, (k + 1) * 1920);
    }
    CHECK(dl_frames > 0 && dl_good == 1 && dl_px[0] == 1 && dl_px[1] == 8, "diag: the line's bytes in the frame");
    marvin_acap_free(a);
}

static void test_garbage(void)
{
    marvin_acap_config_t c;
    marvin_acap_config_pal(&c);
    c.max_audio_gap = 64;
    recv_t rv;
    memset(&rv, 0, sizeof(rv));
    rv.cfg = &c;
    rv.r = &PAL;
    c.on_frame = on_frame;
    c.user = &rv;
    marvin_acap_t *a = marvin_acap_new(&c);
    static uint8_t buf[4096];
    memset(buf, 0, sizeof(buf));
    acap_inline(a, buf, 6);                       /* short */
    buf[5] = 0x80;
    acap_inline(a, buf, 7);                       /* reserved bit in byte 5 */
    buf[5] = 0x40;
    acap_inline(a, buf, 7 + 11);                  /* diag trailer (12 bytes) cut short */
    buf[5] = 0;
    buf[5] = 3;
    acap_inline(a, buf, 7 + 8);                   /* 3 samples, 2 there */
    buf[5] = 0;
    buf[0] = MARVIN_ACAP_H_PAYLOAD;
    acap_inline(a, buf, 7 + 1000);                /* wrong line_len */
    buf[0] = MARVIN_ACAP_H_PAYLOAD | MARVIN_ACAP_H_SYNTH;
    acap_inline(a, buf, 7 + 1440);                /* video on a synthetic line */
    buf[0] = 0;
    acap_inline(a, buf, 7 + 4);                   /* stub with stray bytes */
    buf[0] = MARVIN_ACAP_H_RAW | MARVIN_ACAP_H_PAYLOAD;
    acap_inline(a, buf, 7 + 100);                 /* raw, not raw_pairs */
    buf[0] = MARVIN_ACAP_H_RAW;
    const marvin_acap_stats_t *s = marvin_acap_stats(a);
    CHECKEQ(s->malformed, 8, "garbage: crafted malformed so far");
    acap_inline(a, buf, 7);                                    /* raw without payload: valid (video off) */
    buf[0] = MARVIN_ACAP_H_RAW | MARVIN_ACAP_H_VDROP;
    buf[1] = 1;
    acap_inline(a, buf, 7);                                    /* ... and cut by a full FIFO */
    CHECK(s->malformed == 8 && s->raw_records == 2 && s->raw_empty == 1 && s->raw_vdrop == 1 && s->raw_lost == 0,
          "garbage: raw records without payload are records");
    buf[0] = MARVIN_ACAP_H_RAW;
    acap_inline(a, NULL, 0);
    acap_inline(a, buf, 7 + 3);                                /* raw without payload, stray bytes */
    buf[0] = MARVIN_ACAP_H_RAW | MARVIN_ACAP_H_CODED;
    acap_inline(a, buf, 7);                                    /* coded without payload */
    buf[0] = MARVIN_ACAP_H_PAYLOAD;
    buf[5] = MARVIN_ACAP_5_CODED;
    acap_inline(a, buf, 7);                                    /* a coded line of no bytes */
    buf[0] = 0;
    acap_inline(a, buf, 7);                                    /* coded, no payload */
    buf[0] = MARVIN_ACAP_H_RAW | MARVIN_ACAP_H_PAYLOAD;
    acap_inline(a, buf, 7 + 864);                              /* a raw record is not coder A's */
    buf[0] = MARVIN_ACAP_H_PAYLOAD | MARVIN_ACAP_H_VDROP;
    buf[5] = 0;
    acap_inline(a, buf, 7 + 1440);                             /* cut, but with video */
    buf[0] = MARVIN_ACAP_H_PAYLOAD;
    marvin_acap_on_record(a, buf, 7 + 1440, 0);                /* video that is not coded */
    CHECKEQ(s->malformed, 16, "garbage: crafted malformed");
    CHECKEQ(s->clk_records, 0, "garbage: no CLK record");
    CHECKEQ(s->audio_samples, 0, "garbage: no audio from malformed records");
    for (unsigned i = 0; i < 100000; i++) {
        unsigned len = rnd() % 8 ? rnd() % 40 : rnd() % 2100;
        for (unsigned j = 0; j < len; j++)
            buf[j] = (uint8_t)rnd();
        if (len > 7 && rnd() % 2) {
            buf[5] &= 0x07;
            buf[6] &= 0x7f;
            unsigned n = buf[5] & 7;
            unsigned r = rnd() % 3;
            buf[0] = (uint8_t)((buf[0] & ~(MARVIN_ACAP_H_PAYLOAD | MARVIN_ACAP_H_RAW)) |
                               (r == 0 ? MARVIN_ACAP_H_PAYLOAD : r == 1 ? MARVIN_ACAP_H_RAW | MARVIN_ACAP_H_PAYLOAD : 0));
            if (r == 0)
                buf[0] &= (uint8_t)~(MARVIN_ACAP_H_SYNTH | MARVIN_ACAP_H_VDROP);
            len = 7 + 4 * n + (r == 0 ? 1440 : r == 1 ? 864 : 0);
        }
        acap_inline(a, buf, len);
        if (i % 1000 == 0)
            marvin_acap_poll(a);
    }
    marvin_acap_flush(a);
    CHECK(s->malformed > 1000, "garbage: random malformed counted");
    CHECK(s->lines_ok + s->lines_flagged > 1000, "garbage: plausible records parsed");
    CHECKEQ(rv.bad_order, 0, "garbage: slots in order");
    printf("  garbage: records %llu, malformed %llu, lines %llu, slots %llu, audio jumps %llu\n",
           (unsigned long long)s->records, (unsigned long long)s->malformed,
           (unsigned long long)(s->lines_ok + s->lines_flagged), (unsigned long long)s->slots,
           (unsigned long long)s->audio_jumps);
    marvin_acap_free(a);
    free(rv.lastpix);
    free(rv.black);

    marvin_acap_config_pal(&c);
    c.field_lines[1] = 280;
    CHECK(marvin_acap_new(&c) == NULL, "geometry: unequal fields refused");
    marvin_acap_config_pal(&c);
    c.line_len = 0;
    CHECK(marvin_acap_new(&c) == NULL, "geometry: line_len 0 refused");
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
    r->coded += (flags & MARVIN_ACAP_RAW_CODED) != 0;
    if (flags & MARVIN_ACAP_RAW_BADCODE) {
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
static void feed_coded(marvin_acap_t *a, const marvin_acap_code_cfg_t *c, const uint8_t *raw, unsigned plen,
                       const uint8_t *prev0, unsigned k, unsigned dec, int corrupt)
{
    static uint8_t rec[4 * MARVIN_CODEC_MAX_N];
    size_t len = 0;
    int rc = marvin_acap_code_raw(c, raw, plen, prev0, rec + 7, sizeof rec - 7, &len);
    CHECKEQ(rc, 0, "coded: reference encoder");
    rec[0] = (uint8_t)(MARVIN_ACAP_H_RAW | MARVIN_ACAP_H_PAYLOAD | MARVIN_ACAP_H_CODED | (dec ? 1 : 0));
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
    acap_inline(a, rec, (unsigned)(7 + len + 8));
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
    return MARVIN_ACAP_LANESET_HDR + (bits + 7) / 8;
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
        marvin_acap_config_t cfg;
        marvin_acap_config_pal(&cfg);
        cfg.on_raw = coded_on_raw;
        cfg.user = &r;
        cfg.raw_pairs = R;
        marvin_acap_t *a = marvin_acap_new(&cfg);
        unsigned long long total = 0, model_bad = 0;
        uint32_t h = 2166136261u;
        for (unsigned k = 0; k < src[v].nrec; k++) {
            /* the FPGA (one lane): pred 1 (MED) where the L samples before the record were coded without
             * a gap and not in the first records after every 64th, else 0 (LEFT); lane 1 none */
            marvin_acap_code_cfg_t c = {src[v].level == 3 ? 1u : 0u, MARVIN_ACAP_LANE_NONE, 1, 0, 0, 0};
            if (k < L / R || k % 64 < L / R)
                c.pred0 = 0;
            const uint8_t *x = src[v].d + (size_t)k * R, *prev0 = c.pred0 ? x - L : NULL;
            uint8_t out[MARVIN_ACAP_LANESET_HDR + R + 64];
            size_t len = 0;
            CHECKEQ(marvin_acap_code_raw(&c, x, R, prev0, out, sizeof out, &len), 0, src[v].name);
            if (len != model_len_one_lane(x, R, prev0))
                model_bad++;
            CHECKEQ(out[0], c.pred0 | MARVIN_ACAP_LANE_NONE << 4, "one lane: lane-set byte 0");
            CHECKEQ(out[2] | out[3] << 8, R | 3u << 13, "one lane: n, version 3, no swap");
            for (size_t i = 0; i < len; i++)
                h = (h ^ out[i]) * 16777619u;
            total += len;
            feed_coded(a, &c, x, R, prev0, k, 1, 0);
        }
        const marvin_acap_stats_t *s = marvin_acap_stats(a);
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
        marvin_acap_free(a);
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
        marvin_acap_config_t cfg;
        marvin_acap_config_pal(&cfg);
        cfg.on_raw = coded_on_raw;
        cfg.user = &r;
        cfg.raw_pairs = R;
        marvin_acap_t *a = marvin_acap_new(&cfg);
        unsigned lost = variant == 5 ? 40 : ~0u;
        for (unsigned k = 0; k < NREC; k++) {
            marvin_acap_code_cfg_t c = {variant == 2 || variant == 3 ? 0u : 1u, dec ? MARVIN_ACAP_LANE_NONE : 4u, 1, 0,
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
        const marvin_acap_stats_t *s = marvin_acap_stats(a);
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
        marvin_acap_free(a);
    }

    /* incompressible: every block raw, the bound holds, chunks used for both lanes */
    {
        uint8_t b[2 * R], out[4 * R], back[2 * R];
        for (unsigned i = 0; i < 2 * R; i++)
            b[i] = (uint8_t)rnd();
        marvin_acap_code_cfg_t c = {0, 5, 1, 0, 0, 0};
        size_t len;
        CHECKEQ(marvin_acap_code_raw(&c, b, 2 * R, NULL, out, sizeof out, &len), 0, "noise");
        CHECK(len == MARVIN_ACAP_LANESET_HDR + marvin_codec_ilv_bound(2, R, 1), "noise: every block raw, the bound");
        unsigned got;
        CHECKEQ(marvin_acap_decode_raw(out, (unsigned)len, NULL, 0, back, sizeof back, &got), 0, "noise: decode");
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
        marvin_acap_config_t cfg;
        marvin_acap_config_pal(&cfg);
        cfg.on_raw = coded_on_raw;
        cfg.user = &r;
        marvin_acap_t *a = marvin_acap_new(&cfg);
        for (unsigned t = 0; t < 4000; t++) {
            marvin_acap_code_cfg_t c = {0, 4, 1, 0, 0, 0};
            feed_coded(a, &c, sv + (size_t)(t % 8) * 2 * R, 2 * R, NULL, t % 8, 0, 1);
        }
        const marvin_acap_stats_t *s = marvin_acap_stats(a);
        CHECK(s->raw_badcode + s->malformed > 1000, "corrupt coded: most flagged");
        printf("  corrupt coded records: 4000 fed, %llu malformed, %llu not decodable, %llu decoded "
               "(silently wrong is possible: the packets carry a CRC)\n",
               (unsigned long long)s->malformed, (unsigned long long)s->raw_badcode,
               (unsigned long long)(r.n - r.bad));
        marvin_acap_free(a);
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
    r->swapped += (flags & MARVIN_ACAP_RAW_SWAPPED) != 0;
    r->unknown += (flags & MARVIN_ACAP_RAW_PHASE_UNKNOWN) != 0;
    if (r->yfirst_check && !(flags & MARVIN_ACAP_RAW_PHASE_UNKNOWN)) {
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
static void feed_raw(marvin_acap_t *a, const uint8_t *pairs, unsigned n, unsigned k)
{
    static uint8_t rec[7 + 2 * 1024 + 8];
    rec[0] = MARVIN_ACAP_H_RAW | MARVIN_ACAP_H_PAYLOAD;
    rec[1] = (uint8_t)k;
    rec[2] = (uint8_t)(k >> 8);
    rec[3] = rec[4] = 0;
    rec[5] = 0;
    rec[6] = 0;
    memcpy(rec + 7, pairs, 2 * n);
    acap_inline(a, rec, 7 + 2 * n);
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
        marvin_acap_config_t cfg;
        marvin_acap_config_pal(&cfg);
        cfg.on_raw = phase_on_raw;
        cfg.user = &r;
        marvin_acap_t *a = marvin_acap_new(&cfg);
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
            if (first_known < 0 && marvin_acap_raw_phase(a) >= 0)
                first_known = (int)k;
        }
        const marvin_acap_stats_t *s = marvin_acap_stats(a);
        char what[48];
        snprintf(what, sizeof what, "phase variant %d", v);
        int ph = marvin_acap_raw_phase(a);
        /* a flip (v 4) shows only at the end of the line that has it: up to 2 records before */
        CHECK(r.bad <= (v == 4 ? 2u : 0u), what);
        switch (v) {
        case 0: CHECKEQ(ph, 0, what); CHECKEQ(first_known, 7, what); CHECKEQ(r.swapped, 0, what); break;
        case 1: CHECKEQ(ph, 1, what); CHECKEQ(r.swapped, NREC - 7, what); break;
        case 2: CHECKEQ(ph, 1, what); CHECKEQ(first_known, 47, what); break;
        case 3: CHECKEQ(ph, -1, what); CHECKEQ(r.unknown, NREC, what); break;
        default: CHECKEQ(ph, 1, what); CHECKEQ(s->raw_phase_changes, 2, what); break;
        }
        CHECKEQ(marvin_acap_coder_reg(3, 0, ph), ph == 1 ? 0x0b : 0x03, what);
        printf("  %s: phase %d, known from record %d, swapped %llu, unknown %llu, changes %llu\n", what, ph,
               first_known, (unsigned long long)r.swapped, (unsigned long long)r.unknown,
               (unsigned long long)s->raw_phase_changes);
        marvin_acap_free(a);
    }
}

/* ---- start edge: a gap in the lead-in restarts it; the first record's index is capped ---- */

/* one BT.656 stub record (no payload) of field f, line li, with n samples from index idx */
static void feed_stub(marvin_acap_t *a, unsigned f, unsigned li, unsigned fstart, unsigned idx, unsigned n)
{
    uint8_t rec[7 + 4 * 7];
    rec[0] = (uint8_t)((f & 1) | MARVIN_ACAP_H_V | (fstart ? MARVIN_ACAP_H_FSTART : 0));
    rec[1] = (uint8_t)li;
    rec[2] = (uint8_t)(li >> 8);
    rec[3] = (uint8_t)idx;
    rec[4] = (uint8_t)(idx >> 8);
    rec[5] = (uint8_t)n;
    rec[6] = 0;
    memset(rec + 7, 0x11, 4 * n);
    acap_inline(a, rec, 7 + 4 * n);
}

static void test_lead_in(void)
{
    marvin_acap_config_t cfg;
    /* a stall of 3 slots (5,760 samples) early in the lead-in: the lead-in restarts after it and the
     * frame start that follows still aligns the grid (it used to give up: slot 0 = the stream start) */
    for (int gap = 0; gap <= 1; gap++) {
        marvin_acap_config_pal(&cfg);
        marvin_acap_t *a = marvin_acap_new(&cfg);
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
        const marvin_acap_stats_t *st = marvin_acap_stats(a);
        CHECKEQ(st->aligned, 1, gap ? "lead-in: aligned after a 3-slot gap" : "lead-in: aligned");
        CHECKEQ(st->slot0_sample, pos, "lead-in: slot 0 at the frame start");
        CHECKEQ(st->audio_start_fill, 3, "lead-in: start fill");
        CHECKEQ(st->lead_restarts, (uint64_t)gap, "lead-in: restarted once after the gap");
        CHECKEQ(st->audio_jumps, 0, "lead-in: no jumps");
        marvin_acap_free(a);
    }
    /* no frame start: the lead-in gives up after 2 slots of samples since its last restart */
    marvin_acap_config_pal(&cfg);
    {
        marvin_acap_t *a = marvin_acap_new(&cfg);
        unsigned idx = 0;
        for (unsigned k = 0; k < 1500 && marvin_acap_stats(a)->slot0_sample == 0 && !marvin_acap_stats(a)->audio_samples; k++, idx += 3)
            feed_stub(a, 0, 100 + k % 200, 0, idx, 3);
        const marvin_acap_stats_t *st = marvin_acap_stats(a);
        CHECK(!st->aligned && st->audio_samples >= 2 * 1921 && st->audio_samples < 2 * 1921 + 4,
              "lead-in: gives up after 2 slots without a frame start");
        marvin_acap_free(a);
    }
    /* gaps over and over (every 100 records): bounded, gives up at 16 x 2 slots in all */
    {
        marvin_acap_t *a = marvin_acap_new(&cfg);
        unsigned idx = 0, k = 0;
        for (; k < 20000 && !marvin_acap_stats(a)->audio_samples; k++, idx += 3) {
            if (k && k % 100 == 0)
                idx += 1000;
            feed_stub(a, 0, 100 + k % 200, 0, idx & 0xffff, 3);
        }
        const marvin_acap_stats_t *st = marvin_acap_stats(a);
        CHECK(!st->aligned && st->lead_restarts > 10 && st->audio_samples >= 16 * 2 * 1921 &&
              st->audio_samples < 16 * 2 * 1921 + 1100, "lead-in: repeated gaps: bounded");
        marvin_acap_free(a);
    }
    /* the first record's index: up to one slot is the start offset (silence); more is a jump, not
     * 65,535 samples of silence */
    for (unsigned first = 1920; first <= 1921; first++) {
        marvin_acap_config_pal(&cfg);
        cfg.align = 0;
        marvin_acap_t *a = marvin_acap_new(&cfg);
        feed_stub(a, 0, 100, 0, first, 3);
        feed_stub(a, 0, 101, 0, first + 3, 3);
        const marvin_acap_stats_t *st = marvin_acap_stats(a);
        if (first == 1920) {
            CHECK(st->audio_start_fill == 1920 && st->audio_jumps == 0 && st->audio_samples == 1926,
                  "first index of one slot: filled");
        } else {
            CHECK(st->audio_start_fill == 0 && st->audio_jumps == 1 && st->audio_samples == 6,
                  "first index beyond one slot: a jump, not filled");
        }
        marvin_acap_free(a);
    }
    {
        marvin_acap_config_pal(&cfg);
        cfg.align = 0;
        marvin_acap_t *a = marvin_acap_new(&cfg);
        feed_stub(a, 0, 100, 0, 65000, 3);
        const marvin_acap_stats_t *st = marvin_acap_stats(a);
        CHECK(st->audio_start_fill == 0 && st->audio_jumps == 1 && st->audio_samples == 3, "first index 65000: a jump");
        marvin_acap_free(a);
    }
}

/* ------------------------------------------------------------------ vertical sync (b1, 2026-12-19) */

/* A field-level model of the SAA7113 on a bad tape, record by record straight into marvin_acap (no
 * packets): physical fields alternate (PAL F0 313 lines with active 22..309, F1 312 with 23..310;
 * NTSC 262 / 263 lines; V = 0 as the chip has it, saa7113_vwin.h), each active line carries (source field, line) in its payload. Per field:
 * the decoder's F may stop toggling (no field start; its line number runs on, saturating at 0x7fe,
 * then 0x7ff), the field may have another length (an unlocked decoder), or no V blanking at all. */
typedef struct {
    marvin_acap_config_t c;
    marvin_acap_t *a;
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
                        unsigned flags, const marvin_acap_frame_info_t *info)
{
    vs_t *v = user;
    (void)slot;
    v->nslots++;
    if (flags & MARVIN_ACAP_FRAME_UNLOCKED)
        v->unlocked++;
    if (flags & MARVIN_ACAP_FRAME_NOVIDEO)
        v->novideo++;
    if (flags & MARVIN_ACAP_FRAME_BLACK) {
        v->black++;
        return;
    }
    if (flags & MARVIN_ACAP_FRAME_REPEATED) {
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
        unsigned late = par < v->c.first_f ? 2 : 0;   /* this field is the frame's second */
        if (m < 0)
            m = (int64_t)((fld - par - late) >> 1);
        if (fld != 2 * (uint32_t)m + par + late || ln != r / 2)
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
        marvin_acap_config_ntsc(&v->c);
    else
        marvin_acap_config_pal(&v->c);
    v->c.on_frame = vs_on_frame;
    v->c.user = v;
    v->c.max_bad_rows = 1u << 20;   /* every frame comes through: the counts say what it was */
    v->a = marvin_acap_new(&v->c);
    v->li = 0x7ff;
    v->last_src = v->first_src = -1;
}

/* one line record: V, F, FSTART, payload (source field, line) or a stub */
static void vs_line(vs_t *v, unsigned F, int V, int fstart, int payload, uint32_t fld, unsigned ln)
{
    static uint8_t rec[7 + 2048 + 28];
    const marvin_acap_config_t *c = &v->c;
    uint64_t pairs = v->pairs + c->pairs_per_line;
    uint64_t s_end = pairs * c->pps_den / c->pps_num;
    unsigned n = (unsigned)(s_end - v->samples);
    unsigned w = (v->li & 0x7ff) | (v->fc & 31) << 11;
    rec[0] = (uint8_t)((F & 1) | (V ? MARVIN_ACAP_H_V : 0) | (fstart ? MARVIN_ACAP_H_FSTART : 0) |
                       (payload ? MARVIN_ACAP_H_PAYLOAD : 0));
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
    acap_inline(v->a, rec, len);
    v->pairs = pairs;
    v->samples = s_end;
}

enum { VS_STUCK = 1, VS_NOV = 2 };

/* physical field k: its parity alternates; total lines (0 = nominal); flags: F stuck (no field
 * start, the decoder's F and line number run on), no V blanking (every line active) */
static void vs_field(vs_t *v, uint32_t k, unsigned total, unsigned flags)
{
    const marvin_acap_config_t *c = &v->c;
    unsigned p = k & 1;
    if (!total)
        total = c->field_total[p];
    unsigned first = c->field_first[p], lines = c->field_lines[p];
    const saa_vwin_t vwin = saa_vwin(c->pairs_per_line == 858);
    int stuck = (flags & VS_STUCK) && v->started;
    if (!stuck) {
        if (v->started)
            v->fc++;
        v->hwF = p;
        v->li = 0;
        v->started = 1;
    }
    for (unsigned j = 0; j < total; j++) {
        int act = (flags & VS_NOV) || saa_vwin_active(&vwin, p, j);
        unsigned ln = j >= first && j < first + lines ? j - first : 0xffff;   /* 0xffff: no row of the frame */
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
    const marvin_acap_stats_t *s = marvin_acap_stats(v->a);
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
    marvin_acap_flush(v.a);
    snprintf(m, sizeof m, "vsync %s, F stuck for %u fields", ntsc ? "NTSC" : "PAL", stuck);
    vs_report(m, &v);
    const marvin_acap_stats_t *s = marvin_acap_stats(v.a);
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
    marvin_acap_free(v.a);
}

/* no V blanking and no field start for a while: the field is dead after dead_lines, its slots no
 * video; nothing grows; then fields come back */
/* The field order (first_f): each frame pairs the fields so that the top or the bottom one is the
 * earlier. */
static void test_field_order(void)
{
    for (int ntsc = 0; ntsc < 2; ntsc++)
        for (unsigned bff = 0; bff < 2; bff++) {
            vs_t v;
            vs_init(&v, ntsc);
            marvin_acap_free(v.a);
            v.c.first_f = v.c.top_f ^ bff;
            v.a = marvin_acap_new(&v.c);
            for (uint32_t k = 0; k < 12; k++)
                vs_field(&v, k, 0, 0);
            CHECK(v.good >= 4, "field order: frames come out");
            CHECK(v.mixed == 0 && v.wrong_order == 0, "field order: the pairing asked for");
            marvin_acap_free(v.a);
        }
}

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
    marvin_acap_flush(v.a);
    vs_report("vsync: no V blanking for 10 fields", &v);
    const marvin_acap_stats_t *s = marvin_acap_stats(v.a);
    CHECKEQ(s->fields_dead, 1, "dead: one dead field");
    CHECK(s->lines_dead > 2000, "dead: its lines not placed");
    CHECK(v.novideo >= 3 && v.novideo <= 6, "dead: its slots no video");
    CHECKEQ(v.mixed + v.wrong_order, 0, "dead: nothing misplaced");
    if (!(vs_seen(&v, 8) && vs_seen(&v, 16) && vs_seen(&v, 27))) {
        for (int f = 0; f < 30; f++) printf("%d", vs_seen(&v, f));
        printf("\n");
    }
    CHECK(vs_seen(&v, 8) && vs_seen(&v, 16) && vs_seen(&v, 27), "dead: frames before and after it");
    marvin_acap_free(v.a);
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
    const marvin_acap_stats_t *s = marvin_acap_stats(v.a);
    CHECKEQ(s->unlocks, 0, "unlock: two odd periods stay locked");
    for (; k < 66; k++)
        vs_field(&v, k, 321, 0);
    for (; k < 69; k++)
        vs_field(&v, k, 342, 0);
    CHECKEQ(s->unlocked, 1, "unlock: unlocked now");
    for (; k < 120; k++)
        vs_field(&v, k, 0, 0);
    marvin_acap_flush(v.a);
    vs_report("vsync: unlocked for 9 fields", &v);
    CHECKEQ(s->unlocks, 1, "unlock: once");
    CHECKEQ(s->unlocked, 0, "unlock: locked again");
    CHECK(v.unlocked >= 4 && v.unlocked <= 7, "unlock: its slots (4.5 frames, +-)");
    CHECKEQ(s->fields_unlocked, 9, "unlock: its fields, not the two that relocked");
    CHECK(vs_seen(&v, 12) && vs_seen(&v, 25) && vs_seen(&v, 50) && vs_seen(&v, 58), "unlock: locked frames");
    marvin_acap_free(v.a);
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
    marvin_acap_flush(v.a);
    vs_report("vsync: a 2180-line field", &v);
    const marvin_acap_stats_t *s = marvin_acap_stats(v.a);
    CHECKEQ(s->fields_vcut, 7, "long: cut at each V blanking");
    CHECKEQ(s->unlocks, 1, "long: snow periods: unlocked");
    CHECKEQ(s->fields_dead, 0, "long: never dead (valid cuts)");
    CHECK(vs_seen(&v, 5) && vs_seen(&v, 27), "long: frames around it");
    marvin_acap_free(v.a);
}

int main(void)
{
    test_clean("clean PAL", 0, 8);
    test_clean("clean NTSC", 1, 8);
    test_loss("heavy loss + burst", 3000, 1500, 400);
    test_record_drops(0);
    test_record_drops(1);
    test_audio_conceal();
    test_sync_loss_repeat();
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
    test_clk_diag();
    test_diag_uncoded();
    test_lead_in();
    test_vsync_stuck(0, 30, 2);
    test_vsync_stuck(0, 30, 8);     /* 2500 lines: the FPGA's line number saturates */
    test_vsync_stuck(1, 30, 9);
    test_field_order();
    test_vsync_dead();
    test_vsync_unlock();
    test_vsync_long();

    if (g_failures) {
        printf("test_marvin_acap: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_marvin_acap: all passed\n");
    return 0;
}
