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

/* ctest for marvin_hw_fx2ram.[ch]: C2 parsing on the real ee700.bin / ee500.bin, Intel HEX,
 * range / chunk rules, compare, and the hold / write / read / release sequence against a fake
 * FX2 that fails the test on any transfer a real one must never get. */

#include "marvin_hw_fx2ram.h"
#include "marvin_hw_fx2ram_files.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef FX2RAM_EEPROM_DIR
#define FX2RAM_EEPROM_DIR "docs/datasheets/fx2-eeprom"
#endif

/* docs/datasheets/ is git-ignored (vendor material, not redistributable): without the EEPROM dumps
 * these tests skip (ctest SKIP_RETURN_CODE 77) instead of failing. */
static int eeprom_dumps_missing(void)
{
    static const char *const names[] = {"ee500.bin", "ee700.bin"};
    for (unsigned i = 0; i < 2; i++) {
        char p[1024];
        snprintf(p, sizeof(p), "%s/%s", FX2RAM_EEPROM_DIR, names[i]);
        FILE *f = fopen(p, "rb");
        if (!f) {
            printf("SKIP: %s not found (docs/datasheets is not in git: vendor EEPROM dumps)\n", p);
            return 1;
        }
        fclose(f);
    }
    return 0;
}

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

static size_t read_file(const char *name, uint8_t *buf, size_t cap)
{
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", FX2RAM_EEPROM_DIR, name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("FAIL: cannot open %s\n", path);
        failures++;
        return 0;
    }
    size_t n = fread(buf, 1, cap, f);
    fclose(f);
    return n;
}

/* ------------------------------------------------------------------ fake FX2 */

typedef struct {
    uint8_t ram[0x10000];
    int cpucs;                 /* 1 = held */
    int violations;            /* transfers a real FX2 must never get from us */
    int out_calls, in_calls, cpucs_writes, version_calls;
    unsigned max_len;
    int fail_out_at, fail_in_at; /* call index to fail, -1 = never */
    int version_answers;       /* 0: f8 gets no answer */
    uint8_t version;
    int corrupt_at;            /* address whose read-back is flipped, -1 = none */
    uint8_t order[64];         /* 'H' hold, 'R' release, 'w' write, 'r' read */
    int norder;
} fake_t;

static void note(fake_t *f, char c)
{
    if (f->norder < 64 && (f->norder == 0 || f->order[f->norder - 1] != (uint8_t)c))
        f->order[f->norder++] = (uint8_t)c;
}

static int in_ram(uint32_t a, uint32_t n)
{
    return a + n <= 0x4000 || (a >= 0xE000 && a + n <= 0xE200);
}

static int fake_out(void *user, uint16_t addr, const uint8_t *data, uint16_t len)
{
    fake_t *f = user;
    if (f->out_calls++ == f->fail_out_at)
        return 1;
    if (len > f->max_len)
        f->max_len = len;
    if (addr == 0xE600) {
        if (len != 1 || data[0] > 1)
            f->violations++;
        f->cpucs = data[0] & 1;
        f->cpucs_writes++;
        note(f, data[0] ? 'H' : 'R');
        return 0;
    }
    if (!f->cpucs || !in_ram(addr, len) || (addr <= 0xE600 && addr + len > 0xE600))
        f->violations++;
    memcpy(f->ram + addr, data, len);
    note(f, 'w');
    return 0;
}

static int fake_in(void *user, uint16_t addr, uint8_t *data, uint16_t len)
{
    fake_t *f = user;
    if (f->in_calls++ == f->fail_in_at)
        return 1;
    if (len > f->max_len)
        f->max_len = len;
    if (!f->cpucs || (addr & 1) || !in_ram(addr, len))
        f->violations++;
    memcpy(data, f->ram + addr, len);
    if (f->corrupt_at >= addr && f->corrupt_at < addr + len)
        data[f->corrupt_at - addr] ^= 0xFF;
    note(f, 'r');
    return 0;
}

static int fake_version(void *user, uint8_t *ver)
{
    fake_t *f = user;
    f->version_calls++;
    if (f->cpucs || !f->version_answers)
        return 1;
    *ver = f->version;
    return 0;
}

static void fake_sleep(void *user, unsigned ms) { (void)user; (void)ms; }

static void fake_reset(fake_t *f)
{
    memset(f, 0, sizeof(*f));
    f->fail_out_at = f->fail_in_at = -1;
    f->corrupt_at = -1;
    f->version_answers = 1;
    f->version = 0x65;
}

static void session(marvin_hw_fx2ram_t *s, fake_t *f)
{
    marvin_hw_fx2ram_io_t io = { fake_out, fake_in, fake_version, fake_sleep, f };
    marvin_hw_fx2ram_init(s, &io, MARVIN_HW_FX2RAM_CODE_END_LP);
}

