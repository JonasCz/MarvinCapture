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
         I2DAT=0xE679, I2CS=0xE678, INTSETUP=0xE668, REVCTL=0xE60B, CPUCS=0xE600, EP2CS=0xE6A3)
SFR = dict(IOA=0x80, IOD=0xB0, OEA=0xB2, OED=0xB5)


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
    s.setx(X['I2DAT'], 0x00)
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
    s.read('ep2cfg0', 'xram', X['EP2CFG'], 4)
    s.read('desc_type', 'xram', 0x007D)
    s.read('desc_type_fs', 'xram', 0x0121)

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

    ep1([0xF8, 0x33], 'probe', 23)
    ep1([0x47, 0x34, 1, 2, 3], 'echo', 6)
    ep1([0x01, 0x35, 0x4A, 1, 2], 'vendorop', 3)
    ep1([0x45, 0x36], 'info', 35)
    ep1([0x40, 0x37], 'portread', 10)
    ep1([0x50, 0x38, 0xA2, 0x00, 0x00, 0x55], 'i2c_eeprom', 4)
    s.read('i2dat', 'xram', X['I2DAT'])
    ep1([0x51, 0x39, 0xA3, 0x08], 'i2c_eeprom_rd', 3)
    ep1([0x41, 0x3A, 1, 1, 0x40, 0x00], 'pw_pd6', 3)
    read_ports('ports_pd6')
    ep1([0x41, 0x3B, 1, 1, 0x04, 0x04], 'pw_pd2', 10)
    ep1([0x42, 0x3C, 2, 0], 'line_prst0', 10)
    ep1([0x99, 0x3D], 'unknown', 3)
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

    ep1([0x43, 0x44, 0x00], 'ifclk30', 4)      # drop to 30 MHz
    ep1([0x43, 0x45, 0x04], 'ifclk_bad', 3)

    if full:
        # FPGA load over EP1 (nSTATUS reads high in the simulator: pins float high)
        ep1([0x60, 0x40, 4, 0, 0, 0, 0, 50, 0], 'fpga_begin', 5)
        read_ports('ports_fpga')
        ep1([0x61, 0x41, 0xA5, 0x5A, 0xFF, 0x00], 'fpga_data', 7)
        ep1([0x61, 0x42, 0x01], 'fpga_over', 3)
        ep1([0x62, 0x43, 0x10, 0x00], 'fpga_end', 15)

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
        expect('IFCONFIG at start', res['ifc0'], [0xE3 if full else 0xA3])
    expect('INTSETUP cleared', res['intsetup'], [0x00])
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
    expect('probe len', res['probe_len'], [23])
    expect('echo', res['echo'], [0x47, 0x34, 0x00, 1, 2, 3])
    expect('vendor op 01 -> UNKNOWN', res['vendorop'], [0x01, 0x35, 0x01])
    expect('info magic', res['info'][:7], [0x45, 0x36, 0x00] + [ord(c) for c in 'MCIB'])
    expect('unknown op', res['unknown'], [0x99, 0x3D, 0x01])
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
            expect('PRST# released (IOD)', [res['pw_pd2'][3 + 1]], [0xCF])
            expect('LINE PRST low', res['line_prst0'][:3], [0x42, 0x3C, 0x00])
            expect('LINE PRST low (IOD)', [res['line_prst0'][3 + 1]], [0xCB])
    else:
        expect('port read not built', res['portread'][:3], [0x40, 0x37, 0x09])
        expect('I2C not built', res['i2c_eeprom'][:3], [0x50, 0x38, 0x09])
        expect('no I2DAT write', res['i2dat'], [0x00])
    # alts
    expect('alt 3 EPxCFG', res['alt3_cfg'], [0xE0, 0x00, 0xE0, 0x00])
    expect('alt 3 FIFOCFG', [res['alt3_fifocfg'][0], res['alt3_fifocfg'][2]], [0x48, 0x48])
    expect('alt 3 PINFLAGS', res['alt3_flags'], [0x00, 0x00])
    expect('alt 3 FIFOPINPOLAR', res['alt3_polar'], [0x3F])
    expect('alt 3 AUTOINLEN', res['alt3_inlen'], [0x02, 0x00])
    expect('alt 3 IFCONFIG', res['alt3_ifc'], [0xE3 if full else 0xA3])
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
        expect('IFCLK op -> 30 MHz', res['ifclk30'], [0x43, 0x44, 0x00, 0xA3])
        expect('IFCLK op bad selector', res['ifclk_bad'], [0x43, 0x45, 0x03])
    else:
        expect('IFCLK op not built', res['ifclk30'][:3], [0x43, 0x44, 0x09])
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
