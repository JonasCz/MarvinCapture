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

/* The SAA7113 register values for a configuration (marvin_hw_saa7113_reg): the defaults are the
 * vendor driver's writes (but NTSC 0x10, below), and each option lands in its bits. Hardware-free. */

#include "../src/core/marvin_hw_analog.h"
#include "engine/saa7113_vwin.h"
#include <stdio.h>

static int g_failures = 0;

static void expect(const marvin_hw_analog_config_t *cfg, uint8_t reg, uint8_t want, const char *what)
{
    uint8_t got = marvin_hw_saa7113_reg(cfg, reg);
    if (got != want) {
        printf("FAIL %s: reg %02x = %02x, want %02x\n", what, reg, got, want);
        g_failures++;
    }
}

int main(void)
{
    marvin_hw_analog_config_t cfg;
    marvin_hw_analog_config_defaults(&cfg);  /* composite, PAL */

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
    expect(&cfg, 0x10, SAA_VWIN_REG10_PAL, "PAL format");
    expect(&cfg, 0x11, 0x0c, "outputs on");

    cfg.standard = MARVIN_HW_STD_NTSC;
    expect(&cfg, 0x0e, 0x89, "NTSC chroma, comb off");
    /* VRLN: without it line 262, a row of the picture, has V = 1 and comes without video */
    expect(&cfg, 0x10, SAA_VWIN_REG10_NTSC, "NTSC V flag from the long VREF");
    cfg.picture.luma_delay = -4;
    expect(&cfg, 0x10, SAA_VWIN_REG10_NTSC | 4, "NTSC, luma delay -4");
    cfg.picture.luma_delay = 0;
    expect(&cfg, 0x08, 0xe8, "60 Hz");
    cfg.fixed_field_rate = 1;
    expect(&cfg, 0x08, 0x68, "fixed 60 Hz: AUFD off, FSEL on");
    cfg.standard = MARVIN_HW_STD_PAL;
    expect(&cfg, 0x08, 0x28, "fixed 50 Hz: AUFD off, FSEL off");
    cfg.fixed_field_rate = 0;
    cfg.standard = MARVIN_HW_STD_NTSC;
    cfg.picture.comb_filter = 1;
    expect(&cfg, 0x0e, 0x81, "comb on");

    /* the NTSC-J fix: CSTD 000 (not the reserved 100), with the level adjustment */
    cfg.standard = MARVIN_HW_STD_NTSC_J;
    cfg.picture.comb_filter = 0;
    expect(&cfg, 0x0e, 0x8d, "NTSC-J chroma");
    expect(&cfg, 0x0a, 0x95, "NTSC-J brightness");
    expect(&cfg, 0x0b, 0x44, "NTSC-J contrast");
    cfg.picture.colour_lock = 1;
    expect(&cfg, 0x0e, 0x89, "colour lock nominal");

    cfg.standard = MARVIN_HW_STD_PAL;
    cfg.picture.colour_lock = 2;
    cfg.picture.chroma_bw = 3;
    expect(&cfg, 0x0e, 0x87, "fast colour lock, wide");
    cfg.picture.comb_filter = 1;
    expect(&cfg, 0x0e, 0x87, "comb is NTSC only");

    cfg.standard = MARVIN_HW_STD_SECAM;
    cfg.picture.chroma_agc = 0;
    expect(&cfg, 0x0e, 0x50, "SECAM keeps its chroma");
    expect(&cfg, 0x0f, 0x80, "SECAM keeps its chroma gain");
    cfg.standard = MARVIN_HW_STD_PAL;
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
    cfg.input = MARVIN_HW_INPUT_SVIDEO;
    expect(&cfg, 0x02, 0xc9, "S-video");
    expect(&cfg, 0x09, 0x80 | 0x40 | 0x02, "S-video: trap bypassed, no band-pass choice");

    /* the set-up as a register list (marvin_hw_analog_decoder_regs): init table, standard, input,
     * picture; the last write of a register is the configured value */
    {
        marvin_hw_analog_config_t c2;
        marvin_hw_analog_config_defaults(&c2);
        c2.input = MARVIN_HW_INPUT_SVIDEO;
        c2.standard = MARVIN_HW_STD_NTSC;
        uint8_t regs[MARVIN_HW_SAA7113_SETUP_MAX][2];
        size_t n = marvin_hw_analog_decoder_regs(&c2, regs, MARVIN_HW_SAA7113_SETUP_MAX);
        uint8_t small[4][2];
        if (n != 71 || n > MARVIN_HW_SAA7113_SETUP_MAX || marvin_hw_analog_decoder_regs(&c2, small, 4) != n) {
            printf("FAIL decoder_regs: %zu pairs, want 71\n", n);
            g_failures++;
        } else {
            if (regs[0][0] != 0x01 || regs[0][1] != 0x08 || regs[n - 1][0] != 0x11 || regs[n - 1][1] != 0x0c) {
                printf("FAIL decoder_regs: first %02x=%02x last %02x=%02x\n", regs[0][0], regs[0][1], regs[n - 1][0],
                       regs[n - 1][1]);
                g_failures++;
            }
            static const uint8_t check[] = { 0x02, 0x03, 0x08, 0x09, 0x0e, 0x0f, 0x10, 0x11, 0x40, 0x5a };
            for (size_t k = 0; k < sizeof(check); k++) {
                int last = -1;
                for (size_t i = 0; i < n; i++)
                    if (regs[i][0] == check[k])
                        last = regs[i][1];
                int want = check[k] == 0x40 ? 0x82 : check[k] == 0x5a ? 0x0a : marvin_hw_saa7113_reg(&c2, check[k]);
                if (last != want) {
                    printf("FAIL decoder_regs: last write of %02x = %02x, want %02x\n", check[k], last, want);
                    g_failures++;
                }
            }
        }
    }

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("OK: SAA7113 registers\n");
    return 0;
}
