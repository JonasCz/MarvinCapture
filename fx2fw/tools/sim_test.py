#!/usr/bin/env python3
# MarvinCapture FX2 firmware - instruction-level smoke test in ucsim (s51).
# Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
"""Runs a built image in s51 (8052 model: the FX2 registers are plain XDATA,
so the USB core is NOT simulated - no interrupts, no write-1-to-clear, no
endpoint handshakes). What it does check is the firmware's own logic, on the
real 8051 code: start-up reaches the main loop, the port SFRs keep their
inherited values, EP0 requests produce the right register writes, the alt
register values, and the EP1 dispatcher's replies (by planting a request in
EP1OUTBUF and clearing EP1OUTCS.BUSY, as the core would).

Usage: sim_test.py BUILD_DIR BOARD(0|1) VARIANT(full|minimal)
"""
import re
import subprocess
import sys
import os
import tempfile

X = dict(USBIRQ=0xE65D, USBCS=0xE680, EP0CS=0xE6A0, EP1OUTCS=0xE6A1, EP1INCS=0xE6A2,
         EP1OUTBC=0xE68D, EP1INBC=0xE68F, EP0BCL=0xE68B, SUDPTRH=0xE6B3, SUDPTRL=0xE6B4,
         SETUPDAT=0xE6B8, EP0BUF=0xE740, EP1OUTBUF=0xE780, EP1INBUF=0xE7C0,
         IFCONFIG=0xE601, PINFLAGSAB=0xE602, PINFLAGSCD=0xE603, FIFOPINPOLAR=0xE609,
         EP2CFG=0xE612, EP4CFG=0xE613, EP6CFG=0xE614, EP8CFG=0xE615,
         EP2FIFOCFG=0xE618, EP6FIFOCFG=0xE61A, EP2AUTOINLENH=0xE620, EP2AUTOINLENL=0xE621,
         I2DAT=0xE679, I2CS=0xE678, I2CTL=0xE67A, INTSETUP=0xE668, REVCTL=0xE60B, CPUCS=0xE600, EP2CS=0xE6A3,
         PORTACFG=0xE670)
SFR = dict(IOA=0x80, IOD=0xB0, OEA=0xB2, OED=0xB5)
USBFRAMEL = 0xE685
EPIRQ = 0xE65F


class Session:
    def __init__(self, ihx, mapfile):
        self.ihx = ihx
        txt = open(mapfile).read()
        self.sym = {m.group(2): int(m.group(1), 16)
                    for m in re.finditer(r'^\s*(?:C:)?\s+([0-9A-F]{8})\s+(_\w+)', txt, re.M)}
        self.cmds = []
        self.reads = []
        self.runs = 0

    def setx(self, addr, *vals):
        self.cmds.append(f'set memory xram {addr:#x} ' + ' '.join(f'{v:#x}' for v in vals))

    def sets(self, addr, val):
        self.cmds.append(f'set memory sfr {addr:#x} {val:#x}')

    def seti(self, addr, val):
        self.cmds.append(f'set memory iram {addr:#x} {val:#x}')

    def run_to_loop(self):
        self.cmds.append('run')
        self.runs += 1

    def read(self, key, space, addr, n=1):
        self.cmds.append(f'dump {space} {addr:#x} {addr + n - 1:#x}')
        self.reads.append((key, space, addr, n, self.runs))

    def go(self):
        lines = [f'load "{self.ihx}"', f'break {self.sym["_ep1_poll"]:#x}'] + self.cmds + ['quit']
        out = subprocess.run(['s51', '-t', '8052', '-q'], input='\n'.join(lines) + '\n',
                             capture_output=True, text=True, timeout=300).stdout
        # stdin echo interleaves with the output at character level, but the
        # outputs keep their order: read k is searched after the stop of its run.
        stops = [m.end() for m in re.finditer(r'Stop at 0x[0-9a-f]+', out)]
        res = {}
        pos = 0
        for key, space, addr, n, run in self.reads:
            if run == 0 or run > len(stops):
                res[key] = []
                continue
            pos = max(pos, stops[run - 1])
            width = 4 if space == 'xram' else 2
            vals = []
            a = addr
            while len(vals) < n:
                m = re.compile(r'0x%0*x\s+(?:\w+:\s+0b[01]{8} 0x([0-9a-f]{2})|((?:[0-9a-f]{2} )+))'
                               % (width, a)).search(out, pos)
                if not m:
                    break
                got = [int(m.group(1), 16)] if m.group(1) else [int(v, 16) for v in m.group(2).split()]
                vals += got
                a += len(got)
                pos = m.end()
            res[key] = vals[:n]
        return res, out


def startup_a0_case(d):
    """Nit: a SUDAV pending at start-up for the core's own 0xA0 request (the
    one that released the CPU) is dropped, not answered with a STALL."""
    s = Session(os.path.abspath(f'{d}/fx2fw.ihx'), f'{d}/fx2fw.map')
    img = open(f'{d}/fx2fw.bin', 'rb').read()
    for a in range(0x60, 0x1D0, 16):
        s.setx(a, *img[a:a + 16])
    for k, v in dict(IOA=0x01, IOD=0xCB, OEA=0x8A, OED=0x7F).items():
        s.sets(SFR[k], v)
    s.setx(X['IFCONFIG'], 0xA3)
    s.setx(X['EP0CS'], 0x00)
    s.setx(X['USBCS'], 0x80)
    s.setx(X['EP1OUTCS'], 0x02)
    s.setx(X['USBIRQ'], 0x01)
    s.setx(X['SETUPDAT'], 0x40, 0xA0, 0x00, 0xE6, 0x00, 0x00, 0x01, 0x00)  # CPUCS write
    s.run_to_loop()
    s.run_to_loop()
    s.read('ep0cs', 'xram', X['EP0CS'])
    res, out = s.go()
    if res.get('ep0cs') != [0x00]:
        return [f'pending 0xA0 SETUP at start-up: EP0CS {res.get("ep0cs")} (want 0x00: dropped)']
    return []


def base_session(d, ioa=0x00, iod=0xCB, oea=0x8A, oed=0x7F, ifc=0xA3):
    """A 500/700 takeover state (vendor after `0c 01` unless overridden);
    IOA = 0x00: CONF_DONE (PA0) low, FPGA unconfigured."""
    s = Session(os.path.abspath(f'{d}/fx2fw.ihx'), f'{d}/fx2fw.map')
    img = open(f'{d}/fx2fw.bin', 'rb').read()
    for a in range(0x60, 0x1D0, 16):
        s.setx(a, *img[a:a + 16])
    for k, v in dict(IOA=ioa, IOD=iod, OEA=oea, OED=oed).items():
        s.sets(SFR[k], v)
    s.setx(X['IFCONFIG'], ifc)
    s.setx(X['EP0CS'], 0x00)
    s.setx(X['USBCS'], 0x80)
    s.setx(X['EP1OUTCS'], 0x02)
    s.setx(X['USBIRQ'], 0x00)
    return s


def ep1_on(s, req, key, n=64):
    s.setx(X['EP1OUTBUF'], *req)
    s.setx(X['EP1OUTBC'], len(req))
    s.setx(X['EP1OUTCS'], 0x00)
    s.setx(X['EP1INCS'], 0x00)
    s.run_to_loop()
    s.setx(X['EP1OUTCS'], 0x02)
    s.read(key, 'xram', X['EP1INBUF'], n)


def shadow_cases(d):
    """Re-review 1 (500/700 full): the shadow is unknown until written; an OE
    enable latches the shadow first; PD2 counts as held only when known."""
    fails = []
    # (a) vendor state, PRST# held by the vendor: not "held" for us until written
    s = base_session(d)
    s.run_to_loop()
    ep1_on(s, [0x43, 0x01, 0x01], 'a48', 4)          # 48 MHz: refused, shadow unknown
    ep1_on(s, [0x42, 0x02, 2, 0], 'ahold', 10)       # LINE PRST# low: latch written
    ep1_on(s, [0x43, 0x03, 0x01], 'a48b', 4)         # now ok
    # (b) PRST# floated (OED.2 = 0): the pin reads 0, the vendor latch may be 1
    s2 = base_session(d, oed=0x7B)
    s2.run_to_loop()
    s2.sets(SFR['IOD'], 0xCF)                        # model: the PD2 latch is 1 (pin was pulled low)
    ep1_on(s2, [0x43, 0x01, 0x01], 'b48', 4)         # OE off: refused
    ep1_on(s2, [0x41, 0x02, 1, 3, 0x04, 0x04], 'boe', 10)  # PORT_WRITE OED.2 = 1
    s2.read('b_iod', 'sfr', SFR['IOD'])
    ep1_on(s2, [0x43, 0x03, 0x01], 'b48b', 4)        # shadow (PD2 = 0) driven and known: ok
    res, out = s.go()
    res2, out2 = s2.go()
    def chk(name, got, want):
        if got != want:
            fails.append(f'{name}: got {[hex(x) for x in (got or [])]} want {[hex(x) for x in want]}')
    chk('takeover: 48 MHz refused, PD2 shadow not written by us', res.get('a48'), [0x43, 0x01, 0x04, 0xA3])
    chk('LINE PRST# low ok', (res.get('ahold') or [])[:3], [0x42, 0x02, 0x00])
    chk('48 MHz ok after LINE PRST# low', res.get('a48b'), [0x43, 0x03, 0x00, 0xE3])
    chk('floated PRST#: 48 MHz refused', res2.get('b48'), [0x43, 0x01, 0x04, 0xA3])
    chk('PORT_WRITE OED.2 ok', (res2.get('boe') or [])[:3], [0x41, 0x02, 0x00])
    chk('OE enable latched the shadow first (PD2 = 0 driven, not the stale 1)', res2.get('b_iod'), [0xCB])
    chk('48 MHz ok after the OE enable (PD2 known low)', res2.get('b48b'), [0x43, 0x03, 0x00, 0xE3])
    return fails


