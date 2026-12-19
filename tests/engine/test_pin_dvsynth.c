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

/* pin_dvsynth round trip: synthesized dv image USB stream -> pin_fpkt -> pin_dvrec gives back the
 * DV frames (PAL, NTSC, PAL -> NTSC) and HDV TS packets bit-exact, over every endpoint / arrival
 * mode; a 1394-side drop is a DBC break with the right count (and whole frames lost), a USB packet
 * drop a pin_fpkt loss, a damaged packet a type 3 record with its blocks taken out; empty packets
 * give no record; a restart; the dump magic.
 *
 * With arguments <dump.bin> <source.dv|source.ts>...: reads a dv image USB dump (make_dvusb) through
 * pin_fpkt and pin_dvrec and checks that it gives back the sources byte for byte (DV frames, or TS
 * packets), with no loss. A missing file: SKIP, or a failure when the environment variable CI is set. */

#include "pin_dvrec.h"
#include "pin_dvsynth.h"
#include "pin_fpkt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, m); failures++; } } while (0)
#define CHECKEQ(a, b, m) do { unsigned long long a_ = (unsigned long long)(a), b_ = (unsigned long long)(b); \
    if (a_ != b_) { printf("FAIL %s:%d: %s: %llu, expected %llu\n", __FILE__, __LINE__, m, a_, b_); failures++; } } while (0)

#define MAXF 32

/* ------------------------------------------------------------------ receiver */

typedef struct {
    pin_fpkt_t *f;
    pin_dvrec_t *r;
    pin_dvsynth_t *s;
    uint64_t loss_seen;
    /* what came out */
    uint8_t *frames;              /* MAXF x 144000 */
    unsigned flen[MAXF], missing[MAXF], flags[MAXF], nframes;
    uint8_t *ts;                  /* TS packets back to back */
    uint32_t *sph;
    unsigned nts, ts_cap;
    unsigned ev[8];
    unsigned blocks_lost, frames_lost;
    uint64_t packets_lost;
} rx_t;

static void rx_record(void *u, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len)
{
    rx_t *x = u;
    const pin_fpkt_stream_stats_t *ss = &pin_fpkt_stats(x->f)->stream[PIN_DVREC_STREAM];
    uint64_t l = ss->lost + ss->dropped;
    if (l != x->loss_seen) {
        x->loss_seen = l;
        pin_dvrec_loss(x->r);
    }
    pin_dvrec_on_record(x->r, stream, rtype, p, len);
}

static void rx_out(void *u, unsigned ep, const uint8_t *pkt)
{
    rx_t *x = u;
    pin_fpkt_feed(x->f, ep, pkt, PIN_FPKT_SIZE, 0);
}

static void on_frame(void *u, const uint8_t *f, unsigned len, unsigned missing, unsigned flags)
{
    rx_t *x = u;
    if (x->nframes < MAXF) {
        memcpy(x->frames + (size_t)x->nframes * PIN_DVREC_FRAME_MAX, f, len);
        x->flen[x->nframes] = len;
        x->missing[x->nframes] = missing;
        x->flags[x->nframes] = flags;
    }
    x->nframes++;
}

static void on_ts(void *u, const uint8_t *ts, uint32_t sph)
{
    rx_t *x = u;
    if (x->nts < x->ts_cap) {
        memcpy(x->ts + (size_t)x->nts * 188, ts, 188);
        x->sph[x->nts] = sph;
    }
    x->nts++;
}

static void on_event(void *u, const pin_dvrec_event_t *ev)
{
    rx_t *x = u;
    if (ev->kind < 8)
        x->ev[ev->kind]++;
    if (ev->kind == PIN_DVREC_EV_DBC_BREAK) {
        x->blocks_lost += ev->blocks_lost;
        x->packets_lost += ev->packets_lost;
        x->frames_lost += ev->frames_lost;
    }
}

