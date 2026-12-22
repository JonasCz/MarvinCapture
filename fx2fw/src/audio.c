/*
 * MarvinCapture FX2 firmware - audio path of acap / araw. 500/510/700/710 full image only.
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The FPGA builds finished 64-byte EP1 packets (first byte 0x71, never the op of a reply). The CPU copies
 * them off the slave FIFO's data bus (port B reads its pins whatever drives them, TRM 13.4) into a ring in
 * program RAM and from there to EP1 IN; it never looks inside. Handshake, on two existing wires:
 *
 *   SLRD (RDY0) high   the FPGA has a whole packet
 *   PA7 high           we have room and want it
 *   SLRD low           the FPGA is between two video packets: the bus is ours, byte 0 is on it
 *   PA7 low            start: byte n is there from 16 n clocks after this edge on, for 16 clocks
 *
 * From the PA7 edge on every instruction counts: 4 instruction cycles (16 clocks) per byte, interrupts off.
 * PA7 is FLAGD otherwise (PORTACFG.7 = 1, inherited): only audio_op / audio_stop change that, the only
 * writers of PORTACFG here; OEA.7 goes through ports.c.
 */
#include "fw.h"

#if BOARD_HAS_AUDIO

#define RING_LO 0x23        /* 0x2300-0x3FFF; mkimage.py keeps the code below (Makefile CODE_SIZE) */
#define RING_HI 0x40
#define RING_PKTS ((RING_HI - RING_LO) * 4)
#define PA7_BIT 0x80
#define AUDIO_MARK 0x71

static __data uint8_t a_on, a_used, a_max;
static __data uint8_t wh, wl, rh, rl;

#define X8(s) s s s s s s s s
#define TAKE1 "mov a,_IOB\n movx @r1,a\n"     /* 2 + 2 instruction cycles = 16 clocks */
#define COPY1 "movx a,@r0\n movx @r1,a\n"

/* Both naked functions save every register they use: sdcc keeps the caller's values in registers across
 * the calls (it sees no clobbers in a naked function).
 *
 * AP2 = the ring slot. Returns 1: 64 bytes taken; 0: no grant in ~40 us (cannot happen while the image
 * streams: a video packet is 11 us). */
static uint8_t take64(void) __naked
{
    __asm
    push ar1
    push ar2
    push ar7
    mov  _MPAGE,#0xE6
    mov  r1,#0x7C               ; XAUTODAT2
    mov  dptr,#_GPIFREADYSTAT
    mov  r7,#60
    mov  a,_sh_ioa
    orl  a,#0x80
    mov  r2,_sh_ioa
    clr  _EA
    mov  _IOA,a                 ; request
00001$:
    movx a,@dptr                ; 2
    jnb  acc.0,00002$           ; 4
    djnz r7,00001$              ; 3
    mov  _IOA,r2
    setb _EA
    mov  dpl,#0
    ljmp 00003$
00002$:
    mov  _IOA,r2                ; start; the NOPs put the reads into the middle of the bytes
    nop                         ; (510, 2026-12-22: one NOP reads 1-2 clocks after the start of a byte)
    nop
    nop
    __endasm;
    __asm__(X8(X8(TAKE1)));
    __asm
    setb _EA
    mov  dpl,#1
00003$:
    pop  ar7
    pop  ar2
    pop  ar1
    ret
    __endasm;
}

/* 64 bytes autopointer 1 -> 2 */
static void copy64(void) __naked
{
    __asm
    push ar0
    push ar1
    push ar7
    mov  _MPAGE,#0xE6
    mov  r0,#0x7B
    mov  r1,#0x7C
    mov  r7,#8
00001$:
    __endasm;
    __asm__(X8(COPY1));
    __asm
    djnz r7,00001$
    pop  ar7
    pop  ar1
    pop  ar0
    ret
    __endasm;
}

/* Also run at start-up and on every alt change, bus reset and SET_CONFIGURATION (usb.c). */
void audio_stop(void)
{
    a_on = 0;
    if (!(PORTACFG & PA7_BIT)) {
        PORTACFG |= PA7_BIT; SYNCDELAY;     /* FLAGD again */
        ports_write(PORT_OEA, (uint8_t)(OEA & (uint8_t)~PA7_BIT));
    }
}

uint8_t audio_op(uint8_t arg, __xdata uint8_t *out)
{
    if (arg > FX2FW_AUDIO_STATUS)
        return FX2FW_ST_BAD_ARG;
    if (arg == FX2FW_AUDIO_ON) {
        if (usb_alt != 3)
            return FX2FW_ST_STATE;
        a_on = 0;
        a_used = a_max = 0;
        wh = rh = RING_LO;
        wl = rl = 0;
        ports_write(PORT_IOA, (uint8_t)(sh_ioa & (uint8_t)~PA7_BIT));
        ports_write(PORT_OEA, (uint8_t)(OEA | PA7_BIT));
        PORTACFG &= (uint8_t)~PA7_BIT; SYNCDELAY;
        a_on = 1;
    } else if (arg == FX2FW_AUDIO_OFF) {
        audio_stop();
    }
    out[0] = a_on;
    out[1] = a_used;
    out[2] = a_max;
    a_max = a_used;
    return FX2FW_ST_OK;
}

/* At most one packet FPGA -> ring and one ring -> EP1 IN (ep1_free: no reply waits for it).
 * Returns 1 if it copied something (~60-130 us went by). */
uint8_t audio_poll(uint8_t ep1_free)
{
    uint8_t did = 0;
    if (!a_on)
        return 0;
    if (a_used != RING_PKTS && (GPIFREADYSTAT & 0x01)) {
        AUTOPTRH2 = wh;
        AUTOPTRL2 = wl;
        if (take64() && *(__xdata uint8_t *)(((uint16_t)wh << 8) | wl) == AUDIO_MARK) {
            wl += 64;
            if (!wl && ++wh == RING_HI)
                wh = RING_LO;
            if (++a_used > a_max)
                a_max = a_used;
        }
        did = 1;
    }
    if (a_used && ep1_free && !(EP1INCS & bmEPBUSY)) {
        AUTOPTR1H = rh;
        AUTOPTR1L = rl;
        AUTOPTRH2 = 0xE7;
        AUTOPTRL2 = 0xC0;
        copy64();
        EP1INBC = 64; SYNCDELAY;
        rl += 64;
        if (!rl && ++rh == RING_HI)
            rh = RING_LO;
        a_used--;
        did = 1;
    }
    return did;
}

#endif
