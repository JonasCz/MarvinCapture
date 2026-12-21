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

/* The unit's buffer fill over a window of frames (pin_devbuf.h, docs/reference/device-buffers.md). */

#include "pin_devbuf.h"

#include <stdio.h>
#include <string.h>

#define CDC_WORDS   256
#define CDC_FULL    248     /* register 34: the CDC FIFO's full mark (data lost) */
#define REC_BYTES   4096u
#define REC_RESERVE 128u

uint64_t pin_devbuf_window_frames(int is_60hz)
{
    return is_60hz ? 8991u : 7500u;   /* 300 s x 30000/1001 (rounded), 300 s x 25 */
}

void pin_devbuf_reset(pin_devbuf_t *b, uint64_t window_frames)
{
    memset(b, 0, sizeof(*b));
    b->window = window_frames;
    for (int i = 0; i < PIN_DEVBUF_COUNT; i++)
        b->since_start[i] = -1;
}

static void merge(pin_devbuf_obs_t *d, const pin_devbuf_obs_t *o)
{
    if (o->lo < 0)
        return;
    if (d->lo < 0) {
        *d = *o;
        return;
    }
    if (o->lo > d->lo)
        d->lo = o->lo;
    if (o->hi > d->hi)
        d->hi = o->hi;
    d->full += o->full;
}

void pin_devbuf_add(pin_devbuf_t *b, uint64_t pos, const pin_devbuf_obs_t obs[PIN_DEVBUF_COUNT])
{
    pin_devbuf_slot_t *last = b->n ? &b->slot[(b->head + b->n - 1) % PIN_DEVBUF_SLOTS] : NULL;
    if (last && pos < last->pos)
        pos = last->pos;                    /* never backwards */
    if (!last || pos != last->pos) {
        if (!b->n)
            b->first_pos = pos;
        if (b->n == PIN_DEVBUF_SLOTS) {     /* full: the oldest goes (the window is shorter then) */
            b->head = (b->head + 1) % PIN_DEVBUF_SLOTS;
            b->n--;
        }
        last = &b->slot[(b->head + b->n) % PIN_DEVBUF_SLOTS];
        b->n++;
        last->pos = pos;
        for (int i = 0; i < PIN_DEVBUF_COUNT; i++)
            last->b[i].lo = last->b[i].hi = -1, last->b[i].full = 0;
    }
    for (int i = 0; i < PIN_DEVBUF_COUNT; i++) {
        merge(&last->b[i], &obs[i]);
        if (obs[i].lo >= 0 && obs[i].lo > b->since_start[i])
            b->since_start[i] = obs[i].lo;
    }
    /* the slots that left the window */
    while (b->window && b->n > 1 && pos - b->slot[b->head].pos >= b->window) {
        b->head = (b->head + 1) % PIN_DEVBUF_SLOTS;
        b->n--;
    }
}

void pin_devbuf_window(const pin_devbuf_t *b, pin_devbuf_obs_t out[PIN_DEVBUF_COUNT], uint64_t *span)
{
    for (int i = 0; i < PIN_DEVBUF_COUNT; i++)
        out[i].lo = out[i].hi = -1, out[i].full = 0;
    uint64_t last = 0;
    for (unsigned k = 0; k < b->n; k++) {
        const pin_devbuf_slot_t *s = &b->slot[(b->head + k) % PIN_DEVBUF_SLOTS];
        for (int i = 0; i < PIN_DEVBUF_COUNT; i++)
            merge(&out[i], &s->b[i]);
        last = s->pos;
    }
    if (span) {
        uint64_t sp = b->n ? last - b->first_pos : 0;
        *span = b->window && sp > b->window ? b->window : sp;
    }
}

int pin_devbuf_vdrop_pct(unsigned payload_bytes)
{
    unsigned rec = 7u + payload_bytes + 28u;
    if (rec + REC_RESERVE >= REC_BYTES)
        return 0;
    return (int)((REC_BYTES - rec - REC_RESERVE) * 100u / REC_BYTES);
}

