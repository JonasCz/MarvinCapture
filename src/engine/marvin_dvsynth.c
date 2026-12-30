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

/* The dv image's USB stream, synthesized (marvin_dvsynth.h). The record rules follow fpga/dv/dv_ir.v
 * state by state: prev0 / prev1 / expd / frc / badprev are its registers of the same names. */

#include "marvin_dvsynth.h"
#include "marvin_fpkt.h"

#include <stdlib.h>
#include <string.h>

#define TS_PACKET  188
#define SRC_PACKET 192
#define HDV_MAX    (MARVIN_DVSYNTH_MAX_DATA / SRC_PACKET)  /* 21 */

struct marvin_dvsynth {
    marvin_dvsynth_config_t cfg;
    marvin_dvsynth_stats_t st;
    /* the image's parser (dv_ir) */
    int have, frc, badprev;
    uint8_t prev0[3], prev1[2];
    unsigned expd;
    /* the camera side (helpers) */
    unsigned dbc;
    uint64_t cycle;
    unsigned since_empty;
    /* faults asked for at run time */
    unsigned rt_drop_iso, rt_drop_usb, rt_damage;
    /* the packetizer (pkt_in) */
    uint8_t buf[MARVIN_FPKT_PAYLOAD];
    unsigned fill, off;
    uint32_t seq;
    int start, have_last;
    unsigned last_ep;
    uint32_t rng;
    /* packets held per endpoint until a "transfer" is complete */
    uint8_t *held[MARVIN_FPKT_EPS];
    unsigned nheld[MARVIN_FPKT_EPS];
};

int marvin_dvusb_is_dump(const uint8_t *head, size_t n)
{
    return head && n >= MARVIN_DVUSB_MAGIC_LEN && memcmp(head, MARVIN_DVUSB_MAGIC, MARVIN_DVUSB_MAGIC_LEN) == 0;
}

marvin_dvsynth_t *marvin_dvsynth_new(const marvin_dvsynth_config_t *cfg)
{
    if (!cfg)
        return NULL;
    marvin_dvsynth_t *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->cfg = *cfg;
    if (s->cfg.xfer_packets) {
        for (unsigned e = 0; e < MARVIN_FPKT_EPS; e++) {
            s->held[e] = malloc((size_t)s->cfg.xfer_packets * MARVIN_FPKT_SIZE);
            if (!s->held[e]) {
                marvin_dvsynth_free(s);
                return NULL;
            }
        }
    }
    s->frc = 1;
    s->start = 1;
    s->off = MARVIN_FPKT_NO_BOUNDARY;
    s->dbc = cfg->dbc_start & 0xff;
    s->rng = cfg->seed ? cfg->seed : 0x4D445653u;
    return s;
}

void marvin_dvsynth_free(marvin_dvsynth_t *s)
{
    if (!s)
        return;
    for (unsigned e = 0; e < MARVIN_FPKT_EPS; e++)
        free(s->held[e]);
    free(s);
}

/* ------------------------------------------------------------------ endpoints and output */

static void out_held(marvin_dvsynth_t *s, unsigned ep)
{
    for (unsigned i = 0; i < s->nheld[ep]; i++) {
        s->st.usb_out[ep]++;
        if (s->cfg.out)
            s->cfg.out(s->cfg.user, ep, s->held[ep] + (size_t)i * MARVIN_FPKT_SIZE);
    }
    s->nheld[ep] = 0;
}

static void out_all(marvin_dvsynth_t *s)
{
    for (unsigned e = 0; e < MARVIN_FPKT_EPS; e++)
        out_held(s, e);
}

static unsigned pick_ep(marvin_dvsynth_t *s)
{
    unsigned ep;
    if (s->cfg.ep_mode == 1) {
        ep = 0;
    } else if (!s->have_last) {
        ep = 0;
    } else {
        ep = s->last_ep ^ 1u;
        if (s->cfg.ep_mode == 2) {
            s->rng = s->rng * 1103515245u + 12345u;
            if (((s->rng >> 16) & 3u) == 0)
                ep = s->last_ep;   /* the preferred one was full */
        }
    }
    s->last_ep = ep;
    s->have_last = 1;
    return ep;
}

static int in_range(uint64_t i, uint64_t at, unsigned n)
{
    return n && i >= at && i - at < n;
}

