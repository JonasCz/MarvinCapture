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

/* Synthetic record streams of the acap / araw images (docs/reference/fpga-acap.md#record-format), for
 * the analog engine's tests, the decode benchmark and the analysis tool's self-test. Header only.
 *
 * Source model: a line-locked source, PAL 625 x 864 LLC pairs or NTSC 525 x 858, sample k of the
 * codec at LLC pair floor(k * 1125 / 4) + phase (281.25 pairs per sample, as measured). BT.656
 * mode: one record per line period (video lines in the geometry's window, stubs elsewhere),
 * FSTART at each F change, line numbers counted from it, the 5-bit field counter. Raw mode: one
 * record every raw_pairs pairs with an S-Video-like signal (Y with sync tips, C around 0x80),
 * optionally coded by the reference encoder (pin_acap_code_raw). Events: sync loss (synthetic
 * lines every line_pairs + 32 pairs, RESYNC after), extra / missing lines in a field (VCR),
 * flagged lines (LONG, SHORT, ...), VDROP, records dropped by the FPGA, packets lost in
 * transport. Packets: the docs/reference/stream-format.md 512-byte packets, alternately on both endpoints. */

#ifndef ANACAP_SYNTH_H
#define ANACAP_SYNTH_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pin_acap.h"
#include "pin_codec.h"
#include "pin_fpkt.h"

#define ASYN_MAXEV 32

typedef struct asyn asyn_t;

/* record out: the record's payload (as pin_fpkt delivers it) */
typedef void (*asyn_record_fn)(void *user, const uint8_t *rec, unsigned len);
/* packet out (ep 0 / 1), now_ms from the pair count */
typedef void (*asyn_packet_fn)(void *user, unsigned ep, const uint8_t *pkt, uint64_t now_ms);
/* content: row of frame f (line_len bytes, UYVY), sample k (L, R) */
typedef void (*asyn_row_fn)(void *user, int64_t frame, unsigned row, uint8_t *dst, unsigned n);
typedef void (*asyn_sample_fn)(void *user, uint64_t k, int16_t *lr);
/* raw content instead of the built-in pattern: Y / C of stream pair p (a capture file's samples) */
typedef void (*asyn_rawpair_fn)(void *user, int64_t p, uint8_t *y, uint8_t *c);

typedef struct {
    int64_t line;              /* generator line number (0 = first line of the stream) */
    int64_t len;               /* sync loss: lines; extra lines: +n / -n */
    unsigned flags;            /* line flags (byte 6) */
} asyn_ev_t;

struct asyn {
    /* settings */
    int ntsc, raw, coded, decimated, raw_c_first;
    unsigned lpf, ppl, fchg[2];
    pin_acap_config_t g;       /* geometry (field_first, field_lines, top_f, first_f, line_len) */
    unsigned raw_pairs;
    int64_t phase;             /* LLC pair of sample 0 */
    unsigned start_line;       /* frame line (1-based) the stream starts at (frame -1) */
    double speed;              /* host time per pair (1.0 = 27 MHz nominal) */
    pin_acap_code_cfg_t code;  /* coded raw */
    int64_t noise_from, noise_to; /* raw records with random content (escape blocks) */
    asyn_ev_t sl[ASYN_MAXEV];  unsigned nsl;   /* sync losses */
    asyn_ev_t xl[ASYN_MAXEV];  unsigned nxl;   /* extra (+) / missing (-) lines at the end of the field of this line */
    asyn_ev_t fl[ASYN_MAXEV];  unsigned nfl;   /* flagged lines (raw: records) */
    int64_t vd_from, vd_to;    /* VDROP lines */
    int64_t rd[ASYN_MAXEV];    unsigned nrd;   /* lines / records dropped whole by the FPGA */
    int64_t clk[ASYN_MAXEV];   unsigned nclk;  /* lines / records with CLK */
    uint64_t lose_pkt[ASYN_MAXEV]; unsigned nlose; /* packet numbers lost in transport */
    asyn_row_fn row;
    asyn_sample_fn sample;
    asyn_rawpair_fn raw_pair;  /* raw: the content (NULL: asyn_raw_pair's pattern), with cuser */
    void *cuser;
    asyn_record_fn on_record;  /* direct (no packets) */
    asyn_packet_fn on_packet;  /* packets */
    void *user;
    /* state */
    int64_t pair;              /* pair at the start of the next record */
    uint64_t k;                /* next sample */
    int64_t gline;             /* generator line */
    unsigned L;                /* frame line of the next line (1-based) */
    int64_t frame;             /* frame of the next line (counted at first_f's F change) */
    uint32_t fc;               /* field counter */
    unsigned F, li;
    int li_unknown;            /* after >= 2 synthetic lines until the next F change */
    int resync;
    uint64_t rec_ctr;          /* raw record counter */
    int extra_left;            /* extra lines to insert at the end of this field */
    int skip_left;
    int med;                   /* coded: lane 0 MED (2-D) as the FPGA: reference = lane 0 `ppl` pairs
                                * earlier, only from records sent without a gap since the last
                                * 1-D restart (every 64 records) */
    uint8_t y0[8192];          /* lane-0 history by pair position (mod 8192) */
    uint8_t sent[64];          /* record r % 64 sent (not dropped by the FPGA) */
    /* packetizer */
    uint8_t pbuf[PIN_FPKT_PAYLOAD];
    unsigned pn;
    int boundary;
    uint32_t seq;
    unsigned dropped_pending;
    uint64_t npk;
    /* results */
    uint64_t records, records_dropped, samples, lines_video, synth, packets, packets_lost;
    uint64_t frame_pos[4096];  /* sample position of frame f's start (f < 4096), +1 (0 = none) */
};

