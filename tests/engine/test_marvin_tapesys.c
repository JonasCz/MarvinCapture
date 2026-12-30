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

/* The warning about a tape of the other system: from frames with real pack layout to the streak rule. */
#include "marvin_tapesys.h"
#include <stdio.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_failures++; } } while (0)

static uint8_t g_frame[DV_SEQ_COUNT_PAL * DV_SEQ_SIZE];

/* A frame of the camera's system whose source packs have these PC3 bytes (-1 = no pack). */
static dv_frame_info_t frame(int camera_pal, int vaux_pc3, int aaux_pc3)
{
    unsigned n = camera_pal ? DV_SEQ_COUNT_PAL : DV_SEQ_COUNT_NTSC;
    memset(g_frame, 0xFF, sizeof(g_frame));
    for (unsigned s = 0; s < n; s++)
        for (unsigned b = 0; b < DV_SEQ_BLOCKS; b++) {
            uint8_t *p = g_frame + s * DV_SEQ_SIZE + (size_t)b * DV_BLOCK_SIZE;
            int section = b == 0 ? 0 : b < 3 ? 1 : b < 6 ? 2 : (b - 6) % 16 == 0 ? 3 : 4;
            p[0] = (uint8_t)(section << 5 | 0x1F);
            p[1] = (uint8_t)(s << 4 | 0x07);
            p[2] = 0;
            if (section == 0)
                p[3] = camera_pal ? 0xBF : 0x3F;
            int pc3 = section == 2 ? vaux_pc3 : section == 3 ? aaux_pc3 : -1;
            if (pc3 >= 0) {
                uint8_t *q = g_frame + s * DV_SEQ_SIZE + dv_subcode_pack_offset(b, 0);
                q[0] = section == 2 ? DV_PACK_VAUX_SOURCE : DV_PACK_AAUX_SOURCE;
                q[1] = 0xCF; q[2] = 0x30; q[3] = (uint8_t)pc3; q[4] = 0xD1;
            }
        }
    dv_frame_info_t info;
    CHECK(dv_subcode_parse_frame(g_frame, n * DV_SEQ_SIZE, &info) == 0);
    return info;
}

static int feed(marvin_tapesys_t *t, dv_frame_info_t f, int n)
{
    int warnings = 0;
    while (n-- > 0)
        warnings += marvin_tapesys_feed(t, &f);
    return warnings;
}

int main(void)
{
    /* PC3 as a Canon MV890 (PAL) and ZR85 (NTSC) sent them, each with both kinds of tape */
    dv_frame_info_t ntsc_in_pal = frame(1, 0x00, 0xC0), pal_in_ntsc = frame(0, 0x20, 0xE0);
    dv_frame_info_t pal_ok = frame(1, 0x20, 0xE0), ntsc_ok = frame(0, 0x00, 0xC0);
    CHECK(ntsc_in_pal.tape_sys_valid && !ntsc_in_pal.tape_is_pal && ntsc_in_pal.is_pal);
    CHECK(pal_in_ntsc.tape_sys_valid && pal_in_ntsc.tape_is_pal && !pal_in_ntsc.is_pal);

    /* frames that do not say: no pack, unset packs (would read as PAL), packs that disagree */
    CHECK(!frame(0, -1, -1).tape_sys_valid);
    CHECK(!frame(0, 0xFF, 0xFF).tape_sys_valid);
    CHECK(!frame(0, 0x20, 0xC0).tape_sys_valid);
    CHECK(frame(1, 0x00, -1).tape_sys_valid);

    marvin_tapesys_t t;
    marvin_tapesys_reset(&t);
    CHECK(feed(&t, pal_ok, 100) == 0 && feed(&t, ntsc_ok, 100) == 0);

    /* once, after the full streak; unset frames in between do not break it */
    CHECK(feed(&t, ntsc_in_pal, MARVIN_TAPESYS_FRAMES - 1) == 0);
    CHECK(feed(&t, frame(1, 0xFF, 0xFF), 5) == 0);
    CHECK(feed(&t, ntsc_in_pal, 1) == 1);
    CHECK(feed(&t, ntsc_in_pal, 1000) == 0);

    /* a few frames that agree neither warn again nor hide a tape; a new tape does */
    CHECK(feed(&t, pal_ok, 3) == 0 && feed(&t, ntsc_in_pal, 100) == 0);
    CHECK(feed(&t, pal_ok, 100) == 0 && feed(&t, ntsc_in_pal, 100) == 1);
    marvin_tapesys_reset(&t);
    CHECK(feed(&t, pal_in_ntsc, 100) == 1);

    /* short bursts of damage never warn */
    marvin_tapesys_reset(&t);
    for (int i = 0; i < 20; i++)
        CHECK(feed(&t, pal_in_ntsc, MARVIN_TAPESYS_FRAMES - 1) == 0 && feed(&t, ntsc_ok, 1) == 0);

    CHECK(strstr(marvin_tapesys_text(1), "NTSC tape in a PAL camera") != NULL);
    CHECK(strstr(marvin_tapesys_text(0), "PAL tape in an NTSC camera") != NULL);

    printf("test_marvin_tapesys: %d failure(s)\n", g_failures);
    return g_failures;
}
