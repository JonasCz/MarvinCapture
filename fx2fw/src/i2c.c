/*
 * MarvinCapture FX2 firmware - I2C master (polled, with timeouts). Full variant only.
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The bus is shared with the boot EEPROM (7-bit 0x51 on the 500/700, a C0
 * EEPROM at 0x50 on the Deluxe). Every transaction goes through i2c_addr(),
 * which refuses the whole 8-bit 0xA0-0xAF range in either direction, on top of
 * the allow-list (policy.c). There is no EEPROM code in this firmware at all.
 * Register use per TRM chapter 13 (I2CS START/STOP/LASTRD/DONE/ACK/BERR).
 */
#include "fw.h"

#define I2C_TIMEOUT 0xFFFFu /* ~50 ms of polling */

static uint8_t wait_done(void)
{
    uint16_t t = I2C_TIMEOUT;
    while (!(I2CS & bmI2C_DONE)) {
        if (!--t)
            return FX2FW_ST_BUS;
    }
    return (I2CS & bmI2C_BERR) ? FX2FW_ST_BUS : FX2FW_ST_OK;
}

static uint8_t wait_stop(void)
{
    uint16_t t = I2C_TIMEOUT;
    while (I2CS & bmI2C_STOP) {
        if (!--t)
            return FX2FW_ST_BUS;
    }
    return FX2FW_ST_OK;
}

static uint8_t stop(uint8_t st)
{
    I2CS |= bmI2C_STOP;
    if (wait_stop() != FX2FW_ST_OK && st == FX2FW_ST_OK)
        st = FX2FW_ST_BUS;
    return st;
}

/* START (or repeated START) + address byte. The second, independent EEPROM
 * check: whatever the caller did, no address byte 0xA0-0xAF leaves here. */
static uint8_t i2c_addr(uint8_t addr8)
{
    uint8_t st;
    if (pol_i2c_is_eeprom(addr8) || !pol_i2c_allowed(addr8))
        return FX2FW_ST_REFUSED;
    I2CS |= bmI2C_START;
    I2DAT = addr8;
    st = wait_done();
    if (st != FX2FW_ST_OK)
        return st;
    return (I2CS & bmI2C_ACK) ? FX2FW_ST_OK : FX2FW_ST_NACK;
}

uint8_t i2c_write(uint8_t addr8, const __xdata uint8_t *d, uint8_t n, uint8_t *acked)
{
    uint8_t st, i;
    *acked = 0;
    if (!pol_i2c_allowed(addr8))
        return FX2FW_ST_REFUSED;
    if (wait_stop() != FX2FW_ST_OK)
        return FX2FW_ST_BUS;
    st = i2c_addr((uint8_t)(addr8 & 0xFE));
    if (st == FX2FW_ST_REFUSED)
        return st;
    for (i = 0; st == FX2FW_ST_OK && i < n; i++) {
        I2DAT = d[i];
        st = wait_done();
        if (st == FX2FW_ST_OK) {
            if (I2CS & bmI2C_ACK)
                (*acked)++;
            else
                st = FX2FW_ST_NACK;
        }
    }
    return stop(st);
}

uint8_t i2c_read(uint8_t addr8, const __xdata uint8_t *w, uint8_t nw, __xdata uint8_t *r, uint8_t nr)
{
    uint8_t st = FX2FW_ST_OK, i;
    if (!pol_i2c_allowed(addr8))
        return FX2FW_ST_REFUSED;
    if (nr == 0)
        return FX2FW_ST_BAD_ARG;
    if (wait_stop() != FX2FW_ST_OK)
        return FX2FW_ST_BUS;
    if (nw) {
        st = i2c_addr((uint8_t)(addr8 & 0xFE));
        if (st == FX2FW_ST_REFUSED)
            return st;
        for (i = 0; st == FX2FW_ST_OK && i < nw; i++) {
            I2DAT = w[i];
            st = wait_done();
            if (st == FX2FW_ST_OK && !(I2CS & bmI2C_ACK))
                st = FX2FW_ST_NACK;
        }
        if (st != FX2FW_ST_OK)
            return stop(st);
    }
    st = i2c_addr((uint8_t)(addr8 | 0x01)); /* (repeated) START, read */
    if (st == FX2FW_ST_REFUSED)
        return st;
    if (st != FX2FW_ST_OK)
        return stop(st);
    if (nr == 1)
        I2CS |= bmI2C_LASTRD;
    (void)I2DAT; /* dummy read starts the first byte */
    for (i = 0; i < nr; i++) {
        st = wait_done();
        if (st != FX2FW_ST_OK)
            return stop(st);
        if (i == (uint8_t)(nr - 2))
            I2CS |= bmI2C_LASTRD;
        if (i == (uint8_t)(nr - 1))
            I2CS |= bmI2C_STOP; /* before the last read, so no further byte is clocked */
        r[i] = I2DAT;
    }
    return wait_stop();
}
