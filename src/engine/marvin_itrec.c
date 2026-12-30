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

/* Host side of the "dvout" playout image: OUT record writer, CIP helpers, status decoder, drain
 * parser and a C model of the FPGA's IT engine. See marvin_itrec.h and docs/reference/fpga-dv.md#the-dvout-image. */

#include "marvin_itrec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/* ------------------------------------------------------------------ CIP helpers */

/* CIP quadlet 0 (wire order): byte 0 EOH/form + SID, byte 1 DBS, byte 2 FN/QPC/SPH, byte 3 DBC;
 * quadlet 1: byte 4 EOH/form + FMT, bytes 5-7 FDF / SYT (IEC 61883-1 6.2.1). */
int marvin_itrec_cip_next_dbc(const uint8_t *pkt, size_t len, uint8_t *next_dbc)
{
    unsigned dbs, blocks;
    if (!pkt || !next_dbc || len < MARVIN_ITREC_CIP || (len & 3u) || len > MARVIN_ITREC_MAX_PACKET) return -1;
    dbs = pkt[1] ? pkt[1] : 256u;
    blocks = (unsigned)((len - MARVIN_ITREC_CIP) / (4u * dbs));
    *next_dbc = (uint8_t)(pkt[3] + blocks);
    return 0;
}

int marvin_itrec_cip_template(const uint8_t *pkt, size_t len, uint8_t out[MARVIN_ITREC_CIP])
{
    uint8_t dbc;
    if (!out || marvin_itrec_cip_next_dbc(pkt, len, &dbc) != 0) return -1;
    memcpy(out, pkt, MARVIN_ITREC_CIP);
    out[3] = dbc;
    if (!(pkt[4] & 0x20)) {        /* FMT b5 clear: the format has an SYT field (DV) */
        out[6] = 0xff;
        out[7] = 0xff;
    }
    return 0;
}

/* ------------------------------------------------------------------ writer */

void marvin_itrec_config_default(marvin_itrec_config_t *cfg)
{
    memset(cfg, 0, sizeof *cfg);
    cfg->chunk_packets = MARVIN_ITREC_DEF_CHUNK;
}

int marvin_itrec_init(marvin_itrec_writer_t *w, const marvin_itrec_config_t *cfg)
{
    marvin_itrec_config_t c;
    if (!w) return -1;
    memset(w, 0, sizeof *w);
    if (cfg) c = *cfg; else marvin_itrec_config_default(&c);
    if (c.chunk_packets == 0) c.chunk_packets = MARVIN_ITREC_DEF_CHUNK;
    if (c.chunk_packets < 1 || c.chunk_packets > MARVIN_ITREC_MAX_CHUNK || !c.on_chunk) return -1;
    w->cfg = c;
    w->chunk_bytes = (size_t)c.chunk_packets * MARVIN_ITREC_PACKET;
    w->cap = w->chunk_bytes + MARVIN_ITREC_HDR + MARVIN_ITREC_MAX_PAYLOAD;
    w->buf = (uint8_t *)malloc(w->cap);
    return w->buf ? 0 : -1;
}

void marvin_itrec_free(marvin_itrec_writer_t *w)
{
    if (!w) return;
    free(w->buf);
    w->buf = NULL;
}

void marvin_itrec_reset(marvin_itrec_writer_t *w)
{
    w->len = 0;
    w->seq = 0;
    w->next_dbc = 0;
    w->have_dbc = 0;
    w->chunk_idx = 0;
    w->records = w->chunks = w->packets = w->data_packets = w->empty_packets = w->templates = w->pad_bytes = 0;
}

static void drain(marvin_itrec_writer_t *w)
{
    while (w->len >= w->chunk_bytes) {
        int ep = (w->cfg.single_ep || (w->chunk_idx & 1u) == 0) ? MARVIN_ITREC_EP_A : MARVIN_ITREC_EP_B;
        w->cfg.on_chunk(w->cfg.user, ep, w->buf, w->chunk_bytes);
        w->len -= w->chunk_bytes;
        memmove(w->buf, w->buf + w->chunk_bytes, w->len);
        w->chunk_idx++;
        w->chunks++;
    }
}

