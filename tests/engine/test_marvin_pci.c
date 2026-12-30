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

/* marvin_pci: the dv image's pad lint rule (marvin_pci_lint_dv_ok). */

#include "marvin_pci.h"

#include <stdio.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static void test_lint_dv(void)
{
    marvin_fpkt_lint_t l;
    memset(&l, 0, sizeof(l));
    char why[200];
    CHECK(!marvin_pci_lint_dv_ok(&l, why, sizeof(why)), "dv: no lists refused");
    l.has_lists = 1;
    /* fpga/dv/pads.sh DV_ALLOW / DV_OD / DV_PULLUP */
    static const uint8_t allow[] = { 1, 2, 3, 4, 5, 6, 7, 144, 127, 128, 130, 131, 132, 133,
        67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 82, 83, 84, 85, 91, 94, 96, 97, 98, 99, 100,
        103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114, 119, 120, 121, 122, 123, 125, 129 };
    memcpy(l.allow, allow, sizeof(allow));
    l.nallow = sizeof(allow);
    l.od[0] = 143;
    l.nod = 1;
    static const uint8_t pu[] = { 96, 97, 98, 99, 100, 125, 129 };
    memcpy(l.pullup, pu, sizeof(pu));
    l.npullup = sizeof(pu);
    CHECK(marvin_pci_lint_dv_ok(&l, why, sizeof(why)), "dv's own lists pass");
    l.allow[l.nallow++] = 124;
    CHECK(!marvin_pci_lint_dv_ok(&l, why, sizeof(why)) && strstr(why, "124"), "dv: 124 (INTA#) refused");
    l.nallow--;
    l.allow[l.nallow++] = 126;
    CHECK(!marvin_pci_lint_dv_ok(&l, why, sizeof(why)), "dv: 126 refused");
    l.nallow--;
    l.pullup[l.npullup++] = 67;
    CHECK(!marvin_pci_lint_dv_ok(&l, why, sizeof(why)), "dv: a pull-up on AD refused");
}

int main(void)
{
    test_lint_dv();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_marvin_pci: all passed\n");
    return 0;
}
