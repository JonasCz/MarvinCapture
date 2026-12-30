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

#include "marvin_controls.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HELP_GAIN_HW "Set the video input gain automatically, or manually if auto-gain produces undesired " \
                     "results, such as brightness changes."
#define HELP_GAIN_SW "Set the input gain of the ADC automatically. Note: to change the brightness or other " \
                     "properties of the picture, use the relevant sliders, not this one. Use this only if " \
                     "\"Auto\" produces undesired results, such as brightness changes."

/* Registers and defaults: marvin_hw_analog.c (marvin_hw_saa7113_reg). The defaults are what the
 * vendor's tables write, so a capture without any option set is unchanged. */
static const marvin_control_desc_t g_ctl[MARVIN_CTL_COUNT] = {
    [MARVIN_CTL_BRIGHTNESS] = { "Brightness", 0, 255, 1, 128, MARVIN_CTL_KIND_SLIDER, "brightness", "" },
    [MARVIN_CTL_CONTRAST]  = { "Contrast", 0, 127, 1, 64, MARVIN_CTL_KIND_SLIDER, "contrast", "" },
    [MARVIN_CTL_SATURATION] = { "Saturation", 0, 127, 1, 64, MARVIN_CTL_KIND_SLIDER, "saturation", "" },
    [MARVIN_CTL_HUE]     = { "Hue", -128, 127, 1, 0, MARVIN_CTL_KIND_SLIDER, "hue",
                             "Colour tint. NTSC only: PAL and SECAM have no hue error to correct." },
    [MARVIN_CTL_SHARPNESS]  = { "Sharpness", 0, 3, 1, 2, MARVIN_CTL_KIND_SLIDER, "sharpness", "" },
    [MARVIN_CTL_AUDIO_GAIN] = { "Audio gain", -345, 120, 15, 0, MARVIN_CTL_KIND_SLIDER, "audio-gain", "" },
    [MARVIN_CTL_VIDEO_AGC]  = { "Automatic video gain", 0, 1, 1, 1, MARVIN_CTL_KIND_TOGGLE, NULL, HELP_GAIN_HW },
    [MARVIN_CTL_VIDEO_GAIN] = { "Video gain", -30, 60, 1, 0, MARVIN_CTL_KIND_SLIDER, "video-gain", HELP_GAIN_HW },
    [MARVIN_CTL_WHITE_PEAK] = { "White peak limiter", 0, 1, 1, 0, MARVIN_CTL_KIND_TOGGLE, "white-peak",
                             "Lets the automatic video gain turn down when bright parts would clip. "
                             "Works with automatic video gain only." },
    [MARVIN_CTL_COLOUR_AGC] = { "Automatic colour gain", 0, 1, 1, 1, MARVIN_CTL_KIND_TOGGLE, NULL,
                             "Keeps the colour level steady by itself. Turn it off for the fixed "
                             "colour gain below. Not for SECAM, which keeps its own setting." },
    [MARVIN_CTL_COLOUR_GAIN] = { "Colour gain", 0, 127, 1, 36, MARVIN_CTL_KIND_SLIDER, "colour-gain",
                              "The fixed colour gain while automatic colour gain is off: 0 is 0.5 times, "
                              "36 nominal (1.125 times), 127 is 7.5 times." },
    [MARVIN_CTL_FORCE_COLOUR] = { "Force colour", 0, 1, 1, 0, MARVIN_CTL_KIND_TOGGLE, "force-colour",
                               "Keeps the colour on where the decoder would switch it off (the colour "
                               "killer): for tapes with weak colour that flickers to black and white." },
    [MARVIN_CTL_COLOUR_BANDWIDTH] = { "Colour bandwidth", 0, 3, 1, 1, MARVIN_CTL_KIND_CHOICE, "colour-bandwidth",
                                   "How much colour detail the decoder passes. Narrow cuts the colour "
                                   "noise of VHS; wide keeps more detail from S-Video, broadcast or DVD. "
                                   "Not for SECAM." },
    [MARVIN_CTL_COLOUR_LOCK] = { "Colour lock", 0, 2, 1, 0, MARVIN_CTL_KIND_CHOICE, "colour-lock",
                              "How quickly the decoder follows the colour carrier. Fast can steady "
                              "colour that wavers on a worn tape. Auto is the standard's own: fast for "
                              "PAL-M, PAL-N, PAL-60, NTSC 4.43 and NTSC-J. Not for SECAM." },
    [MARVIN_CTL_COMB_FILTER] = { "NTSC comb filter", 0, 1, 1, 0, MARVIN_CTL_KIND_TOGGLE, "comb-filter",
                              "NTSC only: the chroma comb filter, which removes rainbow patterns on fine "
                              "detail. Best on stable sources; on a tape it can blur colour edges." },
    [MARVIN_CTL_RESERVED_2] = { "Unused", 0, 1, 1, 0, MARVIN_CTL_KIND_TOGGLE, NULL,
                             "Unused (was the luma delay, now the chroma delay of both decoders)." },
    [MARVIN_CTL_PREFILTER] = { "Luma prefilter", 0, 1, 1, 0, MARVIN_CTL_KIND_TOGGLE, "prefilter",
                            "Lifts the fine detail of the brightness signal before the decoder's "
                            "sharpening, to make up for losses in a long cable or the source." },
    [MARVIN_CTL_PEAKING_CENTRE] = { "Sharpening centre", 0, 3, 1, 0, MARVIN_CTL_KIND_CHOICE, "peaking-centre",
                                 "The detail size that Sharpness works on. A lower frequency sharpens "
                                 "coarser detail, which suits VHS. Composite only: S-Video always uses "
                                 "4.1 MHz." },
    [MARVIN_CTL_DECODER] = { "Decoder", 0, 1, 1, 0, MARVIN_CTL_KIND_CHOICE, "decoder",
                          "Hardware: the video decoder chip makes the picture. Software: the raw samples "
                          "come over USB and this program decodes them, with line and frame time base "
                          "correction, also through a tape's damaged or missing vertical sync. Software does PAL, "
                          "NTSC, NTSC 4.43 and PAL-60 (S-Video and composite)." },
    [MARVIN_CTL_SW_AUTO_GAIN] = { "Automatic gain", 0, 1, 1, 1, MARVIN_CTL_KIND_TOGGLE, "auto-gain", HELP_GAIN_SW },
    [MARVIN_CTL_RESERVED_1] = { "Unused", 0, 1, 1, 1, MARVIN_CTL_KIND_TOGGLE, NULL,
                             "Unused (was the line time base correction, which is now always on)." },
    [MARVIN_CTL_SW_DELAY_LINE] = { "PAL delay line", 0, 1, 1, 1, MARVIN_CTL_KIND_TOGGLE, "delay-line",
                                "Averages the chroma of neighbouring lines, which cancels hue errors. "
                                "On: less chroma noise. Off: more chroma detail." },
    [MARVIN_CTL_CHROMA_DELAY] = { "Chroma delay", -40, 40, 5, 0, MARVIN_CTL_KIND_SLIDER, "chroma-delay",
                               "Shift chroma left by up to 3px or right by up to 4px, can be used to fix "
                               "colour bleeding on edges." },
    [MARVIN_CTL_SW_H_POSITION] = { "Horizontal position", -40, 40, 1, 0, MARVIN_CTL_KIND_SLIDER, "h-position",
                                "Moves the picture left or right, in pixels." },
    [MARVIN_CTL_UNLOCKED] = { "While the sync is lost", 0, 1, 1, 0, MARVIN_CTL_KIND_CHOICE, "unlocked",
                           "Pass through when possible: shows whatever is passed to the input (snow, noise, "
                           "garbled frames). The last frame is held only when no usable frame arrives.\n"
                           "Repeat last: holds the last frame when there is no input sync.\n"
                           "This option is only relevant for unstable inputs such as tape." },
    [MARVIN_CTL_FIELD_ORDER] = { "Field order", 0, 1, 1, 0, MARVIN_CTL_KIND_CHOICE, "field-order",
                              "Which of the two fields of an interlaced frame comes first. The picture's "
                              "frames are built this way and the file is marked to match. Use Bottom field "
                              "first for DV material (a DV camera or deck on the analog input)." },
    [MARVIN_CTL_SW_FULL_FRAME] = { "Full frame with blanking", 0, 1, 1, 0, MARVIN_CTL_KIND_TOGGLE, "full-frame",
                                "Capture full frame video with horizontal and vertical blanking included. "
                                "The output file is 864 x 628 (PAL) or 864 x 528 (NTSC). This will adjust brightness and contrast to render blanking visible, adjust it further as needed." },
};

