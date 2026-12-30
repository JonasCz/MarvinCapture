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

/* ctest for marvin_hw_bootee.[ch] (MarvinFpgaTool ee-dump): the op-80 request / reply rules, the
 * cfg guard around the boot EEPROM (what the dump may send, what stays refused: the op-02 two-byte
 * read of 0xA2, any second byte to the Deluxe's 0xA0, op 81, I2C writes), a full dump against a
 * fake vendor firmware backed by the real ee700.bin / ee500.bin (it fails the test on any request
 * other than `80 02 hi lo 16`), and the dump check (C2 header, PID, CPUCS, GUID at 0x1FE8). The
 * file-based parts skip (77) without docs/datasheets/fx2-eeprom. */

#include "marvin_hw_bootee.h"
#include "marvin_hw_cfg_guard.h"
#include "marvin_hw_device.h"
#include "marvin_hw_fx2ram.h"
#include "marvin_hw_fx2ram_files.h"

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
    uint8_t q[MARVIN_HW_BOOTEE_REQ_LEN];
    CHECK(marvin_hw_bootee_model_ok(0x0212) && marvin_hw_bootee_model_ok(0x0213) && marvin_hw_bootee_model_ok(0x0223) &&
          marvin_hw_bootee_model_ok(0x0224));
    CHECK(!marvin_hw_bootee_model_ok(0x0206) && !marvin_hw_bootee_model_ok(0x0000) && !marvin_hw_bootee_model_ok(0x0222));

    CHECK(marvin_hw_bootee_req(0x1ff0, 16, q) == 0 && q[0] == 0x80 && q[1] == 0x02 && q[2] == 0x1f && q[3] == 0xf0 &&
          q[4] == 16);
    CHECK(marvin_hw_bootee_req(0x0000, 1, q) == 0);
    CHECK(marvin_hw_bootee_req(0x0000, 0, q) != 0);
    CHECK(marvin_hw_bootee_req(0x0000, 17, q) != 0);
    CHECK(marvin_hw_bootee_req(0x1ff1, 16, q) != 0); /* past 0x1FFF */
    CHECK(marvin_hw_bootee_req(0x2000, 1, q) != 0);

    uint8_t r[20] = {0x80, 0x02, 0x01, 0x00}, out[16];
    for (int i = 0; i < 16; i++)
        r[4 + i] = (uint8_t)(0xa0 + i);
    marvin_hw_bootee_req(0x0100, 16, q);
    CHECK(marvin_hw_bootee_reply(q, r, 20, out) == 0 && out[0] == 0xa0 && out[15] == 0xaf);
    CHECK(marvin_hw_bootee_reply(q, r, 19, out) != 0);
    r[2] = 0x00; /* I2C status not 8 */
    CHECK(marvin_hw_bootee_reply(q, r, 20, out) != 0);
    r[2] = 0x01;
    r[1] = 0x03; /* another index */
    CHECK(marvin_hw_bootee_reply(q, r, 20, out) != 0);
}

