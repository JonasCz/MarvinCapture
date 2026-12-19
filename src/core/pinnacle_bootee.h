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

/* Read-only dump of the 500/510/700/710's FX2 boot EEPROM (24LC64, 7-bit I2C 0x51, 8 KB, 2-byte
 * word addresses) through the VENDOR firmware's own EEPROM read, config op 80 index 2
 * (docs/handoff/fx2-vendor-firmware.md sections 6 and 12):
 *
 *   request  80 02 hi lo n        n bytes from word address hi:lo (n = 1..16 here)
 *   reply    80 02 st 00 <16>     20 bytes; st = 1 when the I2C read finished (status 8)
 *
 * The firmware (handler 0x045E -> 0x1000, the routine its GUID read 80 03 08 runs at every
 * open) writes only the two address bytes to 0x51, then reads n bytes into EP1INBUF+4: a random
 * read, never a data byte, so never an EEPROM write cycle. The host builds no I2C bytes at all.
 * n is limited to 16 (the 20-byte reply carries 16; a larger n would read past what is returned
 * and, above 60, past EP1INBUF); the cfg guard (pinnacle_cfg_guard.h) refuses anything else.
 *
 * Not used by the app: MarvinFpgaTool ee-dump only (docs/fpga-tool.md). The dumps feed
 * docs/datasheets/fx2-eeprom (ee500.bin / ee700.bin: fx2fw build, fx2-verify, fx2-restore-vendor,
 * the ctests). */

#ifndef PINNACLE_BOOTEE_H
#define PINNACLE_BOOTEE_H

#include "pinnacle_device.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PINNACLE_BOOTEE_SIZE      0x2000u /* 24LC64: 8 KB */
#define PINNACLE_BOOTEE_CHUNK     16u     /* data bytes per op-80 reply */
#define PINNACLE_BOOTEE_REQ_LEN   5
#define PINNACLE_BOOTEE_REPLY_LEN 20
#define PINNACLE_BOOTEE_GUID      0x1FE8u /* the unit's 1394 GUID (8 bytes, as 80 03 08 returns it) */
#define PINNACLE_BOOTEE_VENDOR_VERSION 0x65 /* the vendor firmware's f8 answer on the 500/700 */

/* 1 for the models whose boot EEPROM is the 24LC64 at 0x51 read by this path: 0x0212 (700),
 * 0x0213 (500), 0x0223 (510), 0x0224 (710). 0 for anything else (the Deluxe 0x0206 has a 24C01 at
 * 0x50 without firmware: never). */
int pinnacle_bootee_model_ok(uint16_t pid);

/* Builds `80 02 hi lo n` into req. -1 (req untouched) unless 1 <= n <= 16 and
 * addr + n <= 0x2000. */
int pinnacle_bootee_req(uint16_t addr, unsigned n, uint8_t req[PINNACLE_BOOTEE_REQ_LEN]);

/* Checks a reply to req (exactly 20 bytes, 80 02 01 00) and copies its n data bytes to out.
 * 0 ok, -1 otherwise. */
int pinnacle_bootee_reply(const uint8_t req[PINNACLE_BOOTEE_REQ_LEN], const uint8_t *reply, int len,
                          uint8_t *out);

/* One config exchange (pinnacle_cfg_xfer on a device; a fake in the tests). 0 = ok. */
typedef int (*pinnacle_bootee_xfer_fn)(void *ctx, const uint8_t *req, int req_len, uint8_t *reply,
                                       int reply_cap, int *reply_len);

/* Reads the whole EEPROM (0x0000-0x1FFF) in 16-byte op-80 reads. Every request is checked
 * against the cfg guard before it goes out (it must pass; it is never relaxed here). 0 ok; -1
 * with a reason in why (may be NULL). */
int pinnacle_bootee_dump(pinnacle_bootee_xfer_fn xfer, void *ctx, uint8_t ee[PINNACLE_BOOTEE_SIZE],
                         char *why, size_t why_cap);

/* Checks a dump: 8 KB; a C2 image (pinnacle_fx2ram_parse_c2 for the FX2LP) with VID 0x2304 and
 * the unit's PID, ending with CPUCS = 0; the GUID at 0x1FE8 not blank and, if have_guid, equal to
 * guid_hi:guid_lo (pinnacle_read_guid's order: the 8 bytes big-endian). 0 ok; -1 with the reason. */
int pinnacle_bootee_check(const uint8_t *ee, size_t len, uint16_t pid, int have_guid, uint32_t guid_hi,
                          uint32_t guid_lo, char *why, size_t why_cap);

/* The device side: refuses unless the unit is a 24LC64 model (by the PID of the opened unit) and
 * the vendor firmware answers the probe with f8 65 (our firmware, or another vendor version,
 * is never sent op 80); then pinnacle_bootee_dump over pinnacle_cfg_xfer. vendor_version gets the
 * f8 answer (0 if none). The caller holds the device lock. */
pinnacle_status_t pinnacle_bootee_read_dev(pinnacle_device_t *dev, uint8_t ee[PINNACLE_BOOTEE_SIZE],
                                           uint8_t *vendor_version, char *why, size_t why_cap);

#ifdef __cplusplus
}
#endif

#endif /* PINNACLE_BOOTEE_H */