/* ------------------------------------------------------------------ tests */

static void test_c2(marvin_hw_fx2ram_image_t *img, marvin_hw_fx2ram_image_t *img5)
{
    static uint8_t ee[8192], ee5[8192];
    size_t n = read_file("ee700.bin", ee, sizeof(ee));
    size_t n5 = read_file("ee500.bin", ee5, sizeof(ee5));
    CHECK(n == 8192 && n5 == 8192);
    char why[200] = "";
    CHECK(marvin_hw_fx2ram_parse_c2(ee, n, MARVIN_HW_FX2RAM_CODE_END_LP, img, why, sizeof(why)) == 0);
    if (why[0])
        printf("  ee700: %s\n", why);
    CHECK(img->is_c2 && img->vid == 0x2304 && img->pid == 0x0212 && img->config == 0x41);
    CHECK(img->nrecords == 6);
    CHECK(img->has_cpucs && img->cpucs_value == 0x00);
    uint32_t first, end;
    marvin_hw_fx2ram_extent(img, 0, 0x10000, &first, &end);
    CHECK(first == 0x0000 && end == 0x15CD);   /* code 0x0000-0x15CC (5581 bytes) */
    CHECK(img->mem[0] == 0x02 && img->mem[1] == 0x0D && img->mem[2] == 0xDB); /* LJMP 0x0DDB */
    CHECK(img->mem[0x006A] == 0x12 && img->mem[0x0084] == 0xC8);
    CHECK(!img->used[0xE600]);
    unsigned used = 0;
    for (unsigned a = 0; a < 0x10000; a++)
        used += img->used[a];
    CHECK(used == 5581);

    CHECK(marvin_hw_fx2ram_parse_c2(ee5, n5, MARVIN_HW_FX2RAM_CODE_END_LP, img5, why, sizeof(why)) == 0);
    CHECK(img5->pid == 0x0213);
    marvin_hw_fx2ram_extent(img5, 0, 0x10000, &first, &end);
    CHECK(first == 0 && end == 0x15CD);
    unsigned diff = 0;
    for (unsigned a = 0; a < 0x10000; a++)
        diff += img->mem[a] != img5->mem[a];
    CHECK(diff == 2 && img5->mem[0x006A] == 0x13 && img5->mem[0x0084] == 0x96);

    /* segments: one run 0x0000-0x15CC */
    uint32_t pos = 0, len;
    uint16_t a;
    CHECK(marvin_hw_fx2ram_next_segment(img, &pos, &a, &len) == 1 && a == 0 && len == 0x15CD);
    CHECK(marvin_hw_fx2ram_next_segment(img, &pos, &a, &len) == 0);

    /* the original FX2's 8 KB still holds it */
    CHECK(marvin_hw_fx2ram_parse_c2(ee, n, MARVIN_HW_FX2RAM_CODE_END_FX2, img5, why, sizeof(why)) == 0);

    /* malformed: truncated, not C2, a record past the RAM, last record not CPUCS */
    marvin_hw_fx2ram_image_t *t = marvin_hw_fx2ram_image_new();
    CHECK(marvin_hw_fx2ram_parse_c2(ee, 0x500, MARVIN_HW_FX2RAM_CODE_END_LP, t, why, sizeof(why)) != 0);
    uint8_t c0[16] = { 0xC0, 0x04, 0x23 };
    CHECK(marvin_hw_fx2ram_parse_c2(c0, sizeof(c0), MARVIN_HW_FX2RAM_CODE_END_LP, t, why, sizeof(why)) != 0);
    static uint8_t bad[64];
    uint8_t hdr[8] = { 0xC2, 0x04, 0x23, 0x12, 0x02, 0, 0, 0x41 };
    memcpy(bad, hdr, 8);
    uint8_t r1[] = { 0x00, 0x04, 0x3F, 0xFE, 1, 2, 3, 4, 0x80, 0x01, 0xE6, 0x00, 0x00 }; /* 3ffe+4 crosses 0x4000 */
    memcpy(bad + 8, r1, sizeof(r1));
    CHECK(marvin_hw_fx2ram_parse_c2(bad, 8 + sizeof(r1), MARVIN_HW_FX2RAM_CODE_END_LP, t, why, sizeof(why)) != 0);
    uint8_t r2[] = { 0x00, 0x02, 0xE6, 0x00, 1, 0, 0x80, 0x01, 0xE6, 0x00, 0x00 };          /* data record to CPUCS */
    memcpy(bad + 8, r2, sizeof(r2));
    CHECK(marvin_hw_fx2ram_parse_c2(bad, 8 + sizeof(r2), MARVIN_HW_FX2RAM_CODE_END_LP, t, why, sizeof(why)) != 0);
    uint8_t r3[] = { 0x00, 0x02, 0x00, 0x00, 0x02, 0x00, 0x80, 0x01, 0xE6, 0x01, 0x00 };    /* last record not E600 */
    memcpy(bad + 8, r3, sizeof(r3));
    CHECK(marvin_hw_fx2ram_parse_c2(bad, 8 + sizeof(r3), MARVIN_HW_FX2RAM_CODE_END_LP, t, why, sizeof(why)) != 0);
    uint8_t r4[] = { 0x00, 0x02, 0x00, 0x00, 0x02, 0x00, 0x80, 0x01, 0xE6, 0x00, 0x00 };    /* fine */
    memcpy(bad + 8, r4, sizeof(r4));
    CHECK(marvin_hw_fx2ram_parse_c2(bad, 8 + sizeof(r4), MARVIN_HW_FX2RAM_CODE_END_LP, t, why, sizeof(why)) == 0);
    uint8_t r5[] = { 0x00, 0x02, 0x00, 0x00, 0x02, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00,
                     0x80, 0x01, 0xE6, 0x00, 0x00 };                                        /* overlap */
    memcpy(bad + 8, r5, sizeof(r5));
    CHECK(marvin_hw_fx2ram_parse_c2(bad, 8 + sizeof(r5), MARVIN_HW_FX2RAM_CODE_END_LP, t, why, sizeof(why)) != 0);
    free(t);
}

