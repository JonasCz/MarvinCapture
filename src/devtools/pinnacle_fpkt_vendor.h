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

/* Developer tool only (MarvinFpgaTool's commands without the fw- prefix): our images loaded and driven
 * through the VENDOR FX2 firmware that boots from the EEPROM (a freshly plugged 500/510/700/710). Power-up
 * when cold, the load (refused without a matching .lint unless forced), the registers at I2C 0xf0 over the
 * vendor's EP1 I2C operations. The app uses pinnacle_bringup over our own firmware. */

#ifndef PINNACLE_FPKT_VENDOR_H
#define PINNACLE_FPKT_VENDOR_H

#include "pinnacle_fpkt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Load result details for the caller's messages. */
enum {
    PINNACLE_FPKT_OPEN_OK = 0,
    PINNACLE_FPKT_OPEN_LINT = 1,     /* refused: no matching .lint (see pin_fpkt_lint_check) */
    PINNACLE_FPKT_OPEN_FAILED = 2,   /* load or bring-up failed (st says why) */
    PINNACLE_FPKT_OPEN_NOT_OWN = 3,  /* loaded, but register 00 is not 0x4D */
    PINNACLE_FPKT_OPEN_DESIGN = 4,   /* loaded, but not the expected design id */
    PINNACLE_FPKT_OPEN_ALLOW = 5,    /* refused: expect_design is the pin monitor (0xD) and the
                                      * .lint allows pads beyond its own (pin_fpkt_lint_pinmon_ok) */
    PINNACLE_FPKT_OPEN_IMAGE = 6,    /* refused: not a bitstream this build ships (pin_images.h) */
};

/* pinnacle_fpkt_open flags */
#define PINNACLE_FPKT_FORCE     0x1u   /* load without a matching .lint (listed images only) */
#define PINNACLE_FPKT_DEV_IMAGE 0x2u   /* developer tool: an image not in the manifest, only with a
                                        * passing .lint (FORCE does not apply to it) */

/* The rule: register 04 b0 (streams on, FD driven) only while the interface is in alt 3. So
 * before any alt setting change: if a design is running (op 06) and register 00 at 0xf0 reads
 * 0x4D, register 04 = 0. A design that is not ours is left alone. *was_own (may be NULL) = 1 when
 * an own image was found. Changes no alt setting. */
pinnacle_status_t pinnacle_fpkt_quiesce(pinnacle_device_t *dev, int *was_own);

/* Power-up if cold (as pinnacle_rawcap), loads image (alt 0, pinnacle_fpga_load), alt 3, reads
 * registers 00-03 and checks the magic and, with expect_design != 0, the design id. The image must
 * first be listed in the manifest for expect_design (pin_image_verify_file; 0 = any of ours, the
 * listed design is then expected) unless flags has PINNACLE_FPKT_DEV_IMAGE; an unlisted image then
 * needs a passing .lint. Unless flags has PINNACLE_FPKT_FORCE, the image must pass
 * pin_fpkt_lint_check() (*lint_result gets its result; may be NULL).
 * With expect_design 0xD the .lint's pad lists must pass pin_fpkt_lint_pinmon_ok() (always when the
 * .lint has lists; force only skips it for a .lint without them). pinnacle_fpkt_quiesce() runs
 * before the load. *why (may be NULL) gets a PINNACLE_FPKT_OPEN_* value. The image's streams stay off. */
pinnacle_status_t pinnacle_fpkt_open(pinnacle_fpkt_t *f, pinnacle_device_t *dev, const char *image,
                                     unsigned expect_design, unsigned flags, int *lint_result, int *why);

/* For an image that is already running (loaded by an earlier run): alt 3, registers 00-03,
 * PINNACLE_ERR_NOT_READY if the magic is not 0x4D (no own image) or the design is not
 * expect_design (when != 0). */
pinnacle_status_t pinnacle_fpkt_attach(pinnacle_fpkt_t *f, pinnacle_device_t *dev, unsigned expect_design);

/* n (1..60) registers from reg on, one I2C transaction (the pointer auto-increments). */
pinnacle_status_t pinnacle_fpkt_read(pinnacle_fpkt_t *f, uint8_t reg, uint8_t *buf, unsigned n);
pinnacle_status_t pinnacle_fpkt_write(pinnacle_fpkt_t *f, uint8_t reg, const uint8_t *buf, unsigned n);
pinnacle_status_t pinnacle_fpkt_read_u32(pinnacle_fpkt_t *f, uint8_t reg, uint32_t *v);
pinnacle_status_t pinnacle_fpkt_write_reg(pinnacle_fpkt_t *f, uint8_t reg, uint8_t v);

/* Streams off (register 04 = ctrl_off), FX2 FIFO reset (config op 08), then register 04 =
 * ctrl. Queue the reads first (pinnacle_fpkt_read_loop on another thread) so the first packets
 * have somewhere to go. */
pinnacle_status_t pinnacle_fpkt_start(pinnacle_fpkt_t *f, uint8_t ctrl);
pinnacle_status_t pinnacle_fpkt_stop(pinnacle_fpkt_t *f);

#ifdef __cplusplus
}
#endif

#endif /* PINNACLE_FPKT_VENDOR_H */
