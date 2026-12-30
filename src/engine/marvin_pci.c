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

#include "marvin_pci.h"

#include <stdio.h>

const char *marvin_pci_status_text(unsigned status)
{
    switch (status) {
    case MARVIN_PCI_ST_OK: return "ok";
    case MARVIN_PCI_ST_MABORT: return "master abort (no DEVSEL#)";
    case MARVIN_PCI_ST_TABORT: return "target abort";
    case MARVIN_PCI_ST_RETRY: return "retry limit";
    case MARVIN_PCI_ST_FAULT: return "watchdog / fault / switched off during the cycle";
    case MARVIN_PCI_ST_REFUSED: return "refused (layer off or faulted)";
    case MARVIN_PCI_ST_BADOP: return "bad op";
    case MARVIN_PCI_ST_NOGRANT: return "grant timeout (bus not granted, nothing driven)";
    }
    return "?";
}

/* ------------------------------------------------------------------ dv image pad lint */

/* the 32 AD pads (FPGA pins) */
static const uint8_t marvin_pci_ad_pin[32] = {
    67, 68, 69, 70, 71, 72, 73, 74, 76, 77, 78, 79, 82, 83, 84, 85,
    103, 104, 105, 106, 107, 108, 109, 110, 112, 113, 114, 119, 120, 121, 122, 123,
};

static int in_list(unsigned v, const uint8_t *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (s[i] == v)
            return 1;
    return 0;
}

/* The dv image (design 1): fpga/dv/pads.sh DV_ALLOW / DV_OD / DV_PULLUP. It may drive FD (1-7, 144),
 * the FX2 control pads, the AD pads, C/BE#, FRAME#, IRDY#, GNT# and PAR (master), TRDY# 98, DEVSEL# 97
 * and STOP# 96 (target). Keep in step with pads.sh. */
int marvin_pci_lint_dv_ok(const marvin_fpkt_lint_t *l, char *why, size_t cap)
{
    static const uint8_t other[] = { 1, 2, 3, 4, 5, 6, 7, 144, 127, 128, 130, 131, 132, 133,
                                     75, 91, 94, 111, 96, 97, 98, 99, 100, 125, 129 };
    static const uint8_t od_ok[] = { 143 };
    static const uint8_t pu_ok[] = { 96, 97, 98, 99, 100, 125, 129 };
    if (why && cap)
        why[0] = 0;
    if (!l->has_lists) {
        if (why)
            snprintf(why, cap, "the .lint file has no allow= list (lint it again with the current lint_rbf.py)");
        return 0;
    }
    for (unsigned i = 0; i < l->nallow; i++)
        if (!in_list(l->allow[i], marvin_pci_ad_pin, sizeof(marvin_pci_ad_pin)) && !in_list(l->allow[i], other, sizeof(other))) {
            if (why)
                snprintf(why, cap, "pad %u is in the allow list (the dv image may drive only FD, the FX2 control "
                         "pads, AD, C/BE#, FRAME#, IRDY#, TRDY#, DEVSEL#, STOP#, GNT# and PAR)", l->allow[i]);
            return 0;
        }
    for (unsigned i = 0; i < l->nod; i++)
        if (!in_list(l->od[i], od_ok, sizeof(od_ok))) {
            if (why)
                snprintf(why, cap, "pad %u is in the open-drain list (the dv image's only one is 143, SDA)", l->od[i]);
            return 0;
        }
    for (unsigned i = 0; i < l->npullup; i++)
        if (!in_list(l->pullup[i], pu_ok, sizeof(pu_ok))) {
            if (why)
                snprintf(why, cap, "pad %u has a pull-up (the dv image's are 96-100, 125 and 129)", l->pullup[i]);
            return 0;
        }
    return 1;
}
