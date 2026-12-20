/* Pinnacle Studio 500-USB open driver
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
/* DV playout for the app: the engine behind pin_dvplay_* (pin_api.h). One thread per playout: the unit's
 * lock, our firmware (pinnacle_bringup_open), the dvout image (pin_session_load_image: manifest,
 * platform and model rules, the GUID check), then pin_dvout_run (src/engine/pin_dvout.c, which
 * MarvinFpgaTool fw-dv-out runs too) with its report going to the log and its progress into the status. */

#ifndef PIN_DVPLAY_H
#define PIN_DVPLAY_H

#include "../api/pin_api.h"
#include "pin_dvout.h"

#ifdef __cplusplus
extern "C" {
#endif

int pin_dvplay_engine_available(const char *device_id, char *why, size_t why_cap);
pin_status_t pin_dvplay_engine_start(const char *device_id, const pin_dvplay_opts_t *o, pin_dvplay_t **out);
pin_status_t pin_dvplay_engine_status(pin_dvplay_t *p, pin_dvplay_status_t *out);
void pin_dvplay_engine_request_stop(pin_dvplay_t *p);
void pin_dvplay_engine_stop(pin_dvplay_t *p);

/* The pure parts (tests/engine/test_pin_dvplay.c): options -> the run's options (PIN_ERR_ARG for bad
 * ones), the run's exit code -> the playout's end (state, error; stopped: pin_dvplay_stop came), a
 * progress report -> the status. */
pin_status_t pin_dvplay_opts_to_run(const pin_dvplay_opts_t *o, pin_dvout_opts_t *run);
void pin_dvplay_end_of(int exit_code, int unplugged, int stopped, pin_dvplay_state_t *state, pin_status_t *error);
void pin_dvplay_progress_to_status(const pin_dvout_progress_t *pr, pin_dvplay_status_t *st);

/* pin_dvplay_parse_args / pin_dvplay_help (pin_api.h) */
pin_status_t pin_dvplay_cmdline_parse(int argc, const char *const *argv, pin_dvplay_cmdline_t *out, char *err,
                                      size_t err_cap);
const char *pin_dvplay_help_text(void);

/* pin_format_dvplay_status / pin_dvplay_exit_code (pin_api.h) */
void pin_dvplay_format_status(const pin_dvplay_status_t *st, char *out, size_t cap);
int pin_dvplay_exit_code_of(const pin_dvplay_status_t *st, int cancelled);

/* Tests: replaces the unit and the run (NULL: the real ones). run gets the options and the host
 * (print / progress set, dev / c NULL); its return is the run's exit code. */
void pin_dvplay_set_run_hook(int (*run)(const pin_dvout_host_t *h, const pin_dvout_opts_t *o, char *why,
                                        size_t why_cap));

#ifdef __cplusplus
}
#endif

#endif /* PIN_DVPLAY_H */
