/*
 * MarvinCapture FX2 firmware - FPGA passive-serial loader. Full variant only.
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Cyclone PS configuration (EP1C3 handbook): nCONFIG low >= 40 us (tCFG), then
 * high; wait for nSTATUS high; >= 40 us (tCF2CK) before the first DCLK; data
 * LSB first, sampled on the DCLK rising edge; CONF_DONE high when done.
 * Pins per board.h: 500/700 PD4 DCLK / PD5 DATA0 bit-bang, PD6 nCONFIG, PD7
 * nSTATUS, PA0 CONF_DONE; Deluxe UART1 mode 0 (TXD1 = DCLK, PE4 = DATA0),
 * PE5 nCONFIG, PE7 nSTATUS, PE6 CONF_DONE.
 * nCONFIG is written only here and by power.c (POWER_UP / DOWN hold it low).
 * PA1 (power enable) is never touched by the loader (static during a load).
 */
#include "fw.h"

__data uint8_t fpga_state;
__data uint8_t fpga_reply_len;
static __data uint8_t fpga_src_ep2;
static __data uint8_t fpga_overrun;
static __xdata uint32_t fpga_remaining;
__xdata uint32_t fpga_shifted;
/* FPGA_STAMP (fx2fw_proto.h): the host's stamp of the running image; cleared on anything that may
 * reconfigure or unpower the FPGA (fpga_begin, power.c) */
#if FPGA_STAMP_BUILT
static __xdata uint8_t fpga_stamp[FX2FW_STAMP_LEN];
__data uint8_t fpga_stamp_set;    /* FPGA_STAMP_CLEAR() (fw.h) */
#endif

/* shift_cnt bytes from shift_src out to the FPGA */
static const __xdata uint8_t * __data shift_src;
static __data uint16_t shift_cnt;

#if FPGA_LOADER_UART1
/* One byte through UART1 mode 0 (8 shift clocks at CLKOUT/4 = 32 clocks = 8
 * instruction cycles). The TI wait is bounded so a dead UART cannot wedge
 * the firmware (EP0 must keep answering). */
static void uart1_byte(uint8_t b)
{
    uint8_t t = 0;
    SBUF1 = b;
    while (!TI1 && --t)
        ;
    TI1 = 0;
}

static void fpga_shift(void)
{
    const __xdata uint8_t *p = shift_src;
    uint16_t n = shift_cnt;
    while (n--)
        uart1_byte(*p++);
}

static void fpga_clocks(uint16_t n)
{
    n = (uint16_t)((n + 7) >> 3);
    while (n--)
        uart1_byte(0xFF);
}
#else
/* PD5 = DATA0, PD4 = DCLK, LSB first. No bit op on a port pin (a SETB/CLR/MOV
 * on PDx is a read-modify-write of the whole port from the PINS, TRM 13.2: a
 * PD6 misread during switching noise would latch nCONFIG low mid-stream).
 * Every edge is a whole-byte `mov _IOD, rN` of one of four values built from
 * the latch shadow sh_iod (PD6 forced 1, PD4 / PD5 per edge), so the latch
 * only ever gets the shadow's bits. Per bit: rrc a; jc; mov (data, DCLK low);
 * mov (DCLK high) = 1 + 3 + 2 + 2 = 8 cycles (the old bit ops: 7). Two copies
 * of the 8-bit sequence (X: after a 0 bit, Y: after a 1 bit) so no path takes
 * an extra jump. DATA0 is set 2 cycles (167 ns) before the DCLK rise and
 * changes with the next falling edge >= 4 cycles after it (Cyclone tDSU 10 ns,
 * tDH 0 ns). ~73 cycles a byte = ~163 KB/s (old ~185 KB/s, vendor ~115 KB/s).
 * DCLK is left low (r2) at the end. Called from the main loop only. */
/* __naked: sdcc cannot see which registers the asm uses and keeps caller
 * values in them across the call (found in the simulator), so everything
 * used is saved here. Called from bank 0 code only. */
