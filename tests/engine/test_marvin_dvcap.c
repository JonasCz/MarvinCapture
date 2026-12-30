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

/* marvin_dvcap (MarvinFpgaTool fw-dv-capture's pure parts): the raw IR decoder against a model of the
 * FW3226's buffer-fill + isochHeader writes
 * (docs/reference/fpga-dv.md#what-the-fw3226-writes): packed 4 KB buffer with packets across its end, descriptor re-read per
 * packet, byte-reversed payload, byte-swapped headers, a bad event code, gaps, the dump file. (The dev tool's channel rule, summary
 * numbers and IR watchdog are not unit tested.) */

#include "marvin_dvcap.h"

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
    marvin_dvcap_raw_t *d;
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
    marvin_dvcap_raw_feed(f->d, f->off, q);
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
static void on_packet(void *user, const marvin_dvcap_raw_packet_t *p)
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
    marvin_dvcap_raw_t *d = malloc(sizeof(*d));
    marvin_dvcap_raw_init(d, on_packet, NULL);
    fw_t f;
    memset(&f, 0, sizeof(f));
    f.d = d;
    g_cb = g_cb_trunc = 0;
    run(&f, 10, -1);
    marvin_dvcap_raw_finish(d);
    const marvin_dvcap_raw_stats_t *s = &d->st;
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
    marvin_dvcap_raw_t *d = malloc(sizeof(*d));
    marvin_dvcap_raw_init(d, NULL, NULL);
    fw_t f;
    memset(&f, 0, sizeof(f));
    f.d = d;
    packet(&f, 1, 0x11);
    packet(&f, 0, 0x11);
    CHECKEQ(d->st.first_header, (488u << 16) | (1u << 14) | (63u << 8) | 0xa0u, "first header");
    CHECKEQ(d->st.first_data_trailer >> 16, 0x8411, "trailer xferStatus: run, active, ack_complete");
    CHECKEQ(d->st.first_cip[1], 0x78, "first CIP DBS");
    CHECK(marvin_dvcap_raw_report(null_out(), &d->st) == 1, "report: as assumed");
    free(d);
}

static void test_raw_refetch(void)
{
    marvin_dvcap_raw_t *d = malloc(sizeof(*d));
    marvin_dvcap_raw_init(d, NULL, NULL);
    fw_t f;
    memset(&f, 0, sizeof(f));
    f.d = d;
    f.refetch = 1;
    run(&f, 4, -1);
    CHECKEQ(d->st.packets, 64, "packets");
    CHECKEQ(d->st.at_buffer_start, 64, "every packet at offset 0");
    CHECKEQ(d->st.gaps, 0, "offset 0 at a header is not a gap");
    CHECKEQ(d->st.descriptor_wraps, 0, "no wraps");
    CHECK(marvin_dvcap_raw_report(null_out(), &d->st) == 1, "report: as assumed");
    free(d);
}

static void test_raw_swapped_payload(void)
{
    marvin_dvcap_raw_t *d = malloc(sizeof(*d));
    marvin_dvcap_raw_init(d, NULL, NULL);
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
    CHECK(marvin_dvcap_raw_report(null_out(), &d->st) == 0, "report: not as assumed");
    free(d);
}

static void test_raw_swapped_values(void)
{
    marvin_dvcap_raw_t *d = malloc(sizeof(*d));
    marvin_dvcap_raw_init(d, NULL, NULL);
    fw_t f;
    memset(&f, 0, sizeof(f));
    f.d = d;
    f.swap_values = 1;
    run(&f, 2, -1);
    CHECKEQ(d->st.packets, 32, "packets");
    CHECKEQ(d->st.header_swapped, 32, "headers byte-swapped");
    CHECKEQ(d->st.events[0x11], 32, "trailers decoded swapped");
    CHECKEQ(d->st.cip_wire, 30, "payload still in wire order");
    CHECK(marvin_dvcap_raw_report(null_out(), &d->st) == 0, "report: not as assumed");
    free(d);
}

