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

/* pinnacle_mode: which image each mode takes on which model (aplay only with analog out: 700, 710,
 * Deluxe; dvout reserved), the phone rule (araw not offered on Android), the image names are in the
 * manifest, and the image file search order. Built twice: as is (desktop) and as test_pin_mode_phone
 * with PIN_FORCE_PHONE (pinnacle_mode.c compiled with it too: the Android build's answer). */

#include "pinnacle_mode.h"
#include "pinnacle_model.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, m); failures++; } } while (0)

int main(void)
{
    const pinnacle_model_t *m500 = pinnacle_model_lookup(0x0213), *m510 = pinnacle_model_lookup(0x0223);
    const pinnacle_model_t *m700 = pinnacle_model_lookup(0x0212), *m710 = pinnacle_model_lookup(0x0224);
    const pinnacle_model_t *dlx = pinnacle_model_lookup(0x0206);
    CHECK(m500 && m510 && m700 && m710 && dlx, "every model in the table");
    char why[200];

    /* every model, every mode: the right answer */
    const pinnacle_model_t *all[] = { m500, m510, m700, m710, dlx };
    for (unsigned i = 0; i < 5; i++) {
        CHECK(pinnacle_mode_image(all[i], PINNACLE_MODE_DV, why, sizeof(why)) != NULL, "dv on every model");
        CHECK(pinnacle_mode_image(all[i], PINNACLE_MODE_ACAP, why, sizeof(why)) != NULL, "acap on every model");
#ifdef PIN_FORCE_PHONE
        CHECK(pinnacle_mode_image(all[i], PINNACLE_MODE_ARAW, why, sizeof(why)) == NULL &&
              strstr(why, "not offered on phones") && strstr(why, "acap"), "phone: no araw, the reason names acap");
#else
        CHECK(pinnacle_mode_image(all[i], PINNACLE_MODE_ARAW, why, sizeof(why)) != NULL, "araw on every model");
#endif
        CHECK(pinnacle_mode_image(all[i], PINNACLE_MODE_DVOUT, why, sizeof(why)) != NULL, "dvout on every model");
        int aplay = pinnacle_mode_image(all[i], PINNACLE_MODE_APLAY, why, sizeof(why)) != NULL;
        CHECK(aplay == all[i]->analog_out, "aplay exactly on the models with analog out");
    }
    CHECK(!pinnacle_mode_available(m500, PINNACLE_MODE_APLAY) && strstr(why, "no analog outputs") == NULL,
          "500: no aplay");
    pinnacle_mode_image(m510, PINNACLE_MODE_APLAY, why, sizeof(why));
    CHECK(strstr(why, "no analog outputs") != NULL, "510: the reason names the missing outputs");
    CHECK(pinnacle_mode_available(m700, PINNACLE_MODE_APLAY) && pinnacle_mode_available(m710, PINNACLE_MODE_APLAY),
          "700 / 710: aplay");
    /* aplay (owner 2026-12-19): Deluxe, 700 and 710 yes (the ADV717x encoder), 500 / 510 no */
    CHECK(dlx->analog_out && pinnacle_mode_available(dlx, PINNACLE_MODE_APLAY), "Deluxe: aplay");
    CHECK(!m500->analog_out && !m510->analog_out, "500 / 510: no analog out in the model table");
    CHECK(pinnacle_mode_image(m500, PINNACLE_MODE_APLAY, why, sizeof(why)) == NULL &&
              strstr(why, "no analog outputs"), "500: aplay refused, the reason names the outputs");
    CHECK(pinnacle_mode_image(NULL, PINNACLE_MODE_NONE, why, sizeof(why)) == NULL, "no image for NONE");

    /* the platform rule (owner 2026-12-19): phones capture analog with acap only */
#ifdef PIN_FORCE_PHONE
    CHECK(pinnacle_platform_build() == PINNACLE_PLATFORM_PHONE, "forced: phone");
    CHECK(!pinnacle_mode_available(m700, PINNACLE_MODE_ARAW) && !pinnacle_mode_available(NULL, PINNACLE_MODE_ARAW),
          "phone: araw refused (model or not)");
#else
    CHECK(pinnacle_platform_build() == PINNACLE_PLATFORM_DESKTOP, "desktop build");
#endif
    for (unsigned i = 0; i < 5; i++) {
        CHECK(pinnacle_mode_image_on(all[i], PINNACLE_MODE_ARAW, PINNACLE_PLATFORM_PHONE, why, sizeof(why)) == NULL &&
              strstr(why, "phones"), "phone: araw refused");
        CHECK(pinnacle_mode_image_on(all[i], PINNACLE_MODE_ARAW, PINNACLE_PLATFORM_DESKTOP, why, sizeof(why)) != NULL,
              "desktop: araw");
        CHECK(pinnacle_mode_image_on(all[i], PINNACLE_MODE_ACAP, PINNACLE_PLATFORM_PHONE, why, sizeof(why)) != NULL &&
              pinnacle_mode_image_on(all[i], PINNACLE_MODE_DV, PINNACLE_PLATFORM_PHONE, why, sizeof(why)) != NULL,
              "phone: acap and dv");
        int ap = pinnacle_mode_image_on(all[i], PINNACLE_MODE_APLAY, PINNACLE_PLATFORM_PHONE, why, sizeof(why)) != NULL;
        CHECK(ap == all[i]->analog_out, "phone: aplay follows the encoder");
    }
    /* the GUID check after the load: the FireWire images only */
    CHECK(pinnacle_mode_row(PINNACLE_MODE_DV)->fw1394 && pinnacle_mode_row(PINNACLE_MODE_DVOUT)->fw1394 &&
              !pinnacle_mode_row(PINNACLE_MODE_ACAP)->fw1394 && !pinnacle_mode_row(PINNACLE_MODE_ARAW)->fw1394 &&
              !pinnacle_mode_row(PINNACLE_MODE_APLAY)->fw1394, "fw1394: dv and dvout");
    CHECK(pinnacle_mode_row(PINNACLE_MODE_DV)->stream_alt == 3 && pinnacle_mode_row(PINNACLE_MODE_DVOUT)->stream_alt == 2 &&
              pinnacle_mode_row(PINNACLE_MODE_ACAP)->stream_alt == 3 && pinnacle_mode_row(PINNACLE_MODE_APLAY)->stream_alt == 2,
          "streaming alts: IN modes 3, OUT modes 2 (the GUID check runs in it)");

    /* the USB stream queue per mode: small transfers, depth by time (owner 2026-12-19) */
    pinnacle_usbq_t q;
    /* dv: 4 KiB reads, ended early by the image's zero-length packet after idle (docs/reference/fpga-dv.md#zero-length-packet-after-idle); the
     * runtime firmware rule (pinnacle_mode_usbq_fw) makes them 512 B without ZEROLENIN */
    CHECK(pinnacle_mode_usbq(PINNACLE_MODE_DV, PINNACLE_PLATFORM_DESKTOP, 0, 0, &q) == 0 && q.endpoints == 2 &&
              q.queued_ms >= 499 && !q.out && !q.capped && q.transfer_bytes == 4096 && q.transfers > 220 &&
              q.transfers < 235,
          "dv: 4 KiB (~226 per endpoint), ~500 ms over both endpoints");
    {
        unsigned tb = q.transfer_bytes, tn = q.transfers;
        CHECK(pinnacle_mode_usbq_fw(PINNACLE_MODE_DV, 1, &tb, &tn) == 0 && tb == 4096 && tn == q.transfers,
              "dv with ZEROLENIN firmware: 4 KiB kept");
        CHECK(pinnacle_mode_usbq_fw(PINNACLE_MODE_DV, 0, &tb, &tn) == 1 && tb == 512 && tn == q.transfers * 8,
              "dv without ZEROLENIN: 512 B, same bytes queued");
        CHECK(pinnacle_mode_usbq_fw(PINNACLE_MODE_DV, 0, &tb, &tn) == 0 && tb == 512, "512 B: unchanged");
        tb = 65536;
        tn = 1000;
        CHECK(pinnacle_mode_usbq_fw(PINNACLE_MODE_DV, 0, &tb, &tn) == 1 && tb == 512 && tn == 8192,
              "clamped transfers stay within 8192 per endpoint");
        tb = 8192;
        tn = 10;
        CHECK(pinnacle_mode_usbq_fw(PINNACLE_MODE_ACAP, 0, &tb, &tn) == 0 && tb == 8192 && tn == 10,
              "acap: no rule (no PKTEND in its image)");
        tb = 16384;
        CHECK(pinnacle_mode_usbq_fw(PINNACLE_MODE_DV, 0, &tb, NULL) == 1 && tb == 512, "transfers may be NULL");
    }
    CHECK((uint64_t)q.transfers * q.transfer_bytes > 256u * 512u * 6u, "dv: deeper than the tool's 256 x 512 B");
    CHECK(pinnacle_mode_usbq(PINNACLE_MODE_DV, PINNACLE_PLATFORM_DESKTOP, 512, 0, &q) == 0 && q.transfer_bytes == 512 &&
              q.transfers > 1700 && q.transfers < 1900 && q.queued_ms >= 499,
          "dv fallback setting 512 B: ~1800 per endpoint, same time");
    CHECK(pinnacle_mode_usbq(PINNACLE_MODE_ACAP, PINNACLE_PLATFORM_DESKTOP, 0, 0, &q) == 0 && q.transfer_bytes == 8192 &&
              q.queued_ms >= 249 && (uint64_t)q.transfers * q.transfer_bytes * 2 > (5u << 20), "acap: 8 KiB, ~250 ms (~5.4 MB)");
    CHECK(pinnacle_mode_usbq(PINNACLE_MODE_ACAP, PINNACLE_PLATFORM_PHONE, 0, 0, &q) == 0 && !q.capped,
          "acap on a phone: fits the 8 MB limit");
    CHECK(pinnacle_mode_usbq(PINNACLE_MODE_ARAW, PINNACLE_PLATFORM_DESKTOP, 0, 0, &q) == 0 && q.rate_kBps == 11000,
          "araw: sized by its coded rate");
    CHECK(pinnacle_mode_usbq(PINNACLE_MODE_DVOUT, PINNACLE_PLATFORM_DESKTOP, 0, 0, &q) == 0 && q.out &&
              q.transfer_bytes == 16384, "dvout OUT: the 16 KiB chunk");
    CHECK(pinnacle_mode_usbq(PINNACLE_MODE_APLAY, PINNACLE_PLATFORM_DESKTOP, 0, 0, &q) == 0 && q.out, "aplay OUT");
    /* overrides (settings [USB]): the A/B of round 13 at the same queued time */
    pinnacle_usbq_t a, b;
    CHECK(pinnacle_mode_usbq(PINNACLE_MODE_DV, PINNACLE_PLATFORM_DESKTOP, 4096, 0, &a) == 0 && a.transfer_bytes == 4096 &&
              pinnacle_mode_usbq(PINNACLE_MODE_DV, PINNACLE_PLATFORM_DESKTOP, 16384, 0, &b) == 0 &&
              a.queued_ms >= 499 && b.queued_ms >= 499 && a.transfers > b.transfers, "dv 4 / 16 KiB: same time");
    CHECK(pinnacle_mode_usbq(PINNACLE_MODE_DV, PINNACLE_PLATFORM_DESKTOP, 1000, 1, &a) == 0 && a.transfer_bytes == 1024 &&
              a.target_ms == 10 && a.transfers >= 4, "rounded to 512, clamped to 10 ms, at least 4");
    CHECK(pinnacle_mode_usbq(PINNACLE_MODE_ACAP, PINNACLE_PLATFORM_PHONE, 65536, 5000, &a) == 0 && a.capped &&
              (uint64_t)a.transfers * a.transfer_bytes * 2 <= (8u << 20) && a.queued_ms < 5000, "phone: 8 MB cap");
    CHECK(pinnacle_mode_usbq(PINNACLE_MODE_DV, PINNACLE_PLATFORM_DESKTOP, 512, 5000, &a) == 0 && a.capped &&
              a.transfers == 8192, "8192 transfers per endpoint at most");
    CHECK(pinnacle_mode_usbq(PINNACLE_MODE_NONE, PINNACLE_PLATFORM_DESKTOP, 0, 0, &a) == -1, "no stream for NONE");
    /* the tools' pick (fw-acap-capture): the table unless a flag overrides; no longer 16 x 64 KiB */
    CHECK(pinnacle_mode_usbq_pick(PINNACLE_MODE_ACAP, PINNACLE_PLATFORM_DESKTOP, 0, 0, &a) == 0 &&
              pinnacle_mode_usbq(PINNACLE_MODE_ACAP, PINNACLE_PLATFORM_DESKTOP, 0, 0, &b) == 0 &&
              a.transfers == b.transfers && a.transfer_bytes == b.transfer_bytes && a.transfer_bytes == 8192 &&
              !(a.transfers == 16 && a.transfer_bytes == 65536), "pick: the acap row by default");
    CHECK(pinnacle_mode_usbq_pick(PINNACLE_MODE_ARAW, PINNACLE_PLATFORM_DESKTOP, 0, 0, &a) == 0 &&
              pinnacle_mode_usbq(PINNACLE_MODE_ARAW, PINNACLE_PLATFORM_DESKTOP, 0, 0, &b) == 0 &&
              a.transfers == b.transfers && a.transfer_bytes == b.transfer_bytes, "pick: the araw row");
    CHECK(pinnacle_mode_usbq_pick(PINNACLE_MODE_ACAP, PINNACLE_PLATFORM_DESKTOP, 0, 4096, &a) == 0 &&
              a.transfer_bytes == 4096 && a.queued_ms >= 249, "pick: --transfer-kb 4: same time, smaller reads");
    CHECK(pinnacle_mode_usbq_pick(PINNACLE_MODE_ACAP, PINNACLE_PLATFORM_DESKTOP, 256, 65536, &a) == 0 &&
              a.transfers == 256 && a.transfer_bytes == 65536 && a.queued_ms > 1500,
          "pick: both flags (the M3 run: 256 x 64 KiB ~1.5 s)");
    CHECK(pinnacle_mode_usbq_pick(PINNACLE_MODE_NONE, PINNACLE_PLATFORM_DESKTOP, 4, 0, &a) == -1, "pick: NONE");
#if defined(__linux__) && !defined(PIN_FORCE_PHONE)
    CHECK(pinnacle_mode_usbq(PINNACLE_MODE_ACAP, PINNACLE_PLATFORM_DESKTOP, 8192, 5000, &a) == 0 && a.capped &&
              (uint64_t)a.transfers * a.transfer_bytes * 2 <= (14u << 20), "linux desktop: the usbfs budget (14 MB)");
#endif

    /* the image's clock policy is the manifest's */
    const pin_image_entry_t *dv = pinnacle_mode_image(m500, PINNACLE_MODE_DV, NULL, 0);
    CHECK(dv && !strcmp(dv->name, "dv") && dv->design == 1 && dv->ifclk_mhz == 30 && dv->release_prst == 1,
          "dv: design 1, 30 MHz, PRST# released");
    const pin_image_entry_t *ac = pinnacle_mode_image(m500, PINNACLE_MODE_ACAP, NULL, 0);
    CHECK(ac && ac->design == 2 && ac->release_prst == 0, "acap: design 2, PRST# held");
    CHECK(!strcmp(pinnacle_mode_name(PINNACLE_MODE_APLAY), "aplay"), "names");

    /* the file: first directory that has it wins, then the source tree */
    char d1[] = "/tmp/pin_mode_XXXXXX", d2[] = "/tmp/pin_mode_XXXXXX";
    CHECK(mkdtemp(d1) && mkdtemp(d2), "temp dirs");
    char p2[256], out[512];
    snprintf(p2, sizeof(p2), "%s/dv.rbf", d2);
    FILE *f = fopen(p2, "wb");
    CHECK(f != NULL, "file");
    if (f) {
        fputs("x", f);
        fclose(f);
    }
    const char *dirs[] = { d1, d2 };
    CHECK(pinnacle_mode_find_file(dv, dirs, 2, NULL, out, sizeof(out)) == 0 && !strcmp(out, p2), "found in the 2nd dir");
    CHECK(pinnacle_mode_find_file(dv, dirs, 1, NULL, out, sizeof(out)) != 0, "not in the 1st");
    CHECK(pinnacle_mode_find_file(dv, dirs, 1, d2, out, sizeof(out)) != 0, "the source tree path is the manifest's");
    remove(p2);
    rmdir(d1);
    rmdir(d2);

    if (failures) {
        printf("test_pin_mode: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_pin_mode: all passed\n");
    return 0;
}
