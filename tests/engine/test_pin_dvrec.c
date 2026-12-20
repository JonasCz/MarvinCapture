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

/* pin_dvrec against a model of the dv image's record rules (fpga/dv/dv_ir.v, docs/handoff/
 * docs/reference/fpga-dv.md#ir-records): DV frames as IEC 61834 DIF blocks (PAL 12 x 150 and NTSC
 * 10 x 150, six blocks per 61883-2 packet, empty packets dropped by the image), HDV source packets
 * (61883-4: DBS 6, FN 3, SPH), encoded as the image does (first record full, compact while the CIP
 * is as expected, full on a change or a DBC break, type 3 after a bad status), cut into 512-byte
 * packets and fed through pin_fpkt. Covered: byte-exact frames, a 1394-side loss (DBC break with
 * the number of blocks, partial frame), a USB-side loss (pin_dvrec_loss, unknown DBC, partial frame,
 * no false break), the frame header lost, a bad status, DV -> HDV -> DV, byte-swapped CIP, compact
 * records before any CIP.
 *
 * With a path argument: reads a packet file as the HDL simulation writes it ("P <ep 2|6> <cycle>
 * <hex>", fpga/sim/out/dv/ir/dv_packets.txt from tb_dv_ir.v) and prints what pin_dvrec makes of
 * stream 1 (the bench's payloads are not DIF blocks: frames are not meaningful there). */

#include "pin_dvrec.h"
#include "pin_fpkt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, m); failures++; } } while (0)
#define CHECKEQ(a, b, m) do { unsigned long long a_ = (unsigned long long)(a), b_ = (unsigned long long)(b); \
    if (a_ != b_) { printf("FAIL %s:%d: %s: %llu, expected %llu\n", __FILE__, __LINE__, m, a_, b_); failures++; } } while (0)

/* ------------------------------------------------------------------ the image's encoder (model) */

typedef struct {
    int have, badprev, frc;
    uint8_t prev[8];
    unsigned exp;
} enc_t;

/* One non-empty packet (cip + n data bytes) -> one record (header + payload) in out; its length. */
static unsigned enc_packet(enc_t *e, const uint8_t *cip, const uint8_t *data, unsigned n, int bad, uint8_t *out)
{
    int full = e->frc || !e->have || memcmp(cip, e->prev, 3) || memcmp(cip + 4, e->prev + 4, 2) ||
               cip[3] != e->exp || e->badprev;
    unsigned type = full ? (e->badprev ? 3u : 2u) : 1u, plen = full ? n + 8 : n;
    out[0] = (uint8_t)(type << 4 | plen >> 8);
    out[1] = (uint8_t)plen;
    if (full)
        memcpy(out + 2, cip, 8);
    memcpy(out + 2 + (full ? 8 : 0), data, n);
    unsigned dbs = cip[1] ? cip[1] : 256;
    e->have = 1;
    memcpy(e->prev, cip, 8);
    e->exp = (cip[3] + n / (4 * dbs)) & 0xff;
    e->badprev = bad;
    e->frc = bad;
    return 2 + plen;
}

/* ------------------------------------------------------------------ packetizer (pkt_in's job) */

typedef struct {
    pin_fpkt_t *f;
    uint8_t buf[PIN_FPKT_PAYLOAD];
    unsigned fill, off;          /* bytes in buf; offset of the first record boundary (0x3ff none) */
    uint32_t seq;
    unsigned recs_since_drop, drop_next;
    int first;
    unsigned ep;
} pk_t;

static void pk_emit(pk_t *p)
{
    if (p->off == PIN_FPKT_NO_BOUNDARY && p->fill < PIN_FPKT_PAYLOAD)
        p->off = p->fill;                 /* the pads start a boundary */
    pin_fpkt_header_t h = { PIN_DVREC_STREAM, p->first ? PIN_FPKT_FLAG_START : 0, PIN_FPKT_DESIGN_DV, 1, p->seq++,
                            p->off, 0 };
    uint8_t pkt[PIN_FPKT_SIZE];
    memset(p->buf + p->fill, 0, PIN_FPKT_PAYLOAD - p->fill);
    pin_fpkt_build(pkt, &h, p->buf);

    pin_fpkt_feed(p->f, p->ep, pkt, PIN_FPKT_SIZE, 0);
    p->ep ^= 1;
    p->first = 0;
    p->fill = 0;
    p->off = PIN_FPKT_NO_BOUNDARY;
}

static void pk_record(pk_t *p, const uint8_t *rec, unsigned len)
{

    for (unsigned i = 0; i < len; i++) {
        if (i == 0 && p->off == PIN_FPKT_NO_BOUNDARY)
            p->off = p->fill;
        p->buf[p->fill++] = rec[i];
        if (p->fill == PIN_FPKT_PAYLOAD)
            pk_emit(p);
    }
}

static void pk_flush(pk_t *p)
{
    if (p->fill)
        pk_emit(p);
    pin_fpkt_flush(p->f);
}

/* ------------------------------------------------------------------ the sink */

typedef struct {
    uint8_t frames[8][PIN_DVREC_FRAME_MAX];
    unsigned flen[8], missing[8], flags[8], nframes;
    unsigned ev[8], blocks_lost, nts, ts_bad;
    uint32_t ts_ids[64];
} sink_t;

static sink_t S;

static void on_frame(void *u, const uint8_t *f, unsigned len, unsigned missing, unsigned flags)
{
    sink_t *s = u;
    if (s->nframes < 8) {
        memcpy(s->frames[s->nframes], f, len);
        s->flen[s->nframes] = len; s->missing[s->nframes] = missing; s->flags[s->nframes] = flags;
    }
    s->nframes++;
}