static const char *IHX =
    ":03000000020006F5\n"          /* 0000: LJMP 0006 */
    ":0400060075A0FF8062\n"         /* 0006: MOV P2,#FF, then a stray byte (never run) */
    ":02E00000AA551F\n"            /* E000: scratch AA 55 */
    ":00000001FF\n";

static void test_ihx(marvin_hw_fx2ram_image_t *img)
{
    char why[200] = "";
    int rc = marvin_hw_fx2ram_parse_ihx(IHX, strlen(IHX), MARVIN_HW_FX2RAM_CODE_END_LP, img, why, sizeof(why));
    if (rc)
        printf("  ihx: %s\n", why);
    CHECK(rc == 0);
    CHECK(!img->is_c2 && img->nrecords == 3);
    CHECK(img->used[0] && img->mem[0] == 0x02 && img->mem[2] == 0x06 && !img->used[3]);
    CHECK(img->used[0xE001] && img->mem[0xE001] == 0x55);
    uint32_t pos = 0, len;
    uint16_t a;
    CHECK(marvin_hw_fx2ram_next_segment(img, &pos, &a, &len) && a == 0 && len == 3);
    CHECK(marvin_hw_fx2ram_next_segment(img, &pos, &a, &len) && a == 6 && len == 4);
    CHECK(marvin_hw_fx2ram_next_segment(img, &pos, &a, &len) && a == 0xE000 && len == 2);
    CHECK(!marvin_hw_fx2ram_next_segment(img, &pos, &a, &len));

    marvin_hw_fx2ram_image_t *t = marvin_hw_fx2ram_image_new();
    const char *cases[] = {
        ":03000000020006F6\n:00000001FF\n",   /* checksum */
        ":03000000020006F5\n",                 /* no EOF */
        ":01E600000118\n:00000001FF\n",       /* CPUCS: a register, only hold / release write it */
        ":0140000000BF\n:00000001FF\n",       /* 0x4000: past the code RAM */
        ":02E1FF0000001E\n:00000001FF\n",     /* crosses 0xE200 */
        ":020000040001F9\n:00000001FF\n",     /* extended linear address 0001 */
        ":0100000002FD\n:0100000003FC\n:00000001FF\n", /* same byte, two values */
        "\xc2\x04\x23\x12\x02\x00\x00\x41",    /* a C2 EEPROM image is not hex */
        "",
    };
    for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        int r = marvin_hw_fx2ram_parse_ihx(cases[k], strlen(cases[k]), MARVIN_HW_FX2RAM_CODE_END_LP, t, why, sizeof(why));
        if (r == 0)
            printf("FAIL: ihx case %u accepted\n", k);
        failures += r == 0;
    }
    /* the 8 KB part refuses code above 0x1FFF */
    const char *hi = ":0120000002DD\n:00000001FF\n";
    CHECK(marvin_hw_fx2ram_parse_ihx(hi, strlen(hi), MARVIN_HW_FX2RAM_CODE_END_LP, t, why, sizeof(why)) == 0);
    CHECK(marvin_hw_fx2ram_parse_ihx(hi, strlen(hi), MARVIN_HW_FX2RAM_CODE_END_FX2, t, why, sizeof(why)) != 0);
    /* CRLF and a start-address record are fine */
    const char *crlf = ":03000000020006F5\r\n:0400000300000000F9\r\n:00000001FF\r\n";
    CHECK(marvin_hw_fx2ram_parse_ihx(crlf, strlen(crlf), MARVIN_HW_FX2RAM_CODE_END_LP, t, why, sizeof(why)) == 0);
    free(t);
}