static rx_t *rx_new(pin_dvsynth_config_t *cfg)
{
    rx_t *x = calloc(1, sizeof(*x));
    x->frames = calloc(MAXF, PIN_DVREC_FRAME_MAX);
    x->ts_cap = 4096;
    x->ts = malloc((size_t)x->ts_cap * 188);
    x->sph = malloc((size_t)x->ts_cap * sizeof(uint32_t));
    pin_dvrec_config_t rc = { NULL, on_frame, on_ts, on_event, x };
    x->r = pin_dvrec_new(&rc);
    pin_fpkt_config_t fc = { PIN_FPKT_DESIGN_DV, 2, 4096, 1000, rx_record, x };
    x->f = pin_fpkt_new(&fc);
    cfg->out = rx_out;
    cfg->user = x;
    x->s = pin_dvsynth_new(cfg);
    CHECK(x->r && x->f && x->s && x->frames && x->ts, "rx: allocations");
    return x;
}

static void rx_end(rx_t *x)
{
    pin_dvsynth_flush(x->s);
    pin_fpkt_flush(x->f);
    pin_dvrec_flush(x->r);
}

static void rx_free(rx_t *x)
{
    pin_dvsynth_free(x->s);
    pin_fpkt_free(x->f);
    pin_dvrec_free(x->r);
    free(x->frames);
    free(x->ts);
    free(x->sph);
    free(x);
}