static void test_raw_bad_event(void)
{
    marvin_dvcap_raw_t *d = malloc(sizeof(*d));
    marvin_dvcap_raw_init(d, NULL, NULL);
    fw_t f;
    memset(&f, 0, sizeof(f));
    f.d = d;
    run(&f, 2, 5);
    CHECKEQ(d->st.events[0x1d], 1, "one ack_data_error");
    CHECKEQ(d->st.events[0x11], 31, "the rest ack_complete");
    CHECK(marvin_dvcap_raw_report(null_out(), &d->st) == 0, "report flags it");
    CHECK(!strcmp(marvin_dvcap_event_name(0x11), "ack_complete") && !strcmp(marvin_dvcap_event_name(0x05), "evt_overrun") &&
          !strcmp(marvin_dvcap_event_name(0x01), "?"), "event names");
    free(d);
}

/* Hardware round 8: the FW3226's IR FIFO overflowed; the packet keeps dataLength 488, its first 24
 * payload bytes are right, the rest is a repeated 0x00144233 (xferStatus 0014: run clear, event 14,
 * timeStamp 4233), the trailer is that quadlet too. */
static unsigned long long g_fill_cb;
static int g_fill_at;
static void on_fill(void *user, const marvin_dvcap_raw_packet_t *p)
{
    (void)user;
    if (p->fill_at >= 0) {
        g_fill_cb++;
        g_fill_at = p->fill_at;
    }
}

static void test_raw_overflow_fill(void)
{
    marvin_dvcap_raw_t *d = malloc(sizeof(*d));
    marvin_dvcap_raw_init(d, on_fill, NULL);
    fw_t f;
    memset(&f, 0, sizeof(f));
    f.d = d;
    g_fill_cb = 0;
    g_fill_at = -2;
    run(&f, 1, -1);
    /* the cut packet: header, CIP, 16 good bytes, then the fill to 488 bytes, the fill as the trailer */
    put(&f, (488u << 16) | (1u << 14) | (63u << 8) | 0xa0u);
    put(&f, 0x00007801u | (uint32_t)f.dbc << 24);
    put(&f, 0xffff8080u);
    put(&f, 0x00000790u); put(&f, 0x07060504u); put(&f, 0x0b0a0908u); put(&f, 0x0f0e0d0cu);
    for (unsigned i = 24; i < 488; i += 4)
        put(&f, 0x00144233u);
    put(&f, 0x00144233u);
    f.dbc = (f.dbc + 1) & 0xff;
    f.cycle++;
    run(&f, 1, -1);
    marvin_dvcap_raw_finish(d);
    CHECKEQ(d->st.fill_packets, 1, "overflow: one cut + filled packet");
    CHECKEQ(d->st.fill_quadlets, (488 - 24) / 4, "overflow: fill quadlets");
    CHECKEQ(d->st.first_fill, 0x00144233u, "overflow: the fill value");
    CHECKEQ(g_fill_cb, 1, "overflow: marked in the packet callback");
    CHECKEQ(g_fill_at, 24, "overflow: fill at payload byte 24");
    CHECKEQ(d->st.run_clear, 1, "overflow: its trailer has run clear");
    CHECK(marvin_dvcap_raw_report(null_out(), &d->st) == 0, "overflow: report not ok");
    /* zero payloads (silence) and ordinary data are no fill */
    CHECKEQ(d->st.packets, 33, "overflow: packets decoded around it");
    free(d);
}