static void test_rules(void)
{
    const uint16_t LP = MARVIN_HW_FX2RAM_CODE_END_LP;
    CHECK(marvin_hw_fx2ram_range_ok(LP, 0, 0x4000) == 0);
    CHECK(marvin_hw_fx2ram_range_ok(LP, 0x3FFF, 2) != 0);
    CHECK(marvin_hw_fx2ram_range_ok(LP, 0xE000, 0x200) == 0);
    CHECK(marvin_hw_fx2ram_range_ok(LP, 0xE1FF, 2) != 0);
    CHECK(marvin_hw_fx2ram_range_ok(LP, 0xE600, 1) != 0);  /* CPUCS: only via hold / release */
    CHECK(marvin_hw_fx2ram_range_ok(LP, 0xE200, 1) != 0);
    CHECK(marvin_hw_fx2ram_range_ok(LP, 0x4000, 1) != 0);
    CHECK(marvin_hw_fx2ram_range_ok(LP, 0, 0) != 0);
    CHECK(marvin_hw_fx2ram_range_ok(MARVIN_HW_FX2RAM_CODE_END_FX2, 0x2000, 1) != 0);

    uint16_t ca, cl;
    CHECK(marvin_hw_fx2ram_chunk(0, 0x15CD, 512, 0, &ca, &cl) == 0 && ca == 0 && cl == 512);
    CHECK(marvin_hw_fx2ram_chunk(0, 0x15CD, 512, 10, &ca, &cl) == 0 && ca == 0x1400 && cl == 0x1CD);
    CHECK(marvin_hw_fx2ram_chunk(0, 0x15CD, 512, 11, &ca, &cl) != 0);
    CHECK(marvin_hw_fx2ram_chunk(0, 10, 511, 0, &ca, &cl) != 0);  /* odd chunk refused */
    CHECK(marvin_hw_fx2ram_chunk(0, 10, 0, 0, &ca, &cl) != 0);

    CHECK(strcmp(marvin_hw_fx2ram_eeprom_name(0x0212), "ee700.bin") == 0);
    CHECK(strcmp(marvin_hw_fx2ram_eeprom_name(0x0213), "ee500.bin") == 0);
    CHECK(marvin_hw_fx2ram_eeprom_name(0x0206) == NULL);
    /* 510 / 710: their own dumps (ee500 / ee700 differ at least in the PID: C2 header and device
     * descriptor, so neither stands in); ee510.bin exists since round 13, ee710.bin not yet (the tools
     * then refuse with "not found", pointing at ee-dump) */
    CHECK(!strcmp(marvin_hw_fx2ram_eeprom_name(0x0223), "ee510.bin"));
    CHECK(!strcmp(marvin_hw_fx2ram_eeprom_name(0x0224), "ee710.bin"));
}

static void test_compare(const marvin_hw_fx2ram_image_t *img)
{
    static uint8_t dump[0x15CE];
    memcpy(dump, img->mem, sizeof(dump));
    marvin_hw_fx2ram_cmp_t c;
    marvin_hw_fx2ram_diff_t d[4];
    CHECK(marvin_hw_fx2ram_compare(img, 0, dump, sizeof(dump), NULL, 0, d, 4, &c) == 0);
    CHECK(c.compared == 5581 && c.mismatches == 0 && c.missing == 0);
    dump[0x0121] = 0x07;   /* HISPEED patched the FS config type */
    CHECK(marvin_hw_fx2ram_compare(img, 0, dump, sizeof(dump), NULL, 0, d, 4, &c) != 0);
    CHECK(marvin_hw_fx2ram_compare(img, 0, dump, sizeof(dump), marvin_hw_fx2ram_vendor_volatile,
                                   marvin_hw_fx2ram_vendor_volatile_count, d, 4, &c) == 0);
    CHECK(c.mismatches == 1 && c.unexpected == 0 && c.ndiffs == 1 && d[0].addr == 0x0121 && d[0].expected &&
          d[0].want == 0x02 && d[0].got == 0x07);
    for (int k = 0; k < 6; k++)
        dump[0x500 + k] ^= 1;
    CHECK(marvin_hw_fx2ram_compare(img, 0, dump, sizeof(dump), marvin_hw_fx2ram_vendor_volatile,
                                   marvin_hw_fx2ram_vendor_volatile_count, d, 4, &c) != 0);
    CHECK(c.mismatches == 7 && c.unexpected == 6 && c.ndiffs == 4 && d[1].addr == 0x500 && !d[1].expected);
    /* a dump that covers only part of the image */
    CHECK(marvin_hw_fx2ram_compare(img, 0x1000, img->mem + 0x1000, 0x100, NULL, 0, NULL, 0, &c) == 0);
    CHECK(c.compared == 0x100 && c.missing == 5581 - 0x100);
}

