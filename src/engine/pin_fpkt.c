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

#include "pin_fpkt.h"

#include "pin_fs.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ CRC-32 */

/* slicing-by-8 (8 tables of 256): ~5x the byte-at-a-time loop; the host checks every packet
 * (27 MB/s of araw at 512 bytes a packet), so this is on the capture path */
static uint32_t crc_table[8][256];
static int crc_ready;

static void crc_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; i++)
        for (int t = 1; t < 8; t++)
            crc_table[t][i] = crc_table[0][crc_table[t - 1][i] & 0xff] ^ (crc_table[t - 1][i] >> 8);
    crc_ready = 1;
}

uint32_t pin_fpkt_crc32(uint32_t crc, const void *data, size_t n)
{
    if (!crc_ready)
        crc_init();
    const uint8_t *p = data;
    crc = ~crc;
    while (n >= 8) {
        uint32_t a = crc ^ ((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24);
        uint32_t b = (uint32_t)p[4] | (uint32_t)p[5] << 8 | (uint32_t)p[6] << 16 | (uint32_t)p[7] << 24;
        crc = crc_table[7][a & 0xff] ^ crc_table[6][(a >> 8) & 0xff] ^ crc_table[5][(a >> 16) & 0xff] ^
              crc_table[4][a >> 24] ^ crc_table[3][b & 0xff] ^ crc_table[2][(b >> 8) & 0xff] ^
              crc_table[1][(b >> 16) & 0xff] ^ crc_table[0][b >> 24];
        p += 8;
        n -= 8;
    }
    while (n--)
        crc = crc_table[0][(crc ^ *p++) & 0xff] ^ (crc >> 8);
    return ~crc;
}

/* ------------------------------------------------------------------ header */

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void header_fields(const uint8_t *pkt, pin_fpkt_header_t *h)
{
    h->stream = pkt[0] >> 4;
    h->flags = pkt[0] & 0x0f;
    h->design = pkt[1] >> 4;
    h->version = pkt[1] & 0x0f;
    h->seq = rd32(pkt + 2);
    unsigned w = (unsigned)pkt[6] | (unsigned)pkt[7] << 8;
    h->offset = w & 0x3ff;
    h->dropped = w >> 10;
}

int pin_fpkt_parse_header(const uint8_t *pkt, unsigned expect_design, pin_fpkt_header_t *h)
{
    if (pin_fpkt_crc32(0, pkt, PIN_FPKT_SIZE - 4) != rd32(pkt + PIN_FPKT_SIZE - 4))
        return PIN_FPKT_BAD_CRC;
    header_fields(pkt, h);
    if (h->version != PIN_FPKT_VERSION)
        return PIN_FPKT_BAD_VERSION;
    if (h->design == 0 || h->design == 0xF || (expect_design && h->design != expect_design))
        return PIN_FPKT_BAD_DESIGN;
    if (h->offset >= PIN_FPKT_PAYLOAD && h->offset != PIN_FPKT_NO_BOUNDARY)
        return PIN_FPKT_BAD_OFFSET;
    if (h->stream >= 8)
        return PIN_FPKT_BAD_STREAM;
    return PIN_FPKT_OK;
}

void pin_fpkt_build(uint8_t *pkt, const pin_fpkt_header_t *h, const uint8_t *payload)
{
    pkt[0] = (uint8_t)((h->stream & 0xf) << 4 | (h->flags & 0xf));
    pkt[1] = (uint8_t)((h->design & 0xf) << 4 | (h->version & 0xf));
    wr32(pkt + 2, h->seq);
    unsigned w = (h->offset & 0x3ff) | (h->dropped > 63 ? 63u : h->dropped) << 10;
    pkt[6] = (uint8_t)w;
    pkt[7] = (uint8_t)(w >> 8);
    memcpy(pkt + PIN_FPKT_HEADER, payload, PIN_FPKT_PAYLOAD);
    wr32(pkt + PIN_FPKT_SIZE - 4, pin_fpkt_crc32(0, pkt, PIN_FPKT_SIZE - 4));
}

/* ------------------------------------------------------------------ context */

typedef struct {
    /* merge: held packets, indexed by seq % window */
    uint8_t *ring;          /* window x 512 */
    uint8_t *present;
    uint32_t *rseq;
    int synced;
    uint32_t next;
    uint32_t lo, hi;        /* unsynced: lowest and highest seq held */
    int have_wm[PIN_FPKT_EPS];
    uint32_t wm[PIN_FPKT_EPS];  /* highest seq each endpoint delivered */
    int blocked;            /* held packets wait for a missing one (or for the sync) */
    uint32_t blocked_next;
    uint64_t blocked_since;
    int in_loss_run;
    /* reassembly */
    int rsync;
    unsigned hdr_n;
    uint8_t hdr0;
    int in_rec;
    unsigned rtype, rlen, rgot;
    uint8_t rec[PIN_FPKT_MAX_RECORD + 1];
} stream_t;

struct pin_fpkt {
    pin_fpkt_config_t cfg;
    pin_fpkt_stats_t st;
    stream_t *s[PIN_FPKT_STREAMS];
    int oom;
    int flushing;   /* inside pin_fpkt_flush: a loss decided now is counted cut_at_stop too */
};

pin_fpkt_t *pin_fpkt_new(const pin_fpkt_config_t *cfg)
{
    pin_fpkt_t *f = calloc(1, sizeof(*f));
    if (!f)
        return NULL;
    if (cfg)
        f->cfg = *cfg;
    if (f->cfg.endpoints == 0 || f->cfg.endpoints > PIN_FPKT_EPS)
        f->cfg.endpoints = PIN_FPKT_EPS;
    unsigned w = f->cfg.window ? f->cfg.window : 4096;
    unsigned p2 = 4;
    while (p2 < w && p2 < (1u << 20))
        p2 <<= 1;
    f->cfg.window = p2;
    if (!f->cfg.timeout_ms)
        f->cfg.timeout_ms = 1000;
    return f;
}

void pin_fpkt_free(pin_fpkt_t *f)
{
    if (!f)
        return;
    for (int i = 0; i < PIN_FPKT_STREAMS; i++) {
        if (f->s[i]) {
            free(f->s[i]->ring);
            free(f->s[i]->present);
            free(f->s[i]->rseq);
            free(f->s[i]);
        }
    }
    free(f);
}

const pin_fpkt_stats_t *pin_fpkt_stats(const pin_fpkt_t *f)
{
    return &f->st;
}

static stream_t *get_stream(pin_fpkt_t *f, unsigned type)
{
    if (f->s[type])
        return f->s[type];
    stream_t *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->ring = malloc((size_t)f->cfg.window * PIN_FPKT_SIZE);
    s->present = calloc(f->cfg.window, 1);
    s->rseq = calloc(f->cfg.window, sizeof(uint32_t));
    if (!s->ring || !s->present || !s->rseq) {
        free(s->ring);
        free(s->present);
        free(s->rseq);
        free(s);
        return NULL;
    }
    f->s[type] = s;
    return s;
}

/* ------------------------------------------------------------------ reassembly */

static void drop_partial(pin_fpkt_t *f, unsigned type, stream_t *s)
{
    if (s->in_rec || s->hdr_n == 1)
        f->st.stream[type].broken_records++;
    s->in_rec = 0;
    s->hdr_n = 0;
    s->rsync = 0;
}

static void emit(pin_fpkt_t *f, unsigned type, stream_t *s)
{
    pin_fpkt_stream_stats_t *ss = &f->st.stream[type];
    ss->records++;
    ss->record_bytes += s->rlen;
    if (f->cfg.on_record)
        f->cfg.on_record(f->cfg.user, type, s->rtype, s->rec, s->rlen);
    s->in_rec = 0;
    s->hdr_n = 0;
}

/* Where the first record boundary in this packet must be, given the record stream so far. */
static unsigned expected_offset(const stream_t *s, const uint8_t *p)
{
    unsigned rem;
    if (s->in_rec)
        rem = s->rlen - s->rgot;
    else if (s->hdr_n == 1)
        rem = 1 + (((unsigned)s->hdr0 & 0xf) << 8 | p[0]);
    else
        return 0;
    return rem < PIN_FPKT_PAYLOAD ? rem : PIN_FPKT_NO_BOUNDARY;
}

static void reassemble(pin_fpkt_t *f, unsigned type, stream_t *s, unsigned offset, const uint8_t *p)
{
    pin_fpkt_stream_stats_t *ss = &f->st.stream[type];
    unsigned pos = 0;
    if (s->rsync) {
        unsigned exp = expected_offset(s, p);
        if (exp != offset) {
            ss->framing_errors++;
            drop_partial(f, type, s);
        }
    }
    if (!s->rsync) {
        if (offset == PIN_FPKT_NO_BOUNDARY) {
            ss->skipped_bytes += PIN_FPKT_PAYLOAD;
            return;
        }
        ss->skipped_bytes += offset;
        pos = offset;
        s->rsync = 1;
        s->in_rec = 0;
        s->hdr_n = 0;
    }
    while (pos < PIN_FPKT_PAYLOAD) {
        if (s->in_rec) {
            unsigned n = s->rlen - s->rgot, avail = PIN_FPKT_PAYLOAD - pos;
            if (n > avail)
                n = avail;
            memcpy(s->rec + s->rgot, p + pos, n);
            s->rgot += n;
            pos += n;
            if (s->rgot == s->rlen)
                emit(f, type, s);
        } else if (s->hdr_n == 0) {
            uint8_t b = p[pos++];
            if (b == 0) {
                ss->pad_bytes++;
                continue;
            }
            s->hdr0 = b;
            s->hdr_n = 1;
        } else {
            s->rtype = s->hdr0 >> 4;
            s->rlen = ((unsigned)s->hdr0 & 0xf) << 8 | p[pos++];
            s->rgot = 0;
            s->hdr_n = 2;
            s->in_rec = 1;
            if (s->rlen == 0)
                emit(f, type, s);
        }
    }
}

/* ------------------------------------------------------------------ merge */

static void deliver(pin_fpkt_t *f, unsigned type, stream_t *s, const uint8_t *pkt)
{
    pin_fpkt_stream_stats_t *ss = &f->st.stream[type];
    pin_fpkt_header_t h;
    header_fields(pkt, &h);
    ss->packets++;
    ss->dropped += h.dropped;
    if (h.dropped >= 63)
        ss->drop_saturated++;
    s->in_loss_run = 0;
    reassemble(f, type, s, h.offset, pkt + PIN_FPKT_HEADER);
}

static void lose(pin_fpkt_t *f, unsigned type, stream_t *s, uint64_t n, int by_timeout)
{
    pin_fpkt_stream_stats_t *ss = &f->st.stream[type];
    ss->lost += n;
    if (by_timeout)
        ss->lost_by_timeout += n;
    if (f->flushing)
        ss->cut_at_stop += n;
    if (!s->in_loss_run)
        ss->loss_events++;
    s->in_loss_run = 1;
    drop_partial(f, type, s);
}

/* Moves next one on: delivers the held packet or counts it lost. */
static void advance_one(pin_fpkt_t *f, unsigned type, stream_t *s, int by_timeout)
{
    unsigned i = s->next & (f->cfg.window - 1);
    if (s->present[i] && s->rseq[i] == s->next) {
        s->present[i] = 0;
        f->st.stream[type].held--;
        deliver(f, type, s, s->ring + (size_t)i * PIN_FPKT_SIZE);
    } else {
        lose(f, type, s, 1, by_timeout);
    }
    s->next++;
}

/* The missing packet next is lost once every endpoint has delivered a later packet of the stream. */
static int gap_decided(const pin_fpkt_t *f, const stream_t *s)
{
    for (unsigned e = 0; e < f->cfg.endpoints; e++)
        if (!s->have_wm[e] || (int32_t)(s->wm[e] - s->next) <= 0)
            return 0;
    return 1;
}

static void drain(pin_fpkt_t *f, unsigned type, stream_t *s, uint64_t now)
{
    pin_fpkt_stream_stats_t *ss = &f->st.stream[type];
    while (ss->held > 0) {
        unsigned i = s->next & (f->cfg.window - 1);
        if (s->present[i] && s->rseq[i] == s->next)
            advance_one(f, type, s, 0);
        else if (gap_decided(f, s))
            advance_one(f, type, s, 0);
        else
            break;
    }
    if (ss->held == 0) {
        s->blocked = 0;
    } else if (!s->blocked || s->blocked_next != s->next) {
        s->blocked = 1;
        s->blocked_next = s->next;
        s->blocked_since = now;
    }
    ss->next_seq = s->next;
}

static void sync_at_lo(pin_fpkt_t *f, unsigned type, stream_t *s)
{
    s->synced = 1;
    s->next = s->lo;
    s->blocked = 0;
    f->st.stream[type].next_seq = s->next;
}

/* Delivers every held packet in order (counting the gaps between them lost). */
static void flush_stream(pin_fpkt_t *f, unsigned type, stream_t *s, int by_timeout)
{
    if (!s->synced && f->st.stream[type].held)
        sync_at_lo(f, type, s);
    while (f->st.stream[type].held > 0)
        advance_one(f, type, s, by_timeout);
    s->blocked = 0;
    f->st.stream[type].next_seq = s->next;
}

static void hold(pin_fpkt_t *f, unsigned type, stream_t *s, const uint8_t *pkt, uint32_t seq)
{
    unsigned i = seq & (f->cfg.window - 1);
    pin_fpkt_stream_stats_t *ss = &f->st.stream[type];
    if (s->present[i])
        ss->held--;   /* a packet a whole window away (only after a start far below it): it is
                       * counted lost when its turn comes */
    memcpy(s->ring + (size_t)i * PIN_FPKT_SIZE, pkt, PIN_FPKT_SIZE);
    s->present[i] = 1;
    s->rseq[i] = seq;
    ss->held++;
    if (ss->held > ss->held_max)
        ss->held_max = ss->held;
}

static int is_held(const pin_fpkt_t *f, const stream_t *s, uint32_t seq)
{
    unsigned i = seq & (f->cfg.window - 1);
    return s->present[i] && s->rseq[i] == seq;
}

static void process(pin_fpkt_t *f, unsigned ep, const pin_fpkt_header_t *h, const uint8_t *pkt,
                    uint64_t now)
{
    unsigned type = h->stream;
    stream_t *s = get_stream(f, type);
    if (!s) {
        f->oom = 1;
        return;
    }
    pin_fpkt_stream_stats_t *ss = &f->st.stream[type];
    const uint32_t W = f->cfg.window;
    uint32_t seq = h->seq;

    if (h->flags & PIN_FPKT_FLAG_START) {
        ss->restarts++;
        if (s->synced) {
            /* a new run: what is held belongs to the old one */
            flush_stream(f, type, s, 0);
            for (unsigned e = 0; e < PIN_FPKT_EPS; e++)
                s->have_wm[e] = 0;
        } else {
            /* not started yet: packets of this run that overtook the start packet stay (they are
             * above it, within the window); held ones below it are from before the start */
            for (uint32_t q = s->lo; ss->held && (int32_t)(q - seq) < 0; q++) {
                unsigned i = q & (W - 1);
                if (s->present[i] && s->rseq[i] == q) {
                    s->present[i] = 0;
                    ss->held--;
                    ss->duplicates++;
                }
            }
        }
        drop_partial(f, type, s);
        s->synced = 1;
        s->next = seq;
    }

    if (ep < PIN_FPKT_EPS) {
        if (!s->have_wm[ep] || (int32_t)(seq - s->wm[ep]) > 0)
            s->wm[ep] = seq;
        s->have_wm[ep] = 1;
    }

    if (!s->synced) {
        if (ss->held == 0) {
            s->lo = s->hi = seq;
            s->blocked = 1;
            s->blocked_since = now;
            hold(f, type, s, pkt, seq);
        } else if (is_held(f, s, seq)) {
            ss->duplicates++;
            return;
        } else {
            uint32_t lo = (int32_t)(seq - s->lo) < 0 ? seq : s->lo;
            uint32_t hi = (int32_t)(seq - s->hi) > 0 ? seq : s->hi;
            if (hi - lo >= W) {
                /* does not fit: start the stream at what is held */
                sync_at_lo(f, type, s);
            } else {
                s->lo = lo;
                s->hi = hi;
                hold(f, type, s, pkt, seq);
            }
        }
        if (!s->synced) {
            int all = 1;
            for (unsigned e = 0; e < f->cfg.endpoints; e++)
                if (!s->have_wm[e])
                    all = 0;
            if (!all)
                return;
            /* every endpoint delivered a packet of this stream: the lowest held one comes first */
            sync_at_lo(f, type, s);
            drain(f, type, s, now);
            return;
        }
    }

    int32_t d = (int32_t)(seq - s->next);
    if (d < 0 || is_held(f, s, seq)) {
        ss->duplicates++;
        drain(f, type, s, now);
        return;
    }
    if ((uint32_t)d >= W) {
        /* beyond the hold limit: give up what the window cannot keep waiting for */
        while (ss->held > 0 && (uint32_t)(seq - s->next) >= W)
            advance_one(f, type, s, 1);
        uint32_t left = seq - s->next;
        if (left >= W) {
            lose(f, type, s, left - W + 1, 1);
            s->next += left - W + 1;
        }
    }
    hold(f, type, s, pkt, seq);
    drain(f, type, s, now);
}

static void check_timeouts(pin_fpkt_t *f, uint64_t now)
{
    for (unsigned type = 0; type < PIN_FPKT_STREAMS; type++) {
        stream_t *s = f->s[type];
        if (!s || !s->blocked || now - s->blocked_since < f->cfg.timeout_ms)
            continue;
        if (!s->synced) {
            sync_at_lo(f, type, s);
        } else {
            /* give up the missing packets up to the next held one */
            while (f->st.stream[type].held > 0 && !is_held(f, s, s->next))
                advance_one(f, type, s, 1);
        }
        drain(f, type, s, now);
    }
}

void pin_fpkt_feed(pin_fpkt_t *f, unsigned ep, const uint8_t *data, size_t len, uint64_t now_ms)
{
    unsigned e = ep < PIN_FPKT_EPS ? ep : PIN_FPKT_EPS - 1;
    while (len >= PIN_FPKT_SIZE) {
        pin_fpkt_header_t h;
        f->st.packets[e]++;
        f->st.bytes[e] += PIN_FPKT_SIZE;
        int r = pin_fpkt_parse_header(data, f->cfg.expect_design, &h);
        if (r == PIN_FPKT_BAD_CRC)
            f->st.crc_errors[e]++;
        else if (r != PIN_FPKT_OK)
            f->st.bad_headers++;
        else
            process(f, e, &h, data, now_ms);
        data += PIN_FPKT_SIZE;
        len -= PIN_FPKT_SIZE;
    }
    f->st.short_bytes += len;
    f->st.bytes[e] += len;
    check_timeouts(f, now_ms);
}

void pin_fpkt_poll(pin_fpkt_t *f, uint64_t now_ms)
{
    check_timeouts(f, now_ms);
}

/* The end of a stream. A missing packet below the lowest endpoint's last one (every endpoint that
 * sent got past it) is an ordinary loss, as while streaming. One above it is where the lagging
 * endpoint's last read was cut at the stop: the stream ends there. What is held behind it came from
 * the other endpoint past the cut; delivering it would hand on records with holes (araw: audio filled
 * with silence for each, the last slots with it in a file closed after the source), the stop's edge
 * as if it were losses. From there everything is cut_at_stop. */
static void flush_tail(pin_fpkt_t *f, unsigned type, stream_t *s)
{
    pin_fpkt_stream_stats_t *ss = &f->st.stream[type];
    if (!s->synced && ss->held)
        sync_at_lo(f, type, s);
    int have = 0;
    uint32_t low = 0;   /* the lowest of the endpoints' last packets */
    for (unsigned e = 0; e < f->cfg.endpoints && e < PIN_FPKT_EPS; e++)
        if (s->have_wm[e] && (!have || (int32_t)(s->wm[e] - low) < 0)) {
            low = s->wm[e];
            have = 1;
        }
    int cut = 0;
    while (ss->held > 0) {
        unsigned i = s->next & (f->cfg.window - 1);
        int here = s->present[i] && s->rseq[i] == s->next;
        if (!cut && !here && have && (int32_t)(s->next - low) > 0)
            cut = 1;
        if (!cut) {
            f->flushing = 0;            /* a delivery, or a loss every endpoint got past */
            advance_one(f, type, s, 0);
            f->flushing = 1;
            continue;
        }
        if (here) {
            s->present[i] = 0;
            ss->held--;
        }
        lose(f, type, s, 1, 0);
        s->next++;
    }
    s->blocked = 0;
    ss->next_seq = s->next;
}

void pin_fpkt_flush(pin_fpkt_t *f)
{
    f->flushing = 1;
    for (unsigned type = 0; type < PIN_FPKT_STREAMS; type++)
        if (f->s[type])
            flush_tail(f, type, f->s[type]);
    f->flushing = 0;
}

/* ------------------------------------------------------------------ helpers */

int pin_fpkt_test_record_ok(const uint8_t *payload, unsigned len, uint32_t *counter)
{
    if (len < 4)
        return 0;
    uint32_t c = rd32(payload);
    if (counter)
        *counter = c;
    for (unsigned i = 0; i + 4 < len; i++)
        if (payload[4 + i] != (uint8_t)(c + i))
            return 0;
    return 1;
}

/* "1,2,3" (may be empty) into out[]; 0 ok, -1 malformed (not 1..255 numbers, too many) */
static int parse_pad_list(const char *p, const char *end, uint8_t *out, unsigned *n)
{
    *n = 0;
    while (p < end && isspace((unsigned char)*p))
        p++;
    while (p < end && isspace((unsigned char)end[-1]))
        end--;
    if (p == end)
        return 0;
    for (;;) {
        unsigned v = 0, digits = 0;
        while (p < end && *p == ' ')
            p++;
        while (p < end && isdigit((unsigned char)*p)) {
            v = v * 10 + (unsigned)(*p++ - '0');
            if (++digits > 3)
                return -1;
        }
        while (p < end && *p == ' ')
            p++;
        if (!digits || v < 1 || v > 255 || *n >= PIN_FPKT_LINT_MAX_PADS)
            return -1;
        out[(*n)++] = (uint8_t)v;
        if (p == end)
            return 0;
        if (*p++ != ',')
            return -1;
    }
}

int pin_fpkt_lint_parse(const char *text, uint32_t image_crc, pin_fpkt_lint_t *l)
{
    memset(l, 0, sizeof(*l));
    l->image_crc = image_crc;
    const char *p = text;
    int line = 0;
    while (*p) {
        const char *e = p;
        while (*e && *e != '\n')
            e++;
        const char *le = e;
        if (le > p && le[-1] == '\r')
            le--;
        if (line == 0) {
            const char *a = p, *b;
            while (a < le && isspace((unsigned char)*a))
                a++;
            b = a;
            while (b < le && isxdigit((unsigned char)*b))
                b++;
            const char *c = b;
            while (c < le && isspace((unsigned char)*c))
                c++;
            if (b - a != 8 || c != le)
                return PIN_FPKT_LINT_MISMATCH;
            char hex[9];
            memcpy(hex, a, 8);
            hex[8] = 0;
            l->lint_crc = (uint32_t)strtoul(hex, NULL, 16);
        } else {
            const char *eq = p;
            while (eq < le && *eq != '=')
                eq++;
            int blank = 1;
            for (const char *q = p; q < le; q++)
                if (!isspace((unsigned char)*q))
                    blank = 0;
            if (blank) {
                /* empty line: ignored */
            } else if (eq == le) {
                return PIN_FPKT_LINT_MISMATCH;
            } else if ((size_t)(eq - p) == 5 && !memcmp(p, "allow", 5)) {
                if (parse_pad_list(eq + 1, le, l->allow, &l->nallow))
                    return PIN_FPKT_LINT_MISMATCH;
                l->has_lists = 1;
            } else if ((size_t)(eq - p) == 2 && !memcmp(p, "od", 2)) {
                if (parse_pad_list(eq + 1, le, l->od, &l->nod))
                    return PIN_FPKT_LINT_MISMATCH;
            } else if ((size_t)(eq - p) == 6 && !memcmp(p, "pullup", 6)) {
                if (parse_pad_list(eq + 1, le, l->pullup, &l->npullup))
                    return PIN_FPKT_LINT_MISMATCH;
            } else if ((size_t)(eq - p) == 5 && !memcmp(p, "drive", 5)) {
                const char *a = eq + 1, *z = le;
                while (a < z && isspace((unsigned char)*a))
                    a++;
                while (z > a && isspace((unsigned char)z[-1]))
                    z--;
                size_t n = (size_t)(z - a) < sizeof(l->drive) - 1 ? (size_t)(z - a) : sizeof(l->drive) - 1;
                memcpy(l->drive, a, n);
                l->drive[n] = 0;
            }
            /* other keys: ignored (later additions) */
        }
        line++;
        p = *e ? e + 1 : e;
    }
    if (line == 0)
        return PIN_FPKT_LINT_MISMATCH;
    return l->lint_crc == image_crc ? PIN_FPKT_LINT_OK : PIN_FPKT_LINT_MISMATCH;
}

int pin_fpkt_lint_read(const char *image_path, pin_fpkt_lint_t *l)
{
    memset(l, 0, sizeof(*l));
    FILE *fp = pin_fs_fopen(image_path, "rb");
    if (!fp)
        return PIN_FPKT_LINT_NO_IMAGE;
    uint8_t buf[8192];
    uint32_t crc = 0;
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0)
        crc = pin_fpkt_crc32(crc, buf, n);
    int err = ferror(fp);
    fclose(fp);
    if (err)
        return PIN_FPKT_LINT_NO_IMAGE;
    l->image_crc = crc;

    size_t plen = strlen(image_path);
    char *lp = malloc(plen + 6);
    if (!lp)
        return PIN_FPKT_LINT_MISSING;
    memcpy(lp, image_path, plen);
    memcpy(lp + plen, ".lint", 6);
    fp = pin_fs_fopen(lp, "rb");
    free(lp);
    if (!fp)
        return PIN_FPKT_LINT_MISSING;
    char text[4096];
    n = fread(text, 1, sizeof(text) - 1, fp);
    int more = fgetc(fp) != EOF;
    fclose(fp);
    if (more)
        return PIN_FPKT_LINT_MISMATCH;   /* not a lint file */
    text[n] = 0;
    if (strlen(text) != n)
        return PIN_FPKT_LINT_MISMATCH;   /* binary */
    return pin_fpkt_lint_parse(text, crc, l);
}

