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

/* ctest for pinnacle_bootee.[ch] (MarvinFpgaTool ee-dump): the op-80 request / reply rules, the
 * cfg guard around the boot EEPROM (what the dump may send, what stays refused: the op-02 two-byte
 * read of 0xA2, any second byte to the Deluxe's 0xA0, op 81, I2C writes), a full dump against a
 * fake vendor firmware backed by the real ee700.bin / ee500.bin (it fails the test on any request
 * other than `80 02 hi lo 16`), and the dump check (C2 header, PID, CPUCS, GUID at 0x1FE8). The
 * file-based parts skip (77) without docs/datasheets/fx2-eeprom. */

#include "pinnacle_bootee.h"
#include "pinnacle_cfg_guard.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef FX2RAM_EEPROM_DIR
#define FX2RAM_EEPROM_DIR "docs/datasheets/fx2-eeprom"
#endif

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

static void test_rules(void)
{
    uint8_t q[PINNACLE_BOOTEE_REQ_LEN];
    CHECK(pinnacle_bootee_model_ok(0x0212) && pinnacle_bootee_model_ok(0x0213) && pinnacle_bootee_model_ok(0x0223) &&
          pinnacle_bootee_model_ok(0x0224));
    CHECK(!pinnacle_bootee_model_ok(0x0206) && !pinnacle_bootee_model_ok(0x0000) && !pinnacle_bootee_model_ok(0x0222));

    CHECK(pinnacle_bootee_req(0x1ff0, 16, q) == 0 && q[0] == 0x80 && q[1] == 0x02 && q[2] == 0x1f && q[3] == 0xf0 &&
          q[4] == 16);
    CHECK(pinnacle_bootee_req(0x0000, 1, q) == 0);
    CHECK(pinnacle_bootee_req(0x0000, 0, q) != 0);
    CHECK(pinnacle_bootee_req(0x0000, 17, q) != 0);
    CHECK(pinnacle_bootee_req(0x1ff1, 16, q) != 0); /* past 0x1FFF */
    CHECK(pinnacle_bootee_req(0x2000, 1, q) != 0);

    uint8_t r[20] = {0x80, 0x02, 0x01, 0x00}, out[16];
    for (int i = 0; i < 16; i++)
        r[4 + i] = (uint8_t)(0xa0 + i);
    pinnacle_bootee_req(0x0100, 16, q);
    CHECK(pinnacle_bootee_reply(q, r, 20, out) == 0 && out[0] == 0xa0 && out[15] == 0xaf);
    CHECK(pinnacle_bootee_reply(q, r, 19, out) != 0);
    r[2] = 0x00; /* I2C status not 8 */
    CHECK(pinnacle_bootee_reply(q, r, 20, out) != 0);
    r[2] = 0x01;
    r[1] = 0x03; /* another index */
    CHECK(pinnacle_bootee_reply(q, r, 20, out) != 0);
}

