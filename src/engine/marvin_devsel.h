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
 * Device listing and selection shared by MarvinCaptureCLI (through marvin_enumerate()) and the developer
 * tool MarvinFpgaTool (-d, --list-devices): what a listing entry says about a
 * unit (state, serial, hub depth), the text table --list-devices prints, and how -d ID picks a
 * unit for an output (an id such as usb:2-1, a serial, or nothing = the first free unit
 * that can do the output). Which models can do an output is marvin_hw_model_can_output().
 */

#ifndef MARVIN_DEVSEL_H
#define MARVIN_DEVSEL_H

#include "../api/marvin_api.h"
#include "../core/marvin_hw_enum.h"
#include "../core/marvin_hw_model.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Fills d for the unit e (all of it: d->size is set to sizeof(*d)): name, ids, state (a unit this
 * process holds is OPEN_HERE, one another process is loading is PREPARING), hub depth and the
 * serial (the GUID the holder published in the lock record, else probed once per plug-in with a
 * short open of a free unit, cached; "" when not known). */
void marvin_devsel_fill_info(const marvin_hw_enum_entry_t *e, marvin_device_info_t *d);

/* marvin_devsel_fill_info() with probe 0: the serial only from the lock record or the cache, the
 * unit is never opened. */
void marvin_devsel_fill_info_probe(const marvin_hw_enum_entry_t *e, marvin_device_info_t *d, int probe);

/* 1 if want names a unit by its USB port id ("usb:2-3"), not by serial or label. marvin_open() uses such an id without looking at other
 * units, and so do the lookups below. */
int marvin_devsel_is_explicit_id(const char *want);

/* The unit this process has open (MARVIN_DEV_OPEN_HERE) among the n entries, for a session opened
 * with want, in *out: 1 found, else 0. With an explicit id (marvin_devsel_is_explicit_id) only the
 * entry with that id is looked at and nothing is probed: no other unit is opened. Otherwise
 * every entry is filled as marvin_devsel_fill_info() does (which may probe free units' serials). */
int marvin_devsel_open_unit_info(const marvin_hw_enum_entry_t *entries, int n, const char *want,
                                 marvin_device_info_t *out);

/* marvin_devsel_list() that opens no unit: no serial probe (a serial only from a lock record or
 * read earlier). */
int marvin_devsel_list_quiet(marvin_device_info_t *out, int max);

/* A free unit's serial for a lookup by serial (marvin_open): from this process's cache when read
 * before (same plug-in), else read passively (marvin_hw_read_guid, under the unit's lock as a
 * hand-over) and cached. 0 and serial[17] filled; 1 busy (lock or interface held elsewhere: ask
 * again); -1 no GUID / no open. */
int marvin_devsel_probe_serial(const marvin_hw_enum_entry_t *e, char serial[17]);

/* Tests: fn stands in for the short passive open that reads a free unit's GUID (returns 1 and
 * the GUID, 0 asked but no GUID, -1 not asked: busy); NULL = the real probe
 * (marvin_hw_read_guid). Clears the cache. */
typedef int (*marvin_devsel_prober_fn)(const char *id, uint32_t *guid_hi, uint32_t *guid_lo);
void marvin_devsel_set_prober(marvin_devsel_prober_fn fn);

/* The Marvin units on the USB bus (no replay device) as marvin_device_info_t. Fills up to max,
 * returns how many exist (may be more than max). */
int marvin_devsel_list(marvin_device_info_t *out, int max);

/* 1 if the unit's model can do the output. */
int marvin_devsel_can_output(const marvin_device_info_t *d, marvin_hw_output_t kind);

/* "ready", "in use", ... as --list-devices prints a state. */
const char *marvin_devsel_state_name(marvin_dev_state_t s);

/* --list-devices: the table of the first `shown` of the n devs as text in out (no devices: "No
 * devices found."; at most cap bytes, 16 devices take under 2 KB). With kind >= 0 (a MARVIN_HW_OUT_*
 * value) it has a column that says whether each unit can do that output, headed "DV out" or
 * "analog out"; kind < 0: no such column, as MarvinCaptureCLI prints it. *no_driver / *behind_hub
 * (may be NULL) are set to 1 when a unit has no driver / sits behind a USB hub. Returns the number
 * of rows. */