int marvin_itrec_add_raw(marvin_itrec_writer_t *w, unsigned tag, uint8_t flags, const uint8_t *payload, size_t len)
{
    uint8_t *p;
    if (!w || !w->buf || tag > 15 || len > MARVIN_ITREC_MAX_PAYLOAD || (len && !payload && tag != MARVIN_ITREC_TAG_PAD))
        return -1;
    p = w->buf + w->len;
    p[0] = MARVIN_ITREC_MAGIC;
    p[1] = flags;
    p[2] = w->seq++;
    p[3] = (uint8_t)len;
    p[4] = (uint8_t)((tag << 4) | (len >> 8));
    if (len) {
        if (payload) memcpy(p + MARVIN_ITREC_HDR, payload, len);
        else memset(p + MARVIN_ITREC_HDR, 0, len);
    }
    w->len += MARVIN_ITREC_HDR + len;
    w->records++;
    drain(w);
    return 0;
}

int marvin_itrec_add_packet(marvin_itrec_writer_t *w, const uint8_t *pkt, size_t len)
{
    uint8_t flags;
    if (!w || len > MARVIN_ITREC_MAX_PACKET || (len & 3u) || (len && !pkt)) return -1;
    if (len == 0) {
        flags = w->have_dbc ? w->next_dbc : 0;
    } else if (marvin_itrec_cip_next_dbc(pkt, len, &flags) != 0) {
        return -1;
    }
    if (marvin_itrec_add_raw(w, MARVIN_ITREC_TAG_PACKET, flags, pkt, len) != 0) return -1;
    w->next_dbc = flags;
    w->have_dbc = 1;
    w->packets++;
    if (len > MARVIN_ITREC_CIP) w->data_packets++;
    else w->empty_packets++;
    return 0;
}

int marvin_itrec_add_template(marvin_itrec_writer_t *w, const uint8_t cip[MARVIN_ITREC_CIP])
{
    if (!cip) return -1;
    if (marvin_itrec_add_raw(w, MARVIN_ITREC_TAG_TEMPLATE, 0, cip, MARVIN_ITREC_CIP) != 0) return -1;
    w->templates++;
    return 0;
}

int marvin_itrec_flush(marvin_itrec_writer_t *w)
{
    if (!w || !w->buf) return -1;
    while (w->len != 0) {
        size_t r = w->chunk_bytes - w->len;
        size_t plen;
        if (r >= MARVIN_ITREC_HDR) {
            plen = r - MARVIN_ITREC_HDR;
            if (plen > MARVIN_ITREC_MAX_PAYLOAD) {
                size_t rest;
                plen = MARVIN_ITREC_MAX_PAYLOAD;
                rest = r - (plen + MARVIN_ITREC_HDR);
                if (rest >= 1 && rest < MARVIN_ITREC_HDR) plen -= MARVIN_ITREC_HDR;
            }
        } else {
            plen = r - MARVIN_ITREC_HDR + MARVIN_ITREC_PACKET;  /* runs into the next packet */
        }
        w->pad_bytes += MARVIN_ITREC_HDR + plen;
        if (marvin_itrec_add_raw(w, MARVIN_ITREC_TAG_PAD, 0, NULL, plen) != 0) return -1;
    }
    return 0;
}

size_t marvin_itrec_pending(const marvin_itrec_writer_t *w)
{
    return w ? w->len : 0;
}

/* ------------------------------------------------------------------ status block */

