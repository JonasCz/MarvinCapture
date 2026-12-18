/*
 * MarvinCapture FX2 firmware - front LED (PA1; 700/510/710): PWM + states.
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two halves, so nothing on the USB path waits for the LED:
 *  - Timer 2 ISR, 10 kHz: first-order delta-sigma on PA1 (acc += duty; PA1 =
 *    carry), plus an 8 ms tick flag. 15 instructions, ~38 cycles (~3.2 us),
 *    touches only ACC/PSW, its own direct bytes and IOA: ~3.2 % CPU, adds
 *    <= 3.2 us to the INT2 latency (the USB ISR only sets flags; EP0/EP1 work
 *    is in the main loop at ms scale; the streaming data never passes the CPU).
 *    IOA is written as a whole byte FROM THE SHADOW (sh_ioa, bit 1 replaced by
 *    the PWM bit), never by a bit op on PA1: IOx reads return the pins (TRM
 *    13.2), so `mov PA1,c` would re-latch PA0/PA2-PA7 from their pins 10,000
 *    times a second (ports.c: e.g. PA3 floated between ports_write's IOA and
 *    OEA writes would be latched at its floating level and then driven).
 *    Race with the main loop: the ISR only reads sh_ioa; ports_write stores
 *    sh_ioa BEFORE it writes IOA (static_check.py checks the order), so an ISR
 *    pass either lands before the shadow store (the main loop's IOA write that
 *    follows wins) or after it (the ISR writes the new shadow already): the
 *    ISR never puts an older shadow over a newer main-loop write. A main-loop
 *    IOA write puts sh_ioa's PA1 (= LED off, set by led_start) on the pin
 *    until the next ISR pass, <= 100 us: invisible.
 *  - led_poll, from the main loop once per tick: picks the pattern by
 *    priority, steps the engine (led_pat.c), writes the duty byte. No waits,
 *    no I2C, a few hundred cycles every 8 ms. A main loop blocked for longer
 *    (FPGA shift, I2C op) only delays the pattern; the PWM keeps running.
 * Runs only on the 700/510/710 (RAM descriptor idProduct 0x0212/0x0223/0x0224,
 * patched by the host per unit): on the 500 (0x0213) the timer is stopped and
 * PA1 is never changed (whole-byte IOA writes latch the shadow's PA1 = its
 * takeover level, ports.c). Never writes OEA. fx2-own-firmware.md 5a.
 */
#include "fw.h"

#if LED_ENGINE
#include "led_pat.h"

#define LED_RELOAD   (65536u - 400u) /* CLKOUT/12 = 4 MHz / 400 = 10 kHz */
#define LED_TICK_DIV 80              /* 10 kHz / 80 = 125 Hz: 8 ms ticks */
#define LED_QUIET_IDLE 40            /* x 256 ms: ~10 s without an EP1 request -> breathe */

__data uint8_t led_duty;     /* read by the ISR */
__data uint8_t led_acc;
__data uint8_t led_div;
__bit led_tick;
__data uint8_t led_quiet;    /* 256 ms units since the last EP1 request (ep1.c clears) */
__data uint8_t led_i2c_err;  /* last I2C op ended BUS (ep1.c) */
__data uint8_t led_host;     /* host pattern id or FX2FW_LED_NONE (usb.c clears on bus reset) */
static __data uint8_t cur, nosof, sof, divq, act;
static __xdata uint8_t hrep, hflags, actn, dip;
static __xdata uint8_t raw[2 * FX2FW_LED_MAX_STEPS + 2];

/* Timer 2 vector 0x002B (startup.asm, patched by tools/led_vector.py). */
void led_isr(void) __interrupt(5) __naked
{
    __asm
    push psw
    push acc
    clr _TF2
    mov a, _led_acc
    add a, _led_duty
    mov _led_acc, a
#if LED_ACTIVE_LOW
    cpl c
#endif
    mov a, _sh_ioa
    mov acc.1, c
    mov _IOA, a
    djnz _led_div, 00001$
    mov _led_div, #LED_TICK_DIV
    setb _led_tick
00001$:
    pop acc
    pop psw
    reti
    __endasm;
}

/* ET2 doubles as "the engine runs on this unit". */
void led_start(void)
{
    /* idProduct in our RAM descriptor (0x006A/0x006B), as the host patched it */
    uint8_t lo = fx2fw_desc[10];
    led_host = FX2FW_LED_NONE;
    cur = FX2FW_LED_NONE;
    led_quiet = LED_QUIET_IDLE; /* just taken over: breathe until the host talks */
    /* Timer 2 off and its interrupt disabled on every unit, whatever the
     * reset values or the vendor left (EA is still 0 here) */
    ET2 = 0;
    T2CON = 0;                  /* TR2 = 0, TF2 = 0, EXF2 = 0, no capture / baud modes */
    if (fx2fw_desc[11] != LED_PID_HI || (lo != LED_PID_A && lo != LED_PID_B && lo != LED_PID_C))
        return;                 /* 500: PA1 never changed */
    /* the ISR latches the whole shadow from its first pass on: every bit known;
     * PA1 in the shadow = LED off (what a main-loop IOA write shows for <= 100 us) */
#if LED_ACTIVE_LOW
    sh_ioa |= 0x02;
#else
    sh_ioa &= (uint8_t)~0x02;
#endif
    sh_known_a = 0xFF;
    led_div = LED_TICK_DIV;
    CKCON &= (uint8_t)~0x20;    /* T2M = 0: Timer 2 counts CLKOUT/12 (MD bits kept) */
    RCAP2L = TL2 = (uint8_t)LED_RELOAD;
    RCAP2H = TH2 = (uint8_t)(LED_RELOAD >> 8);
    T2CON = 0x04;               /* TR2, 16-bit auto-reload */
    ET2 = 1;                    /* runs once EA is set */
}

