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

/* Host side of the "aplay" playout image: record writer, timeline helpers, status decoder and a
 * C model of the FPGA's OUT path. See marvin_aplay.h and docs/reference/fpga-aplay.md. */

#include "marvin_aplay.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ------------------------------------------------------------------ writer */

void marvin_aplay_config_default(marvin_aplay_config_t *cfg)
{
    memset(cfg, 0, sizeof *cfg);
    cfg->chunk_packets = MARVIN_APLAY_DEF_CHUNK;
    cfg->vcode = 1;
}

int marvin_aplay_init(marvin_aplay_writer_t *w, const marvin_aplay_config_t *cfg)
{
    marvin_aplay_config_t c;
    if (!w) return -1;
    memset(w, 0, sizeof *w);
    if (cfg) c = *cfg; else marvin_aplay_config_default(&c);
    if (c.chunk_packets == 0) c.chunk_packets = MARVIN_APLAY_DEF_CHUNK;
    if (c.chunk_packets < 1 || c.chunk_packets > MARVIN_APLAY_MAX_CHUNK || !c.on_chunk) return -1;
    w->cfg = c;
    w->chunk_bytes = (size_t)c.chunk_packets * MARVIN_APLAY_PACKET;
    w->venc.allow_2d = 1;
    marvin_aplay_venc_reset(&w->venc);
    /* between calls len < chunk_bytes; one more record always fits */
    w->cap = w->chunk_bytes + MARVIN_APLAY_HDR + MARVIN_APLAY_MAX_PAYLOAD;
    w->buf = (uint8_t *)malloc(w->cap);
    if (!w->buf) return -1;
    return 0;
}

void marvin_aplay_free(marvin_aplay_writer_t *w)
{
    if (!w) return;
    free(w->buf);
    w->buf = NULL;
}

void marvin_aplay_reset(marvin_aplay_writer_t *w)
{
    w->len = 0;
    w->seq = 0;
    w->chunk_idx = 0;
    w->records = 0;
    w->chunks = 0;
    marvin_aplay_venc_reset(&w->venc);
}

static void drain(marvin_aplay_writer_t *w)
{
    while (w->len >= w->chunk_bytes) {
        int ep = (w->cfg.single_ep || (w->chunk_idx & 1u) == 0) ? MARVIN_APLAY_EP_A : MARVIN_APLAY_EP_B;
        w->cfg.on_chunk(w->cfg.user, ep, w->buf, w->chunk_bytes);
        w->len -= w->chunk_bytes;
        memmove(w->buf, w->buf + w->chunk_bytes, w->len);
        w->chunk_idx++;
        w->chunks++;
    }
}

/* header + (prefix of pre_n bytes) + body of n bytes; total payload pre_n + n */
static int put_record(marvin_aplay_writer_t *w, unsigned tag, const uint8_t *pre, size_t pre_n,
                      const uint8_t *body, size_t n, int clip)
{
    size_t plen = pre_n + n;
    uint8_t *p;
    if (!w->buf || tag > 15 || plen > MARVIN_APLAY_MAX_PAYLOAD) return -1;
    p = w->buf + w->len;
    p[0] = MARVIN_APLAY_MAGIC;
    p[1] = 0;
    p[2] = w->seq++;
    p[3] = (uint8_t)plen;
    p[4] = (uint8_t)((tag << 4) | (plen >> 8));
    if (pre_n) memcpy(p + MARVIN_APLAY_HDR, pre, pre_n);
    if (n) {
        uint8_t *d = p + MARVIN_APLAY_HDR + pre_n;
        if (body) memcpy(d, body, n); else memset(d, 0, n);
        if (clip) {
            size_t i;
            for (i = 0; i < n; i++) {
                if (d[i] == 0x00) d[i] = 0x01;
                else if (d[i] == 0xFF) d[i] = 0xFE;
            }
        }
    }
    w->len += MARVIN_APLAY_HDR + plen;
    w->records++;
    drain(w);
    return 0;
}