/* The guard: what the dump sends passes; nothing that could write either EEPROM does. */
static void test_guard(void)
{
    const uint8_t ok16[] = {0x80, 0x02, 0x1f, 0xf0, 16}, ok1[] = {0x80, 0x02, 0x00, 0x00, 1};
    const uint8_t n0[] = {0x80, 0x02, 0x00, 0x00, 0}, n17[] = {0x80, 0x02, 0x00, 0x00, 17},
                  nff[] = {0x80, 0x02, 0x00, 0x00, 0xff}, past[] = {0x80, 0x02, 0x1f, 0xf8, 16},
                  shrt[] = {0x80, 0x02, 0x00, 0x00};
    const uint8_t guid[] = {0x80, 0x03, 0x08};                                   /* the app's GUID read */
    CHECK(!pinnacle_cfg_request_forbidden(ok16, sizeof(ok16)));
    CHECK(!pinnacle_cfg_request_forbidden(ok1, sizeof(ok1)));
    CHECK(!pinnacle_cfg_request_forbidden(guid, sizeof(guid)));
    CHECK(pinnacle_cfg_request_forbidden(n0, sizeof(n0)));
    CHECK(pinnacle_cfg_request_forbidden(n17, sizeof(n17)));
    CHECK(pinnacle_cfg_request_forbidden(nff, sizeof(nff)));
    CHECK(pinnacle_cfg_request_forbidden(past, sizeof(past)));
    CHECK(pinnacle_cfg_request_forbidden(shrt, sizeof(shrt)));
    /* stays refused: the original 2026-12-17 method (op 02, two address bytes to 0xA2), any
     * op-02 write phase longer than one byte into 0xA0-0xAF, the vendor EEPROM write op 81,
     * I2C writes to the EEPROM block, the 0x10 pseudo-device */
    const uint8_t op02_a2[] = {0x02, 0xa2, 0x20, 0x02, 0x00, 0x00}, op02_a2_3[] = {0x02, 0xa2, 0x10, 0x03, 0, 0, 0},
                  op02_a0_2[] = {0x02, 0xa0, 0x08, 0x02, 0x74, 0x00}, op81[] = {0x81, 0x02, 0x00, 0x00, 1, 0},
                  w_a2[] = {0x01, 0xa2, 0x03, 0x00, 0x00, 0x00}, w_a0[] = {0x01, 0xa0, 0x02, 0x74, 0x00},
                  w10[] = {0x01, 0x10, 0x02, 0x00, 0x00};
    CHECK(pinnacle_cfg_request_forbidden(op02_a2, sizeof(op02_a2)));
    CHECK(pinnacle_cfg_request_forbidden(op02_a2_3, sizeof(op02_a2_3)));
    CHECK(pinnacle_cfg_request_forbidden(op02_a0_2, sizeof(op02_a0_2)));
    CHECK(pinnacle_cfg_request_forbidden(op81, sizeof(op81)));
    CHECK(pinnacle_cfg_request_forbidden(w_a2, sizeof(w_a2)));
    CHECK(pinnacle_cfg_request_forbidden(w_a0, sizeof(w_a0)));
    CHECK(pinnacle_cfg_request_forbidden(w10, sizeof(w10)));
    /* the Deluxe GUID read stays as it is: one address byte */
    const uint8_t dlx[] = {0x02, 0xa0, 0x08, 0x01, 0x74};
    CHECK(!pinnacle_cfg_request_forbidden(dlx, sizeof(dlx)));
    /* and our firmware's guard never passes op 80 */
    CHECK(pinnacle_fx2fw_request_forbidden(ok16, sizeof(ok16)));
}

/* A vendor firmware over an EEPROM image: answers `80 02 hi lo n` only; anything else fails. */
typedef struct {
    const uint8_t *ee;
    unsigned reads, bad;
    int fail_at;               /* answer with status 0 at this address (-1: never) */
} fake_t;

static int fake_xfer(void *ctx, const uint8_t *req, int len, uint8_t *reply, int cap, int *n)
{
    fake_t *f = ctx;
    if (len != 5 || req[0] != 0x80 || req[1] != 0x02 || req[4] != 16 || cap < 20 ||
        pinnacle_cfg_request_forbidden(req, len)) {
        f->bad++;
        return -1;
    }
    unsigned a = ((unsigned)req[2] << 8) | req[3];
    if (a + req[4] > PINNACLE_BOOTEE_SIZE) {
        f->bad++;
        return -1;
    }
    memset(reply, 0x5a, 20);
    reply[0] = 0x80;
    reply[1] = 0x02;
    reply[2] = (int)a == f->fail_at ? 0x00 : 0x01;
    reply[3] = 0x00;
    memcpy(reply + 4, f->ee + a, req[4]);
    *n = 20;
    f->reads++;
    return 0;
}

static size_t read_file(const char *name, uint8_t *buf, size_t cap)
{
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", FX2RAM_EEPROM_DIR, name);
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    size_t n = fread(buf, 1, cap, f);
    fclose(f);
    return n;
}

static uint32_t be32(const uint8_t *b)
{
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
}