static void on_ts(void *u, const uint8_t *ts, uint32_t sph)
{
    sink_t *s = u;
    if (ts[0] != 0x47 || sph != (0x01000000u | s->nts))
        s->ts_bad++;
    if (s->nts < 64)
        s->ts_ids[s->nts] = (uint32_t)ts[1] << 8 | ts[2];
    s->nts++;
}

static void on_event(void *u, const pin_dvrec_event_t *ev)
{
    sink_t *s = u;
    if (ev->kind < 8)
        s->ev[ev->kind]++;
    if (ev->kind == PIN_DVREC_EV_DBC_BREAK)
        s->blocks_lost += ev->blocks_lost;
}

/* ------------------------------------------------------------------ the source */

/* DIF block b (0..149 in wire order) of sequence q of frame fr: ID + a pattern */
static void dif_block(uint8_t *o, unsigned fr, unsigned q, unsigned b, int pal)
{
    unsigned sct, dbn;
    if (b == 0) { sct = 0; dbn = 0; }
    else if (b < 3) { sct = 1; dbn = b - 1; }
    else if (b < 6) { sct = 2; dbn = b - 3; }
    else {
        unsigned g = (b - 6) / 16, k = (b - 6) % 16;
        if (k == 0) { sct = 3; dbn = g; } else { sct = 4; dbn = 15 * g + k - 1; }
    }
    o[0] = (uint8_t)(sct << 5 | 0x7);
    o[1] = (uint8_t)(q << 4 | 0x7);
    o[2] = (uint8_t)dbn;
    for (unsigned i = 3; i < 80; i++)
        o[i] = (uint8_t)(fr * 31 + q * 7 + b * 3 + i);
    if (b == 0)
        o[3] = pal ? 0xbf : 0x3f;           /* DSF */
}

static void dv_frame(uint8_t *f, unsigned fr, int pal)
{
    unsigned ns = pal ? 12 : 10;
    for (unsigned q = 0; q < ns; q++)
        for (unsigned b = 0; b < 150; b++)
            dif_block(f + (q * 150 + b) * 80, fr, q, b, pal);
}

typedef struct {
    pk_t pk;
    enc_t e;
    unsigned dbc;
    unsigned syt;
} src_t;

static void src_init(src_t *s, pin_dvrec_t *r)
{
    memset(s, 0, sizeof(*s));
    pin_fpkt_config_t fc = { PIN_FPKT_DESIGN_DV, 2, 4096, 1000, pin_dvrec_on_record, r };
    s->pk.f = pin_fpkt_new(&fc);
    s->pk.off = PIN_FPKT_NO_BOUNDARY;
    s->pk.first = 1;
}

static void cip_make(uint8_t *c, unsigned dbs, unsigned fn, unsigned sph, unsigned fmt, unsigned fdf, unsigned dbc, unsigned syt)
{
    c[0] = 0x01; c[1] = (uint8_t)dbs; c[2] = (uint8_t)(fn << 6 | sph << 2); c[3] = (uint8_t)dbc;
    c[4] = (uint8_t)(0x80 | fmt); c[5] = (uint8_t)fdf; c[6] = (uint8_t)(syt >> 8); c[7] = (uint8_t)syt;
}

/* how one packet goes: 0 sent, 1 lost on 1394 (DBC advances, nothing recorded), 2 lost on USB
 * (recorded by the image, the record never reaches the host), 3 sent with a bad status */
static void src_packet(src_t *s, const uint8_t *cip, const uint8_t *data, unsigned n, int how)
{
    uint8_t rec[4200];
    if (how == 1)
        return;
    unsigned len = enc_packet(&s->e, cip, data, n, how == 3, rec);
    if (how != 2)
        pk_record(&s->pk, rec, len);
}

/* DV frame fr: 300 (PAL) / 250 packets of 480 bytes; lose(k) says what happens to packet k */
static void src_dv_frame(src_t *s, unsigned fr, int pal, int (*lose)(unsigned, unsigned))
{
    static uint8_t f[PIN_DVREC_FRAME_MAX];
    dv_frame(f, fr, pal);
    unsigned np = (pal ? 12u : 10u) * 150 / 6;
    for (unsigned k = 0; k < np; k++) {
        uint8_t cip[8];
        cip_make(cip, 120, 0, 0, 0x00, pal ? 0x80 : 0x00, s->dbc, s->syt++);
        src_packet(s, cip, f + k * 480, 480, lose ? lose(fr, k) : 0);
        s->dbc = (s->dbc + 1) & 0xff;
    }
}

static int lose_none(unsigned fr, unsigned k) { (void)fr; (void)k; return 0; }
static int lose_1394(unsigned fr, unsigned k) { return fr == 1 && k >= 100 && k < 106; }
static int lose_usb(unsigned fr, unsigned k) { return (fr == 1 && k >= 200 && k < 205) ? 2 : 0; }
static int lose_head(unsigned fr, unsigned k) { return (fr == 1 && k == 0) ? 2 : 0; }
static int bad_one(unsigned fr, unsigned k) { return (fr == 0 && k == 50) ? 3 : 0; }

static pin_dvrec_t *mk(void)
{
    memset(&S, 0, sizeof(S));
    pin_dvrec_config_t c = { NULL, on_frame, on_ts, on_event, &S };
    return pin_dvrec_new(&c);
}

