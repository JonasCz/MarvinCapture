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

/* Image identity (src/core/marvin_images.h): SHA-256 known answers; the manifest check against a test
 * table (right hash accepted, wrong hash refused with the clear message, another design's image
 * refused, an unknown design refused, FX2 entries never match a bitstream); the built-in manifest
 * against the embedded FX2 images, and against the .rbf files when they are built here (they are
 * gitignored: those checks are skipped without them). */

#include "marvin_images.h"
#include "marvin_sha256.h"
#include "marvin_hw_fx2fw.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef MARVIN_SOURCE_DIR
#define MARVIN_SOURCE_DIR "."
#endif

static int failures;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL line %d: %s (%s)\n", __LINE__, what, #c); failures++; } } while (0)

static void test_sha256(void)
{
    char hex[65];
    marvin_sha256_hex("", 0, hex);
    CHECK(!strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"), "sha256 empty");
    marvin_sha256_hex("abc", 3, hex);
    CHECK(!strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "sha256 abc");
    const char *m = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    marvin_sha256_hex(m, strlen(m), hex);
    CHECK(!strcmp(hex, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"), "sha256 448 bits");
    /* one million 'a', fed in uneven pieces */
    static char a[1000000];
    memset(a, 'a', sizeof(a));
    marvin_sha256_t s;
    uint8_t d[32];
    marvin_sha256_init(&s);
    size_t off = 0, step = 1;
    while (off < sizeof(a)) {
        size_t k = step < sizeof(a) - off ? step : sizeof(a) - off;
        marvin_sha256_update(&s, a + off, k);
        off += k;
        step = step * 3 % 997 + 1;
    }
    marvin_sha256_final(&s, d);
    marvin_sha256_to_hex(d, hex);
    CHECK(!strcmp(hex, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"), "sha256 1M a");
    printf("ok: SHA-256 known answers\n");
}

/* three fake bitstreams and their table */
static uint8_t img_dv[100], img_dv2[100], img_acap[100], img_bad[100];
static char h_dv[65], h_dv2[65], h_acap[65], h_fx2[65];
static marvin_image_entry_t tab[4];

static void make_table(void)
{
    for (int i = 0; i < 100; i++) {
        img_dv[i] = (uint8_t)i;
        img_dv2[i] = (uint8_t)(i * 7);
        img_acap[i] = (uint8_t)(255 - i);
        img_bad[i] = (uint8_t)i;
    }
    img_bad[50] ^= 1;   /* the dv image with one bit flipped: a rebuild, a stale file */
    marvin_sha256_hex(img_dv, 100, h_dv);
    marvin_sha256_hex(img_dv2, 100, h_dv2);
    marvin_sha256_hex(img_acap, 100, h_acap);
    marvin_sha256_hex(img_acap, 100, h_fx2);
    tab[0] = (marvin_image_entry_t){ "dv", MARVIN_IMAGE_FPGA, 0x1, "fpga/dv/out/dv.rbf", 100, h_dv, 30, 1 };
    tab[1] = (marvin_image_entry_t){ "dv_alt", MARVIN_IMAGE_FPGA, 0x1, "fpga/dv/out/dv_alt.rbf", 100, h_dv2, 30, 1 };
    tab[2] = (marvin_image_entry_t){ "acap", MARVIN_IMAGE_FPGA, 0x2, "fpga/acap/out/acap.rbf", 100, h_acap, 48, 0 };
    /* an FX2 image with the same bytes as acap: never taken for a bitstream */
    tab[3] = (marvin_image_entry_t){ "fx2", MARVIN_IMAGE_FX2FW, 0, "src/core/fx2fw_images/x.c", 100, h_fx2, 0, 0 };
}

static void test_verify_table(void)
{
    make_table();
    const marvin_image_entry_t *m = NULL;
    char why[600];

    /* right hash accepted */
    CHECK(marvin_image_verify_in(tab, 4, "dv.rbf", 0x1, img_dv, 100, &m, why, sizeof(why)) == MARVIN_IMAGE_OK &&
          m == &tab[0], "dv accepted as dv");
    CHECK(marvin_image_verify_in(tab, 4, "x.rbf", 0x1, img_dv2, 100, &m, why, sizeof(why)) == MARVIN_IMAGE_OK &&
          m == &tab[1], "the second dv image accepted as dv");
    CHECK(marvin_image_verify_in(tab, 4, "x.rbf", 0, img_acap, 100, &m, why, sizeof(why)) == MARVIN_IMAGE_OK &&
          m == &tab[2] && m->design == 0x2, "design 0: any listed image, its design from the manifest");

    /* wrong hash refused, with the clear message */
    CHECK(marvin_image_verify_in(tab, 4, "fpga/dv/out/dv.rbf", 0x1, img_bad, 100, &m, why, sizeof(why)) ==
          MARVIN_IMAGE_NOT_LISTED && m == NULL, "a changed dv image refused");
    char hbad[65];
    marvin_sha256_hex(img_bad, 100, hbad);
    char want[400];
    snprintf(want, sizeof(want), "fpga/dv/out/dv.rbf: not the dv bitstream this build of MarvinCapture ships "
             "(sha256 %.16s..., expected %.16s... (dv.rbf) or %.16s... (dv_alt.rbf)). Rebuild or reinstall.",
             hbad, h_dv, h_dv2);
    CHECK(!strcmp(why, want), "the message names the file, the design, both hashes and what to do");
    if (strcmp(why, want))
        printf("  got:  %s\n  want: %s\n", why, want);
    CHECK(marvin_image_verify_in(tab, 4, "a.rbf", 0x1, img_dv, 99, &m, why, sizeof(why)) == MARVIN_IMAGE_NOT_LISTED,
          "a truncated image refused");
    CHECK(marvin_image_verify_in(tab, 4, "a.rbf", 0, img_bad, 100, &m, why, sizeof(why)) == MARVIN_IMAGE_NOT_LISTED &&
          strstr(why, "not a bitstream this build of MarvinCapture ships") && strstr(why, "Rebuild or reinstall."),
          "design 0: an unlisted image refused");
    /* a short buffer: truncated, still terminated */
    char small[40];
    CHECK(marvin_image_verify_in(tab, 4, "fpga/dv/out/dv.rbf", 0x1, img_bad, 100, NULL, small, sizeof(small)) ==
          MARVIN_IMAGE_NOT_LISTED && strlen(small) == sizeof(small) - 1, "message truncated safely");
    CHECK(marvin_image_verify_in(tab, 4, "a.rbf", 0x1, img_bad, 100, NULL, NULL, 0) == MARVIN_IMAGE_NOT_LISTED,
          "no message buffer");

    /* another design's image */
    CHECK(marvin_image_verify_in(tab, 4, "acap.rbf", 0x1, img_acap, 100, &m, why, sizeof(why)) ==
          MARVIN_IMAGE_OTHER_DESIGN && m == NULL && strstr(why, "acap.rbf: not the dv bitstream: it is the acap image acap"),
          "acap loaded as dv refused, naming what it is");

    /* unknown design */
    CHECK(marvin_image_verify_in(tab, 4, "x.rbf", 0x7, img_bad, 100, &m, why, sizeof(why)) == MARVIN_IMAGE_UNKNOWN_DESIGN &&
          !strcmp(why, "x.rbf: this build of MarvinCapture ships no bitstream for design 7"),
          "a design with no listed bitstream refused");
    CHECK(marvin_image_verify_in(tab, 4, "x.rbf", 0x3, img_bad, 100, &m, why, sizeof(why)) == MARVIN_IMAGE_UNKNOWN_DESIGN &&
          strstr(why, "ships no aplay bitstream"), "aplay not in this table");

    /* FX2 entries never match a bitstream */
    marvin_image_entry_t only_fx2 = tab[3];
    CHECK(marvin_image_verify_in(&only_fx2, 1, "x.rbf", 0, img_acap, 100, &m, why, sizeof(why)) == MARVIN_IMAGE_NOT_LISTED,
          "an FX2 image's hash is not a bitstream");

    CHECK(!strcmp(marvin_image_design_name(1), "dv") && marvin_image_design_name(0xe) == NULL &&
          marvin_image_design_name(9) == NULL, "design names");
    printf("ok: manifest check against a test table\n");
}

static int file_bytes(const char *path, uint8_t **out, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    *out = malloc(n > 0 ? (size_t)n : 1);
    *len = fread(*out, 1, (size_t)n, f);
    fclose(f);
    return 0;
}

static void test_builtin_manifest(void)
{
    unsigned nfpga = 0, nfx2 = 0, present = 0;
    for (unsigned i = 0; i < marvin_images_manifest_count; i++) {
        const marvin_image_entry_t *e = &marvin_images_manifest[i];
        CHECK(strlen(e->sha256) == 64 && strspn(e->sha256, "0123456789abcdef") == 64, "hash is 64 hex digits");
        CHECK(marvin_image_find(e->kind, e->name) == e, "names are unique per kind");
        if (e->kind == MARVIN_IMAGE_FX2FW) {
            nfx2++;
            continue;
        }
        nfpga++;
        CHECK(marvin_image_design_name(e->design) != NULL, "every listed bitstream has a known design");
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s", MARVIN_SOURCE_DIR, e->file);
        uint8_t *data;
        size_t len;
        if (file_bytes(path, &data, &len) != 0)
            continue;   /* not built here */
        char hex[65];
        marvin_sha256_hex(data, len, hex);
        if (strcmp(hex, e->sha256) || len != e->size) {
            /* the ctest images_manifest_current reports a stale manifest; here only the C side */
            printf("note: %s differs from the manifest (rebuilt? python3 -I scripts/images-manifest.py)\n", e->file);
            free(data);
            continue;
        }
        present++;
        const marvin_image_entry_t *m = NULL;
        char why[600];
        CHECK(marvin_image_verify_file(path, e->design, &m, why, sizeof(why)) == MARVIN_IMAGE_OK && m &&
              !strcmp(m->sha256, e->sha256), "a built image is accepted as its design");
        unsigned other = e->design == 0x1 ? 0x2 : 0x1;
        CHECK(marvin_image_verify_file(path, other, &m, why, sizeof(why)) == MARVIN_IMAGE_OTHER_DESIGN,
              "and refused as another design");
        /* one byte changed: refused, naming the file */
        data[len / 2] ^= 0x40;
        CHECK(marvin_image_verify(path, e->design, data, len, &m, why, sizeof(why)) == MARVIN_IMAGE_NOT_LISTED &&
              strstr(why, path) && strstr(why, "this build of MarvinCapture ships") &&
              strstr(why, "Rebuild or reinstall."), "a changed image refused with the message");
        free(data);
    }
    char why[200];
    CHECK(marvin_image_verify_file(MARVIN_SOURCE_DIR "/no/such/file.rbf", 0x1, NULL, why, sizeof(why)) ==
          MARVIN_IMAGE_UNREADABLE && strstr(why, "cannot read"), "a missing file");

    /* every embedded FX2 image is listed with its hash */
    int nemb = 0;
    static const struct { const char *name; int board, variant; } fx[] = {
        { "marvin56-minimal", MARVIN_HW_FX2FW_BOARD_MARVIN56, MARVIN_HW_FX2FW_MINIMAL },
        { "marvin56-full", MARVIN_HW_FX2FW_BOARD_MARVIN56, MARVIN_HW_FX2FW_FULL },
        { "deluxe-minimal", MARVIN_HW_FX2FW_BOARD_DELUXE, MARVIN_HW_FX2FW_MINIMAL },
        { "deluxe-full", MARVIN_HW_FX2FW_BOARD_DELUXE, MARVIN_HW_FX2FW_FULL },
    };
    for (unsigned i = 0; i < sizeof(fx) / sizeof(fx[0]); i++) {
        const marvin_hw_fx2fw_blob_t *b = marvin_hw_fx2fw_embedded(fx[i].board, fx[i].variant);
        if (!b)
            continue;
        nemb++;
        const marvin_image_entry_t *e = marvin_image_find(MARVIN_IMAGE_FX2FW, fx[i].name);
        char hex[65];
        marvin_sha256_hex(b->data, b->len, hex);
        CHECK(e && e->size == b->len && !strcmp(e->sha256, hex), "embedded FX2 image listed with its hash");
    }
    CHECK(nemb == 0 || (int)nfx2 == nemb, "every embedded FX2 image is in the manifest");
    printf("ok: built-in manifest: %u bitstreams (%u built here and checked), %u FX2 images (%d embedded)\n", nfpga,
           present, nfx2, nemb);
}

int main(void)
{
    test_sha256();
    test_verify_table();
    test_builtin_manifest();
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("all image manifest tests passed\n");
    return 0;
}
