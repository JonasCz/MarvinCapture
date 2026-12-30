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

/*
 * The analog controls (marvin_control_t) as data: label, range, default, how a GUI shows them,
 * the text for a value and the help, and their command-line names. Pure; the session keeps
 * the values (marvin_session.c) and the core writes them to the decoder (marvin_hw_analog.c).
 */

#ifndef MARVIN_CONTROLS_H
#define MARVIN_CONTROLS_H

#include "../api/marvin_api.h"
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *label;          /* "Brightness" */
    int32_t min, max, step, def;
    marvin_control_kind_t kind;
    const char *option;         /* the command-line option without "--": "brightness" */
    const char *help;
} marvin_control_desc_t;

/* NULL for an id out of range. */
const marvin_control_desc_t *marvin_controls_desc(marvin_control_t c);

marvin_control_kind_t marvin_controls_kind(marvin_control_t c);
int32_t marvin_controls_clamp(marvin_control_t c, int32_t value);
void marvin_controls_value_text(marvin_control_t c, int32_t value, char *out, size_t cap);
/* The help and the label depend on the decoder for some controls (software = 0: hardware). */
const char *marvin_controls_help(marvin_control_t c, int software);
const char *marvin_controls_label(marvin_control_t c, int software);
/* marvin_control_linked(). */
int marvin_controls_linked(marvin_control_t c, int32_t value, marvin_control_t *ctl, int32_t *val, int cap);

/* MARVIN_CTL_CHROMA_DELAY (tenths of a pixel) as the hardware decoder does it: whole pixels, MIN..MAX. */
#define MARVIN_CHROMA_DELAY_HW_MIN (-3)
#define MARVIN_CHROMA_DELAY_HW_MAX 4
int marvin_controls_chroma_delay_px(int32_t tenths);
/* The software decoder's measured levels for the video gain's tooltip; "" while now is 0. */
void marvin_controls_peak_text(int now, int recent, char *out, size_t cap);

/* The control whose command-line option is name (without "--"); 0 if none. */
int marvin_controls_from_option(const char *name, marvin_control_t *out);

/* Parses a command-line value of control c: a number for a slider (in its units: dB * 10 for
 * the gains), on|off for a toggle, a choice's keyword (marvin_controls_choice_words) or its
 * number. 0 if it is none of them or out of range. */
int marvin_controls_parse_value(marvin_control_t c, const char *text, int32_t *out);

/* The command-line keywords of a choice, "narrow|nominal|medium|wide"; "" for other kinds. */
const char *marvin_controls_choice_words(marvin_control_t c);

/* marvin_decoder_option_list(), marvin_control_group(), marvin_control_note() (marvin_api.h). */
int marvin_controls_option_list(int software, marvin_control_t *out, int cap);
const char *marvin_controls_group(marvin_control_t c, int software);
const char *marvin_controls_note(marvin_control_t c);
const char *marvin_controls_disabled_text(marvin_control_t c);

#endif /* MARVIN_CONTROLS_H */