int marvin_devsel_table_text(char *out, size_t cap, const marvin_device_info_t *devs, int n, int shown,
                             int kind, int *no_driver, int *behind_hub);

/* 1 if s is a unit's serial: as marvin_device_info_t.serial has it (16 hex digits, the 1394 GUID),
 * or as the box label and marvin_devsel_serial_text() show it (the last 8 digits, or the whole
 * 18-digit label number). */
int marvin_devsel_looks_like_serial(const char *s);

/* The constant GUID every MovieBox Deluxe reports at FX2 RAM 0x78 (the same on every unit): not
 * unique to a unit. marvin_hw_read_guid no longer falls back to it (owner 2026-12-19: no GUID, no
 * open); kept so a serial of that form from elsewhere still shows "(not unique)". The unit's real
 * GUID is in its ID EEPROM (marvin_hw_deluxe_guid_parse) and shows like any other. */
#define MARVIN_DEVSEL_DELUXE_GUID "FFFF01010909A4A4"

/* The serial as on the device's box label. The label number has 18 decimal digits; its last 8
 * are the GUID's low word (500-USB: label 241000845161702907, GUID 00308d12 03ad82fb, 0x03ad82fb
 * = 61702907), the first 10 are not in the GUID. So a 16-hex serial shows as the low word
 * in decimal, at least 8 digits ("61702907"), with " (not unique)" after it for the fallback GUID all
 * MovieBox Deluxe units share (MARVIN_DEVSEL_DELUXE_GUID). The first 10 label digits are not shown:
 * the 500/700 store none of them; the Deluxe's EEPROM holds the first 9 but not the 10th, which
 * is no check digit of a common scheme (Luhn, EAN 3/1, mod 11 tried on both labels). Anything else (e.g. "" or "REPLAY") is copied as is. */
void marvin_devsel_serial_text(const char *serial, char *out, size_t cap);

/* 0 for a 16-hex serial known to be shared by several units (MARVIN_DEVSEL_DELUXE_GUID), else 1. */
int marvin_devsel_serial_unique(const char *serial);

/* 1 if want (-d) names the unit with serial (16 hex): the same 16 hex digits (any letter case),
 * or the label form marvin_devsel_looks_like_serial() accepts whose last digits are the ones
 * marvin_devsel_serial_text() shows. */
int marvin_devsel_serial_matches(const char *serial, const char *want);

/* The name the user gave the unit (the GUIs' "Relabel device", settings.ini), by its serial,
 * else its id: 1 and out filled, 0 when it has none (also without a settings file). */
int marvin_devsel_label(const char *serial, const char *id, char *out, size_t cap);

/* 1 if want is the unit's label (letter case ignored). */
int marvin_devsel_label_matches(const char *serial, const char *id, const char *want);

/* 1 if want (-d, not a listed id) names the unit: by serial (marvin_devsel_serial_matches()) when it
 * has the form of one, else by label. serial may be "" (not known): the label is then the one
 * stored under the id. */
int marvin_devsel_unit_matches(const char *serial, const char *id, const char *want);

/* Why opening want found no unit while `connected` (> 0) others are attached, naming want:
 * "no connected device has the serial or label "x" (5 connected)". For a label it also says when the
 * labels came from a packaged app's private copy of the settings (marvin_settings_private_copy()). */
void marvin_devsel_no_match_text(const char *want, int connected, char *out, size_t cap);

/* The same with that package's name given ("" or NULL: the settings are the user's own). */
void marvin_devsel_no_match_text_for(const char *want, int connected, const char *package, char *out, size_t cap);

/* -d ID for an output of kind: picks the unit among the n listed. want is NULL, "" or "first"
 * (the first free unit that can do the output), a listed id ("usb:2-1"), a label, or a serial of a listed
 * unit (marvin_devsel_serial_matches(): 16 hex digits, any letter case, or as on its label).
 * Returns 0 and the index in *index. Otherwise -1,
 * with err filled with a message that names the problem and, where it helps, the units that
 * would do: the id/serial matches no unit, the unit cannot do the output, it is in use by
 * another process, it has no driver, or no unit is free. */