static uint64_t asyn_rng = 88172645463325252ull;
static inline uint32_t asyn_rnd(void)
{
    asyn_rng ^= asyn_rng << 13;
    asyn_rng ^= asyn_rng >> 7;
    asyn_rng ^= asyn_rng << 17;
    return (uint32_t)(asyn_rng >> 11);
}

/* default content: row r of frame f carries f (u32 LE) and r (u16 LE), then a pattern */
static inline void asyn_row_default(void *u, int64_t f, unsigned r, uint8_t *d, unsigned n)
{
    (void)u;
    for (unsigned i = 0; i < n; i++)
        d[i] = (uint8_t)(16 + (unsigned)(f * 7 + r * 3 + i) % 200);
    uint32_t fu = (uint32_t)f;
    if (n >= 6) {
        d[0] = (uint8_t)fu;
        d[1] = (uint8_t)(fu >> 8);
        d[2] = (uint8_t)(fu >> 16);
        d[3] = (uint8_t)(fu >> 24);
        d[4] = (uint8_t)r;
        d[5] = (uint8_t)(r >> 8);
    }
}

static inline void asyn_sample_default(void *u, uint64_t k, int16_t *lr)
{
    (void)u;
    lr[0] = (int16_t)(1 + k % 30000);
    lr[1] = (int16_t)-(int)(1 + k % 20000);
}

static inline void asyn_init(asyn_t *s, int ntsc, int raw)
{
    memset(s, 0, sizeof(*s));
    s->ntsc = ntsc;
    s->raw = raw;
    if (ntsc) {
        pin_acap_config_ntsc(&s->g);
        s->lpf = 525;
        s->ppl = 858;
        s->fchg[0] = 4;
        s->fchg[1] = 266;
    } else {
        pin_acap_config_pal(&s->g);
        s->lpf = 625;
        s->ppl = 864;
        s->fchg[0] = 1;
        s->fchg[1] = 313;
    }
    s->raw_pairs = 432;
    s->phase = 37;
    s->start_line = s->lpf - 24;
    s->speed = 1.0;
    s->vd_from = s->vd_to = -1;
    s->row = asyn_row_default;
    s->sample = asyn_sample_default;
    s->code.pred0 = 0;
    s->code.pred1 = ntsc ? 5 : 4;
    s->code.block_code = 1;
    s->noise_from = s->noise_to = -1;
    s->boundary = -1;
}

static inline int64_t asyn_sample_pair(const asyn_t *s, uint64_t k)
{
    return (int64_t)(k * 1125 / 4) + s->phase;
}

