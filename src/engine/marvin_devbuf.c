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

/* The unit's buffer fill over a window of frames (marvin_devbuf.h, docs/reference/device-buffers.md). */

#include "marvin_devbuf.h"

#include <stdio.h>
#include <string.h>

#define CDC_WORDS   256
#define CDC_FULL    248     /* register 34: the CDC FIFO's full mark (data lost) */
#define REC_RESERVE 64u     /* a line is cut when its record and this no longer fit */

uint64_t marvin_devbuf_window_frames(int is_60hz)
{
    return is_60hz ? 8991u : 7500u;   /* 300 s x 30000/1001 (rounded), 300 s x 25 */
}

void marvin_devbuf_obs_none(marvin_devbuf_obs_t *o)
{
    o->lo = o->hi = o->est = -1;
    o->full = 0;
    o->sum = o->n = 0;
}

void marvin_devbuf_reset(marvin_devbuf_t *b, uint64_t window_frames)
{
    memset(b, 0, sizeof(*b));
    b->window = window_frames;
    for (int i = 0; i < MARVIN_DEVBUF_COUNT; i++)
        b->since_start[i] = -1;
}

static void merge(marvin_devbuf_obs_t *d, const marvin_devbuf_obs_t *o)
{
    if (o->lo >= 0) {
        if (d->lo < 0) {
            d->lo = o->lo;
            d->hi = o->hi;
        } else {
            if (o->lo > d->lo)
                d->lo = o->lo;
            if (o->hi > d->hi)
                d->hi = o->hi;
        }
    }
    if (o->est > d->est)
        d->est = o->est;
    d->full += o->full;
    d->sum += o->sum;
    d->n += o->n;
}

void marvin_devbuf_add(marvin_devbuf_t *b, uint64_t pos, const marvin_devbuf_obs_t obs[MARVIN_DEVBUF_COUNT])
{
    marvin_devbuf_slot_t *last = b->n ? &b->slot[(b->head + b->n - 1) % MARVIN_DEVBUF_SLOTS] : NULL;
    if (last && pos < last->pos)
        pos = last->pos;                    /* never backwards */
    if (!last || pos != last->pos) {
        if (!b->n)
            b->first_pos = pos;
        if (b->n == MARVIN_DEVBUF_SLOTS) {  /* full: the oldest goes (the window is shorter then) */
            b->head = (b->head + 1) % MARVIN_DEVBUF_SLOTS;
            b->n--;
        }
        last = &b->slot[(b->head + b->n) % MARVIN_DEVBUF_SLOTS];
        b->n++;
        last->pos = pos;
        for (int i = 0; i < MARVIN_DEVBUF_COUNT; i++)
            marvin_devbuf_obs_none(&last->b[i]);
    }
    for (int i = 0; i < MARVIN_DEVBUF_COUNT; i++) {
        merge(&last->b[i], &obs[i]);
        if (obs[i].lo >= 0 && obs[i].lo == obs[i].hi && obs[i].lo > b->since_start[i])
            b->since_start[i] = obs[i].lo;
    }
    /* the slots that left the window */
    while (b->window && b->n > 1 && pos - b->slot[b->head].pos >= b->window) {
        b->head = (b->head + 1) % MARVIN_DEVBUF_SLOTS;
        b->n--;
    }
}

void marvin_devbuf_window(const marvin_devbuf_t *b, marvin_devbuf_obs_t out[MARVIN_DEVBUF_COUNT], uint64_t *span)
{
    for (int i = 0; i < MARVIN_DEVBUF_COUNT; i++)
        marvin_devbuf_obs_none(&out[i]);
    uint64_t last = 0;
    for (unsigned k = 0; k < b->n; k++) {
        const marvin_devbuf_slot_t *s = &b->slot[(b->head + k) % MARVIN_DEVBUF_SLOTS];
        for (int i = 0; i < MARVIN_DEVBUF_COUNT; i++)
            merge(&out[i], &s->b[i]);
        last = s->pos;
    }
    if (span) {
        uint64_t sp = b->n ? last - b->first_pos : 0;
        *span = b->window && sp > b->window ? b->window : sp;
    }
}

int marvin_devbuf_avg(const marvin_devbuf_obs_t *o)
{
    return o->n ? (int)((o->sum + o->n / 2) / o->n) : -1;
}

unsigned marvin_devbuf_fifo_bytes(uint8_t r33)
{
    return r33 & 0x7f ? (r33 & 0x7fu) * 512u : MARVIN_DEVBUF_FIFO_BYTES;
}

