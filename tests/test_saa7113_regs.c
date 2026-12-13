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

/* The SAA7113 register values for a configuration (pinnacle_saa7113_reg): the defaults are the
 * vendor driver's writes, and each option lands in its bits. Hardware-free. */

#include "../src/core/pinnacle_analog.h"
#include <stdio.h>

static int g_failures = 0;

static void expect(const pinnacle_analog_config_t *cfg, uint8_t reg, uint8_t want, const char *what)
{
    uint8_t got = pinnacle_saa7113_reg(cfg, reg);
    if (got != want) {
        printf("FAIL %s: reg %02x = %02x, want %02x\n", what, reg, got, want);
        g_failures++;
    }
}

int main(void)
{
    pinnacle_analog_config_t cfg;
    pinnacle_analog_config_defaults(&cfg);   /* composite, PAL */

    /* defaults: the vendor's values */
    expect(&cfg, 0x02, 0xc0, "composite");
    expect(&cfg, 0x03, 0x33, "AGC, white peak off");
    expect(&cfg, 0x04, 0x00, "GAI1");
    expect(&cfg, 0x08, 0xa8, "VTR timing, FOET");
    expect(&cfg, 0x09, 0x02, "aperture 2, trap on");
    expect(&cfg, 0x0a, 0x80, "brightness");
    expect(&cfg, 0x0b, 0x40, "contrast");
    expect(&cfg, 0x0e, 0x81, "PAL chroma");
    expect(&cfg, 0x0f, 0x2a, "chroma AGC");
    expect(&cfg, 0x10, 0x00, "PAL format");
    expect(&cfg, 0x11, 0x0c, "outputs on");

    cfg.standard = PINNACLE_STD_NTSC;
    expect(&cfg, 0x0e, 0x89, "NTSC chroma, comb off");
    expect(&cfg, 0x10, 0x40, "NTSC V flag from VREF");
    expect(&cfg, 0x08, 0xe8, "60 Hz");
    cfg.fixed_field_rate = 1;
    expect(&cfg, 0x08, 0x68, "fixed 60 Hz: AUFD off, FSEL on");
    cfg.standard = PINNACLE_STD_PAL;
    expect(&cfg, 0x08, 0x28, "fixed 50 Hz: AUFD off, FSEL off");
    cfg.fixed_field_rate = 0;
    cfg.standard = PINNACLE_STD_NTSC;
    cfg.picture.comb_filter = 1;
    expect(&cfg, 0x0e, 0x81, "comb on");

    /* the NTSC-J fix: CSTD 000 (not the reserved 100), with the level adjustment */
    cfg.standard = PINNACLE_STD_NTSC_J;
    cfg.picture.comb_filter = 0;
    expect(&cfg, 0x0e, 0x8d, "NTSC-J chroma");
    expect(&cfg, 0x0a, 0x95, "NTSC-J brightness");
    expect(&cfg, 0x0b, 0x44, "NTSC-J contrast");
    cfg.picture.colour_lock = 1;
    expect(&cfg, 0x0e, 0x89, "colour lock nominal");

    cfg.standard = PINNACLE_STD_PAL;
    cfg.picture.colour_lock = 2;
    cfg.picture.chroma_bw = 3;
    expect(&cfg, 0x0e, 0x87, "fast colour lock, wide");
    cfg.picture.comb_filter = 1;
    expect(&cfg, 0x0e, 0x87, "comb is NTSC only");

    cfg.standard = PINNACLE_STD_SECAM;
    cfg.picture.chroma_agc = 0;
    expect(&cfg, 0x0e, 0x50, "SECAM keeps its chroma");
    expect(&cfg, 0x0f, 0x80, "SECAM keeps its chroma gain");
    cfg.standard = PINNACLE_STD_PAL;
    cfg.picture.chroma_gain = 100;
    expect(&cfg, 0x0f, 0x80 | 100, "fixed colour gain");

    /* fixed video gain: GAFIX, 9-bit code */
    cfg.picture.video_agc = 0;
    cfg.picture.video_gain = 0;
    expect(&cfg, 0x03, 0x34, "fixed gain 0 dB");
    expect(&cfg, 0x04, 117, "0 dB = 117");
    expect(&cfg, 0x05, 117, "both channels");
    cfg.picture.video_gain = 60;
    expect(&cfg, 0x03, 0x37, "+6 dB has bit 8");
    expect(&cfg, 0x04, 0xff, "+6 dB = 511");
    cfg.picture.video_gain = -30;
    expect(&cfg, 0x04, 0x00, "-3 dB = 0");
    cfg.picture.video_gain = 2;
    expect(&cfg, 0x04, 126, "in between: 117 + 22 * 2 / 5, rounded");
    cfg.picture.video_agc = 1;
    cfg.picture.white_peak = 1;
    expect(&cfg, 0x03, 0x23, "white peak on");

    cfg.picture.force_colour = 1;
    expect(&cfg, 0x11, 0x0d, "colour forced on");
    cfg.picture.luma_delay = -4;
    expect(&cfg, 0x10, 0x04, "luma delay -4");
    cfg.picture.luma_delay = 3;
    expect(&cfg, 0x10, 0x03, "luma delay +3");

    cfg.picture.prefilter = 1;
    cfg.picture.peaking_centre = 2;   /* 2.9 MHz = BPSS 11 */
    expect(&cfg, 0x09, 0x40 | 0x30 | 0x02, "prefilter, 2.9 MHz");
    cfg.input = PINNACLE_INPUT_SVIDEO;
    expect(&cfg, 0x02, 0xc9, "S-video");
    expect(&cfg, 0x09, 0x80 | 0x40 | 0x02, "S-video: trap bypassed, no band-pass choice");

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("OK: SAA7113 registers\n");
    return 0;
}
