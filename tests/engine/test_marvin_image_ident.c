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
 *   marvin_image_running_check      registers 00-01 + CONF_DONE against the design needed, the message
 *                                   naming what runs and what is needed;
 *   marvin_image_design_text / _by_name / _default  the design names in one place, the shipped image
 *                                   a refusal points to (and MarvinFpgaTool auto-loads);
 *   marvin_hw_bringup_keep_running  the mode start's decision: keep the image this bringup loaded only
 *                                   while registers 00-03 still read as after that load;
 *   marvin_hw_bringup_keep_stamped  a fresh bringup keeps an image an earlier one loaded (owner
 *   marvin_image_stamp              2026-12-20) only by our firmware's stamp of its manifest hash, its
 *   marvin_hw_bringup_reset_seen    registers and IFCLK, and only after its soft reset showed. */

#include "marvin_images.h"
#include "marvin_hw_bringup.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, m); failures++; } } while (0)

static void test_names(void)
{
    CHECK(marvin_image_design_by_name("aplay") == 3, "aplay by name");
    CHECK(marvin_image_design_by_name("dvout") == 5, "dvout by name (not dv)");
    CHECK(marvin_image_design_by_name("dv") == 1, "dv by name");
    CHECK(marvin_image_design_by_name("usbtest") == 6, "usbtest by name");
    CHECK(marvin_image_design_by_name("acap_pll") == 2, "an image name gives its design");
    CHECK(marvin_image_design_by_name("araw_pll") == 4, "araw_pll -> araw");
    CHECK(marvin_image_design_by_name("5") == 5 && marvin_image_design_by_name("0x3") == 3 &&
          marvin_image_design_by_name("e") == 0xe, "hex ids");
    CHECK(marvin_image_design_by_name("bogus") == 0 && marvin_image_design_by_name("10") == 0 &&
          marvin_image_design_by_name("0") == 0 && marvin_image_design_by_name("") == 0 &&
          marvin_image_design_by_name(NULL) == 0, "unknown names");

    const marvin_image_entry_t *e;
    e = marvin_image_design_default(2);
    CHECK(e && !strcmp(e->name, "acap"), "acap, not acap_pll");
    CHECK(marvin_image_design_default(9) == NULL && marvin_image_design_default(0) == NULL, "no image for design 9 / 0");
    /* every named design this build ships has a default */
    for (unsigned i = 0; i < marvin_images_manifest_count; i++)
        if (marvin_images_manifest[i].kind == MARVIN_IMAGE_FPGA)
            CHECK(marvin_image_design_default(marvin_images_manifest[i].design) != NULL, "a default per listed design");
}

static void test_running(void)
{
    char why[240];
    /* the incident: dvout runs, the script is for aplay */
    const uint8_t dvout[2] = { 0x4d, 0x05 };
    CHECK(marvin_image_running_check(1, 1, dvout, 3, why, sizeof(why)) == MARVIN_RUNNING_OTHER_DESIGN, "dvout vs aplay");
    CHECK(!strcmp(why, "the running image is dvout (design 5); this needs aplay (design 3)"), why);
    CHECK(marvin_image_running_check(-1, 1, dvout, 5, why, sizeof(why)) == MARVIN_RUNNING_OK && !why[0], "dvout wanted");
    CHECK(marvin_image_running_check(1, 1, dvout, 0, why, sizeof(why)) == MARVIN_RUNNING_OK, "any image of ours");
    /* an unnamed design */
    const uint8_t d9[2] = { 0x4d, 0x09 };
    CHECK(marvin_image_running_check(1, 1, d9, 1, why, sizeof(why)) == MARVIN_RUNNING_OTHER_DESIGN &&
          strstr(why, "design 9") && strstr(why, "dv (design 1)"), "unnamed design named by id");
    /* nothing loaded */
    CHECK(marvin_image_running_check(0, 0, NULL, 3, why, sizeof(why)) == MARVIN_RUNNING_UNCONFIGURED &&
          strstr(why, "CONF_DONE low") && strstr(why, "aplay (design 3)"), "CONF_DONE low");
    CHECK(marvin_image_running_check(0, 1, dvout, 5, why, sizeof(why)) == MARVIN_RUNNING_UNCONFIGURED,
          "CONF_DONE low wins over stale register bytes");
    /* no answer at f0 */
    CHECK(marvin_image_running_check(1, 0, dvout, 3, why, sizeof(why)) == MARVIN_RUNNING_NO_ANSWER &&
          strstr(why, "does not answer at I2C 0xf0") && strstr(why, "PA3"), "no answer");
    CHECK(marvin_image_running_check(-1, 0, NULL, 0, why, sizeof(why)) == MARVIN_RUNNING_NO_ANSWER &&
          strstr(why, "an image of ours"), "no answer, any design");
    /* a vendor bitstream (or an idle bus) */
    const uint8_t vend[2] = { 0xff, 0x03 };
    CHECK(marvin_image_running_check(1, 1, vend, 3, why, sizeof(why)) == MARVIN_RUNNING_NOT_OURS &&
          strstr(why, "register 00 = ff"), "not ours");
    CHECK(marvin_image_running_check(1, 1, vend, 0, why, sizeof(why)) == MARVIN_RUNNING_NOT_OURS, "not ours, any design");
    CHECK(marvin_image_running_check(1, 1, dvout, 3, NULL, 0) == MARVIN_RUNNING_OTHER_DESIGN, "why may be NULL");
}

