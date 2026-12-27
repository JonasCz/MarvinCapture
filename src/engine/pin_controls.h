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
 * The analog controls (pin_control_t) as data: label, range, default, how a GUI shows them,
 * the text for a value and the help, and their command-line names. Pure; the session keeps
 * the values (pin_session.c) and the core writes them to the decoder (pinnacle_analog.c).
 */

#ifndef PIN_CONTROLS_H
#define PIN_CONTROLS_H

#include "../api/pin_api.h"
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *label;          /* "Brightness" */
    int32_t min, max, step, def;
    pin_control_kind_t kind;
    const char *option;         /* the command-line option without "--": "brightness" */
    const char *help;
} pin_control_desc_t;

/* NULL for an id out of range. */
const pin_control_desc_t *pin_controls_desc(pin_control_t c);

pin_control_kind_t pin_controls_kind(pin_control_t c);
int32_t pin_controls_clamp(pin_control_t c, int32_t value);
void pin_controls_value_text(pin_control_t c, int32_t value, char *out, size_t cap);
/* The help and the label depend on the decoder for some controls (software = 0: hardware). */
const char *pin_controls_help(pin_control_t c, int software);
const char *pin_controls_label(pin_control_t c, int software);
/* pin_control_linked(). */
int pin_controls_linked(pin_control_t c, int32_t value, pin_control_t *ctl, int32_t *val, int cap);

/* PIN_CTL_CHROMA_DELAY (tenths of a pixel) as the hardware decoder does it: whole pixels, MIN..MAX. */
#define PIN_CHROMA_DELAY_HW_MIN (-3)
#define PIN_CHROMA_DELAY_HW_MAX 4
int pin_controls_chroma_delay_px(int32_t tenths);
/* The software decoder's measured levels for the video gain's tooltip; "" while now is 0. */
void pin_controls_peak_text(int now, int recent, char *out, size_t cap);

/* The control whose command-line option is name (without "--"); 0 if none. */
int pin_controls_from_option(const char *name, pin_control_t *out);

/* Parses a command-line value of control c: a number for a slider (in its units: dB * 10 for
 * the gains), on|off for a toggle, a choice's keyword (pin_controls_choice_words) or its
 * number. 0 if it is none of them or out of range. */
int pin_controls_parse_value(pin_control_t c, const char *text, int32_t *out);

/* The command-line keywords of a choice, "narrow|nominal|medium|wide"; "" for other kinds. */
const char *pin_controls_choice_words(pin_control_t c);

/* pin_decoder_option_list(), pin_control_group(), pin_control_note() (pin_api.h). */
int pin_controls_option_list(int software, pin_control_t *out, int cap);
const char *pin_controls_group(pin_control_t c, int software);
const char *pin_controls_note(pin_control_t c);
const char *pin_controls_disabled_text(pin_control_t c);

#endif /* PIN_CONTROLS_H */
