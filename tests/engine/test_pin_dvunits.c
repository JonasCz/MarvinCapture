/*
 * Pinnacle Studio 500-USB open driver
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

/* pin_dvunits: the session's units from a synthesized dv image stream (pin_dvsynth -> pin_fpkt ->
 * pin_dvunits): DV frames whole and exact, a frame joined in the middle and a half frame at the end
 * dropped, a 1394 loss reported with its whole frames, a USB loss; HDV pictures split at the video
 * PES starts with the PAT / PMT unit first (write only), the picture in progress dropped at the end,
 * a move to another video PID; discard calls nothing. */

#include "pin_dvunits.h"
#include "pin_dvsynth.h"
#include "pin_fpkt.h"
#include "hdv_aux.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, m); failures++; } } while (0)
#define CHECKEQ(a, b, m) do { unsigned long long a_ = (unsigned long long)(a), b_ = (unsigned long long)(b); \
    if (a_ != b_) { printf("FAIL %s:%d: %s: %llu, expected %llu\n", __FILE__, __LINE__, m, a_, b_); failures++; } } while (0)

#define MAXU 64

typedef struct {
    pin_fpkt_t *f;
    pin_dvunits_t *u;
    pin_dvsynth_t *s;
    uint64_t bad_seen;
    unsigned writes, units, dv, hdv;
    size_t wlen[MAXU];
    uint8_t *wdata[MAXU];
    unsigned long loss_blocks, loss_frames, loss_calls;
} rx_t;

static int w_cb(const uint8_t *d, size_t len, void *user)
{
    rx_t *x = user;
    if (x->writes < MAXU) {
        x->wdata[x->writes] = malloc(len);
        memcpy(x->wdata[x->writes], d, len);
        x->wlen[x->writes] = len;
    }
    x->writes++;
    return 0;
}

static void u_cb(pin_dvunits_fmt_t fmt, const uint8_t *d, size_t len, void *user)
{
    rx_t *x = user;
    (void)d;
    (void)len;
    x->units++;
    x->dv += fmt == PIN_DVUNITS_FMT_DV;
    x->hdv += fmt == PIN_DVUNITS_FMT_HDV;
}

static void l_cb(unsigned long blocks, unsigned long frames, void *user)
{
    rx_t *x = user;
    x->loss_calls++;
    x->loss_blocks += blocks;
    x->loss_frames += frames;
}

static void rec(void *user, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len)
{
    rx_t *x = user;
    const pin_fpkt_stream_stats_t *s1 = &pin_fpkt_stats(x->f)->stream[PIN_FPKT_ST_ISO];
    uint64_t bad = s1->lost + s1->dropped + s1->framing_errors;
    if (bad != x->bad_seen) {
        x->bad_seen = bad;
        pin_dvunits_usb_loss(x->u);
    }
    pin_dvunits_record(x->u, stream, rtype, p, len);
}

static uint64_t now_ms;
static void out(void *user, unsigned ep, const uint8_t *pkt)
{
    rx_t *x = user;
    pin_fpkt_feed(x->f, ep, pkt, PIN_FPKT_SIZE, now_ms);
}

static rx_t *rx_new(pin_dvsynth_config_t *cfg)
{
    rx_t *x = calloc(1, sizeof(*x));
    pin_fpkt_config_t pc;
    memset(&pc, 0, sizeof(pc));
    pc.expect_design = PIN_FPKT_DESIGN_DV;
    pc.on_record = rec;
    pc.user = x;
    x->f = pin_fpkt_new(&pc);
    pin_dvunits_out_t o = { w_cb, u_cb, l_cb, x };
    x->u = pin_dvunits_new(&o);
    cfg->out = out;
    cfg->user = x;
    x->s = pin_dvsynth_new(cfg);
    return x;
}

static void rx_free(rx_t *x)
{
    for (unsigned i = 0; i < x->writes && i < MAXU; i++)
        free(x->wdata[i]);
    pin_dvsynth_free(x->s);
    pin_dvunits_free(x->u);
    pin_fpkt_free(x->f);
    free(x);
}

/* --- DV frames (as test_pin_dvsynth.c) -------------------------------------------------------------- */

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
        o[3] = pal ? 0xbf : 0x3f;
}

static unsigned dv_frame(uint8_t *f, unsigned fr, int pal)
{
    unsigned ns = pal ? 12 : 10;
    for (unsigned q = 0; q < ns; q++)
        for (unsigned b = 0; b < 150; b++)
            dif_block(f + (q * 150 + b) * 80, fr, q, b, pal);
    return ns * 150 * 80;
}

static uint8_t F[144000];

