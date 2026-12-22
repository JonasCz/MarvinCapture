#!/usr/bin/env python3
# MarvinCapture FX2 firmware - static write audit of the compiled modules.
# Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
"""Scan the sdcc-generated .asm of one build and list every instruction that
WRITES a port / OE / I2C / IFCONFIG / port-config register, by module and
function. Fails if a write appears outside the modules allowed to make it:

  minimal, 500/700 : no such write anywhere (ports, I2C, IFCONFIG untouched)
  minimal, Deluxe  : only the board cold init (main) and the alt mode lines
                     (usb, one whole-byte IOD write from a constant)
  full             : I2CS/I2DAT only in i2c; IFCONFIG only in usb_ifconfig_write;
                     whole-byte IOA/IOD/IOE only from the latch shadow: IOA in
                     ports_write / ports_pwr, IOD in ports_write / ports_iod_raw
                     and the FPGA loader's fpga_shift / fpga_clocks (which must
                     build their values from _sh_iod and never read _IOD), IOE in
                     ports_ioe; OEA in ports_write / ports_pwr, OED in ports_write
                     (+ the Deluxe cold init); i2c_read reads the last byte
                     right after STOP (TRM 13.5.4)

Read-modify-write of IOA/IOD/IOE (IOx reads return the PINS, TRM 13.2, so an
RMW re-latches every other bit from its pin): orl/anl/xrl/inc/dec/xch on the
byte and bit ops (setb/clr/cpl/mov bit,c/jbc) on ANY PAx / PDx pin are refused
everywhere, the FPGA loader included (it writes whole bytes from the shadow).
No port write at all in an interrupt function (one with RETI).
ports_write must store the IOA shadow before the port write.

PA1 = the FPGA / analog power enable (500/510/700/710, active low): its shadow
bit and OE bit change only in ports_pwr, which only power.c calls. So: stores
to _sh_ioa only in ports_init, ports_pwr and ports_write (there each right
after `lcall _pol_keep_pwr`, which keeps PA1; ports_write calls it for the
IOA and the OEA path); `lcall _ports_pwr` only from the power module.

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
    ('ports_write IOA before the shadow store', 'ports.asm', '\tmov\t_sh_ioa,dpl\n',
     '\tmov\t_IOA,dpl\n\tmov\t_sh_ioa,dpl\n'),
    ('byte RMW of IOD', 'usb.asm', '\tret\n', '\torl\t_IOD,#0x01\n\tret\n'),
    ('byte RMW of IOA', 'usb.asm', '\tret\n', '\tanl\t_IOA,#0xfe\n\tret\n'),
    ('bit op on PA3', 'usb.asm', '\tret\n', '\tsetb\t_PA3\n\tret\n'),
    ('bit op on PD2', 'ep1.asm', '\tret\n', '\tclr\t_PD2\n\tret\n'),
    ('loader bit op on PD4 (DCLK)', 'fpga.asm', 'mov _IOD, r4', 'setb _PD4'),
    ('loader bit op on PD5 (DATA0)', 'fpga.asm', 'mov _IOD, r3', 'mov _PD5, c'),
    ('loader IOD not from the shadow', 'fpga.asm', 'mov a, _sh_iod', 'mov a, _IOD'),
    ('port write in an ISR', 'usb.asm', '\treti\n', '\tmov\t_IOA,_sh_ioa\n\treti\n'),
    ('PA1 shadow bit set outside ports_pwr', 'usb.asm', '\tret\n', '\torl\t_sh_ioa,#0x02\n\tret\n'),
    ('ports_write IOA without pol_keep_pwr', 'ports.asm', '\tlcall\t_pol_keep_pwr\n\tmov\t_sh_ioa,dpl',
     '\tnop\n\tmov\t_sh_ioa,dpl'),
    ('ports_pwr called outside power.c', 'usb.asm', '\tret\n', '\tlcall\t_ports_pwr\n\tret\n'),
    ('take64 does not save r7', 'audio.asm', '\tpush ar7', '\tnop'),
    ('PORTACFG written outside audio.c', 'usb.asm', '\tret\n', '\tmov\tdptr,#_PORTACFG\n\tmovx\t@dptr,a\n\tret\n'),
    ('OEA written outside ports', 'usb.asm', '\tret\n', '\torl\t_OEA,#0x02\n\tret\n'),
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
    for mod, func, tgt, s, kind in rmws:   # no exception: every RMW of a port latch is refused
        print(f'BAD RMW ({kind}) {mod}.{func}: {s}')
        bad.append((mod, func, f'read-modify-write of a port latch: {s}'))
    for (mod, func) in sorted(isrs):
        for mod2, func2, tgt, s in writes:
            if (mod2, func2) == (mod, func) and tgt in SFR_PORTS | BITS:
                print(f'BAD port write in an interrupt function {mod}.{func}: {s}')
                bad.append((mod, func, s))
    # PA1 (power enable): the IOA shadow is stored only by ports_init / ports_pwr /
    # ports_write (there right after pol_keep_pwr); ports_pwr is called only from power.c
    sh_store = ('mov', 'orl', 'anl', 'xrl', 'inc', 'dec', 'xch', 'setb', 'clr', 'cpl')
    for (mod, func), h in hists.items():
        for i, (ins, ops, s) in enumerate(h):
            if ins in sh_store and ops and (ops[0] == '_sh_ioa' or ops[0].startswith('_sh_ioa.')):
                ok = mod == 'ports' and func in ('_ports_init', '_ports_pwr')
                if mod == 'ports' and func == '_ports_write':
                    ok = i > 0 and h[i - 1][0] == 'lcall' and h[i - 1][1] == ['_pol_keep_pwr']
                if not ok:
                    print(f'BAD {mod}.{func}: IOA shadow (PA1 = power enable) stored outside the power path: {s}')
                    bad.append((mod, func, s))
            if ins in ('lcall', 'acall', 'ljmp', 'ajmp') and ops == ['_ports_pwr'] and mod != 'power':
                print(f'BAD {mod}.{func}: ports_pwr (PA1 = power enable) called outside power.c: {s}')
                bad.append((mod, func, s))
    if board == 0 and variant == 'full':
        pw = hists.get(('ports', '_ports_write'), [])
        if sum(1 for ins, ops, _ in pw if ins == 'lcall' and ops == ['_pol_keep_pwr']) < 2:
            print('BAD ports._ports_write: IOA and OEA paths must both go through pol_keep_pwr (PA1)')
            bad.append(('ports', '_ports_write', 'pol_keep_pwr'))
        # the loader's IOD values come from the shadow, never from a pin read
        for fn in ('_fpga_shift', '_fpga_clocks'):
            h = hists.get(('fpga', fn), [])
            if not any('_sh_iod' in ops for _, ops, _ in h):
                print(f'BAD fpga.{fn}: IOD not built from _sh_iod')
                bad.append(('fpga', fn, 'no _sh_iod'))
            for ins, ops, s in h:
                if '_IOD' in ops[1:] or (ins != 'mov' and ops and ops[0] == '_IOD'):
                    print(f'BAD fpga.{fn}: IOD read: {s}')
                    bad.append(('fpga', fn, s))
        # audio: IOA = the shadow, with PA7 (request) set or not; byte 0 .. 63 at 4 cycles each
        h = [(ins, ops) for ins, ops, _ in hists.get(('audio', '_take64'), [])]
        ioa = [i for i, (ins, ops) in enumerate(h) if ops and ops[0] == '_IOA']
        lo = re.search(r'#define RING_LO 0x([0-9A-Fa-f]+)', open('src/audio.c').read())
        cs = re.search(r'^ifeq \(\$\(BOARD\),marvin56\).*?^CODE_SIZE := (0x[0-9A-Fa-f]+)', open('Makefile').read(), re.M | re.S)
        if not lo or not cs or int(lo.group(1), 16) << 8 != int(cs.group(1), 16):
            print('BAD audio.c RING_LO and the Makefile CODE_SIZE differ: the ring would overwrite code')
            bad.append(('audio', 'RING_LO', 'CODE_SIZE'))
        # naked functions must save every register they write (sdcc keeps caller values in them)
        for fn in ('_take64', '_copy64'):
            hh = [(ins, ops) for ins, ops, _ in hists.get(('audio', fn), [])]
            used = {o[0] for i, o in hh if i in ('mov', 'djnz', 'inc', 'dec') and o and re.match(r'r[0-7]$', o[0])}
            saved = {o[0] for i, o in hh if i == 'push'}
            if not hh or not used or used - {x[2:] and 'r' + x[2:] for x in saved} or \
                    [o[0] for i, o in hh if i == 'push'] != [o[0] for i, o in hh if i == 'pop'][::-1]:
                print(f'BAD audio.{fn}: registers {sorted(used)} not all saved')
                bad.append(('audio', fn, 'registers'))
        body = [('mov', ['a', '_IOB']), ('movx', ['@r1', 'a'])] * 64
        if (len(ioa) != 3 or [h[i] for i in ioa] != [('mov', ['_IOA', 'a'])] + [('mov', ['_IOA', 'r2'])] * 2
                or ('mov', ['r2', '_sh_ioa']) not in h[:ioa[0]] or ('orl', ['a', '#0x80']) not in h[:ioa[0]]
                or [x for x in h[ioa[2] + 1:] if x[0] != 'nop'][:128] != body):
            print('BAD audio._take64: IOA not from the shadow, or the byte loop changed')
            bad.append(('audio', '_take64', 'IOA / timing'))
    for (mod, func), h in hists.items():
        for i, (ins, ops, s) in enumerate(h):
            if ins != 'mov' or not ops or ops[0] != '_IOA':
                continue
            prev = [(x[0], x[1]) for x in h[max(0, i - 2):i]]
            if mod == 'ports' and func == '_ports_write':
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
                ok = mod in ('ep1', 'main') or (mod == 'i2c' and func == '_i2c_read')
            elif board == 1 and tgt == '_IOE':
                ok = (mod == 'ports' and func == '_ports_ioe') or (mod == 'main' and func == '_board_cold_init')
            elif board == 1 and tgt == '_OEE':
                ok = mod == 'fpga' or (mod == 'main' and func == '_board_cold_init')
            elif tgt == '_IOA':
                # S1: whole-byte latch writes only from the shadow (ports.c)
                ok = (mod == 'ports' and func in ('_ports_write', '_ports_pwr')) or \
                     (board == 0 and mod == 'audio' and func == '_take64') or \
                     (board == 1 and mod == 'main' and func == '_board_cold_init')
            elif tgt == '_IOD':
                ok = (mod == 'ports' and func in ('_ports_write', '_ports_iod_raw')) or \
                     (board == 0 and mod == 'fpga' and func in ('_fpga_shift', '_fpga_clocks')) or \
                     (board == 1 and mod == 'main' and func == '_board_cold_init')
            elif tgt == '_OEA':
                ok = (mod == 'ports' and func in ('_ports_write', '_ports_pwr')) or \
                     (board == 1 and mod == 'main' and func == '_board_cold_init')
            elif tgt == '_OED':
                ok = (mod == 'ports' and func == '_ports_write') or \
                     (board == 1 and mod == 'main' and func == '_board_cold_init')
            elif tgt == '_IOE':
                ok = False   # 500/700: never
            elif tgt.startswith('_PA') or tgt.startswith('_PD'):
                ok = False   # a bit op = RMW of the port (TRM 13.2): never
            elif tgt == '_IFCONFIG':
                # B1: one writer (IFCLK op / FPGA_BEGIN), never start-up or alt code
                ok = (mod == 'usb' and func == '_usb_ifconfig_write') or \
                     (board == 1 and mod == 'main' and func == '_board_cold_init')
            elif tgt in ('_SCON1', '_SBUF1', '_TI1'):
                ok = board == 1 and (mod == 'fpga' or (mod == 'main' and func == '_board_cold_init'))
            elif tgt in ('_PORTACFG', '_PORTCCFG', '_PORTECFG'):
                # PA7 / FLAGD: the audio path only
                ok = (board == 1 and mod == 'main' and func == '_board_cold_init') or \
                     (board == 0 and tgt == '_PORTACFG' and mod == 'audio' and func in ('_audio_op', '_audio_stop'))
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