static const uint8_t *rx_frame(const rx_t *x, unsigned i)
{
    return x->frames + (size_t)i * PIN_DVREC_FRAME_MAX;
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

static unsigned dv_frame(uint8_t *f, unsigned fr, int pal)
{
    unsigned ns = pal ? 12 : 10;
    for (unsigned q = 0; q < ns; q++)
        for (unsigned b = 0; b < 150; b++)
            dif_block(f + (q * 150 + b) * 80, fr, q, b, pal);
    return ns * 150 * 80;
}

static uint8_t F[PIN_DVREC_FRAME_MAX];

/* frames first .. first + n - 1 of one standard */
static void send_dv(rx_t *x, unsigned first, unsigned n, int pal)
{
    for (unsigned i = 0; i < n; i++) {
        unsigned len = dv_frame(F, first + i, pal);
        CHECK(pin_dvsynth_dv_frame(x->s, F, len) == 0, "dv_frame accepted");
    }
}

static int frame_ok(const rx_t *x, unsigned i, unsigned fr, int pal)
{
    unsigned len = dv_frame(F, fr, pal);
    return i < x->nframes && x->flen[i] == len && x->missing[i] == 0 && !memcmp(rx_frame(x, i), F, len);
}

/* ------------------------------------------------------------------ tests */

static const char *mode_name[] = { "alternate", "EP 0x82 only", "random full" };

static void test_dv_clean(int pal, unsigned ep_mode, unsigned xfer, unsigned empty_every)
{
    pin_dvsynth_config_t cfg = { 0 };
    cfg.ep_mode = ep_mode;
    cfg.xfer_packets = xfer;
    cfg.empty_every = empty_every;
    cfg.sid = 1;
    cfg.dbc_start = 0x40;
    cfg.seed = 7;
    rx_t *x = rx_new(&cfg);
    send_dv(x, 0, 5, pal);
    rx_end(x);
    const pin_dvsynth_stats_t *ss = pin_dvsynth_stats(x->s);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(x->r);
    const pin_fpkt_stats_t *fs = pin_fpkt_stats(x->f);
    unsigned np = pal ? 300 : 250;
    CHECKEQ(x->nframes, 5, "clean: frames");
    int ok = 1;
    for (unsigned i = 0; i < 5; i++)
        ok &= frame_ok(x, i, i, pal);
    CHECK(ok, "clean: frames bit-exact");
    CHECKEQ(ss->records, 5 * np, "clean: one record per data packet");
    CHECKEQ(ss->full, 1, "clean: only the first record full");
    CHECKEQ(st->full, 1, "clean: pin_dvrec saw one full");
    CHECKEQ(st->compact, 5 * np - 1, "clean: the rest compact");
    CHECKEQ(st->dbc_breaks + st->usb_losses + st->bad_records, 0, "clean: no breaks, losses, bad records");
    CHECKEQ(fs->stream[1].lost + fs->stream[1].framing_errors, 0, "clean: no USB loss / framing error");
    CHECKEQ(fs->stream[1].restarts, 1, "clean: one start flag");
    CHECKEQ(ss->empty_packets, empty_every ? 5 * np / empty_every : 0, "clean: empty packets");
    if (ep_mode == 1)
        CHECKEQ(ss->usb_out[1], 0, "EP2 only: nothing on EP6");
    else
        CHECK(ss->usb_out[0] > 0 && ss->usb_out[1] > 0, "both endpoints used");
    CHECKEQ(ss->usb_out[0] + ss->usb_out[1], ss->usb_packets, "every USB packet out");
    printf("ok %s clean (%s, xfer %u, empty every %u): 5 frames exact, %llu USB packets (%llu/%llu)\n",
           pal ? "PAL" : "NTSC", mode_name[ep_mode], xfer, empty_every, (unsigned long long)ss->usb_packets,
           (unsigned long long)ss->usb_out[0], (unsigned long long)ss->usb_out[1]);
    rx_free(x);
}

static void test_pal_ntsc(void)
{
    pin_dvsynth_config_t cfg = { 0 };
    cfg.xfer_packets = 4;
    rx_t *x = rx_new(&cfg);
    send_dv(x, 0, 3, 1);
    send_dv(x, 3, 3, 0);
    rx_end(x);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(x->r);
    CHECKEQ(x->nframes, 6, "PAL->NTSC: frames");
    int ok = 1;
    for (unsigned i = 0; i < 6; i++)
        ok &= frame_ok(x, i, i, i < 3);
    CHECK(ok, "PAL->NTSC: frames bit-exact");
    CHECK((x->flags[0] & PIN_DVREC_FRAME_50) && !(x->flags[5] & PIN_DVREC_FRAME_50), "PAL->NTSC: 50/60 flags");
    CHECKEQ(st->full, 2, "PAL->NTSC: a full CIP at the change (FDF)");
    CHECKEQ(st->format_changes, 1, "PAL->NTSC: one format change");
    CHECKEQ(st->dbc_breaks, 0, "PAL->NTSC: no break");
    printf("ok PAL -> NTSC: 6 frames exact, full CIP at the change\n");
    rx_free(x);
}

static void test_hdv(unsigned xfer)
{
    pin_dvsynth_config_t cfg = { 0 };
    cfg.xfer_packets = xfer;
    cfg.sid = 2;
    rx_t *x = rx_new(&cfg);
    enum { N = 600 };
    static uint8_t ts[N * 188];
    static uint32_t sph[N];
    for (unsigned i = 0; i < N; i++) {
        uint8_t *p = ts + (size_t)i * 188;
        p[0] = 0x47;
        p[1] = (uint8_t)(0x08 | (i >> 8 & 0x1f));
        p[2] = (uint8_t)i;
        for (unsigned k = 3; k < 188; k++)
            p[k] = (uint8_t)(i * 13 + k);
        sph[i] = (uint32_t)(i * 4567u) & 0x1ffffffu;
    }
    static const unsigned pattern[] = { 2, 3, 2, 0, 1, 2, 3, 1 };
    unsigned done = 0, step = 0, empties = 0;
    while (done < N) {
        unsigned c = pattern[step++ % 8];
        if (c > N - done)
            c = N - done;
        empties += c == 0;
        CHECK(pin_dvsynth_hdv_packet(x->s, ts + (size_t)done * 188, c, sph + done) == 0, "hdv_packet accepted");
        done += c;
    }
    rx_end(x);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(x->r);
    CHECKEQ(x->nts, N, "HDV: TS packets");
    CHECK(!memcmp(x->ts, ts, sizeof(ts)), "HDV: TS packets bit-exact");
    int sph_ok = 1;
    for (unsigned i = 0; i < N; i++)
        sph_ok &= x->sph[i] == sph[i];
    CHECK(sph_ok, "HDV: SPH kept");
    CHECKEQ(st->full, 1, "HDV: one full CIP");
    CHECKEQ(st->dbc_breaks + st->ts_sync_errors, 0, "HDV: no break, no sync error");
    CHECKEQ(pin_dvsynth_stats(x->s)->empty_packets, empties, "HDV: empty packets (count 0) give no record");
    printf("ok HDV (xfer %u): %u TS packets exact with their SPH, one full CIP\n", xfer, N);
    rx_free(x);
}

/* 1394 loss: 6 packets in frame 1 (a DBC break of 6, 36 DIF blocks missing) */
static void test_drop_1394(void)
{
    pin_dvsynth_config_t cfg = { 0 };
    cfg.drop_iso_at = 300 + 100;
    cfg.drop_iso_n = 6;
    cfg.xfer_packets = 8;
    rx_t *x = rx_new(&cfg);
    send_dv(x, 0, 3, 1);
    rx_end(x);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(x->r);
    CHECKEQ(pin_dvsynth_stats(x->s)->iso_dropped, 6, "1394 drop: 6 packets dropped");
    CHECKEQ(st->dbc_breaks, 1, "1394 drop: one DBC break");
    CHECKEQ(x->blocks_lost, 6, "1394 drop: 6 data blocks lost");
    CHECKEQ(x->packets_lost, 6, "1394 drop: 6 packets resolved");
    CHECKEQ(x->frames_lost, 0, "1394 drop: no whole frame");
    CHECKEQ(st->full, 2, "1394 drop: a full CIP after the break");
    CHECKEQ(x->nframes, 3, "1394 drop: frames");
    CHECKEQ(x->missing[1], 36, "1394 drop: frame 1 misses 36 DIF blocks");
    CHECK(frame_ok(x, 0, 0, 1) && frame_ok(x, 2, 2, 1), "1394 drop: frames 0 and 2 exact");
    CHECKEQ(pin_fpkt_stats(x->f)->stream[1].lost, 0, "1394 drop: no USB loss");
    printf("ok 1394 drop: DBC break of 6, frame 1 partial (36 blocks)\n");
    rx_free(x);
}

/* 1394 loss of 2 whole frames and more: the true count and frames_lost resolved */
static void test_drop_1394_frames(int pal)
{
    unsigned np = pal ? 300 : 250, nb = np * 6;
    /* frame 2 from packet 150 on, frames 3-4 and frame 5's first 40 packets lost */
    pin_dvsynth_config_t c2 = { 0 };
    c2.drop_iso_at = 2 * np + 150;
    c2.drop_iso_n = (np - 150) + 2 * np + 40;
    rx_t *x = rx_new(&c2);
    send_dv(x, 0, 7, pal);
    rx_end(x);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(x->r);
    unsigned long long L = c2.drop_iso_n;
    CHECKEQ(st->dbc_breaks, 1, "frames drop: one DBC break");
    CHECKEQ(x->blocks_lost, L % 256, "frames drop: DBC shows L mod 256");
    CHECKEQ(x->packets_lost, L, "frames drop: true count resolved");
    CHECKEQ(x->frames_lost, 2, "frames drop: 2 whole frames lost");
    CHECKEQ(x->nframes, 5, "frames drop: frames 0, 1, 2 (partial), 5 (partial), 6");
    CHECKEQ(x->missing[2], nb - 900, "frames drop: frame 2 keeps its first 150 packets");
    CHECKEQ(x->missing[3], 240, "frames drop: frame 5 misses its first 40 packets");
    CHECK(frame_ok(x, 0, 0, pal) && frame_ok(x, 1, 1, pal) && frame_ok(x, 4, 6, pal), "frames drop: the others exact");
    printf("ok 1394 drop of %llu packets (%s): resolved, 2 frames lost\n", L, pal ? "PAL" : "NTSC");
    rx_free(x);
}

/* USB loss: one 512-byte packet never delivered */
static void test_drop_usb(void)
{
    pin_dvsynth_config_t cfg = { 0 };
    cfg.drop_usb_at = 400;           /* ~ record 414, frame 1 */
    cfg.drop_usb_n = 1;
    cfg.xfer_packets = 8;
    rx_t *x = rx_new(&cfg);
    send_dv(x, 0, 3, 1);
    rx_end(x);
    const pin_fpkt_stream_stats_t *fs = &pin_fpkt_stats(x->f)->stream[1];
    const pin_dvrec_stats_t *st = pin_dvrec_stats(x->r);
    CHECKEQ(pin_dvsynth_stats(x->s)->usb_dropped, 1, "USB drop: one packet dropped");
    CHECKEQ(fs->lost, 1, "USB drop: pin_fpkt lost one");
    CHECKEQ(fs->loss_events, 1, "USB drop: one loss event");
    CHECKEQ(fs->framing_errors, 0, "USB drop: resynchronised at the offset, no framing error");
    CHECKEQ(st->usb_losses, 1, "USB drop: pin_dvrec told");
    CHECKEQ(st->dbc_breaks, 0, "USB drop: no false DBC break");
    CHECKEQ(x->nframes, 3, "USB drop: frames");
    CHECK(x->missing[1] >= 6 && x->missing[1] <= 12, "USB drop: frame 1 misses 1-2 packets of blocks");
    CHECK(frame_ok(x, 0, 0, 1) && frame_ok(x, 2, 2, 1), "USB drop: frames 0 and 2 exact");
    printf("ok USB drop: pin_fpkt loss 1, frame 1 partial (%u blocks), no false break\n", x->missing[1]);
    rx_free(x);
}

/* damaged packet: its tail filled, the next record type 3, its blocks taken out */
static void test_damage(void)
{
    pin_dvsynth_config_t cfg = { 0 };
    cfg.damage_at = 50;
    cfg.damage_n = 1;
    rx_t *x = rx_new(&cfg);
    send_dv(x, 0, 2, 1);
    rx_end(x);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(x->r);
    const pin_dvsynth_stats_t *ss = pin_dvsynth_stats(x->s);
    CHECKEQ(ss->damaged, 1, "damage: one damaged");
    CHECKEQ(ss->full_prev_bad, 1, "damage: synth made one type 3");
    CHECKEQ(st->full_prev_bad, 1, "damage: pin_dvrec saw one type 3");
    CHECKEQ(x->ev[PIN_DVREC_EV_BAD_STATUS], 1, "damage: bad status event");
    CHECKEQ(st->dbc_breaks, 0, "damage: no DBC break");
    CHECKEQ(st->damaged_packets, 1, "damage: one damaged packet");
    CHECKEQ(x->nframes, 2, "damage: frames");
    CHECKEQ(x->missing[0], 6, "damage: frame 0 misses the packet's 6 blocks");
    CHECK(x->flags[0] & PIN_DVREC_FRAME_PARTIAL, "damage: partial");
    unsigned len = dv_frame(F, 0, 1);
    static const uint8_t z[480];
    CHECK(!memcmp(rx_frame(x, 0) + 50 * 480, z, 480), "damage: blocks zeroed");
    CHECK(!memcmp(rx_frame(x, 0), F, 50 * 480) && !memcmp(rx_frame(x, 0) + 51 * 480, F + 51 * 480, len - 51 * 480),
          "damage: the rest exact");
    CHECK(frame_ok(x, 1, 1, 1), "damage: frame 1 exact");
    /* at run time too */
    pin_dvsynth_config_t c2 = { 0 };
    rx_free(x);
    x = rx_new(&c2);
    send_dv(x, 0, 1, 0);
    pin_dvsynth_damage_next(x->s);
    send_dv(x, 1, 1, 0);
    rx_end(x);
    CHECKEQ(x->missing[1], 6, "damage at run time: frame 1's first packet out");
    CHECKEQ(pin_dvrec_stats(x->r)->full_prev_bad, 1, "damage at run time: type 3");
    printf("ok damaged packet: type 3 next, its 6 DIF blocks zeroed, the rest exact\n");
    rx_free(x);
}

static void test_restart(void)
{
    pin_dvsynth_config_t cfg = { 0 };
    cfg.xfer_packets = 3;
    rx_t *x = rx_new(&cfg);
    send_dv(x, 0, 2, 1);
    pin_dvsynth_restart(x->s);
    pin_dvrec_reset(x->r);             /* the host restarts its IR run too */
    send_dv(x, 2, 2, 1);
    rx_end(x);
    const pin_fpkt_stream_stats_t *fs = &pin_fpkt_stats(x->f)->stream[1];
    CHECKEQ(fs->restarts, 2, "restart: two start flags");
    CHECKEQ(fs->lost, 0, "restart: nothing lost");
    CHECKEQ(pin_dvrec_stats(x->r)->full, 2, "restart: a full CIP after it");
    CHECKEQ(x->nframes, 4, "restart: frames");
    int ok = 1;
    for (unsigned i = 0; i < 4; i++)
        ok &= frame_ok(x, i, i, 1);
    CHECK(ok, "restart: frames exact");
    printf("ok restart: sequence from 0 with the start flag, full CIP, frames exact\n");
    rx_free(x);
}

static void test_misc(void)
{
    CHECK(pin_dvusb_is_dump((const uint8_t *)"MCDVUSB1xyz", 11), "magic");
    CHECK(!pin_dvusb_is_dump((const uint8_t *)"MCDVUSB", 7), "magic: short");
    CHECK(!pin_dvusb_is_dump((const uint8_t *)"MCDVUSB2", 8), "magic: other");
    pin_dvsynth_config_t cfg = { 0 };
    pin_dvsynth_t *s = pin_dvsynth_new(&cfg);
    CHECK(pin_dvsynth_dv_frame(s, F, 1000) < 0, "bad frame length");
    CHECK(pin_dvsynth_hdv_packet(s, F, 22, NULL) < 0, "too many TS packets");
    uint8_t cip[8] = { 0 };
    CHECK(pin_dvsynth_iso(s, cip, F, 4080) < 0, "too long");
    /* records span packets; every packet has a valid CRC (no output fn: just counts) */
    CHECK(pin_dvsynth_iso(s, cip, NULL, 0) == 0 && pin_dvsynth_stats(s)->empty_packets == 1, "empty packet");
    CHECKEQ(pin_dvsynth_stats(s)->records, 0, "empty packet: no record");
    pin_dvsynth_free(s);
    printf("ok misc: dump magic, argument checks, empty packets\n");
}

/* ------------------------------------------------------------------ dump mode */

static int have_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f) {
        fclose(f);
        return 1;
    }
    if (getenv("CI") && *getenv("CI")) {
        printf("FAIL: %s missing (CI is set)\n", path);
        failures++;
    } else {
        printf("SKIP: %s missing (no ffmpeg to make the fixtures?)\n", path);
    }
    return 0;
}