static void test_dv_clean(void)
{
    pin_dvsynth_config_t cfg = { 0 };
    cfg.xfer_packets = 8;
    rx_t *x = rx_new(&cfg);
    for (unsigned i = 0; i < 5; i++)
        pin_dvsynth_dv_frame(x->s, F, dv_frame(F, i, 1));
    pin_dvsynth_flush(x->s);
    pin_dvunits_finish(x->u);
    CHECKEQ(x->dv, 5, "DV: 5 frames");
    CHECKEQ(x->writes, 5, "DV: 5 writes");
    int exact = 1;
    for (unsigned i = 0; i < 5 && i < x->writes; i++)
        exact &= x->wlen[i] == 144000 && dv_frame(F, i, 1) && !memcmp(x->wdata[i], F, 144000);
    CHECK(exact, "DV: frames exact");
    CHECKEQ(x->loss_calls, 0, "DV: no loss");
    CHECK(pin_dvunits_format(x->u) == PIN_DVUNITS_FMT_DV, "DV: format");
    printf("ok DV: 5 PAL frames whole and exact\n");
    rx_free(x);
}

static void test_dv_join_and_tail(void)
{
    pin_dvsynth_config_t cfg = { 0 };
    cfg.drop_iso_at = 4 * 250 + 125;   /* the second half of frame 4: the end of the stream */
    cfg.drop_iso_n = 125;
    rx_t *x = rx_new(&cfg);
    pin_dvsynth_drop_iso(x->s, 40);    /* joined 40 packets into frame 0 */
    for (unsigned i = 0; i < 5; i++)
        pin_dvsynth_dv_frame(x->s, F, dv_frame(F, i, 0));
    pin_dvsynth_flush(x->s);
    pin_dvunits_finish(x->u);
    CHECKEQ(x->dv, 3, "join + tail: frames 1-3 only");
    CHECK(x->writes >= 1 && dv_frame(F, 1, 0) && !memcmp(x->wdata[0], F, 120000), "join + tail: frame 1 first");
    CHECKEQ(pin_dvunits_stats(x->u)->dv_dropped_partial, 2, "join + tail: two partial frames dropped");
    printf("ok DV: a frame joined in the middle and a half frame at the end are dropped\n");
    rx_free(x);
}

static void test_dv_loss(void)
{
    pin_dvsynth_config_t cfg = { 0 };
    cfg.drop_iso_at = 400;         /* frame 1, packet 100 .. */
    cfg.drop_iso_n = 800;          /* .. to the end of frame 3: frames 2 and 3 never arrive */
    rx_t *x = rx_new(&cfg);
    for (unsigned i = 0; i < 8; i++)
        pin_dvsynth_dv_frame(x->s, F, dv_frame(F, i, 1));
    pin_dvsynth_flush(x->s);
    pin_dvunits_finish(x->u);
    CHECKEQ(x->loss_calls, 1, "1394 loss: reported once");
    CHECKEQ(x->loss_frames, 2, "1394 loss: 2 whole frames");
    CHECKEQ(x->loss_blocks, 800, "1394 loss: 800 packets (data blocks)");
    printf("ok DV: a 1394 loss of 800 packets is 2 whole frames lost (%u frames out)\n", x->dv);
    rx_free(x);
}

static void test_usb_loss(void)
{
    pin_dvsynth_config_t cfg = { 0 };
    cfg.drop_usb_at = 300;
    cfg.drop_usb_n = 1;
    rx_t *x = rx_new(&cfg);
    for (unsigned i = 0; i < 6; i++)
        pin_dvsynth_dv_frame(x->s, F, dv_frame(F, i, 1));
    pin_dvsynth_flush(x->s);
    pin_dvunits_finish(x->u);
    CHECKEQ(pin_dvunits_stats(x->u)->usb_losses, 1, "USB loss: reported");
    CHECK(pin_dvunits_stats(x->u)->dv_partial >= 1, "USB loss: a partial frame");
    printf("ok DV: a USB loss gives a partial frame (%u frames out)\n", x->dv);
    rx_free(x);
}

/* The source's end (hardware round 13: a 700's dvout played a file whose last frame had its last 600
 * DIF blocks zero, then sent empty CIP packets and stopped): an empty packet or the stream stopping
 * makes no frame, and an all-zero DIF block is a missing block, never the header of a new (525/60)
 * frame. Before the fix each zero block opened a phantom frame: 600 of them. */
static void empty_run(rx_t *x, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        uint8_t cip[8] = { 0, 0x78, 0x00, (uint8_t)pin_dvsynth_dbc(x->s), 0x80, 0x80, 0xff, 0xff };
        pin_dvsynth_iso(x->s, cip, NULL, 0);
    }
}

