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
 * kinds, value texts, help, command-line names and values. */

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
        CHECK(d && d->label && *d->label, "label");
        CHECK(d && d->min <= d->def && d->def <= d->max && d->step > 0, "default in range");
        CHECK(d && (d->kind != PIN_CTL_KIND_TOGGLE || (d->min == 0 && d->max == 1)), "toggle is 0..1");
        CHECK(pin_controls_help((pin_control_t)c) != NULL, "help");
        if (c >= PIN_CTL_FIRST_DECODER_OPTION)
            CHECK(*pin_controls_help((pin_control_t)c), "a decoder option has help");
    }
    CHECK(pin_controls_desc(PIN_CTL_COUNT) == NULL, "out of range");
    CHECK(pin_controls_kind(PIN_CTL_VIDEO_AGC) == PIN_CTL_KIND_TOGGLE &&
          pin_controls_kind(PIN_CTL_COLOUR_BANDWIDTH) == PIN_CTL_KIND_CHOICE &&
          pin_controls_kind(PIN_CTL_VIDEO_GAIN) == PIN_CTL_KIND_SLIDER, "kinds");
    CHECK(pin_controls_clamp(PIN_CTL_LUMA_DELAY, 9) == 3 && pin_controls_clamp(PIN_CTL_LUMA_DELAY, -9) == -4,
          "clamp");

    expect_text(PIN_CTL_VIDEO_GAIN, 15, "+1.5 dB");
    expect_text(PIN_CTL_VIDEO_GAIN, -30, "-3.0 dB");
    expect_text(PIN_CTL_AUDIO_GAIN, 0, "0.0 dB");
    expect_text(PIN_CTL_LUMA_DELAY, -2, "-2 px");
    expect_text(PIN_CTL_LUMA_DELAY, 0, "0 px");
    expect_text(PIN_CTL_COLOUR_BANDWIDTH, 3, "Wide (1000 kHz)");
    expect_text(PIN_CTL_COLOUR_LOCK, 0, "Auto");
    expect_text(PIN_CTL_PEAKING_CENTRE, 2, "2.9 MHz");
    expect_text(PIN_CTL_FORCE_COLOUR, 1, "On");
    expect_text(PIN_CTL_COMB_FILTER, 0, "Off");
    expect_text(PIN_CTL_BRIGHTNESS, 128, "128");

    pin_control_t c;
    CHECK(pin_controls_from_option("colour-gain", &c) && c == PIN_CTL_COLOUR_GAIN, "option name");
    CHECK(pin_controls_from_option("color-bandwidth", &c) && c == PIN_CTL_COLOUR_BANDWIDTH, "color spelling");
    CHECK(!pin_controls_from_option("video-agc", &c), "the AGCs have no option of their own");
    int32_t v;
    CHECK(pin_controls_parse_value(PIN_CTL_WHITE_PEAK, "ON", &v) && v == 1, "toggle on");
    CHECK(pin_controls_parse_value(PIN_CTL_PEAKING_CENTRE, "3.8", &v) && v == 1, "choice keyword");
    CHECK(pin_controls_parse_value(PIN_CTL_COLOUR_LOCK, "2", &v) && v == 2, "choice number");
    CHECK(!pin_controls_parse_value(PIN_CTL_VIDEO_GAIN, "61", &v), "out of range");
    CHECK(!pin_controls_parse_value(PIN_CTL_VIDEO_GAIN, "1.5", &v), "not a whole number");

    /* the decoder choice and the software decoder's options */
    CHECK(pin_controls_from_option("decoder", &c) && c == PIN_CTL_DECODER, "decoder option");
    CHECK(pin_controls_parse_value(PIN_CTL_DECODER, "software", &v) && v == 1, "decoder software");
    CHECK(pin_controls_parse_value(PIN_CTL_DECODER, "Hardware", &v) && v == 0, "decoder hardware");
    CHECK(!pin_controls_from_option("tbc", &c), "no tbc option (the line TBC is always on)");
    for (int sw = 0; sw <= 1; sw++) {
        pin_control_t l[PIN_CTL_COUNT];
        int n = pin_controls_option_list(sw, l, PIN_CTL_COUNT);
        for (int i = 0; i < n; i++)
            CHECK(l[i] != PIN_CTL_RESERVED_1, "the unused slot is not listed");
    }
    expect_text(PIN_CTL_DECODER, 1, "Software");
    expect_text(PIN_CTL_SW_CHROMA_DELAY, -15, "-1.5 px");
    expect_text(PIN_CTL_SW_H_POSITION, 4, "+4 px");
    CHECK(pin_controls_desc(PIN_CTL_DECODER)->def == 0, "hardware by default");
    CHECK(*pin_controls_note(PIN_CTL_DECODER) && !*pin_controls_note(PIN_CTL_VIDEO_AGC), "note");
    CHECK(*pin_controls_disabled_text(PIN_CTL_DECODER), "the decoder choice says why it is greyed out");
    for (int sw = 0; sw < 2; sw++) {
        pin_control_t list[PIN_CTL_COUNT];
        int n = pin_controls_option_list(sw, list, PIN_CTL_COUNT);
        CHECK(n > 2 && n <= PIN_CTL_COUNT && list[0] == PIN_CTL_DECODER, "the decoder choice comes first");
        int seen_sw = 0, seen_hw_only = 0;
        for (int i = 0; i < n; i++) {
            CHECK(list[i] >= PIN_CTL_FIRST_DECODER_OPTION, "only Additional options");
            seen_sw |= list[i] > PIN_CTL_DECODER && list[i] != PIN_CTL_UNLOCKED;   /* both decoders' */
            seen_hw_only |= list[i] == PIN_CTL_WHITE_PEAK || list[i] == PIN_CTL_COMB_FILTER;
        }
        CHECK(sw ? seen_sw && !seen_hw_only : !seen_sw && seen_hw_only, "each decoder its own options");
        CHECK(*pin_controls_group(list[1], sw), "the first option opens a group");
    }
    CHECK(pin_controls_option_list(1, NULL, 0) > 0, "count without a buffer");

    /* what an unlocked decoder's frames show: both decoders, pass through by default */
    CHECK(pin_controls_from_option("unlocked", &c) && c == PIN_CTL_UNLOCKED, "unlocked option");
    CHECK(pin_controls_kind(PIN_CTL_UNLOCKED) == PIN_CTL_KIND_CHOICE && pin_controls_desc(PIN_CTL_UNLOCKED)->def == 0,
          "unlocked: a choice, pass by default");
    CHECK(pin_controls_parse_value(PIN_CTL_UNLOCKED, "repeat", &v) && v == 2, "unlocked repeat");
    CHECK(pin_controls_parse_value(PIN_CTL_UNLOCKED, "Black", &v) && v == 1, "unlocked black");
    CHECK(!pin_controls_parse_value(PIN_CTL_UNLOCKED, "patch", &v), "unlocked: no patch");
    expect_text(PIN_CTL_UNLOCKED, 0, "Pass through");
    expect_text(PIN_CTL_UNLOCKED, 2, "Repeat last frame");
    CHECK(!strcmp(pin_controls_choice_words(PIN_CTL_UNLOCKED), "pass|black|repeat"), "unlocked words");
    for (int sw = 0; sw < 2; sw++) {
        pin_control_t list[PIN_CTL_COUNT];
        int n = pin_controls_option_list(sw, list, PIN_CTL_COUNT), has = 0;
        for (int i = 0; i < n; i++)
            has |= list[i] == PIN_CTL_UNLOCKED;
        CHECK(has && *pin_controls_group(PIN_CTL_UNLOCKED, sw), "unlocked in both lists, its own group");
    }

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("OK: pin_controls\n");
    return 0;
}