static inline void asyn_start(asyn_t *s)
{
    s->L = s->start_line;
    s->frame = -1;
    s->F = (s->L >= s->fchg[0] && s->L < s->fchg[1]) ? 0 : 1;
    s->li = s->L >= s->fchg[s->F] ? s->L - s->fchg[s->F] : s->L + s->lpf - s->fchg[s->F];
    s->fc = 7;
    s->li_unknown = 1;   /* the first field start sets the numbering (as after a stream start) */
    /* samples before the first record (phase < 0: their pairs come before the stream's first EAV)
     * are counted by the FPGA's sample index but sent in no record (acap_vprod.v: no record open
     * yet), so the first record's index is then above 0, as on hardware */
    while (asyn_sample_pair(s, s->k) < 0)
        s->k++;
}

static inline int asyn_in(const int64_t *v, unsigned n, int64_t x)
{
    for (unsigned i = 0; i < n; i++)
        if (v[i] == x)
            return 1;
    return 0;
}

static inline unsigned asyn_flags_of(const asyn_t *s, int64_t x)
{
    unsigned f = 0;
    for (unsigned i = 0; i < s->nfl; i++)
        if (s->fl[i].line == x)
            f |= s->fl[i].flags;
    if (asyn_in(s->clk, s->nclk, x))
        f |= PIN_ACAP_LINE_CLK;
    return f;
}

/* ---- packetizer ---- */

static inline void asyn_packet(asyn_t *s)
{
    pin_fpkt_header_t h;
    memset(&h, 0, sizeof(h));
    h.stream = PIN_FPKT_ST_VIDEO;
    h.design = s->raw ? PIN_FPKT_DESIGN_ARAW : PIN_FPKT_DESIGN_ACAP;
    h.version = PIN_FPKT_VERSION;
    h.seq = s->seq++;
    h.offset = s->boundary < 0 ? PIN_FPKT_NO_BOUNDARY : (unsigned)s->boundary;
    h.dropped = s->dropped_pending > 63 ? 63 : s->dropped_pending;
    h.flags = (h.dropped ? PIN_FPKT_FLAG_DROPPED : 0) | (s->npk == 0 ? PIN_FPKT_FLAG_START : 0);
    s->dropped_pending = 0;
    uint8_t pkt[PIN_FPKT_SIZE];
    pin_fpkt_build(pkt, &h, s->pbuf);
    uint64_t n = s->npk++;
    s->pn = 0;
    s->boundary = -1;
    s->packets++;
    for (unsigned i = 0; i < s->nlose; i++)
        if (s->lose_pkt[i] == n) {
            s->packets_lost++;
            return;
        }
    uint64_t now_ms = (uint64_t)((double)s->pair * s->speed / 13500.0);
    if (s->on_packet)
        s->on_packet(s->user, (unsigned)(n & 1), pkt, now_ms);
}

static inline void asyn_byte(asyn_t *s, uint8_t b, int boundary)
{
    if (boundary && s->boundary < 0)
        s->boundary = (int)s->pn;
    s->pbuf[s->pn++] = b;
    if (s->pn == PIN_FPKT_PAYLOAD)
        asyn_packet(s);
}

/* Pads the packet being filled (the FPGA's 1 ms rule) */
static inline void asyn_pad(asyn_t *s)
{
    if (!s->on_packet)
        return;
    while (s->pn)
        asyn_byte(s, 0, 1);
}

static inline void asyn_emit(asyn_t *s, const uint8_t *rec, unsigned len, int drop)
{
    if (drop) {
        s->records_dropped++;
        s->dropped_pending++;
        return;
    }
    s->records++;
    if (s->on_record)
        s->on_record(s->user, rec, len);
    if (s->on_packet) {
        asyn_byte(s, (uint8_t)(0x10 | (len >> 8)), 1);
        asyn_byte(s, (uint8_t)len, 0);
        for (unsigned i = 0; i < len; i++)
            asyn_byte(s, rec[i], 0);
    }
}

/* ---- records ---- */