static void test_dv_source_end(void)
{
    /* clean frames, then a long run of empty packets, then the source stops (and the IR restarts) */
    pin_dvsynth_config_t cfg = { 0 };
    cfg.empty_every = 15;
    rx_t *x = rx_new(&cfg);
    for (unsigned i = 0; i < 4; i++)
        pin_dvsynth_dv_frame(x->s, F, dv_frame(F, i, 1));
    empty_run(x, 8000);                 /* a second of nothing but empty packets */
    pin_dvsynth_pad(x->s);
    pin_dvsynth_restart(x->s);
    pin_dvsynth_flush(x->s);
    pin_dvunits_ir_restart(x->u);
    pin_dvunits_finish(x->u);
    const pin_dvrec_stats_t *rs = pin_dvunits_rec_stats(x->u);
    CHECKEQ(x->dv, 4, "source end, empties: 4 frames");
    CHECKEQ(rs->frames, 4, "source end, empties: pin_dvrec frames");
    CHECKEQ(rs->partial_frames, 0, "source end, empties: no partial frame");
    CHECKEQ(rs->missing_blocks, 0, "source end, empties: no missing block");
    CHECKEQ(x->loss_calls, 0, "source end, empties: no loss");
    rx_free(x);

    /* a frame with a zero-filled tail in the middle and as the last one, then empties, then the end */
    memset(&cfg, 0, sizeof(cfg));
    x = rx_new(&cfg);
    for (unsigned i = 0; i < 5; i++) {
        dv_frame(F, i, 1);
        if (i == 1 || i == 4)
            memset(F + 1200 * 80, 0, 600 * 80);   /* blocks 1200..1799 zero (sequences 8-11) */
        pin_dvsynth_dv_frame(x->s, F, 144000);
    }
    empty_run(x, 2000);
    pin_dvsynth_flush(x->s);
    rs = pin_dvunits_rec_stats(x->u);
    CHECKEQ(rs->frames, 4, "zero tail: pin_dvrec frames before the end (the last still open)");
    pin_dvunits_finish(x->u);
    CHECKEQ(rs->frames, 5, "zero tail: pin_dvrec frames = the frames sent");
    CHECKEQ(rs->partial_frames, 2, "zero tail: two partial frames");
    CHECKEQ(rs->missing_blocks, 1200, "zero tail: 600 blocks missing in each");
    CHECKEQ(rs->dif_bad_ids, 1200, "zero tail: the zero blocks are bad IDs");
    CHECKEQ(rs->frame_splits, 0, "zero tail: no frame split");
    CHECKEQ(x->dv, 4, "zero tail: 4 frames out (the partial last one dropped at the end)");
    CHECKEQ(pin_dvunits_stats(x->u)->dv_partial, 1, "zero tail: frame 1 out partial");
    CHECKEQ(pin_dvunits_stats(x->u)->dv_dropped_partial, 1, "zero tail: the last frame dropped");
    int exact = x->writes == 4;
    for (unsigned i = 0; exact && i < 4; i++) {
        dv_frame(F, i, 1);
        if (i == 1)
            memset(F + 1200 * 80, 0, 600 * 80);
        exact &= x->wlen[i] == 144000 && !memcmp(x->wdata[i], F, 144000);
    }
    CHECK(exact, "zero tail: frames 0-3 written exact, PAL size");
    CHECKEQ(x->loss_calls, 0, "zero tail: no loss");
    printf("ok DV: empty packets, the source stopping and zero-filled DIF blocks make no phantom frame\n");
    rx_free(x);
}

/* --- HDV ---------------------------------------------------------------------------------------------- */

static void psi(uint8_t *p, unsigned pid, const uint8_t *sec, unsigned n)
{
    memset(p, 0xff, 188);
    p[0] = 0x47;
    p[1] = (uint8_t)(0x40 | pid >> 8);
    p[2] = (uint8_t)pid;
    p[3] = 0x10;
    p[4] = 0;
    memcpy(p + 5, sec, n);
    uint32_t crc = hdv_crc32_mpeg(sec, n);
    p[5 + n] = (uint8_t)(crc >> 24);
    p[6 + n] = (uint8_t)(crc >> 16);
    p[7 + n] = (uint8_t)(crc >> 8);
    p[8 + n] = (uint8_t)crc;
}

static void pat(uint8_t *p)
{
    static const uint8_t s[] = { 0x00, 0xb0, 0x0d, 0x00, 0x01, 0xc1, 0x00, 0x00, 0x00, 0x01, 0xe1, 0x00 };
    psi(p, 0, s, sizeof(s));
}

static void pmt(uint8_t *p, unsigned vpid)
{
    uint8_t s[] = { 0x02, 0xb0, 0x12, 0x00, 0x01, 0xc1, 0x00, 0x00, 0xe0, 0x00, 0xf0, 0x00,
                    0x02, (uint8_t)(0xe0 | vpid >> 8), (uint8_t)vpid, 0xf0, 0x00 };
    psi(p, 0x100, s, sizeof(s));
}

