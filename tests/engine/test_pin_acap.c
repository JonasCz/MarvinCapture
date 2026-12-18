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
 * docs/handoff/acap-image.md sections 1-2): a BT.656 raster (PAL 625 x 864 pairs or NTSC 525 x 858)
 * with the image's test pattern, one record per line period (video lines with payload, VBI stubs,
 * VDROP stubs, synthetic lines during sync loss with RESYNC after), each carrying the samples whose
 * LLC pair (floor(k * 281.25) + phase) falls in its period; or raw records every raw_pairs pairs.
 * Cut into 512-byte packets (records spanning packets, 1 ms padding, drop counts) and fed through
 * pin_fpkt into pin_acap, with lost packets, whole-record drops, flagged lines and video gaps.
 *
 * With a path argument: reads a packet file as the HDL simulation writes it ("P <ep 2|6> <cycle>
 * <1024 hex digits>" per line, "N" = new stream session) and prints what pin_acap reconstructs.
 * Options before the path: --ntsc, --line-len N, --max-bad N, --raw-pairs N. */

#include "pin_acap.h"
#include "pin_fpkt.h"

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
    buf[5] = 0x40;
    pin_acap_on_record(a, 3, 1, buf, 7);                       /* reserved bits in byte 5 */
    buf[5] = 0;
    buf[6] = 0x80;
    pin_acap_on_record(a, 3, 1, buf, 7);                       /* line flags b7 */
    buf[6] = 0;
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

/* ------------------------------------------------------------------ packet file mode */

typedef struct {
    pin_acap_config_t cfg;
    const raster_t *r;
    unsigned frames_pattern, frames_checked;
    uint64_t audio_zero;
    pin_acap_t *a;
} file_recv_t;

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
    printf("  raw records %llu bytes %llu decimated %llu gaps %llu lost %llu\n", U(s->raw_records),
           U(s->raw_bytes), U(s->raw_decimated), U(s->raw_gaps), U(s->raw_lost));
}

/* Reads a packet file; returns the number of parse errors. good_slots (may be NULL) receives the
 * last session's good slots. */
static unsigned run_packets_file(FILE *fp, const pin_acap_config_t *base, const raster_t *r, int verbose,
                                 uint64_t *good_slots)
{
    static char line[4096];
    unsigned errors = 0, session = 0, lineno = 0;
    file_recv_t fr;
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
            fr.cfg.user = &fr;
            fr.a = pin_acap_new(&fr.cfg);
            if (!fr.a) {
                printf("bad geometry\n");
                return errors + 1;
            }
            pin_fpkt_config_t fc = { PIN_FPKT_DESIGN_ACAP, 2, 4096, 1000, pin_acap_on_record, fr.a };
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
    unsigned err = run_packets_file(fp, &c, &PAL, 0, &good);
    CHECKEQ(err, 0, "file mode: parse errors");
    CHECKEQ(good, 4, "file mode: good slots");
    fclose(fp);
    run_free(&t);
}

/* ------------------------------------------------------------------ main */

int main(int argc, char **argv)
{
    if (argc > 1) {
        pin_acap_config_t c;
        pin_acap_config_pal(&c);
        const raster_t *r = &PAL;
        int i = 1;
        for (; i < argc - 1; i++) {
            if (!strcmp(argv[i], "--ntsc")) {
                unsigned ll = c.line_len, mb = c.max_bad_rows, rp = c.raw_pairs;
                pin_acap_config_ntsc(&c);
                c.line_len = ll;
                c.max_bad_rows = mb;
                c.raw_pairs = rp;
                r = &NTSC;
            } else if (!strcmp(argv[i], "--line-len") && i + 1 < argc - 1) {
                c.line_len = (unsigned)atoi(argv[++i]);
            } else if (!strcmp(argv[i], "--max-bad") && i + 1 < argc - 1) {
                c.max_bad_rows = (unsigned)atoi(argv[++i]);
            } else if (!strcmp(argv[i], "--raw-pairs") && i + 1 < argc - 1) {
                c.raw_pairs = (unsigned)atoi(argv[++i]);
            } else {
                fprintf(stderr, "usage: %s [--ntsc] [--line-len N] [--max-bad N] [--raw-pairs N] packets.txt\n",
                        argv[0]);
                return 2;
            }
        }
        FILE *fp = fopen(argv[argc - 1], "r");
        if (!fp) {
            perror(argv[argc - 1]);
            return 2;
        }
        unsigned err = run_packets_file(fp, &c, r, 1, NULL);
        fclose(fp);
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
    test_video_off();
    test_raw(0);
    test_raw(1);
    test_counter_wrap();
    test_garbage();
    test_file_mode();

    if (g_failures) {
        printf("test_pin_acap: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_pin_acap: all passed\n");
    return 0;
}
