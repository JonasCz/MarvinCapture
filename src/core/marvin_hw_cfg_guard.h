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
 * the FX2's boot EEPROM (docs/reference/fx2-firmware.md#vendor-ep1-ops, #hazards):
 *
 *   81 ..             the firmware's EEPROM write
 *   01 a8 ..          an I2C write to the EEPROM (8-bit address 0xA2; 0xA0-0xAF refused, the
 *                     whole 24xx address block)
 *   02 a8 nr nw ..    an I2C read whose write phase has more than the two address bytes
 *                     (nw > 2 to 0xA0-0xAF): the extra bytes would be data, a write cycle;
 *                     to 0xA0/0xA1 (the Deluxe's C0 ID EEPROM, 1-byte addressing) more than
 *                     one (nw > 1): its second byte would already be data
 *   01 10 ..          the firmware's pseudo-device 0x10: writes FX2 port D (FPGA configuration,
 *                     resets) directly, behind the firmware's back
 *   80 02 hi lo n     the firmware's own boot-EEPROM read (read-only: it sends the two word-address
 *                     bytes, no data) is allowed only with n = 1..16 inside 0x0000-0x1FFF: the
 *                     reply carries 16 bytes, and n > 60 would overrun EP1INBUF (marvin_hw_bootee.h)
 *
 * marvin_hw_cfg_xfer() refuses them. Header-only so the hardware-free tests can check it. */

#ifndef MARVIN_HW_CFG_GUARD_H
#define MARVIN_HW_CFG_GUARD_H

#include <stdint.h>

static inline int marvin_hw_cfg_request_forbidden(const uint8_t *req, int len)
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
        if (req[0] == 0x02 && (len < 4 || req[3] > 1)) /* at most one address byte in the whole EEPROM block (review 2026-12-18) */
            return 1;
    }
    if (req[0] == 0x80 && len >= 2 && req[1] == 0x02 &&
        (len < 5 || req[4] < 1 || req[4] > 16 || (((unsigned)req[2] << 8) | req[3]) + req[4] > 0x2000u))
        return 1;
    return 0;
}

/* Our own FX2 firmware (fx2fw/, docs/reference/fx2-firmware.md#ep1-protocol) speaks a different
 * protocol on the same endpoints: [op] [tag] [args..], 2..64 bytes. Its requests go through
 * this allow-list instead (marvin_hw_fx2fw.c checks it before every send):
 *
 *   - only our opcodes (values as in fx2fw/include/fx2fw_proto.h; tests/test_fx2fw_client.c checks
 *     they agree): f8 47 45 (both variants), 40-44, 50-52, 60-64 (full), 48 (POWER, protocol 1.3; 46 = the
 *     removed LED op of 1.2: refused), 65 (FPGA_STAMP, protocol 1.4), 70 (AUDIO, protocol 1.5: exactly
 *     `70 tag 0..2`; it touches PA7 and the audio ring only);
 *   - I2C ops (50, 51): the 8-bit address in req[2] must be 0x4A/0x4B, 0x54/0x55 or 0xF0/0xF1, the
 *     same allow-list as the firmware; 0xA0-0xAF (the boot EEPROM's block) and 0x10 never;
 *   - everything the vendor guard above refuses stays refused (no opcode of ours collides with it,
 *     so this only matters if someone edits the list).
 *
 * There is no EEPROM op in our protocol at all. Returns 1 = refuse. The one read-only exception
 * (our Deluxe build: the ID EEPROM's GUID) is marvin_hw_fx2fw_ee_read_ok below, which callers ask
 * first. */
static inline int marvin_hw_fx2fw_request_forbidden(const uint8_t *req, int len)
{
    if (!req || len < 2 || len > 64)
        return 1;
    if (marvin_hw_cfg_request_forbidden(req, len))
        return 1;
    switch (req[0]) {
    case 0xf8: case 0x47: case 0x45:                       /* PROBE ECHO INFO */
    case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: /* PORT_READ PORT_WRITE LINE IFCLK FIFO_RESET */
    case 0x52:                                             /* I2C_SPEED */
    case 0x48:                                             /* POWER (1.3) */
    case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: /* FPGA_BEGIN DATA END STATUS ABORT */
    case 0x65:                                             /* FPGA_STAMP (1.4) */
        return 0;
    case 0x70:                                             /* AUDIO (1.5): off / on / status */
        return !(len == 3 && req[2] <= 2);
    case 0x50: case 0x51: {                                /* I2C_WRITE I2C_READ */
        if (len < 3)
            return 1;
        uint8_t a = (uint8_t)(req[2] & 0xfe);
        if ((a & 0xf0) == 0xa0 || a == 0x10)
            return 1;
        return !(a == 0x4a || a == 0x54 || a == 0xf0);
    }
    default:
        return 1;
    }
}

/* The one EEPROM exception, our firmware's Deluxe build only (fx2fw/src/policy.c
 * pol_i2c_ee_read_ok): a random read of the MovieBox Deluxe's C0 ID EEPROM (7-bit 0x50,
 * 24C01, 1-byte addressing), which holds the unit's 1394 GUID at 0x74-0x7B
 * (docs/reference/fx2-firmware.md#deluxe-id-eeprom-read). Exactly `51 tag a0 nr sub`: I2C_READ, 8-bit
 * address 0xA0, one sub-address byte (sets the address pointer; no data byte is ever sent),
 * nr 1..16. board = the PROBE's board id (1 = Deluxe); anything else -> 0. Nothing writes it. */
static inline int marvin_hw_fx2fw_ee_read_ok(int board, const uint8_t *req, int len)
{
    return board == 1 && req && len == 5 && req[0] == 0x51 && req[2] == 0xa0 && req[3] >= 1 && req[3] <= 16;
}

#endif /* MARVIN_HW_CFG_GUARD_H */