/* the first packet of a picture: PES start (+ a sequence header when gop) */
static void vstart(uint8_t *p, unsigned pid, int gop, unsigned k)
{
    memset(p, 0, 188);
    p[0] = 0x47;
    p[1] = (uint8_t)(0x40 | pid >> 8);
    p[2] = (uint8_t)pid;
    p[3] = (uint8_t)(0x10 | (k & 15));
    static const uint8_t pes[] = { 0, 0, 1, 0xe0, 0, 0, 0x80, 0x80, 0x05, 0x21, 0, 1, 0, 1 };
    memcpy(p + 4, pes, sizeof(pes));
    if (gop) {
        p[18] = 0; p[19] = 0; p[20] = 1; p[21] = 0xb3;
    } else {
        p[18] = 0; p[19] = 0; p[20] = 1; p[21] = 0x00;
    }
}

static void vcont(uint8_t *p, unsigned pid, unsigned k)
{
    memset(p, 0x55, 188);
    p[0] = 0x47;
    p[1] = (uint8_t)(pid >> 8);
    p[2] = (uint8_t)pid;
    p[3] = (uint8_t)(0x10 | (k & 15));
}

static void test_hdv(void)
{
    pin_dvsynth_config_t cfg = { 0 };
    rx_t *x = rx_new(&cfg);
    enum { MAXP = 64 };
    static uint8_t ts[MAXP * 188];
    unsigned n = 0;
    pat(ts + 188 * n++);
    pmt(ts + 188 * n++, 0x810);
    for (unsigned pic = 0; pic < 4; pic++) {
        vstart(ts + 188 * n++, 0x810, pic == 0, pic * 4);
        for (unsigned k = 1; k < 4; k++)
            vcont(ts + 188 * n++, 0x810, pic * 4 + k);
    }
    /* the pictures move to PID 0x820 (two GOP starts there), then one more picture there */
    for (unsigned g = 0; g < 3; g++) {
        vstart(ts + 188 * n++, 0x820, g < 2, 0);
        vcont(ts + 188 * n++, 0x820, 1);
    }
    for (unsigned i = 0; i < n; i += 2)
        pin_dvsynth_hdv_packet(x->s, ts + 188 * i, n - i >= 2 ? 2 : 1, NULL);
    pin_dvsynth_flush(x->s);
    pin_dvunits_finish(x->u);
    const pin_dvunits_stats_t *st = pin_dvunits_stats(x->u);
    CHECKEQ(st->hdv_aux_units, 1, "HDV: one PAT/PMT unit");
    CHECK(x->writes >= 1 && x->wlen[0] == 2 * 188 && !memcmp(x->wdata[0], ts, 2 * 188), "HDV: PAT + PMT first, write only");
    CHECK(x->writes >= 2 && x->wlen[1] == 4 * 188 && !memcmp(x->wdata[1], ts + 2 * 188, 4 * 188), "HDV: picture 0 whole");
    CHECKEQ(st->hdv_pid_switches, 1, "HDV: PID switch");
    /* pictures 0-2 on 0x810 emitted, picture 3 (it ran on into the first GOP on 0x820) dropped at the
     * switch; on 0x820 the second GOP's picture is emitted when the next start comes, the last one
     * is dropped at the end */
    CHECKEQ(x->hdv, 4, "HDV: pictures out");
    CHECK(pin_dvunits_format(x->u) == PIN_DVUNITS_FMT_HDV, "HDV: format");
    printf("ok HDV: PAT/PMT unit, %u pictures, PID switch, the picture in progress dropped at the end\n", x->hdv);
    rx_free(x);
}

static void test_discard(void)
{
    pin_dvsynth_config_t cfg = { 0 };
    rx_t *x = rx_new(&cfg);
    pin_dvsynth_dv_frame(x->s, F, dv_frame(F, 0, 1));
    pin_dvsynth_flush(x->s);
    pin_dvunits_discard(x->u);
    CHECKEQ(x->writes, 0, "discard: nothing written");
    pin_dvsynth_restart(x->s);
    pin_dvsynth_dv_frame(x->s, F, dv_frame(F, 1, 1));
    pin_dvsynth_flush(x->s);
    pin_dvunits_finish(x->u);
    CHECKEQ(x->dv, 1, "after discard: the next frame");
    printf("ok discard: no callback, the next stream starts clean\n");
    rx_free(x);
}

int main(void)
{
    test_dv_clean();
    test_dv_join_and_tail();
    test_dv_loss();
    test_usb_loss();
    test_dv_source_end();
    test_hdv();
    test_discard();
    if (failures) {
        printf("test_pin_dvunits: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_pin_dvunits: all passed\n");
    return 0;
}