static const char *const g_decoder[] = { "Hardware", "Software" };
static const char *const g_unlocked[] = { "Pass through when possible", "Repeat last frame" };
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

const marvin_control_desc_t *marvin_controls_desc(marvin_control_t c)
{
    return (unsigned)c < MARVIN_CTL_COUNT ? &g_ctl[c] : NULL;
}

marvin_control_kind_t marvin_controls_kind(marvin_control_t c)
{
    const marvin_control_desc_t *d = marvin_controls_desc(c);
    return d ? d->kind : MARVIN_CTL_KIND_SLIDER;
}

int32_t marvin_controls_clamp(marvin_control_t c, int32_t value)
{
    const marvin_control_desc_t *d = marvin_controls_desc(c);
    if (!d) return value;
    return value < d->min ? d->min : value > d->max ? d->max : value;
}

const char *marvin_controls_help(marvin_control_t c, int software)
{
    const marvin_control_desc_t *d = marvin_controls_desc(c);
    if (software && c == MARVIN_CTL_VIDEO_GAIN)
        return HELP_GAIN_SW;
    if (software && c == MARVIN_CTL_CHROMA_DELAY)
        return "Shift chroma left / right by up to 4px, can be used to fix colour bleeding on edges. "
               "S-Video only.";
    return d ? d->help : "";
}

