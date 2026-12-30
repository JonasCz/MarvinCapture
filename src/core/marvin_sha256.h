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

/* SHA-256 (FIPS 180-4), for the image manifest (marvin_images.h). */

#ifndef MARVIN_SHA256_H
#define MARVIN_SHA256_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t h[8];
    uint64_t len;          /* bytes so far */
    uint8_t buf[64];
    unsigned nbuf;
} marvin_sha256_t;

void marvin_sha256_init(marvin_sha256_t *s);
void marvin_sha256_update(marvin_sha256_t *s, const void *data, size_t n);
void marvin_sha256_final(marvin_sha256_t *s, uint8_t out[32]);
/* One call: the digest of data as 64 lowercase hex digits and a NUL. */
void marvin_sha256_hex(const void *data, size_t n, char hex[65]);
void marvin_sha256_to_hex(const uint8_t d[32], char hex[65]);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_SHA256_H */