def ifc_df_cases(d):
    """Re-review 3 (500/700 full): inherited vendor boot IFCONFIG 0xDF (48 MHz
    select, IFCLK output OFF, before `0c 01`) is not "48 MHz"; FPGA_BEGIN
    without SET_IFCLK is refused (no clock for the image)."""
    fails = []
    s = base_session(d, ifc=0xDF, oed=0x00, iod=0x8B, oea=0x02)
    s.run_to_loop()
    ep1_on(s, [0x42, 0x01, 2, 1], 'rel', 10)          # PRST# release: allowed (no 48 MHz out)
    ep1_on(s, [0x60, 0x02, 4, 0, 0, 0, 0x00, 50, 0], 'begin_keep', 3)
    s.read('begin_keep_ifc', 'xram', X['IFCONFIG'])
    s.read('begin_keep_iod', 'sfr', SFR['IOD'])
    ep1_on(s, [0x43, 0x03, 0x00], 'ifc30_rel', 4)    # 0xDF -> 0xA3 with PRST# released: refused
    ep1_on(s, [0x42, 0x04, 2, 0], 'hold', 10)
    ep1_on(s, [0x43, 0x05, 0x00], 'ifc30', 4)        # with PRST# held: ok
    res, out = s.go()
    def chk(name, got, want):
        if got != want:
            fails.append(f'{name}: got {[hex(x) for x in (got or [])]} want {[hex(x) for x in want]}')
    chk('0xDF: PRST# release allowed', (res.get('rel') or [])[:3], [0x42, 0x01, 0x00])
    chk('0xDF: FPGA_BEGIN without SET_IFCLK -> STATE', res.get('begin_keep'), [0x60, 0x02, 0x07])
    chk('0xDF: IFCONFIG untouched', res.get('begin_keep_ifc'), [0xDF])
    chk('0xDF: nCONFIG untouched (PD6 high)', [(res.get('begin_keep_iod') or [0])[0] & 0x40], [0x40])
    chk('0xDF -> 30 MHz with PRST# released refused', res.get('ifc30_rel'), [0x43, 0x03, 0x04, 0xDF])
    chk('0xDF -> 30 MHz with PRST# held ok', res.get('ifc30'), [0x43, 0x05, 0x00, 0xA3])
    return fails


def deluxe_shadow_case(d):
    """Re-review 2 (Deluxe full): the shadows are the cold-init constants, not
    pin reads: a stale-1 PD2 pin at ports_init must not release PRST# on the
    first alt mode-line write."""
    s = Session(os.path.abspath(f'{d}/fx2fw.ihx'), f'{d}/fx2fw.map')
    img = open(f'{d}/fx2fw.bin', 'rb').read()
    for a in range(0x60, 0x1D0, 16):
        s.setx(a, *img[a:a + 16])
    s.setx(X['USBCS'], 0x80)
    s.setx(X['EP1OUTCS'], 0x02)
    s.setx(X['USBIRQ'], 0x00)
    s.cmds.append(f'break {s.sym["_ports_init"]:#x}')
    s.run_to_loop()                                  # stops at ports_init (after the cold init)
    s.read('cold_iod', 'sfr', SFR['IOD'])
    s.read('cold_ioa', 'sfr', SFR['IOA'])
    s.read('cold_oed', 'sfr', SFR['OED'])
    s.sets(SFR['IOD'], 0xFF)                         # pins still settling: read back as 1
    s.sets(SFR['IOA'], 0xFF)
    s.run_to_loop()                                  # -> main loop (alt 0 mode lines written)
    s.read('iod', 'sfr', SFR['IOD'])
    s.read('ioa_ok', 'sfr', SFR['IOA'])
    res, out = s.go()
    fails = []
    if res.get('cold_iod') != [0x6B] or res.get('cold_ioa') != [0x08] or res.get('cold_oed') != [0xFF]:
        fails.append(f'Deluxe cold init ports: IOD {res.get("cold_iod")} IOA {res.get("cold_ioa")} '
                     f'OED {res.get("cold_oed")} (want 0x6B 0x08 0xFF)')
    # alt 0: PD5 = 1, PD6 = 1, PD4 = 0 from the shadow 0x6B -> 0x6B; PD2 stays 0
    if res.get('iod') != [0x6B]:
        fails.append(f'Deluxe alt-0 mode lines from the shadow: IOD {res.get("iod")} (want 0x6B, PD2 held)')
    return fails


