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

#include "pin_controls.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Registers and defaults: pinnacle_analog.c (pinnacle_saa7113_reg). The defaults are what the
 * vendor's tables write, so a capture without any option set is unchanged. */
static const pin_control_desc_t g_ctl[PIN_CTL_COUNT] = {
    [PIN_CTL_BRIGHTNESS] = { "Brightness", 0, 255, 1, 128, PIN_CTL_KIND_SLIDER, "brightness", "" },
    [PIN_CTL_CONTRAST]   = { "Contrast", 0, 127, 1, 64, PIN_CTL_KIND_SLIDER, "contrast", "" },
    [PIN_CTL_SATURATION] = { "Saturation", 0, 127, 1, 64, PIN_CTL_KIND_SLIDER, "saturation", "" },
    [PIN_CTL_HUE]        = { "Hue", -128, 127, 1, 0, PIN_CTL_KIND_SLIDER, "hue",
                             "Colour tint. NTSC only: PAL and SECAM have no hue error to correct." },
    [PIN_CTL_SHARPNESS]  = { "Sharpness", 0, 3, 1, 2, PIN_CTL_KIND_SLIDER, "sharpness", "" },
    [PIN_CTL_AUDIO_GAIN] = { "Audio gain", -345, 120, 15, 0, PIN_CTL_KIND_SLIDER, "audio-gain", "" },
    [PIN_CTL_VIDEO_AGC]  = { "Automatic video gain", 0, 1, 1, 1, PIN_CTL_KIND_TOGGLE, NULL,
                             "Keeps the video level steady by itself. Turn it off for the fixed gain "
                             "below when the picture's brightness pumps, for example on a tape with "
                             "copy protection or a damaged sync." },
    [PIN_CTL_VIDEO_GAIN] = { "Video gain", -30, 60, 5, 0, PIN_CTL_KIND_SLIDER, "video-gain",
                             "The fixed video gain, -3 to +6 dB, while automatic video gain is off." },
    [PIN_CTL_WHITE_PEAK] = { "White peak limiter", 0, 1, 1, 0, PIN_CTL_KIND_TOGGLE, "white-peak",
                             "Lets the automatic video gain turn down when bright parts would clip. "
                             "Works with automatic video gain only." },
    [PIN_CTL_COLOUR_AGC] = { "Automatic colour gain", 0, 1, 1, 1, PIN_CTL_KIND_TOGGLE, NULL,
                             "Keeps the colour level steady by itself. Turn it off for the fixed "
                             "colour gain below. Not for SECAM, which keeps its own setting." },
    [PIN_CTL_COLOUR_GAIN] = { "Colour gain", 0, 127, 1, 36, PIN_CTL_KIND_SLIDER, "colour-gain",
                              "The fixed colour gain while automatic colour gain is off: 0 is 0.5 times, "
                              "36 nominal (1.125 times), 127 is 7.5 times." },
    [PIN_CTL_FORCE_COLOUR] = { "Force colour", 0, 1, 1, 0, PIN_CTL_KIND_TOGGLE, "force-colour",
                               "Keeps the colour on where the decoder would switch it off (the colour "
                               "killer): for tapes with weak colour that flickers to black and white." },
    [PIN_CTL_COLOUR_BANDWIDTH] = { "Colour bandwidth", 0, 3, 1, 1, PIN_CTL_KIND_CHOICE, "colour-bandwidth",
                                   "How much colour detail the decoder passes. Narrow cuts the colour "
                                   "noise of VHS; wide keeps more detail from S-Video, broadcast or DVD. "
                                   "Not for SECAM." },
    [PIN_CTL_COLOUR_LOCK] = { "Colour lock", 0, 2, 1, 0, PIN_CTL_KIND_CHOICE, "colour-lock",
                              "How quickly the decoder follows the colour carrier. Fast can steady "
                              "colour that wavers on a worn tape. Auto is the standard's own: fast for "
                              "PAL-M, PAL-N, PAL-60, NTSC 4.43 and NTSC-J. Not for SECAM." },
    [PIN_CTL_COMB_FILTER] = { "NTSC comb filter", 0, 1, 1, 0, PIN_CTL_KIND_TOGGLE, "comb-filter",
                              "NTSC only: the chroma comb filter, which removes rainbow patterns on fine "
                              "detail. Best on stable sources; on a tape it can blur colour edges." },
    [PIN_CTL_LUMA_DELAY] = { "Luma delay", -4, 3, 1, 0, PIN_CTL_KIND_SLIDER, "luma-delay",
                             "Moves the picture's brightness against its colour, in pixels, so colour "
                             "that sits beside the outlines (common with VHS) lines up again." },
    [PIN_CTL_PREFILTER] = { "Luma prefilter", 0, 1, 1, 0, PIN_CTL_KIND_TOGGLE, "prefilter",
                            "Lifts the fine detail of the brightness signal before the decoder's "
                            "sharpening, to make up for losses in a long cable or the source." },
    [PIN_CTL_PEAKING_CENTRE] = { "Sharpening centre", 0, 3, 1, 0, PIN_CTL_KIND_CHOICE, "peaking-centre",
                                 "The detail size that Sharpness works on. A lower frequency sharpens "
                                 "coarser detail, which suits VHS. Composite only: S-Video always uses "
                                 "4.1 MHz." },
    [PIN_CTL_DECODER] = { "Decoder", 0, 1, 1, 0, PIN_CTL_KIND_CHOICE, "decoder",
                          "Hardware: the video decoder chip makes the picture. Software: the raw samples "
                          "come over USB and this program decodes them, with line and frame time base "
                          "correction, also through a tape's damaged or missing vertical sync. Software does PAL, "
                          "NTSC, NTSC 4.43 and PAL-60 (S-Video and composite); the picture restarts when it changes." },
    [PIN_CTL_SW_AUTO_GAIN] = { "Automatic video gain", 0, 1, 1, 1, PIN_CTL_KIND_TOGGLE, "auto-gain",
                               "The decoder sets the input gain from what it measures, slowly: sync tips "
                               "clear of the bottom of the converter, white peaks clear of the top. Turn it "
                               "off for the fixed gain below." },
    [PIN_CTL_RESERVED_1] = { "Unused", 0, 1, 1, 1, PIN_CTL_KIND_TOGGLE, NULL,
                             "Unused (was the line time base correction, which is now always on)." },
    [PIN_CTL_SW_DELAY_LINE] = { "PAL delay line", 0, 1, 1, 1, PIN_CTL_KIND_TOGGLE, "delay-line",
                                "Averages the colour of neighbouring lines, which cancels hue errors "
                                "(PAL's own correction). Off keeps more vertical colour detail." },
    [PIN_CTL_SW_CHROMA_DELAY] = { "Colour delay", -40, 40, 5, 0, PIN_CTL_KIND_SLIDER, "chroma-delay",
                                  "Moves the colour against the brightness, in tenths of a pixel, so "
                                  "colour that sits beside the outlines lines up again." },
    [PIN_CTL_SW_H_POSITION] = { "Horizontal position", -40, 40, 1, 0, PIN_CTL_KIND_SLIDER, "h-position",
                                "Moves the picture left or right, in pixels." },
    [PIN_CTL_UNLOCKED] = { "While the sync is lost", 0, 1, 1, 0, PIN_CTL_KIND_CHOICE, "unlocked",
                           "What the file shows while the video decoder has lost the picture's vertical "
                           "sync: tape snow, the gap between two recordings, or the rolling picture of a "
                           "new recording until the decoder locks. Pass through keeps what the decoder "
                           "made; Repeat last frame hides it. Real pictures on a damaged stretch "
                           "of tape are kept either way." },
    [PIN_CTL_FIELD_ORDER] = { "Field order", 0, 1, 1, 0, PIN_CTL_KIND_CHOICE, "field-order",
                              "Which of the two fields of an interlaced frame comes first. The picture's "
                              "frames are built this way and the file is marked to match. Use Bottom field "
                              "first for DV material (a DV camera or deck on the analog input). The "
                              "picture restarts when it changes." },
    [PIN_CTL_SW_FULL_FRAME] = { "Full frame with blanking", 0, 1, 1, 0, PIN_CTL_KIND_TOGGLE, "full-frame",
                                "Records everything the source sends, not only the picture: the horizontal "
                                "blanking (left of the picture) and the vertical blanking interval (above it), "
                                "where teletext, captions and timecode are. The blanking is shown as the raw "
                                "signal, without colour. The file is 864 x 628 (PAL) or 864 x 528 (NTSC), with "
                                "the usual picture unchanged inside it. The picture restarts when it changes." },
};

