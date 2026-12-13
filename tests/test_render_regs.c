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

/* Analog playout, the pure parts of pinnacle_render.c: the encoder's register image (defaults =
 * the vendor's writes), the FPGA format register, the EP 0x02 frame layout and the audio per
 * frame. Hardware-free. */

#include "../src/core/pinnacle_render.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures;

#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); printf("\n"); g_failures++; } } while (0)

static void regs(const pinnacle_render_config_t *c, uint8_t *r) { pinnacle_adv717x_regs(c, r); }

int main(void)
{
    pinnacle_render_config_t c;
    uint8_t r[PINNACLE_ADV717X_REGS];

    /* PAL default: the vendor's MR0 standard 1 with the PAL low-pass luma filter (datasheet
     * table: MR0 0x05), all DACs on (0x10), Y/CVBS/C (MR3 0x08), no pedestal, subordinate mode 0
     * with BLANK enabled, FSC 0x2A098ACB */
    pinnacle_render_config_defaults(&c);
    CHECK(pinnacle_render_config_check(&c) == NULL, "defaults rejected");
    regs(&c, r);
    CHECK(r[0x00] == 0x05, "PAL MR0 %02x", r[0x00]);
    CHECK(r[0x01] == 0x10, "PAL MR1 %02x", r[0x01]);
    CHECK(r[0x02] == 0x00, "PAL MR2 %02x", r[0x02]);
    CHECK(r[0x03] == 0x08, "PAL MR3 %02x", r[0x03]);
    CHECK(r[0x04] == 0x00, "PAL MR4 %02x", r[0x04]);
    CHECK(r[0x07] == 0x08, "PAL TR0 (BLANK input off, as the vendor leaves it) %02x", r[0x07]);
    CHECK(r[0x09] == 0xcb && r[0x0a] == 0x8a && r[0x0b] == 0x09 && r[0x0c] == 0x2a, "PAL FSC");
    CHECK(pinnacle_render_format_reg(&c) == 0x00, "PAL tff format %02x", pinnacle_render_format_reg(&c));
    CHECK(pinnacle_render_frame_bytes(&c) == 829448, "PAL frame bytes");
    CHECK(pinnacle_render_audio_samples(&c, 0) == 1920 && pinnacle_render_audio_samples(&c, 99) == 1920,
          "PAL audio per frame");

    /* NTSC-M: standard 0, pedestal on, FSC 0x21F07C1E, 525-line format bit; NTSC-J without pedestal */
    c.standard = PINNACLE_STD_NTSC;
    c.height = 480;
    c.bottom_field_first = 1;
    CHECK(pinnacle_render_config_check(&c) == NULL, "NTSC rejected");
    regs(&c, r);
    CHECK(r[0x00] == 0x00, "NTSC MR0 %02x", r[0x00]);
    CHECK(r[0x04] == 0x10, "NTSC MR4 %02x", r[0x04]);
    CHECK(r[0x09] == 0x1e && r[0x0a] == 0x7c && r[0x0b] == 0xf0 && r[0x0c] == 0x21, "NTSC FSC");
    CHECK(pinnacle_render_format_reg(&c) == 0x60, "NTSC bff format %02x", pinnacle_render_format_reg(&c));
    CHECK(pinnacle_render_frame_bytes(&c) == 691208, "NTSC frame bytes");
    {
        unsigned long total = 0;
        for (uint64_t n = 0; n < 30000; n++) {
            unsigned s = pinnacle_render_audio_samples(&c, n);
            CHECK(s == 1601 || s == 1602, "NTSC samples %u", s);
            total += s;
        }
        CHECK(total == 48048000UL, "NTSC 1001 s of audio: %lu", total);
    }
    c.standard = PINNACLE_STD_NTSC_J;
    regs(&c, r);
    CHECK((r[0x04] & 0x10) == 0, "NTSC-J pedestal");
    c.standard = PINNACLE_STD_PAL_M;
    regs(&c, r);
    CHECK((r[0x00] & 3) == 2 && r[0x09] == 0xa3 && r[0x0c] == 0x21, "PAL-M");
    c.standard = PINNACLE_STD_PAL_N;
    c.height = 576;
    regs(&c, r);
    CHECK((r[0x00] & 3) == 1 && (r[0x04] & 0x10) && r[0x09] == 0x46, "PAL-N");
    c.standard = PINNACLE_STD_SECAM;
    CHECK(pinnacle_render_config_check(&c) != NULL, "SECAM accepted");

    /* options */
    pinnacle_render_config_defaults(&c);
    c.colour_bars = 1;
    c.progressive = 1;
    c.output = PINNACLE_RENDER_OUT_COMPOSITE;
    c.colour_kill = 1;
    c.luma_delay = 2;
    c.luma_filter = 4;
    c.chroma_filter = 3;
    c.wss = 0x0008;
    regs(&c, r);
    CHECK(r[0x01] == (0x80 | 0x10 | 0x01 | 0x08 | 0x40), "options MR1 %02x", r[0x01]);
    CHECK(r[0x02] == 0x10, "colour kill MR2 %02x", r[0x02]);
    CHECK(r[0x07] == 0x28, "luma delay TR0 %02x", r[0x07]);
    CHECK(r[0x00] == (0x01 | (4 << 2) | (3 << 5)), "filters MR0 %02x", r[0x00]);
    CHECK(r[0x16] == 0x80 && r[0x17] == 0x00 && r[0x18] == 0x08, "WSS");
    c.mute = 1;
    regs(&c, r);
    CHECK((r[0x01] & 0x68) == 0x68, "mute");
    c.output = PINNACLE_RENDER_OUT_YPBPR;
    c.mute = 0;
    regs(&c, r);
    CHECK((r[0x04] & 7) == 3, "YPbPr MR4 %02x", r[0x04]);

    /* frame layout: header, tff = even lines first, trailer; bff = odd first; half height twice */
    pinnacle_render_config_defaults(&c);
    c.width = 352;
    c.height = 576;
    {
        size_t stride = 352 * 2, pic = stride * 576, fb = pinnacle_render_frame_bytes(&c);
        uint8_t *in = malloc(pic), *out = malloc(fb);
        for (unsigned y = 0; y < 576; y++)
            memset(in + y * stride, (int)(y & 0xff), stride);
        pinnacle_render_pack_frame(&c, in, 0x1234, out);
        CHECK(out[0] == 0xff && out[1] == 0x00 && out[2] == 0x34 && out[3] == 0x12, "header");
        CHECK(out[4] == 0 && out[4 + stride] == 2 && out[4 + 288 * stride] == 1, "tff order");
        CHECK(!memcmp(out + fb - 4, "\xaa\x55\xaa\x55", 4), "trailer");
        CHECK(pinnacle_render_format_reg(&c) == 0x82, "352 format %02x", pinnacle_render_format_reg(&c));
        c.bottom_field_first = 1;
        pinnacle_render_pack_frame(&c, in, 0, out);
        CHECK(out[4] == 1 && out[4 + 288 * stride] == 0, "bff order");
        c.height = 288;
        CHECK(pinnacle_render_frame_bytes(&c) == pic + 8, "half height bytes");
        pinnacle_render_pack_frame(&c, in, 0, out);
        CHECK(!memcmp(out + 4, out + 4 + 288 * stride, 288 * stride), "half height twice");
        CHECK(pinnacle_render_format_reg(&c) & 0x08, "half height bit");
        free(in);
        free(out);
    }

    /* half width: a 720 (704) wide picture goes out 360 (352) wide, every second pixel dropped */
    pinnacle_render_config_defaults(&c);
    c.half_width = 1;
    CHECK(!pinnacle_render_config_check(&c), "720 half width refused");
    CHECK(pinnacle_render_format_reg(&c) == 0x02, "720 half format %02x", pinnacle_render_format_reg(&c));
    CHECK(pinnacle_render_frame_bytes(&c) == 360 * 576 * 2 + 8, "half width frame bytes");
    c.width = 704;
    CHECK(pinnacle_render_format_reg(&c) == 0x82, "704 half format %02x", pinnacle_render_format_reg(&c));
    CHECK(pinnacle_render_frame_bytes(&c) == 352 * 576 * 2 + 8, "704 half frame bytes");
    c.width = 480;
    CHECK(pinnacle_render_config_check(&c) != NULL, "480 half width accepted");
    c.width = 720;
    c.standard = PINNACLE_STD_NTSC;
    c.height = 480;
    CHECK(pinnacle_render_format_reg(&c) == 0x42, "NTSC half format %02x", pinnacle_render_format_reg(&c));
    {
        const uint8_t in8[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
        uint8_t o4[4];
        pinnacle_render_halve_line(o4, in8, 1);
        CHECK(o4[0] == 1 && o4[1] == 2 && o4[2] == 5 && o4[3] == 4, "halve line");
    }
    {
        pinnacle_render_config_defaults(&c);
        c.half_width = 1;
        size_t stride = 720 * 2, fb = pinnacle_render_frame_bytes(&c), half = 360 * 2;
        uint8_t *in = malloc(stride * 576), *out = malloc(fb);
        for (unsigned y = 0; y < 576; y++)
            for (unsigned x = 0; x < 720 * 2; x++)
                in[y * stride + x] = (uint8_t)(x < 4 ? y : x);
        pinnacle_render_pack_frame(&c, in, 7, out);
        /* line 2 is the second of the first field; the first pixel pair keeps Y0 U0 Y2 V0 */
        const uint8_t *l = out + 4 + 1 * half;
        CHECK(l[0] == 2 && l[1] == 2 && l[2] == 4 && l[3] == 2, "half line content %u %u %u %u",
              l[0], l[1], l[2], l[3]);
        CHECK(l[4] == 8 && l[5] == 9 && l[6] == 12 && l[7] == 11, "half second pair");
        CHECK(!memcmp(out + fb - 4, "\xaa\x55\xaa\x55", 4), "half trailer");
        c.height = 288;
        c.progressive = 1;
        CHECK(pinnacle_render_frame_bytes(&c) == 360 * 576 * 2 + 8, "half, half height bytes");
        pinnacle_render_pack_frame(&c, in, 0, out);
        CHECK(!memcmp(out + 4, out + 4 + 288 * half, 288 * half), "half, half height twice");
        free(in);
        free(out);
    }

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