def power_cases(d):
    """1.3 (500/510/700/710 full): PA1 = FPGA / analog power enable (active low).
    From the vendor's cold boot state (PA1 = 1 driven, OEA 0x02, OED 0, IFCONFIG
    0xDF): the takeover leaves PA1 alone, pin-driving ops answer STATE while off,
    pa3_hold only latches PA3; POWER_UP at the register level (breakpoints at
    ports_pwr and delay_ms: resets / nCONFIG / drivers first, then PA1 = 0, then
    the 250 ms settle, then PD0 / PD1); an FPGA load keeps PA1 static; POWER_DOWN
    refused while streaming, then outputs safe before PA1 = 1."""
    fails = []
    s = base_session(d, ioa=0x0B, iod=0x80, oea=0x02, oed=0x00, ifc=0xDF)  # PA0 / PD7 latch 1: s51 reads latch & pin
    s.setx(X['PORTACFG'], 0x80)                      # the vendor's PA7 = FLAGD (TD_Init), inherited
    pwr, dly = s.sym['_ports_pwr'], s.sym['_delay_ms']
    s.run_to_loop()
    s.read('t_ioa', 'sfr', SFR['IOA'])
    s.read('t_oea', 'sfr', SFR['OEA'])
    ep1_on(s, [0xF8, 0x01], 'probe_off', 24)
    ep1_on(s, [0x42, 0x02, 2, 0], 'line_off', 3)
    ep1_on(s, [0x41, 0x03, 1, 1, 0x01, 0x01], 'pw_off', 3)
    ep1_on(s, [0x43, 0x04, 0x00], 'ifclk_off', 3)
    ep1_on(s, [0x60, 0x05, 4, 0, 0, 0, 0x02, 50, 0], 'begin_off', 3)
    s.read('off_iod', 'sfr', SFR['IOD'])
    s.read('off_oed', 'sfr', SFR['OED'])
    s.read('off_ifc', 'xram', X['IFCONFIG'])
    # SET_CONFIGURATION while off: PA3 latched high, not driven; PA1 untouched
    s.setx(X['EP0CS'], 0x00)
    s.setx(X['SETUPDAT'], 0x00, 0x09, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00)
    s.seti(s.sym['_usb_ev'], 0x01)
    s.run_to_loop()
    s.run_to_loop()
    s.read('cfg_ioa', 'sfr', SFR['IOA'])
    s.read('cfg_oea', 'sfr', SFR['OEA'])
    ep1_on(s, [0x48, 0x06, 2], 'status_off', 8)
    ep1_on(s, [0x48, 0x07, 3], 'bad_action', 3)
    # POWER_UP with breakpoints: ports_pwr entry, then delay_ms entry
    s.cmds.append(f'break {pwr:#x}')
    s.cmds.append(f'break {dly:#x}')
    s.setx(X['EP1OUTBUF'], 0x48, 0x08, 1)
    s.setx(X['EP1OUTBC'], 3)
    s.setx(X['EP1OUTCS'], 0x00)
    s.setx(X['EP1INCS'], 0x00)
    s.run_to_loop()                                  # at ports_pwr(0)
    s.setx(X['EP1OUTCS'], 0x02)
    for k in ('IOA', 'IOD', 'OEA', 'OED'):
        s.read(f'up1_{k}', 'sfr', SFR[k])
    s.read('up1_ifc', 'xram', X['IFCONFIG'])
    s.run_to_loop()                                  # at delay_ms(POWER_SETTLE_MS)
    for k in ('IOA', 'IOD', 'OEA'):
        s.read(f'up2_{k}', 'sfr', SFR[k])
    s.read('up2_ms', 'sfr', 0x82, 2)                 # DPL / DPH = the argument
    s.cmds.append(f'clear {pwr:#x}')
    s.cmds.append(f'clear {dly:#x}')
    s.run_to_loop()                                  # reply sent, back in the main loop
    s.read('up', 'xram', X['EP1INBUF'], 8)
    for k in ('IOA', 'IOD', 'OEA', 'OED'):
        s.read(f'up3_{k}', 'sfr', SFR[k])
    s.read('up3_pacfg', 'xram', X['PORTACFG'])
    ep1_on(s, [0xF8, 0x09], 'probe_on', 24)
    ep1_on(s, [0x48, 0x0A, 1], 'up_again', 8)        # already on: nothing changes
    # an FPGA load at 30 MHz (PRST# held by POWER_UP): PA1 stays 0 throughout
    s.cmds.append('set hw port[0] 0xff')
    ep1_on(s, [0x60, 0x0B, 4, 0, 0, 0, 0x02, 50, 0], 'begin', 5)
    s.read('ld1_ioa', 'sfr', SFR['IOA'])
    s.read('ld1_iod', 'sfr', SFR['IOD'])
    s.read('ld_ifc', 'xram', X['IFCONFIG'])
    ep1_on(s, [0x61, 0x0C, 0xA5, 0x5A, 0xFF, 0x00], 'data', 7)
    s.read('ld2_ioa', 'sfr', SFR['IOA'])
    s.read('ld2_iod', 'sfr', SFR['IOD'])
    ep1_on(s, [0x62, 0x0D, 0x10, 0x00], 'end', 15)
    s.read('ld3_ioa', 'sfr', SFR['IOA'])
    # streaming alt: POWER_DOWN refused
    s.setx(X['EP0CS'], 0x00)
    s.setx(X['SETUPDAT'], 0x01, 0x0B, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00)
    s.seti(s.sym['_usb_ev'], 0x01)
    s.run_to_loop()
    s.run_to_loop()
    ep1_on(s, [0x48, 0x0E, 0], 'down_alt3', 8)
    s.read('alt3_ioa', 'sfr', SFR['IOA'])
    s.setx(X['EP0CS'], 0x00)
    s.setx(X['SETUPDAT'], 0x01, 0x0B, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00)
    s.seti(s.sym['_usb_ev'], 0x01)
    s.run_to_loop()
    s.run_to_loop()
    # POWER_DOWN: at ports_pwr(1) the outputs are already safe
    s.cmds.append(f'break {pwr:#x}')
    s.setx(X['EP1OUTBUF'], 0x48, 0x0F, 0)
    s.setx(X['EP1OUTBC'], 3)
    s.setx(X['EP1OUTCS'], 0x00)
    s.setx(X['EP1INCS'], 0x00)
    s.run_to_loop()
    s.setx(X['EP1OUTCS'], 0x02)
    for k in ('IOA', 'IOD', 'OEA', 'OED'):
        s.read(f'dn1_{k}', 'sfr', SFR[k])
    s.read('dn1_ifc', 'xram', X['IFCONFIG'])
    s.cmds.append(f'clear {pwr:#x}')
    s.run_to_loop()
    s.read('down', 'xram', X['EP1INBUF'], 8)
    s.read('dn2_ioa', 'sfr', SFR['IOA'])
    s.read('dn2_oea', 'sfr', SFR['OEA'])
    s.read('dn2_pacfg', 'xram', X['PORTACFG'])
    ep1_on(s, [0x60, 0x10, 4, 0, 0, 0, 0x02, 50, 0], 'begin_down', 3)
    ep1_on(s, [0x46, 0x11, 3, 0, 0], 'led_gone', 3)
    res, out = s.go()

    def chk(name, got, want):
        if got != want:
            fails.append(f'POWER {name}: got {[hex(x) for x in (got or [])]} want {[hex(x) for x in want]}')

    def r1(k):
        return (res.get(k) or [None])[0]
    chk('takeover leaves PA1 / OEA (off)', [r1('t_ioa'), r1('t_oea')], [0x0B, 0x02])
    chk('probe: power off, FEAT_POWER', [(res.get('probe_off') or [0] * 24)[23],
                                         (res.get('probe_off') or [0] * 24)[17] & 0x40], [0x00, 0x40])
    chk('LINE while off -> STATE', res.get('line_off'), [0x42, 0x02, 0x07])
    chk('PORT_WRITE while off -> STATE', res.get('pw_off'), [0x41, 0x03, 0x07])
    chk('IFCLK while off -> STATE', res.get('ifclk_off'), [0x43, 0x04, 0x07])
    chk('FPGA_BEGIN while off -> STATE', res.get('begin_off'), [0x60, 0x05, 0x07])
    chk('nothing driven while off', [r1('off_iod'), r1('off_oed'), r1('off_ifc')], [0x80, 0x00, 0xDF])
    chk('SET_CONFIGURATION while off: PA3 latched, PA1 kept', [r1('cfg_ioa')], [0x0B])
    chk('SET_CONFIGURATION while off: PA3 not driven', [r1('cfg_oea')], [0x02])
    chk('STATUS while off', res.get('status_off'), [0x48, 0x06, 0x00, 0x00, 0x0B, 0x02, 0xC0, 0x00])
    chk('bad action', res.get('bad_action'), [0x48, 0x07, 0x03])
    # before PA1 = 0: PD0-PD6 latched low (nCONFIG low, PRST# held), PA3 driven high, OED 0x7F, IFCONFIG untouched
    chk('UP step 1-3 before the power', [r1('up1_IOA'), r1('up1_IOD'), r1('up1_OEA'), r1('up1_OED'), r1('up1_ifc')],
        [0x0B, 0x80, 0x0A, 0x7F, 0xDF])
    chk('UP step 4: PA1 = 0 before the settle delay', [r1('up2_IOA'), r1('up2_IOD'), r1('up2_OEA')],
        [0x09, 0x80, 0x0A])
    chk('UP step 5: delay_ms(250)', res.get('up2_ms'), [0xFA, 0x00])
    chk('UP step 6: PD0 / PD1 released after the delay, nCONFIG still low',
        [r1('up3_IOA'), r1('up3_IOD'), r1('up3_OEA'), r1('up3_OED')], [0x09, 0x83, 0x0A, 0x7F])
    # PA7 (vendor OEA 0x8A after `0c 01`, ours 0x0A): with PORTACFG.7 = 1 the pin is FLAGD and
    # writes to IOA.7 / OEA.7 have no effect on it (TRM 13.4, Fig. 13-3b), so the vendor's OEA.7
    # is a dead bit; ours stays 0 so PA7 is an input, not a driver into the FW3226 INTA# net, if
    # PORTACFG.7 is ever cleared. PORTACFG itself is never written on this board (static_check).
    chk('UP: PA7 stays FLAGD (PORTACFG 80 untouched), OEA.7 off', [r1('up3_pacfg'), (r1('up3_OEA') or 0) & 0x80],
        [0x80, 0x00])
    chk('DOWN: PORTACFG untouched, OEA.7 off', [r1('dn2_pacfg'), (r1('dn2_oea') or 0) & 0x80], [0x80, 0x00])
    chk('UP reply', res.get('up'), [0x48, 0x08, 0x00, 0x01, 0x09, 0x0A, 0x83, 0x7F])
    chk('probe: power on', [(res.get('probe_on') or [0] * 24)[23]], [0x01])
    chk('UP again: no change', res.get('up_again'), [0x48, 0x0A, 0x00, 0x01, 0x09, 0x0A, 0x83, 0x7F])
    chk('FPGA_BEGIN after UP (30 MHz, nSTATUS high)', (res.get('begin') or [])[:4], [0x60, 0x0B, 0x00, 0x01])
    chk('FPGA_BEGIN switched IFCLK', res.get('ld_ifc'), [0xA3])
    chk('load: nCONFIG high, DCLK low', [(r1('ld1_iod') or 0) & 0x50, (r1('ld2_iod') or 0) & 0x50], [0x40, 0x40])
    chk('load: PA1 static (0) through BEGIN / DATA / END', [(r1(k) or 0xFF) & 0x02 for k in
                                                         ('ld1_ioa', 'ld2_ioa', 'ld3_ioa')], [0, 0, 0])
    chk('FPGA_END ok', (res.get('end') or [])[:3], [0x62, 0x0D, 0x00])
    chk('POWER_DOWN in alt 3 -> STATE, nothing changed', (res.get('down_alt3') or [])[:4] + [r1('alt3_ioa') & 0x02],
        [0x48, 0x0E, 0x07, 0x01, 0x00])
    # before PA1 = 1: PD0-PD6 low (PRST# held, nCONFIG low), PA3 latch high and undriven, OED 0, IFCLK off
    chk('DOWN before the power off', [r1('dn1_IOA') & 0x0A, r1('dn1_IOD') & 0x7F, r1('dn1_OEA'), r1('dn1_OED'),
                                      r1('dn1_ifc')], [0x08, 0x00, 0x02, 0x00, 0xDF])
    chk('DOWN: PA1 = 1, still driven', [r1('dn2_ioa') & 0x02, r1('dn2_oea')], [0x02, 0x02])
    chk('DOWN reply: off', (res.get('down') or [])[:4], [0x48, 0x0F, 0x00, 0x00])
    chk('FPGA_BEGIN after DOWN -> STATE', res.get('begin_down'), [0x60, 0x10, 0x07])
    chk('LED op gone (1.3)', res.get('led_gone'), [0x46, 0x11, 0x01])
    return fails


