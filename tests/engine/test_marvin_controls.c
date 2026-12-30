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


/* The control table (marvin_controls.c): every control is described, defaults lie in range,
 * value texts, command-line names and values, the per-decoder option lists. */

#include "marvin_controls.h"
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

static void expect_text(marvin_control_t c, int32_t v, const char *want)
{
    char buf[64];
    marvin_controls_value_text(c, v, buf, sizeof(buf));
    if (strcmp(buf, want) != 0) {
        printf("FAIL control %d value %d: \"%s\" != \"%s\"\n", (int)c, (int)v, buf, want);
        g_failures++;
    }
}

int main(void)
{
    for (int c = 0; c < MARVIN_CTL_COUNT; c++) {
        const marvin_control_desc_t *d = marvin_controls_desc((marvin_control_t)c);
        CHECK(d && d->min <= d->def && d->def <= d->max && d->step > 0, "default in range");
        CHECK(d && (d->kind != MARVIN_CTL_KIND_TOGGLE || (d->min == 0 && d->max == 1)), "toggle is 0..1");
        if (c >= MARVIN_CTL_FIRST_DECODER_OPTION)
            CHECK(*marvin_controls_help((marvin_control_t)c, 0) && *marvin_controls_help((marvin_control_t)c, 1), "a decoder option has help");
    }
    CHECK(marvin_controls_desc(MARVIN_CTL_COUNT) == NULL, "out of range");
    CHECK(marvin_controls_clamp(MARVIN_CTL_CHROMA_DELAY, 99) == 40 && marvin_controls_clamp(MARVIN_CTL_CHROMA_DELAY, -99) == -40,
          "clamp");
    CHECK(marvin_controls_chroma_delay_px(14) == 1 && marvin_controls_chroma_delay_px(-15) == -2 &&
          marvin_controls_chroma_delay_px(40) == 4 && marvin_controls_chroma_delay_px(-40) == -3, "chroma delay, whole pixels");
    CHECK(strcmp(marvin_controls_label(MARVIN_CTL_VIDEO_GAIN, 1), "Manual gain") == 0 &&
          strcmp(marvin_controls_label(MARVIN_CTL_VIDEO_GAIN, 0), "Video gain") == 0, "the gain's label per decoder");

    /* value texts: a slider in dB, a pixel offset, a choice word, a plain number */
    expect_text(MARVIN_CTL_VIDEO_GAIN, -30, "-3.0 dB");
    expect_text(MARVIN_CTL_CHROMA_DELAY, -20, "-2.0 px");
    expect_text(MARVIN_CTL_COLOUR_BANDWIDTH, 3, "Wide (1000 kHz)");
    expect_text(MARVIN_CTL_BRIGHTNESS, 128, "128");

    /* the measured levels for the video gain's tooltip */
    char text[128];
    marvin_controls_peak_text(0, 0, text, sizeof(text));
    CHECK(!*text, "no levels, no text");
    marvin_controls_peak_text(208, 231, text, sizeof(text));
    CHECK(strstr(text, "208") && strstr(text, "231"), "both levels");

    /* command-line names and values */
    marvin_control_t c;
    CHECK(marvin_controls_from_option("colour-gain", &c) && c == MARVIN_CTL_COLOUR_GAIN, "option name");
    CHECK(marvin_controls_from_option("color-bandwidth", &c) && c == MARVIN_CTL_COLOUR_BANDWIDTH, "color spelling");
    CHECK(!marvin_controls_from_option("video-agc", &c), "the AGCs have no option of their own");
    CHECK(!marvin_controls_from_option("tbc", &c), "no tbc option (the line TBC is always on)");
    int32_t v;
    CHECK(marvin_controls_parse_value(MARVIN_CTL_WHITE_PEAK, "ON", &v) && v == 1, "toggle on");
    CHECK(marvin_controls_parse_value(MARVIN_CTL_PEAKING_CENTRE, "3.8", &v) && v == 1, "choice keyword");
    CHECK(marvin_controls_parse_value(MARVIN_CTL_COLOUR_LOCK, "2", &v) && v == 2, "choice number");
    CHECK(!marvin_controls_parse_value(MARVIN_CTL_VIDEO_GAIN, "61", &v), "out of range");
    CHECK(!marvin_controls_parse_value(MARVIN_CTL_VIDEO_GAIN, "1.5", &v), "not a whole number");
    CHECK(marvin_controls_from_option("decoder", &c) && c == MARVIN_CTL_DECODER, "decoder option");
    CHECK(marvin_controls_parse_value(MARVIN_CTL_DECODER, "software", &v) && v == 1, "decoder software");
    CHECK(marvin_controls_parse_value(MARVIN_CTL_DECODER, "Hardware", &v) && v == 0, "decoder hardware");
    CHECK(marvin_controls_desc(MARVIN_CTL_DECODER)->def == 0, "hardware by default");
    /* what an unlocked decoder's frames show: both decoders, pass through by default, no patch */
    CHECK(marvin_controls_from_option("unlocked", &c) && c == MARVIN_CTL_UNLOCKED, "unlocked option");
    CHECK(marvin_controls_desc(MARVIN_CTL_UNLOCKED)->def == 0, "unlocked: pass by default");
    CHECK(marvin_controls_parse_value(MARVIN_CTL_UNLOCKED, "repeat", &v) && v == 1, "unlocked repeat");
    CHECK(marvin_controls_parse_value(MARVIN_CTL_UNLOCKED, "pass", &v) && v == 0, "unlocked pass");
    CHECK(!marvin_controls_parse_value(MARVIN_CTL_UNLOCKED, "black", &v), "unlocked: no black any more");
    CHECK(!marvin_controls_parse_value(MARVIN_CTL_UNLOCKED, "patch", &v), "unlocked: no patch");

    CHECK(marvin_controls_from_option("field-order", &c) && c == MARVIN_CTL_FIELD_ORDER, "field-order option");
    CHECK(marvin_controls_desc(MARVIN_CTL_FIELD_ORDER)->def == 0, "field order: top first by default");
    CHECK(marvin_controls_parse_value(MARVIN_CTL_FIELD_ORDER, "bff", &v) && v == 1, "field order bff");

    CHECK(marvin_controls_from_option("full-frame", &c) && c == MARVIN_CTL_SW_FULL_FRAME, "full-frame option");
    CHECK(marvin_controls_desc(MARVIN_CTL_SW_FULL_FRAME)->def == 0, "full frame: off by default");
    CHECK(!*marvin_controls_note(MARVIN_CTL_SW_FULL_FRAME), "full frame: no note");

    /* full frame sets brightness and contrast to show the blanking, off puts the defaults back */
    marvin_control_t lc[2];
    int32_t lv[2];
    CHECK(marvin_controls_linked(MARVIN_CTL_SW_FULL_FRAME, 1, lc, lv, 2) == 2 && lc[0] == MARVIN_CTL_BRIGHTNESS &&
          lv[0] == 155 && lc[1] == MARVIN_CTL_CONTRAST && lv[1] == 55, "full frame on");
    CHECK(marvin_controls_linked(MARVIN_CTL_SW_FULL_FRAME, 0, lc, lv, 2) == 2 && lv[0] == 128 && lv[1] == 64,
          "full frame off: defaults");
    CHECK(marvin_controls_linked(MARVIN_CTL_FIELD_ORDER, 1, lc, lv, 2) == 0, "no linked controls");

    /* the option lists of the two decoders */
    for (int sw = 0; sw < 2; sw++) {
        marvin_control_t list[MARVIN_CTL_COUNT];
        int n = marvin_controls_option_list(sw, list, MARVIN_CTL_COUNT);
        CHECK(n > 2 && n <= MARVIN_CTL_COUNT && list[0] == MARVIN_CTL_DECODER, "the decoder choice comes first");
        int seen_sw = 0, seen_hw_only = 0, has_unlocked = 0, has_full = 0;
        for (int i = 0; i < n; i++) {
            CHECK(list[i] >= MARVIN_CTL_FIRST_DECODER_OPTION, "only Additional options");
            CHECK(list[i] != MARVIN_CTL_RESERVED_1 && list[i] != MARVIN_CTL_RESERVED_2, "the unused slots are not listed");
            seen_sw |= list[i] > MARVIN_CTL_DECODER && list[i] < MARVIN_CTL_UNLOCKED &&
                       list[i] != MARVIN_CTL_CHROMA_DELAY;  /* both decoders' */
            seen_hw_only |= list[i] == MARVIN_CTL_WHITE_PEAK || list[i] == MARVIN_CTL_COMB_FILTER;
            has_unlocked |= list[i] == MARVIN_CTL_UNLOCKED;
            has_full |= list[i] == MARVIN_CTL_SW_FULL_FRAME;
        }
        CHECK(has_full == sw, "full frame: the software decoder only");
        CHECK(sw ? seen_sw && !seen_hw_only : !seen_sw && seen_hw_only, "each decoder its own options");
        CHECK(has_unlocked && *marvin_controls_group(MARVIN_CTL_UNLOCKED, sw), "unlocked in both lists, its own group");
        CHECK(*marvin_controls_group(list[1], sw), "the first option opens a group");
    }
    CHECK(marvin_controls_option_list(1, NULL, 0) > 0, "count without a buffer");

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("OK: marvin_controls\n");
    return 0;
}
