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

/* The running image's identity (owner 2026-12-19: a diagnostic script read aplay registers from the
 * dvout image left loaded by a DV test, and nothing said so):
 *   pin_image_running_check        registers 00-01 + CONF_DONE against the design needed, the message
 *                                  naming what runs and what is needed;
 *   pin_image_design_text / _by_name / _default  the design names in one place, the shipped image
 *                                  a refusal points to (and MarvinFpgaTool auto-loads);
 *   pinnacle_bringup_keep_running  the mode start's decision: keep the image this bringup loaded only
 *                                  while registers 00-03 still read as after that load;
 *   pinnacle_bringup_keep_stamped  a fresh bringup keeps an image an earlier one loaded (owner
 *   pin_image_stamp                2026-12-20) only by our firmware's stamp of its manifest hash, its
 *   pinnacle_bringup_reset_seen    registers and IFCLK, and only after its soft reset showed. */

#include "pin_images.h"
#include "pinnacle_bringup.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, m); failures++; } } while (0)

static void test_names(void)
{
    char t[48];
    pin_image_design_text(5, t, sizeof(t));
    CHECK(!strcmp(t, "dvout (design 5)"), "dvout text");
    pin_image_design_text(3, t, sizeof(t));
    CHECK(!strcmp(t, "aplay (design 3)"), "aplay text");
    pin_image_design_text(9, t, sizeof(t));
    CHECK(!strcmp(t, "design 9"), "unnamed design text");

    CHECK(pin_image_design_by_name("aplay") == 3, "aplay by name");
    CHECK(pin_image_design_by_name("dvout") == 5, "dvout by name (not dv)");
    CHECK(pin_image_design_by_name("dv") == 1, "dv by name");
    CHECK(pin_image_design_by_name("aplay30") == 3, "an image name gives its design");
    CHECK(pin_image_design_by_name("araw_pll") == 4, "araw_pll -> araw");
    CHECK(pin_image_design_by_name("5") == 5 && pin_image_design_by_name("0x3") == 3 &&
          pin_image_design_by_name("e") == 0xe, "hex ids");
    CHECK(pin_image_design_by_name("bogus") == 0 && pin_image_design_by_name("10") == 0 &&
          pin_image_design_by_name("0") == 0 && pin_image_design_by_name("") == 0 &&
          pin_image_design_by_name(NULL) == 0, "unknown names");

    const pin_image_entry_t *e = pin_image_design_default(3);
    CHECK(e && !strcmp(e->name, "aplay") && !strcmp(e->file, "fpga/aplay/out/aplay.rbf"), "aplay's shipped image");
    e = pin_image_design_default(1);
    CHECK(e && !strcmp(e->file, "fpga/dv/out/dv.rbf"), "dv's shipped image");
    e = pin_image_design_default(5);
    CHECK(e && !strcmp(e->name, "dvout"), "dvout's shipped image");
    e = pin_image_design_default(2);
    CHECK(e && !strcmp(e->name, "acap"), "acap, not acap30 / acap_pll");
    CHECK(pin_image_design_default(9) == NULL && pin_image_design_default(0) == NULL, "no image for design 9 / 0");
    /* every named design this build ships has a default */
    for (unsigned i = 0; i < pin_images_manifest_count; i++)
        if (pin_images_manifest[i].kind == PIN_IMAGE_FPGA)
            CHECK(pin_image_design_default(pin_images_manifest[i].design) != NULL, "a default per listed design");
}