static const char *const g_decoder[] = { "Hardware", "Software" };
static const char *const g_unlocked[] = { "Pass through", "Repeat last frame" };
static const char *const g_unlocked_words[] = { "pass", "repeat" };
static const char *const g_decoder_words[] = { "hardware", "software" };
static const char *const g_field[] = { "Top field first", "Bottom field first" };
static const char *const g_field_words[] = { "tff", "bff" };

static const char *const g_bandwidth[] = { "Narrow (620 kHz)", "Nominal (800 kHz)", "Medium (920 kHz)",
                                          "Wide (1000 kHz)" };
static const char *const g_bandwidth_words[] = { "narrow", "nominal", "medium", "wide" };
static const char *const g_lock[] = { "Auto", "Nominal", "Fast" };
static const char *const g_lock_words[] = { "auto", "nominal", "fast" };
static const char *const g_centre[] = { "4.1 MHz", "3.8 MHz", "2.9 MHz", "2.6 MHz" };
static const char *const g_centre_words[] = { "4.1", "3.8", "2.9", "2.6" };

const pin_control_desc_t *pin_controls_desc(pin_control_t c)
{
    return (unsigned)c < PIN_CTL_COUNT ? &g_ctl[c] : NULL;
}

pin_control_kind_t pin_controls_kind(pin_control_t c)
{
    const pin_control_desc_t *d = pin_controls_desc(c);
    return d ? d->kind : PIN_CTL_KIND_SLIDER;
}