int marvin_itrec_status_decode(marvin_itrec_status_t *st, const uint8_t *regs, size_t len)
{
    const uint8_t *b = regs;
    if (!st || !regs || len < MARVIN_ITREC_STATUS_BYTES) return -1;
    memset(st, 0, sizeof *st);
    st->control = b[0x00];
    st->chunk_m1 = b[0x01];
    st->chan_tag = b[0x02];
    st->channel = b[0x02] & 0x3fu;
    st->tag = b[0x02] >> 6;
    st->speed_sy = b[0x03];
    st->speed = b[0x03] & 7u;
    st->sy = b[0x03] >> 4;
    st->status = b[0x04];
    st->on = b[0x04] & 1;
    st->framing_error = (b[0x04] >> 1) & 1;
    st->err_code = (b[0x04] >> 2) & 3;
    st->playing = (b[0x04] >> 4) & 1;
    st->pending = (b[0x04] >> 5) & 1;
    st->template_ok = (b[0x04] >> 6) & 1;
    st->block_overrun = (b[0x04] >> 7) & 1;
    st->next_assign = b[0x05] & 0xfu;
    st->next_free = b[0x05] >> 4;
    st->ring_free_quadlets = get16(b + 0x06);
    st->data_packets = get16(b + 0x08);
    st->host_empties = get16(b + 0x0a);
    st->underruns = get16(b + 0x0c);
    st->skipped = b[0x0e];             /* u8 in the built image (6f reads 0) */
    st->debt = b[0x10];
    st->wb_errors = b[0x11];
    st->last_wb = get32(b + 0x12);
    st->first_wb = get32(b + 0x16);
    st->records = get16(b + 0x1a);
    st->out_packets = get16(b + 0x1c);
    st->odd_fetches = b[0x1e];
    st->writebacks = b[0x1f];
    st->seq_expected = b[0x20];
    st->in_flight = b[0x21];
    return 0;
}

unsigned marvin_itrec_wb_event(uint32_t wb) { return (wb >> 16) & 0x1fu; }
unsigned marvin_itrec_wb_cycle(uint32_t wb) { return wb & 0x1fffu; }
unsigned marvin_itrec_wb_sec3(uint32_t wb) { return (wb >> 13) & 7u; }

int marvin_itrec_wb_is_cycle(uint32_t wb, uint32_t s)
{
    return marvin_itrec_wb_cycle(wb) == s % 8000u && marvin_itrec_wb_sec3(wb) == (s / 8000u) % 8u;
}

uint64_t marvin_itrec_extend16(uint64_t prev, uint16_t now)
{
    uint16_t lo = (uint16_t)prev;
    return prev + (uint16_t)(now - lo);
}

uint64_t marvin_itrec_extend8(uint64_t prev, uint8_t now)
{
    uint8_t lo = (uint8_t)prev;
    return prev + (uint8_t)(now - lo);
}

void marvin_itrec_status_line(const marvin_itrec_status_t *st, char *out, size_t cap)
{
    if (!out || !cap) return;
    if (!st) { out[0] = 0; return; }
    snprintf(out, cap,
             "60=%02x 64=%02x%s%s%s data %u empty %u underrun %u skipped %u debt %u wb %u (bad %u) "
             "ring free %u q in flight %u asg %u free %u rec %u out %u seq %02x%s%s",
             st->control, st->status, st->on ? " on" : " off", st->playing ? " playing" : "",
             st->template_ok ? " tpl" : "", st->data_packets, st->host_empties, st->underruns, st->skipped,
             st->debt, st->writebacks, st->wb_errors, st->ring_free_quadlets, st->in_flight,
             st->next_assign, st->next_free, st->records, st->out_packets, st->seq_expected,
             st->framing_error ? (st->err_code == MARVIN_ITREC_ERR_MAGIC ? " FRAMING(magic)" :
                                  st->err_code == MARVIN_ITREC_ERR_SEQ ? " FRAMING(seq)" :
                                  st->err_code == MARVIN_ITREC_ERR_LEN ? " FRAMING(length)" : " FRAMING")
                                : "",
             st->block_overrun ? " BLOCK-OVERRUN" : "");
}

/* ------------------------------------------------------------------ drain parser */

void marvin_itrec_drain_init(marvin_itrec_drain_t *d, marvin_itrec_rec_fn fn, void *user)
{
    memset(d, 0, sizeof *d);
    d->on_record = fn;
    d->user = user;
}

void marvin_itrec_drain_reset(marvin_itrec_drain_t *d)
{
    marvin_itrec_rec_fn fn = d->on_record;
    void *user = d->user;
    marvin_itrec_drain_init(d, fn, user);
}

static void drain_resync(marvin_itrec_drain_t *d)
{
    d->synced = 0;
    d->skip_valid = 0;
    d->hdr = 0;
    d->have = 0;
}

