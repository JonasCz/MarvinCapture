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

/* marvin_hw_mode: aplay only on the models with analog out (700, 710, Deluxe), the phone rule (araw not
 * offered on Android), the USB stream queue sizing, and the image file search order. Built twice: as is (desktop) and as test_marvin_mode_phone
 * with MARVIN_FORCE_PHONE (marvin_hw_mode.c compiled with it too: the Android build's answer). */

#include "marvin_hw_mode.h"
#include "marvin_hw_model.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, m); failures++; } } while (0)

int main(void)
{
    const marvin_hw_model_t *m500 = marvin_hw_model_lookup(0x0213), *m510 = marvin_hw_model_lookup(0x0223);
    const marvin_hw_model_t *m700 = marvin_hw_model_lookup(0x0212), *m710 = marvin_hw_model_lookup(0x0224);
    const marvin_hw_model_t *dlx = marvin_hw_model_lookup(0x0206);
    CHECK(m500 && m510 && m700 && m710 && dlx, "every model in the table");
    char why[200];

    /* every model, every mode: the right answer */
    const marvin_hw_model_t *all[] = { m500, m510, m700, m710, dlx };
    for (unsigned i = 0; i < 5; i++) {
#ifdef MARVIN_FORCE_PHONE
        CHECK(marvin_hw_mode_image(all[i], MARVIN_HW_MODE_ARAW, why, sizeof(why)) == NULL &&
              strstr(why, "not offered on phones") && strstr(why, "acap"), "phone: no araw, the reason names acap");
#else
        CHECK(marvin_hw_mode_image(all[i], MARVIN_HW_MODE_ARAW, why, sizeof(why)) != NULL, "araw on every model");
#endif
        int aplay = marvin_hw_mode_image(all[i], MARVIN_HW_MODE_APLAY, why, sizeof(why)) != NULL;
        CHECK(aplay == all[i]->analog_out, "aplay exactly on the models with analog out");
    }
    CHECK(marvin_hw_mode_image(m500, MARVIN_HW_MODE_APLAY, why, sizeof(why)) == NULL &&
              strstr(why, "no analog outputs"), "500: aplay refused, the reason names the outputs");
    CHECK(marvin_hw_mode_image(NULL, MARVIN_HW_MODE_NONE, why, sizeof(why)) == NULL, "no image for NONE");

    /* the platform rule (owner 2026-12-19): phones capture analog with acap only */
#ifdef MARVIN_FORCE_PHONE
    CHECK(marvin_hw_platform_build() == MARVIN_HW_PLATFORM_PHONE, "forced: phone");
    CHECK(!marvin_hw_mode_available(m700, MARVIN_HW_MODE_ARAW) && !marvin_hw_mode_available(NULL, MARVIN_HW_MODE_ARAW),
          "phone: araw refused (model or not)");
#else
    CHECK(marvin_hw_platform_build() == MARVIN_HW_PLATFORM_DESKTOP, "desktop build");
#endif
    for (unsigned i = 0; i < 5; i++) {
        CHECK(marvin_hw_mode_image_on(all[i], MARVIN_HW_MODE_ARAW, MARVIN_HW_PLATFORM_PHONE, why, sizeof(why)) == NULL &&
              strstr(why, "phones"), "phone: araw refused");
        CHECK(marvin_hw_mode_image_on(all[i], MARVIN_HW_MODE_ARAW, MARVIN_HW_PLATFORM_DESKTOP, why, sizeof(why)) != NULL,
              "desktop: araw");
        CHECK(marvin_hw_mode_image_on(all[i], MARVIN_HW_MODE_ACAP, MARVIN_HW_PLATFORM_PHONE, why, sizeof(why)) != NULL &&
              marvin_hw_mode_image_on(all[i], MARVIN_HW_MODE_DV, MARVIN_HW_PLATFORM_PHONE, why, sizeof(why)) != NULL,
              "phone: acap and dv");
        int ap = marvin_hw_mode_image_on(all[i], MARVIN_HW_MODE_APLAY, MARVIN_HW_PLATFORM_PHONE, why, sizeof(why)) != NULL;
        CHECK(ap == all[i]->analog_out, "phone: aplay follows the encoder");
    }
    /* the USB stream queue per mode: small transfers, depth by time (owner 2026-12-19) */
    marvin_hw_usbq_t q;
    /* dv: 4 KiB reads, ended early by the image's zero-length packet after idle (docs/reference/fpga-dv.md#zero-length-packet-after-idle); the
     * runtime firmware rule (marvin_hw_mode_usbq_fw) makes them 512 B without ZEROLENIN */
    CHECK(marvin_hw_mode_usbq(MARVIN_HW_MODE_DV, MARVIN_HW_PLATFORM_DESKTOP, 0, 0, &q) == 0 && q.endpoints == 2 &&
              q.queued_ms >= 499 && !q.out && !q.capped && q.transfer_bytes == 4096 && q.transfers > 220 &&
              q.transfers < 235,
          "dv: 4 KiB (~226 per endpoint), ~500 ms over both endpoints");
    {
        unsigned tb = q.transfer_bytes, tn = q.transfers;
        CHECK(marvin_hw_mode_usbq_fw(MARVIN_HW_MODE_DV, 1, &tb, &tn) == 0 && tb == 4096 && tn == q.transfers,
              "dv with ZEROLENIN firmware: 4 KiB kept");
        CHECK(marvin_hw_mode_usbq_fw(MARVIN_HW_MODE_DV, 0, &tb, &tn) == 1 && tb == 512 && tn == q.transfers * 8,
              "dv without ZEROLENIN: 512 B, same bytes queued");
        CHECK(marvin_hw_mode_usbq_fw(MARVIN_HW_MODE_DV, 0, &tb, &tn) == 0 && tb == 512, "512 B: unchanged");
        tb = 65536;
        tn = 1000;
        CHECK(marvin_hw_mode_usbq_fw(MARVIN_HW_MODE_DV, 0, &tb, &tn) == 1 && tb == 512 && tn == 8192,
              "clamped transfers stay within 8192 per endpoint");
        tb = 8192;
        tn = 10;
        CHECK(marvin_hw_mode_usbq_fw(MARVIN_HW_MODE_ACAP, 0, &tb, &tn) == 0 && tb == 8192 && tn == 10,
              "acap: no rule (no PKTEND in its image)");
        tb = 16384;
        CHECK(marvin_hw_mode_usbq_fw(MARVIN_HW_MODE_DV, 0, &tb, NULL) == 1 && tb == 512, "transfers may be NULL");
    }
    CHECK((uint64_t)q.transfers * q.transfer_bytes > 256u * 512u * 6u, "dv: deeper than the tool's 256 x 512 B");
    CHECK(marvin_hw_mode_usbq(MARVIN_HW_MODE_DV, MARVIN_HW_PLATFORM_DESKTOP, 512, 0, &q) == 0 && q.transfer_bytes == 512 &&
              q.transfers > 1700 && q.transfers < 1900 && q.queued_ms >= 499,
          "dv fallback setting 512 B: ~1800 per endpoint, same time");
    CHECK(marvin_hw_mode_usbq(MARVIN_HW_MODE_ACAP, MARVIN_HW_PLATFORM_DESKTOP, 0, 0, &q) == 0 && q.transfer_bytes == 8192 &&
              q.queued_ms >= 499 && q.audio_transfers == 640 && (uint64_t)q.transfers * q.transfer_bytes * 2 > (4u << 20), "acap: 8 KiB, 500 ms coded (~4.5 MB: 200 ms uncoded)");
    CHECK(marvin_hw_mode_usbq(MARVIN_HW_MODE_ACAP, MARVIN_HW_PLATFORM_PHONE, 0, 0, &q) == 0 && !q.capped,
          "acap on a phone: fits the 8 MB limit");
    CHECK(marvin_hw_mode_usbq(MARVIN_HW_MODE_ARAW, MARVIN_HW_PLATFORM_DESKTOP, 0, 0, &q) == 0 && q.rate_kBps == 11000,
          "araw: sized by its coded rate");
    CHECK(marvin_hw_mode_usbq(MARVIN_HW_MODE_DVOUT, MARVIN_HW_PLATFORM_DESKTOP, 0, 0, &q) == 0 && q.out &&
              q.transfer_bytes == 16384 && q.queued_ms >= 499 && q.queued_ms < 520, "dvout OUT: the 16 KiB chunk, 500 ms as dv");
    CHECK(marvin_hw_mode_usbq(MARVIN_HW_MODE_APLAY, MARVIN_HW_PLATFORM_DESKTOP, 0, 0, &q) == 0 && q.out, "aplay OUT");
    /* overrides (settings [USB]): the A/B of round 13 at the same queued time */
    marvin_hw_usbq_t a, b;
    CHECK(marvin_hw_mode_usbq(MARVIN_HW_MODE_DV, MARVIN_HW_PLATFORM_DESKTOP, 4096, 0, &a) == 0 && a.transfer_bytes == 4096 &&
              marvin_hw_mode_usbq(MARVIN_HW_MODE_DV, MARVIN_HW_PLATFORM_DESKTOP, 16384, 0, &b) == 0 &&
              a.queued_ms >= 499 && b.queued_ms >= 499 && a.transfers > b.transfers, "dv 4 / 16 KiB: same time");
    CHECK(marvin_hw_mode_usbq(MARVIN_HW_MODE_DV, MARVIN_HW_PLATFORM_DESKTOP, 1000, 1, &a) == 0 && a.transfer_bytes == 1024 &&
              a.target_ms == 10 && a.transfers >= 4, "rounded to 512, clamped to 10 ms, at least 4");
    CHECK(marvin_hw_mode_usbq(MARVIN_HW_MODE_ACAP, MARVIN_HW_PLATFORM_PHONE, 65536, 5000, &a) == 0 && a.capped &&
              (uint64_t)a.transfers * a.transfer_bytes * 2 <= (8u << 20) && a.queued_ms < 5000, "phone: 8 MB cap");
    CHECK(marvin_hw_mode_usbq(MARVIN_HW_MODE_DV, MARVIN_HW_PLATFORM_DESKTOP, 512, 5000, &a) == 0 && a.capped &&
              a.transfers == 8192, "8192 transfers per endpoint at most");
    CHECK(marvin_hw_mode_usbq(MARVIN_HW_MODE_NONE, MARVIN_HW_PLATFORM_DESKTOP, 0, 0, &a) == -1, "no stream for NONE");
    /* the tools' pick (fw-acap-capture): the table unless a flag overrides; no longer 16 x 64 KiB */
    CHECK(marvin_hw_mode_usbq_pick(MARVIN_HW_MODE_ACAP, MARVIN_HW_PLATFORM_DESKTOP, 0, 0, &a) == 0 &&
              marvin_hw_mode_usbq(MARVIN_HW_MODE_ACAP, MARVIN_HW_PLATFORM_DESKTOP, 0, 0, &b) == 0 &&
              a.transfers == b.transfers && a.transfer_bytes == b.transfer_bytes && a.transfer_bytes == 8192 &&
              !(a.transfers == 16 && a.transfer_bytes == 65536), "pick: the acap row by default");
    CHECK(marvin_hw_mode_usbq_pick(MARVIN_HW_MODE_ARAW, MARVIN_HW_PLATFORM_DESKTOP, 0, 0, &a) == 0 &&
              marvin_hw_mode_usbq(MARVIN_HW_MODE_ARAW, MARVIN_HW_PLATFORM_DESKTOP, 0, 0, &b) == 0 &&
              a.transfers == b.transfers && a.transfer_bytes == b.transfer_bytes, "pick: the araw row");
    CHECK(marvin_hw_mode_usbq_pick(MARVIN_HW_MODE_ACAP, MARVIN_HW_PLATFORM_DESKTOP, 0, 4096, &a) == 0 &&
              a.transfer_bytes == 4096 && a.queued_ms >= 249, "pick: --transfer-kb 4: same time, smaller reads");
    CHECK(marvin_hw_mode_usbq_pick(MARVIN_HW_MODE_ACAP, MARVIN_HW_PLATFORM_DESKTOP, 256, 65536, &a) == 0 &&
              a.transfers == 256 && a.transfer_bytes == 65536 && a.queued_ms > 1500,
          "pick: both flags (the M3 run: 256 x 64 KiB ~1.5 s)");
    CHECK(marvin_hw_mode_usbq_pick(MARVIN_HW_MODE_NONE, MARVIN_HW_PLATFORM_DESKTOP, 4, 0, &a) == -1, "pick: NONE");
#if defined(__linux__) && !defined(MARVIN_FORCE_PHONE)
    CHECK(marvin_hw_mode_usbq(MARVIN_HW_MODE_ACAP, MARVIN_HW_PLATFORM_DESKTOP, 8192, 5000, &a) == 0 && a.capped &&
              (uint64_t)a.transfers * a.transfer_bytes * 2 <= (14u << 20), "linux desktop: the usbfs budget (14 MB)");
#endif

    /* the file: first directory that has it wins, then the source tree */
    char d1[] = "/tmp/marvin_mode_XXXXXX", d2[] = "/tmp/marvin_mode_XXXXXX";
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
    const marvin_image_entry_t *dv = marvin_hw_mode_image(m500, MARVIN_HW_MODE_DV, NULL, 0);
    CHECK(marvin_hw_mode_find_file(dv, dirs, 2, NULL, out, sizeof(out)) == 0 && !strcmp(out, p2), "found in the 2nd dir");
    CHECK(marvin_hw_mode_find_file(dv, dirs, 1, NULL, out, sizeof(out)) != 0, "not in the 1st");
    CHECK(marvin_hw_mode_find_file(dv, dirs, 1, d2, out, sizeof(out)) != 0, "the source tree path is the manifest's");
    remove(p2);
    rmdir(d1);
    rmdir(d2);

    if (failures) {
        printf("test_marvin_mode: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_marvin_mode: all passed\n");
    return 0;
}
