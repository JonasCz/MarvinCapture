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

/* pin_acap against a generator of the acap image's record stream (docs/handoff/acap-image.md):
 * a BT.656 raster (PAL 625 x 864 pairs or NTSC 525 x 858) with the image's test pattern, line
 * segments with trailer and drop byte, field starts with vt, audio blocks with stamps; cut into
 * 512-byte packets of streams 3 and 4 (records spanning packets, 1 ms padding, drop counts) and fed
 * through pin_fpkt into pin_acap, with lost packets, FPGA drops, flagged lines, missing field
 * starts and video gaps.
 *
 * With a path argument: reads a packet file as the HDL simulation writes it ("P <ep 2|6> <cycle>
 * <1024 hex digits>" per line, "N" = new stream session) and prints what pin_acap reconstructs.
 * Options before the path: --ntsc, --line-len N, --max-bad N. */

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

/* ------------------------------------------------------------------ generator */

#define MAXEV 16
typedef struct {
    unsigned frame, fline, flags;
} gline_ev_t;

typedef struct {
    unsigned type;
    uint8_t buf[PIN_FPKT_PAYLOAD];
    unsigned n;
    int boundary;
    uint32_t seq;
    unsigned dropped;
    int64_t since;
    uint64_t npk;
} gstream_t;

typedef struct {
    /* settings */
    raster_t r;
    pin_acap_config_t acfg;    /* geometry the image sends (window = active lines) */
    unsigned seg_len, audio_n;
    int64_t a0, v0;            /* vt of audio sample 0 / of the EAV of frame 0 line 1 */
    unsigned frames;           /* video frames sent: 0..frames-1 */
    uint64_t audio_blocks;
    unsigned off_from, off_to; /* video off for frames in [off_from, off_to) */
    unsigned loss_pcm[2];      /* packets lost per 100000: [0] video, [1] audio */
    int64_t loss_until;        /* no random loss after this vt */
    unsigned burst_from, burst_len; /* video packets lost in a row */
    gline_ev_t flag_ev[MAXEV];
    unsigned nflag;
    gline_ev_t drop_ev[MAXEV];
    unsigned ndrop;
    unsigned skip_field[MAXEV][2]; /* (frame, F) field starts not sent */
    unsigned nskip;
    uint64_t drop_block[MAXEV];
    unsigned ndrop_block;
    FILE *out;                 /* packets also written as "P ep cycle hex" */
    /* sinks */
    pin_fpkt_t *f;
    /* state */
    gstream_t s[2];            /* 0 video (3), 1 audio (4) */
    unsigned pending_line_drops;
    uint64_t packets_lost[2];
    uint64_t lines_dropped, blocks_dropped;
} gen_t;

static void gen_init(gen_t *g, const raster_t *r, const pin_acap_config_t *acfg)
{
    memset(g, 0, sizeof(*g));
    g->r = *r;
    g->acfg = *acfg;
    g->seg_len = 360;
    g->audio_n = 120;
    g->a0 = 1000;
    g->v0 = g->a0 + 28125;     /* frame k starts 100 samples into slot k */
    g->loss_until = INT64_MAX;
    g->s[0].type = PIN_FPKT_ST_VIDEO;
    g->s[1].type = PIN_FPKT_ST_AUDIO;
    for (int i = 0; i < 2; i++)
        g->s[i].boundary = -1;
}

