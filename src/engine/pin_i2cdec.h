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

/* A small I2C decoder for sampled SCL / SDA levels (pin monitor traces): START, STOP, bytes with
 * their acknowledge bit. Text like "S f0 A 28 A 01 A P S a3 A ..." (A = acknowledged, N = not). The
 * first byte after a START is the address byte (8-bit form: 0xf0 = our register slave, 0xa0-0xaf
 * an EEPROM, 0x4a the SAA7113, 0x54 the ADV7179). */

#ifndef PIN_I2CDEC_H
#define PIN_I2CDEC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    unsigned starts, stops, bytes;
    int first_addr;          /* address byte of the first transfer, -1 if none */
    unsigned first_sample;   /* sample index of its START */
} pin_i2cdec_stats_t;

/* scl[i], sda[i]: levels (0/1) of sample i. Writes the text into out (cap bytes, always terminated).
 * Returns the number of bytes decoded. */
unsigned pin_i2cdec(const uint8_t *scl, const uint8_t *sda, size_t n, char *out, size_t cap,
                    pin_i2cdec_stats_t *st);

#ifdef __cplusplus
}
#endif

#endif /* PIN_I2CDEC_H */
