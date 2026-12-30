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

/* marvin_hw_reselect_alt (the FIFO reset between two dvout runs) against a fake libusb: a host that sends every
 * SET_INTERFACE (Linux) and one that drops the one for the current alt and reports success (WinUSB, measured
 * 2026-12-22: DV playout did not resume after a bus reset, the FX2 kept the previous run's OUT packets). */

#include "marvin_hw_device.h"

#include <stdio.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static struct {
    int drops_same;              /* the host sends nothing for the current alt */
    int fail_at;                 /* this call fails (1 = the first), 0 none */
    int calls;
    int alt;
    int stale;                   /* packets in the unit's FIFOs */
    int saw_low_alt;             /* alt 0 or 1 was selected */
} U;

int LIBUSB_CALL libusb_set_interface_alt_setting(libusb_device_handle *h, int ifc, int alt)
{
    (void)h;
    CHECK(ifc == MARVIN_HW_INTERFACE_NUM, "interface 0");
    if (++U.calls == U.fail_at)
        return LIBUSB_ERROR_IO;
    if (alt < 2)
        U.saw_low_alt = 1;
    if (U.drops_same && alt == U.alt)
        return 0;
    U.alt = alt;                 /* the firmware's apply_alt: FIFORESET */
    U.stale = 0;
    return 0;
}

static void unit(int drops_same, int alt, int fail_at)
{
    U.drops_same = drops_same;
    U.alt = alt;
    U.fail_at = fail_at;
    U.calls = 0;
    U.stale = 8;
    U.saw_low_alt = 0;
}

int main(void)
{
    /* the fake behaves as measured: the plain call leaves the packets on such a host */
    unit(1, 2, 0);
    CHECK(libusb_set_interface_alt_setting(NULL, 0, 2) == 0 && U.stale == 8, "the same alt is dropped, success");

    for (int drops = 0; drops < 2; drops++)
        for (int alt = 2; alt <= 3; alt++)
            for (int from = 0; from <= 3; from++) {
                unit(drops, from, 0);
                CHECK(marvin_hw_reselect_alt(NULL, alt) == 0, "accepted");
                CHECK(U.stale == 0, "the FIFOs were reset");
                CHECK(U.alt == alt, "the wanted alt is selected at the end");
                CHECK(!U.saw_low_alt, "never through alt 0 / 1 (Deluxe mode lines)");
            }

    unit(1, 2, 1);
    CHECK(marvin_hw_reselect_alt(NULL, 2) == LIBUSB_ERROR_IO && U.calls == 1, "a failure of the first step is reported");
    unit(1, 2, 2);
    CHECK(marvin_hw_reselect_alt(NULL, 2) == LIBUSB_ERROR_IO, "a failure of the second step is reported");
    unit(1, 0, 0);
    CHECK(marvin_hw_reselect_alt(NULL, 0) == LIBUSB_ERROR_INVALID_PARAM && U.calls == 0, "alt 0 is refused");

    printf(g_failures ? "%d failure(s)\n" : "alt reselect: ok\n", g_failures);
    return g_failures ? 1 : 0;
}