int32_t pin_controls_clamp(pin_control_t c, int32_t value)
{
    const pin_control_desc_t *d = pin_controls_desc(c);
    if (!d) return value;
    return value < d->min ? d->min : value > d->max ? d->max : value;
}

const char *pin_controls_help(pin_control_t c)
{
    const pin_control_desc_t *d = pin_controls_desc(c);
    return d ? d->help : "";
}

static const char *const *choice_names(pin_control_t c, int words)
{
    switch (c) {
    case PIN_CTL_COLOUR_BANDWIDTH: return words ? g_bandwidth_words : g_bandwidth;
    case PIN_CTL_COLOUR_LOCK:      return words ? g_lock_words : g_lock;
    case PIN_CTL_PEAKING_CENTRE:   return words ? g_centre_words : g_centre;
    case PIN_CTL_DECODER:          return words ? g_decoder_words : g_decoder;
    case PIN_CTL_UNLOCKED:         return words ? g_unlocked_words : g_unlocked;
    case PIN_CTL_FIELD_ORDER:      return words ? g_field_words : g_field;
    default:                       return NULL;
    }
}

void pin_controls_value_text(pin_control_t c, int32_t value, char *out, size_t cap)
{
    if (!out || cap == 0) return;
    const pin_control_desc_t *d = pin_controls_desc(c);
    const char *const *names = choice_names(c, 0);
    if (d && d->kind == PIN_CTL_KIND_TOGGLE)
        snprintf(out, cap, "%s", value ? "On" : "Off");
    else if (names && value >= d->min && value <= d->max)
        snprintf(out, cap, "%s", names[value - d->min]);
    else if (c == PIN_CTL_AUDIO_GAIN || c == PIN_CTL_VIDEO_GAIN)
        snprintf(out, cap, value == 0 ? "0.0 dB" : "%+.1f dB", value / 10.0);
    else if (c == PIN_CTL_SW_CHROMA_DELAY)
        snprintf(out, cap, value == 0 ? "0.0 px" : "%+.1f px", value / 10.0);
    else if (c == PIN_CTL_LUMA_DELAY || c == PIN_CTL_SW_H_POSITION)
        snprintf(out, cap, value == 0 ? "0 px" : "%+d px", (int)value);
    else
        snprintf(out, cap, "%d", (int)value);
}

int pin_controls_from_option(const char *name, pin_control_t *out)
{
    if (!name) return 0;
    if (strcmp(name, "color-gain") == 0) name = "colour-gain";   /* the other spelling */
    else if (strcmp(name, "force-color") == 0) name = "force-colour";
    else if (strcmp(name, "color-bandwidth") == 0) name = "colour-bandwidth";
    else if (strcmp(name, "color-lock") == 0) name = "colour-lock";
    else if (strcmp(name, "peaking-center") == 0) name = "peaking-centre";
    for (int c = 0; c < PIN_CTL_COUNT; c++)
        if (g_ctl[c].option && strcmp(name, g_ctl[c].option) == 0) {
            *out = (pin_control_t)c;
            return 1;
        }
    return 0;
}

static int word_eq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
    return *a == *b;
}

int pin_controls_parse_value(pin_control_t c, const char *text, int32_t *out)
{
    const pin_control_desc_t *d = pin_controls_desc(c);
    if (!d || !text || !*text) return 0;
    if (d->kind == PIN_CTL_KIND_TOGGLE) {
        if (word_eq(text, "on") || strcmp(text, "1") == 0) { *out = 1; return 1; }
        if (word_eq(text, "off") || strcmp(text, "0") == 0) { *out = 0; return 1; }
        return 0;
    }
    const char *const *words = choice_names(c, 1);
    if (words)
        for (int32_t v = d->min; v <= d->max; v++)
            if (word_eq(text, words[v - d->min])) { *out = v; return 1; }
    char *end = NULL;
    long v = strtol(text, &end, 10);
    if (!end || *end || v < d->min || v > d->max)
        return 0;
    *out = (int32_t)v;
    return 1;
}

