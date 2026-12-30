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
/* DV playout for the app: the engine behind marvin_dvplay_* (marvin_api.h). One thread per playout: the unit's
 * lock, our firmware (marvin_hw_bringup_open), the dvout image (marvin_session_load_image: manifest,
 * platform and model rules, the GUID check), then marvin_dvout_run (src/engine/marvin_dvout.c, which
 * MarvinFpgaTool fw-dv-out runs too) with its report going to the log and its progress into the status. */

#ifndef MARVIN_DVPLAY_H
#define MARVIN_DVPLAY_H

#include "../api/marvin_api.h"
#include "marvin_dvout.h"

#ifdef __cplusplus
extern "C" {
#endif

int marvin_dvplay_engine_available(const char *device_id, char *why, size_t why_cap);
marvin_status_t marvin_dvplay_engine_start(const char *device_id, const marvin_dvplay_opts_t *o, marvin_dvplay_t **out);
marvin_status_t marvin_dvplay_engine_status(marvin_dvplay_t *p, marvin_dvplay_status_t *out);
void marvin_dvplay_engine_request_stop(marvin_dvplay_t *p);
void marvin_dvplay_engine_stop(marvin_dvplay_t *p);

/* The pure parts (tests/engine/test_marvin_dvplay.c): options -> the run's options (MARVIN_ERR_ARG for bad
 * ones), the run's exit code -> the playout's end (state, error; stopped: marvin_dvplay_stop came), a
 * progress report -> the status. */
marvin_status_t marvin_dvplay_opts_to_run(const marvin_dvplay_opts_t *o, marvin_dvout_opts_t *run);
void marvin_dvplay_end_of(int exit_code, int unplugged, int stopped, marvin_dvplay_state_t *state, marvin_status_t *error);
void marvin_dvplay_progress_to_status(const marvin_dvout_progress_t *pr, marvin_dvplay_status_t *st);

/* marvin_dvplay_parse_args / marvin_dvplay_help (marvin_api.h) */
marvin_status_t marvin_dvplay_cmdline_parse(int argc, const char *const *argv, marvin_dvplay_cmdline_t *out, char *err,
                                            size_t err_cap);
const char *marvin_dvplay_help_text(void);

/* marvin_format_dvplay_status / marvin_dvplay_exit_code (marvin_api.h) */
void marvin_dvplay_format_status(const marvin_dvplay_status_t *st, char *out, size_t cap);
int marvin_dvplay_exit_code_of(const marvin_dvplay_status_t *st, int cancelled);

/* Tests: replaces the unit and the run (NULL: the real ones). run gets the options and the host
 * (print / progress set, dev / c NULL); its return is the run's exit code. */
void marvin_dvplay_set_run_hook(int (*run)(const marvin_dvout_host_t *h, const marvin_dvout_opts_t *o, char *why,
                                           size_t why_cap));

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_DVPLAY_H */
