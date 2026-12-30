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

/* Developer tool only: reading the vendor's C2 EEPROM images and Intel HEX files into a
 * marvin_hw_fx2ram_image_t (src/devtools/marvin_hw_fx2ram_files.c). */

#ifndef MARVIN_HW_FX2RAM_FILES_H
#define MARVIN_HW_FX2RAM_FILES_H

#include "marvin_hw_fx2ram.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Parses a Cypress C2 EEPROM image (AN50963, TRM 3.4.3): header c2 VIDl VIDh PIDl PIDh DIDl DIDh
 * cfg, then records [lenH lenL addrH addrL data..], len bits 0-9 = byte count, bit 15 = last
 * record. Every data record must lie inside the host-reachable RAM (code_end as for the session);
 * the last record must be the 1-byte CPUCS write and is kept apart (has_cpucs / cpucs_value), not
 * in mem. Bytes after the last record (the rest of the EEPROM: GUID etc.) are ignored. Records
 * that overlap are refused. why (may be NULL) gets a one-line reason on error. */
marvin_hw_fx2ram_err_t marvin_hw_fx2ram_parse_c2(const uint8_t *buf, size_t len, uint16_t code_end,
                                                 marvin_hw_fx2ram_image_t *img, char *why, size_t whylen);

/* Parses Intel HEX text (sdcc's .ihx): types 00 (data), 01 (EOF, required), 02/04 (extended
 * address: only 0 accepted, the FX2 is 16-bit), 03/05 (start address: ignored). Checksums are
 * checked, overlapping data with different values refused, every byte must lie inside the
 * host-reachable RAM (0x0000..code_end-1, 0xE000-0xE1FF). Anything that is not hex text (a C2
 * EEPROM image, a raw .bin) is refused. */
marvin_hw_fx2ram_err_t marvin_hw_fx2ram_parse_ihx(const char *text, size_t len, uint16_t code_end,
                                                  marvin_hw_fx2ram_image_t *img, char *why, size_t whylen);

/* Bytes the vendor firmware rewrites in its own RAM while it runs, so a dump of a running
 * (then held) unit may differ there from the EEPROM: the descriptor type bytes 0x007D and
 * 0x0121, switched between 02 and 07 by the USBRESET / HISPEED ISRs (docs/reference/fx2-firmware.md#vendor-boot-state).
 * Extend when hardware shows more. */
extern const uint16_t marvin_hw_fx2ram_vendor_volatile[];
extern const unsigned marvin_hw_fx2ram_vendor_volatile_count;

/* The C2 image a model's EEPROM holds, by PID: "ee700.bin" (0x0212), "ee500.bin" (0x0213),
 * NULL where no dump exists (510 0x0223 / 710 0x0224: to be read out with MarvinFpgaTool ee-dump; ee500 / ee700 differ from
 * theirs at least in the PID (C2 header, device descriptor at 0x006A) and the 500 / 700 bMaxPower,
 * so neither stands in; Deluxe: no EEPROM firmware). */
const char *marvin_hw_fx2ram_eeprom_name(uint16_t pid);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_HW_FX2RAM_FILES_H */