const char *marvin_controls_label(marvin_control_t c, int software)
{
    const marvin_control_desc_t *d = marvin_controls_desc(c);
    if (software && c == MARVIN_CTL_VIDEO_GAIN)
        return "Manual gain";
    return d ? d->label : "";
}

int marvin_controls_linked(marvin_control_t c, int32_t value, marvin_control_t *ctl, int32_t *val, int cap)
{
    if (c != MARVIN_CTL_SW_FULL_FRAME)
        return 0;
    /* the blanking is black or near it: lifted and flattened so that it can be seen */
    const marvin_control_t l[] = { MARVIN_CTL_BRIGHTNESS, MARVIN_CTL_CONTRAST };
    const int32_t v[] = { 155, 55 };
    for (int i = 0; i < 2 && i < cap; i++) {
        ctl[i] = l[i];
        val[i] = value ? v[i] : g_ctl[l[i]].def;
    }
    return 2;
}

int marvin_controls_chroma_delay_px(int32_t tenths)
{
    int px = (int)(tenths < 0 ? tenths - 5 : tenths + 5) / 10;
    return px < MARVIN_CHROMA_DELAY_HW_MIN ? MARVIN_CHROMA_DELAY_HW_MIN
           : px > MARVIN_CHROMA_DELAY_HW_MAX ? MARVIN_CHROMA_DELAY_HW_MAX : px;
}

static const char *const *choice_names(marvin_control_t c, int words)
{
    switch (c) {
    case MARVIN_CTL_COLOUR_BANDWIDTH: return words ? g_bandwidth_words : g_bandwidth;
    case MARVIN_CTL_COLOUR_LOCK:    return words ? g_lock_words : g_lock;
    case MARVIN_CTL_PEAKING_CENTRE: return words ? g_centre_words : g_centre;
    case MARVIN_CTL_DECODER:        return words ? g_decoder_words : g_decoder;
    case MARVIN_CTL_UNLOCKED:       return words ? g_unlocked_words : g_unlocked;
    case MARVIN_CTL_FIELD_ORDER:    return words ? g_field_words : g_field;
    default:                        return NULL;
    }
}

void marvin_controls_peak_text(int now, int recent, char *out, size_t cap)
{
    if (!cap) return;
    out[0] = 0;
    if (now > 0)
        snprintf(out, cap, "Peak level now %d, highest in the last 5 minutes %d (of 255, at this gain).",
                 now, recent > 0 ? recent : now);
}

void marvin_controls_value_text(marvin_control_t c, int32_t value, char *out, size_t cap)
{
    if (!out || cap == 0) return;
    const marvin_control_desc_t *d = marvin_controls_desc(c);
    const char *const *names = choice_names(c, 0);
    if (d && d->kind == MARVIN_CTL_KIND_TOGGLE)
        snprintf(out, cap, "%s", value ? "On" : "Off");
    else if (names && value >= d->min && value <= d->max)
        snprintf(out, cap, "%s", names[value - d->min]);
    else if (c == MARVIN_CTL_AUDIO_GAIN || c == MARVIN_CTL_VIDEO_GAIN)
        snprintf(out, cap, value == 0 ? "0.0 dB" : "%+.1f dB", value / 10.0);
    else if (c == MARVIN_CTL_CHROMA_DELAY)
        snprintf(out, cap, value == 0 ? "0.0 px" : "%+.1f px", value / 10.0);
    else if (c == MARVIN_CTL_SW_H_POSITION)
        snprintf(out, cap, value == 0 ? "0 px" : "%+d px", (int)value);
    else
        snprintf(out, cap, "%d", (int)value);
}