/* Closes a record covering pairs [s->pair, end): header h (bytes 0-2, 6), payload, samples. */
static inline void asyn_record(asyn_t *s, uint8_t *rec, unsigned plen, int64_t end, int drop)
{
    uint64_t k0 = s->k;
    unsigned n = 0;
    while (asyn_sample_pair(s, s->k) < end) {
        if (n < 7) {
            int16_t lr[2];
            s->sample(s->cuser, s->k, lr);
            uint8_t *sp = rec + PIN_ACAP_HEADER + plen + 4 * n;
            sp[0] = (uint8_t)lr[0];
            sp[1] = (uint8_t)((uint16_t)lr[0] >> 8);
            sp[2] = (uint8_t)lr[1];
            sp[3] = (uint8_t)((uint16_t)lr[1] >> 8);
            n++;
        }
        s->k++;
    }
    s->samples = s->k;
    rec[3] = (uint8_t)k0;
    rec[4] = (uint8_t)(k0 >> 8);
    rec[5] = (uint8_t)n;   /* never more than 4 per line at 281.25 */
    s->pair = end;
    asyn_emit(s, rec, PIN_ACAP_HEADER + plen + 4 * n, drop);
}

static inline int asyn_in_sync_loss(const asyn_t *s, int64_t g)
{
    for (unsigned i = 0; i < s->nsl; i++)
        if (g >= s->sl[i].line && g < s->sl[i].line + s->sl[i].len)
            return 1;
    return 0;
}

static inline int asyn_extra_for(const asyn_t *s, int64_t g)
{
    int d = 0;
    for (unsigned i = 0; i < s->nxl; i++)
        if (s->xl[i].line == g)
            d += (int)s->xl[i].len;
    return d;
}

/* The next BT.656 line (or the synthetic lines of a sync loss) */
static inline void asyn_line(asyn_t *s)
{
    static uint8_t rec[PIN_ACAP_HEADER + 2048 + 64];
    int64_t g = s->gline;
    if (asyn_in_sync_loss(s, g)) {
        /* no EAV until the first line after the loss: synthetic lines every ppl + 32 pairs */
        int64_t end_loss = s->pair;
        int64_t g2 = g;
        while (asyn_in_sync_loss(s, g2)) {
            end_loss += s->ppl;
            g2++;
        }
        unsigned nsyn = 0;
        while (s->pair < end_loss) {
            int64_t e = s->pair + (int64_t)(s->ppl + 32);
            if (e > end_loss)
                e = end_loss;   /* the EAV after the loss closes the last one */
            memset(rec, 0, PIN_ACAP_HEADER);
            rec[0] = (uint8_t)(s->F | PIN_ACAP_H_SYNTH);
            unsigned li = s->li_unknown ? 0x7ff : s->li + 1 + nsyn;
            rec[1] = (uint8_t)li;
            rec[2] = (uint8_t)((li >> 8) | ((s->fc & 31) << 3));
            asyn_record(s, rec, 0, e, 0);
            s->synth++;
            nsyn++;
        }
        /* the source comes back at the raster position the lines would have reached */
        for (int64_t i = g; i < g2; i++) {
            s->L++;
            if (s->L > s->lpf)
                s->L = 1;
        }
        s->gline = g2;
        if (nsyn >= 2)
            s->li_unknown = 1;
        else
            s->li += nsyn;
        s->resync = 1;
        return;
    }
    int64_t start = s->pair;
    /* F at the EAV of frame line L */
    unsigned L = s->L;
    unsigned F = (L >= s->fchg[0] && L < s->fchg[1]) ? 0 : 1;
    int fstart = 0;
    if (F != s->F) {
        if (s->extra_left > 0) {
            /* extra blanking line at the end of the field (same F) */
            s->extra_left--;
            F = s->F;
            L = 0;   /* marker: an inserted line, the raster does not advance */
        } else {
            fstart = 1;
        }
    }
    unsigned flags = asyn_flags_of(s, g);
    int drop = asyn_in(s->rd, s->nrd, g);
    if (flags & PIN_ACAP_LINE_CLK)
        s->li_unknown = 1;   /* the LLC side restarted: numbering unknown until the next F change */
    memset(rec, 0, PIN_ACAP_HEADER);
    if (fstart) {
        s->F = F;
        s->fc++;
        s->li = 0;
        s->li_unknown = 0;
        if (F == s->g.first_f) {
            s->frame++;
            if (s->frame >= 0 && s->frame < 4096) {
                /* the frame's position: its FSTART record's first sample */
                uint64_t k = s->k;
                s->frame_pos[s->frame] = k + 1;
            }
        }
        int d = asyn_extra_for(s, g);
        if (d > 0)
            s->extra_left = d;
        else if (d < 0)
            s->skip_left = -d;
    } else {
        s->li++;
    }
    unsigned li = s->li_unknown ? 0x7ff : s->li;
    /* V and the window */
    unsigned fl = F == 0 ? s->g.field_first[0] : s->g.field_first[1];
    int in_win = !s->li_unknown && s->li >= fl && s->li < fl + s->g.field_lines[F] && L != 0;
    rec[0] = (uint8_t)(F | (in_win ? 0 : PIN_ACAP_H_V) | (fstart ? PIN_ACAP_H_FSTART : 0) |
                       (s->resync ? PIN_ACAP_H_RESYNC : 0));
    s->resync = 0;
    rec[1] = (uint8_t)li;
    rec[2] = (uint8_t)((li >> 8) | ((s->fc & 31) << 3));
    unsigned plen = 0;
    if (in_win && g >= s->vd_from && g < s->vd_to) {
        rec[0] |= PIN_ACAP_H_VDROP;
    } else if (in_win) {
        unsigned i = s->li - fl;
        unsigned row = F == s->g.top_f ? 2 * i : 2 * i + 1;
        rec[0] |= PIN_ACAP_H_PAYLOAD;
        s->row(s->cuser, s->frame, row, rec + PIN_ACAP_HEADER, s->g.line_len);
        plen = s->g.line_len;
        s->lines_video++;
        rec[6] = (uint8_t)(flags & 0xff);
    } else {
        rec[6] = (uint8_t)(flags & ~(PIN_ACAP_LINE_SHORT | PIN_ACAP_LINE_LONG) & 0xff);
    }
    if (!plen)
        rec[6] = (uint8_t)(flags & ~(PIN_ACAP_LINE_SHORT | PIN_ACAP_LINE_LONG) & 0xff);
    asyn_record(s, rec, plen, start + s->ppl, drop);
    s->gline++;
    if (L != 0) {
        /* missing lines: the last ones of the field are skipped (the raster jumps) */
        s->L++;
        if (s->L > s->lpf)
            s->L = 1;
        if (s->skip_left > 0) {
            unsigned nF = (s->L >= s->fchg[0] && s->L < s->fchg[1]) ? 0 : 1;
            unsigned nl = s->L + 1 > s->lpf ? 1 : s->L + 1;
            unsigned nF2 = (nl >= s->fchg[0] && nl < s->fchg[1]) ? 0 : 1;
            if (nF == s->F && nF2 != s->F) {
                /* L is the field's last line: jump over it */
                s->L = nl;
                s->skip_left--;
            }
        }
    }
}

