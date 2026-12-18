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
#define ST_BERR 0xFE        /* internal: bus error, the engine has already let go */

/* Every wait is bounded. BERR (TRM 13.5.2.1): the engine has cancelled the
 * transfer and floated SCL/SDA itself; we must NOT set STOP then (it would
 * stay pending and lock every later transaction out). */
static uint8_t wait_done(void)
{
    uint16_t t = I2C_TIMEOUT;
    while (!(I2CS & bmI2C_DONE)) {
        if (!--t)
            return FX2FW_ST_BUS;
    }
    return (I2CS & bmI2C_BERR) ? ST_BERR : FX2FW_ST_OK;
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

/* End a transaction: STOP + bounded wait, except after BERR (no STOP). */
static uint8_t finish(uint8_t st)
{
    if (st == ST_BERR)
        return FX2FW_ST_BUS;
    I2CS |= bmI2C_STOP;
    if (wait_stop() != FX2FW_ST_OK && st == FX2FW_ST_OK)
        st = FX2FW_ST_BUS;
    return st;
}

/* Before a START: wait (bounded) for a pending STOP. After a bus error the
 * engine needs no STOP (TRM 13.5.3 step 1: set START again, with a timer):
 * that next START is the recovery attempt, so BERR skips the wait. A STOP
 * still pending without BERR means the bus is held (SCL low): BUS. */
static uint8_t bus_ready(void)
{
    if (I2CS & bmI2C_BERR)
        return FX2FW_ST_OK;
    return wait_stop();
}

/* One data byte out. Second guard: START must have cleared after the
 * address byte (TRM: at its ACK interval), else this byte would go out as an
 * address. */
static uint8_t put_byte(uint8_t b)
{
    uint8_t st;
    if (I2CS & bmI2C_START)
        return FX2FW_ST_BUS;
    I2DAT = b;
    st = wait_done();
    if (st == FX2FW_ST_OK && !(I2CS & bmI2C_ACK))
        st = FX2FW_ST_NACK;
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
    if (bus_ready() != FX2FW_ST_OK)
        return FX2FW_ST_BUS;
    st = i2c_addr((uint8_t)(addr8 & 0xFE));
    if (st == FX2FW_ST_REFUSED)
        return st;
    for (i = 0; st == FX2FW_ST_OK && i < n; i++) {
        st = put_byte(d[i]);
        if (st == FX2FW_ST_OK)
            (*acked)++;
    }
    return finish(st);
}

uint8_t i2c_read(uint8_t addr8, const __xdata uint8_t *w, uint8_t nw, __xdata uint8_t *r, uint8_t nr)
{
    uint8_t st = FX2FW_ST_OK, i, last;
    if (!pol_i2c_allowed(addr8))
        return FX2FW_ST_REFUSED;
    if (nr == 0)
        return FX2FW_ST_BAD_ARG;
    if (bus_ready() != FX2FW_ST_OK)
        return FX2FW_ST_BUS;
    if (nw) {
        st = i2c_addr((uint8_t)(addr8 & 0xFE));
        if (st == FX2FW_ST_REFUSED)
            return st;
        for (i = 0; st == FX2FW_ST_OK && i < nw; i++)
            st = put_byte(w[i]);
        if (st != FX2FW_ST_OK)
            return finish(st);
    }
    st = i2c_addr((uint8_t)(addr8 | 0x01)); /* (repeated) START, read */
    if (st == FX2FW_ST_REFUSED)
        return st;
    if (st != FX2FW_ST_OK)
        return finish(st);
    if (nr == 1)
        I2CS |= bmI2C_LASTRD;
    (void)I2DAT; /* dummy read starts the first byte (TRM 13.5.4 step 5) */
    for (i = 0; ; i++) {
        st = wait_done();
        if (st != FX2FW_ST_OK)
            return finish(st);
        if (i == (uint8_t)(nr - 1))
            break;
        if (i == (uint8_t)(nr - 2))
            I2CS |= bmI2C_LASTRD;
        r[i] = I2DAT; /* also starts the next byte */
    }
    /* TRM 13.5.4 steps 13-14: read the last byte in the very next
     * instruction after STOP, so no extra byte is clocked (static_check.py
     * checks the compiled distance). */
    I2CS |= bmI2C_STOP;
    last = I2DAT;
    r[i] = last;
    return wait_stop();
}
