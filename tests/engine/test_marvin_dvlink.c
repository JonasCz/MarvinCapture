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

/* marvin_dvlink without a device: the reader side (marvin_dvlink_feed_usb, as the USB thread calls it)
 * splits a synthesized dv image stream; marvin_dvlink_take_iso hands the IR records to marvin_dvunits on
 * the caller's thread, with a USB loss reported before the next record; a ring too small for the
 * backlog counts its overflow and reports it as a loss, whole records only; two links at once, each
 * on its thread, stay apart; nothing is up (service fails). */

#include "marvin_dvlink.h"
#include "marvin_dvsynth.h"
#include "marvin_dvunits.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, m); failures++; } } while (0)

static unsigned frames_ok;
static uint8_t F[144000];

static void dif_frame(uint8_t *f, unsigned fr)
{
    for (unsigned q = 0; q < 12; q++)
        for (unsigned b = 0; b < 150; b++) {
            uint8_t *o = f + (q * 150 + b) * 80;
            unsigned sct, dbn;
            if (b == 0) { sct = 0; dbn = 0; }
            else if (b < 3) { sct = 1; dbn = b - 1; }
            else if (b < 6) { sct = 2; dbn = b - 3; }
            else { unsigned g = (b - 6) / 16, k = (b - 6) % 16; if (k == 0) { sct = 3; dbn = g; } else { sct = 4; dbn = 15 * g + k - 1; } }
            o[0] = (uint8_t)(sct << 5 | 7);
            o[1] = (uint8_t)(q << 4 | 7);
            o[2] = (uint8_t)dbn;
            for (unsigned i = 3; i < 80; i++)
                o[i] = (uint8_t)(fr * 17 + q * 5 + b + i);
            if (b == 0)
                o[3] = 0xbf;
        }
}

static unsigned want_fr;
static int on_write(const uint8_t *d, size_t len, void *user)
{
    (void)user;
    dif_frame(F, want_fr);
    frames_ok += len == 144000 && !memcmp(d, F, len);
    want_fr++;
    return 0;
}

static marvin_dvlink_t *g_lk;
static void out(void *user, unsigned ep, const uint8_t *pkt)
{
    (void)user;
    marvin_dvlink_feed_usb(g_lk, ep, pkt, 512, 0);
}

static unsigned losses;
static void on_loss(void *user)
{
    losses++;
    marvin_dvunits_usb_loss(user);
}

/* --- review S1: the loss marker and the record go in together or not at all ---------------------- */

static marvin_dvlink_t *s1_lk;
static void s1_out(void *user, unsigned ep, const uint8_t *pkt)
{
    (void)user;
    marvin_dvlink_feed_usb(s1_lk, ep, pkt, 512, 0);
}

static unsigned s1_n, s1_len[32], s1_tag[32], s1_losses;
static unsigned s1_seq[64];               /* the taken stream: record tag, or 1000 for a loss */
static unsigned s1_nseq;
static void s1_rec(void *user, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len)
{
    (void)user;
    (void)stream;
    (void)rtype;
    if (s1_n < 32) {
        s1_len[s1_n] = len;
        s1_tag[s1_n] = len ? p[len - 1] : 0xffff;
    }
    s1_n++;
    if (s1_nseq < 64)
        s1_seq[s1_nseq++] = len ? p[len - 1] : 0xffff;
}
static void s1_loss(void *user)
{
    (void)user;
    s1_losses++;
    if (s1_nseq < 64)
        s1_seq[s1_nseq++] = 1000;
}

/* one isochronous packet as its own USB packet, ending in tag; every record "full" (CIP changes) */
static void s1_put(marvin_dvsynth_t *s, unsigned tag)
{
    uint8_t cip[8] = { 0x01, 0x01, (uint8_t)(tag & 1), (uint8_t)tag, 0x80, 0x00, 0xff, 0xff };
    uint8_t d[4] = { 0x11, 0x22, 0x33, (uint8_t)tag };
    marvin_dvsynth_iso(s, cip, d, 4);
    marvin_dvsynth_pad(s);
}

