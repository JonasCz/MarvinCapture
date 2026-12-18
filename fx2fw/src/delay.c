/*
 * MarvinCapture FX2 firmware - busy-wait delays (48 MHz CPU: 1 cycle = 4 clocks = 83.3 ns).
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "fw.h"

/* 14 cycles per iteration = 1.17 us; argument in DPL. __naked: the registers
 * used are saved, sdcc does not know the asm clobbers them. Bank 0 only. */
void delay_us(uint8_t us) __naked
{
    (void)us;
    __asm
    push acc
    push psw
    push ar6
    push ar7
    mov a, dpl
    jz 00009$
    mov r6, a
00001$:
    mov r7, #3          ; 2 cycles
00002$:
    djnz r7, 00002$     ; 3 x 3 cycles
    djnz r6, 00001$     ; 3 cycles
00009$:
    pop ar7
    pop ar6
    pop psw
    pop acc
    ret
    __endasm;
}

void delay_ms(uint16_t ms)
{
    while (ms--) {
        delay_us(250);
        delay_us(250);
        delay_us(250);
        delay_us(200); /* ~1.0 ms with call overhead */
    }
}
