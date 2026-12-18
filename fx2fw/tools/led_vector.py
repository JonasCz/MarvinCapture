#!/usr/bin/env python3
# MarvinCapture FX2 firmware - point the Timer 2 vector (0x002B) of a generated
# startup.asm at the LED engine ISR (src/led.c). LED builds only (Makefile).
# Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
import sys

path = sys.argv[1]
lines = open(path).read().split('\n')
for i, ln in enumerate(lines):
    if ln.strip() == '.org 0x002b':
        if lines[i + 1].strip().split(';')[0].strip() != 'reti':
            sys.exit(f'{path}: unexpected Timer 2 vector: {lines[i + 1]!r}')
        lines[i + 1] = '\tljmp _led_isr            ; Timer 2: LED engine (src/led.c, tools/led_vector.py)'
        lines.insert(i, '\t.globl _led_isr')
        open(path, 'w').write('\n'.join(lines))
        sys.exit(0)
sys.exit(f'{path}: no .org 0x002b')