static marvin_dvsynth_t *s1_synth(void)
{
    marvin_dvsynth_config_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.out = s1_out;
    sc.ep_mode = 1;              /* EP 0x82 only: every packet reaches the link at once, in order */
    return marvin_dvsynth_new(&sc);
}

static void test_ring_full(void)
{
    /* the record size R first (header 3 + what marvin_fpkt hands on for one packet) */
    marvin_dvlink_cfg_t lc;
    memset(&lc, 0, sizeof(lc));
    lc.iso_ring_bytes = 4096;
    s1_lk = marvin_dvlink_new(&lc);
    marvin_dvsynth_t *s = s1_synth();
    s1_put(s, 1);
    s1_put(s, 2);
    s1_n = 0;
    marvin_dvlink_take_iso(s1_lk, s1_rec, s1_loss, NULL, 0);
    CHECK(s1_n >= 1, "S1: a record comes through");
    unsigned R = 3u + s1_len[0];
    marvin_dvlink_free(s1_lk);
    marvin_dvsynth_free(s);
    printf("S1: record size %u bytes in the ring (payload %u)\n", R, R - 3);

    /* a ring of exactly 3 records: A B C fill it, D overflows (loss pending); A taken leaves R free:
     * E needs R + 3 (marker + record) and must be refused, not written past the ring's end */
    lc.iso_ring_bytes = 3 * R;
    s1_lk = marvin_dvlink_new(&lc);
    s = s1_synth();
    s1_n = s1_nseq = s1_losses = 0;
    s1_put(s, 10);   /* A */
    s1_put(s, 11);   /* B */
    s1_put(s, 12);   /* C */
    s1_put(s, 13);   /* D: overflow */
    marvin_dvlink_stats_t st;
    marvin_dvlink_get_stats(s1_lk, &st);
    unsigned recs_in = (unsigned)st.iso_records;
    CHECK(marvin_dvlink_take_iso(s1_lk, s1_rec, s1_loss, NULL, 1) == 1, "S1: A taken");
    s1_put(s, 14);   /* E: R free, R + 3 needed */
    marvin_dvlink_get_stats(s1_lk, &st);
    CHECK(st.iso_ring_overflows == (uint64_t)(st.iso_records - 3), "S1: everything after C overflowed");
    marvin_dvlink_take_iso(s1_lk, s1_rec, s1_loss, NULL, 0);  /* B C */
    s1_put(s, 15);   /* F: marker + F */
    marvin_dvlink_take_iso(s1_lk, s1_rec, s1_loss, NULL, 0);
    marvin_dvlink_get_stats(s1_lk, &st);
    printf("S1: records in %u -> %llu, overflows %llu, taken:", recs_in, (unsigned long long)st.iso_records,
           (unsigned long long)st.iso_ring_overflows);
    for (unsigned i = 0; i < s1_nseq; i++)
        printf(" %u", s1_seq[i]);
    printf("\n");
    /* the last record of each packet carries the tag; marvin_fpkt may hold the newest packet back
     * until the next one, so only the order and the loss's place are checked */
    int order_ok = s1_nseq >= 4;
    unsigned prev = 0, loss_at = 0, nloss = 0;
    for (unsigned i = 0; i < s1_nseq; i++) {
        if (s1_seq[i] == 1000) {
            nloss++;
            loss_at = i;
            continue;
        }
        if (s1_seq[i] < 10 || s1_seq[i] > 15 || s1_seq[i] <= prev)
            order_ok = 0;
        prev = s1_seq[i];
    }
    CHECK(order_ok, "S1: only whole records, in order, no garbage after the full ring");
    CHECK(nloss == 1 && s1_losses == 1 && loss_at >= 3, "S1: one loss, reported after A B C");
    CHECK(s1_seq[0] == 10 && s1_seq[1] == 11 && s1_seq[2] == 12, "S1: A B C exact");
    CHECK(st.iso_ring_overflows >= 2, "S1: D and E counted as overflows");
    marvin_dvlink_free(s1_lk);
    marvin_dvsynth_free(s);
}

