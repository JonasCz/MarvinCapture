#!/usr/bin/env python3
# MarvinCapture FX2 firmware - static write audit of the compiled modules.
# Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
"""Scan the sdcc-generated .asm of one build and list every instruction that
WRITES a port / OE / I2C / IFCONFIG / port-config register, by module and
function. Fails if a write appears outside the modules allowed to make it:

  minimal, 500/700 : no such write anywhere (ports, I2C, IFCONFIG untouched)
  minimal, Deluxe  : only the board cold init (main) and the alt mode lines (usb)
  full             : nCONFIG (PD6 on the 500/700, IOE on the Deluxe) only in fpga;
                     PA1 (500/700 front LED) only in the LED ISR (led.c led_isr);
                     I2CS/I2DAT only in i2c; whole-port writes only in ep1
                     (policy-checked), fpga and main (Deluxe cold init)
                     -- now: IOA/IOD/IOE whole-byte writes only from the latch
                     shadow (ports.c), IFCONFIG only in usb_ifconfig_write;
                     i2c_read reads the last byte right after STOP (TRM 13.5.4)

Usage: static_check.py BUILD_DIR BOARD(0|1) VARIANT(full|minimal) [-v]
"""
import os
import re
import sys

SFR_PORTS = {'_IOA', '_IOD', '_OEA', '_OED', '_IOE', '_OEE', '_IOC', '_OEC', '_SCON1', '_SBUF1'}
BITS = {f'_PA{i}' for i in range(8)} | {f'_PD{i}' for i in range(8)} | {'_TI1'}
XREGS = {'_IFCONFIG', '_I2CS', '_I2DAT', '_I2CTL', '_PORTACFG', '_PORTCCFG', '_PORTECFG', '_USBCS', '_CPUCS'}


def scan(path):
    """Yield (function, target, line) for each write."""
    func = '?'
    dptr = None
    for ln in open(path):
        s = ln.split(';')[0].strip()
        m = re.match(r'^(_\w+):$', s)
        if m and not s.startswith('_0'):
            func = m.group(1)
        if not s:
            continue
        m = re.match(r'(\w+)\s+(.*)', s)
        if not m:
            continue
        ins, ops = m.group(1).lower(), [o.strip() for o in m.group(2).split(',')]
        if ins == 'mov' and ops[0] == 'dptr' and ops[1].startswith('#'):
            dptr = ops[1][1:]
            continue
        if ins == 'movx' and ops[0] == '@dptr' and dptr in XREGS:
            yield func, dptr, s
            continue
        if ins in ('inc',) and ops[0] == 'dptr':
            dptr = None
            continue
        tgt = ops[0] if ops else ''
        if ins in ('mov', 'orl', 'anl', 'xrl', 'inc', 'dec', 'setb', 'clr', 'cpl', 'movc') and \
                (tgt in SFR_PORTS or tgt in BITS):
            yield func, tgt, s


def i2c_last_read_check(path):
    """S3 (TRM 13.5.4 step 14): in _i2c_read the last byte must be read from
    I2DAT in the instruction right after the STOP write (only the DPTR load in
    between). Returns a list of problems."""
    ins = []
    func = '?'
    for ln in open(path):
        s = ln.split(';')[0].strip()
        m = re.match(r'^(_\w+):$', s)
        if m:
            func = m.group(1)
            continue
        if s and not s.endswith('$:') and func == '_i2c_read':
            ins.append(re.sub(r'\s+', ' ', s))
    stops = [i for i in range(3, len(ins))
             if ins[i] == 'movx @dptr,a' and ins[i - 1] in ('orl acc,#0x40', 'orl a,#0x40')
             and ins[i - 3] == 'mov dptr,#_I2CS']
    if len(stops) != 1:
        return [f'i2c_read: expected one STOP write, found {len(stops)}']
    i = stops[0]
    if ins[i + 1:i + 3] != ['mov dptr,#_I2DAT', 'movx a,@dptr']:
        return [f'i2c_read: last I2DAT read not right after STOP: {ins[i + 1:i + 4]}']
    return []