static void test_session(const marvin_hw_fx2ram_image_t *vendor, const marvin_hw_fx2ram_image_t *ihx)
{
    static fake_t f;
    marvin_hw_fx2ram_t s;
    marvin_hw_fx2ram_report_t rep;
    uint8_t buf[16] = { 0x02 };

    /* the CPUCS rule: no RAM access before hold, none after release */
    fake_reset(&f);
    session(&s, &f);
    CHECK(marvin_hw_fx2ram_write(&s, 0, buf, 4) == MARVIN_HW_FX2RAM_ERR_NOT_HELD);
    CHECK(marvin_hw_fx2ram_read(&s, 0, buf, 4) == MARVIN_HW_FX2RAM_ERR_NOT_HELD);
    CHECK(marvin_hw_fx2ram_release(&s) == MARVIN_HW_FX2RAM_ERR_NOT_HELD);
    CHECK(f.out_calls == 0 && f.in_calls == 0);
    CHECK(marvin_hw_fx2ram_hold(&s) == 0 && f.cpucs == 1);
    CHECK(marvin_hw_fx2ram_write(&s, 0xE600, buf, 1) == MARVIN_HW_FX2RAM_ERR_RANGE);
    CHECK(marvin_hw_fx2ram_write(&s, 0xE5FF, buf, 2) == MARVIN_HW_FX2RAM_ERR_RANGE);
    CHECK(marvin_hw_fx2ram_write(&s, 0x3FFE, buf, 4) == MARVIN_HW_FX2RAM_ERR_RANGE);
    CHECK(marvin_hw_fx2ram_write(&s, 0x8000, buf, 1) == MARVIN_HW_FX2RAM_ERR_RANGE);
    CHECK(marvin_hw_fx2ram_read(&s, 1, buf, 4) == MARVIN_HW_FX2RAM_ERR_ALIGN);
    CHECK(marvin_hw_fx2ram_write(&s, 0x100, buf, 4) == 0);
    CHECK(marvin_hw_fx2ram_read(&s, 0x100, buf + 8, 4) == 0 && buf[8] == 0x02);
    /* a second session in this process cannot hold meanwhile */
    static fake_t f2;
    marvin_hw_fx2ram_t s2;
    fake_reset(&f2);
    session(&s2, &f2);
    CHECK(marvin_hw_fx2ram_hold(&s2) == MARVIN_HW_FX2RAM_ERR_BUSY && f2.out_calls == 0);
    CHECK(marvin_hw_fx2ram_release(&s) == 0 && f.cpucs == 0);
    CHECK(marvin_hw_fx2ram_write(&s, 0x100, buf, 4) == MARVIN_HW_FX2RAM_ERR_NOT_HELD);
    CHECK(marvin_hw_fx2ram_hold(&s2) == 0 && marvin_hw_fx2ram_release(&s2) == 0);
    CHECK(f.violations == 0);
    /* re-review: a failed CPUCS = 0 write keeps `held` (retry possible), a later release works */
    fake_reset(&f);
    session(&s, &f);
    CHECK(marvin_hw_fx2ram_hold(&s) == 0 && f.cpucs == 1);
    f.fail_out_at = f.out_calls;
    CHECK(marvin_hw_fx2ram_release(&s) != 0 && f.cpucs == 1);
    CHECK(marvin_hw_fx2ram_write(&s, 0x100, buf, 4) == 0);        /* still held: access allowed */
    CHECK(marvin_hw_fx2ram_release(&s) == 0 && f.cpucs == 0);
    CHECK(marvin_hw_fx2ram_release(&s) == MARVIN_HW_FX2RAM_ERR_NOT_HELD);
    CHECK(f.violations == 0);

    /* step 1: verify against a unit running the vendor image (FS config type patched to 07) */
    fake_reset(&f);
    memcpy(f.ram, vendor->mem, 0x4000);
    f.ram[0x0121] = 0x07;
    session(&s, &f);
    CHECK(marvin_hw_fx2ram_verify(&s, vendor, marvin_hw_fx2ram_vendor_volatile,
                                  marvin_hw_fx2ram_vendor_volatile_count, 0x65, &rep) == 0);
    CHECK(rep.first == 0 && rep.end == 0x15CD && rep.cmp.compared == 5581 && rep.cmp.missing == 0);
    CHECK(rep.cmp.mismatches == 1 && rep.cmp.unexpected == 0);
    CHECK(rep.released && rep.version_ok && rep.version == 0x65);
    CHECK(f.cpucs == 0 && f.cpucs_writes == 2 && f.violations == 0 && f.max_len <= 512);
    CHECK(f.norder == 3 && !memcmp(f.order, "HrR", 3));   /* read-only: no write at all */
    CHECK(f.in_calls == 11);                              /* 0x15CD bytes in 512-byte reads */
    for (unsigned a = 0; a < 0x4000; a++)
        if (f.ram[a] != (a == 0x0121 ? 0x07 : vendor->mem[a])) { CHECK(0); break; }

    /* verify: a real difference fails, the CPU is still released */
    fake_reset(&f);
    memcpy(f.ram, vendor->mem, 0x4000);
    f.ram[0x0800] ^= 0x40;
    session(&s, &f);
    CHECK(marvin_hw_fx2ram_verify(&s, vendor, marvin_hw_fx2ram_vendor_volatile,
                                  marvin_hw_fx2ram_vendor_volatile_count, 0x65, &rep) == MARVIN_HW_FX2RAM_ERR_MISMATCH);
    CHECK(rep.released && f.cpucs == 0 && rep.cmp.unexpected == 1 && rep.diffs[0].addr == 0x0800);

    /* verify: a read fails mid-way -> still released, error reported */
    fake_reset(&f);
    memcpy(f.ram, vendor->mem, 0x4000);
    f.fail_in_at = 3;
    session(&s, &f);
    CHECK(marvin_hw_fx2ram_verify(&s, vendor, NULL, 0, -1, &rep) == MARVIN_HW_FX2RAM_ERR_IO);
    CHECK(rep.released && f.cpucs == 0);

    /* verify: no f8 answer afterwards */
    fake_reset(&f);
    memcpy(f.ram, vendor->mem, 0x4000);
    f.version_answers = 0;
    session(&s, &f);
    CHECK(marvin_hw_fx2ram_verify(&s, vendor, NULL, 0, 0x65, &rep) == MARVIN_HW_FX2RAM_ERR_NO_ANSWER);
    CHECK(f.version_calls == 5);

    /* steps 2-3: load a small ihx image */
    fake_reset(&f);
    memcpy(f.ram, vendor->mem, 0x4000);
    f.version = 0x80;
    session(&s, &f);
    CHECK(marvin_hw_fx2ram_load(&s, ihx, -1, &rep) == 0);
    CHECK(f.violations == 0 && f.cpucs == 0 && rep.released && rep.version_ok && rep.version == 0x80);
    CHECK(f.order[0] == 'H' && f.order[f.norder - 1] == 'R');
    CHECK(f.ram[0] == 0x02 && f.ram[2] == 0x06 && f.ram[0xE000] == 0xAA && f.ram[3] == vendor->mem[3]);
    CHECK(rep.cmp.compared == 9 && rep.cmp.mismatches == 0);
    /* expected version differs */
    fake_reset(&f);
    session(&s, &f);
    CHECK(marvin_hw_fx2ram_load(&s, ihx, 0x81, &rep) == MARVIN_HW_FX2RAM_ERR_MISMATCH);

    /* load: a write fails -> stays HELD, never runs half-written code */
    fake_reset(&f);
    f.fail_out_at = 2;   /* 0 = CPUCS, 1 = first segment, 2 = second */
    session(&s, &f);
    CHECK(marvin_hw_fx2ram_load(&s, ihx, -1, &rep) == MARVIN_HW_FX2RAM_ERR_IO);
    CHECK(!rep.released && f.cpucs == 1 && s.held);
    CHECK(marvin_hw_fx2ram_release(&s) == 0);  /* the session can still be released explicitly */

    /* load: read-back differs -> stays held */
    fake_reset(&f);
    f.corrupt_at = 7;
    session(&s, &f);
    CHECK(marvin_hw_fx2ram_load(&s, ihx, -1, &rep) == MARVIN_HW_FX2RAM_ERR_MISMATCH);
    CHECK(!rep.released && f.cpucs == 1 && rep.cmp.unexpected == 1 && rep.diffs[0].addr == 7);
    marvin_hw_fx2ram_release(&s);

    /* load: no reset vector -> refused before the CPU is touched */
    marvin_hw_fx2ram_image_t *nov = marvin_hw_fx2ram_image_new();
    nov->used[0x10] = 1;
    nov->mem[0x10] = 0x22;
    fake_reset(&f);
    session(&s, &f);
    CHECK(marvin_hw_fx2ram_load(&s, nov, -1, &rep) == MARVIN_HW_FX2RAM_ERR_PARSE && f.out_calls == 0);
    /* load: an image byte outside the RAM (built by hand, the parsers refuse it) -> refused, untouched */
    nov->used[0] = 1;
    nov->mem[0] = 0x02;
    nov->used[0xE600] = 1;
    CHECK(marvin_hw_fx2ram_load(&s, nov, -1, &rep) == MARVIN_HW_FX2RAM_ERR_RANGE && f.out_calls == 0);
    free(nov);

    /* load of the vendor image itself into an 8 KB part, larger chunk */
    fake_reset(&f);
    session(&s, &f);
    s.code_end = MARVIN_HW_FX2RAM_CODE_END_FX2;
    s.chunk = 4096;
    CHECK(marvin_hw_fx2ram_load(&s, vendor, 0x65, &rep) == 0);
    CHECK(f.violations == 0 && f.max_len == 4096 && !memcmp(f.ram, vendor->mem, 0x15CD));

    /* dump */
    fake_reset(&f);
    memcpy(f.ram, vendor->mem, 0x4000);
    session(&s, &f);
    static uint8_t d[0x4000];
    CHECK(marvin_hw_fx2ram_dump(&s, 0, d, sizeof(d)) == 0 && !memcmp(d, vendor->mem, 0x15CD));
    CHECK(f.cpucs == 0 && f.violations == 0 && f.in_calls == 32);
    CHECK(marvin_hw_fx2ram_dump(&s, 0, d, 0x4001) == MARVIN_HW_FX2RAM_ERR_RANGE);
    CHECK(marvin_hw_fx2ram_dump(&s, 1, d, 2) == MARVIN_HW_FX2RAM_ERR_ALIGN);
}