int pin_fpkt_lint_check(const char *image_path, uint32_t *crc_out)
{
    pin_fpkt_lint_t l;
    int r = pin_fpkt_lint_read(image_path, &l);
    if (crc_out && r != PIN_FPKT_LINT_NO_IMAGE)
        *crc_out = l.image_crc;
    return r;
}

static int in_set(uint8_t v, const uint8_t *set, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        if (set[i] == v)
            return 1;
    return 0;
}

int pin_fpkt_lint_pinmon_ok(const pin_fpkt_lint_t *l, char *why, size_t cap)
{
    static const uint8_t allow_ok[] = { 1, 2, 3, 4, 5, 6, 7, 144, 127, 128, 130, 131, 132, 133 };
    static const uint8_t od_ok[] = { 143 };
    if (why && cap)
        why[0] = 0;
    if (!l->has_lists) {
        if (why)
            snprintf(why, cap, "the .lint file has no allow= list (lint it again with the current lint_rbf.py)");
        return 0;
    }
    for (unsigned i = 0; i < l->nallow; i++)
        if (!in_set(l->allow[i], allow_ok, sizeof(allow_ok))) {
            if (why)
                snprintf(why, cap, "pad %u is in the allow list (the pin monitor may drive only FD 144, 1-7 and "
                         "127, 128, 130, 131, 132, 133)", l->allow[i]);
            return 0;
        }
    for (unsigned i = 0; i < l->nod; i++)
        if (!in_set(l->od[i], od_ok, sizeof(od_ok))) {
            if (why)
                snprintf(why, cap, "pad %u is in the open-drain list (the pin monitor's only one is 143, SDA)",
                         l->od[i]);
            return 0;
        }
    return 1;
}

const char *pin_fpkt_lint_text(int result)
{
    switch (result) {
    case PIN_FPKT_LINT_OK: return "lint ok";
    case PIN_FPKT_LINT_NO_IMAGE: return "cannot read the image";
    case PIN_FPKT_LINT_MISSING: return "no .lint file next to the image (run scripts/re/lint_rbf.py)";
    case PIN_FPKT_LINT_MISMATCH: return "the .lint file does not match this image (rebuilt? run the lint again)";
    }
    return "?";
}