static void test_keep(void)
{
    char why[320];
    const marvin_image_entry_t *aplay = marvin_image_find(MARVIN_IMAGE_FPGA, "aplay");
    CHECK(aplay != NULL, "aplay listed");
    if (!aplay)
        return;
    const uint8_t after[4] = { 0x4d, 0x03, 0x01, 0x02 };
    uint8_t now[4];
    memcpy(now, after, 4);
    CHECK(marvin_hw_bringup_keep_running(aplay, after, 1, now, why, sizeof(why)) == 1, "still runs: kept");
    CHECK(marvin_hw_bringup_keep_running(NULL, NULL, 1, now, why, sizeof(why)) == 0 && why[0], "none loaded yet");
    /* someone loaded dvout since */
    const uint8_t dvout[4] = { 0x4d, 0x05, 0x01, 0x01 };
    CHECK(marvin_hw_bringup_keep_running(aplay, after, 1, dvout, why, sizeof(why)) == 0 &&
          strstr(why, "dvout (design 5)") && strstr(why, "aplay (design 3)") && strstr(why, "aplay was loaded"),
          "another design: reload");
    /* the same design, another build (a dev image): revision differs */
    memcpy(now, after, 4);
    now[3] = 0x07;
    CHECK(marvin_hw_bringup_keep_running(aplay, after, 1, now, why, sizeof(why)) == 0 && strstr(why, "revision 7"),
          "revision changed: reload");
    /* PA3 high or a POWER cycle: no answer */
    CHECK(marvin_hw_bringup_keep_running(aplay, after, 0, now, why, sizeof(why)) == 0 &&
          strstr(why, "does not answer"), "no answer: reload");
    /* not ours any more */
    const uint8_t blank[4] = { 0xff, 0xff, 0xff, 0xff };
    CHECK(marvin_hw_bringup_keep_running(aplay, after, 1, blank, why, sizeof(why)) == 0 && strstr(why, "not one of ours"),
          "not ours: reload");
}

static void test_stamped(void)
{
    char why[320];
    const marvin_image_entry_t *aplay = marvin_image_find(MARVIN_IMAGE_FPGA, "aplay");
    const marvin_image_entry_t *dv = marvin_image_find(MARVIN_IMAGE_FPGA, "dv");
    CHECK(aplay && dv, "aplay and dv listed");
    if (!aplay || !dv)
        return;
    uint8_t st[16], other[16];
    CHECK(marvin_image_stamp(aplay, st) == 0, "stamp of aplay");
    char hex[3];
    snprintf(hex, sizeof(hex), "%02x", st[0]);
    CHECK(!strncmp(hex, aplay->sha256, 2), "stamp = the sha256's first bytes");
    snprintf(hex, sizeof(hex), "%02x", st[15]);
    CHECK(!strncmp(hex, aplay->sha256 + 30, 2), "stamp byte 15 = hex digits 30-31");
    CHECK(marvin_image_stamp(dv, other) == 0 && memcmp(st, other, 16) != 0, "another image, another stamp");
    CHECK(marvin_image_stamp(NULL, other) == -1, "no entry");
    marvin_image_entry_t bad = *aplay;
    bad.sha256 = "12zz";
    CHECK(marvin_image_stamp(&bad, other) == -1, "not a sha256");

    const uint8_t now[4] = { 0x4d, 0x03, 0x01, 0x03 };
    CHECK(marvin_hw_bringup_keep_stamped(aplay, 1, st, 1, now, 1, why, sizeof(why)) == 1 && !why[0], "stamped: kept");
    CHECK(marvin_hw_bringup_keep_stamped(aplay, 0, st, 1, now, 1, why, sizeof(why)) == 0 && strstr(why, "no stamp"),
          "no stamp (fresh firmware, reconfigured, powered): load");
    CHECK(marvin_hw_bringup_keep_stamped(aplay, 1, other, 1, now, 1, why, sizeof(why)) == 0 &&
          strstr(why, "is not aplay's"), "another image's stamp: load");
    CHECK(marvin_hw_bringup_keep_stamped(aplay, 1, st, 0, now, 1, why, sizeof(why)) == 0 &&
          strstr(why, "does not answer"), "no answer: load");
    const uint8_t dvout[4] = { 0x4d, 0x05, 0x01, 0x02 };
    CHECK(marvin_hw_bringup_keep_stamped(aplay, 1, st, 1, dvout, 1, why, sizeof(why)) == 0 &&
          strstr(why, "dvout (design 5)"), "registers name another design: load");
    CHECK(marvin_hw_bringup_keep_stamped(aplay, 1, st, 1, now, 0, why, sizeof(why)) == 0 && strstr(why, "IFCLK"),
          "IFCLK not the image's: load");
    CHECK(marvin_hw_bringup_keep_stamped(NULL, 1, st, 1, now, 1, why, sizeof(why)) == 0, "no image for the mode");

    /* the soft reset's proof: the uptime counter (IFCLK cycles) started again */
    CHECK(marvin_hw_bringup_reset_seen(48000000u * 20, 9600, 48), "20 s up, then 200 us: reset");
    CHECK(!marvin_hw_bringup_reset_seen(48000000u * 20, 48000000u * 20 + 9600, 48), "kept counting: no reset");
    CHECK(!marvin_hw_bringup_reset_seen(1000, 9600, 48), "up < 100 ms before: cannot tell, load");
    CHECK(marvin_hw_bringup_reset_seen(3000000, 2999999, 0) && !marvin_hw_bringup_reset_seen(3000000, 3000000, 30),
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
    printf("test_marvin_image_ident: OK\n");
    return 0;
}