static void fpga_shift(void) __naked
{
    __asm
    push acc
    push psw
    push dpl
    push dph
    push ar2
    push ar3
    push ar4
    push ar5
    push ar6
    push ar7
    mov a, _sh_iod      ; the four IOD values, from the latch shadow
    anl a, #0x8f        ; PD4 / PD5 / PD6 cleared ...
    orl a, #0x40        ; ... PD6 = nCONFIG forced high
    mov r2, a           ; DCLK 0, DATA0 0
    orl a, #0x20
    mov r3, a           ; DCLK 0, DATA0 1
    orl a, #0x10
    mov r5, a           ; DCLK 1, DATA0 1
    anl a, #0xdf
    mov r4, a           ; DCLK 1, DATA0 0
    mov dpl, _shift_src
    mov dph, (_shift_src + 1)
    mov r6, _shift_cnt
    mov r7, (_shift_cnt + 1)
    mov a, r6
    jz 00001$
    inc r7              ; djnz-friendly count: r7 = high + (low != 0)
00001$:
    mov a, r7
    jz 00009$
00002$:
    movx a, @dptr
    inc dptr
    rrc a               ; bit 0 -> C
    jc 00020$
00030$:
    mov _IOD, r2        ; DATA0 = 0, DCLK low
    mov _IOD, r4        ; DCLK rises (data set up 2 cycles before)
00011$:
    rrc a               ; bit 1 -> C
    jc 00021$
00031$:
    mov _IOD, r2        ; DATA0 = 0, DCLK low
    mov _IOD, r4        ; DCLK rises (data set up 2 cycles before)
00012$:
    rrc a               ; bit 2 -> C
    jc 00022$
00032$:
    mov _IOD, r2        ; DATA0 = 0, DCLK low
    mov _IOD, r4        ; DCLK rises (data set up 2 cycles before)
00013$:
    rrc a               ; bit 3 -> C
    jc 00023$
00033$:
    mov _IOD, r2        ; DATA0 = 0, DCLK low
    mov _IOD, r4        ; DCLK rises (data set up 2 cycles before)
00014$:
    rrc a               ; bit 4 -> C
    jc 00024$
00034$:
    mov _IOD, r2        ; DATA0 = 0, DCLK low
    mov _IOD, r4        ; DCLK rises (data set up 2 cycles before)
00015$:
    rrc a               ; bit 5 -> C
    jc 00025$
00035$:
    mov _IOD, r2        ; DATA0 = 0, DCLK low
    mov _IOD, r4        ; DCLK rises (data set up 2 cycles before)
00016$:
    rrc a               ; bit 6 -> C
    jc 00026$
00036$:
    mov _IOD, r2        ; DATA0 = 0, DCLK low
    mov _IOD, r4        ; DCLK rises (data set up 2 cycles before)
00017$:
    rrc a               ; bit 7 -> C
    jc 00027$
00037$:
    mov _IOD, r2        ; DATA0 = 0, DCLK low
    mov _IOD, r4        ; DCLK rises (data set up 2 cycles before)
00008$:
    djnz r6, 00002$
    djnz r7, 00002$
    sjmp 00009$
00020$:
    mov _IOD, r3        ; DATA0 = 1, DCLK low
    mov _IOD, r5        ; DCLK rises
    rrc a               ; bit 1 -> C
    jnc 00031$
00021$:
    mov _IOD, r3        ; DATA0 = 1, DCLK low
    mov _IOD, r5        ; DCLK rises
    rrc a               ; bit 2 -> C
    jnc 00032$
00022$:
    mov _IOD, r3        ; DATA0 = 1, DCLK low
    mov _IOD, r5        ; DCLK rises
    rrc a               ; bit 3 -> C
    jnc 00033$
00023$:
    mov _IOD, r3        ; DATA0 = 1, DCLK low
    mov _IOD, r5        ; DCLK rises
    rrc a               ; bit 4 -> C
    jnc 00034$
00024$:
    mov _IOD, r3        ; DATA0 = 1, DCLK low
    mov _IOD, r5        ; DCLK rises
    rrc a               ; bit 5 -> C
    jnc 00035$
00025$:
    mov _IOD, r3        ; DATA0 = 1, DCLK low
    mov _IOD, r5        ; DCLK rises
    rrc a               ; bit 6 -> C
    jnc 00036$
00026$:
    mov _IOD, r3        ; DATA0 = 1, DCLK low
    mov _IOD, r5        ; DCLK rises
    rrc a               ; bit 7 -> C
    jnc 00037$
00027$:
    mov _IOD, r3        ; DATA0 = 1, DCLK low
    mov _IOD, r5        ; DCLK rises
    sjmp 00008$
00009$:
    mov _IOD, r2        ; DCLK low, IOD = the shadow (PD4 / PD5 0, PD6 1)
    pop ar7
    pop ar6
    pop ar5
    pop ar4
    pop ar3
    pop ar2
    pop dph
    pop dpl
    pop psw
    pop acc
    ret
    __endasm;
}