int marvin_itrec_drain_feed(marvin_itrec_drain_t *d, const uint8_t *rd, size_t n)
{
    unsigned waiting;
    uint16_t pops, pos;
    size_t i;
    int recs = 0, gap = 0;
    if (!d || !rd || n < 3) return -1;
    d->reads++;
    waiting = rd[0];
    pops = get16(rd + 1);
    d->waiting = waiting;
    if (!d->pops_valid) {
        d->pops_valid = 1;
        if (pops == 0) d->synced = 1;     /* GUESS: the count starts at 0 at a record boundary */
        else drain_resync(d);
    } else if (d->synced && pops != d->pops) {
        d->gaps++;
        gap = 1;
        drain_resync(d);
    }
    if (!d->synced) {
        /* committed = popped + waiting is a record boundary (records are committed whole); with 9d
         * saturated it is not known: skip this read and look again at the next */
        d->skip_valid = waiting < 255;
        d->skip_to = (uint16_t)(pops + waiting);
    }
    pos = pops;
    for (i = 3; i < n; i++) {
        uint8_t b = rd[i];
        if (!d->synced) {
            if (d->skip_valid && pos == d->skip_to) {
                d->synced = 1;
            } else {
                d->skipped++;
                pos++;
                continue;
            }
        }
        if (d->hdr == 0 && b == 0x00) {   /* pad at a record boundary: nothing was popped */
            d->pads++;
            continue;
        }
        pos++;
        d->bytes++;
        if (d->hdr == 0) {
            d->h0 = b;
            d->hdr = 1;
        } else if (d->hdr == 1) {
            d->type = d->h0 >> 4;
            d->len = ((unsigned)(d->h0 & 0x0f) << 8) | b;
            d->have = 0;
            d->hdr = 2;
            if (d->len == 0) {
                if (d->on_record) d->on_record(d->user, d->type, d->rec, 0);
                d->records++;
                recs++;
                d->hdr = 0;
            }
        } else {
            d->rec[d->have++] = b;
            if (d->have == d->len) {
                if (d->on_record) d->on_record(d->user, d->type, d->rec, d->len);
                d->records++;
                recs++;
                d->hdr = 0;
                d->have = 0;
            }
        }
    }
    if (!d->synced && d->skip_valid && pos == d->skip_to) d->synced = 1;
    d->pops = pos;
    return gap ? -2 : recs;
}

/* ------------------------------------------------------------------ FPGA IT engine model */

/* Mirrors fpga/dvout/dvout_it.v, including its register widths (review B1: an 8-bit packet counter
 * wrapped there with 341 empty packets in the ring; the model now keeps the HDL's positions):
 *   - ring positions in quadlets, index + lap (here counted modulo two rings): write position,
 *     committed position wpc, freed-up-to rp, head ap; used = wpc - rp modulo two rings; a packet is
 *     pending when ap != wpc;
 *   - per packet a header quadlet + data quadlets; a packet never crosses nor touches the ring's end
 *     (the rest of the lap is a wrap marker, freed with the packet after it);
 *   - blocks: infl (5 bits, saturating at 31) assigned and not freed; only a status writeback with
 *     event ack_complete frees (rp = the block's end) and advances `done`; others count in 71;
 *   - underruns before a template arrived are zero-length (as reg 60 b2);
 *   - counters u16 / u8 as in the image; registers the image reads as 0 read 0 here too. */
#define RING_Q       (MARVIN_ITREC_RING_BYTES / 4u)  /* 1280 quadlets */
#define POS_DIFF(a, b) (((a) + 2u * RING_Q - (b)) % (2u * RING_Q))
#define RING_ENTRIES RING_Q        /* at most this many packets (a zero-length one costs 1 quadlet) */

typedef struct {
    unsigned len;                  /* wire bytes */
    uint32_t end;                  /* ring position after the packet (modulo two rings) */
    uint8_t flags;
    long host_index;
    uint8_t data[MARVIN_ITREC_MAX_PACKET];
} ring_ent_t;

typedef struct {
    int underrun;
    long ent;                      /* ring entry index (absolute), -1 underrun */
    uint32_t end;                  /* the block's end: rp after its writeback */
    marvin_itrec_wire_t wire;
} blk_t;

enum { P_H0, P_H1, P_H2, P_H3, P_H4, P_WAIT, P_PAY };

