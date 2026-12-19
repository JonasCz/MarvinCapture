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

/* A dv image USB dump written by a replay test (pin_dvsynth.h: magic, then endpoint + 512-byte
 * packet units), so a test can lose 1394 packets where it wants (pin_dvsynth_drop_iso /
 * cfg.drop_iso_at): the replacement of the old ep88_synth.h. */

#ifndef PIN_TEST_DVUSB_WRITE_H
#define PIN_TEST_DVUSB_WRITE_H

#include "pin_dvsynth.h"

#include <stdio.h>

static void dvusb_write_out(void *user, unsigned ep, const uint8_t *pkt)
{
    FILE *f = user;
    uint8_t e = (uint8_t)ep;
    fwrite(&e, 1, 1, f);
    fwrite(pkt, 1, 512, f);
}

/* Opens path, writes the magic and makes a synthesizer that writes into it (cfg may set faults;
 * its out / user are set here). */
static pin_dvsynth_t *dvusb_open(const char *path, pin_dvsynth_config_t *cfg, FILE **fp)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return NULL;
    fwrite(PIN_DVUSB_MAGIC, 1, PIN_DVUSB_MAGIC_LEN, f);
    cfg->out = dvusb_write_out;
    cfg->user = f;
    *fp = f;
    return pin_dvsynth_new(cfg);
}

static int dvusb_close(pin_dvsynth_t *s, FILE *f)
{
    pin_dvsynth_flush(s);
    pin_dvsynth_free(s);
    return fclose(f);
}

#endif /* PIN_TEST_DVUSB_WRITE_H */