/* DATA0 high, n DCLK pulses; whole-byte IOD writes from the shadow, as above. */
static void fpga_clocks(uint16_t n)
{
    uint8_t lo = (uint8_t)((sh_iod & 0x8F) | 0x60); /* nCONFIG 1, DATA0 1, DCLK 0 */
    uint8_t hi = (uint8_t)(lo | 0x10);
    while (n--) {
        IOD = hi;
        IOD = lo;
    }
    IOD = (uint8_t)((sh_iod & 0x8F) | 0x40);       /* back to the shadow: DCLK / DATA0 low */
}
#endif

static void put_u32(__xdata uint8_t *o, uint32_t v)
{
    o[0] = (uint8_t)v;
    o[1] = (uint8_t)(v >> 8);
    o[2] = (uint8_t)(v >> 16);
    o[3] = (uint8_t)(v >> 24);
}

static void put_pins(__xdata uint8_t *o)
{
    o[0] = FPGA_NSTATUS() ? 1 : 0;
    o[1] = FPGA_CONF_DONE() ? 1 : 0;
}

/* args: len (4, LE), flags, nCONFIG low time in us (2, LE; 0 = 50 us).
 * Alt 0 only (alts 1-3 hand EP2/EP6 to the slave FIFO; the FPGA is about to
 * be reset under them). flags FX2FW_FPGA_SET_IFCLK: IFCLK is switched while
 * nCONFIG is low, so no FPGA logic sees the switch; any IFCONFIG change only
 * with PRST# held (checked before nCONFIG moves: a refusal changes nothing).
 * Without SET_IFCLK the inherited IFCONFIG must drive IFCLK out (else STATE). */
uint8_t fpga_begin(const __xdata uint8_t *args, __xdata uint8_t *out)
{
    uint32_t len = (uint32_t)args[0] | ((uint32_t)args[1] << 8) |
                   ((uint32_t)args[2] << 16) | ((uint32_t)args[3] << 24);
    uint8_t flags = args[4];
    uint16_t pulse = (uint16_t)(args[5] | (args[6] << 8));
    uint16_t polls;
    uint8_t sel, ifc = 0;

    if (pol_fpga_flags(flags, &sel) != FX2FW_ST_OK)
        return FX2FW_ST_BAD_ARG;
    if (len == 0)
        return FX2FW_ST_BAD_ARG;
    if (usb_alt != 0)
        return FX2FW_ST_STATE;
    if ((flags & FX2FW_FPGA_SRC_EP2) && !usb_high_speed())
        return FX2FW_ST_STATE;
    if (sel != POL_IFCLK_KEEP) {
        /* 0: nCONFIG goes low first; any IFCONFIG change needs PRST# held */
        uint8_t st = pol_ifclk_check(sel, 0, IFCONFIG, sh_iod, OED, sh_known_d, &ifc);
        if (st != FX2FW_ST_OK)
            return st;
    } else if (!pol_ifclk_out(IFCONFIG)) {
        return FX2FW_ST_STATE; /* IFCLK not driven out (vendor boot 0xDF): the image would get no clock */
    }
    if (pulse < 40)
        pulse = 50;

    FPGA_STAMP_CLEAR(); /* the image is about to go */
    fpga_state = FX2FW_FPGA_IDLE;
#if FPGA_LOADER_UART1
    SCON1 = 0x20; /* mode 0, SM2 = 1: shift clock CLKOUT/4 (vendor value) */
    TI1 = 0;
#endif
    FPGA_OE_SETUP();
    FPGA_NCONFIG_LOW();
    if (sel != POL_IFCLK_KEEP) {
        delay_us(5);             /* nCONFIG low has reached the FPGA */
        usb_ifconfig_write(ifc); /* FPGA held in reset: nothing clocked by IFCLK runs */
    }
    while (pulse >= 200) {
        delay_us(200);
        pulse -= 200;
    }
    delay_us((uint8_t)pulse);
    FPGA_NCONFIG_HIGH();
    for (polls = 0; !FPGA_NSTATUS(); polls++) {
        if (polls >= FPGA_NSTATUS_POLLS) {
            fpga_state = FX2FW_FPGA_ERROR;
            put_pins(out);
            fpga_reply_len = 2;
            return FX2FW_ST_TIMEOUT;
        }
        delay_us(10);
    }
    delay_us(FPGA_CF2CK_US);

    fpga_remaining = len;
    fpga_shifted = 0;
    fpga_overrun = 0;
    fpga_src_ep2 = (uint8_t)(flags & FX2FW_FPGA_SRC_EP2);
    if (fpga_src_ep2)
        usb_fifo_reset(); /* drop stale EP2 data, re-arm both buffers */
    fpga_state = FX2FW_FPGA_ACTIVE;
    put_pins(out);
    fpga_reply_len = 2;
    return FX2FW_ST_OK;
}