def pa1_keep_cases(d):
    """PA1 keeps its inherited level through every generic IOA / OEA write:
    LINE fpga-blk, PORT_WRITE (IOA, OEA), pa3_hold (SET_CONFIGURATION, bus
    reset), with the board inherited powered (PA1 = 0) and with PA1 = 1 but
    undriven (state UNKNOWN: the shadow bit is the pin read, kept as is)."""
    fails = []
    for name, ioa, oea in (('on', 0x01, 0x8A), ('unknown', 0x03, 0x88)):
        s = base_session(d, ioa=ioa, oea=oea)
        s.run_to_loop()
        ep1_on(s, [0x42, 0x01, 4, 1], 'blk_hi', 10)
        s.read('a1', 'sfr', SFR['IOA'])
        ep1_on(s, [0x42, 0x02, 4, 0], 'blk_lo', 10)
        s.read('a2', 'sfr', SFR['IOA'])
        ep1_on(s, [0x41, 0x03, 2, 0, 0x08, 0xFF, 2, 0x08, 0xFF], 'pw', 10)
        s.read('a3', 'sfr', SFR['IOA'])
        s.read('o3', 'sfr', SFR['OEA'])
        ep1_on(s, [0x41, 0x04, 1, 0, 0x02, 0x00], 'pw_pa1', 3)  # PA1 itself: refused
        s.setx(X['EP0CS'], 0x00)
        s.setx(X['SETUPDAT'], 0x00, 0x09, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00)
        s.seti(s.sym['_usb_ev'], 0x01)
        s.run_to_loop()
        s.run_to_loop()
        s.read('a4', 'sfr', SFR['IOA'])
        s.seti(s.sym['_usb_ev'], 0x02)
        s.run_to_loop()
        s.run_to_loop()
        s.read('a5', 'sfr', SFR['IOA'])
        s.read('o5', 'sfr', SFR['OEA'])
        res, out = s.go()
        pa1 = ioa & 0x02
        got = [(res.get(k) or [0xFF])[0] & 0x02 for k in ('a1', 'a2', 'a3', 'a4', 'a5')]
        if got != [pa1] * 5:
            fails.append(f'PA1 keep ({name}): PA1 after LINE/LINE/PORT_WRITE/SET_CONFIG/bus reset {got}, want {pa1}')
        oe = [(res.get(k) or [0xFF])[0] & 0x02 for k in ('o3', 'o5')]
        if oe != [oea & 0x02] * 2:
            fails.append(f'PA1 keep ({name}): OEA.1 {oe}, want {oea & 0x02}')
        want_line = 0x00 if name == 'on' else 0x07        # unknown power: pin-driving ops refused
        if (res.get('blk_hi') or [0, 0, 0xFF])[2] != want_line:
            fails.append(f'PA1 keep ({name}): LINE status {res.get("blk_hi")}')
        if res.get('pw_pa1') != [0x41, 0x04, 0x04 if name == 'on' else 0x07]:
            fails.append(f'PA1 keep ({name}): PORT_WRITE of PA1: {res.get("pw_pa1")}')
    return fails


def pa3_cases(d, board):
    """Owner 2026-12-18 (full): PA3 (FPGA I2C-block reset) goes high, driven, on
    a USB bus reset and on SET_CONFIGURATION; never at the takeover and never
    on SET_INTERFACE."""
    fails = []
    if board == 0:
        # vendor boot state (before its `0c 01`): PA3 latch 0 and OEA.3 off
        s = base_session(d, ioa=0x00, oea=0x02)
    else:
        s = Session(os.path.abspath(f'{d}/fx2fw.ihx'), f'{d}/fx2fw.map')
        img = open(f'{d}/fx2fw.bin', 'rb').read()
        for a in range(0x60, 0x1D0, 16):
            s.setx(a, *img[a:a + 16])
        s.setx(X['USBCS'], 0x80)
        s.setx(X['EP1OUTCS'], 0x02)
        s.setx(X['USBIRQ'], 0x00)
    s.run_to_loop()
    s.read('start_ioa', 'sfr', SFR['IOA'])
    s.read('start_oea', 'sfr', SFR['OEA'])

    def setup(pkt):
        s.setx(X['EP0CS'], 0x00)
        s.setx(X['SETUPDAT'], *pkt)
        s.seti(s.sym['_usb_ev'], 0x01)
        s.run_to_loop()
        s.run_to_loop()

    if board == 1:
        ep1_on(s, [0x42, 0x20, 4, 0], 'low0', 10)   # Deluxe cold init holds PA3: lower it first
        setup([0x00, 0x09, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00])  # configured (raises again)
        ep1_on(s, [0x42, 0x21, 4, 0], 'low1', 10)
    else:
        setup([0x00, 0x09, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00])
        ep1_on(s, [0x42, 0x21, 4, 0], 'low1', 10)
    setup([0x01, 0x0B, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00])      # SET_INTERFACE 3
    s.read('alt_ioa', 'sfr', SFR['IOA'])
    setup([0x01, 0x0B, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00])      # SET_INTERFACE 0
    s.read('alt0_ioa', 'sfr', SFR['IOA'])
    setup([0x00, 0x09, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00])      # SET_CONFIGURATION
    s.read('cfg_ioa', 'sfr', SFR['IOA'])
    s.read('cfg_oea', 'sfr', SFR['OEA'])
    ep1_on(s, [0x42, 0x22, 4, 0], 'low2', 10)
    s.read('low_ioa', 'sfr', SFR['IOA'])
    s.seti(s.sym['_usb_ev'], 0x02)                               # USB bus reset
    s.run_to_loop()
    s.run_to_loop()
    s.read('ures_ioa', 'sfr', SFR['IOA'])
    s.read('ures_oea', 'sfr', SFR['OEA'])
    res, out = s.go()

    def bit(key):
        v = res.get(key)
        return (v[0] >> 3) & 1 if v else -1
    want = [0] if board == 0 else [1]                            # Deluxe: its cold init drives PA3 high
    if [bit('start_ioa')] != want:
        fails.append(f'PA3 at start-up: {bit("start_ioa")} (takeover must not move it; Deluxe cold init: 1)')
    if board == 0 and bit('start_oea') != 0:
        fails.append('OEA.3 changed at the takeover')
    if bit('alt_ioa') != 0 or bit('alt0_ioa') != 0:
        fails.append(f'PA3 moved on SET_INTERFACE: {bit("alt_ioa")} {bit("alt0_ioa")}')
    if bit('cfg_ioa') != 1 or bit('cfg_oea') != 1:
        fails.append(f'PA3 not driven high on SET_CONFIGURATION: IOA.3 {bit("cfg_ioa")} OEA.3 {bit("cfg_oea")}')
    if bit('low_ioa') != 0:
        fails.append('LINE fpga-blk low did not lower PA3')
    if bit('ures_ioa') != 1 or bit('ures_oea') != 1:
        fails.append(f'PA3 not driven high on a bus reset: IOA.3 {bit("ures_ioa")} OEA.3 {bit("ures_oea")}')
    return fails