static void test_dv_clean(int pal)
{
    pin_dvrec_t *r = mk();
    src_t s;
    src_init(&s, r);
    for (unsigned fr = 0; fr < 3; fr++)
        src_dv_frame(&s, fr, pal, lose_none);
    pk_flush(&s.pk);
    pin_dvrec_flush(r);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(r);
    unsigned np = (pal ? 12u : 10u) * 25;
    CHECKEQ(S.nframes, 3, "clean DV: frames");
    static uint8_t f[PIN_DVREC_FRAME_MAX];
    for (unsigned fr = 0; fr < 3; fr++) {
        dv_frame(f, fr, pal);
        CHECKEQ(S.flen[fr], np * 480, "clean DV: frame length");
        CHECK(!memcmp(S.frames[fr], f, np * 480), "clean DV: frame bytes");
        CHECKEQ(S.missing[fr], 0, "clean DV: missing blocks");
        CHECKEQ(S.flags[fr], pal ? PIN_DVREC_FRAME_50 : 0, "clean DV: flags");
    }
    CHECKEQ(st->full, 1, "clean DV: one full CIP");
    CHECKEQ(st->compact, 3 * np - 1, "clean DV: compact records");
    CHECKEQ(st->dbc_breaks + st->bad_records + st->dif_bad_ids, 0, "clean DV: no errors");
    CHECKEQ(S.ev[PIN_DVREC_EV_FORMAT], 1, "clean DV: one format event");
    /* overhead: record headers + the one CIP over the data */
    CHECKEQ(st->record_bytes + 2 * st->records - st->data_bytes, 2 * 3 * np + 8, "clean DV: framing bytes");
    printf("ok clean DV (%s): 3 frames byte-exact, %llu records, 1 full\n", pal ? "PAL" : "NTSC",
           (unsigned long long)st->records);
    pin_fpkt_free(s.pk.f);
    pin_dvrec_free(r);
}

static void test_dv_loss_1394(void)
{
    pin_dvrec_t *r = mk();
    src_t s;
    src_init(&s, r);
    for (unsigned fr = 0; fr < 3; fr++)
        src_dv_frame(&s, fr, 1, lose_1394);
    pk_flush(&s.pk);
    pin_dvrec_flush(r);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(r);
    CHECKEQ(st->dbc_breaks, 1, "1394 loss: one DBC break");
    CHECKEQ(S.blocks_lost, 6, "1394 loss: 6 data blocks (packets)");
    CHECKEQ(st->full, 2, "1394 loss: a full CIP after the break");
    CHECKEQ(S.nframes, 3, "1394 loss: frames");
    CHECKEQ(S.missing[1], 36, "1394 loss: 36 DIF blocks missing in frame 1");
    CHECK(S.flags[1] & PIN_DVREC_FRAME_PARTIAL, "1394 loss: partial");
    CHECKEQ(S.missing[0] + S.missing[2], 0, "1394 loss: the other frames whole");
    CHECKEQ(st->packets_lost, 6, "1394 loss: 6 packets resolved");
    CHECKEQ(st->frames_lost + st->frame_splits + st->breaks_unresolved, 0, "1394 loss: no frame split");
    pin_fpkt_free(s.pk.f);
    pin_dvrec_free(r);
    printf("ok 1394-side loss: DBC break of 6 blocks, frame 1 partial (36 DIF blocks)\n");
}

static void test_dv_loss_usb(void)
{
    pin_dvrec_t *r = mk();
    src_t s;
    src_init(&s, r);
    src_dv_frame(&s, 0, 1, lose_none);
    src_dv_frame(&s, 1, 1, lose_usb);
    if (s.pk.fill)
        pk_emit(&s.pk);                   /* everything of frame 1 delivered */
    pin_dvrec_loss(r);                    /* the host's packet layer reports the loss */
    src_dv_frame(&s, 2, 1, lose_none);
    pk_flush(&s.pk);
    pin_dvrec_flush(r);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(r);
    CHECKEQ(S.nframes, 3, "USB loss: frames");
    CHECKEQ(S.missing[1], 30, "USB loss: 30 DIF blocks missing in frame 1");
    CHECKEQ(st->dbc_breaks, 0, "USB loss: no DBC break reported (the 1394 side was fine)");
    CHECKEQ(st->usb_losses, 1, "USB loss counted");
    CHECKEQ(st->compact_unknown_dbc, 300, "USB loss: frame 2's compact records have an unknown DBC");
    CHECKEQ(S.missing[2], 0, "USB loss: frame 2 whole (assembled by DIF IDs)");
    pin_fpkt_free(s.pk.f);
    pin_dvrec_free(r);
    printf("ok USB-side loss: frame 1 partial (30 blocks), no false DBC break, DV still assembled\n");
}

static void test_dv_header_lost(void)
{
    pin_dvrec_t *r = mk();
    src_t s;
    src_init(&s, r);
    for (unsigned fr = 0; fr < 3; fr++)
        src_dv_frame(&s, fr, 1, lose_head);
    pk_flush(&s.pk);
    pin_dvrec_flush(r);
    CHECKEQ(S.nframes, 3, "header lost: frames");
    CHECKEQ(S.missing[0], 0, "header lost: frame 0 whole");
    CHECKEQ(S.missing[1], 6, "header lost: frame 1 misses its first packet");
    CHECK(S.flags[1] & PIN_DVREC_FRAME_NO_HEADER, "header lost: flagged");
    CHECK(!(S.flags[2] & PIN_DVREC_FRAME_NO_HEADER) && S.missing[2] == 0, "header lost: frame 2 normal");
    pin_fpkt_free(s.pk.f);
    pin_dvrec_free(r);
    printf("ok the first packet of a frame lost: frame split at the repeated block, flagged\n");
}