/* ------------------------------------------------------------------ after the release */

/* A unit on a time line (ms, advanced by the sleeps): off the bus from t_leave to t_back, then
 * under address new_addr; the firmware answers f8 from t_fw on. t_leave < 0: never leaves. */
typedef struct {
    unsigned now;
    int t_leave, t_back, t_fw;
    int old_addr, new_addr;
    int handle_new;            /* the current handle was opened after t_back */
    int reopens, reopen_fail_until, versions, old_alive_calls;
} unit_t;

static int u_gone(const unit_t *u) { return u->t_leave >= 0 && (int)u->now >= u->t_leave && (int)u->now < u->t_back; }
static int u_renumd(const unit_t *u) { return u->t_leave >= 0 && (int)u->now >= u->t_back; }

static int u_present(void *user, int *addr)
{
    unit_t *u = user;
    if (u_gone(u))
        return 0;
    *addr = u_renumd(u) ? u->new_addr : u->old_addr;
    return 1;
}

static int u_old_alive(void *user)
{
    unit_t *u = user;
    u->old_alive_calls++;
    return !(u->t_leave >= 0 && (int)u->now >= u->t_leave);
}

static int u_reopen(void *user)
{
    unit_t *u = user;
    u->reopens++;
    if (u_gone(u) || (int)u->now < u->reopen_fail_until)
        return 1;
    u->handle_new = 1;
    return 0;
}