int marvin_devsel_pick(const marvin_device_info_t *devs, int n, marvin_hw_output_t kind, const char *want,
                       int *index, char *err, size_t err_cap);

/* --list-devices -d WANT: keeps, in place and in order, the entries WANT names as marvin_devsel_pick()
 * finds a unit: the id exactly as listed, else the units whose serial
 * (marvin_devsel_serial_matches) or label matches it. WANT NULL / "" / "first": every entry kept. Returns how many
 * are kept (0: none matches). */
int marvin_devsel_filter(marvin_device_info_t *devs, int n, const char *want);

/* Which listed unit a GUI opens while it has none open (marvin_device_pick_initial() builds the
 * user's note from this). A unit is usable when its state is READY or OPEN_HERE. */
typedef enum {
    MARVIN_DEVSEL_ASK_NONE = 0, /* nothing asked for (or an unrecognised remembered value: ignored) */
    MARVIN_DEVSEL_ASK_OK,       /* listed and usable: it is the pick */
    MARVIN_DEVSEL_ASK_ABSENT,   /* not listed */
    MARVIN_DEVSEL_ASK_UNUSABLE, /* listed, but in use elsewhere / no driver / unsupported */
} marvin_devsel_ask_t;

typedef struct {
    int index;                  /* the unit to open, -1: none */
    marvin_devsel_ask_t wanted; /* the --device value */
    int wanted_index;           /* its entry when listed, else -1 */
    marvin_devsel_ask_t remembered;/* the unit used last time (only looked at when wanted is not OK) */
    int remembered_index;       /* its entry when listed, else -1 */
    int serial_unknown;         /* usable-kind units without a known serial (the remembered serial
                                   may be one of them): counted when the remembered one is ABSENT */
} marvin_devsel_initial_t;

/* The rule: wanted (--device: an id or a serial as marvin_devsel_pick() takes it; NULL / "" none;
 * "first": the first usable unit, the remembered one is not looked at) if it is listed and usable;
 * else the remembered unit (the GUI's "gui.last_device": a 16-hex serial or a USB port id
 * "usb:...", as marvin_devsel_remember_value() gives it) if listed and usable; else the first usable
 * unit. A remembered value of another form (an older version's key, a replay file) counts as none,
 * so it is forgotten without a word. Never crashes on any string. */
void marvin_devsel_pick_initial(const marvin_device_info_t *devs, int n, const char *wanted,
                                const char *remembered, marvin_devsel_initial_t *out);

/* The value a GUI stores as "gui.last_device" for the unit it opened: the serial when known, else
 * the id; "" for the replay device (a file is not a unit to come back to). */
void marvin_devsel_remember_value(const marvin_device_info_t *d, char *out, size_t cap);

/* The recently opened units ("gui.recent_devices"): "value|name;value|name", the newest first.
 * value is what marvin_devsel_remember_value() gives, name the unit's model name. */
#define MARVIN_DEVSEL_RECENT_MAX 5

/* The list with (value, name) put first. An older entry of value goes, and one of alias (the
 * unit's USB port id, stored before its serial was known; NULL / "" none). At most
 * MARVIN_DEVSEL_RECENT_MAX entries stay. An empty value leaves the list as it is. */
void marvin_devsel_recent_add(const char *list, const char *value, const char *alias, const char *name,
                              char *out, size_t cap);

/* Entry index of the list: 1 and value / name filled, 0 past the end. */
int marvin_devsel_recent_get(const char *list, int index, char *value, size_t value_cap,
                             char *name, size_t name_cap);

/* marvin_devsel_list() + marvin_devsel_pick(): the id of the unit in id (MARVIN_HW_ENUM_ID_MAX) and its
 * listing entry in *info (may be NULL). */
int marvin_devsel_choose(marvin_hw_output_t kind, const char *want, char *id, size_t id_cap,
                         marvin_device_info_t *info, char *err, size_t err_cap);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_DEVSEL_H */
