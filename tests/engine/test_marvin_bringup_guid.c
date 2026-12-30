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

/* The open's GUID rules (owner 2026-12-19):
 *   marvin_hw_bringup_guid_verify  no power cycle when the FW3226 / FW323 holds our GUID; on a mismatch
 *                                  one POWER cycle + reload and a second check (500/510/700/710), or
 *                                  "replug" without the POWER op (Deluxe); a mismatch that stays fails;
 *   marvin_hw_deluxe_guid_from_ee  the Deluxe's GUID only from its ID EEPROM, no fallback.
 * The PCI config 70/74 write-once behaviour itself: tests/test_p1394_tunnel.c test_guid_check. */

#include "marvin_hw_bringup.h"
#include "marvin_hw_device.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, m); failures++; } } while (0)

/* our GUID is published in the vendor driver's order (p1394_tunnel_guid; the halves swapped against
 * IEEE): a box the vendor driver ran on already holds it. FOREIGN_* is a value someone else wrote. */
#define WANT_HI 0x0288dbfeu
#define WANT_LO 0x00308d12u
#define FOREIGN_HI 0xffff0101u
#define FOREIGN_LO 0x0909a4a4u

/* a FW3226 whose 70/74 are write-once until a power cycle */
typedef struct {
    int set;                 /* 70/74 written since power-up */
    uint32_t hi, lo;
    int checks, cycles;
    int cycle_frees;         /* 1: a power cycle frees 70/74 (0: a chip that keeps them) */
    int fail_check_at;       /* check number (1-based) that fails, 0 none */
    int fail_cycle;
} chip_t;

static int chip_check(void *user, uint32_t *hh, uint32_t *hl)
{
    chip_t *c = user;
    c->checks++;
    if (c->fail_check_at == c->checks)
        return -1;
    if (!c->set) {
        c->set = 1;
        c->hi = WANT_HI;
        c->lo = WANT_LO;
    }
    *hh = c->hi;
    *hl = c->lo;
    return c->hi == WANT_HI && c->lo == WANT_LO ? 0 : 1;
}

static int chip_cycle(void *user)
{
    chip_t *c = user;
    c->cycles++;
    if (c->fail_cycle)
        return -1;
    if (c->cycle_frees)
        c->set = 0;
    return 0;
}

static marvin_hw_guid_result_t run(chip_t *c, int has_power, char *m, size_t cap)
{
    marvin_hw_bringup_guid_ops_t ops = { chip_check, chip_cycle, c };
    uint32_t hh = 0, hl = 0;
    return marvin_hw_bringup_guid_verify(&ops, has_power, WANT_HI, WANT_LO, "Test box", &hh, &hl, m, cap);
}