int marvin_aplay_add_line(marvin_aplay_writer_t *w, uint32_t tl, const int16_t *lr, size_t n_samples,
                          const uint8_t *pixels, size_t n_pixels)
{
    uint8_t t[MARVIN_APLAY_LINE_HDR + 4 * MARVIN_APLAY_REC_MAX_SAMPLES];
    size_t i;
    if (n_samples > MARVIN_APLAY_REC_MAX_SAMPLES || n_pixels > MARVIN_APLAY_LINE_BYTES) return -1;
    if ((n_samples && !lr) || (n_pixels && !pixels)) return -1;
    if (MARVIN_APLAY_LINE_HDR + 4 * n_samples + n_pixels > MARVIN_APLAY_MAX_PAYLOAD) return -1;
    put_u32(t, tl);
    t[4] = (uint8_t)n_samples;
    t[5] = 0;
    for (i = 0; i < 2 * n_samples; i++) {
        t[MARVIN_APLAY_LINE_HDR + 2 * i] = (uint8_t)((uint16_t)lr[i] & 0xff);
        t[MARVIN_APLAY_LINE_HDR + 2 * i + 1] = (uint8_t)((uint16_t)lr[i] >> 8);
    }
    if (w->cfg.vcode && n_pixels) {
        /* a coded line is never longer than the raw one (else it goes raw) */
        int coding;
        size_t n = marvin_aplay_venc_line(&w->venc, pixels, n_pixels, w->vtmp, &coding);
        t[5] = (uint8_t)coding;
        return put_record(w, MARVIN_APLAY_TAG_LINE, t, MARVIN_APLAY_LINE_HDR + 4 * n_samples, w->vtmp, n, 0);
    }
    if (n_pixels) {             /* coding off: counted as raw lines (the same counters) */
        size_t n = n_pixels > MARVIN_APLAY_LINE_BYTES ? MARVIN_APLAY_LINE_BYTES : n_pixels;
        w->venc.bytes_video += n;
        w->venc.bytes_coded += n;
        w->venc.lines_raw++;
    }
    return put_record(w, MARVIN_APLAY_TAG_LINE, t, MARVIN_APLAY_LINE_HDR + 4 * n_samples, pixels,
                      n_pixels, w->cfg.clip);
}

int marvin_aplay_add_raw(marvin_aplay_writer_t *w, unsigned tag, const uint8_t *payload, size_t len)
{
    if (len && !payload) return -1;
    /* a line record made by hand may change the FPGA's reference line: the coder forgets it */
    if (tag == MARVIN_APLAY_TAG_LINE) w->venc.ref_known = 0;
    return put_record(w, tag, NULL, 0, payload, len, 0);
}