static void test_bad_status(void)
{
    pin_dvrec_t *r = mk();
    src_t s;
    src_init(&s, r);
    src_dv_frame(&s, 0, 1, bad_one);
    pk_flush(&s.pk);
    pin_dvrec_flush(r);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(r);
    CHECKEQ(st->full_prev_bad, 1, "bad status: one type-3 record");
    CHECKEQ(S.ev[PIN_DVREC_EV_BAD_STATUS], 1, "bad status: event");
    CHECKEQ(st->dbc_breaks, 0, "bad status: no break");
    CHECKEQ(S.missing[0], 6, "bad status: the bad packet's 6 DIF blocks taken out");
    CHECKEQ(st->damaged_packets, 1, "bad status: one damaged packet");
    CHECKEQ(st->damaged_blocks, 6, "bad status: 6 blocks un-placed");
    pin_fpkt_free(s.pk.f);
    pin_dvrec_free(r);
    printf("ok bad xferStatus: type 3 on the next record, the bad packet's blocks dropped\n");
}

/* Hardware round 8 (FW3226 IR FIFO overflow): a packet cut after 24 bytes, its tail filled with a
 * repeated xferStatus-like quadlet 0x00144233 (wire bytes 33 42 14 00), flagged by a type 3 on the next
 * record; the frame must not keep the cut block. */
static void test_overflow_fill(void)
{
    pin_dvrec_t *r = mk();
    src_t s;
    src_init(&s, r);
    static uint8_t f[PIN_DVREC_FRAME_MAX];
    dv_frame(f, 0, 1);
    for (unsigned k = 0; k < 300; k++) {
        uint8_t cip[8], d[480];
        memcpy(d, f + k * 480, 480);
        if (k == 50)
            for (unsigned i = 24; i < 480; i += 4) {
                d[i] = 0x33; d[i + 1] = 0x42; d[i + 2] = 0x14; d[i + 3] = 0x00;
            }
        cip_make(cip, 120, 0, 0, 0x00, 0x80, s.dbc, s.syt++);
        src_packet(&s, cip, d, 480, k == 50 ? 3 : 0);
        s.dbc = (s.dbc + 1) & 0xff;
    }
    pk_flush(&s.pk);
    pin_dvrec_flush(r);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(r);
    CHECKEQ(S.nframes, 1, "overflow fill: one frame");
    CHECKEQ(S.missing[0], 6, "overflow fill: the cut packet's 6 blocks missing");
    CHECKEQ(st->damaged_packets, 1, "overflow fill: damaged packet");
    CHECKEQ(st->damaged_blocks, 1, "overflow fill: the cut block (the only valid ID) un-placed");
    CHECKEQ(st->dif_bad_ids, 5, "overflow fill: the filled blocks have no valid ID");
    static uint8_t z[80];
    CHECK(!memcmp(S.frames[0] + 300 * 80, z, 80), "overflow fill: cut block zero-filled");
    CHECK(!memcmp(S.frames[0], f, 300 * 80) && !memcmp(S.frames[0] + 306 * 80, f + 306 * 80, (1800 - 306) * 80),
          "overflow fill: the rest byte-exact");
    pin_fpkt_free(s.pk.f);
    pin_dvrec_free(r);
    printf("ok FIFO overflow: cut + filled packet flagged by type 3, its blocks dropped, frame otherwise exact\n");
}

/* Hardware round 8: ~22 frames lost in one event (the 8-bit DBC shows only the rest mod 256); the
 * open frame must not be completed with blocks of the first frame after the gap, and the frames lost
 * are counted. Tape frame 2 from packet 150 on, frames 3-23 and frame 24 up to packet 99 lost. */
static int lose_big(unsigned fr, unsigned k)
{
    return (fr == 2 && k >= 150) || (fr > 2 && fr < 24) || (fr == 24 && k < 100);
}

static void test_big_loss(int pal)
{
    pin_dvrec_t *r = mk();
    src_t s;
    src_init(&s, r);
    for (unsigned fr = 0; fr < 26; fr++)
        src_dv_frame(&s, fr, pal, lose_big);
    pk_flush(&s.pk);
    pin_dvrec_flush(r);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(r);
    unsigned np = pal ? 300 : 250, nb = np * 6;
    unsigned long long L = (np - 150) + 21ull * np + 100;
    CHECKEQ(st->dbc_breaks, 1, "big loss: one DBC break");
    CHECKEQ(S.blocks_lost, L % 256, "big loss: DBC shows L mod 256");
    CHECKEQ(st->packets_lost, L, "big loss: true packet count resolved");
    CHECKEQ(st->frames_lost, 21, "big loss: 21 whole frames lost");
    CHECKEQ(st->breaks_unresolved, 0, "big loss: resolved");
    CHECKEQ(S.nframes, 5, "big loss: frames 0, 1, 2 (partial), 24 (partial), 25");
    static uint8_t f[PIN_DVREC_FRAME_MAX], z[PIN_DVREC_FRAME_MAX];
    dv_frame(f, 2, pal);
    CHECKEQ(S.missing[2], nb - 900, "big loss: frame 2 keeps only its first 150 packets");
    CHECK(!memcmp(S.frames[2], f, 900 * 80) && !memcmp(S.frames[2] + 900 * 80, z, (nb - 900) * 80),
          "big loss: frame 2 NOT merged with frame 24's blocks");
    dv_frame(f, 24, pal);
    CHECKEQ(S.missing[3], 600, "big loss: frame 24 misses its first 100 packets");
    CHECK(S.flags[3] & PIN_DVREC_FRAME_NO_HEADER, "big loss: frame 24 without header");
    CHECK(!memcmp(S.frames[3] + 600 * 80, f + 600 * 80, (nb - 600) * 80), "big loss: frame 24's blocks");
    CHECKEQ(S.missing[4], 0, "big loss: frame 25 whole");
    CHECKEQ(st->frame_splits, 1, "big loss: one frame closed early");
    pin_fpkt_free(s.pk.f);
    pin_dvrec_free(r);
    printf("ok big loss (%s): %llu packets (DBC %llu mod 256) resolved, 21 frames lost, no merged frame\n",
           pal ? "PAL" : "NTSC", L, L % 256);
}