struct marvin_itrec_model {
    marvin_itrec_model_config_t cfg;
    uint8_t control, chan_reg, speed_reg;
    /* OUT side */
    uint8_t *q[2];
    size_t qlen[2], qcap[2], qoff[2];
    int cur;
    size_t chunk_left;
    uint64_t bytes_in;
    int pst;
    uint8_t flags, lo, seq_exp;
    unsigned tag, plen, got;
    uint8_t pay[MARVIN_ITREC_MAX_PAYLOAD];
    int err, err_code;
    /* ring */
    ring_ent_t *ring;
    long r_head, r_pend, r_tail;   /* entry indices: freed below head, taken below pend, written below tail */
    uint32_t wpos, wpc, rp, ap;
    long host_count;
    uint8_t tpl[MARVIN_ITREC_CIP];
    int tpl_ok;
    /* blocks */
    blk_t inflight[MARVIN_ITREC_BLOCKS];  /* assigned, not yet transmitted */
    unsigned n_inflight;
    unsigned asg, done, infl;           /* infl: 5 bits, saturating */
    int playing, overrun, first_seen;
    uint8_t last_flags;
    uint16_t data_pk, underruns, first_ts;
    uint8_t debt, skipped, n_bad, n_odd;
    uint32_t cycle;                /* cycle of the next transmission */
};

marvin_itrec_model_t *marvin_itrec_model_new(const marvin_itrec_model_config_t *cfg)
{
    marvin_itrec_model_t *m;
    if (!cfg) return NULL;
    m = (marvin_itrec_model_t *)calloc(1, sizeof *m);
    if (!m) return NULL;
    m->cfg = *cfg;
    if (m->cfg.chunk_packets == 0) m->cfg.chunk_packets = MARVIN_ITREC_DEF_CHUNK;
    if (m->cfg.fetch_ahead == 0) m->cfg.fetch_ahead = 2;
    if (m->cfg.chunk_packets < 1 || m->cfg.chunk_packets > MARVIN_ITREC_MAX_CHUNK || m->cfg.fetch_ahead < 0 ||
        m->cfg.fetch_ahead > MARVIN_ITREC_BLOCKS - 2) {
        free(m);
        return NULL;
    }
    m->ring = (ring_ent_t *)calloc(RING_ENTRIES, sizeof *m->ring);
    if (!m->ring) {
        free(m);
        return NULL;
    }
    m->chan_reg = 0x7f;
    marvin_itrec_model_reset(m, cfg->control);
    return m;
}

void marvin_itrec_model_free(marvin_itrec_model_t *m)
{
    if (!m) return;
    free(m->q[0]);
    free(m->q[1]);
    free(m->ring);
    free(m);
}

void marvin_itrec_model_reset(marvin_itrec_model_t *m, uint8_t control)
{
    uint8_t *q0 = m->q[0], *q1 = m->q[1];
    size_t c0 = m->qcap[0], c1 = m->qcap[1];
    ring_ent_t *ring = m->ring;
    marvin_itrec_model_config_t cfg = m->cfg;
    uint8_t chan = m->chan_reg, speed = m->speed_reg;
    memset(m, 0, sizeof *m);
    m->cfg = cfg;
    m->q[0] = q0; m->q[1] = q1; m->qcap[0] = c0; m->qcap[1] = c1;
    m->ring = ring;
    m->chan_reg = chan;
    m->speed_reg = speed;
    m->control = control;
    m->chunk_left = (size_t)cfg.chunk_packets * MARVIN_ITREC_PACKET;
    m->pst = P_H0;
    m->cycle = cfg.start_cycle;
}

static uint32_t ring_used_q(const marvin_itrec_model_t *m)
{
    return POS_DIFF(m->wpc, m->rp);
}

/* the writer's W_IDLE / W_WAIT: quadlets this packet needs (+ the wrap marker's rest of the lap) */
static uint32_t ring_need(const marvin_itrec_model_t *m, unsigned len, int *wrap)
{
    uint32_t nq1 = 1u + len / 4u, idx = m->wpos % RING_Q;
    *wrap = idx + nq1 >= RING_Q;
    return *wrap ? (RING_Q - idx) + nq1 : nq1;
}

