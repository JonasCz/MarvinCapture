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


/* The control table (pin_controls.c): every control is described, defaults lie in range,
 * value texts, command-line names and values, the per-decoder option lists. */

#include "pin_controls.h"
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

static void expect_text(pin_control_t c, int32_t v, const char *want)
{
    char buf[64];
    pin_controls_value_text(c, v, buf, sizeof(buf));
    if (strcmp(buf, want) != 0) {
        printf("FAIL control %d value %d: \"%s\" != \"%s\"\n", (int)c, (int)v, buf, want);
        g_failures++;
    }
}

int main(void)
{
    for (int c = 0; c < PIN_CTL_COUNT; c++) {
        const pin_control_desc_t *d = pin_controls_desc((pin_control_t)c);
        CHECK(d && d->min <= d->def && d->def <= d->max && d->step > 0, "default in range");
        CHECK(d && (d->kind != PIN_CTL_KIND_TOGGLE || (d->min == 0 && d->max == 1)), "toggle is 0..1");
        if (c >= PIN_CTL_FIRST_DECODER_OPTION)
            CHECK(*pin_controls_help((pin_control_t)c, 0) && *pin_controls_help((pin_control_t)c, 1), "a decoder option has help");
    }
    CHECK(pin_controls_desc(PIN_CTL_COUNT) == NULL, "out of range");
    CHECK(pin_controls_clamp(PIN_CTL_CHROMA_DELAY, 99) == 40 && pin_controls_clamp(PIN_CTL_CHROMA_DELAY, -99) == -40,
          "clamp");
    CHECK(pin_controls_chroma_delay_px(14) == 1 && pin_controls_chroma_delay_px(-15) == -2 &&
          pin_controls_chroma_delay_px(40) == 4 && pin_controls_chroma_delay_px(-40) == -3, "chroma delay, whole pixels");
    CHECK(strcmp(pin_controls_label(PIN_CTL_VIDEO_GAIN, 1), "Manual gain") == 0 &&
          strcmp(pin_controls_label(PIN_CTL_VIDEO_GAIN, 0), "Video gain") == 0, "the gain's label per decoder");

    /* value texts: a slider in dB, a pixel offset, a choice word, a plain number */
    expect_text(PIN_CTL_VIDEO_GAIN, -30, "-3.0 dB");
    expect_text(PIN_CTL_CHROMA_DELAY, -20, "-2.0 px");
    expect_text(PIN_CTL_COLOUR_BANDWIDTH, 3, "Wide (1000 kHz)");
    expect_text(PIN_CTL_BRIGHTNESS, 128, "128");

    /* the measured levels for the video gain's tooltip */
    char text[128];
    pin_controls_peak_text(0, 0, text, sizeof(text));
    CHECK(!*text, "no levels, no text");
    pin_controls_peak_text(208, 231, text, sizeof(text));
    CHECK(strstr(text, "208") && strstr(text, "231"), "both levels");

    /* command-line names and values */
    pin_control_t c;
    CHECK(pin_controls_from_option("colour-gain", &c) && c == PIN_CTL_COLOUR_GAIN, "option name");
    CHECK(pin_controls_from_option("color-bandwidth", &c) && c == PIN_CTL_COLOUR_BANDWIDTH, "color spelling");
    CHECK(!pin_controls_from_option("video-agc", &c), "the AGCs have no option of their own");
    CHECK(!pin_controls_from_option("tbc", &c), "no tbc option (the line TBC is always on)");
    int32_t v;
    CHECK(pin_controls_parse_value(PIN_CTL_WHITE_PEAK, "ON", &v) && v == 1, "toggle on");
    CHECK(pin_controls_parse_value(PIN_CTL_PEAKING_CENTRE, "3.8", &v) && v == 1, "choice keyword");
    CHECK(pin_controls_parse_value(PIN_CTL_COLOUR_LOCK, "2", &v) && v == 2, "choice number");
    CHECK(!pin_controls_parse_value(PIN_CTL_VIDEO_GAIN, "61", &v), "out of range");
    CHECK(!pin_controls_parse_value(PIN_CTL_VIDEO_GAIN, "1.5", &v), "not a whole number");
    CHECK(pin_controls_from_option("decoder", &c) && c == PIN_CTL_DECODER, "decoder option");
    CHECK(pin_controls_parse_value(PIN_CTL_DECODER, "software", &v) && v == 1, "decoder software");
    CHECK(pin_controls_parse_value(PIN_CTL_DECODER, "Hardware", &v) && v == 0, "decoder hardware");
    CHECK(pin_controls_desc(PIN_CTL_DECODER)->def == 0, "hardware by default");
    /* what an unlocked decoder's frames show: both decoders, pass through by default, no patch */
    CHECK(pin_controls_from_option("unlocked", &c) && c == PIN_CTL_UNLOCKED, "unlocked option");
    CHECK(pin_controls_desc(PIN_CTL_UNLOCKED)->def == 0, "unlocked: pass by default");
    CHECK(pin_controls_parse_value(PIN_CTL_UNLOCKED, "repeat", &v) && v == 1, "unlocked repeat");
    CHECK(pin_controls_parse_value(PIN_CTL_UNLOCKED, "pass", &v) && v == 0, "unlocked pass");
    CHECK(!pin_controls_parse_value(PIN_CTL_UNLOCKED, "black", &v), "unlocked: no black any more");
    CHECK(!pin_controls_parse_value(PIN_CTL_UNLOCKED, "patch", &v), "unlocked: no patch");

    CHECK(pin_controls_from_option("field-order", &c) && c == PIN_CTL_FIELD_ORDER, "field-order option");
    CHECK(pin_controls_desc(PIN_CTL_FIELD_ORDER)->def == 0, "field order: top first by default");
    CHECK(pin_controls_parse_value(PIN_CTL_FIELD_ORDER, "bff", &v) && v == 1, "field order bff");

    CHECK(pin_controls_from_option("full-frame", &c) && c == PIN_CTL_SW_FULL_FRAME, "full-frame option");
    CHECK(pin_controls_desc(PIN_CTL_SW_FULL_FRAME)->def == 0, "full frame: off by default");
    CHECK(!*pin_controls_note(PIN_CTL_SW_FULL_FRAME), "full frame: no note");

    /* full frame sets brightness and contrast to show the blanking, off puts the defaults back */
    pin_control_t lc[2];
    int32_t lv[2];
    CHECK(pin_controls_linked(PIN_CTL_SW_FULL_FRAME, 1, lc, lv, 2) == 2 && lc[0] == PIN_CTL_BRIGHTNESS &&
          lv[0] == 145 && lc[1] == PIN_CTL_CONTRAST && lv[1] == 55, "full frame on");
    CHECK(pin_controls_linked(PIN_CTL_SW_FULL_FRAME, 0, lc, lv, 2) == 2 && lv[0] == 128 && lv[1] == 64,
          "full frame off: defaults");
    CHECK(pin_controls_linked(PIN_CTL_FIELD_ORDER, 1, lc, lv, 2) == 0, "no linked controls");

    /* the option lists of the two decoders */
    for (int sw = 0; sw < 2; sw++) {
        pin_control_t list[PIN_CTL_COUNT];
        int n = pin_controls_option_list(sw, list, PIN_CTL_COUNT);
        CHECK(n > 2 && n <= PIN_CTL_COUNT && list[0] == PIN_CTL_DECODER, "the decoder choice comes first");
        int seen_sw = 0, seen_hw_only = 0, has_unlocked = 0, has_full = 0;
        for (int i = 0; i < n; i++) {
            CHECK(list[i] >= PIN_CTL_FIRST_DECODER_OPTION, "only Additional options");
            CHECK(list[i] != PIN_CTL_RESERVED_1 && list[i] != PIN_CTL_RESERVED_2, "the unused slots are not listed");
            seen_sw |= list[i] > PIN_CTL_DECODER && list[i] < PIN_CTL_UNLOCKED &&
                       list[i] != PIN_CTL_CHROMA_DELAY;   /* both decoders' */
            seen_hw_only |= list[i] == PIN_CTL_WHITE_PEAK || list[i] == PIN_CTL_COMB_FILTER;
            has_unlocked |= list[i] == PIN_CTL_UNLOCKED;
            has_full |= list[i] == PIN_CTL_SW_FULL_FRAME;
        }
        CHECK(has_full == sw, "full frame: the software decoder only");
        CHECK(sw ? seen_sw && !seen_hw_only : !seen_sw && seen_hw_only, "each decoder its own options");
        CHECK(has_unlocked && *pin_controls_group(PIN_CTL_UNLOCKED, sw), "unlocked in both lists, its own group");
        CHECK(*pin_controls_group(list[1], sw), "the first option opens a group");
    }
    CHECK(pin_controls_option_list(1, NULL, 0) > 0, "count without a buffer");

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("OK: pin_controls\n");
    return 0;
}