def audio_cases(d):
    """AUDIO op and the bus read (audio.c), 500/700 full. The autopointers and the FPGA are not modelled:
    XAUTODAT2 keeps the last byte written, SLRD is the GPIFREADYSTAT byte the test sets."""
    fails = []
    def chk(name, got, want):
        if got != want:
            fails.append(f'audio: {name}: got {[hex(x) for x in (got or [])]} want {[hex(x) for x in want]}')
    RDY, AP2, PORTB = 0xE6F4, 0xE67C, 0x90
    s = base_session(d)
    img = open(f'{d}/fx2fw.bin', 'rb').read()
    t64 = img.index(b'\x75\x92\xe6\x79\x7c\x90\xe6\xf4')    # take64: MPAGE, r1, dptr = GPIFREADYSTAT
    wait = img.index(b'\xe0\x30\xe0', t64)               # movx a,@dptr; jnb acc.0
    s.setx(X['PORTACFG'], 0x80)
    s.run_to_loop()
    s.read('oea0', 'sfr', SFR['OEA'])
    ep1_on(s, [0x70, 1, 1], 'alt0', 3)                    # alt 0: refused
    s.read('alt0_cfg', 'xram', X['PORTACFG'])
    s.seti(s.sym['_usb_alt'], 3)
    ep1_on(s, [0x70, 2, 3], 'badarg', 3)
    ep1_on(s, [0x70, 3, 1], 'on', 6)
    s.read('on_cfg', 'xram', X['PORTACFG'])
    s.read('on_oea', 'sfr', SFR['OEA'])
    s.read('on_ioa', 'sfr', SFR['IOA'])
    # a packet waits but the FPGA never grants the bus: bounded, nothing taken
    s.setx(RDY, 1)
    s.setx(X['EP1INBC'], 0)
    s.run_to_loop()
    s.read('to_ioa', 'sfr', SFR['IOA'])
    s.read('to_ie', 'sfr', 0xA8)
    s.read('to_bc', 'xram', X['EP1INBC'])
    # granted: request high and interrupts off while waiting, then PA7 low, 64 bytes, EP1 IN armed
    s.sets(PORTB, 0x71)
    s.setx(AP2, 0)
    s.setx(0x2300, 0x71)
    s.cmds.append(f'break {wait:#x}')
    s.run_to_loop()
    s.read('gr_ioa', 'sfr', SFR['IOA'])
    s.read('gr_ie', 'sfr', 0xA8)
    s.cmds.append(f'clear {wait:#x}')
    s.setx(RDY, 0)
    s.run_to_loop()
    s.read('tk_ioa', 'sfr', SFR['IOA'])
    s.read('tk_ie', 'sfr', 0xA8)
    s.read('tk_bc', 'xram', X['EP1INBC'])
    s.read('tk_ap1', 'sfr', 0x9A, 2)
    s.read('tk_ap2', 'sfr', 0x9D, 2)
    ep1_on(s, [0x70, 4, 2], 'st', 6)                      # status: ring empty again, high-water 1
    ep1_on(s, [0x70, 5, 0], 'off', 6)
    s.read('off_cfg', 'xram', X['PORTACFG'])
    s.read('off_oea', 'sfr', SFR['OEA'])
    res, out = s.go()
    chk('ON in alt 0: STATE', res.get('alt0'), [0x70, 1, 0x07])
    chk('... PA7 stays FLAGD', res.get('alt0_cfg'), [0x80])
    chk('bad arg', res.get('badarg'), [0x70, 2, 0x03])
    chk('ON', res.get('on'), [0x70, 3, 0, 1, 0, 0])
    chk('ON: PA7 is a port', res.get('on_cfg'), [0x00])
    chk('ON: PA7 driven', [(res.get('on_oea') or [0])[0] & 0x80], [0x80])
    chk('ON: PA7 low, PA1 kept', [(res.get('on_ioa') or [0xff])[0] & 0x82], [0x00])
    chk('no grant: PA7 low again', [(res.get('to_ioa') or [0xff])[0] & 0x82], [0x00])
    chk('no grant: interrupts on', [(res.get('to_ie') or [0])[0] & 0x80], [0x80])
    chk('no grant: nothing sent', res.get('to_bc'), [0])
    chk('request: PA7 high, PA1 kept', [(res.get('gr_ioa') or [0])[0] & 0x82], [0x80])
    chk('request: interrupts off', [(res.get('gr_ie') or [0xff])[0] & 0x80], [0x00])
    chk('taken: PA7 low', [(res.get('tk_ioa') or [0xff])[0] & 0x82], [0x00])
    chk('taken: interrupts on', [(res.get('tk_ie') or [0])[0] & 0x80], [0x80])
    chk('ring to EP1 IN: 64 bytes', res.get('tk_bc'), [64])
    chk('... from the first slot', res.get('tk_ap1'), [0x23, 0x00])
    chk('... to EP1INBUF', res.get('tk_ap2'), [0xE7, 0xC0])
    chk('STATUS: empty, high-water 1', res.get('st'), [0x70, 4, 0, 1, 0, 1])
    chk('OFF', (res.get('off') or [])[:4], [0x70, 5, 0, 0])
    chk('OFF: FLAGD again', res.get('off_cfg'), [0x80])
    chk('OFF: PA7 not driven', [(res.get('off_oea') or [0xff])[0] & 0x80], [0x00])
    return fails


