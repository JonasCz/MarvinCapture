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
 * Device listing and selection shared by MarvinCaptureCLI (through pin_enumerate()) and the two
 * playout programs (MarvinPlayoutDV, MarvinPlayoutAnalog): what a listing entry says about a
 * unit (state, serial, hub depth), the text table --list-devices prints, and how -d ID picks a
 * unit for an output (an id such as usb:2-1, a 16-hex serial, or nothing = the first free unit
 * that can do the output). Which models can do an output is pinnacle_model_can_output().
 */

#ifndef PIN_DEVSEL_H
#define PIN_DEVSEL_H

#include "../api/pin_api.h"
#include "../core/pinnacle_enum.h"
#include "../core/pinnacle_model.h"

#include <stddef.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Fills d for the unit e (all of it: d->size is set to sizeof(*d)): name, ids, state (a unit this
 * process holds is OPEN_HERE, one another process is loading is PREPARING), hub depth and the
 * serial (the GUID the holder published in the lock record, else probed once per plug-in with a
 * short open of a free unit, cached; "" when not known). */
void pin_devsel_fill_info(const pinnacle_enum_entry_t *e, pin_device_info_t *d);

/* The Marvin units on the USB bus (no replay device) as pin_device_info_t. Fills up to max,
 * returns how many exist (may be more than max). */
int pin_devsel_list(pin_device_info_t *out, int max);

/* 1 if the unit's model can do the output. */
int pin_devsel_can_output(const pin_device_info_t *d, pinnacle_output_t kind);

/* "ready", "in use", ... as --list-devices prints a state. */
const char *pin_devsel_state_name(pin_dev_state_t s);

/* --list-devices: the table of the first `shown` of the n devs as text in out (no devices: "No
 * devices found."; at most cap bytes, 16 devices take under 2 KB). With kind >= 0 (a PINNACLE_OUT_*
 * value) it has a column that says whether each unit can do that output, headed "DV out" or
 * "analog out"; kind < 0: no such column, as MarvinCaptureCLI prints it. *no_driver / *behind_hub
 * (may be NULL) are set to 1 when a unit has no driver / sits behind a USB hub. Returns the number
 * of rows. */
int pin_devsel_table_text(char *out, size_t cap, const pin_device_info_t *devs, int n, int shown,
                          int kind, int *no_driver, int *behind_hub);

/* 1 if s is a unit's serial as pin_device_info_t.serial has it: 16 hex digits. */
int pin_devsel_looks_like_serial(const char *s);

/* -d ID for an output of kind: picks the unit among the n listed. want is NULL, "" or "first"
 * (the first free unit that can do the output), a listed id ("usb:2-1") or a serial (16 hex
 * digits, any letter case, of a listed unit). Returns 0 and the index in *index. Otherwise -1,
 * with err filled with a message that names the problem and, where it helps, the units that
 * would do: the id/serial matches no unit, the unit cannot do the output, it is in use by
 * another process, it has no driver, or no unit is free. */
int pin_devsel_pick(const pin_device_info_t *devs, int n, pinnacle_output_t kind, const char *want,
                    int *index, char *err, size_t err_cap);

/* pin_devsel_list() + pin_devsel_pick(): the id of the unit in id (PINNACLE_ENUM_ID_MAX) and its
 * listing entry in *info (may be NULL). */
int pin_devsel_choose(pinnacle_output_t kind, const char *want, char *id, size_t id_cap,
                      pin_device_info_t *info, char *err, size_t err_cap);

/* --list-devices of a playout program: pin_devsel_list() and the table for kind (with its "can
 * play" column), then a line for a unit without driver. Returns 0. */
int pin_devsel_print_list(FILE *f, pinnacle_output_t kind);

#ifdef __cplusplus
}
#endif

#endif /* PIN_DEVSEL_H */