static void test_dump_and_check(const char *name, uint16_t pid, const uint8_t *ee)
{
    static uint8_t got[PINNACLE_BOOTEE_SIZE], bad[PINNACLE_BOOTEE_SIZE];
    char why[256];
    fake_t f = {ee, 0, 0, -1};
    memset(got, 0, sizeof(got));
    CHECK(pinnacle_bootee_dump(fake_xfer, &f, got, why, sizeof(why)) == 0);
    CHECK(f.bad == 0 && f.reads == PINNACLE_BOOTEE_SIZE / 16);
    CHECK(memcmp(got, ee, PINNACLE_BOOTEE_SIZE) == 0);

    /* the GUID as the core reads it (80 03 08 / FX2 RAM 0x78): the 8 bytes big-endian */
    uint32_t gh = be32(ee + PINNACLE_BOOTEE_GUID), gl = be32(ee + PINNACLE_BOOTEE_GUID + 4);
    int rc = pinnacle_bootee_check(got, sizeof(got), pid, 1, gh, gl, why, sizeof(why));
    CHECK(rc == 0);
    if (rc)
        printf("  %s: %s\n", name, why);
    CHECK(pinnacle_bootee_check(got, sizeof(got), pid, 0, 0, 0, why, sizeof(why)) == 0);
    CHECK(pinnacle_bootee_check(got, sizeof(got), (uint16_t)(pid ^ 1), 1, gh, gl, why, sizeof(why)) != 0);
    CHECK(pinnacle_bootee_check(got, sizeof(got), pid, 1, gh ^ 1, gl, why, sizeof(why)) != 0);
    CHECK(pinnacle_bootee_check(got, sizeof(got) - 1, pid, 1, gh, gl, why, sizeof(why)) != 0);
    memcpy(bad, got, sizeof(bad));
    bad[0] = 0xc0;
    CHECK(pinnacle_bootee_check(bad, sizeof(bad), pid, 1, gh, gl, why, sizeof(why)) != 0);
    memcpy(bad, got, sizeof(bad));
    memset(bad + PINNACLE_BOOTEE_GUID, 0xff, 8);
    CHECK(pinnacle_bootee_check(bad, sizeof(bad), pid, 0, 0, 0, why, sizeof(why)) != 0);

    /* a failed I2C read in the middle stops the dump */
    fake_t g = {ee, 0, 0, 0x0800};
    CHECK(pinnacle_bootee_dump(fake_xfer, &g, got, why, sizeof(why)) != 0 && g.bad == 0 &&
          g.reads == 0x0800 / 16 + 1);
}

int main(void)
{
    test_rules();
    test_guard();
    static uint8_t e7[PINNACLE_BOOTEE_SIZE + 1], e5[PINNACLE_BOOTEE_SIZE + 1];
    size_t n7 = read_file("ee700.bin", e7, sizeof(e7)), n5 = read_file("ee500.bin", e5, sizeof(e5));
    int skip = n7 == 0 || n5 == 0;
    if (!skip) {
        CHECK(n7 == PINNACLE_BOOTEE_SIZE && n5 == PINNACLE_BOOTEE_SIZE);
        if (n7 == PINNACLE_BOOTEE_SIZE && n5 == PINNACLE_BOOTEE_SIZE) {
            test_dump_and_check("ee700.bin", 0x0212, e7);
            test_dump_and_check("ee500.bin", 0x0213, e5);
            /* the 500's GUID (pinnacle_device.c, test_p1394: fb82ad03 128d3000) */
            CHECK(be32(e5 + PINNACLE_BOOTEE_GUID) == 0xfb82ad03u && be32(e5 + PINNACLE_BOOTEE_GUID + 4) == 0x128d3000u);
        }
    }
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    if (skip) {
        printf("SKIP: %s/ee500.bin / ee700.bin not found (docs/datasheets is not in git); rules and guard ok\n",
               FX2RAM_EEPROM_DIR);
        return 77;
    }
    printf("ok\n");
    return 0;
}