def main():
    d, board, variant = sys.argv[1], int(sys.argv[2]), sys.argv[3]
    full = variant == 'full'
    s = Session(os.path.abspath(f'{d}/fx2fw.ihx'), f'{d}/fx2fw.map')
    fails = []

    def expect(name, got, want):
        if got != want:
            fails.append(f'{name}: got {[hex(x) for x in got]} want {[hex(x) for x in want]}')

    def read_ports(key):
        for nm, ad in SFR.items():
            s.read(key + '.' + nm, 'sfr', ad)

    # ---- state the vendor firmware leaves behind (after its `0c 01`) ----
    # PD6 (nCONFIG) high = FPGA configured, PD0/1/3 released, PD2 (PRST#) held;
    # the inputs read high: PD7 = nSTATUS, PA0 = CONF_DONE (the simulator reads latch & pin)
    inherited = dict(IOA=0x01, IOD=0xCB, OEA=0x8A, OED=0x7F)
    for k, v in inherited.items():
        s.sets(SFR[k], v)
    img = open(f'{d}/fx2fw.bin', 'rb').read()
    for a in range(0x60, 0x1D0, 16):
        s.setx(a, *img[a:a + 16])
    s.setx(X['IFCONFIG'], 0xA3)
    s.setx(X['FIFOPINPOLAR'], 0x00)              # cold-start reset value (all active-low)
    s.setx(X['I2DAT'], 0x00)
    s.setx(X['I2CTL'], 0x00)                     # 100 kHz (Deluxe vendor; 500/700 start-up write must set 01)
    s.setx(X['EP0CS'], 0x00)
    s.setx(X['USBCS'], 0x80)                     # high speed
    s.setx(X['INTSETUP'], 0x09)                  # vendor autovectoring, must be cleared
    s.setx(X['EP1OUTCS'], 0x02)                  # EP1 OUT armed, no packet
    s.setx(X['USBIRQ'], 0x01)                    # a SETUP pending across the CPU reset
    s.setx(X['SETUPDAT'], 0x80, 0x06, 0x00, 0x01, 0x00, 0x00, 0x12, 0x00)  # GET_DESCRIPTOR device
    s.run_to_loop()   # start-up -> first ep1_poll (usb_poll ran once before it)
    read_ports('ports0')
    s.read('sudptr', 'xram', X['SUDPTRH'], 2)
    s.read('intsetup', 'xram', X['INTSETUP'])
    s.read('ifc0', 'xram', X['IFCONFIG'])
    s.read('i2ctl0', 'xram', X['I2CTL'])
    s.read('ep2cfg0', 'xram', X['EP2CFG'], 4)
    s.read('desc_type', 'xram', 0x007D)
    s.read('desc_type_fs', 'xram', 0x0121)
    s.read('usbirq0', 'xram', X['USBIRQ'])
    s.read('polar0', 'xram', X['FIFOPINPOLAR'])

    # ---- EP1 PROBE ----
    def ep1(req, key, n=64):
        s.setx(X['EP1OUTBUF'], *req)
        s.setx(X['EP1OUTBC'], len(req))
        s.setx(X['EP1OUTCS'], 0x00)
        s.setx(X['EP1INCS'], 0x00)
        s.run_to_loop()
        s.setx(X['EP1OUTCS'], 0x02)  # back to "armed, empty" so it is not re-processed
        s.read(key, 'xram', X['EP1INBUF'], n)
        s.read(key + '_len', 'xram', X['EP1INBC'])

    ep1([0xF8, 0x33], 'probe', 24)
    ep1([0x47, 0x34, 1, 2, 3], 'echo', 6)
    ep1([0x01, 0x35, 0x4A, 1, 2], 'vendorop', 3)
    ep1([0x45, 0x36], 'info', 35)
    ep1([0x40, 0x37], 'portread', 10)
    ep1([0x50, 0x38, 0xA2, 0x00, 0x00, 0x55], 'i2c_eeprom', 4)
    s.read('i2dat', 'xram', X['I2DAT'])
    ep1([0x51, 0x39, 0xA3, 0x08], 'i2c_eeprom_rd', 3)
    ep1([0x41, 0x3A, 1, 1, 0x40, 0x00], 'pw_pd6', 3)
    read_ports('ports_pd6')
    if board == 0 and full:
        # S1: the PD6 pin reads low (misread / loaded pin); a whole-byte IOD
        # write must latch from the shadow (0xCB) with PD6 forced to 1
        s.sets(SFR['IOD'], 0x8B)
    ep1([0x41, 0x3B, 1, 1, 0x04, 0x04], 'pw_pd2', 10)
    ep1([0x42, 0x3C, 2, 0], 'line_prst0', 10)
    ep1([0x99, 0x3D], 'unknown', 3)
    ep1([0x46, 0x3D, 3, 0, 0], 'led_gone', 3)       # 1.3: the LED op is gone
    ep1([0x48, 0x3D, 2], 'power_status', 8)
    ep1([0x60], 'short', 3)

    # ---- SET_INTERFACE alt 3, then alt 1 (refused), then GET_INTERFACE ----
    def setup(pkt):
        s.setx(X['EP0CS'], 0x00)
        s.setx(X['SETUPDAT'], *pkt)
        s.seti(s.sym['_usb_ev'], 0x01)
        s.run_to_loop()   # one loop pass: usb_poll handles it, then ep1_poll stops us
        s.run_to_loop()
    setup([0x00, 0x09, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00])  # SET_CONFIGURATION(1)
    s.read('setcfg_ep0cs', 'xram', X['EP0CS'])
    setup([0x01, 0x0B, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00])
    s.read('alt3_cfg', 'xram', X['EP2CFG'], 4)
    s.read('alt3_fifocfg', 'xram', X['EP2FIFOCFG'], 3)
    s.read('alt3_flags', 'xram', X['PINFLAGSAB'], 2)
    s.read('alt3_polar', 'xram', X['FIFOPINPOLAR'])
    s.read('alt3_inlen', 'xram', X['EP2AUTOINLENH'], 2)
    s.read('alt3_ifc', 'xram', X['IFCONFIG'])
    s.read('alt3_ep0cs', 'xram', X['EP0CS'])
    read_ports('ports_alt3')
    setup([0x01, 0x0B, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00])
    s.read('alt2_ifc', 'xram', X['IFCONFIG'])
    setup([0x01, 0x0B, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00])
    s.read('alt0_ifc', 'xram', X['IFCONFIG'])
    s.read('alt0_polar', 'xram', X['FIFOPINPOLAR'])
    setup([0x00, 0x09, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00])  # SET_CONFIGURATION again (alt 0)
    s.read('cfg_ifc', 'xram', X['IFCONFIG'])
    setup([0x01, 0x0B, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00])
    setup([0x01, 0x0B, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00])
    s.read('alt1_ep0cs', 'xram', X['EP0CS'])
    setup([0x81, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00])
    s.read('getif', 'xram', X['EP0BUF'])
    setup([0x80, 0x06, 0x03, 0x03, 0x09, 0x04, 0xFF, 0x00])  # string 3: absent -> STALL
    s.read('str3_ep0cs', 'xram', X['EP0CS'])
    setup([0xC0, 0x80, 0x00, 0x00, 0x00, 0x00, 0x14, 0x00])  # vendor request -> STALL
    s.read('vendor_ep0cs', 'xram', X['EP0CS'])
    setup([0x80, 0x06, 0x02, 0x03, 0x09, 0x04, 0xFF, 0x00])  # string 2
    s.read('str2', 'xram', X['SUDPTRH'], 2)
    setup([0x80, 0x06, 0x00, 0x02, 0x00, 0x00, 0xFF, 0x00])  # config at HS
    s.read('cfg', 'xram', X['SUDPTRH'], 2)
    setup([0x80, 0x06, 0x00, 0x07, 0x00, 0x00, 0xFF, 0x00])  # other speed at HS
    s.read('oth', 'xram', X['SUDPTRH'], 2)

    # ---- B1 + PRST# interlock (owner 2026-12-18). The FPGA is configured at
    # takeover (PA0 = CONF_DONE reads high on the 500/700): IFCLK refused.
    ep1([0x43, 0x44, 0x00], 'ifclk_live', 4)
    s.read('ifc_live', 'xram', X['IFCONFIG'])
    # inputs change through s51's outside pins (port = latch AND pins), not the latch
    s.cmds.append('set hw port[0] 0xfe')         # CONF_DONE (PA0) low: FPGA unconfigured
    ep1([0x43, 0x45, 0x04], 'ifclk_bad', 3)
    ep1([0x42, 0x46, 2, 1], 'il_rel30', 10)      # PRST# release at 30 MHz: ok
    ep1([0x43, 0x56, 0x02], 'il_inv_rel', 4)     # re-review 3: ANY IFCONFIG change needs PRST# held
    ep1([0x41, 0x57, 105] + [0] * 59, 'pw_wrap', 3)  # nit: n = 105 -> 3 + 3n = 318 = 62 (mod 256)
    ep1([0x43, 0x47, 0x01], 'il_48rel', 4)       # 48 MHz with PRST# released: refused
    s.read('ifc_48rel', 'xram', X['IFCONFIG'])
    ep1([0x42, 0x48, 2, 0], 'il_hold', 10)       # hold PRST#
    ep1([0x43, 0x49, 0x01], 'il_48', 4)          # 48 MHz with PRST# held: ok
    ep1([0x42, 0x4A, 2, 1], 'il_rel48', 10)      # LINE release at 48 MHz: refused
    ep1([0x41, 0x4B, 1, 1, 0x04, 0x04], 'il_pw48', 3)   # PORT_WRITE PD2 = 1 at 48: refused
    ep1([0x41, 0x4C, 2, 1, 0x01, 0x01, 1, 0x04, 0x04], 'il_pw48b', 3)  # all-or-nothing
    s.read('il_iod48', 'sfr', SFR['IOD'])
    ep1([0x41, 0x4D, 1, 1, 0x01, 0x00], 'il_pw48ok', 10)  # other IOD bits at 48: ok
    setup([0x01, 0x0B, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00])  # alt change at 48 MHz
    s.read('alt0_ifc48', 'xram', X['IFCONFIG'])
    ep1([0x43, 0x4E, 0x00], 'ifclk30', 4)        # back to 30 MHz
    ep1([0x42, 0x4F, 2, 1], 'il_rel30b', 10)     # release at 30 MHz: ok again
    s.read('il_iod30', 'sfr', SFR['IOD'])
    ep1([0x42, 0x50, 2, 0], 'il_hold2', 10)
    ep1([0x41, 0x51, 1, 1, 0x01, 0x01], 'il_pd0', 10)  # PD0 back high

    if full:
        # S5: FPGA_BEGIN in alt 3 -> STATE, nothing touched
        setup([0x01, 0x0B, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00])
        ep1([0x60, 0x3E, 4, 0, 0, 0, 0, 50, 0], 'fpga_alt3', 3)
        setup([0x01, 0x0B, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00])
        ep1([0x60, 0x3F, 4, 0, 0, 0, 0x04, 50, 0], 'fpga_badflags', 3)  # selector without SET_IFCLK
        ep1([0x42, 0x52, 2, 1], 'fb_rel', 10)                         # PRST# released ...
        ep1([0x60, 0x53, 4, 0, 0, 0, 0x06, 50, 0], 'fpga_48rel', 3)    # ... 48 MHz load refused
        s.read('fpga_48rel_ifc', 'xram', X['IFCONFIG'])
        read_ports('ports_48rel')
        ep1([0x42, 0x54, 2, 0], 'fb_hold', 10)
        s.cmds.append('set hw port[0] 0xff')     # CONF_DONE reads high again (end of load)
        # FPGA_STAMP (1.4, 500/700 build): set with CONF_DONE high, read back; FPGA_BEGIN clears it
        ep1([0x65, 0x70] + list(range(0x40, 0x50)), 'stamp_set', 20)
        ep1([0x65, 0x71], 'stamp_rd', 20)
        ep1([0x65, 0x72, 1, 2, 3], 'stamp_badlen', 20)
        # FPGA load over EP1 at 48 MHz (switched while nCONFIG is low); nSTATUS
        # reads high in the simulator (pins float high)
        ep1([0x60, 0x40, 4, 0, 0, 0, 0x06, 50, 0], 'fpga_begin', 5)
        s.read('fpga_begin_ifc', 'xram', X['IFCONFIG'])
        read_ports('ports_fpga')
        ep1([0x65, 0x73], 'stamp_after_begin', 20)
        ep1([0x61, 0x41, 0xA5, 0x5A, 0xFF, 0x00], 'fpga_data', 7)
        ep1([0x61, 0x42, 0x01], 'fpga_over', 3)
        ep1([0x62, 0x43, 0x10, 0x00], 'fpga_end', 15)
        ep1([0x43, 0x55, 0x00], 'ifclk_after', 4)   # configured again: refused (500/700)

        # ---- I2C engine faults (I2CS is plain memory in the model: preset it) ----
        # fw 0.7: the Deluxe starts at 400 kHz too and its EEPROM read has no 100 kHz switch
        # (I2C_EE_100K 0): I2C_SPEED 400 kHz answers 01 and every case below stays at 01
        if board == 1:
            ep1([0x52, 0x5F, 1], 'i2c_speed400', 4)
        def i2c_case(key, i2cs, req, n=4):
            s.setx(X['I2CS'], i2cs)
            s.setx(X['I2DAT'], 0x00)
            ep1(req, key, n)
            s.read(key + '_i2cs', 'xram', X['I2CS'])
            s.read(key + '_i2dat', 'xram', X['I2DAT'])
            s.read(key + '_i2ctl', 'xram', X['I2CTL'])
        # S2: BERR during the address byte -> BUS, no STOP set
        i2c_case('i2c_berr', 0x05, [0x50, 0x60, 0x4A, 0x11])
        # S2: STOP still pending from an old bus error: recovery attempt, not a lock-out
        i2c_case('i2c_stuck', 0x45, [0x50, 0x61, 0x4A, 0x11])
        # S4: START still set after the address byte: the data byte must not go out
        i2c_case('i2c_start', 0x03, [0x50, 0x62, 0x4A, 0x99])
        # ID EEPROM read (Deluxe only): 0xA0 read with exactly one sub-address byte passes the
        # policy (the address byte reaches I2DAT; the model keeps START set, so it ends BUS
        # before the sub-address goes out); every other EEPROM form is refused on both boards
        i2c_case('ee_rd1', 0x03, [0x51, 0x63, 0xA0, 0x0C, 0x74], 3)
        i2c_case('ee_rd1_a1', 0x03, [0x51, 0x64, 0xA1, 0x08, 0x78], 3)
        i2c_case('ee_rd0', 0x03, [0x51, 0x65, 0xA0, 0x08], 3)
        i2c_case('ee_rd2', 0x03, [0x51, 0x66, 0xA0, 0x08, 0x00, 0x74], 3)
        i2c_case('ee_rd_a2', 0x03, [0x51, 0x67, 0xA2, 0x08, 0x74], 3)
        i2c_case('ee_wr', 0x03, [0x50, 0x68, 0xA0, 0x74, 0x55], 3)

    res, out = s.go()
    if not res.get('ports0.IOD'):
        print(out[-3000:])
        print('sim_test: no results (simulation did not reach the main loop?)')
        return 1

    def sfr(key, name):
        return res[key + '.' + name][0]

    # start-up
    if board == 0:
        for k, v in inherited.items():
            expect(f'start-up keeps {k}', [sfr('ports0', k)], [v])
        # full: 48 MHz from the start (IFCLK_DEFAULT = 1); minimal: never written
        # B1: inherited, never written at start-up (both variants)
        expect('IFCONFIG at start', res['ifc0'], [0xA3])
        expect('USBIRQ: only the bits read are cleared', res['usbirq0'], [0x01])
    expect('INTSETUP cleared', res['intsetup'], [0x00])
    # dv review: SLOE active-high in alt 0 too (FX2 never drives FD while SLOE is low)
    expect('FIFOPINPOLAR 0x3F at start-up (alt 0)', res['polar0'], [0x3F])
    expect('FIFOPINPOLAR 0x3F after SET_INTERFACE alt 0', res['alt0_polar'], [0x3F])
    if board == 0:  # takeover keeps a pending SETUP; the Deluxe re-enumerates and drops it
        expect('pending GET_DESCRIPTOR(device) -> SUDPTR 0x0060', res['sudptr'], [0x00, 0x60])
    expect('SET_CONFIGURATION accepted', [res['setcfg_ep0cs'][0] & 0x01], [0])
    expect('alt 0 endpoint config', res['ep2cfg0'], [0xA2, 0x00, 0x00, 0x00])
    expect('HS config type byte 02', res['desc_type'], [0x02])
    expect('FS config type byte 07 at HS', res['desc_type_fs'], [0x07])
    # EP1
    p = res['probe']
    expect('probe header', p[:3], [0xF8, 0x33, 0x00])
    expect('probe magic', p[3:7], [ord(c) for c in 'MCFW'])
    expect('probe variant/board', p[11:13], [1 if full else 0, board])
    expect('probe len', res['probe_len'], [24])
    # 1.3: power byte: the inherited state (IOA 0x01 / OEA 0x8A: PA1 = 0 driven = on); Deluxe n/a
    expect('probe power state', [p[23]], [0x01 if board == 0 else 0xFF])
    expect('echo', res['echo'], [0x47, 0x34, 0x00, 1, 2, 3])
    expect('vendor op 01 -> UNKNOWN', res['vendorop'], [0x01, 0x35, 0x01])
    expect('info magic', res['info'][:7], [0x45, 0x36, 0x00] + [ord(c) for c in 'MCIB'])
    # usb flags (1.1): 500/700 HS + configured (takeover), power sense n/a;
    # Deluxe HS, not configured yet, PC6 VBUS sense present and high (s51 reads SFR 0xA0 as 0xFF)
    want_flags = 0x03 if board == 0 else 0x0D
    expect('probe usb flags', [p[13]], [want_flags])
    expect('INFO reply length 35', res['info_len'], [35])
    expect('unknown op', res['unknown'], [0x99, 0x3D, 0x01])
    expect('LED op gone (1.3): UNKNOWN_OP', res['led_gone'], [0x46, 0x3D, 0x01])
    if board == 0 and full:
        expect('POWER STATUS (inherited on)', res['power_status'], [0x48, 0x3D, 0x00, 0x01, 0x01, 0x8A, 0xCB, 0x7F])
    else:
        expect('POWER not built', res['power_status'][:3], [0x48, 0x3D, 0x09])
    expect('short request', res['short'], [0x60, 0x00, 0x02])
    if full:
        expect('port read header', res['portread'][:3], [0x40, 0x37, 0x00])
        expect('I2C write 0xA2 refused', res['i2c_eeprom'][:3], [0x50, 0x38, 0x04])
        expect('I2C read 0xA3 refused', res['i2c_eeprom_rd'], [0x51, 0x39, 0x04])
        expect('no I2DAT write', res['i2dat'], [0x00])
        if board == 0:
            expect('PORT_WRITE PD6 refused', res['pw_pd6'], [0x41, 0x3A, 0x04])
            expect('IOD unchanged after refused write', [sfr('ports_pd6', 'IOD')], [0xCB])
            expect('PORT_WRITE PD2 ok', res['pw_pd2'][:3], [0x41, 0x3B, 0x00])
            expect('PRST# released, from the shadow, PD6 forced 1 (IOD)', [res['pw_pd2'][3 + 1]], [0xCF])
            expect('LINE PRST low', res['line_prst0'][:3], [0x42, 0x3C, 0x00])
            expect('LINE PRST low (IOD)', [res['line_prst0'][3 + 1]], [0xCB])
    else:
        expect('port read not built', res['portread'][:3], [0x40, 0x37, 0x09])
        expect('I2C not built', res['i2c_eeprom'][:3], [0x50, 0x38, 0x09])
        expect('no I2DAT write', res['i2dat'], [0x00])
    # alts
    expect('alt 3 EPxCFG', res['alt3_cfg'], [0xE0, 0x00, 0xE0, 0x00])
    expect('alt 3 FIFOCFG (INFM1 | AUTOIN | ZEROLENIN)', [res['alt3_fifocfg'][0], res['alt3_fifocfg'][2]], [0x4C, 0x4C])
    expect('alt 3 PINFLAGS', res['alt3_flags'], [0x00, 0x00])
    expect('alt 3 FIFOPINPOLAR', res['alt3_polar'], [0x3F])
    expect('alt 3 AUTOINLEN', res['alt3_inlen'], [0x02, 0x00])
    expect('alt 3 IFCONFIG inherited', res['alt3_ifc'], [0xA3])
    expect('alt 2 IFCONFIG inherited', res['alt2_ifc'], [0xA3])
    expect('alt 0 IFCONFIG inherited', res['alt0_ifc'], [0xA3])
    expect('SET_CONFIGURATION IFCONFIG inherited', res['cfg_ifc'], [0xA3])
    expect('alt 3 accepted (HSNAK, no stall)', [res['alt3_ep0cs'][0] & 0x01], [0])
    if board == 0:
        expect('alt 3 leaves IOD', [sfr('ports_alt3', 'IOD')], [0xCB])
    expect('alt 1 refused (STALL)', [res['alt1_ep0cs'][0] & 0x01], [1])
    expect('GET_INTERFACE = 3', res['getif'], [3])
    expect('string 3 STALL', [res['str3_ep0cs'][0] & 0x01], [1])
    expect('vendor request STALL', [res['vendor_ep0cs'][0] & 0x01], [1])
    expect('string 2 at 0x0172', res['str2'], [0x01, 0x72])
    expect('config at HS = 0x007C', res['cfg'], [0x00, 0x7C])
    expect('other-speed at HS = 0x0120', res['oth'], [0x01, 0x20])
    if full and board == 1:
        # Deluxe: nSTATUS/CONF_DONE are port E inputs, which the 8052 model cannot drive
        expect('Deluxe FPGA_BEGIN times out on the simulated nSTATUS', res['fpga_begin'][:3], [0x60, 0x40, 0x08])
        expect('Deluxe FPGA_DATA refused after the timeout', res['fpga_data'][:3], [0x61, 0x41, 0x07])
    if full and board == 0:
        expect('FPGA_BEGIN ok, nSTATUS high', res['fpga_begin'][:4], [0x60, 0x40, 0x00, 0x01])
        if board == 0:
            iod, oed = sfr('ports_fpga', 'IOD'), sfr('ports_fpga', 'OED')
            expect('nCONFIG back high, DCLK low', [iod & 0x50], [0x40])
            expect('OED PD4-6 outputs', [oed & 0x70], [0x70])
        expect('FPGA_DATA remaining 0', res['fpga_data'], [0x61, 0x41, 0x00, 0, 0, 0, 0])
        expect('FPGA_DATA overrun refused', res['fpga_over'], [0x61, 0x42, 0x02])
        fe = res['fpga_end']
        expect('FPGA_END header (CONF_DONE high in sim)', fe[:3], [0x62, 0x43, 0x00])
        expect('FPGA_END shifted 4', fe[11:15], [4, 0, 0, 0])
    if full:
        expect('probe proto 1.5', p[7:9], [1, 5])
        if board == 0:
            expect('FPGA_STAMP set (CONF_DONE high)', res['stamp_set'], [0x65, 0x70, 0x00, 1] + list(range(0x40, 0x50)))
            expect('FPGA_STAMP read back', res['stamp_rd'], [0x65, 0x71, 0x00, 1] + list(range(0x40, 0x50)))
            expect('FPGA_STAMP bad length', res['stamp_badlen'][:3], [0x65, 0x72, 0x02])
            expect('FPGA_STAMP cleared by FPGA_BEGIN', res['stamp_after_begin'][:4], [0x65, 0x73, 0x00, 0])
        else:  # no code space on the Deluxe
            expect('FPGA_STAMP not built (Deluxe)', res['stamp_rd'][:3], [0x65, 0x71, 0x09])
        expect('probe features incl. IFCLK_AT_LOAD, ZEROLENIN (+ POWER on the 500/700)', [p[17]], [0xDF if board == 0 else 0x9F])
        if board == 0:
            expect('IFCLK op refused while CONF_DONE high', res['ifclk_live'], [0x43, 0x44, 0x07, 0xA3])
            expect('IFCLK op refused after the load (CONF_DONE high)', res['ifclk_after'], [0x43, 0x55, 0x07, 0xE3])
        else:  # Deluxe: CONF_DONE (PE6) reads low in the model
            expect('IFCLK op ok, FPGA unconfigured', res['ifclk_live'], [0x43, 0x44, 0x00, 0xA3])
        expect('IFCLK unchanged', res['ifc_live'], [0xA3])
        expect('IFCLK op bad selector', res['ifclk_bad'], [0x43, 0x45, 0x03])
        expect('PRST# release at 30 MHz ok', res['il_rel30'][:3], [0x42, 0x46, 0x00])
        expect('30 MHz inverted with PRST# released refused', res['il_inv_rel'], [0x43, 0x56, 0x04, 0xA3])
        expect('PORT_WRITE n = 105 (length wraps) -> BAD_LEN', res['pw_wrap'], [0x41, 0x57, 0x02])
        expect('48 MHz with PRST# released refused', res['il_48rel'], [0x43, 0x47, 0x04, 0xA3])
        expect('IFCONFIG stays 30 MHz', res['ifc_48rel'], [0xA3])
        expect('PRST# hold ok', res['il_hold'][:3], [0x42, 0x48, 0x00])
        expect('48 MHz with PRST# held ok', res['il_48'], [0x43, 0x49, 0x00, 0xE3])
        expect('LINE PRST# release at 48 MHz refused', res['il_rel48'][:3], [0x42, 0x4A, 0x04])
        expect('PORT_WRITE PD2 at 48 MHz refused', res['il_pw48'], [0x41, 0x4B, 0x04])
        expect('PORT_WRITE list with PD2 at 48 MHz refused', res['il_pw48b'], [0x41, 0x4C, 0x04])
        expect('PRST# still held, PD0 untouched', [res['il_iod48'][0] & 0x05], [0x01])
        expect('other IOD bits at 48 MHz ok', res['il_pw48ok'][:3], [0x41, 0x4D, 0x00])
        expect('alt change keeps 48 MHz', res['alt0_ifc48'], [0xE3])
        expect('IFCLK op -> 30 MHz', res['ifclk30'], [0x43, 0x4E, 0x00, 0xA3])
        expect('PRST# release at 30 MHz ok again', res['il_rel30b'][:3], [0x42, 0x4F, 0x00])
        expect('PRST# released (pin)', [res['il_iod30'][0] & 0x04], [0x04])
        expect('FPGA_BEGIN in alt 3 refused', res['fpga_alt3'], [0x60, 0x3E, 0x07])
        expect('FPGA_BEGIN selector without SET_IFCLK', res['fpga_badflags'], [0x60, 0x3F, 0x03])
        expect('FPGA_BEGIN 48 MHz with PRST# released refused', res['fpga_48rel'], [0x60, 0x53, 0x04])
        expect('... IFCONFIG unchanged', res['fpga_48rel_ifc'], [0xA3])
        if board == 0:
            expect('... nCONFIG untouched (PD6 high)', [sfr('ports_48rel', 'IOD') & 0x40], [0x40])
        expect('FPGA_BEGIN switched IFCLK to 48 MHz', res['fpga_begin_ifc'], [0xE3])
        expect('I2C BERR -> BUS', res['i2c_berr'][:3], [0x50, 0x60, 0x06])
        expect('I2C BERR: STOP not set', [res['i2c_berr_i2cs'][0] & 0x40], [0x00])
        expect('I2C stuck STOP + BERR: BUS', res['i2c_stuck'][:3], [0x50, 0x61, 0x06])
        expect('I2C stuck STOP + BERR: recovery START attempted', res['i2c_stuck_i2dat'], [0x4A])
        expect('I2C START still set: BUS', res['i2c_start'], [0x50, 0x62, 0x06, 0x00])
        expect('I2C START still set: data byte not sent', res['i2c_start_i2dat'], [0x4A])
        if board == 1:
            expect('Deluxe: I2CTL 400 kHz at start (fw 0.7, I2C_START_400K 1)', res['i2ctl0'], [0x01])
            expect('Deluxe: probe reports I2CTL 01', [p[20]], [0x01])
            expect('Deluxe: I2C_SPEED 400 kHz', res['i2c_speed400'], [0x52, 0x5F, 0x00, 0x01])
            expect('Deluxe ID EEPROM read 0xA0, 1 sub byte: passes the policy', res['ee_rd1'], [0x51, 0x63, 0x06])
            expect('... address byte 0xA0 on the bus', res['ee_rd1_i2dat'], [0xA0])
            expect('... I2CTL still 400 kHz after the EEPROM read (no 100 kHz switch)', res['ee_rd1_i2ctl'], [0x01])
            expect('... and after the failed one-sub-byte read variant', res['ee_rd1_a1_i2ctl'], [0x01])
            expect('Deluxe: other I2C stays at 400 kHz', res['i2c_start_i2ctl'], [0x01])
            expect('Deluxe ID EEPROM read as 0xA1: passes', res['ee_rd1_a1'], [0x51, 0x64, 0x06])
            expect('... address byte 0xA0 on the bus (write phase)', res['ee_rd1_a1_i2dat'], [0xA0])
        else:
            expect('500/700: 0xA0 read refused', res['ee_rd1'], [0x51, 0x63, 0x04])
            expect('... nothing on the bus', res['ee_rd1_i2dat'], [0x00])
            expect('500/700: 0xA1 read refused', res['ee_rd1_a1'], [0x51, 0x64, 0x04])
            expect('500/700: I2CTL 400 kHz (start-up write)', res['i2c_start_i2ctl'], [0x01])
            expect('500/700: I2CTL 400 kHz at start', res['i2ctl0'], [0x01])
        expect('0xA0 read without a sub-address refused', res['ee_rd0'], [0x51, 0x65, 0x04])
        expect('... nothing on the bus', res['ee_rd0_i2dat'], [0x00])
        expect('0xA0 read with 2 sub-address bytes refused', res['ee_rd2'], [0x51, 0x66, 0x04])
        expect('... nothing on the bus', res['ee_rd2_i2dat'], [0x00])
        expect('0xA2 read refused', res['ee_rd_a2'], [0x51, 0x67, 0x04])
        expect('0xA0 write refused', res['ee_wr'], [0x50, 0x68, 0x04])
        expect('... nothing on the bus', res['ee_wr_i2dat'], [0x00])
    else:
        expect('IFCLK op not built', res['ifclk30'][:3], [0x43, 0x4E, 0x09])
        expect('IFCONFIG never written (minimal)', res['ifc_48rel'], [0xA3])
    if board == 0:
        fails += startup_a0_case(d)
    if board == 0 and full:
        fails += power_cases(d)
        fails += pa1_keep_cases(d)
        fails += shadow_cases(d)
        fails += ifc_df_cases(d)
        fails += audio_cases(d)
    if board == 1 and full:
        fails += deluxe_shadow_case(d)
    if full:
        fails += pa3_cases(d, board)
    name = f'{d.rstrip("/").split("/")[-1]}'
    if fails:
        for f in fails:
            print('FAIL', f)
        print(f'sim_test {name}: {len(fails)} failures')
        return 1
    print(f'sim_test {name}: OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