static int ring_fits(const marvin_itrec_model_t *m, unsigned len)
{
    int wrap;
    return RING_Q - ring_used_q(m) >= ring_need(m, len, &wrap) && (unsigned long)(m->r_tail - m->r_head) < RING_ENTRIES;
}

static void ring_push(marvin_itrec_model_t *m)
{
    ring_ent_t *e = &m->ring[m->r_tail % RING_ENTRIES];
    int wrap;
    ring_need(m, m->plen, &wrap);
    if (wrap) m->wpos = m->wpos < RING_Q ? RING_Q : 0;   /* the next lap, index 0 */
    m->wpos += 1u + m->plen / 4u;
    m->wpc = m->wpos;
    e->len = m->plen;
    e->end = m->wpc;
    e->flags = m->flags;
    e->host_index = m->host_count++;
    memcpy(e->data, m->pay, m->plen);
    m->r_tail++;
}

static void parse_fail(marvin_itrec_model_t *m, int code)
{
    m->err = 1;
    m->err_code = code;
}

/* rec_out + the writer: returns 0 when the byte could not be taken (back-pressure) */
static int parse_byte(marvin_itrec_model_t *m, uint8_t b)
{
    if (m->err) return 1;
    switch (m->pst) {
    case P_H0:
        if (b == MARVIN_ITREC_MAGIC) m->pst = P_H1;
        else parse_fail(m, MARVIN_ITREC_ERR_MAGIC);
        return 1;
    case P_H1:
        m->flags = b;
        m->pst = P_H2;
        return 1;
    case P_H2:
        if (b == m->seq_exp) m->pst = P_H3;
        else parse_fail(m, MARVIN_ITREC_ERR_SEQ);
        return 1;
    case P_H3:
        m->lo = b;
        m->pst = P_H4;
        return 1;
    case P_H4:
        m->plen = (((unsigned)b & 0x0f) << 8) | m->lo;
        m->tag = b >> 4;
        m->got = 0;
        m->seq_exp++;
        if (m->tag == MARVIN_ITREC_TAG_PACKET && ((m->plen & 3u) || m->plen > MARVIN_ITREC_MAX_PACKET)) {
            parse_fail(m, MARVIN_ITREC_ERR_LEN);
            return 1;
        }
        if (m->tag == MARVIN_ITREC_TAG_TEMPLATE && m->plen != MARVIN_ITREC_CIP) {
            parse_fail(m, MARVIN_ITREC_ERR_LEN);  /* as the HDL: err3, code 3 */
            return 1;
        }
        m->pst = m->tag == MARVIN_ITREC_TAG_PACKET ? P_WAIT : P_PAY;
        if (m->pst == P_PAY && m->plen == 0) m->pst = P_H0;
        return 1;
    case P_WAIT:
        /* the whole record must fit in the ring before its payload is read */
        if (!ring_fits(m, m->plen)) return 0;
        m->pst = P_PAY;   /* plen > 0 here: pump() completes zero-length records itself */
        /* fall through */
    default:
        m->pay[m->got++] = b;
        if (m->got == m->plen) {
            if (m->tag == MARVIN_ITREC_TAG_PACKET) ring_push(m);
            else if (m->tag == MARVIN_ITREC_TAG_TEMPLATE) {
                memcpy(m->tpl, m->pay, MARVIN_ITREC_CIP);
                m->tpl_ok = 1;
                if (!m->playing) m->last_flags = m->tpl[3];   /* the template's own DBC until a packet */
            }
            m->pst = P_H0;
        }
        return 1;
    }
}

static void pump(marvin_itrec_model_t *m)
{
    size_t chunk_bytes = (size_t)m->cfg.chunk_packets * MARVIN_ITREC_PACKET;
    int single = (m->control & MARVIN_ITREC_CTRL_EP2_ONLY) != 0;
    if (!(m->control & MARVIN_ITREC_CTRL_ON)) return;
    for (;;) {
        int e = single ? 0 : m->cur;
        size_t avail = m->qlen[e] - m->qoff[e];
        /* a zero-length packet record completes on the next byte's arrival check */
        if (m->pst == P_WAIT && m->plen == 0 && ring_fits(m, 0)) {
            ring_push(m);
            m->pst = P_H0;
            continue;
        }
        if (avail == 0) break;
        if (!parse_byte(m, m->q[e][m->qoff[e]])) break;
        m->qoff[e]++;
        m->bytes_in++;
        if (--m->chunk_left == 0) {
            m->chunk_left = chunk_bytes;
            if (!single) m->cur ^= 1;
        }
    }
    for (int e = 0; e < 2; e++)
        if (m->qoff[e] == m->qlen[e]) m->qoff[e] = m->qlen[e] = 0;
}

