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

/* The tunnel transport's I2C access bound to the core's image register functions
 * (p1394_transport_tunnel.h, p1394_tunnel_i2c_fpkt). A file of its own so that a user of the tunnel
 * transport that brings its own I2C access (tests, our FX2 firmware's EP1 path) does not pull in
 * pinnacle_fpkt. */

#include "p1394_transport_tunnel.h"
#include "pinnacle_fpkt.h"

static int fpkt_write(void *user, uint8_t reg, const uint8_t *buf, unsigned n)
{
    return pinnacle_fpkt_write((pinnacle_fpkt_t *)user, reg, buf, n) == PINNACLE_OK ? 0 : -1;
}

static int fpkt_read(void *user, uint8_t reg, uint8_t *buf, unsigned n)
{
    return pinnacle_fpkt_read((pinnacle_fpkt_t *)user, reg, buf, n) == PINNACLE_OK ? 0 : -1;
}

void p1394_tunnel_i2c_fpkt(p1394_tunnel_i2c_t *bus, pinnacle_fpkt_t *f)
{
    bus->write = fpkt_write;
    bus->read = fpkt_read;
    bus->user = f;
}
