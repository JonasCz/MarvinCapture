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

/* Developer tool only: the vendor FX2 firmware's I2C, chip-reset and FPGA-loader operations
 * (src/devtools/pinnacle_cfg_vendor.c). */

#ifndef PINNACLE_CFG_VENDOR_H
#define PINNACLE_CFG_VENDOR_H

#include "pinnacle_device.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Fails (PINNACLE_ERR_USB_TRANSFER) when the chip does not acknowledge the write. */
pinnacle_status_t pinnacle_i2c_write(pinnacle_device_t *dev, uint8_t addr, uint8_t sub,
                                     uint8_t val);
pinnacle_status_t pinnacle_i2c_read(pinnacle_device_t *dev, uint8_t addr, uint8_t sub,
                                    uint8_t *val);

/* 03 addr, 04 addr. */
pinnacle_status_t pinnacle_cfg_chip_reset(pinnacle_device_t *dev, uint8_t addr);

/* Loads an FPGA bitstream through the vendor firmware: alt 0, "05 00" must answer ready, the
 * bitstream goes out on EP 0x02, the FPGA gets 1.1 s to configure, then "06 00" must answer up. The
 * caller selects the alt setting the new design uses. */
pinnacle_status_t pinnacle_fpga_load(pinnacle_device_t *dev, const char *path);

#ifdef __cplusplus
}
#endif

#endif /* PINNACLE_CFG_VENDOR_H */
