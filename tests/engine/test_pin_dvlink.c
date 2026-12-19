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

/* pin_dvlink without a device: the reader side (pin_dvlink_feed_usb, as the USB thread calls it)
 * splits a synthesized dv image stream; pin_dvlink_take_iso hands the IR records to pin_dvunits on
 * the caller's thread, bit-exact, with a USB loss reported before the next record; a ring too small
 * for the backlog counts its overflow and reports it as a loss; nothing is up (service fails). */

#include "pin_dvlink.h"
#include "pin_dvsynth.h"
#include "pin_dvunits.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, m); failures++; } } while (0)

static unsigned frames, frames_ok;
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
    frames++;
    frames_ok += len == 144000 && !memcmp(d, F, len);
    want_fr++;
    return 0;
}

static pin_dvlink_t *g_lk;
static void out(void *user, unsigned ep, const uint8_t *pkt)
{
    (void)user;
    pin_dvlink_feed_usb(g_lk, ep, pkt, 512, 0);
}

static unsigned losses;
static void on_loss(void *user)
{
    losses++;
    pin_dvunits_usb_loss(user);
}

int main(void)
{
    pin_dvlink_cfg_t lc;
    memset(&lc, 0, sizeof(lc));
    lc.iso_ring_bytes = 8u << 20;
    g_lk = pin_dvlink_new(&lc);
    CHECK(g_lk != NULL, "new without a device");
    pin_dvunits_out_t o = { on_write, NULL, NULL, NULL };
    pin_dvunits_t *u = pin_dvunits_new(&o);
    pin_dvsynth_config_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.out = out;
    sc.xfer_packets = 8;
    pin_dvsynth_t *s = pin_dvsynth_new(&sc);
    for (unsigned i = 0; i < 6; i++) {
        dif_frame(F, i);
        pin_dvsynth_dv_frame(s, F, 144000);
    }
    pin_dvsynth_flush(s);
    unsigned n = pin_dvlink_take_iso(g_lk, pin_dvunits_on_record, on_loss, u, 0);
    pin_dvunits_finish(u);
    CHECK(n == 6 * 300, "every IR record handed over");
    CHECK(frames == 6 && frames_ok == 6, "6 frames exact through the link's ring");
    CHECK(losses == 0, "no loss");
    pin_dvlink_stats_t st;
    pin_dvlink_get_stats(g_lk, &st);
    CHECK(st.iso_records == 1800 && st.iso_ring_overflows == 0, "stats");
    CHECK(pin_dvlink_service(g_lk, 0) == -1 && !pin_dvlink_is_up(g_lk), "not up without a device");
    pin_dvlink_free(g_lk);
    pin_dvunits_free(u);
    pin_dvsynth_free(s);

    /* a ring too small: the backlog overflows; the loss is reported before the next record */
    lc.iso_ring_bytes = 64 * 1024;
    g_lk = pin_dvlink_new(&lc);
    losses = 0;
    frames = frames_ok = 0;
    want_fr = 0;
    pin_dvunits_t *u2 = pin_dvunits_new(&o);
    memset(&sc, 0, sizeof(sc));
    sc.out = out;
    s = pin_dvsynth_new(&sc);
    for (unsigned i = 0; i < 2; i++) {
        dif_frame(F, i);
        pin_dvsynth_dv_frame(s, F, 144000);
    }
    pin_dvsynth_flush(s);
    /* a few records more after the reader caught up: the marker goes in front of them */
    n = pin_dvlink_take_iso(g_lk, pin_dvunits_on_record, on_loss, u2, 0);
    dif_frame(F, 2);
    pin_dvsynth_dv_frame(s, F, 144000);
    pin_dvsynth_flush(s);
    n += pin_dvlink_take_iso(g_lk, pin_dvunits_on_record, on_loss, u2, 0);
    pin_dvlink_get_stats(g_lk, &st);
    CHECK(st.iso_ring_overflows > 0, "overflow counted");
    CHECK(losses == 1, "one loss reported before the records after it");
    pin_dvlink_free(g_lk);
    pin_dvunits_free(u2);
    pin_dvsynth_free(s);

    if (failures) {
        printf("test_pin_dvlink: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_pin_dvlink: all passed\n");
    return 0;
}
