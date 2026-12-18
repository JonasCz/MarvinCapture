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

/* pin_dvcap (MarvinFpgaTool fw-dv-capture's pure parts): the channel rule, the capture summary's
 * numbers, and the raw IR decoder against a model of the FW3226's buffer-fill + isochHeader writes
 * (phase2-dv-capture.md 2.3): packed 4 KB buffer with packets across its end, descriptor re-read per
 * packet, byte-reversed payload, byte-swapped headers, a bad event code, gaps, the dump file. */

#include "pin_dvcap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, m); failures++; } } while (0)
#define CHECKEQ(a, b, m) do { unsigned long long a_ = (unsigned long long)(a), b_ = (unsigned long long)(b); \
    if (a_ != b_) { printf("FAIL %s:%d: %s: %llu, expected %llu\n", __FILE__, __LINE__, m, a_, b_); failures++; } } while (0)

static uint32_t bswap(uint32_t v) { return v >> 24 | (v >> 8 & 0xff00u) | (v << 8 & 0xff0000u) | v << 24; }

/* ------------------------------------------------------------------ the FW3226 model */

typedef struct {
    pin_dvcap_raw_t *d;
    uint32_t off;
    int refetch;          /* every packet at offset 0 */
    int swap_payload;     /* payload quadlets byte-reversed */
    int swap_values;      /* header and trailer byte-swapped */
    unsigned dbc, cycle;
    unsigned skip_at, skipped;   /* drop quadlets (a gap): from quadlet number skip_at, skipped of them */
    unsigned n;
} fw_t;

static void put(fw_t *f, uint32_t q)
{
    unsigned k = f->n++;
    if (f->skipped && k >= f->skip_at && k < f->skip_at + f->skipped) {
        f->off = (f->off + 4) & 0xfff;
        return;
    }
    pin_dvcap_raw_feed(f->d, f->off, q);
    f->off = (f->off + 4) & 0xfff;
}

/* one packet on channel 63, tag 1: DV (data 1) or empty (data 0); evt = the trailer's event code */
static void packet(fw_t *f, int data, unsigned evt)
{
    uint8_t p[488];
    unsigned len = data ? 488 : 8;
    memset(p, 0, sizeof(p));
    p[0] = 0x01; p[1] = 0x78; p[2] = 0x00; p[3] = (uint8_t)f->dbc;   /* SID 1, DBS 120, FN 0, DBC */
    p[4] = 0x80; p[5] = 0x80; p[6] = 0xff; p[7] = 0xff;              /* EOH 10, FMT 0, FDF 80 (50), SYT */
    if (data) {
        for (unsigned b = 0; b < 6; b++) {
            uint8_t *blk = p + 8 + 80 * b;
            blk[0] = 0x90; blk[1] = 0x07; blk[2] = (uint8_t)b; blk[3] = 0x0f;   /* video, Dseq 0, DBN b */
            for (unsigned i = 4; i < 80; i++)
                blk[i] = (uint8_t)(i + b);
        }
        f->dbc = (f->dbc + 1) & 0xff;
    }
    if (f->refetch)
        f->off = 0;
    uint32_t h = (uint32_t)len << 16 | 1u << 14 | 63u << 8 | 0xa0u;
    put(f, f->swap_values ? bswap(h) : h);
    for (unsigned i = 0; i < len; i += 4) {
        uint32_t q = p[i] | (uint32_t)p[i + 1] << 8 | (uint32_t)p[i + 2] << 16 | (uint32_t)p[i + 3] << 24;
        put(f, f->swap_payload ? bswap(q) : q);
    }
    uint32_t t = (0x8400u | evt) << 16 | (f->cycle & 0x1fff);
    f->cycle = (f->cycle + 1) % 8000;
    put(f, f->swap_values ? bswap(t) : t);
}

