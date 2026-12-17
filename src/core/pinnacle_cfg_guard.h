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

/* Config-channel requests that must never reach the vendor FX2 firmware, because they can write
 * the FX2's boot EEPROM (docs/handoff/fx2-vendor-firmware.md sections 6 and 12):
 *
 *   81 ..             the firmware's EEPROM write
 *   01 a8 ..          an I2C write to the EEPROM (8-bit address 0xA2; 0xA0-0xAF refused, the
 *                     whole 24xx address block)
 *   02 a8 nr nw ..    an I2C read whose write phase has more than the two address bytes
 *                     (nw > 2 to 0xA0-0xAF): the extra bytes would be data, a write cycle
 *   01 10 ..          the firmware's pseudo-device 0x10: writes FX2 port D (FPGA configuration,
 *                     resets) directly, behind the firmware's back
 *
 * pinnacle_cfg_xfer() refuses them. Header-only so the hardware-free tests can check it. */

#ifndef PINNACLE_CFG_GUARD_H
#define PINNACLE_CFG_GUARD_H

#include <stdint.h>

static inline int pinnacle_cfg_request_forbidden(const uint8_t *req, int len)
{
    if (len < 1)
        return 0;
    if (req[0] == 0x81)
        return 1;
    if (req[0] == 0x01 && len >= 2 && req[1] == 0x10)
        return 1;
    if (len >= 2 && (req[1] & 0xf0) == 0xa0) {
        if (req[0] == 0x01)
            return 1;
        if (req[0] == 0x02 && (len < 4 || req[3] > 2))
            return 1;
    }
    return 0;
}

#endif /* PINNACLE_CFG_GUARD_H */