/* raw: the stream starts at frame line start_line of frame -1; frame 0 starts this many pairs in */
static inline int64_t asyn_raw_frame0(const asyn_t *s)
{
    return (int64_t)(s->lpf - s->start_line + 1) * s->ppl;
}

/* raw: Y / C of pair p (stream pair counter, frame 0 starting at frame0 pairs) */
static inline void asyn_raw_pair(const asyn_t *s, int64_t p, uint8_t *y, uint8_t *c)
{
    int64_t fp = (int64_t)s->lpf * s->ppl;
    int64_t f0 = asyn_raw_frame0(s);   /* pair where frame 0 starts */
    int64_t rel = p - f0;
    int64_t f = rel >= 0 ? rel / fp : -1 - (-rel - 1) / fp;
    int64_t inf = rel - f * fp;
    unsigned line = (unsigned)(inf / s->ppl), x = (unsigned)(inf % s->ppl);
    if (x < 64)
        *y = 0x12;   /* sync tip */
    else if (line == 0 && x >= 100 && x < 108)
        *y = (uint8_t)(0x40 + 8 * (((uint32_t)f >> (4 * (x - 100))) & 15));   /* frame number */
    else
        *y = (uint8_t)(0x40 + (unsigned)(f * 3 + line + x) % 150);
    *c = (uint8_t)(0x80 + (int)((x * 5 + line) % 61) - 30);
}

/* frame number from the Y bytes of a frame's first line (Y first) */
static inline int64_t asyn_raw_frame_no(const uint8_t *ybytes, unsigned stride_bytes_per_pair)
{
    uint32_t f = 0;
    for (unsigned i = 0; i < 8; i++) {
        unsigned v = ybytes[(100 + i) * stride_bytes_per_pair];
        f |= (uint32_t)(((v - 0x40) / 8) & 15) << (4 * i);
    }
    return (int64_t)(int32_t)f;
}