/* 16 cycles of DV: 15 data + 1 empty, n times */
static void run(fw_t *f, unsigned n, int bad_at)
{
    for (unsigned k = 0; k < n * 16; k++)
        packet(f, k % 16 != 15, (int)k == bad_at ? 0x1d : 0x11);
}

static unsigned long long g_cb, g_cb_trunc;
static void on_packet(void *user, const pin_dvcap_raw_packet_t *p)
{
    (void)user;
    if (p->truncated)
        g_cb_trunc++;
    else
        g_cb++;
}

static FILE *null_out(void)
{
    static FILE *f;
    if (!f)
        f = fopen(
#ifdef _WIN32
            "NUL",
#else
            "/dev/null",
#endif
            "w");
    return f ? f : stdout;
}

static void test_raw_packed(void)
{
    pin_dvcap_raw_t *d = malloc(sizeof(*d));
    pin_dvcap_raw_init(d, on_packet, NULL);
    fw_t f;
    memset(&f, 0, sizeof(f));
    f.d = d;
    g_cb = g_cb_trunc = 0;
    run(&f, 10, -1);
    pin_dvcap_raw_finish(d);
    const pin_dvcap_raw_stats_t *s = &d->st;
    CHECKEQ(s->packets, 160, "packets");
    CHECKEQ(g_cb, 160, "callbacks");
    CHECKEQ(s->empty, 10, "empty");
    CHECKEQ(s->data, 150, "data");
    CHECKEQ(s->cip_wire, 150, "CIP in wire order");
    CHECKEQ(s->cip_swapped, 0, "no swapped CIP");
    CHECKEQ(s->dif_ok_wire, 150, "DIF IDs in wire order");
    CHECKEQ(s->dif_ok_swapped, 0, "DIF IDs not ok swapped");
    CHECKEQ(s->events[0x11], 160, "ack_complete");
    CHECKEQ(s->run_clear, 0, "run set");
    CHECKEQ(s->gaps, 0, "no gaps");
    CHECKEQ(s->truncated, 0, "none truncated");
    CHECKEQ(s->bad_headers, 0, "no bad headers");
    CHECKEQ(s->dbc_breaks, 0, "DBC continuous (empties carry the next DBC)");
    CHECKEQ(s->cycle_jumps, 0, "cycles continuous");
    CHECK(s->descriptor_wraps > 0, "packets across the 4 KB buffer end");
    CHECK(s->at_buffer_start < s->packets, "packed, not one per buffer");
    CHECKEQ(s->channels, 1ull << 63, "channel 63");
    CHECKEQ(s->tags, 2, "tag 1");
    CHECKEQ(s->len_hist[1], 150, "488-byte packets");
    CHECKEQ(s->len_min, 488, "len min");
    CHECKEQ(s->first_header, 0x01e87fa0u, "first header: 488 bytes, tag 1, channel 63, tcode a");
    free(d);
}

static void test_raw_first_header(void)
{
    pin_dvcap_raw_t *d = malloc(sizeof(*d));
    pin_dvcap_raw_init(d, NULL, NULL);
    fw_t f;
    memset(&f, 0, sizeof(f));
    f.d = d;
    packet(&f, 1, 0x11);
    packet(&f, 0, 0x11);
    CHECKEQ(d->st.first_header, (488u << 16) | (1u << 14) | (63u << 8) | 0xa0u, "first header");
    CHECKEQ(d->st.first_data_trailer >> 16, 0x8411, "trailer xferStatus: run, active, ack_complete");
    CHECKEQ(d->st.first_cip[1], 0x78, "first CIP DBS");
    CHECK(pin_dvcap_raw_report(null_out(), &d->st) == 1, "report: as assumed");
    free(d);
}