/* Makes the open packet (padded) and sends it on its way. */
static void pk_emit(marvin_dvsynth_t *s)
{
    if (s->off == MARVIN_FPKT_NO_BOUNDARY && s->fill < MARVIN_FPKT_PAYLOAD)
        s->off = s->fill;              /* the pad bytes start at a boundary */
    s->st.pad_bytes += MARVIN_FPKT_PAYLOAD - s->fill;
    memset(s->buf + s->fill, 0, MARVIN_FPKT_PAYLOAD - s->fill);
    marvin_fpkt_header_t h = { MARVIN_FPKT_ST_ISO, s->start ? MARVIN_FPKT_FLAG_START : 0u, MARVIN_FPKT_DESIGN_DV,
                            MARVIN_FPKT_VERSION, s->seq++, s->off, 0 };
    uint8_t pkt[MARVIN_FPKT_SIZE];
    marvin_fpkt_build(pkt, &h, s->buf);
    s->start = 0;
    s->fill = 0;
    s->off = MARVIN_FPKT_NO_BOUNDARY;

    uint64_t idx = s->st.usb_packets++;
    unsigned ep = pick_ep(s);
    int drop = in_range(idx, s->cfg.drop_usb_at, s->cfg.drop_usb_n);
    if (!drop && s->rt_drop_usb) {
        s->rt_drop_usb--;
        drop = 1;
    }
    if (drop) {
        s->st.usb_dropped++;
        return;
    }
    if (!s->cfg.xfer_packets) {
        s->st.usb_out[ep]++;
        if (s->cfg.out)
            s->cfg.out(s->cfg.user, ep, pkt);
        return;
    }
    memcpy(s->held[ep] + (size_t)s->nheld[ep] * MARVIN_FPKT_SIZE, pkt, MARVIN_FPKT_SIZE);
    if (++s->nheld[ep] == s->cfg.xfer_packets)
        out_held(s, ep);
}

/* Appends record bytes; rec_start: p[0] is the first byte of a record header. */
static void pk_put(marvin_dvsynth_t *s, const uint8_t *p, size_t n, int rec_start)
{
    while (n > 0) {
        if (rec_start && s->off == MARVIN_FPKT_NO_BOUNDARY)
            s->off = s->fill;
        rec_start = 0;
        size_t k = MARVIN_FPKT_PAYLOAD - s->fill;
        if (k > n)
            k = n;
        memcpy(s->buf + s->fill, p, k);
        s->fill += (unsigned)k;
        p += k;
        n -= k;
        if (s->fill == MARVIN_FPKT_PAYLOAD)
            pk_emit(s);
    }
}

void marvin_dvsynth_pad(marvin_dvsynth_t *s)
{
    if (s->fill > 0)
        pk_emit(s);
}

void marvin_dvsynth_flush(marvin_dvsynth_t *s)
{
    marvin_dvsynth_pad(s);
    out_all(s);
}

void marvin_dvsynth_restart(marvin_dvsynth_t *s)
{
    marvin_dvsynth_flush(s);
    s->seq = 0;
    s->start = 1;
    s->frc = 1;
    s->badprev = 0;
    s->st.restarts++;
}

/* ------------------------------------------------------------------ the image's parser */

int marvin_dvsynth_iso(marvin_dvsynth_t *s, const uint8_t cip[8], const uint8_t *data, unsigned n)
{
    if (n > MARVIN_DVSYNTH_MAX_DATA || (n && !data))
        return -1;
    s->cycle++;
    if (n == 0) {
        s->st.empty_packets++;      /* dataLength 8: no record, no state change */
        return 0;
    }
    uint64_t idx = s->st.iso_packets++;
    int drop = in_range(idx, s->cfg.drop_iso_at, s->cfg.drop_iso_n);
    if (!drop && s->rt_drop_iso) {
        s->rt_drop_iso--;
        drop = 1;
    }
    if (drop) {
        s->st.iso_dropped++;
        return 0;
    }
    int damaged = in_range(idx, s->cfg.damage_at, s->cfg.damage_n);
    if (!damaged && s->rt_damage) {
        s->rt_damage = 0;
        damaged = 1;
    }

    int full = s->frc || !s->have || memcmp(cip, s->prev0, 3) != 0 || memcmp(cip + 4, s->prev1, 2) != 0 ||
               cip[3] != s->expd;
    unsigned type = full ? (s->badprev ? 3u : 2u) : 1u;
    unsigned plen = full ? n + 8u : n;
    uint8_t hdr[2] = { (uint8_t)(type << 4 | plen >> 8), (uint8_t)plen };
    pk_put(s, hdr, 2, 1);
    if (full)
        pk_put(s, cip, 8, 0);
    if (damaged) {
        /* cut by an IR FIFO overflow: the tail filled with an xferStatus-like quadlet */
        unsigned cut = (n / 2) & ~3u;
        static const uint8_t fillq[4] = { 0x33, 0x42, 0x14, 0x00 };   /* 0x00144233, as seen on hardware */
        pk_put(s, data, cut, 0);
        for (unsigned i = cut; i < n; i++)
            pk_put(s, &fillq[i & 3], 1, 0);
        s->st.damaged++;
    } else {
        pk_put(s, data, n, 0);
    }
    s->st.records++;
    s->st.record_bytes += 2u + plen;
    if (type == 1)
        s->st.compact++;
    else if (type == 2)
        s->st.full++;
    else
        s->st.full_prev_bad++;

    /* dv_ir: the static fields of this packet, DBC + its data blocks (quadlets / DBS, DBS 0 = 256) */
    unsigned dbs = cip[1] ? cip[1] : 256u;
    memcpy(s->prev0, cip, 3);
    memcpy(s->prev1, cip + 4, 2);
    s->expd = (cip[3] + ((n + 3u) / 4u) / dbs) & 0xffu;
    s->have = 1;
    s->frc = damaged;
    s->badprev = damaged;
    return 0;
}