/* --- review S2: two links at once (two boxes), each on its own thread ------------------------------ */

typedef struct {
    marvin_dvlink_t *lk;
    unsigned base;               /* frame content offset: the two links carry different frames */
    unsigned frames, ok, want, losses;
    uint8_t f[144000];
} s2_t;

static void s2_out(void *user, unsigned ep, const uint8_t *pkt)
{
    s2_t *x = user;
    marvin_dvlink_feed_usb(x->lk, ep, pkt, 512, 0);
}

static int s2_write(const uint8_t *d, size_t len, void *user)
{
    s2_t *x = user;
    dif_frame(x->f, x->base + x->want);
    x->frames++;
    x->ok += len == 144000 && !memcmp(d, x->f, len);
    x->want++;
    return 0;
}

static void s2_loss(void *user)
{
    (void)user;
}

static void *s2_main(void *arg)
{
    s2_t *x = arg;
    marvin_dvunits_out_t o = { s2_write, NULL, NULL, x };
    marvin_dvunits_t *u = marvin_dvunits_new(&o);
    marvin_dvsynth_config_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.out = s2_out;
    sc.user = x;
    sc.xfer_packets = 8;
    marvin_dvsynth_t *s = marvin_dvsynth_new(&sc);
    uint8_t *f = malloc(144000);
    for (unsigned i = 0; i < 40; i++) {
        dif_frame(f, x->base + i);
        marvin_dvsynth_dv_frame(s, f, 144000);
        marvin_dvlink_take_iso(x->lk, marvin_dvunits_on_record, s2_loss, u, 0);
    }
    marvin_dvsynth_flush(s);
    marvin_dvlink_take_iso(x->lk, marvin_dvunits_on_record, s2_loss, u, 0);
    marvin_dvunits_finish(u);
    free(f);
    marvin_dvunits_free(u);
    marvin_dvsynth_free(s);
    return NULL;
}

static void test_two_links(void)
{
    static s2_t x[2];
    pthread_t th[2];
    marvin_dvlink_cfg_t lc;
    memset(&lc, 0, sizeof(lc));
    lc.iso_ring_bytes = 8u << 20;
    for (int i = 0; i < 2; i++) {
        memset(&x[i], 0, sizeof(x[i]));
        x[i].base = i ? 100 : 0;
        x[i].lk = marvin_dvlink_new(&lc);
        CHECK(x[i].lk != NULL, "S2: link");
    }
    for (int i = 0; i < 2; i++)
        pthread_create(&th[i], NULL, s2_main, &x[i]);
    for (int i = 0; i < 2; i++)
        pthread_join(th[i], NULL);
    for (int i = 0; i < 2; i++) {
        printf("S2: link %d: %u frames, %u exact\n", i, x[i].frames, x[i].ok);
        CHECK(x[i].frames == 40 && x[i].ok == 40, "S2: every frame of each link exact (no shared buffer)");
        marvin_dvlink_free(x[i].lk);
    }
    CHECK(marvin_dvlink_abandoned() == 0, "no abandoned link");
}

/* the source's line in the log: names from its ROM, else the brand of its company id and the ids;
 * the node number always */
static void test_source_text(void)
{
    char t[160];
    marvin_dvlink_source_text(0xffc1, "Sony", "DCR-TRV900", 0x080046, 1, t, sizeof(t));
    CHECK(strcmp(t, "node 1, Sony DCR-TRV900") == 0, t);
    marvin_dvlink_source_text(0xffc2, "", "DSR-11", 0x080046, 2, t, sizeof(t));
    CHECK(strcmp(t, "node 2, DSR-11") == 0, t);
    marvin_dvlink_source_text(0xffc1, "", "", 0x080046, 0x10, t, sizeof(t));
    CHECK(strcmp(t, "node 1, Sony (vendor 080046, model 000010; no name in its ROM)") == 0, t);
    marvin_dvlink_source_text(0xffc0, NULL, NULL, 0x123456, 1, t, sizeof(t));
    CHECK(strcmp(t, "node 0 (vendor 123456, model 000001; no name in its ROM)") == 0, t);
}