static void test_raw_gap(void)
{
    marvin_dvcap_raw_t *d = malloc(sizeof(*d));
    marvin_dvcap_raw_init(d, on_packet, NULL);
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
    marvin_dvcap_raw_init(d, NULL, NULL);
    memset(&f, 0, sizeof(f));
    f.d = d;
    packet(&f, 1, 0x11);
    marvin_dvcap_raw_feed(d, f.off, (488u << 16) | (1u << 14) | (63u << 8) | 0xa0u);
    marvin_dvcap_raw_feed(d, f.off + 4, 0x12345678);
    marvin_dvcap_raw_gap(d);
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
    marvin_dvcap_dump_quadlet(fp, 0xffc, 0x01e87fa0);
    marvin_dvcap_dump_gap(fp);
    marvin_dvcap_dump_quadlet(fp, 0x000, 0x8411abcd);
    rewind(fp);
    char line[128];
    uint32_t off = 0, q = 0;
    int kinds[4], n = 0;
    uint32_t offs[4] = { 0 }, qs[4] = { 0 };
    while (n < 4 && fgets(line, sizeof line, fp)) {
        kinds[n] = marvin_dvcap_dump_parse(line, &off, &q);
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
    CHECKEQ(marvin_dvcap_dump_parse("stream 1 record\n", &off, &q), -1, "not a dump line");
    CHECKEQ(marvin_dvcap_dump_parse("1000 00000000\n", &off, &q), -1, "offset out of range");
    CHECKEQ(marvin_dvcap_dump_parse("\n", &off, &q), 0, "blank");
}

/* The IR watchdog, polled every 100 ms from *t on for ms: data comes, or not. Restarts done. */
static unsigned wd_run(marvin_dvcap_wd_t *w, uint64_t *t, uint64_t *records, unsigned ms, int data, int quiet, int dead)
{
    unsigned n = 0;
    for (unsigned k = 0; k < ms / 100; k++) {
        *t += 100;
        *records += data ? 10 : 0;
        marvin_dvcap_wd_in_t in;
        memset(&in, 0, sizeof(in));
        in.now_ms = *t;
        in.records = *records;
        in.had_data = 1;
        in.quiet = quiet;
        in.ctl_ok = 1;
        in.ctl = dead ? 0x8800u : 0x8000u;
        const int why = marvin_dvcap_wd_poll(w, &in, NULL);
        if (why == MARVIN_DVCAP_WD_NONE)
            continue;
        marvin_dvcap_wd_restarted(w, why, *t, 0, 0, 0);
        n++;
    }
    return n;
}

static void test_watchdog(void)
{
    marvin_dvcap_wd_t w;
    uint64_t t = 1000, rec = 1;
    marvin_dvcap_wd_init(&w, 1, t);
    wd_run(&w, &t, &rec, 5000, 1, 0, 0);
    CHECK(wd_run(&w, &t, &rec, 120000, 0, 1, 0) == 0 && w.restarts == 0, "a deck that winds: silence is no reason");
    CHECK(wd_run(&w, &t, &rec, 1000, 0, 1, 1) == 1, "a dead context is one all the same");
    wd_run(&w, &t, &rec, 15000, 1, 0, 0);
    CHECK(wd_run(&w, &t, &rec, 1000, 0, 0, 0) == 1, "silence that nobody expects");
    /* a source off for an hour uses up its restarts, not those for a fault */
    CHECK(wd_run(&w, &t, &rec, 3600000, 0, 0, 0) < 20, "bounded");
    wd_run(&w, &t, &rec, 15000, 1, 0, 0);
    CHECK(w.silent_ms == w.silent_ms0, "after a while of data the wait is short again");
    CHECK(wd_run(&w, &t, &rec, 1000, 0, 0, 0) == 1, "and silence is looked at again");
    wd_run(&w, &t, &rec, 15000, 1, 0, 0);
    CHECK(wd_run(&w, &t, &rec, 200000, 0, 0, 1) == 19, "a dead context: 20 in all");
}

int main(void)
{
    test_watchdog();
    test_raw_packed();
    test_raw_first_header();
    test_raw_refetch();
    test_raw_swapped_payload();
    test_raw_swapped_values();
    test_raw_bad_event();
    test_raw_gap();
    test_raw_overflow_fill();
    test_dump_file();
    if (failures) {
        printf("test_marvin_dvcap: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_marvin_dvcap: all passed\n");
    return 0;
}