int marvin_itrec_model_feed(marvin_itrec_model_t *m, int ep, const uint8_t *data, size_t len)
{
    int e;
    if (!m) return -1;
    if (ep == MARVIN_ITREC_EP_A) e = 0;
    else if (ep == MARVIN_ITREC_EP_B && !(m->control & MARVIN_ITREC_CTRL_EP2_ONLY)) e = 1;
    else return -1;
    if (len % MARVIN_ITREC_PACKET != 0 || (len && !data)) return -1;
    if (m->qlen[e] + len > m->qcap[e]) {
        size_t nc = m->qcap[e] ? m->qcap[e] : 16384;
        uint8_t *nb;
        if (m->qoff[e]) {
            memmove(m->q[e], m->q[e] + m->qoff[e], m->qlen[e] - m->qoff[e]);
            m->qlen[e] -= m->qoff[e];
            m->qoff[e] = 0;
        }
        while (nc < m->qlen[e] + len) nc *= 2;
        if (nc > m->qcap[e]) {
            nb = (uint8_t *)realloc(m->q[e], nc);
            if (!nb) return -1;
            m->q[e] = nb;
            m->qcap[e] = nc;
        }
    }
    if (len) memcpy(m->q[e] + m->qlen[e], data, len);
    m->qlen[e] += len;
    pump(m);
    return 0;
}

size_t marvin_itrec_model_queued(const marvin_itrec_model_t *m)
{
    return m ? (m->qlen[0] - m->qoff[0]) + (m->qlen[1] - m->qoff[1]) : 0;
}

static int is_empty_len(unsigned len)
{
    return len <= MARVIN_ITREC_CIP;  /* h_nq <= 2 in the HDL: 0 or 8 bytes */
}

/* The block decision at the FW3226's first read of block asg (the HDL's assign_now; its skip_now
 * drops host empties at the head while the debt is above 0, before the assignment). */
static void assign(marvin_itrec_model_t *m)
{
    blk_t *b;
    if (m->n_inflight >= MARVIN_ITREC_BLOCKS) {
        m->overrun = 1;
        return;
    }
    if (m->infl == MARVIN_ITREC_BLOCKS) m->overrun = 1;
    b = &m->inflight[m->n_inflight++];
    memset(b, 0, sizeof *b);
    while (m->debt > 0 && (m->control & MARVIN_ITREC_CTRL_REPAY) && m->ap != m->wpc &&
           is_empty_len(m->ring[m->r_pend % RING_ENTRIES].len)) {
        m->ap = m->ring[m->r_pend % RING_ENTRIES].end;   /* dropped: freed with the next freed block */
        m->r_pend++;
        m->skipped++;                   /* u8, wraps as reg 6e */
        m->debt--;
    }
    if (m->ap != m->wpc) {
        ring_ent_t *e = &m->ring[m->r_pend % RING_ENTRIES];
        b->ent = m->r_pend++;
        b->end = e->end;
        m->ap = e->end;
        b->wire.len = e->len;
        memcpy(b->wire.data, e->data, e->len);
        b->wire.host_index = e->host_index;
        m->playing = 1;
        if (e->len > MARVIN_ITREC_CIP) m->data_pk++;
        m->last_flags = e->flags;
    } else {
        b->underrun = 1;
        b->ent = -1;
        b->end = m->ap;
        b->wire.underrun = 1;
        b->wire.host_index = -1;
        if (m->playing) {
            m->underruns++;
            if (m->debt < 255) m->debt++;
        }
        if ((m->control & MARVIN_ITREC_CTRL_ZERO_LEN) || !m->tpl_ok) {
            b->wire.len = 0;            /* no CIP of zeros before the template arrived */
        } else {
            b->wire.len = MARVIN_ITREC_CIP;
            memcpy(b->wire.data, m->tpl, MARVIN_ITREC_CIP);
            b->wire.data[3] = m->last_flags;
        }
    }
    if (m->infl < 31) m->infl++;
    m->asg = (m->asg + 1) % MARVIN_ITREC_BLOCKS;
}