static void feed_packets(src_t *s, const uint8_t *f, unsigned k0, unsigned k1)
{
    for (unsigned k = k0; k < k1; k++) {
        uint8_t cip[8];
        cip_make(cip, 120, 0, 0, 0x00, 0x80, s->dbc, s->syt++);
        src_packet(s, cip, f + k * 480, 480, 0);
        s->dbc = (s->dbc + 1) & 0xff;
    }
}

static void test_reset_emits(void)
{
    /* an IR restart mid-stream: the open frame goes out partial; data follows, so it is a loss */
    pin_dvrec_t *r = mk();
    src_t s;
    src_init(&s, r);
    static uint8_t f[PIN_DVREC_FRAME_MAX];
    dv_frame(f, 0, 1);
    feed_packets(&s, f, 0, 120);
    pk_flush(&s.pk);
    pin_dvrec_reset(r);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(r);
    CHECKEQ(S.nframes, 1, "reset: the open frame delivered");
    CHECKEQ(S.missing[0], 1800 - 720, "reset: partial");
    CHECK(!(S.flags[0] & PIN_DVREC_FRAME_EDGE), "reset: not flagged as an edge (not known yet)");
    CHECKEQ(st->partial_frames + st->edge_frames + st->frame_splits, 0, "reset: counted once known");
    s.e.have = 0;                         /* the image starts with a full record after the restart */
    dv_frame(f, 1, 1);
    feed_packets(&s, f, 0, 300);
    pk_flush(&s.pk);
    pin_dvrec_flush(r);
    CHECKEQ(S.nframes, 2, "reset: then a whole frame");
    CHECKEQ(st->frame_splits, 1, "reset + data after it: counted as a split");
    CHECKEQ(st->partial_frames, 1, "reset + data after it: a partial frame (loss)");
    CHECKEQ(st->missing_blocks, 1800 - 720, "reset + data after it: missing blocks");
    CHECKEQ(st->edge_frames, 0, "reset + data after it: no edge");
    pin_fpkt_free(s.pk.f);
    pin_dvrec_free(r);

    /* the source ended mid-frame and only IR restarts followed: the last frame is a cut edge */
    r = mk();
    src_init(&s, r);
    dv_frame(f, 0, 1);
    feed_packets(&s, f, 0, 300);
    dv_frame(f, 1, 1);
    feed_packets(&s, f, 0, 120);
    pk_flush(&s.pk);
    pin_dvrec_reset(r);
    pin_dvrec_reset(r);                   /* restarts after the end: nothing more came */
    pin_dvrec_flush(r);
    st = pin_dvrec_stats(r);
    CHECKEQ(S.nframes, 2, "source end: frames");
    CHECKEQ(st->partial_frames + st->missing_blocks + st->frame_splits, 0, "source end: no loss");
    CHECK(st->edge_frames == 1 && st->edge_cut == 1 && st->edge_join == 0, "source end: one cut edge");
    CHECKEQ(st->edge_missing_blocks, 1800 - 720, "source end: edge blocks");
    pin_fpkt_free(s.pk.f);
    pin_dvrec_free(r);

    /* a USB loss after the restart: records went missing, so not the end */
    r = mk();
    src_init(&s, r);
    dv_frame(f, 0, 1);
    feed_packets(&s, f, 0, 300);
    dv_frame(f, 1, 1);
    feed_packets(&s, f, 0, 120);
    pk_flush(&s.pk);
    pin_dvrec_reset(r);
    pin_dvrec_loss(r);
    pin_dvrec_flush(r);
    st = pin_dvrec_stats(r);
    CHECK(st->partial_frames == 1 && st->edge_frames == 0, "restart + USB loss: a loss");
    pin_fpkt_free(s.pk.f);
    pin_dvrec_free(r);
    printf("ok reset delivers the open frame (partial): a loss if data follows, a cut edge if the source had ended\n");
}

/* Hardware round 13 (dvout steps 4-7): the capture joins mid-frame and stops mid-frame; the frames
 * between are byte-identical. The first and last partial frames are edges, not loss. */
static int lose_edges(unsigned fr, unsigned k) { return (fr == 0 && k < 100) || (fr == 3 && k >= 150); }
static int lose_edges_mid(unsigned fr, unsigned k) { return lose_edges(fr, k) || (fr == 2 && k >= 10 && k < 12); }
static int lose_edges_join(unsigned fr, unsigned k) { return lose_edges(fr, k) || (fr == 0 && k >= 200 && k < 203); }