static void test_running(void)
{
    char why[240];
    /* the incident: dvout runs, the script is for aplay */
    const uint8_t dvout[2] = { 0x4d, 0x05 };
    CHECK(pin_image_running_check(1, 1, dvout, 3, why, sizeof(why)) == PIN_RUNNING_OTHER_DESIGN, "dvout vs aplay");
    CHECK(!strcmp(why, "the running image is dvout (design 5); this needs aplay (design 3)"), why);
    CHECK(pin_image_running_check(-1, 1, dvout, 5, why, sizeof(why)) == PIN_RUNNING_OK && !why[0], "dvout wanted");
    CHECK(pin_image_running_check(1, 1, dvout, 0, why, sizeof(why)) == PIN_RUNNING_OK, "any image of ours");
    /* an unnamed design */
    const uint8_t d9[2] = { 0x4d, 0x09 };
    CHECK(pin_image_running_check(1, 1, d9, 1, why, sizeof(why)) == PIN_RUNNING_OTHER_DESIGN &&
          strstr(why, "design 9") && strstr(why, "dv (design 1)"), "unnamed design named by id");
    /* nothing loaded */
    CHECK(pin_image_running_check(0, 0, NULL, 3, why, sizeof(why)) == PIN_RUNNING_UNCONFIGURED &&
          strstr(why, "CONF_DONE low") && strstr(why, "aplay (design 3)"), "CONF_DONE low");
    CHECK(pin_image_running_check(0, 1, dvout, 5, why, sizeof(why)) == PIN_RUNNING_UNCONFIGURED,
          "CONF_DONE low wins over stale register bytes");
    /* no answer at f0 */
    CHECK(pin_image_running_check(1, 0, dvout, 3, why, sizeof(why)) == PIN_RUNNING_NO_ANSWER &&
          strstr(why, "does not answer at I2C 0xf0") && strstr(why, "PA3"), "no answer");
    CHECK(pin_image_running_check(-1, 0, NULL, 0, why, sizeof(why)) == PIN_RUNNING_NO_ANSWER &&
          strstr(why, "an image of ours"), "no answer, any design");
    /* a vendor bitstream (or an idle bus) */
    const uint8_t vend[2] = { 0xff, 0x03 };
    CHECK(pin_image_running_check(1, 1, vend, 3, why, sizeof(why)) == PIN_RUNNING_NOT_OURS &&
          strstr(why, "register 00 = ff"), "not ours");
    CHECK(pin_image_running_check(1, 1, vend, 0, why, sizeof(why)) == PIN_RUNNING_NOT_OURS, "not ours, any design");
    CHECK(pin_image_running_check(1, 1, dvout, 3, NULL, 0) == PIN_RUNNING_OTHER_DESIGN, "why may be NULL");
}

static void test_keep(void)
{
    char why[320];
    const pin_image_entry_t *aplay = pin_image_find(PIN_IMAGE_FPGA, "aplay");
    CHECK(aplay != NULL, "aplay listed");
    if (!aplay)
        return;
    const uint8_t after[4] = { 0x4d, 0x03, 0x01, 0x02 };
    uint8_t now[4];
    memcpy(now, after, 4);
    CHECK(pinnacle_bringup_keep_running(aplay, after, 1, now, why, sizeof(why)) == 1, "still runs: kept");
    CHECK(pinnacle_bringup_keep_running(NULL, NULL, 1, now, why, sizeof(why)) == 0 && why[0], "none loaded yet");
    /* someone loaded dvout since */
    const uint8_t dvout[4] = { 0x4d, 0x05, 0x01, 0x01 };
    CHECK(pinnacle_bringup_keep_running(aplay, after, 1, dvout, why, sizeof(why)) == 0 &&
          strstr(why, "dvout (design 5)") && strstr(why, "aplay (design 3)") && strstr(why, "aplay was loaded"),
          "another design: reload");
    /* the same design, another build (aplay30 / a dev image): revision differs */
    memcpy(now, after, 4);
    now[3] = 0x07;
    CHECK(pinnacle_bringup_keep_running(aplay, after, 1, now, why, sizeof(why)) == 0 && strstr(why, "revision 7"),
          "revision changed: reload");
    /* PA3 high or a POWER cycle: no answer */
    CHECK(pinnacle_bringup_keep_running(aplay, after, 0, now, why, sizeof(why)) == 0 &&
          strstr(why, "does not answer"), "no answer: reload");
    /* not ours any more */
    const uint8_t blank[4] = { 0xff, 0xff, 0xff, 0xff };
    CHECK(pinnacle_bringup_keep_running(aplay, after, 1, blank, why, sizeof(why)) == 0 && strstr(why, "not one of ours"),
          "not ours: reload");
}

