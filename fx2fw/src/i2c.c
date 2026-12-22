/*
 * MarvinCapture FX2 firmware - I2C master (polled, with timeouts). Full variant only.
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The bus is shared with the boot EEPROM (7-bit 0x51 on the 500/700, a C0
 * EEPROM at 0x50 on the Deluxe). Every transaction goes through i2c_addr(),
 * which refuses the whole 8-bit 0xA0-0xAF range in either direction, on top of
 * the allow-list (policy.c). There is no EEPROM write code in this firmware at all.
 * One read-only exception, Deluxe build only (pol_i2c_ee_read_ok): i2c_read of the
 * C0 ID EEPROM at 7-bit 0x50 with exactly one sub-address byte (the unit's 1394 GUID
 * lives there). i2c_write never takes it; the 500/510/700/710 build has no such path.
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
#if BOARD_HAS_AUDIO
        if (audio_poll(1)) /* no reply waits while a command runs; a copy lasts ~100 of these polls */
            t = (t > 100) ? t - 100 : 1;
#endif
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
 * check: whatever the caller did, no address byte 0xA0-0xAF leaves here --
 * except, Deluxe build only, 0xA0 / 0xA1 when the caller is i2c_read with the
 * policy's one-sub-address-byte read of the ID EEPROM (ee = 1; i2c_write
 * always passes 0, and the policy is asked again here). */
#if BOARD == BOARD_DELUXE
#define I2C_ADDR(a, ee) i2c_addr((a), (ee))
static uint8_t i2c_addr(uint8_t addr8, uint8_t ee)
{
    uint8_t st;
    if (ee) {
        if (!pol_i2c_ee_read_ok(addr8, 1))
            return FX2FW_ST_REFUSED;
    } else if (pol_i2c_is_eeprom(addr8) || !pol_i2c_allowed(addr8))
        return FX2FW_ST_REFUSED;
#else
#define I2C_ADDR(a, ee) i2c_addr(a)
static uint8_t i2c_addr(uint8_t addr8)
{
    uint8_t st;
    if (pol_i2c_is_eeprom(addr8) || !pol_i2c_allowed(addr8))
        return FX2FW_ST_REFUSED;
#endif
    I2CS |= bmI2C_START;
#if BOARD == BOARD_DELUXE
    /* EEPROM path: never send the address byte unless the START really latched, so 0xA0/0xA1
     * can't go out as a data byte (review 2026-12-18). The caller's finish() sends STOP. */
    if (ee && !(I2CS & bmI2C_START))
        return FX2FW_ST_BUS;
#endif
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
    st = I2C_ADDR((uint8_t)(addr8 & 0xFE), 0);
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
#if BOARD == BOARD_DELUXE
    /* the ID EEPROM read: nw == 1 exactly, so only its address pointer is set */
    uint8_t ee = pol_i2c_ee_read_ok(addr8, nw);
    if (!ee && !pol_i2c_allowed(addr8))
        return FX2FW_ST_REFUSED;
#else
    if (!pol_i2c_allowed(addr8))
        return FX2FW_ST_REFUSED;
#endif
    if (nr == 0)
        return FX2FW_ST_BAD_ARG;
    if (bus_ready() != FX2FW_ST_OK)
        return FX2FW_ST_BUS;
#if BOARD == BOARD_DELUXE && I2C_EE_100K
    /* Optional (off since fw 0.7): the ID EEPROM (ST M24C01-W, a 400 kHz part; 3.3 V,
     * 2.7 kOhm pull-ups measured) is read at 100 kHz. The bus is idle here (STOP done); the only
     * caller (ep1.c, I2C_READ) puts I2CTL back after the transfer, where every exit
     * has waited for STOP (or BERR: none pending). Other devices run at I2CTL as set. */
    if (ee)
        I2CTL = 0;
#endif
    if (nw) {
        st = I2C_ADDR((uint8_t)(addr8 & 0xFE), ee);
        if (st == FX2FW_ST_REFUSED)
            return st;
        for (i = 0; st == FX2FW_ST_OK && i < nw; i++)
            st = put_byte(w[i]);
        if (st != FX2FW_ST_OK)
            return finish(st);
    }
    st = I2C_ADDR((uint8_t)(addr8 | 0x01), ee); /* (repeated) START, read */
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