static void test_raw_refetch(void)
{
    pin_dvcap_raw_t *d = malloc(sizeof(*d));
    pin_dvcap_raw_init(d, NULL, NULL);
    fw_t f;
    memset(&f, 0, sizeof(f));
    f.d = d;
    f.refetch = 1;
    run(&f, 4, -1);
    CHECKEQ(d->st.packets, 64, "packets");
    CHECKEQ(d->st.at_buffer_start, 64, "every packet at offset 0");
    CHECKEQ(d->st.gaps, 0, "offset 0 at a header is not a gap");
    CHECKEQ(d->st.descriptor_wraps, 0, "no wraps");
    CHECK(pin_dvcap_raw_report(null_out(), &d->st) == 1, "report: as assumed");
    free(d);
}

static void test_raw_swapped_payload(void)
{
    pin_dvcap_raw_t *d = malloc(sizeof(*d));
    pin_dvcap_raw_init(d, NULL, NULL);
    fw_t f;
    memset(&f, 0, sizeof(f));
    f.d = d;
    f.swap_payload = 1;
    run(&f, 2, -1);
    CHECKEQ(d->st.packets, 32, "packets");
    CHECKEQ(d->st.cip_wire, 0, "no CIP in wire order");
    CHECKEQ(d->st.cip_swapped, 30, "CIPs byte-reversed");
    CHECKEQ(d->st.dif_ok_swapped, 30, "DIF IDs byte-reversed");
    CHECKEQ(d->st.dbc_breaks, 0, "DBC continuous in the swapped reading");
    CHECK(pin_dvcap_raw_report(null_out(), &d->st) == 0, "report: not as assumed");
    free(d);
}

static void test_raw_swapped_values(void)
{
    pin_dvcap_raw_t *d = malloc(sizeof(*d));
    pin_dvcap_raw_init(d, NULL, NULL);
    fw_t f;
    memset(&f, 0, sizeof(f));
    f.d = d;
    f.swap_values = 1;
    run(&f, 2, -1);
    CHECKEQ(d->st.packets, 32, "packets");
    CHECKEQ(d->st.header_swapped, 32, "headers byte-swapped");
    CHECKEQ(d->st.events[0x11], 32, "trailers decoded swapped");
    CHECKEQ(d->st.cip_wire, 30, "payload still in wire order");
    CHECK(pin_dvcap_raw_report(null_out(), &d->st) == 0, "report: not as assumed");
    free(d);
}

static void test_raw_bad_event(void)
{
    pin_dvcap_raw_t *d = malloc(sizeof(*d));
    pin_dvcap_raw_init(d, NULL, NULL);
    fw_t f;
    memset(&f, 0, sizeof(f));
    f.d = d;
    run(&f, 2, 5);
    CHECKEQ(d->st.events[0x1d], 1, "one ack_data_error");
    CHECKEQ(d->st.events[0x11], 31, "the rest ack_complete");
    CHECK(pin_dvcap_raw_report(null_out(), &d->st) == 0, "report flags it");
    CHECK(!strcmp(pin_dvcap_event_name(0x11), "ack_complete") && !strcmp(pin_dvcap_event_name(0x05), "evt_overrun") &&
          !strcmp(pin_dvcap_event_name(0x01), "?"), "event names");
    free(d);
}

static void test_raw_gap(void)
{
    pin_dvcap_raw_t *d = malloc(sizeof(*d));
    pin_dvcap_raw_init(d, on_packet, NULL);
    fw_t f;
    memset(&f, 0, sizeof(f));
    f.d = d;
    f.skip_at = 124 * 3 + 50;   /* inside the 4th packet (124 quadlets per DV packet) */
    f.skipped = 200;            /* the rest of it and part of the 5th */
    g_cb = g_cb_trunc = 0;
    run(&f, 2, -1);
    CHECKEQ(d->st.gaps, 1, "one gap (offset jump)");
    CHECKEQ(d->st.truncated, 1, "the 4th packet truncated");
    CHECKEQ(g_cb_trunc, 1, "truncated callback");
    CHECK(d->st.bad_headers > 0, "the 5th packet's tail skipped while searching a header");
    CHECK(d->st.packets >= 32 - 3 && d->st.packets <= 32 - 2, "the others decoded");
    CHECKEQ(d->st.dbc_breaks, 0, "a gap resets the DBC check");
    /* an explicit gap (stream-0 loss) mid-packet */
    pin_dvcap_raw_init(d, NULL, NULL);
    memset(&f, 0, sizeof(f));
    f.d = d;
    packet(&f, 1, 0x11);
    pin_dvcap_raw_feed(d, f.off, (488u << 16) | (1u << 14) | (63u << 8) | 0xa0u);
    pin_dvcap_raw_feed(d, f.off + 4, 0x12345678);
    pin_dvcap_raw_gap(d);
    CHECKEQ(d->st.truncated, 1, "explicit gap truncates");
    f.off = 0x800;
    packet(&f, 1, 0x11);
    CHECKEQ(d->st.packets, 2, "decoding goes on after the gap");
    CHECKEQ(d->st.gaps, 1, "the explicit gap only (offsets restart)");
    free(d);
}