const char *pin_controls_choice_words(pin_control_t c)
{
    switch (c) {
    case PIN_CTL_COLOUR_BANDWIDTH: return "narrow|nominal|medium|wide";
    case PIN_CTL_COLOUR_LOCK:      return "auto|nominal|fast";
    case PIN_CTL_PEAKING_CENTRE:   return "4.1|3.8|2.9|2.6";
    case PIN_CTL_DECODER:          return "hardware|software";
    case PIN_CTL_UNLOCKED:         return "pass|repeat";
    case PIN_CTL_FIELD_ORDER:      return "tff|bff";
    default:                       return "";
    }
}

static const pin_control_t g_hw_list[] = {
    PIN_CTL_DECODER, PIN_CTL_VIDEO_AGC, PIN_CTL_VIDEO_GAIN, PIN_CTL_WHITE_PEAK, PIN_CTL_COLOUR_AGC,
    PIN_CTL_COLOUR_GAIN, PIN_CTL_FORCE_COLOUR, PIN_CTL_COLOUR_BANDWIDTH, PIN_CTL_COLOUR_LOCK,
    PIN_CTL_COMB_FILTER, PIN_CTL_LUMA_DELAY, PIN_CTL_PREFILTER, PIN_CTL_PEAKING_CENTRE, PIN_CTL_FIELD_ORDER,
    PIN_CTL_UNLOCKED,
};
static const pin_control_t g_sw_list[] = {
    PIN_CTL_DECODER, PIN_CTL_SW_AUTO_GAIN, PIN_CTL_VIDEO_GAIN, PIN_CTL_FORCE_COLOUR,
    PIN_CTL_SW_DELAY_LINE, PIN_CTL_SW_CHROMA_DELAY, PIN_CTL_SW_H_POSITION, PIN_CTL_FIELD_ORDER,
    PIN_CTL_SW_FULL_FRAME, PIN_CTL_UNLOCKED,
};

int pin_controls_option_list(int software, pin_control_t *out, int cap)
{
    const pin_control_t *l = software ? g_sw_list : g_hw_list;
    int n = software ? (int)(sizeof(g_sw_list) / sizeof(g_sw_list[0])) : (int)(sizeof(g_hw_list) / sizeof(g_hw_list[0]));
    for (int i = 0; i < n && out && i < cap; i++)
        out[i] = l[i];
    return n;
}

const char *pin_controls_group(pin_control_t c, int software)
{
    if (software) {
        switch (c) {
        case PIN_CTL_SW_AUTO_GAIN: return "Video level";
        case PIN_CTL_FORCE_COLOUR: return "Colour";
        case PIN_CTL_SW_H_POSITION: return "Picture";
        case PIN_CTL_FIELD_ORDER:  return "Frames";
        case PIN_CTL_UNLOCKED:     return "Lost sync";
        default:                   return "";
        }
    }
    switch (c) {
    case PIN_CTL_VIDEO_AGC:  return "Video level";
    case PIN_CTL_COLOUR_AGC: return "Colour";
    case PIN_CTL_LUMA_DELAY: return "Luma";
    case PIN_CTL_FIELD_ORDER: return "Frames";
    case PIN_CTL_UNLOCKED:   return "Lost sync";
    default:                 return "";
    }
}

const char *pin_controls_disabled_text(pin_control_t c)
{
    if (c == PIN_CTL_DECODER)
        return "Can be changed when the capture has ended: the picture restarts with the other decoder.";
    if (c == PIN_CTL_FIELD_ORDER)
        return "Can be changed when the capture has ended: the picture restarts with the other order.";
    if (c == PIN_CTL_SW_FULL_FRAME)
        return "Can be changed when the capture has ended: the picture restarts at the other size.";
    return "";
}

const char *pin_controls_note(pin_control_t c)
{
    if (c == PIN_CTL_DECODER)
        return "Software provides line & frame TBC functions, hardware uses the video decoder IC for "
               "processing.";
    if (c == PIN_CTL_SW_FULL_FRAME)
        return "The sync pulses are darker than black and are cut off. To see them, set Contrast to 48 and "
               "Brightness to 198.";
    return "";
}