static int cdc_pct(int words)
{
    return words >= CDC_FULL ? 100 : words * 100 / CDC_WORDS;
}

void pin_devbuf_feed_analog(pin_devbuf_t *b, uint64_t pos, int cdc, uint64_t vdrop, uint64_t dropped, int vdrop_pct)
{
    if (b->have_prev && (vdrop < b->prev_vdrop || dropped < b->prev_dropped || (cdc >= 0 && cdc < b->prev_cdc)))
        b->have_prev = 0;                   /* a new stream: its counters and register 34 start at 0 */
    if (!b->have_prev) {
        b->prev_vdrop = b->prev_dropped = 0;
        b->prev_cdc = 0;
        b->prev_ir = 0;
        b->have_prev = 1;
    }
    pin_devbuf_obs_t o[PIN_DEVBUF_COUNT];
    for (int i = 0; i < PIN_DEVBUF_COUNT; i++)
        o[i].lo = o[i].hi = -1, o[i].full = 0;

    uint64_t nd = dropped - b->prev_dropped, nv = vdrop - b->prev_vdrop;
    if (nd) {
        o[PIN_DEVBUF_REC].lo = o[PIN_DEVBUF_REC].hi = 100;
        o[PIN_DEVBUF_REC].full = nd > UINT32_MAX ? UINT32_MAX : (uint32_t)nd;
    } else if (nv) {
        o[PIN_DEVBUF_REC].lo = vdrop_pct;
        o[PIN_DEVBUF_REC].hi = 100;
    } else {
        o[PIN_DEVBUF_REC].lo = 0;
        o[PIN_DEVBUF_REC].hi = 99;
    }
    b->prev_dropped = dropped;
    b->prev_vdrop = vdrop;

    if (cdc >= 0) {
        if (cdc > b->prev_cdc) {            /* a new high in this interval: exact */
            o[PIN_DEVBUF_CDC].lo = o[PIN_DEVBUF_CDC].hi = cdc_pct(cdc);
            o[PIN_DEVBUF_CDC].full = cdc >= CDC_FULL && b->prev_cdc < CDC_FULL;
        } else {
            o[PIN_DEVBUF_CDC].lo = 0;
            o[PIN_DEVBUF_CDC].hi = cdc_pct(b->prev_cdc);
        }
        b->prev_cdc = cdc;
    }
    pin_devbuf_add(b, pos, o);
}

void pin_devbuf_feed_dv(pin_devbuf_t *b, uint64_t pos, uint64_t ir_overflows)
{
    if (b->have_prev && ir_overflows < b->prev_ir)
        b->have_prev = 0;
    if (!b->have_prev) {
        b->prev_ir = ir_overflows;          /* the first poll: what came before is not in the window */
        b->prev_vdrop = b->prev_dropped = 0;
        b->prev_cdc = 0;
        b->have_prev = 1;
    }
    pin_devbuf_obs_t o[PIN_DEVBUF_COUNT];
    for (int i = 0; i < PIN_DEVBUF_COUNT; i++)
        o[i].lo = o[i].hi = -1, o[i].full = 0;
    uint64_t n = ir_overflows - b->prev_ir;
    if (n) {
        o[PIN_DEVBUF_IR].lo = o[PIN_DEVBUF_IR].hi = 100;
        o[PIN_DEVBUF_IR].full = n > UINT32_MAX ? UINT32_MAX : (uint32_t)n;
    } else {
        o[PIN_DEVBUF_IR].lo = 0;
        o[PIN_DEVBUF_IR].hi = 99;
    }
    b->prev_ir = ir_overflows;
    pin_devbuf_add(b, pos, o);
}

int pin_devbuf_peak_text(const pin_devbuf_obs_t *o, char *buf, size_t cap)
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
