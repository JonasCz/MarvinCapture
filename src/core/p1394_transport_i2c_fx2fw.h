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

/* The tunnel transport's I2C access over our own FX2 firmware's EP1 I2C ops (the counterpart of
 * the old vendor-firmware binding was removed): register reads/writes on the image's slave 0xf0.
 *   write: I2C_WRITE f0 [reg data..]        (up to 60 data bytes, one EP1 packet)
 *   read:  I2C_READ  f0 n [reg]             (pointer write, repeated START, n bytes, n <= 60)
 * A NACK or bus error is tried again (retries), then -1. */

#ifndef P1394_TRANSPORT_I2C_FX2FW_H
#define P1394_TRANSPORT_I2C_FX2FW_H

#include "p1394_transport_tunnel.h"
#include "marvin_hw_fx2fw.h"

#ifdef __cplusplus
extern "C" {
#endif

#define P1394_FX2FW_I2C_ADDR   0xf0  /* 8-bit write address of the image's register block */
#define P1394_FX2FW_I2C_MAX_IO 60    /* bytes per register access (as MARVIN_HW_FPKT_MAX_IO) */
#define P1394_FX2FW_I2C_TRIES  3

void p1394_tunnel_i2c_fx2fw(p1394_tunnel_i2c_t *bus, marvin_hw_fx2fw_t *c);

#ifdef __cplusplus
}
#endif

#endif