int marvin_devbuf_vdrop_pct(unsigned fifo_bytes)
{
    return fifo_bytes > REC_RESERVE ? (int)((fifo_bytes - REC_RESERVE) * 100u / fifo_bytes) : 0;
}

int marvin_devbuf_quartile_pct(unsigned q)
{
    static const int mid[4] = { 12, 37, 62, 87 };
    return mid[q & 3];
}

static int cdc_pct(int words)
{
    return words >= CDC_FULL ? 100 : words * 100 / CDC_WORDS;
}

static uint32_t u32sat(uint64_t v)
{
    return v > UINT32_MAX ? UINT32_MAX : (uint32_t)v;
}

/* The quartile samples since the last poll into o (est = the highest quartile's middle, sum / n the
 * average samples); returns the highest quartile, -1 without new packets. */
static int quartiles(marvin_devbuf_t *b, const uint64_t *fillq, marvin_devbuf_obs_t *o)
{
    uint64_t n = 0, sum = 0;
    int qmax = -1;
    for (unsigned q = 0; q < 4; q++) {
        uint64_t d = fillq[q] >= b->prev_q[q] ? fillq[q] - b->prev_q[q] : fillq[q];
        b->prev_q[q] = fillq[q];
        if (d) {
            qmax = (int)q;
            n += d;
            sum += d * (uint64_t)marvin_devbuf_quartile_pct(q);
        }
    }
    if (qmax < 0)
        return -1;
    o->est = marvin_devbuf_quartile_pct((unsigned)qmax);
    o->sum = sum;
    o->n = n;
    return qmax;
}

static void restart(marvin_devbuf_t *b, uint64_t ir)
{
    b->prev_vdrop = b->prev_dropped = 0;
    b->prev_cdc = 0;
    b->prev_ir = ir;
    memset(b->prev_q, 0, sizeof(b->prev_q));
    b->have_prev = 1;
}

static int went_back(const marvin_devbuf_t *b, const uint64_t *fillq)
{
    if (fillq)
        for (unsigned q = 0; q < 4; q++)
            if (fillq[q] < b->prev_q[q])
                return 1;
    return 0;
}

void marvin_devbuf_feed_analog(marvin_devbuf_t *b, uint64_t pos, int cdc, uint64_t vdrop, uint64_t dropped, int vdrop_pct,
                               const uint64_t *fillq)
{
    if (b->have_prev && (vdrop < b->prev_vdrop || dropped < b->prev_dropped || (cdc >= 0 && cdc < b->prev_cdc) ||
                         went_back(b, fillq)))
        b->have_prev = 0;                   /* a new stream: its counters and register 34 start at 0 */
    if (!b->have_prev)
        restart(b, 0);
    marvin_devbuf_obs_t o[MARVIN_DEVBUF_COUNT];
    for (int i = 0; i < MARVIN_DEVBUF_COUNT; i++)
        marvin_devbuf_obs_none(&o[i]);

    marvin_devbuf_obs_t *r = &o[MARVIN_DEVBUF_REC];
    uint64_t nd = dropped - b->prev_dropped, nv = vdrop - b->prev_vdrop;
    if (nd) {
        r->lo = r->hi = 100;
        r->full = u32sat(nd);
    } else if (nv) {
        r->lo = vdrop_pct;
        r->hi = 100;
    } else {
        r->lo = 0;
        r->hi = 99;
    }
    if (fillq) {
        int q = quartiles(b, fillq, r);
        if (q >= 0 && q * 25 > r->lo && !nd)
            r->lo = q * 25 > r->hi ? r->hi : q * 25;
        if (nv && r->est < vdrop_pct)       /* VDROP: past the admission threshold between samples */
            r->est = vdrop_pct;
        if (nd) {
            r->est = 100;
            r->sum += 100;
            r->n += 1;
        }
    }
    b->prev_dropped = dropped;
    b->prev_vdrop = vdrop;
    o[MARVIN_DEVBUF_TOTAL] = *r;

    if (cdc >= 0) {
        marvin_devbuf_obs_t *c = &o[MARVIN_DEVBUF_CDC];
        if (cdc > b->prev_cdc) {            /* a new high in this interval: exact */
            c->lo = c->hi = cdc_pct(cdc);
            c->full = cdc >= CDC_FULL && b->prev_cdc < CDC_FULL;
        } else {
            c->lo = 0;
            c->hi = cdc_pct(b->prev_cdc);
        }
        b->prev_cdc = cdc;
    }
    marvin_devbuf_add(b, pos, o);
}