static uint8_t *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(sz > 0 ? (size_t)sz : 1);
    *n = b ? fread(b, 1, (size_t)sz, f) : 0;
    fclose(f);
    return b;
}

typedef struct {
    uint8_t *want;      /* the sources' DV frames / TS packets, back to back, in order */
    size_t want_n, pos;
    unsigned frames, ts, missing, mismatch;
} dumpchk_t;

static void dv_frame_cb(void *u, const uint8_t *f, unsigned len, unsigned missing, unsigned flags)
{
    (void)flags;
    dumpchk_t *c = u;
    c->frames++;
    c->missing += missing;
    if (c->pos + len > c->want_n || memcmp(c->want + c->pos, f, len) != 0)
        c->mismatch++;
    c->pos += len;
}

static void ts_cb(void *u, const uint8_t *ts, uint32_t sph)
{
    (void)sph;
    dumpchk_t *c = u;
    c->ts++;
    if (c->pos + 188 > c->want_n || memcmp(c->want + c->pos, ts, 188) != 0)
        c->mismatch++;
    c->pos += 188;
}

static int dump_mode(int argc, char **argv)
{
    for (int i = 1; i < argc; i++)
        if (!have_file(argv[i]))
            return failures ? 1 : 0;
    dumpchk_t c = { 0 };
    for (int i = 2; i < argc; i++) {
        size_t n;
        uint8_t *b = slurp(argv[i], &n);
        CHECK(b != NULL, "read a source");
        c.want = realloc(c.want, c.want_n + n);
        memcpy(c.want + c.want_n, b, n);
        c.want_n += n;
        free(b);
    }
    size_t dn;
    uint8_t *d = slurp(argv[1], &dn);
    CHECK(d && pin_dvusb_is_dump(d, dn), "dump: magic");
    CHECK((dn - PIN_DVUSB_MAGIC_LEN) % PIN_DVUSB_UNIT == 0, "dump: whole units");
    pin_dvrec_config_t rc = { NULL, dv_frame_cb, ts_cb, NULL, &c };
    rx_t x = { 0 };
    x.r = pin_dvrec_new(&rc);
    pin_fpkt_config_t fc = { PIN_FPKT_DESIGN_DV, 2, 4096, 1000, rx_record, &x };
    x.f = pin_fpkt_new(&fc);
    for (size_t o = PIN_DVUSB_MAGIC_LEN; o + PIN_DVUSB_UNIT <= dn; o += PIN_DVUSB_UNIT)
        pin_fpkt_feed(x.f, d[o], d + o + 1, PIN_FPKT_SIZE, 0);
    pin_fpkt_flush(x.f);
    pin_dvrec_flush(x.r);
    const pin_fpkt_stats_t *fs = pin_fpkt_stats(x.f);
    const pin_dvrec_stats_t *st = pin_dvrec_stats(x.r);
    CHECKEQ(fs->stream[1].lost + fs->stream[1].framing_errors + fs->crc_errors[0] + fs->crc_errors[1], 0,
            "dump: no loss, framing or CRC error");
    CHECKEQ(st->dbc_breaks + st->bad_records + st->usb_losses, 0, "dump: no break, bad record, loss");
    CHECKEQ(c.mismatch + c.missing, 0, "dump: every frame / TS packet as in the sources");
    CHECKEQ(c.pos, c.want_n, "dump: all of the sources");
    printf("%s %s: %u DV frames, %u TS packets, %llu USB packets, %llu records (%llu full)\n",
           failures ? "FAIL" : "ok", argv[1], c.frames, c.ts, (unsigned long long)fs->stream[1].packets,
           (unsigned long long)st->records, (unsigned long long)st->full);
    pin_fpkt_free(x.f);
    pin_dvrec_free(x.r);
    free(d);
    free(c.want);
    return failures ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc > 2)
        return dump_mode(argc, argv);
    for (int pal = 1; pal >= 0; pal--) {
        test_dv_clean(pal, 0, 0, 0);
        test_dv_clean(pal, 1, 0, 0);
        test_dv_clean(pal, 2, 8, 15);
        test_dv_clean(pal, 0, 32, 15);
    }
    test_pal_ntsc();
    test_hdv(0);
    test_hdv(8);
    test_drop_1394();
    test_drop_1394_frames(1);
    test_drop_1394_frames(0);
    test_drop_usb();
    test_damage();
    test_restart();
    test_misc();
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("all ok\n");
    return 0;
}
