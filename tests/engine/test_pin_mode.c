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

/* pinnacle_mode: which image each mode takes on which model (aplay only with analog out, dvout
 * reserved), the image names are in the manifest, and the image file search order. */

#include "pinnacle_mode.h"
#include "pinnacle_model.h"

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
        CHECK(pinnacle_mode_image(all[i], PINNACLE_MODE_ARAW, why, sizeof(why)) != NULL, "araw on every model");
        CHECK(pinnacle_mode_image(all[i], PINNACLE_MODE_DVOUT, why, sizeof(why)) == NULL && strstr(why, "not in this"),
              "dvout reserved");
        int aplay = pinnacle_mode_image(all[i], PINNACLE_MODE_APLAY, why, sizeof(why)) != NULL;
        CHECK(aplay == all[i]->analog_out, "aplay exactly on the models with analog out");
    }
    CHECK(!pinnacle_mode_available(m500, PINNACLE_MODE_APLAY) && strstr(why, "no analog outputs") == NULL,
          "500: no aplay");
    pinnacle_mode_image(m510, PINNACLE_MODE_APLAY, why, sizeof(why));
    CHECK(strstr(why, "no analog outputs") != NULL, "510: the reason names the missing outputs");
    CHECK(pinnacle_mode_available(m700, PINNACLE_MODE_APLAY) && pinnacle_mode_available(m710, PINNACLE_MODE_APLAY),
          "700 / 710: aplay");
    CHECK(pinnacle_mode_image(NULL, PINNACLE_MODE_NONE, why, sizeof(why)) == NULL, "no image for NONE");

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
