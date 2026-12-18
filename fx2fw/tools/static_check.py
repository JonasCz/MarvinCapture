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

Read-modify-write of IOA/IOD/IOE (IOx reads return the PINS, TRM 13.2, so an
RMW re-latches every other bit from its pin): orl/anl/xrl/inc/dec/xch on the
byte are refused everywhere; bit ops (setb/clr/cpl/mov bit,c/jbc) on PAx are
refused everywhere (PA1 is written by the LED ISR as `mov a,_sh_ioa; mov
acc.1,c; mov _IOA,a`, checked); bit ops on PDx only for the 500/700 FPGA
loader's PD4-PD6 (fpga, main loop: no ISR writes IOD, and ports_write re-latches
IOD from the shadow before any OED enable) and the Deluxe minimal image's alt
mode lines PD4-PD6 (no shadow there, OED = 0xFF: pin = latch); any port write
in an interrupt function (one with RETI) other than the LED ISR's is refused.
ports_write must store the shadow before the port write (the LED ISR reads it).

Usage: static_check.py BUILD_DIR BOARD(0|1) VARIANT(full|minimal) [-v]
       static_check.py --selftest BUILD_DIR   (marvin56-full build: each seeded
                                               violation must be caught)
"""
import os
import re
import sys

SFR_PORTS = {'_IOA', '_IOD', '_OEA', '_OED', '_IOE', '_OEE', '_IOC', '_OEC', '_SCON1', '_SBUF1'}
LATCHES = {'_IOA', '_IOD', '_IOE'}
NUMERIC = {'0x80': '_IOA', '0xb0': '_IOD', '0xb1': '_IOE'}
NUMERIC.update({f'_ioa.{i}': f'_PA{i}' for i in range(8)})
NUMERIC.update({f'_iod.{i}': f'_PD{i}' for i in range(8)})
BIT_OPS = ('setb', 'clr', 'cpl', 'mov', 'jbc')
BYTE_RMW = ('orl', 'anl', 'xrl', 'inc', 'dec', 'xch', 'xchd')
BITS = {f'_PA{i}' for i in range(8)} | {f'_PD{i}' for i in range(8)} | {'_TI1'}
XREGS = {'_IFCONFIG', '_I2CS', '_I2DAT', '_I2CTL', '_PORTACFG', '_PORTCCFG', '_PORTECFG', '_USBCS', '_CPUCS'}


def norm(o):
    """Other spellings of the port latches (numeric byte address, `_IOA.n`)."""
    return NUMERIC.get(o.lower(), o)


def isr_functions(path):
    """Functions that contain a RETI (interrupt handlers)."""
    func, isrs = '?', set()
    for ln in open(path):
        s = ln.split(';')[0].strip()
        m = re.match(r'^(_\w+):$', s)
        if m and not s.startswith('_0'):
            func = m.group(1)
        if s.lower() == 'reti':
            isrs.add(func)
    return isrs


def scan(path, rmw=None, hist=None):
    """Yield (function, target, line) for each write. rmw: list that collects
    (function, target, line, kind) for every read-modify-write of a port
    latch; hist: dict function -> list of its normalized instructions so far
    (for the order checks)."""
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
        ins, ops = m.group(1).lower(), [norm(o.strip()) for o in m.group(2).split(',')]
        if hist is not None:
            hist.setdefault(func, []).append((ins, ops, s))
        if rmw is not None:
            if ins in BYTE_RMW and any(o in LATCHES for o in ops):
                rmw.append((func, next(o for o in ops if o in LATCHES), s, 'byte'))
            elif ins in BIT_OPS and ops and ops[0] in BITS and ops[0] != '_TI1':
                rmw.append((func, ops[0], s, 'bit'))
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
        if ins in ('mov', 'orl', 'anl', 'xrl', 'inc', 'dec', 'setb', 'clr', 'cpl', 'movc', 'jbc') and \
                (tgt in SFR_PORTS or tgt in BITS):
            yield func, tgt, s
        elif ins in ('xch', 'xchd') and len(ops) > 1 and ops[1] in SFR_PORTS:
            yield func, ops[1], s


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


SELFTESTS = [
    # (name, file, old text, new text): each must make the check fail
    ('LED ISR bit op on PA1 (RMW of IOA)', 'led.asm', 'mov _IOA, a', 'mov _PA1, c'),
    ('LED ISR IOA not from the shadow', 'led.asm', 'mov a, _sh_ioa', 'mov a, _led_acc'),
    ('ports_write IOA before the shadow store', 'ports.asm', '\tmov\t_sh_ioa,r7\n', '\tnop\n'),
    ('byte RMW of IOD', 'usb.asm', '\tret\n', '\torl\t_IOD,#0x01\n\tret\n'),
    ('byte RMW of IOA', 'usb.asm', '\tret\n', '\tanl\t_IOA,#0xfe\n\tret\n'),
    ('bit op on PA3', 'usb.asm', '\tret\n', '\tsetb\t_PA3\n\tret\n'),
    ('bit op on PD2 outside the loader', 'ep1.asm', '\tret\n', '\tclr\t_PD2\n\tret\n'),
    ('loader bit op in an ISR', 'led.asm', 'clr _TF2', 'clr _TF2\n\tsetb _PD4'),
]


def selftest(d):
    import shutil
    import tempfile
    fails = 0
    for name, f, old, new in SELFTESTS:
        with tempfile.TemporaryDirectory() as t:
            for g in os.listdir(d):
                if g.endswith('.asm'):
                    shutil.copy(os.path.join(d, g), t)
            txt = open(os.path.join(t, f)).read()
            if old not in txt:
                print(f'selftest {name}: seed text not found in {f}')
                fails += 1
                continue
            open(os.path.join(t, f), 'w').write(txt.replace(old, new, 1))
            sys.argv = ['static_check.py', t, '0', 'full']
            import io
            import contextlib
            with contextlib.redirect_stdout(io.StringIO()):
                rc = main()
            if rc == 0:
                print(f'selftest {name}: NOT caught')
                fails += 1
    print(f'static_check selftest: {len(SELFTESTS) - fails} of {len(SELFTESTS)} seeded violations caught')
    return 1 if fails else 0


def main():
    if sys.argv[1] == '--selftest':
        return selftest(sys.argv[2])
    d, board, variant = sys.argv[1], int(sys.argv[2]), sys.argv[3]
    verbose = '-v' in sys.argv
    writes = []
    rmws = []
    hists = {}
    isrs = set()
    for f in sorted(os.listdir(d)):
        if f.endswith('.asm') and f != 'startup.asm':
            mod = f[:-4]
            rmw, hist = [], {}
            isrs |= {(mod, fn) for fn in isr_functions(os.path.join(d, f))}
            for func, tgt, s in scan(os.path.join(d, f), rmw, hist):
                writes.append((mod, func, tgt, s))
            rmws += [(mod,) + r for r in rmw]
            hists.update({(mod, fn): h for fn, h in hist.items()})
    bad = []
    for mod, func, tgt, s, kind in rmws:
        ok = False
        if kind == 'bit' and tgt in ('_PD4', '_PD5', '_PD6') and (mod, func) not in isrs:
            ok = (board == 0 and variant == 'full' and mod == 'fpga') or \
                 (board == 1 and variant == 'minimal' and mod == 'usb' and func == '_deluxe_alt_lines')
        if verbose or not ok:
            print(f'{"OK " if ok else "BAD"} RMW ({kind}) {mod}.{func}: {s}')
        if not ok:
            bad.append((mod, func, f'read-modify-write of a port latch: {s}'))
    for (mod, func) in sorted(isrs):
        for mod2, func2, tgt, s in writes:
            if (mod2, func2) == (mod, func) and tgt in SFR_PORTS | BITS and \
                    not (mod == 'led' and func == '_led_isr' and tgt == '_IOA'):
                print(f'BAD port write in an interrupt function {mod}.{func}: {s}')
                bad.append((mod, func, s))
    # the LED ISR's IOA write: from the shadow, only PA1 replaced
    for (mod, func), h in hists.items():
        for i, (ins, ops, s) in enumerate(h):
            if ins != 'mov' or not ops or ops[0] != '_IOA':
                continue
            prev = [(x[0], x[1]) for x in h[max(0, i - 2):i]]
            if mod == 'led' and func == '_led_isr':
                if ops[1:] != ['a'] or prev != [('mov', ['a', '_sh_ioa']), ('mov', ['acc.1', 'c'])]:
                    print(f'BAD led._led_isr: IOA not written as sh_ioa with PA1 replaced: {s}')
                    bad.append((mod, func, s))
            elif mod == 'ports' and func == '_ports_write':
                # shadow first: either straight from sh_ioa, or right after storing the value in it
                if ops[1:] != ['_sh_ioa'] and (not prev or prev[-1] != ('mov', ['_sh_ioa'] + ops[1:])):
                    print(f'BAD ports._ports_write: IOA written without the shadow stored first: {s}')
                    bad.append((mod, func, s))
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
                # S1: whole-byte latch writes only from the shadow (ports.c); the
                # LED ISR writes IOA from sh_ioa (checked below)
                ok = (mod == 'ports' and func == '_ports_write') or \
                     (board == 1 and mod == 'main' and func == '_board_cold_init') or \
                     (board == 0 and tgt == '_IOA' and mod == 'led' and func == '_led_isr')
            elif tgt in ('_OEA', '_OED'):
                ok = (mod == 'ports' and func == '_ports_write') or mod == 'fpga' or \
                     (mod == 'main' and func == '_board_cold_init')
            elif tgt in ('_PD4', '_PD5'):
                ok = mod == 'fpga' or (board == 1 and mod in ('main', 'usb'))
            elif tgt == '_IOE':
                ok = False   # 500/700: never
            elif tgt.startswith('_PA'):
                ok = False   # RMW of IOA (PA1: the LED ISR writes IOA from the shadow)
            elif tgt.startswith('_PD'):
                ok = False   # full Deluxe: IOD only through ports_write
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
