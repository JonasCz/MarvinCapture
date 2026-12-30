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
 * The directory of the running executable (UTF-8, no trailing separator). For the firmware lookup
 * in marvin_session.c (firmware/ next to the program).
 */

#ifndef MARVIN_EXE_DIR_H
#define MARVIN_EXE_DIR_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 0 and out filled, or -1 (cannot tell, or it does not fit in cap). */
int marvin_exe_dir(char *out, size_t cap);

#ifdef _WIN32
/* Windows: the directory of the module (an HMODULE, NULL for the executable) as UTF-8, with a
 * buffer that grows, so a path past MAX_PATH works. 0 or -1 as marvin_exe_dir(). */
int marvin_module_dir(void *module, char *out, size_t cap);
#endif

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_EXE_DIR_H */