static void test_verify(void)
{
    char m[320];
    /* a fresh chip (normal open): ours goes in, no power cycle */
    chip_t c = { .cycle_frees = 1 };
    CHECK(run(&c, 1, m, sizeof(m)) == MARVIN_HW_GUID_OURS && c.cycles == 0 && c.checks == 1 && !m[0],
          "fresh: ours, no power cycle");
    /* reopen of the same power-up: ours is held already */
    CHECK(run(&c, 1, m, sizeof(m)) == MARVIN_HW_GUID_OURS && c.cycles == 0, "reopen: ours, no power cycle");
    CHECK(run(&c, 0, m, sizeof(m)) == MARVIN_HW_GUID_OURS, "no POWER op: ours needs nothing");

    /* the vendor driver ran since power-up: it wrote the same value, nothing to do */
    chip_t vd = { .set = 1, .hi = WANT_HI, .lo = WANT_LO, .cycle_frees = 1 };
    CHECK(run(&vd, 1, m, sizeof(m)) == MARVIN_HW_GUID_OURS && vd.cycles == 0, "vendor-written: ours, no power cycle");
    /* a foreign value is held: 500/700 power-cycle, reload, check again */
    chip_t v = { .set = 1, .hi = FOREIGN_HI, .lo = FOREIGN_LO, .cycle_frees = 1 };
    CHECK(run(&v, 1, m, sizeof(m)) == MARVIN_HW_GUID_OURS_AFTER_CYCLE && v.cycles == 1 && v.checks == 2 && !m[0],
          "mismatch: one power cycle, then ours");
    /* the Deluxe (no POWER op): refused, replug */
    chip_t d = { .set = 1, .hi = FOREIGN_HI, .lo = FOREIGN_LO, .cycle_frees = 1 };
    CHECK(run(&d, 0, m, sizeof(m)) == MARVIN_HW_GUID_REPLUG && d.cycles == 0 && strstr(m, "plug it in again") &&
              strstr(m, "ffff0101 0909a4a4") && strstr(m, "Test box"), "Deluxe: replug, the held value named");
    /* still differs after the cycle */
    chip_t s = { .set = 1, .hi = 1, .lo = 2, .cycle_frees = 0 };
    CHECK(run(&s, 1, m, sizeof(m)) == MARVIN_HW_GUID_STILL_DIFFERS && s.cycles == 1 && strstr(m, "still"),
          "mismatch after the cycle: fails");
    /* failures */
    chip_t f1 = { .fail_check_at = 1 };
    CHECK(run(&f1, 1, m, sizeof(m)) == MARVIN_HW_GUID_CHECK_FAILED && f1.cycles == 0 && m[0], "check fails");
    chip_t f2 = { .set = 1, .hi = 1, .lo = 2, .fail_cycle = 1 };
    CHECK(run(&f2, 1, m, sizeof(m)) == MARVIN_HW_GUID_RELOAD_FAILED && m[0], "power cycle fails");
    chip_t f3 = { .set = 1, .hi = 1, .lo = 2, .cycle_frees = 1, .fail_check_at = 2 };
    CHECK(run(&f3, 1, m, sizeof(m)) == MARVIN_HW_GUID_CHECK_FAILED, "second check fails");
    CHECK(marvin_hw_bringup_guid_verify(NULL, 1, WANT_HI, WANT_LO, NULL, NULL, NULL, NULL, 0) ==
              MARVIN_HW_GUID_CHECK_FAILED, "no ops");
    CHECK(strcmp(marvin_hw_guid_result_name(MARVIN_HW_GUID_REPLUG), "?") != 0, "names");
}

static void test_deluxe_ee(void)
{
    /* the bench Deluxe's EEPROM 74-7f (label 203560741542523646): low word, high word, low word again */
    static const uint8_t ee[12] = { 0x02, 0x88, 0xdb, 0xfe, 0x00, 0x30, 0x8d, 0x12, 0x02, 0x88, 0xdb, 0xfe };
    uint32_t hi = 0, lo = 0;
    char why[200];
    CHECK(marvin_hw_deluxe_guid_from_ee(1, ee, &hi, &lo, why, sizeof(why)) == 0 && hi == 0xfedb8802u &&
              lo == 0x128d3000u && !why[0], "EEPROM read: its GUID");
    hi = lo = 0;
    CHECK(marvin_hw_deluxe_guid_from_ee(0, ee, &hi, &lo, why, sizeof(why)) == -1 && hi == 0 && lo == 0 &&
              strstr(why, "could not be read"), "not read: refused, no fallback GUID");
    uint8_t blank[12];
    memset(blank, 0xff, sizeof(blank));
    CHECK(marvin_hw_deluxe_guid_from_ee(1, blank, &hi, &lo, why, sizeof(why)) == -1 && strstr(why, "no valid GUID") &&
              hi == 0 && lo == 0, "blank EEPROM: refused, no fallback GUID");
    uint8_t torn[12];
    memcpy(torn, ee, 12);
    torn[11] ^= 1;
    CHECK(marvin_hw_deluxe_guid_from_ee(1, torn, &hi, &lo, NULL, 0) == -1, "copies differ: refused");
}

int main(void)
{
    test_verify();
    test_deluxe_ee();
    if (failures) {
        printf("test_marvin_bringup_guid: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_marvin_bringup_guid: all passed\n");
    return 0;
}