def main():
    d, board, variant = sys.argv[1], int(sys.argv[2]), sys.argv[3]
    verbose = '-v' in sys.argv
    writes = []
    for f in sorted(os.listdir(d)):
        if f.endswith('.asm') and f != 'startup.asm':
            mod = f[:-4]
            for func, tgt, s in scan(os.path.join(d, f)):
                writes.append((mod, func, tgt, s))
    bad = []
    for mod, func, tgt, s in writes:
        ok = True
        if tgt in ('_USBCS', '_CPUCS'):
            ok = mod in ('usb', 'main')
        elif variant == 'minimal':
            ok = board == 1 and ((mod == 'main' and func in ('_board_cold_init', '_fw_main'))
                                 or (mod == 'usb' and func == '_deluxe_alt_lines'))
            if mod == 'main' and func == '_fw_main' and tgt not in ('_USBCS',):
                ok = False
        else:
            if tgt in ('_I2CS', '_I2DAT'):
                ok = mod == 'i2c'
            elif tgt == '_I2CTL':
                ok = mod in ('ep1', 'main')
            elif board == 0 and tgt == '_PD6':
                ok = mod == 'fpga'
            elif board == 1 and tgt == '_IOE':
                ok = (mod == 'ports' and func == '_ports_ioe') or (mod == 'main' and func == '_board_cold_init')
            elif board == 1 and tgt == '_OEE':
                ok = mod == 'fpga' or (mod == 'main' and func == '_board_cold_init')
            elif tgt in ('_IOA', '_IOD'):
                # S1: whole-byte latch writes only from the shadow (ports.c)
                ok = (mod == 'ports' and func == '_ports_write') or \
                     (board == 1 and mod == 'main' and func == '_board_cold_init')
            elif tgt in ('_OEA', '_OED'):
                ok = (mod == 'ports' and func == '_ports_write') or mod == 'fpga' or \
                     (mod == 'main' and func == '_board_cold_init')
            elif tgt in ('_PD4', '_PD5'):
                ok = mod == 'fpga' or (board == 1 and mod in ('main', 'usb'))
            elif board == 0 and tgt == '_PA1':
                # LED engine (protocol 1.2): only its Timer 2 ISR drives PA1
                ok = mod == 'led' and func == '_led_isr'
            elif tgt.startswith('_PD') or tgt.startswith('_PA'):
                ok = board == 1 and (mod == 'main' or (mod == 'usb' and func == '_deluxe_alt_lines'))
            elif tgt == '_IFCONFIG':
                # B1: one writer (IFCLK op / FPGA_BEGIN), never start-up or alt code
                ok = (mod == 'usb' and func == '_usb_ifconfig_write') or \
                     (board == 1 and mod == 'main' and func == '_board_cold_init')
            elif tgt in ('_SCON1', '_SBUF1', '_TI1'):
                ok = board == 1 and (mod == 'fpga' or (mod == 'main' and func == '_board_cold_init'))
            elif tgt in ('_PORTACFG', '_PORTCCFG', '_PORTECFG'):
                ok = board == 1 and mod == 'main' and func == '_board_cold_init'
        if verbose or not ok:
            print(f'{"OK " if ok else "BAD"} {mod}.{func}: {s}')
        if not ok:
            bad.append((mod, func, s))
    if variant == 'full':
        for prob in i2c_last_read_check(os.path.join(d, 'i2c.asm')):
            print('BAD', prob)
            bad.append(('i2c', '_i2c_read', prob))
    summary = {}
    for mod, func, tgt, s in writes:
        summary.setdefault(tgt, set()).add(f'{mod}.{func}')
    print(f'static_check {d}: {len(writes)} writes to ports/I2C/IFCONFIG/CPU regs; '
          + ('; '.join(f'{t}: {",".join(sorted(v))}' for t, v in sorted(summary.items())) or 'none'))
    if bad:
        print(f'static_check: {len(bad)} writes outside their allowed modules')
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