static void shift_n(const __xdata uint8_t *p, uint16_t n)
{
    shift_src = p;
    shift_cnt = n;
    fpga_shift();
    fpga_remaining -= n;
    fpga_shifted += n;
}

uint8_t fpga_data(const __xdata uint8_t *d, uint8_t n, __xdata uint8_t *out)
{
    if (fpga_state != FX2FW_FPGA_ACTIVE)
        return FX2FW_ST_STATE;
    if ((uint32_t)n > fpga_remaining)
        return FX2FW_ST_BAD_LEN;
    shift_n(d, n);
    put_u32(out, fpga_remaining);
    fpga_reply_len = 4;
    return FX2FW_ST_OK;
}

/* EP2 OUT (alt 0, CPU mode): drain one packet per call. */
void fpga_poll(void)
{
    uint16_t n;
    if (fpga_state != FX2FW_FPGA_ACTIVE || !fpga_src_ep2 || usb_alt != 0)
        return;
    if (EP2CS & bmEPEMPTY)
        return;
    n = (uint16_t)((EP2BCH << 8) | EP2BCL);
    if ((uint32_t)n > fpga_remaining) {
        fpga_overrun = 1;
        n = (uint16_t)fpga_remaining;
    }
    if (n)
        shift_n(EP2FIFOBUF, n);
    OUTPKTEND = bmSKIP | 0x02; SYNCDELAY; /* buffer back to USB */
}

static void put_status(__xdata uint8_t *out)
{
    out[0] = fpga_state;
    put_pins(&out[1]);
    out[3] = fpga_overrun;
    put_u32(&out[4], fpga_remaining);
    put_u32(&out[8], fpga_shifted);
    fpga_reply_len = 12;
}

/* args: extra DCLK cycles after the data (2, LE) */
uint8_t fpga_end(const __xdata uint8_t *args, __xdata uint8_t *out)
{
    if (fpga_state != FX2FW_FPGA_ACTIVE)
        return FX2FW_ST_STATE;
    fpga_clocks((uint16_t)(args[0] | (args[1] << 8)));
    fpga_state = FPGA_CONF_DONE() ? FX2FW_FPGA_IDLE : FX2FW_FPGA_ERROR;
    fpga_src_ep2 = 0;
    put_status(out);
    if (fpga_state != FX2FW_FPGA_IDLE)
        return FX2FW_ST_FPGA_FAIL;
    return fpga_remaining ? FX2FW_ST_STATE : FX2FW_ST_OK;
}

uint8_t fpga_status(__xdata uint8_t *out)
{
    put_status(out);
    return FX2FW_ST_OK;
}

/* Stops the loader; never touches nCONFIG. */
void fpga_abort(void)
{
    if (fpga_state == FX2FW_FPGA_ACTIVE)
        fpga_state = FX2FW_FPGA_IDLE;
    fpga_src_ep2 = 0;
}

#if FPGA_STAMP_BUILT
/* d / n: the request's argument bytes (0 = read, FX2FW_STAMP_LEN = set); out: 17 bytes. Compact (the
 * 500/510/700/710 build only: fw.h): the stamp bytes are the last ones set,
 * meaningful only with out[0] = 1. */
uint8_t fpga_stamp_op(const __xdata uint8_t *d, uint8_t n, __xdata uint8_t *out)
{
    uint8_t i, st = FX2FW_ST_OK, ok = (uint8_t)(fpga_state == FX2FW_FPGA_IDLE && FPGA_CONF_DONE());
    if (n) {
        if (n != FX2FW_STAMP_LEN)
            return FX2FW_ST_BAD_LEN;
        if (ok)
            fpga_stamp_set = 1;
        else
            st = FX2FW_ST_STATE;
    }
    out[0] = (uint8_t)(ok & fpga_stamp_set);
    for (i = 0; i < FX2FW_STAMP_LEN; i++) {
        if (n && !st)
            fpga_stamp[i] = d[i];
        out[1 + i] = fpga_stamp[i];
    }
    return st;
}
#endif