void led_poll(void)
{
    uint8_t want, out, dips = 0;
    if (!led_tick)
        return;
    led_tick = 0;

    /* inputs: SOF (no SOF for 3 ticks = 24 ms: suspended; USB says > 3 ms), host quiet, activity */
    out = USBFRAMEL;
    if (out != sof) {
        sof = out;
        nosof = 0;
    } else if (nosof < 3) {
        nosof++;
    }
    if (!(++divq & 31) && led_quiet < LED_QUIET_IDLE)
        led_quiet++;
    act = (uint8_t)(EPIRQ & 0x50); /* EP2 / EP6 packet IRQs (latched, never enabled) */
    EPIRQ = act;                /* write 1 to clear */

    /* priority, highest first */
    if (nosof >= 3)
        want = FX2FW_LED_DIM;
    else if (fpga_state == FX2FW_FPGA_ERROR)
        want = FX2FW_LED_ERR_FPGA;
    else if (led_i2c_err)
        want = FX2FW_LED_ERR_I2C;
    else if (fpga_state == FX2FW_FPGA_ACTIVE)
        want = FX2FW_LED_LOAD;
    else if (led_host != FX2FW_LED_NONE) {
        want = led_host;
        dips = hflags;
    } else if (usb_alt) {
        want = FX2FW_LED_ON;
        dips = 1;
    } else if (led_quiet >= LED_QUIET_IDLE)
        want = FX2FW_LED_BREATHE;
    else
        want = FX2FW_LED_ON;
    if (want != cur) {
        cur = want;
        lp_start(want == FX2FW_LED_RAWID ? raw : lp_builtin(want), want == led_host ? hrep : 0);
    }

    /* load pulse: slew 3 + (bytes shifted / 4 KB), at most 31 */
    out = (uint8_t)(*(__xdata uint16_t *)((__xdata uint8_t *)&fpga_shifted + 1) >> 4);
    if (out > 28)
        out = 28;
    lp_dyn = (uint8_t)(out + 3);

    if (lp_tick() && cur == led_host)
        led_host = FX2FW_LED_NONE; /* repeat count done: back to the firmware's states */

    out = lp_lv;
    if ((dips & FX2FW_LED_F_DIPS) && act && !(++actn & 31))
        dip = 3;                /* every 32nd active tick: 24 ms at a quarter level */
    if (dip) {
        dip--;
        out >>= 2;
    }
    led_duty = lp_duty(out);
}

/* EP1 LED op. r = the request from the kind byte, len = whole request length. */
uint8_t led_op(const __xdata uint8_t *r, uint8_t len, __xdata uint8_t *o)
{
    uint8_t i, c, k = r[0];
    if (!ET2)
        return FX2FW_ST_NOT_BUILT;
    if (k == FX2FW_LED_AUTO || k == FX2FW_LED_STATUS) {
        if (len != 5)
            return FX2FW_ST_BAD_ARG; /* as the host (pinnacle_fx2fw.c) */
        if (k == FX2FW_LED_AUTO)
            led_host = FX2FW_LED_NONE;
    } else if (k == FX2FW_LED_BUILTIN || k == FX2FW_LED_RAW) {
        if (k == FX2FW_LED_BUILTIN) {
            if (len != 6 || r[3] >= FX2FW_LED_HOST_IDS)
                return FX2FW_ST_BAD_ARG;
            c = r[3];
        } else {
            /* 1..29 steps of (level, ctl), ctl != 0; the end marker is ours */
            if (!(len & 1) || len < 7)
                return FX2FW_ST_BAD_ARG;
            for (i = 4; i < len - 2; i += 2)
                if (!r[i])
                    return FX2FW_ST_BAD_ARG; /* checked first: raw[] may be running */
            for (i = 3; i < len - 2; i++)
                raw[i - 3] = r[i];
            raw[i - 2] = 0;         /* end marker (ctl of the step after the last) */
            c = FX2FW_LED_RAWID;
        }
        led_host = c;
        hflags = r[1];
        hrep = r[2];
        cur = FX2FW_LED_NONE;   /* restart at the next tick, also for the same id */
    } else {
        return FX2FW_ST_BAD_ARG;
    }
    o[0] = cur;
    o[1] = led_host;
    o[2] = lp_lv;
    o[3] = (uint8_t)((nosof >= 3 ? FX2FW_LED_S_SUSPEND : 0) | (led_i2c_err ? FX2FW_LED_S_I2C_ERR : 0) |
                     (act ? FX2FW_LED_S_ACTIVE : 0));
    return FX2FW_ST_OK;
}
#endif