static void test_stamped(void)
{
    char why[320];
    const pin_image_entry_t *aplay = pin_image_find(PIN_IMAGE_FPGA, "aplay");
    const pin_image_entry_t *dv = pin_image_find(PIN_IMAGE_FPGA, "dv");
    CHECK(aplay && dv, "aplay and dv listed");
    if (!aplay || !dv)
        return;
    uint8_t st[16], other[16];
    CHECK(pin_image_stamp(aplay, st) == 0, "stamp of aplay");
    char hex[3];
    snprintf(hex, sizeof(hex), "%02x", st[0]);
    CHECK(!strncmp(hex, aplay->sha256, 2), "stamp = the sha256's first bytes");
    snprintf(hex, sizeof(hex), "%02x", st[15]);
    CHECK(!strncmp(hex, aplay->sha256 + 30, 2), "stamp byte 15 = hex digits 30-31");
    CHECK(pin_image_stamp(dv, other) == 0 && memcmp(st, other, 16) != 0, "another image, another stamp");
    CHECK(pin_image_stamp(NULL, other) == -1, "no entry");
    pin_image_entry_t bad = *aplay;
    bad.sha256 = "12zz";
    CHECK(pin_image_stamp(&bad, other) == -1, "not a sha256");

    const uint8_t now[4] = { 0x4d, 0x03, 0x01, 0x03 };
    CHECK(pinnacle_bringup_keep_stamped(aplay, 1, st, 1, now, 1, why, sizeof(why)) == 1 && !why[0], "stamped: kept");
    CHECK(pinnacle_bringup_keep_stamped(aplay, 0, st, 1, now, 1, why, sizeof(why)) == 0 && strstr(why, "no stamp"),
          "no stamp (fresh firmware, reconfigured, powered): load");
    CHECK(pinnacle_bringup_keep_stamped(aplay, 1, other, 1, now, 1, why, sizeof(why)) == 0 &&
          strstr(why, "is not aplay's"), "another image's stamp: load");
    CHECK(pinnacle_bringup_keep_stamped(aplay, 1, st, 0, now, 1, why, sizeof(why)) == 0 &&
          strstr(why, "does not answer"), "no answer: load");
    const uint8_t dvout[4] = { 0x4d, 0x05, 0x01, 0x02 };
    CHECK(pinnacle_bringup_keep_stamped(aplay, 1, st, 1, dvout, 1, why, sizeof(why)) == 0 &&
          strstr(why, "dvout (design 5)"), "registers name another design: load");
    CHECK(pinnacle_bringup_keep_stamped(aplay, 1, st, 1, now, 0, why, sizeof(why)) == 0 && strstr(why, "IFCLK"),
          "IFCLK not the image's: load");
    CHECK(pinnacle_bringup_keep_stamped(NULL, 1, st, 1, now, 1, why, sizeof(why)) == 0, "no image for the mode");

    /* the soft reset's proof: the uptime counter (IFCLK cycles) started again */
    CHECK(pinnacle_bringup_reset_seen(48000000u * 20, 9600, 48), "20 s up, then 200 us: reset");
    CHECK(!pinnacle_bringup_reset_seen(48000000u * 20, 48000000u * 20 + 9600, 48), "kept counting: no reset");
    CHECK(!pinnacle_bringup_reset_seen(1000, 9600, 48), "up < 100 ms before: cannot tell, load");
    CHECK(pinnacle_bringup_reset_seen(3000000, 2999999, 0) && !pinnacle_bringup_reset_seen(3000000, 3000000, 30),
          "30 MHz (0 = 30): 100 ms = 3,000,000 cycles");
}

int main(void)
{
    test_names();
    test_running();
    test_keep();
    test_stamped();
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("test_pin_image_ident: OK\n");
    return 0;
}
