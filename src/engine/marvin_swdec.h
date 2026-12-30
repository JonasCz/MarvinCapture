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

/* The software video decoder (decode/ycdecode, the marvindecode library), loaded at run time:
 * the core has no build dependency on it. One build per CPU level on x86-64 (x86-64-v3 with
 * AVX2/FMA, x86-64-v2 for older CPUs), picked here from what the CPU can run. */

#ifndef MARVIN_SWDEC_H
#define MARVIN_SWDEC_H

#include <stddef.h>
#include <stdint.h>

#include "marvindecode.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct marvin_swdec {
    uint32_t (*abi_version)(void);
    const char *(*cpu_level)(void);
    int (*config_defaults)(mcd_config_t *cfg);
    mcd_decoder_t *(*create)(const mcd_config_t *cfg);
    void (*destroy)(mcd_decoder_t *d);
    int (*set_config)(mcd_decoder_t *d, const mcd_config_t *cfg);
    int (*push)(mcd_decoder_t *d, const uint8_t *data, size_t len);
    int (*pull_frame)(mcd_decoder_t *d, mcd_frame_t *out);
    int (*get_status)(mcd_decoder_t *d, mcd_status_t *out);
    void (*gain_changed)(mcd_decoder_t *d);
    double (*benchmark)(double seconds);
    int (*wait)(mcd_decoder_t *d);   /* ABI 4: the oldest rendering work done (mcd_wait) */
    char path[1024];
} marvin_swdec_t;

/* The CPU levels this machine runs, best first, as the library file names carry them
 * ("x86-64-v3", "x86-64-v2"; "" on other architectures: one build). Returns the count. */
int marvin_swdec_cpu_levels(const char **out, int cap);

/* The library file name for a level: marvindecode-x86-64-v3.dll, libmarvindecode-x86-64-v3.so,
 * libmarvindecode.dylib, ... */
void marvin_swdec_file_name(const char *level, char *out, size_t cap);

/* Loads the library once (later calls return the same), looking in dir (the core library's
 * directory; NULL for none) then the system's search path; MARVIN_DECODER_LIB names a file to
 * use instead. NULL if there is none, why says so. Thread-safe. */
const marvin_swdec_t *marvin_swdec_load(const char *dir, char *why, size_t why_cap);

#ifdef __cplusplus
}
#endif

#endif