int marvin_controls_from_option(const char *name, marvin_control_t *out)
{
    if (!name) return 0;
    if (strcmp(name, "color-gain") == 0) name = "colour-gain";   /* the other spelling */
    else if (strcmp(name, "force-color") == 0) name = "force-colour";
    else if (strcmp(name, "color-bandwidth") == 0) name = "colour-bandwidth";
    else if (strcmp(name, "color-lock") == 0) name = "colour-lock";
    else if (strcmp(name, "peaking-center") == 0) name = "peaking-centre";
    for (int c = 0; c < MARVIN_CTL_COUNT; c++)
        if (g_ctl[c].option && strcmp(name, g_ctl[c].option) == 0) {
            *out = (marvin_control_t)c;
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

int marvin_controls_parse_value(marvin_control_t c, const char *text, int32_t *out)
{
    const marvin_control_desc_t *d = marvin_controls_desc(c);
    if (!d || !text || !*text) return 0;
    if (d->kind == MARVIN_CTL_KIND_TOGGLE) {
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

const char *marvin_controls_choice_words(marvin_control_t c)
{
    switch (c) {
    case MARVIN_CTL_COLOUR_BANDWIDTH: return "narrow|nominal|medium|wide";
    case MARVIN_CTL_COLOUR_LOCK:    return "auto|nominal|fast";
    case MARVIN_CTL_PEAKING_CENTRE: return "4.1|3.8|2.9|2.6";
    case MARVIN_CTL_DECODER:        return "hardware|software";
    case MARVIN_CTL_UNLOCKED:       return "pass|repeat";
    case MARVIN_CTL_FIELD_ORDER:    return "tff|bff";
    default:                        return "";
    }
}

static const marvin_control_t g_hw_list[] = {
    MARVIN_CTL_DECODER, MARVIN_CTL_VIDEO_AGC, MARVIN_CTL_VIDEO_GAIN, MARVIN_CTL_WHITE_PEAK, MARVIN_CTL_COLOUR_AGC,
    MARVIN_CTL_COLOUR_GAIN, MARVIN_CTL_FORCE_COLOUR, MARVIN_CTL_COLOUR_BANDWIDTH, MARVIN_CTL_COLOUR_LOCK,
    MARVIN_CTL_COMB_FILTER, MARVIN_CTL_CHROMA_DELAY, MARVIN_CTL_PREFILTER, MARVIN_CTL_PEAKING_CENTRE, MARVIN_CTL_FIELD_ORDER,
    MARVIN_CTL_UNLOCKED,
};
static const marvin_control_t g_sw_list[] = {
    MARVIN_CTL_DECODER, MARVIN_CTL_SW_AUTO_GAIN, MARVIN_CTL_VIDEO_GAIN, MARVIN_CTL_FORCE_COLOUR,
    MARVIN_CTL_SW_DELAY_LINE, MARVIN_CTL_CHROMA_DELAY, MARVIN_CTL_SW_H_POSITION, MARVIN_CTL_FIELD_ORDER,
    MARVIN_CTL_SW_FULL_FRAME, MARVIN_CTL_UNLOCKED,
};

int marvin_controls_option_list(int software, marvin_control_t *out, int cap)
{
    const marvin_control_t *l = software ? g_sw_list : g_hw_list;
    int n = software ? (int)(sizeof(g_sw_list) / sizeof(g_sw_list[0])) : (int)(sizeof(g_hw_list) / sizeof(g_hw_list[0]));
    for (int i = 0; i < n && out && i < cap; i++)
        out[i] = l[i];
    return n;
}

const char *marvin_controls_group(marvin_control_t c, int software)
{
    if (software) {
        switch (c) {
        case MARVIN_CTL_SW_AUTO_GAIN: return "Input gain";
        case MARVIN_CTL_FORCE_COLOUR: return "Colour";
        case MARVIN_CTL_SW_H_POSITION: return "Picture";
        case MARVIN_CTL_FIELD_ORDER: return "Frames";
        case MARVIN_CTL_UNLOCKED:    return "Lost sync";
        default:                     return "";
        }
    }
    switch (c) {
    case MARVIN_CTL_VIDEO_AGC:  return "Video level";
    case MARVIN_CTL_COLOUR_AGC: return "Colour";
    case MARVIN_CTL_PREFILTER:  return "Luma";
    case MARVIN_CTL_FIELD_ORDER: return "Frames";
    case MARVIN_CTL_UNLOCKED: return "Lost sync";
    default:                  return "";
    }
}

const char *marvin_controls_disabled_text(marvin_control_t c)
{
    if (c == MARVIN_CTL_DECODER || c == MARVIN_CTL_FIELD_ORDER || c == MARVIN_CTL_SW_FULL_FRAME)
        return "Can be changed when the capture has ended.";
    return "";
}

const char *marvin_controls_note(marvin_control_t c)
{
    if (c == MARVIN_CTL_DECODER)
        return "_Hardware_ uses the SAA7113 video decoder IC for processing, _software_ retrieves the raw samples "
               "from the SAA7113's ADC, and assembles the output image in software, "
               "providing line & frame TBC functions.";
    return "";
}