/* The guard: what the dump sends passes; nothing that could write either EEPROM does. */
static void test_guard(void)
{
    const uint8_t ok16[] = {0x80, 0x02, 0x1f, 0xf0, 16}, ok1[] = {0x80, 0x02, 0x00, 0x00, 1};
    const uint8_t n0[] = {0x80, 0x02, 0x00, 0x00, 0}, n17[] = {0x80, 0x02, 0x00, 0x00, 17},
                  nff[] = {0x80, 0x02, 0x00, 0x00, 0xff}, past[] = {0x80, 0x02, 0x1f, 0xf8, 16},
                  shrt[] = {0x80, 0x02, 0x00, 0x00};
    const uint8_t guid[] = {0x80, 0x03, 0x08};                                   /* the app's GUID read */
    CHECK(!marvin_hw_cfg_request_forbidden(ok16, sizeof(ok16)));
    CHECK(!marvin_hw_cfg_request_forbidden(ok1, sizeof(ok1)));
    CHECK(!marvin_hw_cfg_request_forbidden(guid, sizeof(guid)));
    CHECK(marvin_hw_cfg_request_forbidden(n0, sizeof(n0)));
    CHECK(marvin_hw_cfg_request_forbidden(n17, sizeof(n17)));
    CHECK(marvin_hw_cfg_request_forbidden(nff, sizeof(nff)));
    CHECK(marvin_hw_cfg_request_forbidden(past, sizeof(past)));
    CHECK(marvin_hw_cfg_request_forbidden(shrt, sizeof(shrt)));
    /* stays refused: the original 2026-12-17 method (op 02, two address bytes to 0xA2), any
     * op-02 write phase longer than one byte into 0xA0-0xAF, the vendor EEPROM write op 81,
     * I2C writes to the EEPROM block, the 0x10 pseudo-device */
    const uint8_t op02_a2[] = {0x02, 0xa2, 0x20, 0x02, 0x00, 0x00}, op02_a2_3[] = {0x02, 0xa2, 0x10, 0x03, 0, 0, 0},
                  op02_a0_2[] = {0x02, 0xa0, 0x08, 0x02, 0x74, 0x00}, op81[] = {0x81, 0x02, 0x00, 0x00, 1, 0},
                  w_a2[] = {0x01, 0xa2, 0x03, 0x00, 0x00, 0x00}, w_a0[] = {0x01, 0xa0, 0x02, 0x74, 0x00},
                  w10[] = {0x01, 0x10, 0x02, 0x00, 0x00};
    CHECK(marvin_hw_cfg_request_forbidden(op02_a2, sizeof(op02_a2)));
    CHECK(marvin_hw_cfg_request_forbidden(op02_a2_3, sizeof(op02_a2_3)));
    CHECK(marvin_hw_cfg_request_forbidden(op02_a0_2, sizeof(op02_a0_2)));
    CHECK(marvin_hw_cfg_request_forbidden(op81, sizeof(op81)));
    CHECK(marvin_hw_cfg_request_forbidden(w_a2, sizeof(w_a2)));
    CHECK(marvin_hw_cfg_request_forbidden(w_a0, sizeof(w_a0)));
    CHECK(marvin_hw_cfg_request_forbidden(w10, sizeof(w10)));
    /* the Deluxe GUID read stays as it is: one address byte */
    const uint8_t dlx[] = {0x02, 0xa0, 0x08, 0x01, 0x74};
    CHECK(!marvin_hw_cfg_request_forbidden(dlx, sizeof(dlx)));
    /* and our firmware's guard never passes op 80 */
    CHECK(marvin_hw_fx2fw_request_forbidden(ok16, sizeof(ok16)));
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
        marvin_hw_cfg_request_forbidden(req, len)) {
        f->bad++;
        return -1;
    }
    unsigned a = ((unsigned)req[2] << 8) | req[3];
    if (a + req[4] > MARVIN_HW_BOOTEE_SIZE) {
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

/* ---- the Deluxe's ID EEPROM (marvin_hw_deluxe_ee_*) */

/* the owner's unit, round 10 (2026-12-18, read-only op 02 dump; docs/reference/fx2-firmware.md#deluxe-id-eeprom-and-guid) */
static const uint8_t deluxe_ee[128] = {
    0xc2, 0x04, 0x23, 0x06, 0x02, 0x00, 0x00, 0x40, 0x00, 0x03, 0x00, 0x00, 0x02, 0x00, 0x80, 0x00,
    0x47, 0x00, 0x80, 0x78, 0x7f, 0xc2, 0xb0, 0xc2, 0xb1, 0x75, 0xb5, 0x03, 0xe4, 0xf6, 0xd8, 0xfd,
    0x75, 0x81, 0x0a, 0xe4, 0x90, 0xe6, 0x00, 0xf0, 0x90, 0xe6, 0x01, 0xf0, 0x90, 0xe6, 0x80, 0xe0,
    0x54, 0xfd, 0xf0, 0xd2, 0xb0, 0xd2, 0xb1, 0xe0, 0x44, 0x08, 0xf0, 0xe5, 0xa0, 0x30, 0xe6, 0xfb,
    0x78, 0xfa, 0x79, 0xff, 0xe5, 0xa0, 0x30, 0xe6, 0xee, 0xd9, 0xf9, 0x79, 0xff, 0xd8, 0xf5, 0xe0,
    0x54, 0xf7, 0xf0, 0xe5, 0xa0, 0x20, 0xe6, 0xe3, 0x80, 0xdd, 0x80, 0x01, 0xe6, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x0c, 0x22, 0x17, 0x25, 0x02, 0x88, 0xdb, 0xfe, 0x00, 0x30, 0x8d, 0x12, 0x02, 0x88, 0xdb, 0xfe,
};

typedef struct {
    const uint8_t *ee;
    unsigned reads, bad;
    int fail_sub;              /* fail the read at this sub-address (-1: never) */
} dfake_t;

/* a 24C01 behind our firmware's one-address-byte read: 16 bytes at most, the address wraps at 128 */
static int dfake_read(void *ctx, uint8_t sub, uint8_t *buf, unsigned n)
{
    dfake_t *f = ctx;
    if (n < 1 || n > 16 || (sub & 0x0f)) {
        f->bad++;
        return -1;
    }
    if ((int)sub == f->fail_sub)
        return -1;
    for (unsigned i = 0; i < n; i++)
        buf[i] = f->ee[(sub + i) & 0x7f];
    f->reads++;
    return 0;
}

static void test_deluxe(void)
{
    uint8_t got[MARVIN_HW_DELUXE_EE_SIZE], bad[MARVIN_HW_DELUXE_EE_SIZE];
    char why[256];
    dfake_t f = {deluxe_ee, 0, 0, -1};
    CHECK(marvin_hw_deluxe_ee_dump(dfake_read, &f, got, why, sizeof(why)) == 0);
    CHECK(f.reads == 8 && f.bad == 0 && !memcmp(got, deluxe_ee, 128));
    /* the GUID as the core reads it (marvin_hw_deluxe_guid_parse of 0x74-0x7f) */
    uint32_t gh = 0, gl = 0;
    CHECK(marvin_hw_deluxe_guid_parse(deluxe_ee + 0x74, &gh, &gl) == 0);
    CHECK(marvin_hw_deluxe_ee_check(got, sizeof(got), 1, gh, gl, why, sizeof(why)) == 0);
    CHECK(marvin_hw_deluxe_ee_check(got, sizeof(got), 0, 0, 0, why, sizeof(why)) == 0);
    CHECK(marvin_hw_deluxe_ee_check(got, sizeof(got), 1, gh ^ 1, gl, why, sizeof(why)) != 0);
    CHECK(marvin_hw_deluxe_ee_check(got, sizeof(got) - 1, 0, 0, 0, why, sizeof(why)) != 0);
    memcpy(bad, got, sizeof(bad));
    bad[0] = 0xc0;                                            /* a C0 header is fine too */
    CHECK(marvin_hw_deluxe_ee_check(bad, sizeof(bad), 1, gh, gl, why, sizeof(why)) == 0);
    bad[0] = 0xff;                                            /* blank */
    CHECK(marvin_hw_deluxe_ee_check(bad, sizeof(bad), 0, 0, 0, why, sizeof(why)) != 0);
    memcpy(bad, got, sizeof(bad));
    bad[3] = 0x12;                                            /* PID 0212: a 700's */
    CHECK(marvin_hw_deluxe_ee_check(bad, sizeof(bad), 0, 0, 0, why, sizeof(why)) != 0);
    memcpy(bad, got, sizeof(bad));
    bad[1] = 0x47;                                            /* another VID */
    CHECK(marvin_hw_deluxe_ee_check(bad, sizeof(bad), 0, 0, 0, why, sizeof(why)) != 0);
    memcpy(bad, got, sizeof(bad));
    bad[0x7f] ^= 1;                                           /* the two low-word copies differ */
    CHECK(marvin_hw_deluxe_ee_check(bad, sizeof(bad), 0, 0, 0, why, sizeof(why)) != 0);
    memcpy(bad, got, sizeof(bad));
    memset(bad + 0x74, 0xff, 12);                             /* no GUID */
    CHECK(marvin_hw_deluxe_ee_check(bad, sizeof(bad), 0, 0, 0, why, sizeof(why)) != 0);
    /* a failed read stops the dump */
    dfake_t g = {deluxe_ee, 0, 0, 0x40};
    CHECK(marvin_hw_deluxe_ee_dump(dfake_read, &g, got, why, sizeof(why)) != 0 && g.reads == 4);
    CHECK(marvin_hw_deluxe_ee_dump(NULL, &g, got, why, sizeof(why)) != 0);
    /* the host guard passes exactly these reads (board 1), and none on the 500/700 build */
    for (unsigned a = 0; a < 128; a += 16) {
        const uint8_t q[5] = {0x51, 0x01, 0xa0, 16, (uint8_t)a};
        CHECK(marvin_hw_fx2fw_ee_read_ok(1, q, 5) && !marvin_hw_fx2fw_ee_read_ok(0, q, 5));
    }
}

/* ---- the code check before op 80 on a 510 / 710 (Fable review, 2026-12-19) */

/* A fake FX2 behind the 0xA0 transport. As on the hardware (2026-12-19), a 0xA0 upload while the 8051
 * runs does not return the RAM: it gives wrong bytes (and is counted), so the check must hold the CPU. */
typedef struct {
    const marvin_hw_fx2ram_image_t *ram; /* what the FX2 holds */
    int flip;                           /* flip the byte at this address (-1: none) */
    int fail_read_at;                   /* a read covering this address fails (-1: none) */
    int fail_hold, fail_release;        /* that CPUCS write fails */
    int cpucs;                          /* 1: 8051 held */
    unsigned reads, running_reads, bad, holds, releases;
} rfake_t;

static void rfake_init(rfake_t *f, const marvin_hw_fx2ram_image_t *ram, int flip)
{
    memset(f, 0, sizeof(*f));
    f->ram = ram;
    f->flip = flip;
    f->fail_read_at = -1;
}

static int rfake_out(void *ctx, uint16_t addr, const uint8_t *data, uint16_t len)
{
    rfake_t *f = ctx;
    if (addr != MARVIN_HW_FX2RAM_CPUCS || len != 1 || data[0] > 1) {
        f->bad++; /* the code check writes nothing but CPUCS */
        return -1;
    }
    if (data[0]) {
        f->holds++;
        if (f->fail_hold)
            return -1;
    } else {
        f->releases++;
        if (f->fail_release)
            return -1;
    }
    f->cpucs = data[0];
    return 0;
}

static int rfake_in(void *ctx, uint16_t addr, uint8_t *buf, uint16_t len)
{
    rfake_t *f = ctx;
    if ((addr & 1) || len < 1 || len > MARVIN_HW_FX2RAM_CHUNK_MAX || addr + len > 0x4000) {
        f->bad++;
        return -1;
    }
    if (f->fail_read_at >= addr && f->fail_read_at < addr + len)
        return -1;
    for (unsigned i = 0; i < len; i++) {
        uint8_t v = f->ram->mem[addr + i];
        if ((unsigned)(addr + i) == (unsigned)f->flip)
            v ^= 0x01;
        buf[i] = f->cpucs ? v : (uint8_t)(v ^ 0x93); /* running: not the RAM */
    }
    f->reads++;
    if (!f->cpucs)
        f->running_reads++;
    return 0;
}

static void rfake_noop_sleep(void *ctx, unsigned ms)
{
    (void)ctx;
    (void)ms;
}

static int rfake_check(rfake_t *f, const marvin_hw_fx2ram_image_t *ref, int *released, char *why, size_t cap)
{
    marvin_hw_fx2ram_io_t io = { rfake_out, rfake_in, NULL, rfake_noop_sleep, f };
    marvin_hw_fx2ram_t s;
    marvin_hw_fx2ram_init(&s, &io, MARVIN_HW_FX2RAM_CODE_END_LP);
    int rc = marvin_hw_bootee_code_check(&s, ref, released, why, cap);
    if (released && *released)
        CHECK(!s.held && !s.in_use); /* the session and the process guard are free again */
    return rc;
}

static void test_code_check(const uint8_t *e7, const uint8_t *e5)
{
    CHECK(marvin_hw_bootee_needs_code_check(0x0223) && marvin_hw_bootee_needs_code_check(0x0224));
    CHECK(!marvin_hw_bootee_needs_code_check(0x0212) && !marvin_hw_bootee_needs_code_check(0x0213) &&
          !marvin_hw_bootee_needs_code_check(0x0206));
    marvin_hw_fx2ram_image_t *r7 = marvin_hw_fx2ram_image_new(), *r5 = marvin_hw_fx2ram_image_new();
    CHECK(r7 && r5);
    if (!r7 || !r5)
        return;
    char why[256];
    int rel = 0;
    CHECK(marvin_hw_fx2ram_parse_c2(e7, MARVIN_HW_BOOTEE_SIZE, MARVIN_HW_FX2RAM_CODE_END_LP, r7, NULL, 0) == 0);
    CHECK(marvin_hw_fx2ram_parse_c2(e5, MARVIN_HW_BOOTEE_SIZE, MARVIN_HW_FX2RAM_CODE_END_LP, r5, NULL, 0) == 0);
    /* every read with the 8051 held: one hold, one release, the CPU running again at the end */
    rfake_t f;
    rfake_init(&f, r7, -1);
    CHECK(rfake_check(&f, r7, &rel, why, sizeof(why)) == 0 && rel == 1);
    CHECK(f.bad == 0 && f.reads > 0 && f.running_reads == 0 && f.holds == 1 && f.releases == 1 && f.cpucs == 0);
    /* the 500's vendor firmware runs the same op-80 code */
    rfake_t f5;
    rfake_init(&f5, r5, -1);
    CHECK(rfake_check(&f5, r7, &rel, why, sizeof(why)) == 0 && f5.running_reads == 0 && f5.cpucs == 0);
    /* reads on a running 8051 (the 2026-12-19 bug) give other bytes and would refuse a good unit: the
     * session refuses them without a hold, so the check cannot go back to them unnoticed */
    {
        marvin_hw_fx2ram_io_t io = { rfake_out, rfake_in, NULL, rfake_noop_sleep, &f };
        marvin_hw_fx2ram_t s;
        marvin_hw_fx2ram_init(&s, &io, MARVIN_HW_FX2RAM_CODE_END_LP);
        uint8_t b[2];
        CHECK(marvin_hw_fx2ram_read(&s, 0x045e, b, 2) == MARVIN_HW_FX2RAM_ERR_NOT_HELD); /* refused unheld */
    }
    /* one byte different anywhere in the ranges (first, last, an odd start) refuses, and still releases */
    for (unsigned r = 0; r < marvin_hw_bootee_code_range_count; r++) {
        rfake_t a, b;
        rfake_init(&a, r7, marvin_hw_bootee_code_ranges[r].first);
        rfake_init(&b, r7, marvin_hw_bootee_code_ranges[r].last);
        CHECK(rfake_check(&a, r7, &rel, why, sizeof(why)) != 0 && rel == 1 && a.cpucs == 0 && a.releases == 1);
        CHECK(strstr(why, "differs from ee700.bin") != NULL);
        CHECK(rfake_check(&b, r7, &rel, why, sizeof(why)) != 0 && rel == 1 && b.cpucs == 0 && b.releases == 1);
    }
    /* a byte just outside a range does not matter */
    rfake_t o;
    rfake_init(&o, r7, marvin_hw_bootee_code_ranges[0].first - 1);
    CHECK(rfake_check(&o, r7, &rel, why, sizeof(why)) == 0);
    /* no reference: refused before any CPUCS write */
    rfake_init(&f, r7, -1);
    CHECK(rfake_check(&f, NULL, &rel, why, sizeof(why)) != 0 && f.holds == 0 && f.reads == 0);
    /* a failed read refuses, the 8051 is released all the same */
    rfake_init(&f, r7, -1);
    f.fail_read_at = marvin_hw_bootee_code_ranges[2].first;
    CHECK(rfake_check(&f, r7, &rel, why, sizeof(why)) != 0 && rel == 1 && f.cpucs == 0 && f.releases == 1);
    /* a failed hold (the write may have landed): no read, the release is still written */
    rfake_init(&f, r7, -1);
    f.fail_hold = 1;
    CHECK(rfake_check(&f, r7, &rel, why, sizeof(why)) != 0 && rel == 1 && f.reads == 0 && f.releases == 1);
    /* a failed release: refused, reported as possibly held (replug) */
    rfake_init(&f, r7, -1);
    f.fail_release = 1;
    CHECK(rfake_check(&f, r7, &rel, why, sizeof(why)) != 0 && rel == 0 && f.running_reads == 0);
    CHECK(strstr(why, "replug") != NULL);
    /* the process guard was dropped: a new session can hold again */
    rfake_init(&f, r7, -1);
    CHECK(rfake_check(&f, r7, &rel, why, sizeof(why)) == 0 && rel == 1);
    free(r7);
    free(r5);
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
    static uint8_t got[MARVIN_HW_BOOTEE_SIZE], bad[MARVIN_HW_BOOTEE_SIZE];
    char why[256];
    fake_t f = {ee, 0, 0, -1};
    memset(got, 0, sizeof(got));
    CHECK(marvin_hw_bootee_dump(fake_xfer, &f, got, why, sizeof(why)) == 0);
    CHECK(f.bad == 0 && f.reads == MARVIN_HW_BOOTEE_SIZE / 16);
    CHECK(memcmp(got, ee, MARVIN_HW_BOOTEE_SIZE) == 0);

    /* the GUID as the core reads it (80 03 08 / FX2 RAM 0x78): the 8 bytes big-endian */
    uint32_t gh = be32(ee + MARVIN_HW_BOOTEE_GUID), gl = be32(ee + MARVIN_HW_BOOTEE_GUID + 4);
    int rc = marvin_hw_bootee_check(got, sizeof(got), pid, 1, gh, gl, why, sizeof(why));
    CHECK(rc == 0);
    if (rc)
        printf("  %s: %s\n", name, why);
    CHECK(marvin_hw_bootee_check(got, sizeof(got), pid, 0, 0, 0, why, sizeof(why)) == 0);
    CHECK(marvin_hw_bootee_check(got, sizeof(got), (uint16_t)(pid ^ 1), 1, gh, gl, why, sizeof(why)) != 0);
    CHECK(marvin_hw_bootee_check(got, sizeof(got), pid, 1, gh ^ 1, gl, why, sizeof(why)) != 0);
    CHECK(marvin_hw_bootee_check(got, sizeof(got) - 1, pid, 1, gh, gl, why, sizeof(why)) != 0);
    memcpy(bad, got, sizeof(bad));
    bad[0] = 0xc0;
    CHECK(marvin_hw_bootee_check(bad, sizeof(bad), pid, 1, gh, gl, why, sizeof(why)) != 0);
    memcpy(bad, got, sizeof(bad));
    memset(bad + MARVIN_HW_BOOTEE_GUID, 0xff, 8);
    CHECK(marvin_hw_bootee_check(bad, sizeof(bad), pid, 0, 0, 0, why, sizeof(why)) != 0);

    /* a failed I2C read in the middle stops the dump */
    fake_t g = {ee, 0, 0, 0x0800};
    CHECK(marvin_hw_bootee_dump(fake_xfer, &g, got, why, sizeof(why)) != 0 && g.bad == 0 &&
          g.reads == 0x0800 / 16 + 1);
}

int main(void)
{
    test_rules();
    test_guard();
    test_deluxe();
    static uint8_t e7[MARVIN_HW_BOOTEE_SIZE + 1], e5[MARVIN_HW_BOOTEE_SIZE + 1];
    size_t n7 = read_file("ee700.bin", e7, sizeof(e7)), n5 = read_file("ee500.bin", e5, sizeof(e5));
    int skip = n7 == 0 || n5 == 0;
    if (!skip) {
        CHECK(n7 == MARVIN_HW_BOOTEE_SIZE && n5 == MARVIN_HW_BOOTEE_SIZE);
        if (n7 == MARVIN_HW_BOOTEE_SIZE && n5 == MARVIN_HW_BOOTEE_SIZE) {
            test_dump_and_check("ee700.bin", 0x0212, e7);
            test_dump_and_check("ee500.bin", 0x0213, e5);
            test_code_check(e7, e5);
            /* the 500's GUID (marvin_hw_device.c, test_p1394: fb82ad03 128d3000) */
            CHECK(be32(e5 + MARVIN_HW_BOOTEE_GUID) == 0xfb82ad03u && be32(e5 + MARVIN_HW_BOOTEE_GUID + 4) == 0x128d3000u);
        }
        /* the 510 (round 13, optional file): checks as a 510 dump; its code is the 500's (only the PID byte,
         * the GUID and the serial area differ), so its op-80 code passes the check against ee700.bin */
        static uint8_t e10[MARVIN_HW_BOOTEE_SIZE + 1];
        if (read_file("ee510.bin", e10, sizeof(e10)) == MARVIN_HW_BOOTEE_SIZE) {
            test_dump_and_check("ee510.bin", 0x0223, e10);
            test_code_check(e7, e10);
            CHECK(!strcmp(marvin_hw_fx2ram_eeprom_name(0x0223), "ee510.bin"));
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