static void test_dump_file(void)
{
    FILE *fp = tmpfile();
    CHECK(fp != NULL, "tmpfile");
    if (!fp)
        return;
    fprintf(fp, "# fw-dv-capture raw IR dump\n");
    pin_dvcap_dump_quadlet(fp, 0xffc, 0x01e87fa0);
    pin_dvcap_dump_gap(fp);
    pin_dvcap_dump_quadlet(fp, 0x000, 0x8411abcd);
    rewind(fp);
    char line[128];
    uint32_t off = 0, q = 0;
    int kinds[4], n = 0;
    uint32_t offs[4] = { 0 }, qs[4] = { 0 };
    while (n < 4 && fgets(line, sizeof line, fp)) {
        kinds[n] = pin_dvcap_dump_parse(line, &off, &q);
        offs[n] = off;
        qs[n] = q;
        n++;
    }
    fclose(fp);
    CHECKEQ(n, 4, "lines");
    CHECKEQ(kinds[0], 0, "comment");
    CHECKEQ(kinds[1], 1, "quadlet");
    CHECKEQ(offs[1], 0xffc, "offset");
    CHECKEQ(qs[1], 0x01e87fa0u, "data");
    CHECKEQ(kinds[2], 2, "gap");
    CHECKEQ(kinds[3], 1, "quadlet");
    CHECKEQ(qs[3], 0x8411abcdu, "data 2");
    CHECKEQ(pin_dvcap_dump_parse("stream 1 record\n", &off, &q), -1, "not a dump line");
    CHECKEQ(pin_dvcap_dump_parse("1000 00000000\n", &off, &q), -1, "offset out of range");
    CHECKEQ(pin_dvcap_dump_parse("\n", &off, &q), 0, "blank");
}

static void test_channel(void)
{
    int why = -1;
    CHECKEQ(pin_dvcap_channel(-1, 0, 0, &why), 63, "no oPCR: broadcast 63");
    CHECKEQ(why, PIN_DVCAP_CH_BROADCAST, "why broadcast");
    CHECKEQ(pin_dvcap_channel(-1, 1, 0x80000000u | 5u << 16, &why), 5, "oPCR channel 5");
    CHECKEQ(why, PIN_DVCAP_CH_OPCR, "why oPCR");
    CHECKEQ(pin_dvcap_channel(-1, 1, 5u << 16, &why), 63, "off-line oPCR: 63");
    CHECKEQ(pin_dvcap_channel(0, 1, 0x80000000u | 5u << 16, &why), 0, "override 0");
    CHECKEQ(why, PIN_DVCAP_CH_OVERRIDE, "why override");
    CHECKEQ(pin_dvcap_channel(64, 0, 0, NULL), 63, "override out of range ignored");
}

