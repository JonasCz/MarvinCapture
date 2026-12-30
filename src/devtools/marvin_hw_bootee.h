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
 * (docs/reference/fx2-firmware.md#vendor-ep1-ops, #hazards):
 *
 *   request  80 02 hi lo n        n bytes from word address hi:lo (n = 1..16 here)
 *   reply    80 02 st 00 <16>     20 bytes; st = 1 when the I2C read finished (status 8)
 *
 * The firmware (handler 0x045E -> 0x1000, the routine its GUID read 80 03 08 runs at every
 * open) writes only the two address bytes to 0x51, then reads n bytes into EP1INBUF+4: a random
 * read, never a data byte, so never an EEPROM write cycle. The host builds no I2C bytes at all.
 * n is limited to 16 (the 20-byte reply carries 16; a larger n would read past what is returned
 * and, above 60, past EP1INBUF); the cfg guard (marvin_hw_cfg_guard.h) refuses anything else.
 *
 * Not used by the app: MarvinFpgaTool ee-dump only (docs/reference/fpga-tool.md). The dumps feed
 * docs/datasheets/fx2-eeprom (ee500.bin / ee700.bin: fx2fw build, fx2-verify, fx2-restore-vendor,
 * the ctests). The MovieBox Deluxe's 128-byte ID EEPROM is read through our own firmware instead
 * (marvin_hw_deluxe_ee_*, below; deluxe-<serial>.bin). */

#ifndef MARVIN_HW_BOOTEE_H
#define MARVIN_HW_BOOTEE_H

#include "marvin_hw_device.h"
#include "marvin_hw_fx2fw.h"
#include "marvin_hw_fx2ram.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_HW_BOOTEE_SIZE     0x2000u /* 24LC64: 8 KB */
#define MARVIN_HW_BOOTEE_CHUNK    16u     /* data bytes per op-80 reply */
#define MARVIN_HW_BOOTEE_REQ_LEN  5
#define MARVIN_HW_BOOTEE_REPLY_LEN 20
#define MARVIN_HW_BOOTEE_GUID     0x1FE8u /* the unit's 1394 GUID (8 bytes, as 80 03 08 returns it) */
#define MARVIN_HW_BOOTEE_VENDOR_VERSION 0x65 /* the vendor firmware's f8 answer on the 500/700 */

/* 1 for the models whose boot EEPROM is the 24LC64 at 0x51 read by this path: 0x0212 (700),
 * 0x0213 (500), 0x0223 (510), 0x0224 (710). 0 for anything else (the Deluxe 0x0206 has a 24C01 at
 * 0x50 without firmware: never). */
int marvin_hw_bootee_model_ok(uint16_t pid);

/* Builds `80 02 hi lo n` into req. -1 (req untouched) unless 1 <= n <= 16 and
 * addr + n <= 0x2000. */
int marvin_hw_bootee_req(uint16_t addr, unsigned n, uint8_t req[MARVIN_HW_BOOTEE_REQ_LEN]);

/* Checks a reply to req (exactly 20 bytes, 80 02 01 00) and copies its n data bytes to out.
 * 0 ok, -1 otherwise. */
int marvin_hw_bootee_reply(const uint8_t req[MARVIN_HW_BOOTEE_REQ_LEN], const uint8_t *reply, int len,
                           uint8_t *out);

/* One config exchange (marvin_hw_cfg_xfer on a device; a fake in the tests). 0 = ok. */
typedef int (*marvin_hw_bootee_xfer_fn)(void *ctx, const uint8_t *req, int req_len, uint8_t *reply,
                                        int reply_cap, int *reply_len);

/* Reads the whole EEPROM (0x0000-0x1FFF) in 16-byte op-80 reads. Every request is checked
 * against the cfg guard before it goes out (it must pass; it is never relaxed here). 0 ok; -1
 * with a reason in why (may be NULL). */
int marvin_hw_bootee_dump(marvin_hw_bootee_xfer_fn xfer, void *ctx, uint8_t ee[MARVIN_HW_BOOTEE_SIZE],
                          char *why, size_t why_cap);

/* Checks a dump: 8 KB; a C2 image (marvin_hw_fx2ram_parse_c2 for the FX2LP) with VID 0x2304 and
 * the unit's PID, ending with CPUCS = 0; the GUID at 0x1FE8 not blank and, if have_guid, equal to
 * guid_hi:guid_lo (marvin_hw_read_guid's order: the 8 bytes big-endian). 0 ok; -1 with the reason. */
int marvin_hw_bootee_check(const uint8_t *ee, size_t len, uint16_t pid, int have_guid, uint32_t guid_hi,
                           uint32_t guid_lo, char *why, size_t why_cap);

/* The vendor firmware's code that op 80 02 runs (Fable review of 2026-12-19): the handler 0x045E-0x04F1,
 * the I2C ISR 0x05A6-0x06AD, the EEPROM write-address phase 0x0F6A-0x1054, the read phase
 * 0x1299-0x12CC and 0x1460-0x1483 (inclusive ranges). On the 500 / 700 the f8 65 answer and ee700 /
 * ee500 vouch for it; a 510 / 710 has only f8 65 as its identity, so before its first op 80 the
 * live code is read back and compared byte for byte with ee700.bin's C2 records. The read is a 0xA0
 * upload, which the FX2 defines only while the 8051 is held in reset (TRM 2.3 / 3.8; read on a
 * running 8051 it returned wrong bytes on a 500 and a 700, 2026-12-19): the check holds the CPU
 * (CPUCS = 1), reads, and releases it (CPUCS = 0) through a marvin_hw_fx2ram session, so the vendor
 * firmware starts again and RE-ENUMERATES the unit (marvin_hw_fx2ram_wait_back). */
typedef struct {
    uint16_t first, last;
} marvin_hw_bootee_range_t;
extern const marvin_hw_bootee_range_t marvin_hw_bootee_code_ranges[];
extern const unsigned marvin_hw_bootee_code_range_count;

/* 1 for the PIDs that need the code check (no known dump of their own: 0x0223 510, 0x0224 710). */
int marvin_hw_bootee_needs_code_check(uint16_t pid);

/* On session s (marvin_hw_fx2ram_attach on a device, a fake transport in the tests): hold the 8051
 * (CPUCS = 1), read the ranges above with marvin_hw_fx2ram_read (which refuses unless held), release
 * it (CPUCS = 0; always tried once a hold was tried, also after a failed hold or read), then compare
 * with ref (ee700.bin parsed with marvin_hw_fx2ram_parse_c2): every byte of the ranges must be in
 * ref's records and equal. *released (may be NULL) 1 when the 8051 is not left held (CPUCS = 0 was
 * written, or the hold was refused before any CPUCS write, e.g. ERR_BUSY); 0: it may still be held:
 * replug. 0 only if the compare passed AND the 8051 was released; -1 with the first
 * difference (or the failed step) in why. After a release the caller follows the re-enumeration. */
int marvin_hw_bootee_code_check(marvin_hw_fx2ram_t *s, const marvin_hw_fx2ram_image_t *ref, int *released,
                                char *why, size_t why_cap);

/* The device side: refuses unless the unit is a 24LC64 model (by the PID of the opened unit) and
 * the vendor firmware answers the probe with f8 65 (our firmware, or another vendor version,
 * is never sent op 80); then, with ref700 (ee700.bin parsed; may be NULL for the 500 / 700, where
 * the check is skipped, never for the 510 / 710: refused), the code check above: it needs lock (the
 * caller's marvin_hw_lock for this unit, as marvin_hw_fx2ram_attach) and a unit opened by port path
 * (an fd-opened unit cannot be followed through the re-enumeration: refused before the hold); after
 * the release it waits for the unit (marvin_hw_fx2ram_wait_back_dev: dev->handle is RE-OPENED, any
 * FPGA image is lost), *back (may be NULL) gets what that saw, and f8 must answer 65 again on the
 * new handle. A failed check refuses (after the release and the wait). Then marvin_hw_bootee_dump over
 * marvin_hw_cfg_xfer. vendor_version gets the f8 answer (0 if none); *code_checked (may be NULL) 1
 * when the code check ran and passed. lock may be NULL without ref700. The caller holds the device
 * lock and makes sure nothing else in this process uses dev meanwhile. */
marvin_hw_status_t marvin_hw_bootee_read_dev(marvin_hw_device_t *dev, marvin_hw_lock_t *lock,
                                             const marvin_hw_fx2ram_image_t *ref700,
                                             uint8_t ee[MARVIN_HW_BOOTEE_SIZE], uint8_t *vendor_version,
                                             int *code_checked, marvin_hw_fx2ram_back_t *back, char *why,
                                             size_t why_cap);

/* ---- the MovieBox Deluxe's ID EEPROM (ST M24C01-W at 7-bit 0x50: 128 bytes, one address byte,
 * mirrored at 0x80; docs/reference/fx2-firmware.md#deluxe-id-eeprom-and-guid) through OUR firmware's one read-only EEPROM
 * exception: I2C_READ of 0xA0 with exactly one sub-address byte and at most 16 bytes (the firmware's
 * pol_i2c_ee_read_ok, the host guard marvin_hw_fx2fw_ee_read_ok). A random read: the address byte
 * and a repeated START, never a data byte written, so never a write cycle. No write path exists. */
#define MARVIN_HW_DELUXE_EE_SIZE  128u
#define MARVIN_HW_DELUXE_EE_CHUNK 16u
#define MARVIN_HW_DELUXE_EE_PID  0x0206u

/* One read: n (1..16) bytes from sub-address sub. 0 = ok. */
typedef int (*marvin_hw_deluxe_ee_read_fn)(void *ctx, uint8_t sub, uint8_t *buf, unsigned n);

/* The whole EEPROM in 8 reads of 16 bytes (sub 0x00, 0x10 .. 0x70). 0 ok; -1 with why. */
int marvin_hw_deluxe_ee_dump(marvin_hw_deluxe_ee_read_fn rd, void *ctx, uint8_t ee[MARVIN_HW_DELUXE_EE_SIZE],
                             char *why, size_t why_cap);

/* Checks a dump: 128 bytes; header byte C0 or C2 (the unit's is C2 with a small boot stub) with VID
 * 2304 and PID 0206 (little-endian at 1-4); the GUID at 0x74-0x7F valid (marvin_hw_deluxe_guid_parse:
 * 0x74-0x77 == 0x7C-0x7F, no 0 / ffffffff word) and, if have_guid, equal to guid_hi:guid_lo (what
 * marvin_hw_read_guid returns). 0 ok; -1 with the reason. */
int marvin_hw_deluxe_ee_check(const uint8_t *ee, size_t len, int have_guid, uint32_t guid_hi, uint32_t guid_lo,
                              char *why, size_t why_cap);

/* Over our firmware (c attached to the unit; a PROBE is sent first): refused unless it is our full
 * Deluxe build; then marvin_hw_deluxe_ee_dump through marvin_hw_fx2fw_i2c_read. *i2ctl (may be NULL)
 * gets the I2CTL the PROBE reported (bit 0: 400 kHz). 0 ok; -1 with why. */
int marvin_hw_deluxe_ee_read_fw(marvin_hw_fx2fw_t *c, uint8_t ee[MARVIN_HW_DELUXE_EE_SIZE], uint8_t *i2ctl,
                                char *why, size_t why_cap);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_HW_BOOTEE_H */
