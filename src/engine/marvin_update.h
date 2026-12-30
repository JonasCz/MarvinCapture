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

/* Hardware-free half of the update check (marvin_update_check_json() in marvin_api.h): parsing
 * the published VERSION file, comparing versions and the notice text. The download
 * is marvin_update_net.c. */

#ifndef MARVIN_UPDATE_H
#define MARVIN_UPDATE_H

#include "../api/marvin_api.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Fills latest / notes / download_url of `info` from the VERSION JSON in `json`
 * (len bytes, need not be terminated). Returns 0 when "version" is present and a
 * dotted number, else -1 (info untouched). Unknown keys are ignored; download_url
 * must be http(s) or is left "". */
int marvin_update_parse(const char *json, size_t len, marvin_update_info_t *info);

/* Compares dotted numeric versions ("1.0" == "1.0.0" < "1.0.1" < "1.10"):
 * <0, 0, >0. Non-digits inside a part are ignored. */
int marvin_update_compare(const char *a, const char *b);

/* Parses `json` as above and fills *info completely (info->size set by the caller): `current`
 * from the argument, latest / notes / download_url, available = latest is newer than current.
 * Returns 0, or -1 when the file is not a valid VERSION file (info is then zeroed except size).
 * This is the whole "what does this file say" step; whoever downloaded it (marvin_update_net.c, or
 * the Android app through JNI) hands it over. */
int marvin_update_from_json(const char *json, size_t len, const char *current, marvin_update_info_t *info);

/* The release notes as one line of the settings file: newline becomes "\\n", backslash "\\\\", CR is
 * dropped. Too long for cap: cut at a character boundary. Returns the length written (out is
 * always terminated). marvin_update_notes_decode() reverses it. */
size_t marvin_update_notes_encode(const char *notes, char *out, size_t cap);
size_t marvin_update_notes_decode(const char *line, char *out, size_t cap);

/* The address of the published VERSION file: the environment variable MARVIN_UPDATE_URL if
 * set, else the project's GitHub repository. "" = the check is turned off. Static string. */
const char *marvin_update_address(void);

/* The check runs at most once a week: 1 when the last check (unix seconds, 0 = never) is at
 * least MARVIN_UPDATE_INTERVAL_S before now. A last check in the future (clock set back) counts as
 * due, so a wrong clock cannot switch the check off for good. */
#define MARVIN_UPDATE_INTERVAL_S (7 * 24 * 60 * 60)
int marvin_update_interval_elapsed(int64_t last, int64_t now);

/* The check itself, in marvin_update_net.c (part of marvin_engine, not the pure
 * library). */
marvin_status_t marvin_update_net_check(marvin_update_info_t *info, uint32_t timeout_ms);

/* marvin_format_update(). */
void marvin_update_format(const marvin_update_info_t *info, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_UPDATE_H */