static int u_version(void *user, uint8_t *v)
{
    unit_t *u = user;
    u->versions++;
    /* the old handle dies when the unit leaves; a new one works once the firmware is up */
    if (u->t_leave >= 0 && (int)u->now >= u->t_leave && !u->handle_new)
        return 1;
    if ((int)u->now < u->t_fw)
        return 1;
    *v = 0x65;
    return 0;
}

static void u_sleep(void *user, unsigned ms) { ((unit_t *)user)->now += ms; }

static void test_wait_back(const marvin_hw_fx2ram_image_t *vendor)
{
    marvin_hw_fx2ram_back_t b;
    unit_t u;
    marvin_hw_fx2ram_back_io_t io = { u_present, u_old_alive, u_reopen, u_version, u_sleep, &u };

    /* as measured: gone ~0.3 s after the release, back after ~3 s under a new address */
    memset(&u, 0, sizeof(u));
    u.t_leave = 300; u.t_back = 3000; u.t_fw = 3100; u.old_addr = 5; u.new_addr = 6;
    CHECK(marvin_hw_fx2ram_wait_back(&io, 5, 10000, 4000, 250, &b) == MARVIN_HW_FX2RAM_OK);
    CHECK(b.back && b.reenumerated && b.seen_gone && b.reopened && b.version_ok && b.version == 0x65);
    CHECK(b.waited_ms >= 3100 && b.waited_ms <= 3500);

    /* back under the same address, never seen gone (the poll missed it): the dead old handle tells */
    memset(&u, 0, sizeof(u));
    u.t_leave = 100; u.t_back = 200; u.t_fw = 1000; u.old_addr = u.new_addr = 5;
    CHECK(marvin_hw_fx2ram_wait_back(&io, 5, 10000, 4000, 250, &b) == MARVIN_HW_FX2RAM_OK);
    CHECK(b.back && b.reenumerated && !b.seen_gone && b.waited_ms < 4000);

    /* the re-open fails at first (the OS has not finished): retried */
    memset(&u, 0, sizeof(u));
    u.t_leave = 300; u.t_back = 2000; u.t_fw = 2000; u.old_addr = 5; u.new_addr = 7; u.reopen_fail_until = 2600;
    CHECK(marvin_hw_fx2ram_wait_back(&io, 5, 10000, 4000, 250, &b) == MARVIN_HW_FX2RAM_OK);
    CHECK(b.back && b.reenumerated && u.reopens >= 2 && b.waited_ms >= 2600);

    /* no re-enumeration: the old handle answers, probed only after the grace time */
    memset(&u, 0, sizeof(u));
    u.t_leave = -1; u.t_fw = 0; u.old_addr = u.new_addr = 5;
    CHECK(marvin_hw_fx2ram_wait_back(&io, 5, 10000, 4000, 250, &b) == MARVIN_HW_FX2RAM_OK);
    CHECK(b.back && !b.reenumerated && !b.reopened && u.reopens == 0 && b.waited_ms == 4000);

    /* never comes back: bounded */
    memset(&u, 0, sizeof(u));
    u.t_leave = 300; u.t_back = 1000000; u.t_fw = 0; u.old_addr = 5; u.new_addr = 6;
    CHECK(marvin_hw_fx2ram_wait_back(&io, 5, 10000, 4000, 250, &b) == MARVIN_HW_FX2RAM_ERR_NO_ANSWER);
    CHECK(!b.back && b.seen_gone && b.waited_ms == 10000);

    /* back on the bus but the firmware never answers: bounded, re-opened each round */
    memset(&u, 0, sizeof(u));
    u.t_leave = 300; u.t_back = 2000; u.t_fw = 1000000; u.old_addr = 5; u.new_addr = 6;
    CHECK(marvin_hw_fx2ram_wait_back(&io, 5, 10000, 4000, 250, &b) == MARVIN_HW_FX2RAM_ERR_NO_ANSWER);
    CHECK(!b.back && b.reenumerated && u.reopens > 10);
    CHECK(marvin_hw_fx2ram_wait_back(NULL, 5, 10000, 4000, 250, &b) == MARVIN_HW_FX2RAM_ERR_ARG);

    /* fx2-verify's split: the compare runs with no f8 probe on the old handle (io.version NULL),
     * so a matching RAM is OK on its own; the re-enumeration is followed separately */
    static fake_t f;
    marvin_hw_fx2ram_t s;
    marvin_hw_fx2ram_report_t rep;
    fake_reset(&f);
    memcpy(f.ram, vendor->mem, 0x4000);
    f.ram[0x0121] = 0x07;
    f.version_answers = 0;                 /* the old handle is dead after the release */
    marvin_hw_fx2ram_io_t fio = { fake_out, fake_in, NULL, fake_sleep, &f };
    marvin_hw_fx2ram_init(&s, &fio, MARVIN_HW_FX2RAM_CODE_END_LP);
    CHECK(marvin_hw_fx2ram_verify(&s, vendor, marvin_hw_fx2ram_vendor_volatile, marvin_hw_fx2ram_vendor_volatile_count,
                                  -1, &rep) == MARVIN_HW_FX2RAM_OK);
    CHECK(rep.released && !rep.version_ok && f.version_calls == 0 && rep.cmp.unexpected == 0);
    /* with the probe on the old handle (the old behaviour) the same unit is a false failure */
    session(&s, &f);
    CHECK(marvin_hw_fx2ram_verify(&s, vendor, marvin_hw_fx2ram_vendor_volatile, marvin_hw_fx2ram_vendor_volatile_count,
                                  -1, &rep) == MARVIN_HW_FX2RAM_ERR_NO_ANSWER);
}

int main(void)
{
    if (eeprom_dumps_missing())
        return 77;
    marvin_hw_fx2ram_image_t *img = marvin_hw_fx2ram_image_new(), *img5 = marvin_hw_fx2ram_image_new(),
                            *ihx = marvin_hw_fx2ram_image_new();
    if (!img || !img5 || !ihx)
        return 2;
    test_rules();
    test_c2(img, img5);
    test_ihx(ihx);
    test_compare(img);
    test_session(img, ihx);
    test_wait_back(img);
    free(img);
    free(img5);
    free(ihx);
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