void marvin_itrec_model_cycle(marvin_itrec_model_t *m, marvin_itrec_wire_t *out)
{
    blk_t b;
    unsigned ev;
    if (!m || !out) return;
    memset(out, 0, sizeof *out);
    out->host_index = -1;
    if (!(m->control & MARVIN_ITREC_CTRL_ON)) {
        out->underrun = 1;
        out->cycle = m->cycle;
        return;
    }
    pump(m);
    while (m->n_inflight < (unsigned)m->cfg.fetch_ahead + 1u) assign(m);
    b = m->inflight[0];
    memmove(&m->inflight[0], &m->inflight[1], (m->n_inflight - 1) * sizeof m->inflight[0]);
    m->n_inflight--;
    *out = b.wire;
    out->cycle = m->cycle;
    /* the status writeback of the block (unless the knob says the FW3226 writes none) */
    ev = m->cfg.wb_event ? m->cfg.wb_event : MARVIN_ITREC_EVT_ACK_COMPLETE;
    if (!m->cfg.no_status) {
        if (ev != MARVIN_ITREC_EVT_ACK_COMPLETE) {
            if (m->n_bad != 0xff) m->n_bad++;
        } else {
            uint32_t n = (m->asg - m->n_inflight - 1u - m->done) % MARVIN_ITREC_BLOCKS;  /* this block - done */
            if (n < m->infl) {
                m->infl -= n + 1u;
                m->rp = b.end;
                while (m->r_head < m->r_pend && POS_DIFF(m->rp, m->ring[m->r_head % RING_ENTRIES].end) < RING_Q)
                    m->r_head++;        /* entries up to rp freed (their slots reusable) */
                m->done = (m->done + n + 1u) % MARVIN_ITREC_BLOCKS;
                if (!b.underrun && !m->first_seen) {   /* the first block that took a host packet (e_data) */
                    m->first_seen = 1;
                    m->first_ts = (uint16_t)((((m->cycle / 8000u) & 7u) << 13) | (m->cycle % 8000u));
                }
            } else if (m->n_odd != 0xff) {
                m->n_odd++;
            }
        }
    }
    m->cycle = (m->cycle + 1) % (128u * 8000u);
    pump(m);
}

void marvin_itrec_model_regs(const marvin_itrec_model_t *m, uint8_t r[MARVIN_ITREC_STATUS_BYTES])
{
    memset(r, 0, MARVIN_ITREC_STATUS_BYTES);
    if (!m) return;
    /* the HDL's register mux (dvout_it.v): 61-63 write-only (read 0); 6a-6b, 6f, 72-75, 79-7d, 7f read 0 */
    r[0x00] = m->control;
    r[0x04] = (uint8_t)((m->control & MARVIN_ITREC_CTRL_ON ? MARVIN_ITREC_ST_ON : 0) |
                        (m->err ? MARVIN_ITREC_ST_FRAMING | (m->err_code << MARVIN_ITREC_ST_ERR_SHIFT) : 0) |
                        (m->playing ? MARVIN_ITREC_ST_PLAYING : 0) | (m->ap != m->wpc ? MARVIN_ITREC_ST_PENDING : 0) |
                        (m->tpl_ok ? MARVIN_ITREC_ST_TEMPLATE : 0) | (m->overrun ? MARVIN_ITREC_ST_OVERRUN : 0));
    r[0x05] = (uint8_t)((m->done << 4) | m->asg);
    put16(r + 0x06, (uint16_t)(RING_Q - ring_used_q(m)));
    put16(r + 0x08, m->data_pk);
    put16(r + 0x0c, m->underruns);
    r[0x0e] = m->skipped;
    r[0x10] = m->debt;
    r[0x11] = m->n_bad;
    put16(r + 0x16, m->first_ts);
    r[0x18] = (uint8_t)m->first_seen;
    r[0x1e] = m->n_odd;
    r[0x20] = m->seq_exp;
    r[0x21] = (uint8_t)m->infl;
}