static void test_summary(void)
{
    pin_dvrec_stats_t r;
    memset(&r, 0, sizeof(r));
    r.records = 7500;
    r.full = 1;
    r.compact = 7499;
    r.data_bytes = 7500ull * 480;
    r.record_bytes = r.data_bytes + 8;
    r.frames = 25;
    pin_dvcap_sum_in_t in;
    memset(&in, 0, sizeof(in));
    in.secs = 1.0;
    in.rec = &r;
    in.s1_packets = 7400;   /* 7400 x 500 payload bytes >= 3,615,008 record bytes */
    in.s1_records = 7500;
    in.usb_bytes = 7600ull * 512;
    pin_dvcap_sum_t s;
    pin_dvcap_summary(&in, PIN_DVREC_FMT_DV, &s);
    double want_rec = 100.0 * (2.0 * 7500 + 8) / (7500.0 * 480);
    double want_usb = 100.0 * (7400.0 * 512 - 7500.0 * 480) / (7500.0 * 480);
    CHECK(s.record_overhead_pct > want_rec - 1e-9 && s.record_overhead_pct < want_rec + 1e-9, "record overhead");
    CHECK(s.record_overhead_pct > 0.41 && s.record_overhead_pct < 0.42, "record overhead ~0.42 %");
    CHECK(s.usb_overhead_pct > want_usb - 1e-9 && s.usb_overhead_pct < want_usb + 1e-9, "USB overhead");
    CHECK(s.data_mb_s > 3.599 && s.data_mb_s < 3.601, "data MB/s");
    CHECK(s.frames_s > 24.99 && s.frames_s < 25.01, "frames / s");
    CHECKEQ(s.empty_est, 500, "empty packets: 8000 - 7500");
    CHECK(s.clean && !s.no_data, "clean");
    /* the data started late: the rates and the empty estimate follow the data span */
    in.secs = 3.0;
    in.data_secs = 1.0;
    pin_dvcap_summary(&in, PIN_DVREC_FMT_DV, &s);
    CHECKEQ(s.empty_est, 500, "empty packets over the data span only");
    CHECK(s.data_mb_s > 3.599 && s.data_mb_s < 3.601, "data MB/s over the data span");
    in.data_secs = 0;
    in.secs = 1.0;
    /* losses on both sides */
    r.dbc_breaks = 1;
    r.blocks_lost = 16;
    in.s1_lost = 2;
    in.s1_dropped = 3;
    pin_dvcap_summary(&in, PIN_DVREC_FMT_DV, &s);
    CHECKEQ(s.lost_1394_blocks, 16, "1394 side");
    CHECKEQ(s.lost_usb_packets, 2, "USB packets");
    CHECKEQ(s.lost_usb_records, 3, "FPGA drops");
    CHECK(!s.clean, "not clean");
    /* HDV: no empty estimate */
    pin_dvcap_summary(&in, PIN_DVREC_FMT_MPEG2TS, &s);
    CHECKEQ(s.empty_est, 0, "HDV: no estimate");
    pin_dvcap_summary_print(null_out(), &in, &s);
    /* nothing received */
    memset(&r, 0, sizeof(r));
    memset(&in, 0, sizeof(in));
    in.rec = &r;
    pin_dvcap_summary(&in, -1, &s);
    CHECK(!s.clean, "no records: not clean");
    CHECK(s.no_data, "no records, no loss: NO DATA");
    r.dbc_breaks = 1;
    pin_dvcap_summary(&in, -1, &s);
    CHECK(!s.no_data && !s.clean, "loss without records: not NO DATA");
    r.dbc_breaks = 0;
    in.s1_lost = 1;
    pin_dvcap_summary(&in, -1, &s);
    CHECK(!s.no_data, "USB loss without records: not NO DATA");
    CHECK(s.record_overhead_pct == 0 && s.data_mb_s == 0, "no division by zero");
}

int main(void)
{
    test_channel();
    test_summary();
    test_raw_packed();
    test_raw_first_header();
    test_raw_refetch();
    test_raw_swapped_payload();
    test_raw_swapped_values();
    test_raw_bad_event();
    test_raw_gap();
    test_dump_file();
    if (failures) {
        printf("test_pin_dvcap: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_pin_dvcap: all passed\n");
    return 0;
}
