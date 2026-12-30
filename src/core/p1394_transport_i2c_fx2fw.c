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

/* The tunnel transport's I2C access over our FX2 firmware (p1394_transport_i2c_fx2fw.h). */

#include "p1394_transport_i2c_fx2fw.h"
#include "marvin_log.h"

#include <string.h>

/* worth another try: the bus or the slave was busy; host-side refusals and protocol errors are not */
static int retryable(marvin_hw_fx2fw_err_t e, uint8_t status)
{
    return e == MARVIN_HW_FX2FW_ERR_TIMEOUT ||
           (e == MARVIN_HW_FX2FW_ERR_STATUS && (status == 0x05 /* NACK */ || status == 0x06 /* BUS */));
}

static int fx2fw_write(void *user, uint8_t reg, const uint8_t *buf, unsigned n)
{
    marvin_hw_fx2fw_t *c = user;
    if (!buf || n < 1 || n > P1394_FX2FW_I2C_MAX_IO)
        return -1;
    uint8_t d[1 + P1394_FX2FW_I2C_MAX_IO];
    d[0] = reg;
    memcpy(d + 1, buf, n);
    marvin_hw_fx2fw_err_t e = MARVIN_HW_FX2FW_ERR_IO;
    for (int t = 0; t < P1394_FX2FW_I2C_TRIES; t++) {
        int acked = 0;
        e = marvin_hw_fx2fw_i2c_write(c, P1394_FX2FW_I2C_ADDR, d, (int)n + 1, &acked);
        if (e == MARVIN_HW_FX2FW_OK && acked == (int)n + 1)
            return 0;
        if (e == MARVIN_HW_FX2FW_OK)
            e = MARVIN_HW_FX2FW_ERR_PROTO;
        if (!retryable(e, c->last_status))
            break;
    }
    marvin_logf(MARVIN_LOG_ERROR, "fx2fw i2c: register write %02x (%u bytes) failed: %s\n", reg, n,
                marvin_hw_fx2fw_strerror(e));
    return -1;
}

static int fx2fw_read(void *user, uint8_t reg, uint8_t *buf, unsigned n)
{
    marvin_hw_fx2fw_t *c = user;
    if (!buf || n < 1 || n > P1394_FX2FW_I2C_MAX_IO)
        return -1;
    marvin_hw_fx2fw_err_t e = MARVIN_HW_FX2FW_ERR_IO;
    for (int t = 0; t < P1394_FX2FW_I2C_TRIES; t++) {
        e = marvin_hw_fx2fw_i2c_read(c, P1394_FX2FW_I2C_ADDR, &reg, 1, buf, (int)n);
        if (e == MARVIN_HW_FX2FW_OK)
            return 0;
        if (!retryable(e, c->last_status))
            break;
    }
    marvin_logf(MARVIN_LOG_ERROR, "fx2fw i2c: register read %02x (%u bytes) failed: %s\n", reg, n,
                marvin_hw_fx2fw_strerror(e));
    return -1;
}

void p1394_tunnel_i2c_fx2fw(p1394_tunnel_i2c_t *bus, marvin_hw_fx2fw_t *c)
{
    bus->write = fx2fw_write;
    bus->read = fx2fw_read;
    bus->user = c;
}