static inline void asyn_raw_record(asyn_t *s)
{
    static uint8_t rec[PIN_ACAP_HEADER + 4096 + 64];
    static uint8_t raw[2 * 1024];
    int64_t r = (int64_t)s->rec_ctr;
    unsigned n = s->raw_pairs, plen;
    for (unsigned i = 0; i < n; i++) {
        uint8_t y, c;
        if (s->raw_pair)
            s->raw_pair(s->cuser, s->pair + i, &y, &c);
        else
            asyn_raw_pair(s, s->pair + i, &y, &c);
        if (r >= s->noise_from && r < s->noise_to) {
            y = (uint8_t)(0x30 + asyn_rnd() % 200);
            c = (uint8_t)(0x30 + asyn_rnd() % 200);
        }
        if (s->decimated) {
            raw[i] = y;
        } else {
            raw[2 * i] = s->raw_c_first ? c : y;
            raw[2 * i + 1] = s->raw_c_first ? y : c;
        }
    }
    memset(rec, 0, PIN_ACAP_HEADER);
    rec[0] = (uint8_t)(PIN_ACAP_H_RAW | PIN_ACAP_H_PAYLOAD | (s->decimated ? 1 : 0));
    unsigned rl = s->decimated ? n : 2 * n;
    int drop = asyn_in(s->rd, s->nrd, r);
    if (s->coded) {
        size_t ol = 0;
        static uint8_t ref[1024];
        const uint8_t *prev = NULL;
        pin_acap_code_cfg_t cc = s->code;
        unsigned lane0 = s->decimated ? 1 : 2;
        if (s->med) {
            int64_t st = r * (int64_t)n - (int64_t)s->ppl;
            int64_t lo = st >= 0 ? st / n : -1, hi = st >= 0 ? (st + n - 1) / n : -1;
            int ok = lo >= 0 && lo >= r - r % 64 && (unsigned)s->ppl >= n;
            for (int64_t q = lo; ok && q <= hi; q++)
                ok = s->sent[q % 64] != 0;
            if (ok) {
                for (unsigned i = 0; i < n; i++)
                    ref[i] = s->y0[(st + i) % 8192];
                prev = ref;
                cc.pred0 = 1;
            } else {
                cc.pred0 = 0;
            }
        }
        for (unsigned i = 0; i < n; i++)
            s->y0[(s->pair + i) % 8192] = raw[lane0 * i];
        s->sent[r % 64] = (uint8_t)!drop;
        if (pin_acap_code_raw(&cc, raw, rl, prev, rec + PIN_ACAP_HEADER, 4096, &ol) != 0) {
            fprintf(stderr, "asyn: encode failed\n");
            exit(2);
        }
        rec[0] |= PIN_ACAP_H_CODED;
        plen = (unsigned)ol;
    } else {
        memcpy(rec + PIN_ACAP_HEADER, raw, rl);
        plen = rl;
    }
    rec[1] = (uint8_t)s->rec_ctr;
    rec[2] = (uint8_t)(s->rec_ctr >> 8);
    rec[6] = (uint8_t)asyn_flags_of(s, r);
    s->rec_ctr++;
    asyn_record(s, rec, plen, s->pair + n, drop);
}

/* Generates until the stream reaches pair `until`. */
static inline void asyn_run(asyn_t *s, int64_t until)
{
    while (s->pair < until) {
        if (s->raw)
            asyn_raw_record(s);
        else
            asyn_line(s);
    }
}

/* ---- the --raw dump format of MarvinFpgaTool (u8 endpoint 0x82 / 0x86, 3 zero bytes, u32 LE
 * length, the transfer) ---- */

static inline void asyn_dump_packet(void *user, unsigned ep, const uint8_t *pkt, uint64_t now_ms)
{
    FILE *f = (FILE *)user;
    (void)now_ms;
    uint8_t h[8] = { (uint8_t)(ep ? 0x86 : 0x82), 0, 0, 0, PIN_FPKT_SIZE & 0xff, PIN_FPKT_SIZE >> 8, 0, 0 };
    fwrite(h, 1, 8, f);
    fwrite(pkt, 1, PIN_FPKT_SIZE, f);
}

#endif /* ANACAP_SYNTH_H */