/* the bus watch: one change, one re-scan (a camera switched on used to re-scan for ever) */
static void test_bus_watch(void)
{
    marvin_dvlink_bus_watch_t w = { 0 };
    /* SelfIDCount: generation in bits 23:16, size in 10:2 (0x0c: 1 node, 0x14: 2 nodes) */
    CHECK(!marvin_dvlink_bus_watch(&w, 0x0001000c, 0.5), "first reading is the baseline");
    CHECK(!marvin_dvlink_bus_watch(&w, 0x0001000c, 9.0), "unchanged");
    CHECK(marvin_dvlink_bus_watch(&w, 0x00020014, 10.0), "a camera appears: re-scan");
    CHECK(!marvin_dvlink_bus_watch(&w, 0x00020014, 0.5), "after the re-scan: settled");
    CHECK(!marvin_dvlink_bus_watch(&w, 0x00030014, 1.0), "same nodes right after the start: the camera's reset");
    CHECK(!marvin_dvlink_bus_watch(&w, 0x00030014, 9.0), "which is the new baseline");
    CHECK(marvin_dvlink_bus_watch(&w, 0x00040014, 10.0), "same nodes later: re-scan");
    CHECK(marvin_dvlink_bus_watch(&w, 0x0005000c, 0.5), "a node gone, however soon: re-scan");
}

int main(void)
{
    test_source_text();
    test_bus_watch();
    marvin_dvlink_cfg_t lc;
    memset(&lc, 0, sizeof(lc));
    lc.iso_ring_bytes = 8u << 20;
    marvin_dvlink_stats_t st;
    unsigned n;
    marvin_dvunits_out_t o = { on_write, NULL, NULL, NULL };
    marvin_dvsynth_config_t sc;
    marvin_dvsynth_t *s;

    /* a ring too small: the backlog overflows; the loss is reported before the next record */
    lc.iso_ring_bytes = 64 * 1024;
    g_lk = marvin_dvlink_new(&lc);
    CHECK(g_lk != NULL, "new without a device");
    CHECK(marvin_dvlink_service(g_lk, 0) == -1 && !marvin_dvlink_is_up(g_lk), "not up without a device");
    losses = 0;
    frames_ok = 0;
    want_fr = 0;
    marvin_dvunits_t *u2 = marvin_dvunits_new(&o);
    memset(&sc, 0, sizeof(sc));
    sc.out = out;
    s = marvin_dvsynth_new(&sc);
    for (unsigned i = 0; i < 2; i++) {
        dif_frame(F, i);
        marvin_dvsynth_dv_frame(s, F, 144000);
    }
    marvin_dvsynth_flush(s);
    /* a few records more after the reader caught up: the marker goes in front of them */
    n = marvin_dvlink_take_iso(g_lk, marvin_dvunits_on_record, on_loss, u2, 0);
    dif_frame(F, 2);
    marvin_dvsynth_dv_frame(s, F, 144000);
    marvin_dvsynth_flush(s);
    n += marvin_dvlink_take_iso(g_lk, marvin_dvunits_on_record, on_loss, u2, 0);
    marvin_dvlink_get_stats(g_lk, &st);
    CHECK(n > 0, "records taken after the overflow");
    CHECK(st.iso_ring_overflows > 0, "overflow counted");
    CHECK(losses == 1, "one loss reported before the records after it");
    marvin_dvlink_free(g_lk);
    marvin_dvunits_free(u2);
    marvin_dvsynth_free(s);

    test_ring_full();
    test_two_links();

    if (failures) {
        printf("test_marvin_dvlink: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_marvin_dvlink: all passed\n");
    return 0;
}