static void test_edges(int pal)
{
    unsigned np = pal ? 300 : 250, nb = np * 6;
    pin_dvrec_t *r = mk();
    src_t s;
    src_init(&s, r);
    for (unsigned fr = 0; fr < 4; fr++)
        src_dv_frame(&s, fr, pal, lose_edges);
    pk_flush(&s.pk);
    pin_dvrec_flush(r);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(r);
    CHECKEQ(S.nframes, 4, "edges: frames");
    CHECKEQ(st->dbc_breaks, 0, "edges: no DBC break");
    CHECKEQ(st->partial_frames + st->missing_blocks + st->frame_splits, 0, "edges: no loss");
    CHECK(st->edge_frames == 2 && st->edge_join == 1 && st->edge_cut == 1, "edges: one join, one cut");
    CHECKEQ(st->edge_missing_blocks, 600 + (np - 150) * 6, "edges: blocks");
    CHECK((S.flags[0] & (PIN_DVREC_FRAME_EDGE | PIN_DVREC_FRAME_PARTIAL | PIN_DVREC_FRAME_NO_HEADER)) ==
          (PIN_DVREC_FRAME_EDGE | PIN_DVREC_FRAME_PARTIAL | PIN_DVREC_FRAME_NO_HEADER), "edges: join flagged");
    CHECK((S.flags[3] & (PIN_DVREC_FRAME_EDGE | PIN_DVREC_FRAME_PARTIAL)) == (PIN_DVREC_FRAME_EDGE | PIN_DVREC_FRAME_PARTIAL),
          "edges: cut flagged");
    CHECK(!(S.flags[1] & PIN_DVREC_FRAME_EDGE) && !(S.flags[2] & PIN_DVREC_FRAME_EDGE), "edges: the middle not flagged");
    static uint8_t f[PIN_DVREC_FRAME_MAX];
    dv_frame(f, 0, pal);
    CHECK(!memcmp(S.frames[0] + 600 * 80, f + 600 * 80, (nb - 600) * 80), "edges: the join frame's blocks");
    pin_fpkt_free(s.pk.f);
    pin_dvrec_free(r);

    /* a loss in the middle stays a loss, the edges stay edges */
    r = mk();
    src_init(&s, r);
    for (unsigned fr = 0; fr < 4; fr++)
        src_dv_frame(&s, fr, pal, lose_edges_mid);
    pk_flush(&s.pk);
    pin_dvrec_flush(r);
    st = pin_dvrec_stats(r);
    CHECK(st->partial_frames == 1 && st->missing_blocks == 12, "mid loss: one partial frame (12 blocks)");
    CHECK(st->edge_frames == 2, "mid loss: the edges still edges");
    pin_fpkt_free(s.pk.f);
    pin_dvrec_free(r);

    /* a loss inside the join frame: not an edge */
    r = mk();
    src_init(&s, r);
    for (unsigned fr = 0; fr < 4; fr++)
        src_dv_frame(&s, fr, pal, lose_edges_join);
    pk_flush(&s.pk);
    pin_dvrec_flush(r);
    st = pin_dvrec_stats(r);
    CHECK(st->partial_frames == 1 && st->edge_frames == 1 && st->edge_cut == 1 && st->edge_join == 0,
          "loss in the join frame: a loss; the cut still an edge");
    pin_fpkt_free(s.pk.f);
    pin_dvrec_free(r);
    printf("ok edges (%s): join / cut partials reported apart, a partial frame mid-stream stays a loss\n",
           pal ? "PAL" : "NTSC");
}

/* a bus reset: the stream stops (from frame 1 packet 200) until the connection is made again (frame 3
 * packet 100); the deck kept running, so frame 2 was never sent */
static int lose_reset(unsigned fr, unsigned k) { return (fr == 1 && k >= 200) || fr == 2 || (fr == 3 && k < 100); }

static void test_bus_reset(void)
{
    memset(&S, 0, sizeof(S));
    pin_dvrec_t *r = mk();
    src_t s;
    src_init(&s, r);
    src_dv_frame(&s, 0, 1, NULL);
    src_dv_frame(&s, 1, 1, lose_reset);
    pin_dvrec_bus_reset(r);              /* the receiver sees the reset before the stream resumes */
    for (unsigned fr = 2; fr < 5; fr++)
        src_dv_frame(&s, fr, 1, lose_reset);
    pk_flush(&s.pk);
    pin_dvrec_flush(r);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(r);
    CHECKEQ(st->dbc_breaks + st->blocks_lost + st->packets_lost + st->frames_lost, 0, "bus reset: no loss counted");
    CHECKEQ(st->partial_frames + st->missing_blocks + st->frame_splits + st->breaks_unresolved, 0,
            "bus reset: no partial frame counted as loss");
    CHECK(st->bus_resets == 1 && st->reset_gaps == 1, "bus reset: one reset, one gap");
    CHECKEQ(st->reset_packets, 100 + 300 + 100, "bus reset: packets not received");
    CHECKEQ(st->reset_frames_missed, 1, "bus reset: one whole frame not received");
    CHECKEQ(st->reset_frames, 2, "bus reset: the frame cut by the gap and the one after it");
    CHECKEQ(st->reset_missing_blocks, 600 + 600, "bus reset: their missing blocks");
    CHECKEQ(S.nframes, 4, "bus reset: frames 0, 1, 3, 4 delivered");
    CHECK((S.flags[1] & PIN_DVREC_FRAME_EDGE) && (S.flags[2] & PIN_DVREC_FRAME_EDGE) && !(S.flags[3] & PIN_DVREC_FRAME_PARTIAL),
          "bus reset: the two partial frames flagged as edges, the next whole");
    pin_fpkt_free(s.pk.f);
    pin_dvrec_free(r);

    /* the same gap without a reset signalled: a loss, as before */
    memset(&S, 0, sizeof(S));
    r = mk();
    src_init(&s, r);
    for (unsigned fr = 0; fr < 5; fr++)
        src_dv_frame(&s, fr, 1, lose_reset);
    pk_flush(&s.pk);
    pin_dvrec_flush(r);
    st = pin_dvrec_stats(r);
    CHECK(st->dbc_breaks == 1 && st->frames_lost == 1 && st->partial_frames == 2 && st->reset_gaps == 0,
          "no reset: the gap is a loss");
    pin_fpkt_free(s.pk.f);
    pin_dvrec_free(r);

    /* a reset, then a real loss later: only the first gap is the reset's */
    memset(&S, 0, sizeof(S));
    r = mk();
    src_init(&s, r);
    src_dv_frame(&s, 0, 1, NULL);
    src_dv_frame(&s, 1, 1, lose_reset);
    pin_dvrec_bus_reset(r);
    for (unsigned fr = 2; fr < 5; fr++)
        src_dv_frame(&s, fr, 1, lose_reset);
    src_dv_frame(&s, 5, 1, lose_1394);   /* lose_1394 hits frame 1 only: */
    src_dv_frame(&s, 1, 1, lose_1394);   /* frame 1 again with 6 packets lost (a real loss) */
    src_dv_frame(&s, 6, 1, NULL);
    pk_flush(&s.pk);
    pin_dvrec_flush(r);
    st = pin_dvrec_stats(r);
    CHECK(st->reset_gaps == 1 && st->dbc_breaks == 1 && st->packets_lost == 6 && st->partial_frames == 1,
          "reset then a loss: the later break is a loss");
    pin_fpkt_free(s.pk.f);
    pin_dvrec_free(r);
    printf("ok bus reset: the gap after a signalled reset counted apart (frames not received, cut / resumed frames)\n");
}