static void gen_packet(gen_t *g, gstream_t *s, int64_t now)
{
    pin_fpkt_header_t h;
    memset(&h, 0, sizeof(h));
    h.stream = s->type;
    h.design = PIN_FPKT_DESIGN_ACAP;
    h.version = PIN_FPKT_VERSION;
    h.seq = s->seq++;
    h.offset = s->boundary < 0 ? PIN_FPKT_NO_BOUNDARY : (unsigned)s->boundary;
    h.dropped = s->dropped > 63 ? 63 : s->dropped;
    h.flags = (h.dropped ? PIN_FPKT_FLAG_DROPPED : 0) | (s->npk == 0 ? PIN_FPKT_FLAG_START : 0);
    s->dropped = 0;
    uint8_t pkt[PIN_FPKT_SIZE];
    pin_fpkt_build(pkt, &h, s->buf);
    unsigned si = s->type == PIN_FPKT_ST_AUDIO;
    unsigned ep = (unsigned)(s->npk & 1);
    int lost = 0;
    if (s->npk > 0 && now < g->loss_until && rnd() % 100000 < g->loss_pcm[si])
        lost = 1;
    if (!si && g->burst_len && s->npk >= g->burst_from && s->npk < (uint64_t)g->burst_from + g->burst_len)
        lost = 1;
    s->npk++;
    s->n = 0;
    s->boundary = -1;
    if (lost) {
        g->packets_lost[si]++;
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

static void gen_byte(gen_t *g, gstream_t *s, uint8_t b, int boundary, int64_t now)
{
    if (s->n == 0)
        s->since = now;
    if (boundary && s->boundary < 0)
        s->boundary = (int)s->n;
    s->buf[s->n++] = b;
    if (s->n == PIN_FPKT_PAYLOAD)
        gen_packet(g, s, now);
}

static void gen_record(gen_t *g, gstream_t *s, unsigned type, const uint8_t *p, unsigned len, int64_t now)
{
    gen_byte(g, s, (uint8_t)(type << 4 | len >> 8), 1, now);
    gen_byte(g, s, (uint8_t)len, 0, now);
    for (unsigned i = 0; i < len; i++)
        gen_byte(g, s, p[i], 0, now);
}

static void gen_pad(gen_t *g, gstream_t *s, int64_t now)
{
    while (s->n)
        gen_byte(g, s, 0, 1, now);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static int video_on(const gen_t *g, unsigned k)
{
    return k < g->frames && !(k >= g->off_from && k < g->off_to);
}

static void gen_line(gen_t *g, unsigned F, uint32_t fc, unsigned li, unsigned k, unsigned fl, int64_t now)
{
    for (unsigned i = 0; i < g->ndrop; i++)
        if (g->drop_ev[i].frame == k && g->drop_ev[i].fline == fl) {
            unsigned nseg = (g->acfg.line_len + g->seg_len - 1) / g->seg_len;
            g->pending_line_drops++;
            g->s[0].dropped += nseg;
            g->lines_dropped++;
            return;
        }
    unsigned flags = 0;
    for (unsigned i = 0; i < g->nflag; i++)
        if (g->flag_ev[i].frame == k && g->flag_ev[i].fline == fl)
            flags = g->flag_ev[i].flags;
    uint8_t data[2048];
    unsigned L = g->acfg.line_len;
    for (unsigned s = 0; s < L; s++)
        data[s] = pattern(k, fl, s);
    if (flags & (PIN_ACAP_LINE_SHORT | PIN_ACAP_LINE_TIMEOUT | PIN_ACAP_LINE_LOST | PIN_ACAP_LINE_NOEAV))
        memset(data + L / 2, 0, L - L / 2);
    unsigned nseg = (L + g->seg_len - 1) / g->seg_len;
    for (unsigned s = 0; s < nseg; s++) {
        uint8_t rec[4 + 2048 + 1];
        unsigned off = s * g->seg_len, dl = L - off < g->seg_len ? L - off : g->seg_len;
        int last = s == nseg - 1;
        rec[0] = (uint8_t)(F | (s == 0) << 2 | last << 3 | s << 4);
        unsigned w = li | (fc & 31) << 11;
        rec[1] = (uint8_t)w;
        rec[2] = (uint8_t)(w >> 8);
        rec[3] = s == 0 ? (uint8_t)(g->pending_line_drops > 255 ? 255 : g->pending_line_drops) : 0;
        memcpy(rec + 4, data + off, dl);
        if (last)
            rec[4 + dl] = (uint8_t)flags;
        gen_record(g, &g->s[0], PIN_ACAP_REC_LINE, rec, 4 + dl + last, now);
    }
    g->pending_line_drops = 0;
}

static void gen_audio_block(gen_t *g, uint64_t blk, int64_t now)
{
    for (unsigned i = 0; i < g->ndrop_block; i++)
        if (g->drop_block[i] == blk) {
            g->s[1].dropped++;
            g->blocks_dropped++;
            return;
        }
    uint8_t rec[12 + 4 * 255 + 2];
    uint64_t idx = blk * g->audio_n;
    int64_t vt = g->a0 + (int64_t)(idx * 1125 / 4);
    put32(rec, (uint32_t)idx);
    {   /* vt[15:0] in Gray code, bytes 6-7 zero, as the FPGA sends it */
        uint32_t v16 = (uint32_t)vt & 0xffff;
        put32(rec + 4, v16 ^ (v16 >> 1));
    }
    put32(rec + 8, (uint32_t)(vt * 20 / 9));
    for (unsigned i = 0; i < g->audio_n; i++) {
        int16_t l = sample_l(idx + i), r = sample_r(idx + i);
        rec[12 + 4 * i] = (uint8_t)l;
        rec[13 + 4 * i] = (uint8_t)((uint16_t)l >> 8);
        rec[14 + 4 * i] = (uint8_t)r;
        rec[15 + 4 * i] = (uint8_t)((uint16_t)r >> 8);
    }
    unsigned len = 12 + 4 * g->audio_n + 2;
    rec[len - 2] = 0;
    rec[len - 1] = 0;
    gen_record(g, &g->s[1], PIN_ACAP_REC_AUDIO, rec, len, now);
}

/* Runs the whole stream in vt order. */
static void gen_run(gen_t *g)
{
    const raster_t *r = &g->r;
    uint64_t gline = 0, blk = 0;
    uint64_t last_gline = (uint64_t)g->frames * r->total_lines;
    int have_field = 0;
    unsigned F = 0;
    uint32_t fc = 0;
    uint64_t field_start = 0;
    /* the line that ends at the next EAV */
    int prev_valid = 0;
    unsigned pF = 0, pli = 0, pk = 0, pfl = 0;
    uint32_t pfc = 0;
    int64_t now = 0;
    for (;;) {
        int64_t ta = blk < g->audio_blocks ? g->a0 + (int64_t)((blk + 1) * g->audio_n * 1125 / 4) : INT64_MAX;
        int64_t tv = gline <= last_gline ? g->v0 + (int64_t)gline * r->ppl : INT64_MAX;
        if (ta == INT64_MAX && tv == INT64_MAX)
            break;
        if (ta <= tv) {
            now = ta;
            gen_audio_block(g, blk++, now);
        } else {
            now = tv;
            unsigned k = (unsigned)(gline / r->total_lines), L = (unsigned)(gline % r->total_lines) + 1;
            /* the previous line ends here */
            if (prev_valid && video_on(g, pk)) {
                unsigned first = g->acfg.field_first[pF];
                if (pli >= first && pli < first + g->acfg.field_lines[pF])
                    gen_line(g, pF, pfc, pli, pk, pfl, now);
            }
            for (unsigned nf = 0; nf < 2; nf++)
                if (L == r->fchg[nf]) {
                    unsigned lines_prev = (unsigned)(gline - field_start);
                    if (have_field)
                        fc++;
                    F = nf;
                    field_start = gline;
                    int skip = !video_on(g, k);
                    for (unsigned i = 0; i < g->nskip; i++)
                        if (g->skip_field[i][0] == k && g->skip_field[i][1] == nf)
                            skip = 1;
                    if (!skip) {
                        uint8_t rec[13];
                        rec[0] = (uint8_t)(F | 1u << 1 | (!have_field) << 3);
                        rec[1] = (uint8_t)fc;
                        rec[2] = (uint8_t)(fc >> 8);
                        put32(rec + 3, (uint32_t)now);
                        rec[7] = (uint8_t)lines_prev;
                        rec[8] = (uint8_t)(lines_prev >> 8);
                        put32(rec + 9, (uint32_t)(now * 20 / 9));
                        gen_record(g, &g->s[0], PIN_ACAP_REC_FIELD, rec, 13, now);
                    }
                    have_field = 1;
                }
            prev_valid = have_field;
            pF = F;
            pfc = fc;
            pli = (unsigned)(gline - field_start);
            /* NTSC lines 1-3 belong to the previous frame's second field; they are never active */
            pk = k;
            pfl = L;
            gline++;
        }
        for (int i = 0; i < 2; i++)
            if (g->s[i].n && now - g->s[i].since >= 13500)
                gen_pad(g, &g->s[i], now);
    }
    for (int i = 0; i < 2; i++)
        gen_pad(g, &g->s[i], now);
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
    uint8_t *lastpix, *black;
    int have_last;
    int64_t last_src;
    unsigned bad_content, bad_order, flagged_rows_seen;
    uint64_t audio_n, audio_zero, audio_bad, audio_noncontig;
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
        if (rv->have_last || info)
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

/* frames of video, audio to cover `slots` whole slots (plus a part block) */
static void run_go(run_t *t, unsigned frames, unsigned slots)
{
    t->g.frames = frames;
    uint64_t samples = (uint64_t)slots * t->cfg.spf_num / t->cfg.spf_den + 50;
    t->g.audio_blocks = (samples + t->g.audio_n - 1) / t->g.audio_n;
    t->g.acfg = t->cfg;
    t->cfg.on_frame = on_frame;
    t->cfg.on_audio = on_audio;
    t->cfg.user = &t->rv;
    t->a = pin_acap_new(&t->cfg);
    pin_fpkt_config_t fc = { PIN_FPKT_DESIGN_ACAP, 2, 4096, 1000, pin_acap_on_record, t->a };
    t->f = pin_fpkt_new(&fc);
    t->g.f = t->f;
    gen_run(&t->g);
    pin_fpkt_flush(t->f);
    pin_acap_flush(t->a);
}

static uint64_t run_total_samples(const run_t *t)
{
    return t->g.audio_blocks * t->g.audio_n;
}

static void run_free(run_t *t)
{
    pin_acap_free(t->a);
    pin_fpkt_free(t->f);
    free(t->rv.lastpix);
    free(t->rv.black);
}

static void check_common(const char *what, run_t *t, int audio_exact)
{
    const pin_acap_stats_t *s = pin_acap_stats(t->a);
    char m[256];
    uint64_t total = run_total_samples(t);
    snprintf(m, sizeof(m), "%s: slots = audio / samples per slot", what);
    CHECKEQ(s->slots, total * t->cfg.spf_den / t->cfg.spf_num, m);
    CHECKEQ(t->rv.nslots, s->slots, m);
    snprintf(m, sizeof(m), "%s: slot order", what);
    CHECKEQ(t->rv.bad_order, 0, m);
    snprintf(m, sizeof(m), "%s: frame content", what);
    CHECKEQ(t->rv.bad_content, 0, m);
    snprintf(m, sizeof(m), "%s: audio continuous", what);
    CHECKEQ(t->rv.audio_noncontig, 0, m);
    CHECKEQ(t->rv.audio_bad, 0, m);
    CHECKEQ(t->rv.audio_zero, s->audio_fill, m);
    if (audio_exact) {
        snprintf(m, sizeof(m), "%s: audio length", what);
        CHECKEQ(t->rv.audio_n, total, m);
        CHECKEQ(s->audio_samples, total, m);
    }
    snprintf(m, sizeof(m), "%s: malformed", what);
    CHECKEQ(s->malformed, 0, m);
    CHECKEQ(s->unknown, 0, m);
    CHECKEQ(s->slots, s->slots_good + s->slots_damaged + s->slots_repeated + s->slots_black, m);
    const pin_fpkt_stats_t *fs = pin_fpkt_stats(t->f);
    snprintf(m, sizeof(m), "%s: fpkt framing", what);
    CHECKEQ(fs->stream[3].framing_errors + fs->stream[4].framing_errors, 0, m);
}

/* ------------------------------------------------------------------ tests */

static void test_clean(const char *what, unsigned seg_len, int64_t a0)
{
    run_t t;
    run_setup(&t, 0);
    t.g.seg_len = seg_len;
    t.g.a0 = a0;
    t.g.v0 = a0 + 28125;
    run_go(&t, 8, 11);
    check_common(what, &t, 1);
    const pin_acap_stats_t *s = pin_acap_stats(t.a);
    char m[200];
    snprintf(m, sizeof(m), "%s: good slots", what);
    CHECKEQ(s->slots, 11, m);
    CHECKEQ(s->slots_good, 8, m);
    CHECKEQ(s->slots_repeated, 3, m);
    for (unsigned k = 0; k < 8; k++)
        CHECK(t.rv.flags[k] == 0 && t.rv.src[k] == k, m);
    for (unsigned k = 8; k < 11; k++)
        CHECK(t.rv.flags[k] == PIN_ACAP_FRAME_REPEATED && t.rv.src[k] == 7, m);
    snprintf(m, sizeof(m), "%s: lines", what);
    CHECKEQ(s->lines_ok, 8 * 576, m);
    CHECKEQ(s->lines_incomplete + s->lines_flagged + s->lines_outside + s->lines_unplaced, 0, m);
    CHECKEQ(s->segments, 8 * 576 * ((1440 + seg_len - 1) / seg_len), m);
    CHECKEQ(s->field_starts, 16, m);
    CHECKEQ(s->fields_inferred, 0, m);
    CHECKEQ(s->frames_good, 8, m);
    CHECKEQ(s->frames, 8, m);
    CHECKEQ(s->frames_extra + s->frames_late + s->frames_unplaced + s->frames_unemitted, 0, m);
    CHECKEQ(s->audio_fill, 0, m);
    CHECKEQ(s->audio_blocks, t.g.audio_blocks, m);
    CHECK(s->have_stamp && s->stamp_vt == a0 + (int64_t)(s->stamp_pos * 1125 / 4), m);
    const pin_fpkt_stats_t *fs = pin_fpkt_stats(t.f);
    CHECK(fs->stream[3].pad_bytes + fs->stream[4].pad_bytes > 0, "padding was exercised");
    run_free(&t);
}

static void test_loss(const char *what, unsigned vloss, unsigned aloss, unsigned burst_from, unsigned burst_len)
{
    run_t t;
    run_setup(&t, 0);
    t.g.loss_pcm[0] = vloss;
    t.g.loss_pcm[1] = aloss;
    t.g.burst_from = burst_from;
    t.g.burst_len = burst_len;
    t.g.loss_until = t.g.a0 + (int64_t)(12 * 1920 - 600) * 1125 / 4;
    run_go(&t, 12, 13);
    check_common(what, &t, 1);
    const pin_acap_stats_t *s = pin_acap_stats(t.a);
    const pin_fpkt_stats_t *fs = pin_fpkt_stats(t.f);
    char m[200];
    snprintf(m, sizeof(m), "%s: losses seen", what);
    CHECKEQ(fs->stream[3].lost, t.g.packets_lost[0], m);
    CHECKEQ(fs->stream[4].lost, t.g.packets_lost[1], m);
    if (t.g.packets_lost[0]) {
        unsigned not_shown = 0;
        for (unsigned k = 0; k < 12; k++)
            not_shown += t.rv.src[k] != k;
        CHECK(not_shown > 0 && s->slots_repeated + s->slots_black == not_shown + 1, m);
        CHECK(s->lines_incomplete > 0 || s->frames_incomplete > 0, m);
    }
    if (t.g.packets_lost[1]) {
        CHECK(s->audio_gaps > 0 && s->audio_fill > 0 && s->audio_fill % 120 == 0, m);
        CHECKEQ(s->audio_samples, s->audio_blocks * 120 + s->audio_fill, m);
    }
    /* every slot whose frame is not shown was repeated, never skipped */
    for (unsigned k = 0; k < 12 && k < MAXSLOTS; k++)
        CHECK(t.rv.src[k] == k || (t.rv.flags[k] & (PIN_ACAP_FRAME_REPEATED | PIN_ACAP_FRAME_BLACK)), m);
    printf("  %s: video lost %llu, audio lost %llu, slots good %llu, repeated %llu, black %llu, lines "
           "incomplete %llu, audio fill %llu\n",
           what, (unsigned long long)t.g.packets_lost[0], (unsigned long long)t.g.packets_lost[1],
           (unsigned long long)s->slots_good, (unsigned long long)s->slots_repeated,
           (unsigned long long)s->slots_black, (unsigned long long)s->lines_incomplete,
           (unsigned long long)s->audio_fill);
    run_free(&t);
}

static void test_fpga_drops(void)
{
    run_t t;
    run_setup(&t, 0);
    t.g.drop_ev[t.g.ndrop++] = (gline_ev_t){ 2, 100, 0 };
    t.g.drop_ev[t.g.ndrop++] = (gline_ev_t){ 2, 101, 0 };
    t.g.drop_ev[t.g.ndrop++] = (gline_ev_t){ 5, 400, 0 };
    t.g.drop_block[t.g.ndrop_block++] = 70;
    t.g.drop_block[t.g.ndrop_block++] = 71;
    run_go(&t, 8, 9);
    check_common("fpga drops", &t, 1);
    const pin_acap_stats_t *s = pin_acap_stats(t.a);
    const pin_fpkt_stats_t *fs = pin_fpkt_stats(t.f);
    CHECKEQ(s->lines_dropped, 3, "fpga drops: byte 3");
    CHECKEQ(fs->stream[3].dropped, 3 * 4, "fpga drops: packet drop count (segments)");
    CHECKEQ(fs->stream[4].dropped, 2, "fpga drops: audio blocks");
    CHECKEQ(s->audio_gaps, 1, "fpga drops: audio gap");
    CHECKEQ(s->audio_fill, 240, "fpga drops: audio fill");
    CHECKEQ(s->frames_incomplete, 2, "fpga drops: frames incomplete");
    CHECK(t.rv.flags[2] == PIN_ACAP_FRAME_REPEATED && t.rv.src[2] == 1, "fpga drops: slot 2 repeats 1");
    CHECK(t.rv.flags[5] == PIN_ACAP_FRAME_REPEATED && t.rv.src[5] == 4, "fpga drops: slot 5 repeats 4");
    CHECKEQ(s->slots_good, 6, "fpga drops: good slots");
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
        t.g.flag_ev[t.g.nflag++] = (gline_ev_t){ 1 + i, 50 + 100 * i, fl[i] };
    run_go(&t, 8, 8);
    check_common(max_bad ? "flags, tolerated" : "flags", &t, 1);
    const pin_acap_stats_t *s = pin_acap_stats(t.a);
    CHECKEQ(s->lines_flagged, 6, "flags: lines");
    CHECKEQ(s->lines_ok, 8 * 576 - 6, "flags: good lines");
    CHECKEQ(s->line_flag[0], 1, "flags: SHORT");
    CHECKEQ(s->line_flag[1], 1, "flags: LONG");
    CHECKEQ(s->line_flag[2], 1, "flags: NOEAV");
    CHECKEQ(s->line_flag[3], 1, "flags: PROT");
    CHECKEQ(s->line_flag[4], 1, "flags: FVCHG");
    CHECKEQ(s->line_flag[5], 1, "flags: TIMEOUT");
    CHECKEQ(s->line_flag[6], 1, "flags: LOST");
    CHECKEQ(s->frames_flagged, 6, "flags: frames complete with flagged lines");
    for (unsigned k = 1; k <= 6; k++) {
        if (max_bad) {
            CHECK(t.rv.flags[k] == PIN_ACAP_FRAME_DAMAGED && t.rv.src[k] == k && t.rv.rows_flagged[k] == 1 &&
                  t.rv.rows_missing[k] == 0, "flags: damaged frame accepted");
        } else {
            CHECK(t.rv.flags[k] == PIN_ACAP_FRAME_REPEATED && t.rv.src[k] == 0, "flags: repeated");
        }
    }
    if (max_bad) {
        CHECKEQ(s->slots_damaged, 6, "flags: damaged slots");
        CHECKEQ(t.rv.flagged_rows_seen, 6, "flags: row status");
    } else {
        CHECKEQ(s->frames_rejected, 6, "flags: rejected");
    }
    run_free(&t);
}

static void test_field_lost(void)
{
    run_t t;
    run_setup(&t, 0);
    unsigned sk[][2] = { { 2, 0 }, { 4, 1 }, { 6, 0 }, { 6, 1 } };
    for (unsigned i = 0; i < 4; i++) {
        t.g.skip_field[i][0] = sk[i][0];
        t.g.skip_field[i][1] = sk[i][1];
    }
    t.g.nskip = 4;
    run_go(&t, 8, 9);
    check_common("field start lost", &t, 1);
    const pin_acap_stats_t *s = pin_acap_stats(t.a);
    CHECKEQ(s->field_starts, 12, "field start lost: records");
    CHECKEQ(s->fields_inferred, 4, "field start lost: inferred");
    CHECKEQ(s->slots_good, 8, "field start lost: all frames good");
    CHECKEQ(s->lines_unplaced, 0, "field start lost: lines placed");
    for (unsigned k = 0; k < 8; k++)
        CHECK(t.rv.src[k] == k && t.rv.flags[k] == 0, "field start lost: slot");
    run_free(&t);
}

static void test_audio_only(void)
{
    run_t t;
    run_setup(&t, 0);
    t.g.off_from = 3;
    t.g.off_to = 7;
    run_go(&t, 10, 12);
    check_common("video gap", &t, 1);
    const pin_acap_stats_t *s = pin_acap_stats(t.a);
    for (unsigned k = 3; k < 7; k++)
        CHECK(t.rv.flags[k] == PIN_ACAP_FRAME_REPEATED && t.rv.src[k] == 2, "video gap: repeats frame 2");
    for (unsigned k = 7; k < 10; k++)
        CHECK(t.rv.flags[k] == 0 && t.rv.src[k] == k, "video gap: video back");
    CHECKEQ(s->slots_good, 6, "video gap: good");
    CHECKEQ(s->audio_fill, 0, "video gap: audio");
    run_free(&t);

    /* video starts late: black first */
    run_setup(&t, 0);
    t.g.off_from = 0;
    t.g.off_to = 2;
    run_go(&t, 5, 6);
    check_common("video late", &t, 1);
    s = pin_acap_stats(t.a);
    CHECK(t.rv.flags[0] == PIN_ACAP_FRAME_BLACK && t.rv.flags[1] == PIN_ACAP_FRAME_BLACK, "video late: black");
    CHECK(t.rv.flags[2] == 0 && t.rv.src[2] == 2, "video late: first frame");
    CHECKEQ(s->slots_black, 2, "video late: black slots");
    run_free(&t);

    /* no video at all */
    run_setup(&t, 0);
    run_go(&t, 0, 50);
    check_common("audio only", &t, 1);
    s = pin_acap_stats(t.a);
    CHECKEQ(s->slots_black, 50, "audio only: black");
    run_free(&t);
}

static void test_ntsc(void)
{
    run_t t;
    run_setup(&t, 1);
    run_go(&t, 120, 123);
    check_common("ntsc", &t, 1);
    const pin_acap_stats_t *s = pin_acap_stats(t.a);
    CHECKEQ(s->slots, 123, "ntsc: slots");
    CHECKEQ(s->slots_good, 120, "ntsc: good");
    unsigned wrong = 0;
    for (unsigned k = 0; k < 120; k++)
        if (t.rv.src[k] != k || t.rv.flags[k])
            wrong++;
    CHECKEQ(wrong, 0, "ntsc: every frame in its slot");
    CHECKEQ(s->lines_ok, 120 * 480, "ntsc: lines");
    CHECKEQ(pin_acap_slot_start(t.a, 5), 8008, "ntsc: slot 5");
    CHECKEQ(pin_acap_slot_start(t.a, 7), 11211, "ntsc: slot 7");
    run_free(&t);

    /* slot arithmetic alone, many slots: audio only */
    run_setup(&t, 1);
    run_go(&t, 0, 3001);
    check_common("ntsc audio only", &t, 1);
    CHECKEQ(pin_acap_stats(t.a)->slots, run_total_samples(&t) * 5 / 8008, "ntsc: slots from audio");
    run_free(&t);
}

typedef struct {
    uint64_t chunks, bytes;
    int64_t vt[16];
} raw_recv_t;

static void on_raw(void *user, int64_t vt, unsigned flags, const uint8_t *data, unsigned len)
{
    (void)flags;
    (void)data;
    raw_recv_t *r = user;
    if (r->chunks < 16)
        r->vt[r->chunks] = vt;
    r->chunks++;
    r->bytes += len;
}

static void raw_chunk(pin_acap_t *a, uint32_t vt, unsigned flags, unsigned n)
{
    uint8_t rec[5 + 1024];
    put32(rec, vt);
    rec[4] = (uint8_t)flags;
    for (unsigned i = 0; i < n; i++)
        rec[5 + i] = (uint8_t)(vt + i);
    pin_acap_on_record(a, 3, PIN_ACAP_REC_RAW, rec, 5 + n);
}

static void test_raw(void)
{
    pin_acap_config_t c;
    pin_acap_config_pal(&c);
    raw_recv_t r;
    memset(&r, 0, sizeof(r));
    c.on_raw = on_raw;
    c.user = &r;
    pin_acap_t *a = pin_acap_new(&c);
    uint32_t v = 0xfffffe00u;  /* wraps */
    raw_chunk(a, v, 0, 960);
    v += 480;
    raw_chunk(a, v, 0, 960);
    v += 480 + 100;            /* 100 pairs lost */
    raw_chunk(a, v, PIN_ACAP_RAW_FIFO_LOST, 960);
    v += 480;
    raw_chunk(a, v, PIN_ACAP_RAW_DECIMATED, 960);
    v += 960 + 7;              /* 7 lost */
    raw_chunk(a, v, PIN_ACAP_RAW_DECIMATED | PIN_ACAP_RAW_SECOND, 960);
    v += 960;
    raw_chunk(a, v - 10, 0, 960); /* overlap */
    raw_chunk(a, v, 0, 959);      /* odd length in full mode: malformed */
    const pin_acap_stats_t *s = pin_acap_stats(a);
    CHECKEQ(s->raw_chunks, 6, "raw: chunks");
    CHECKEQ(s->raw_bytes, 6 * 960, "raw: bytes");
    CHECKEQ(s->raw_gaps, 2, "raw: gaps");
    CHECKEQ(s->raw_lost_pairs, 107, "raw: lost pairs");
    CHECKEQ(s->raw_overlaps, 1, "raw: overlap");
    CHECKEQ(s->raw_fifo_lost, 1, "raw: fifo lost flag");
    CHECKEQ(s->malformed, 1, "raw: malformed");
    CHECKEQ(r.chunks, 6, "raw: callbacks");
    CHECK(r.vt[1] - r.vt[0] == 480 && r.vt[2] - r.vt[0] == 1060, "raw: vt extended across the wrap");
    CHECK(r.vt[1] > 0xffffffffLL - 1000, "raw: vt past 2^32");
    CHECKEQ(s->slots, 0, "raw: no frames");
    pin_acap_free(a);
}

static void test_garbage(void)
{
    pin_acap_config_t c;
    pin_acap_config_pal(&c);
    c.max_audio_gap = 4800;
    recv_t rv;
    memset(&rv, 0, sizeof(rv));
    rv.cfg = &c;
    rv.r = &PAL;
    c.on_frame = on_frame;
    c.user = &rv;
    pin_acap_t *a = pin_acap_new(&c);
    uint8_t buf[4096];
    /* crafted malformed records */
    memset(buf, 0, sizeof(buf));
    pin_acap_on_record(a, 3, PIN_ACAP_REC_FIELD, buf, 12);         /* short field start */
    pin_acap_on_record(a, 4, PIN_ACAP_REC_AUDIO, buf, 15);         /* audio not 14 + 4N */
    pin_acap_on_record(a, 4, PIN_ACAP_REC_AUDIO, buf, 14);         /* N = 0 */
    pin_acap_on_record(a, 3, PIN_ACAP_REC_LINE, buf, 3);           /* too short */
    buf[0] = 0x0c; buf[1] = 0xff; buf[2] = 0x07;                   /* line 0x7ff */
    pin_acap_on_record(a, 3, PIN_ACAP_REC_LINE, buf, 1445);
    buf[0] = 0x18; buf[1] = 10; buf[2] = 0;                        /* index 1 with the first bit */
    buf[0] = 0x1c;
    pin_acap_on_record(a, 3, PIN_ACAP_REC_LINE, buf, 1445);
    buf[0] = 0x0c; buf[1440 + 4] = 0x80;                           /* trailer b7 */
    pin_acap_on_record(a, 3, PIN_ACAP_REC_LINE, buf, 1445);
    buf[0] = 0x0c; buf[1440 + 4] = 0;
    pin_acap_on_record(a, 3, PIN_ACAP_REC_LINE, buf, 1000);        /* wrong line_len */
    buf[0] = 0x10; buf[3] = 5;                                     /* drop byte on a later segment */
    pin_acap_on_record(a, 3, PIN_ACAP_REC_LINE, buf, 364);
    pin_acap_on_record(a, 3, PIN_ACAP_REC_RAW, buf, 5);            /* raw without data */
    pin_acap_on_record(a, 3, PIN_ACAP_REC_COMPRESSED, buf, 100);
    pin_acap_on_record(a, 3, 9, buf, 100);
    pin_acap_on_record(a, 7, 1, buf, 100);
    pin_acap_on_record(a, 3, PIN_ACAP_REC_LINE, NULL, 0);
    const pin_acap_stats_t *s = pin_acap_stats(a);
    CHECKEQ(s->malformed, 11, "garbage: crafted malformed");
    CHECKEQ(s->compressed, 1, "garbage: compressed");
    CHECKEQ(s->unknown, 2, "garbage: unknown");
    /* random records */
    for (unsigned i = 0; i < 50000; i++) {
        unsigned len = rnd() % 8 ? rnd() % 40 : rnd() % 2100;
        for (unsigned j = 0; j < len; j++)
            buf[j] = (uint8_t)rnd();
        if (rnd() % 4 == 0 && len >= 14)
            len = 14 + 4 * (rnd() % 30);   /* plausible audio lengths */
        if (rnd() % 3 == 0)
            buf[0] = (uint8_t)((buf[0] & 0xf3) | (rnd() % 2) << 2 | (rnd() % 2) << 3);
        pin_acap_on_record(a, 3 + rnd() % 2, rnd() % 16, buf, len);
        if (i % 1000 == 0)
            pin_acap_poll(a);
    }
    pin_acap_flush(a);
    CHECK(s->malformed > 1000, "garbage: random malformed counted");
    CHECKEQ(rv.bad_order, 0, "garbage: slots in order");
    printf("  garbage: records %llu, malformed %llu, lines ok %llu, slots %llu\n",
           (unsigned long long)s->records, (unsigned long long)s->malformed,
           (unsigned long long)s->lines_ok, (unsigned long long)s->slots);
    pin_acap_free(a);
    free(rv.lastpix);
    free(rv.black);

    /* bad geometry */
    pin_acap_config_pal(&c);
    c.field_lines[1] = 280;
    CHECK(pin_acap_new(&c) == NULL, "geometry: unequal fields refused");
    pin_acap_config_pal(&c);
    c.line_len = 0;
    CHECK(pin_acap_new(&c) == NULL, "geometry: line_len 0 refused");
}

/* Bit-for-bit what a line loses when one segment record is missing (direct records). */
static void test_segments_direct(void)
{
    pin_acap_config_t c;
    pin_acap_config_pal(&c);
    c.line_len = 100;
    pin_acap_t *a = pin_acap_new(&c);
    uint8_t rec[64];
    /* field start */
    memset(rec, 0, 13);
    rec[0] = 0x08;
    pin_acap_on_record(a, 3, PIN_ACAP_REC_FIELD, rec, 13);
    /* line 30, segments of 40: 40 + 40 + 20 */
    for (int pass = 0; pass < 3; pass++)
        for (unsigned sidx = 0; sidx < 3; sidx++) {
            if (pass == 1 && sidx == 1)
                continue;          /* middle segment missing */
            if (pass == 2 && sidx == 0)
                continue;          /* first segment missing */
            unsigned last = sidx == 2, dl = last ? 20 : 40;
            unsigned li = 30 + pass;
            rec[0] = (uint8_t)((sidx == 0) << 2 | last << 3 | sidx << 4);
            rec[1] = (uint8_t)li;
            rec[2] = 0;
            rec[3] = sidx == 0 ? 2 : 0;
            memset(rec + 4, 0x55, dl);
            if (last)
                rec[4 + dl] = 0;
            pin_acap_on_record(a, 3, PIN_ACAP_REC_LINE, rec, 4 + dl + last);
        }
    const pin_acap_stats_t *s = pin_acap_stats(a);
    CHECKEQ(s->lines_ok, 1, "segments: one good line");
    CHECKEQ(s->lines_incomplete, 2, "segments: two incomplete");
    CHECKEQ(s->lines_dropped, 4, "segments: drop bytes");
    CHECKEQ(s->malformed, 0, "segments: nothing malformed");
    pin_acap_free(a);
}

/* ------------------------------------------------------------------ packet file mode */

typedef struct {
    pin_acap_config_t cfg;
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
    const raster_t *r = fr->cfg.spf_den == 1 ? &PAL : &NTSC;
    /* frame counter from row 0 byte 0, then the whole frame */
    unsigned fl0 = row_line(&fr->cfg, r, 0);
    unsigned fc = (unsigned)(((int)frame[0] - 1 - 3 * (int)(fl0 - 1)) % 254 + 254 * 8) % 254;
    for (unsigned row = 0; row < h; row++) {
        unsigned fl = row_line(&fr->cfg, r, row);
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

static void print_session(unsigned n, const pin_fpkt_stats_t *fs, const pin_acap_stats_t *s, const file_recv_t *fr)
{
    printf("session %u:\n", n);
    for (int st = 3; st <= 4; st++)
        printf("  fpkt stream %d: packets %llu lost %llu dropped %llu records %llu pad %llu framing %llu "
               "broken %llu\n",
               st, (unsigned long long)fs->stream[st].packets, (unsigned long long)fs->stream[st].lost,
               (unsigned long long)fs->stream[st].dropped, (unsigned long long)fs->stream[st].records,
               (unsigned long long)fs->stream[st].pad_bytes, (unsigned long long)fs->stream[st].framing_errors,
               (unsigned long long)fs->stream[st].broken_records);
    printf("  crc errors %llu, bad headers %llu\n", (unsigned long long)(fs->crc_errors[0] + fs->crc_errors[1]),
           (unsigned long long)fs->bad_headers);
    printf("  records %llu malformed %llu unknown %llu compressed %llu\n", (unsigned long long)s->records,
           (unsigned long long)s->malformed, (unsigned long long)s->unknown, (unsigned long long)s->compressed);
    printf("  lines ok %llu flagged %llu (short %llu long %llu noeav %llu prot %llu fvchg %llu timeout %llu "
           "lost %llu) incomplete %llu dropped %llu outside %llu unplaced %llu duplicate %llu late %llu\n",
           (unsigned long long)s->lines_ok, (unsigned long long)s->lines_flagged,
           (unsigned long long)s->line_flag[0], (unsigned long long)s->line_flag[1],
           (unsigned long long)s->line_flag[2], (unsigned long long)s->line_flag[3],
           (unsigned long long)s->line_flag[4], (unsigned long long)s->line_flag[5],
           (unsigned long long)s->line_flag[6], (unsigned long long)s->lines_incomplete,
           (unsigned long long)s->lines_dropped, (unsigned long long)s->lines_outside,
           (unsigned long long)s->lines_unplaced, (unsigned long long)s->lines_duplicate,
           (unsigned long long)s->lines_late);
    printf("  field starts %llu inferred %llu prot %llu parity %llu restarts %llu, last field lines %u\n",
           (unsigned long long)s->field_starts, (unsigned long long)s->fields_inferred,
           (unsigned long long)s->field_prot, (unsigned long long)s->field_parity,
           (unsigned long long)s->restarts, s->last_field_lines);
    printf("  frames %llu good %llu flagged %llu incomplete %llu rejected %llu extra %llu late %llu unplaced "
           "%llu unemitted %llu\n",
           (unsigned long long)s->frames, (unsigned long long)s->frames_good,
           (unsigned long long)s->frames_flagged, (unsigned long long)s->frames_incomplete,
           (unsigned long long)s->frames_rejected, (unsigned long long)s->frames_extra,
           (unsigned long long)s->frames_late, (unsigned long long)s->frames_unplaced,
           (unsigned long long)s->frames_unemitted);
    printf("  slots %llu good %llu damaged %llu repeated %llu black %llu; good frames matching the test "
           "pattern %u of %u\n",
           (unsigned long long)s->slots, (unsigned long long)s->slots_good,
           (unsigned long long)s->slots_damaged, (unsigned long long)s->slots_repeated,
           (unsigned long long)s->slots_black, fr->frames_pattern, fr->frames_checked);
    printf("  audio blocks %llu samples %llu gaps %llu fill %llu not-ready %llu invalid %llu backwards %llu "
           "jumps %llu zero values %llu\n",
           (unsigned long long)s->audio_blocks, (unsigned long long)s->audio_samples,
           (unsigned long long)s->audio_gaps, (unsigned long long)s->audio_fill,
           (unsigned long long)s->audio_not_ready, (unsigned long long)s->audio_invalid,
           (unsigned long long)s->audio_backwards, (unsigned long long)s->audio_jumps,
           (unsigned long long)fr->audio_zero);
    if (s->have_stamp)
        printf("  last audio stamp: sample %llu vt %lld ifclk %u\n", (unsigned long long)s->stamp_pos,
               (long long)s->stamp_vt, s->stamp_ifclk);
    printf("  raw chunks %llu bytes %llu gaps %llu lost pairs %llu overlaps %llu fifo-lost %llu\n",
           (unsigned long long)s->raw_chunks, (unsigned long long)s->raw_bytes,
           (unsigned long long)s->raw_gaps, (unsigned long long)s->raw_lost_pairs,
           (unsigned long long)s->raw_overlaps, (unsigned long long)s->raw_fifo_lost);
}

/* Reads a packet file; returns the number of parse errors. good_slots (may be NULL) receives the
 * last session's good slots. */
static unsigned run_packets_file(FILE *fp, const pin_acap_config_t *base, int verbose, uint64_t *good_slots)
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
    unsigned err = run_packets_file(fp, &c, 0, &good);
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
        int i = 1;
        for (; i < argc - 1; i++) {
            if (!strcmp(argv[i], "--ntsc")) {
                unsigned ll = c.line_len, mb = c.max_bad_rows;
                pin_acap_config_ntsc(&c);
                c.line_len = ll;
                c.max_bad_rows = mb;
            } else if (!strcmp(argv[i], "--line-len") && i + 1 < argc - 1) {
                c.line_len = (unsigned)atoi(argv[++i]);
            } else if (!strcmp(argv[i], "--max-bad") && i + 1 < argc - 1) {
                c.max_bad_rows = (unsigned)atoi(argv[++i]);
            } else {
                fprintf(stderr, "usage: %s [--ntsc] [--line-len N] [--max-bad N] packets.txt\n", argv[0]);
                return 2;
            }
        }
        FILE *fp = fopen(argv[argc - 1], "r");
        if (!fp) {
            perror(argv[argc - 1]);
            return 2;
        }
        unsigned err = run_packets_file(fp, &c, 1, NULL);
        fclose(fp);
        printf("parse errors: %u\n", err);
        return err ? 1 : 0;
    }

    test_segments_direct();
    test_clean("clean, seg 360", 360, 1000);
    test_clean("clean, seg 1440", 1440, 1000);
    test_clean("clean, seg 100", 100, 1000);
    test_clean("clean, seg 2047", 2047, 1000);
    test_clean("clean, vt wraps", 360, 0xfff00000LL);
    test_loss("random loss", 40, 3000, 0, 0);
    test_loss("video burst", 0, 0, 3000, 120);
    test_loss("heavy loss + burst", 2000, 6000, 1500, 400);
    test_fpga_drops();
    test_flags(0);
    test_flags(1);
    test_field_lost();
    test_audio_only();
    test_ntsc();
    test_raw();
    test_garbage();
    test_file_mode();

    if (g_failures) {
        printf("test_pin_acap: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_pin_acap: all passed\n");
    return 0;
}
