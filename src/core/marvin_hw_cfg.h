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

/*
 * The low-level config channel (EP 0x01 OUT / EP 0x81 IN), as named
 * operations instead of replayed bytes. Every request gets exactly one
 * reply whose first byte echoes the opcode. See docs/reference/analog.md for where
 * each opcode was found in MarvinAVS64.sys.
 *
 *   01 addr n sub data..   I2C write of n bytes (sub + data) to addr
 *   02 addr nr nw sub      I2C read: write nw (=1) byte, read nr bytes;
 *                          reply "02 01 data.." (01 = acknowledged)
 *   03 addr / 04 addr      reset the chip at addr, assert then release
 *   05 00 / 06 00          FPGA loader ready / FPGA up; reply "0x 01" = yes
 *   07 00                  probe; reply "07 01" on this model
 *   08 00                  sent before (re)starting the capture streams
 *   0c 01                  power-up; reply "0c 01" = wait 1 s before use
 *   80 idx 08 ..           read 8 bytes of configuration memory
 *
 * The FPGA's capture block is itself an I2C-style target at address 0xf0
 * once the Capture bitstream is loaded (marvin_hw_analog.c).
 */

#ifndef MARVIN_HW_CFG_H
#define MARVIN_HW_CFG_H

#include "marvin_hw_device.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The app uses only marvin_hw_cfg_xfer / marvin_hw_cfg_op: the GUID read "80 03 08" and the f8 probe while the
 * vendor firmware runs (before our takeover). The vendor firmware's I2C, reset and FPGA-loader
 * operations are not used (the developer tool's commands for them were removed 2026-12-20). */

/* One request/reply exchange. reply may be NULL. Only a reply that answers this request
 * counts (marvin_hw_cfg_reply_matches); a few late replies to earlier requests are read past. */
marvin_hw_status_t marvin_hw_cfg_xfer(marvin_hw_device_t *dev, const uint8_t *req, int req_len,
                                      uint8_t *reply, int reply_cap, int *reply_len);

/* 1 if the n-byte reply answers req: it starts with the opcode and, for "80 idx 08", repeats
 * the request header and carries the 8 bytes. An empty reply never answers. */
int marvin_hw_cfg_reply_matches(const uint8_t *req, int req_len, const uint8_t *reply, int n);

/* Two-byte opcode request "op arg"; returns the reply's second byte in *result (a reply
 * shorter than two bytes is then an error). */
marvin_hw_status_t marvin_hw_cfg_op(marvin_hw_device_t *dev, uint8_t op, uint8_t arg,
                                    uint8_t *result);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_HW_CFG_H */