void marvin_devbuf_feed_dv(marvin_devbuf_t *b, uint64_t pos, uint64_t ir_overflows, const uint64_t *fillq, int bp_ticks)
{
    if (b->have_prev && (ir_overflows < b->prev_ir || went_back(b, fillq)))
        b->have_prev = 0;
    if (!b->have_prev) {
        restart(b, ir_overflows);           /* the first poll: what came before is not in the window */
        if (fillq)
            memcpy(b->prev_q, fillq, sizeof(b->prev_q));
    }
    marvin_devbuf_obs_t o[MARVIN_DEVBUF_COUNT];
    for (int i = 0; i < MARVIN_DEVBUF_COUNT; i++)
        marvin_devbuf_obs_none(&o[i]);
    uint64_t ov = ir_overflows - b->prev_ir;
    b->prev_ir = ir_overflows;
    int bp = bp_ticks >= 2 ? bp_ticks : bp_ticks >= 0 ? 0 : -1;   /* 1 tick: a quadlet held across an edge */
    unsigned fw_bytes = bp > 0 ? (unsigned)bp * MARVIN_DEVBUF_IR_BYTES_TICK : 0;
    if (fw_bytes > MARVIN_DEVBUF_FIFO_BYTES)
        fw_bytes = MARVIN_DEVBUF_FIFO_BYTES;

    /* the FPGA's stream-1 FIFO: full while the target Retries */
    marvin_devbuf_obs_t *r = &o[MARVIN_DEVBUF_REC];
    int q = fillq ? quartiles(b, fillq, r) : -1;
    if (q >= 0) {
        r->lo = q * 25;
        r->hi = 100;
    }
    if (bp > 0 || ov) {
        r->lo = r->hi = r->est = 100;
    }

    /* the FW3226 IR FIFO */
    marvin_devbuf_obs_t *w = &o[MARVIN_DEVBUF_IR];
    if (ov) {
        w->lo = w->hi = w->est = 100;
        w->full = u32sat(ov);
    } else {
        w->lo = 0;
        w->hi = 99;
        if (bp >= 0) {
            w->est = (int)(fw_bytes * 100u / MARVIN_DEVBUF_FIFO_BYTES);
            if (w->est > 99)
                w->est = 99;
            w->lo = w->est;
        }
    }

    /* the device buffer: both, 9 KB */
    const unsigned both = MARVIN_DEVBUF_DV_BYTES + MARVIN_DEVBUF_FIFO_BYTES;
    marvin_devbuf_obs_t *t = &o[MARVIN_DEVBUF_TOTAL];
    if (q >= 0 || bp >= 0) {
        if (q >= 0) {                   /* the FPGA FIFO's samples, as a share of both */
            t->sum = r->sum * MARVIN_DEVBUF_DV_BYTES / both;
            t->n = r->n;
            /* rounded as the average is (marvin_devbuf_avg), else the average can read above the peak */
            t->est = (int)(((unsigned)marvin_devbuf_quartile_pct((unsigned)q) * MARVIN_DEVBUF_DV_BYTES + both / 2) / both);
        }
        if (ov) {
            t->est = 100;
            t->full = u32sat(ov);
        } else if (bp > 0) {
            int e = (int)(((MARVIN_DEVBUF_DV_BYTES + fw_bytes) * 100u + both / 2) / both);
            if (e > t->est)
                t->est = e;
        } else if (t->est < 0) {
            t->est = 0;
        }
    } else if (ov) {
        t->full = u32sat(ov);
    }
    marvin_devbuf_add(b, pos, o);
}

int marvin_devbuf_peak_text(const marvin_devbuf_obs_t *o, char *buf, size_t cap)
{
    char full[48] = "";
    if (o->full)
        snprintf(full, sizeof(full), ", full %u time%s", o->full, o->full == 1 ? "" : "s");
    if (o->lo < 0)
        return snprintf(buf, cap, "not known");
    if (o->lo == o->hi)
        return snprintf(buf, cap, "peak %d %%%s", o->lo, full);
    if (o->hi >= 100)
        return snprintf(buf, cap, "peak at least %d %%%s", o->lo, full);
    if (o->hi == 99)
        return snprintf(buf, cap, "never full%s", full);
    return snprintf(buf, cap, "peak at most %d %%%s", o->hi, full);
}