static void src_hdv(src_t *s, unsigned npk, unsigned *tsn)
{
    for (unsigned k = 0; k < npk; k++) {
        unsigned n = 1 + k % 3;
        uint8_t data[3 * 192], cip[8];
        for (unsigned j = 0; j < n; j++) {
            uint8_t *sp = data + 192 * j;
            uint32_t sph = 0x01000000u | *tsn;
            sp[0] = (uint8_t)(sph >> 24); sp[1] = (uint8_t)(sph >> 16); sp[2] = (uint8_t)(sph >> 8); sp[3] = (uint8_t)sph;
            sp[4] = 0x47; sp[5] = (uint8_t)(*tsn >> 8); sp[6] = (uint8_t)*tsn;
            for (unsigned i = 7; i < 192; i++)
                sp[i] = (uint8_t)(i + *tsn);
            (*tsn)++;
        }
        cip_make(cip, 6, 3, 1, 0x20, 0x00, s->dbc, 0xffff);
        src_packet(s, cip, data, 192 * n, 0);
        s->dbc = (s->dbc + 8 * n) & 0xff;
    }
}

static void test_format_switch(void)
{
    pin_dvrec_t *r = mk();
    src_t s;
    src_init(&s, r);
    unsigned tsn = 0;
    src_dv_frame(&s, 0, 1, lose_none);
    src_hdv(&s, 30, &tsn);
    src_dv_frame(&s, 1, 0, lose_none);
    pk_flush(&s.pk);
    pin_dvrec_flush(r);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(r);
    CHECKEQ(st->format_changes, 2, "switch: DV -> HDV -> DV");
    CHECKEQ(st->full, 3, "switch: a full CIP at each change");
    CHECKEQ(st->ts_packets, 60, "switch: 60 TS packets");
    CHECKEQ(S.ts_bad + st->ts_sync_errors, 0, "switch: TS sync and SPH");
    CHECKEQ(st->dbc_breaks, 0, "switch: no break (HDV DBC +8 per source packet)");
    CHECKEQ(S.nframes, 2, "switch: two DV frames");
    CHECK(S.missing[0] == 0 && S.missing[1] == 0 && S.flags[0] == PIN_DVREC_FRAME_50 && S.flags[1] == 0,
          "switch: PAL frame, then NTSC frame, both whole");
    pin_fpkt_free(s.pk.f);
    pin_dvrec_free(r);
    printf("ok DV -> HDV -> DV: 60 TS packets, frames whole\n");
}

static void test_misc(void)
{
    /* byte-swapped CIP */
    pin_dvrec_t *r = mk();
    uint8_t rec[8 + 480], cip[8];
    cip_make(cip, 120, 0, 0, 0, 0x80, 5, 0);
    for (int q = 0; q < 2; q++)
        for (int i = 0; i < 4; i++)
            rec[4 * q + i] = cip[4 * q + 3 - i];
    memset(rec + 8, 0, 480);
    pin_dvrec_record(r, PIN_DVREC_REC_FULL, rec, sizeof(rec));
    CHECKEQ(pin_dvrec_stats(r)->byte_order, 1, "swapped CIP detected");
    CHECKEQ(S.ev[PIN_DVREC_EV_BYTE_ORDER], 1, "swapped CIP event");
    pin_dvrec_cip_t c;
    CHECK(pin_dvrec_cip_parse(cip, &c) == 0 && c.dbs == 120 && c.fdf == 0x80 && c.dbc == 5 && c.block_bytes == 480,
          "CIP parse");
    /* compact records before any CIP (the first full record lost): data still assembled */
    pin_dvrec_reset(r);
    S.nframes = 0;
    static uint8_t f[PIN_DVREC_FRAME_MAX];
    dv_frame(f, 0, 1);
    for (unsigned k = 0; k < 300; k++)
        pin_dvrec_record(r, PIN_DVREC_REC_COMPACT, f + 480 * k, 480);
    pin_dvrec_flush(r);
    CHECKEQ(pin_dvrec_stats(r)->compact_without_cip, 300, "compact without a CIP counted");
    CHECK(S.nframes == 1 && S.missing[0] == 0 && !memcmp(S.frames[0], f, 144000), "compact without a CIP: frame assembled");
    /* unknown record type, short full record */
    pin_dvrec_record(r, 7, rec, 10);
    pin_dvrec_record(r, PIN_DVREC_REC_FULL, rec, 4);
    CHECKEQ(pin_dvrec_stats(r)->unknown_type, 1, "unknown type");
    CHECK(S.ev[PIN_DVREC_EV_BAD_RECORD] >= 2, "bad record events");
    /* DIF index of every block of a sequence */
    int seen[150] = { 0 }, ok = 1;
    for (unsigned b = 0; b < 150; b++) {
        uint8_t blk[80];
        unsigned q;
        dif_block(blk, 0, 3, b, 1);
        int i = pin_dvrec_dif_index(blk, &q);
        if (i != (int)b || q != 3 || seen[i]++)
            ok = 0;
    }
    CHECK(ok, "DIF index = wire position for all 150 blocks");
    uint8_t zero[80] = { 0 };
    CHECK(pin_dvrec_dif_index(zero, NULL) == -1, "an all-zero block is no DIF block (ID1 reserved bits 0)");
    pin_dvrec_free(r);
    printf("ok byte order check, records without a CIP, bad records, DIF block index\n");
}