int marvin_aplay_flush(marvin_aplay_writer_t *w)
{
    if (!w->buf) return -1;
    while (w->len != 0) {
        size_t r = w->chunk_bytes - w->len;   /* 1..chunk_bytes, bytes left in this chunk */
        size_t plen;
        if (r >= MARVIN_APLAY_HDR) {
            plen = r - MARVIN_APLAY_HDR;
            if (plen > MARVIN_APLAY_MAX_PAYLOAD) {
                size_t rest;
                plen = MARVIN_APLAY_MAX_PAYLOAD;
                rest = r - (plen + MARVIN_APLAY_HDR);
                /* a 1..4 byte tail cannot hold a pad: shorten this one so >= 5 are left */
                if (rest >= 1 && rest < MARVIN_APLAY_HDR) plen -= MARVIN_APLAY_HDR;
            }
        } else {
            plen = r - MARVIN_APLAY_HDR + MARVIN_APLAY_PACKET;  /* runs into the next packet */
        }
        if (put_record(w, MARVIN_APLAY_TAG_PAD, NULL, 0, NULL, plen, 0) != 0) return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ timeline */

uint32_t marvin_aplay_lpf(int ntsc)
{
    return ntsc ? MARVIN_APLAY_LPF_NTSC : MARVIN_APLAY_LPF_PAL;
}

marvin_aplay_window_t marvin_aplay_default_window(int ntsc)
{
    marvin_aplay_window_t w;
    if (ntsc) {
        w.first[0] = 23; w.last[0] = 262; w.first[1] = 285; w.last[1] = 524;
    } else {
        w.first[0] = 23; w.last[0] = 310; w.first[1] = 336; w.last[1] = 623;
    }
    return w;
}

uint32_t marvin_aplay_tl(int ntsc, uint32_t frame, uint32_t line_1based)
{
    return frame * marvin_aplay_lpf(ntsc) + (line_1based - 1);
}

unsigned marvin_aplay_window_lines(const marvin_aplay_window_t *win, int field)
{
    if (!win || (field != 0 && field != 1)) return 0;
    if (win->last[field] < win->first[field]) return 0;
    return (unsigned)(win->last[field] - win->first[field]) + 1;
}

int marvin_aplay_content_tl(int ntsc, const marvin_aplay_window_t *win, uint32_t frame, int field,
                            unsigned idx, uint32_t *tl)
{
    if (!win || !tl || idx >= marvin_aplay_window_lines(win, field)) return -1;
    *tl = marvin_aplay_tl(ntsc, frame, (uint32_t)win->first[field] + idx);
    return 0;
}

uint64_t marvin_aplay_sample_index(int ntsc, uint64_t tl)
{
    return tl * (ntsc ? 3432u : 3456u) / 1125u;
}

unsigned marvin_aplay_line_samples(int ntsc, uint64_t tl)
{
    return (unsigned)(marvin_aplay_sample_index(ntsc, tl + 1) - marvin_aplay_sample_index(ntsc, tl));
}

uint32_t marvin_aplay_audio_index(int ntsc, uint32_t frame)
{
    return (uint32_t)marvin_aplay_sample_index(ntsc, (uint64_t)frame * marvin_aplay_lpf(ntsc));
}

/* ------------------------------------------------------------------ pixel bus interlock */

int marvin_aplay_pixoe_allowed(uint8_t saa_reg11_readback)
{
    return (saa_reg11_readback & 0x08) ? 0 : 1;
}

int marvin_aplay_check_ctrl_write(uint8_t new_ctrl20, uint8_t saa_reg11_readback)
{
    if ((new_ctrl20 & MARVIN_APLAY_CTRL_PIXOE) && !marvin_aplay_pixoe_allowed(saa_reg11_readback))
        return -1;
    return 0;
}

int marvin_aplay_check_saa_write(uint8_t reg, uint8_t value, uint8_t ctrl20_readback)
{
    if (reg == MARVIN_APLAY_SAA_REG_OUTCTL && (value & 0x08) && (ctrl20_readback & MARVIN_APLAY_CTRL_PIXOE))
        return -1;
    return 0;
}

static void guard_why(char *why, size_t whylen, const char *msg, uint8_t v)
{
    if (why && whylen)
        snprintf(why, whylen, msg, v);
}

int marvin_aplay_guard_fpga_write(uint8_t reg, const uint8_t *b, unsigned n, const marvin_aplay_guard_io_t *io,
                                  char *why, size_t whylen)
{
    if (why && whylen)
        why[0] = 0;
    if (!b || reg > MARVIN_APLAY_REG_CTRL || (unsigned)reg + n <= MARVIN_APLAY_REG_CTRL)
        return MARVIN_APLAY_GUARD_OK;              /* reg 0x20 not written */
    uint8_t ctrl = b[MARVIN_APLAY_REG_CTRL - reg];
    if (!(ctrl & MARVIN_APLAY_CTRL_PIXOE))
        return MARVIN_APLAY_GUARD_OK;
    uint8_t saa = 0;
    if (!io || !io->read_saa11 || io->read_saa11(io->user, &saa) != 0) {
        guard_why(why, whylen, "aplay interlock: reg 20 = %02x sets PIXOE, but SAA7113 0x11 could not be read "
                  "back; not written", ctrl);
        return MARVIN_APLAY_GUARD_NO_READ;
    }
    if (marvin_aplay_check_ctrl_write(ctrl, saa) != 0) {
        if (why && whylen)
            snprintf(why, whylen, "aplay interlock: reg 20 = %02x sets PIXOE while SAA7113 0x11 reads %02x (bit 3, "
                     "VPO on: both would drive the pixel bus); write 4a 11 with bit 3 clear first; not written",
                     ctrl, saa);
        return MARVIN_APLAY_GUARD_REFUSED;
    }
    return MARVIN_APLAY_GUARD_OK;
}

int marvin_aplay_guard_saa_write(uint8_t sub, const uint8_t *b, unsigned n, const marvin_aplay_guard_io_t *io,
                                 char *why, size_t whylen)
{
    if (why && whylen)
        why[0] = 0;
    if (!b || sub > MARVIN_APLAY_SAA_REG_OUTCTL || (unsigned)sub + n <= MARVIN_APLAY_SAA_REG_OUTCTL)
        return MARVIN_APLAY_GUARD_OK;
    uint8_t v = b[MARVIN_APLAY_SAA_REG_OUTCTL - sub];
    if (!(v & 0x08))
        return MARVIN_APLAY_GUARD_OK;
    uint8_t ctrl = 0;
    if (!io || !io->read_ctrl20 || io->read_ctrl20(io->user, &ctrl) != 0) {
        guard_why(why, whylen, "aplay interlock: SAA7113 0x11 = %02x turns VPO on, but FPGA reg 20 could not be "
                  "read back; not written", v);
        return MARVIN_APLAY_GUARD_NO_READ;
    }
    if (marvin_aplay_check_saa_write(MARVIN_APLAY_SAA_REG_OUTCTL, v, ctrl) != 0) {
        if (why && whylen)
            snprintf(why, whylen, "aplay interlock: SAA7113 0x11 = %02x turns VPO on while FPGA reg 20 reads %02x "
                     "(PIXOE on: both would drive the pixel bus); wr 20 with b1 clear first; not written", v, ctrl);
        return MARVIN_APLAY_GUARD_REFUSED;
    }
    return MARVIN_APLAY_GUARD_OK;
}

int marvin_aplay_guard_codec_reset(const marvin_aplay_guard_io_t *io, char *why, size_t whylen)
{
    if (why && whylen)
        why[0] = 0;
    uint8_t ctrl = 0;
    if (!io || !io->read_ctrl20 || io->read_ctrl20(io->user, &ctrl) != 0) {
        if (why && whylen)
            snprintf(why, whylen, "aplay interlock: the codec reset line changes only with reg 20 b4 = 0, and reg 20 "
                     "could not be read back; not changed");
        return MARVIN_APLAY_GUARD_NO_READ;
    }
    if (ctrl & MARVIN_APLAY_CTRL_AC) {
        guard_why(why, whylen, "aplay interlock: reg 20 reads %02x (b4, AC-link on): clear b4 (wr 20 with b4 = 0) "
                  "before the codec reset line changes; not changed", ctrl);
        return MARVIN_APLAY_GUARD_REFUSED;
    }
    return MARVIN_APLAY_GUARD_OK;
}

/* ------------------------------------------------------------------ status */

int marvin_aplay_status_decode(marvin_aplay_status_t *st, const uint8_t *b, size_t len)
{
    if (!st || !b || len < MARVIN_APLAY_STATUS_BYTES) return -1;
    if (b[0] != 1) return -2;
    memset(st, 0, sizeof *st);
    st->version = b[0];
    st->flags = b[1];
    st->playing = b[1] & 1;
    st->framing_error = (b[1] >> 1) & 1;
    st->err_code = (b[1] >> 2) & 3;
    st->ntsc = (b[1] >> 4) & 1;
    st->codec_ready = (b[1] >> 5) & 1;
    st->pixoe = (b[1] >> 6) & 1;
    st->field = (b[1] >> 7) & 1;
    st->seq_next = b[2];
    st->lines_queued = b[3] & 3u;
    st->line_on_screen = (b[3] >> 4) & 1;
    st->tl = get_u32(b + 4);
    st->s = get_u32(b + 8);
    st->lines_played = get_u32(b + 12);
    st->lines_underrun = get_u32(b + 16);
    st->lines_early = get_u32(b + 20);
    st->lines_late = get_u32(b + 24);
    st->audio_empty = get_u32(b + 28);
    st->audio_filled = get_u32(b + 32);
    st->records = get_u32(b + 36);
    st->out_packets = get_u32(b + 40);
    st->audio_fifo = (uint16_t)(b[44] | (b[45] << 8));
    return 0;
}

/* ------------------------------------------------------------------ FPGA model */

enum { M_H0, M_H1, M_H2, M_H3, M_H4, M_PAY };

int marvin_aplay_model_init(marvin_aplay_model_t *m, const marvin_aplay_model_config_t *cfg)
{
    if (!m || !cfg) return -1;
    memset(m, 0, sizeof *m);
    m->cfg = *cfg;
    if (m->cfg.chunk_packets == 0) m->cfg.chunk_packets = MARVIN_APLAY_DEF_CHUNK;
    if (m->cfg.chunk_packets < 1 || m->cfg.chunk_packets > MARVIN_APLAY_MAX_CHUNK) return -1;
    marvin_aplay_model_reset(m);
    return 0;
}

void marvin_aplay_model_free(marvin_aplay_model_t *m)
{
    int i;
    if (!m) return;
    for (i = 0; i < 2; i++) {
        free(m->q[i]);
        m->q[i] = NULL;
        m->qlen[i] = m->qcap[i] = m->qoff[i] = 0;
    }
}

void marvin_aplay_model_reset(marvin_aplay_model_t *m)
{
    int i;
    for (i = 0; i < 2; i++) m->qlen[i] = m->qoff[i] = 0;
    m->cur = 0;
    m->chunk_left = (size_t)m->cfg.chunk_packets * MARVIN_APLAY_PACKET;
    m->st = M_H0;
    m->err = m->err_code = 0;
    m->seq_exp = 0;
    m->rec_count = 0;
    m->bytes_in = 0;
}

static void dispatch(marvin_aplay_model_t *m)
{
    const uint8_t *p = m->pay;
    unsigned len = m->plen;
    if (m->tag == MARVIN_APLAY_TAG_LINE && len >= MARVIN_APLAY_LINE_HDR) {
        size_t ns = p[4], i, nv, vb;
        /* as the image: samples cut short by the record's end leave no video bytes */
        int cut = MARVIN_APLAY_LINE_HDR + 4 * ns > len;
        if (cut) ns = (len - MARVIN_APLAY_LINE_HDR) / 4;
        vb = cut ? 0 : len - MARVIN_APLAY_LINE_HDR - 4 * ns;  /* video bytes in the record */
        nv = vb;
        if (nv > MARVIN_APLAY_LINE_BYTES) nv = MARVIN_APLAY_LINE_BYTES;
        for (i = 0; i < 2 * ns; i++)
            m->smp[i] = (int16_t)(uint16_t)(p[MARVIN_APLAY_LINE_HDR + 2 * i] |
                                            (p[MARVIN_APLAY_LINE_HDR + 2 * i + 1] << 8));
        {
            const uint8_t *v = p + MARVIN_APLAY_LINE_HDR + 4 * ns;
            int coding = p[5] & MARVIN_APLAY_LINE_CODING_MASK;
            if (coding == MARVIN_APLAY_LINE_CODING_RAW) {
                for (i = 0; i < nv; i++)
                    m->pix[i] = v[i] == 0x00 ? 0x01 : (v[i] == 0xFF ? 0xFE : v[i]);
                marvin_aplay_vdec_raw(&m->vdec, m->pix, nv);
            } else if (coding != 3 && vb) {
                nv = marvin_aplay_vdec_line(&m->vdec, coding, v, vb, m->pix);
                m->lines_coded++;
            } else {
                nv = 0;               /* reserved coding / no video: black, reference unchanged */
            }
        }
        if (m->cfg.on_line) m->cfg.on_line(m->cfg.user, get_u32(p), m->smp, ns, m->pix, nv);
    }
}

/* rec_out.v, one byte */
static void parse_byte(marvin_aplay_model_t *m, uint8_t b)
{
    if (m->err) return;
    switch (m->st) {
    case M_H0:
        if (b == MARVIN_APLAY_MAGIC) m->st = M_H1;
        else { m->err = 1; m->err_code = 1; }
        break;
    case M_H1:
        m->flags = b;
        m->st = M_H2;
        break;
    case M_H2:
        if (b == m->seq_exp) m->st = M_H3;
        else { m->err = 1; m->err_code = 2; }
        break;
    case M_H3:
        m->lo = b;
        m->st = M_H4;
        break;
    case M_H4:
        m->plen = (((unsigned)b & 0x0f) << 8) | m->lo;
        m->tag = b >> 4;
        m->got = 0;
        m->seq_exp++;
        m->rec_count++;
        if (m->plen == 0) { dispatch(m); m->st = M_H0; }
        else m->st = M_PAY;
        break;
    default:
        m->pay[m->got++] = b;
        if (m->got == m->plen) { dispatch(m); m->st = M_H0; }
        break;
    }
}

static void pump(marvin_aplay_model_t *m)
{
    size_t chunk_bytes = (size_t)m->cfg.chunk_packets * MARVIN_APLAY_PACKET;
    int e;
    for (;;) {
        e = m->cfg.single_ep ? 0 : m->cur;
        size_t avail = m->qlen[e] - m->qoff[e], n, i;
        if (avail == 0) break;
        n = avail < m->chunk_left ? avail : m->chunk_left;
        for (i = 0; i < n; i++) parse_byte(m, m->q[e][m->qoff[e] + i]);
        m->qoff[e] += n;
        m->bytes_in += n;
        m->chunk_left -= n;
        if (m->chunk_left == 0) {
            m->chunk_left = chunk_bytes;
            if (!m->cfg.single_ep) m->cur ^= 1;
        }
    }
    for (e = 0; e < 2; e++)
        if (m->qoff[e] == m->qlen[e]) m->qoff[e] = m->qlen[e] = 0;
}

int marvin_aplay_model_feed(marvin_aplay_model_t *m, int ep, const uint8_t *data, size_t len)
{
    int e;
    if (ep == MARVIN_APLAY_EP_A) e = 0;
    else if (ep == MARVIN_APLAY_EP_B && !m->cfg.single_ep) e = 1;
    else return -1;
    if (len % MARVIN_APLAY_PACKET != 0 || (len && !data)) return -1;
    if (m->qlen[e] + len > m->qcap[e]) {
        size_t nc = m->qcap[e] ? m->qcap[e] : 4096;
        uint8_t *nb;
        while (nc < m->qlen[e] + len) nc *= 2;
        nb = (uint8_t *)realloc(m->q[e], nc);
        if (!nb) return -1;
        m->q[e] = nb;
        m->qcap[e] = nc;
    }
    if (len) memcpy(m->q[e] + m->qlen[e], data, len);
    m->qlen[e] += len;
    pump(m);
    return 0;
}