/* ------------------------------------------------------------------ the camera side */

int marvin_dvsynth_dv_frame(marvin_dvsynth_t *s, const uint8_t *frame, size_t len)
{
    int pal;
    if (len == 144000)
        pal = 1;
    else if (len == 120000)
        pal = 0;
    else
        return -1;
    if (!frame)
        return -1;
    for (size_t off = 0, k = 0; off < len; off += MARVIN_DVSYNTH_DV_PACKET, k++) {
        unsigned syt = k == 0 ? (unsigned)((((s->cycle + 3u) & 0xfu) << 12) | ((s->cycle * 7u) & 0xfffu)) : 0xffffu;
        uint8_t cip[8] = { (uint8_t)(s->cfg.sid & 0x3fu), 0x78, 0x00, (uint8_t)s->dbc,
                           0x80, (uint8_t)(pal ? 0x80 : 0x00), (uint8_t)(syt >> 8), (uint8_t)syt };
        marvin_dvsynth_iso(s, cip, frame + off, MARVIN_DVSYNTH_DV_PACKET);
        s->dbc = (s->dbc + 1u) & 0xffu;
        if (s->cfg.empty_every && ++s->since_empty == s->cfg.empty_every) {
            cip[3] = (uint8_t)s->dbc;   /* an empty packet carries the next DBC */
            cip[6] = cip[7] = 0xff;
            marvin_dvsynth_iso(s, cip, NULL, 0);
            s->since_empty = 0;
        }
    }
    s->st.dv_frames++;
    return 0;
}

int marvin_dvsynth_hdv_packet(marvin_dvsynth_t *s, const uint8_t *ts, unsigned count, const uint32_t *sph)
{
    if (count > HDV_MAX || (count && !ts))
        return -1;
    uint8_t src[HDV_MAX * SRC_PACKET];
    for (unsigned i = 0; i < count; i++) {
        uint8_t *sp = src + (size_t)i * SRC_PACKET;
        uint32_t v;
        if (sph)
            v = sph[i];
        else   /* 7 reserved bits, then the 25-bit cycle time stamp (cycle count, offset) */
            v = (uint32_t)((s->cycle % 8000u) << 12) | (uint32_t)((s->st.ts_packets * 1000u) % 3072u);
        sp[0] = (uint8_t)(v >> 24);
        sp[1] = (uint8_t)(v >> 16);
        sp[2] = (uint8_t)(v >> 8);
        sp[3] = (uint8_t)v;
        memcpy(sp + 4, ts + (size_t)i * TS_PACKET, TS_PACKET);
        s->st.ts_packets++;
    }
    const uint8_t cip[8] = { (uint8_t)(s->cfg.sid & 0x3fu), 0x06, 0xC4, (uint8_t)s->dbc, 0xA0, 0x00, 0x00, 0x00 };
    marvin_dvsynth_iso(s, cip, src, count * SRC_PACKET);
    s->dbc = (s->dbc + 8u * count) & 0xffu;   /* DBS 6: 8 data blocks per source packet */
    return 0;
}

/* ------------------------------------------------------------------ the rest */

void marvin_dvsynth_drop_iso(marvin_dvsynth_t *s, unsigned n) { s->rt_drop_iso += n; }
void marvin_dvsynth_damage_next(marvin_dvsynth_t *s) { s->rt_damage = 1; }
unsigned marvin_dvsynth_dbc(const marvin_dvsynth_t *s) { return s->dbc; }
const marvin_dvsynth_stats_t *marvin_dvsynth_stats(const marvin_dvsynth_t *s) { return &s->st; }