/* ------------------------------------------------------------------ file mode (the HDL's packets) */

static unsigned long long f_rec[4];

static void file_on_packet(void *u, const pin_dvrec_cip_t *c, int known, const uint8_t *d, unsigned n)
{
    (void)u; (void)c; (void)known; (void)d; (void)n;
}

static int hexval(int ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static int file_mode(const char *path)
{
    FILE *fp = fopen(path, "r");
    if (!fp) {
        printf("cannot open %s\n", path);
        return 2;
    }
    pin_dvrec_config_t c = { file_on_packet, NULL, NULL, NULL, NULL };
    pin_dvrec_t *r = pin_dvrec_new(&c);
    pin_fpkt_config_t fc = { PIN_FPKT_DESIGN_DV, 2, 4096, 1000, pin_dvrec_on_record, r };
    pin_fpkt_t *f = pin_fpkt_new(&fc);
    static char line[2048];
    uint64_t lost = 0, dropped = 0;
    while (fgets(line, sizeof(line), fp)) {
        unsigned ep;
        unsigned long long cycle;
        int pos = 0;
        if (line[0] != 'P' || sscanf(line, "P %u %llu %n", &ep, &cycle, &pos) != 2)
            continue;
        uint8_t pkt[PIN_FPKT_SIZE];
        for (unsigned i = 0; i < PIN_FPKT_SIZE; i++)
            pkt[i] = (uint8_t)(hexval(line[pos + 2 * i]) << 4 | hexval(line[pos + 2 * i + 1]));
        pin_fpkt_feed(f, ep == 6, pkt, PIN_FPKT_SIZE, cycle / 30000);
        const pin_fpkt_stream_stats_t *ss = &pin_fpkt_stats(f)->stream[PIN_DVREC_STREAM];
        if (ss->lost != lost || ss->dropped != dropped) {
            pin_dvrec_loss(r);
            lost = ss->lost; dropped = ss->dropped;
        }
    }
    pin_fpkt_flush(f);
    fclose(fp);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(r);
    (void)f_rec;
    printf("records %llu (compact %llu, full %llu, full after a bad status %llu), data %llu bytes, "
           "record framing %.3f %%; DBC breaks %llu (%llu blocks), format changes %llu, USB losses %llu, "
           "bad records %llu, byte order %llu\n",
           (unsigned long long)st->records, (unsigned long long)st->compact, (unsigned long long)st->full,
           (unsigned long long)st->full_prev_bad, (unsigned long long)st->data_bytes,
           st->data_bytes ? 100.0 * (double)(st->record_bytes + 2 * st->records - st->data_bytes) / (double)st->data_bytes : 0.0,
           (unsigned long long)st->dbc_breaks, (unsigned long long)st->blocks_lost,
           (unsigned long long)st->format_changes, (unsigned long long)st->usb_losses,
           (unsigned long long)st->bad_records, (unsigned long long)st->byte_order);
    printf("damaged packets dropped %llu (%llu DIF blocks), packets lost %llu (unresolved breaks %llu), frames %llu "
           "(partial %llu, lost %llu, split %llu)\n", (unsigned long long)st->damaged_packets,
           (unsigned long long)st->damaged_blocks, (unsigned long long)st->packets_lost,
           (unsigned long long)st->breaks_unresolved, (unsigned long long)st->frames, (unsigned long long)st->partial_frames,
           (unsigned long long)st->frames_lost, (unsigned long long)st->frame_splits);
    int bad = st->bad_records != 0 || st->byte_order != 0 || st->unknown_type != 0;
    pin_fpkt_free(f);
    pin_dvrec_free(r);
    return bad;
}

int main(int argc, char **argv)
{
    if (argc > 1)
        return file_mode(argv[1]);
    test_dv_clean(1);
    test_dv_clean(0);
    test_dv_loss_1394();
    test_dv_loss_usb();
    test_dv_header_lost();
    test_bad_status();
    test_overflow_fill();
    test_big_loss(1);
    test_big_loss(0);
    test_reset_emits();
    test_edges(1);
    test_edges(0);
    test_bus_reset();
    test_format_switch();
    test_misc();
    if (failures) {
        printf("%d failures\n", failures);
        return 1;
    }
    printf("all pin_dvrec tests passed\n");
    return 0;
}
