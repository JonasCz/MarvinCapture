#!/usr/bin/env python3
# MarvinCapture - extract the vendor USB descriptors from a boot EEPROM dump.
# Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
"""Extract the USB descriptors of the vendor FX2 firmware from a C2 boot EEPROM
image (docs/datasheets/fx2-eeprom/ee700.bin) and emit them for our own firmware.

Static parse only; never executes or modifies the image.

  python3 -I fx2_desc_extract.py EE.bin --asm OUT.asm [--pid 0x0212 --hs-attr 0x80 --hs-power 0xc8]
        write the firmware start-up file: vectors, the descriptor block at the
        vendor's own RAM addresses 0x0060-0x01AF, the host info block at 0x01B0
  python3 -I fx2_desc_extract.py EE.bin --check         self-check (blob == EEPROM bytes)
  python3 -I fx2_desc_extract.py EE.bin --flat OUT.bin  write the flat 8051 RAM image
  python3 -I fx2_desc_extract.py EE.bin --verify-bin FW.bin --map FW.map
        check that our built firmware carries the same bytes at 0x0060-0x01AF
        (with --pid/--hs-attr/--hs-power: the same patched bytes)
  python3 -I fx2_desc_extract.py EE.bin --compare OTHER.bin
        list the descriptor bytes that differ between two dumps (500 vs 700)

The blob layout (all offsets even, so a copy at an even address works with SUDPTR):
  dev(18) qual(10) hs_cfg(wTotalLength) fs_cfg(wTotalLength) str0 str1 str2 ...
Vendor RAM addresses (docs/reference/fx2-firmware.md#vendor-descriptors): dev 0x0060, qual 0x0072,
HS config 0x007C, FS config 0x0120, strings 0x0140.  The type byte of the two
config descriptors is the boot value (02); the vendor's reset ISRs patch it to
02/07 at run time; our firmware does the same on each GET_DESCRIPTOR.
"""
import argparse
import re
import sys

DEV, QUAL, HSCFG, FSCFG, STR = 0x0060, 0x0072, 0x007C, 0x0120, 0x0140


def c2_flat(ee):
    """Return (header dict, 16 KB flat RAM bytearray, set of loaded addresses)."""
    if ee[0] != 0xC2:
        raise SystemExit('not a C2 image')
    hdr = {'vid': ee[1] | ee[2] << 8, 'pid': ee[3] | ee[4] << 8, 'did': ee[5] | ee[6] << 8,
           'config': ee[7]}
    ram = bytearray(0x4000)
    loaded = set()
    p = 8
    while True:
        n = ((ee[p] & 0x03) << 8) | ee[p + 1]
        last = bool(ee[p] & 0x80)
        addr = ee[p + 2] << 8 | ee[p + 3]
        data = ee[p + 4:p + 4 + n]
        p += 4 + n
        if last:
            hdr['final'] = (addr, bytes(data))
            break
        if addr + n > 0x4000:
            raise SystemExit(f'record outside code RAM: {addr:#x}+{n:#x}')
        ram[addr:addr + n] = data
        loaded.update(range(addr, addr + n))
    return hdr, ram, loaded


def blob_parts(ram):
    parts = []
    parts.append(('dev', DEV, ram[DEV]))
    parts.append(('qual', QUAL, ram[QUAL]))
    parts.append(('hs_cfg', HSCFG, ram[HSCFG + 2] | ram[HSCFG + 3] << 8))
    parts.append(('fs_cfg', FSCFG, ram[FSCFG + 2] | ram[FSCFG + 3] << 8))
    a, i = STR, 0
    while ram[a] and ram[a + 1] == 3:
        parts.append((f'str{i}', a, ram[a]))
        a += ram[a]
        i += 1
    return parts


def sanity(ram, parts):
    d = dict((n, (a, l)) for n, a, l in parts)
    assert ram[DEV] == 18 and ram[DEV + 1] == 1, 'device descriptor'
    assert ram[QUAL] == 10 and ram[QUAL + 1] == 6, 'qualifier'
    assert ram[HSCFG + 1] == 2 and ram[FSCFG + 1] == 2, 'config type bytes (boot value 02)'
    assert ram[DEV + 7] == 64, 'EP0 max packet must be 64 (SUDPTR requirement, TRM 8.7)'
    for n, a, l in parts:
        assert l % 2 == 0, f'{n} has odd length {l}: would break SUDPTR alignment'
    nstr = sum(1 for n in d if n.startswith('str'))
    assert nstr >= 3, 'expected string 0, 1, 2'
    return d


def build_blob(ram):
    parts = blob_parts(ram)
    d = sanity(ram, parts)
    blob = bytearray()
    offs = {}
    for n, a, l in parts:
        offs[n] = len(blob)
        blob += ram[a:a + l]
    return blob, offs, d


INFO_ADDR, INFO_LEN = 0x01B0, 32
VECTORS = [0x03, 0x0B, 0x13, 0x1B, 0x23, 0x2B, 0x33, 0x3B, 0x4B, 0x53, 0x5B]


def patched_region(ram, pid=None, hs_attr=None, hs_power=None):
    """RAM 0x0060-0x01AF (descriptor block) with the per-board patches applied."""
    reg = bytearray(ram[DEV:STR_END(ram)])
    if pid is not None:
        reg[DEV + 10 - DEV] = pid & 0xFF
        reg[DEV + 11 - DEV] = pid >> 8
    if hs_attr is not None:
        reg[HSCFG + 7 - DEV] = hs_attr
    if hs_power is not None:
        reg[HSCFG + 8 - DEV] = hs_power
    return reg


def STR_END(ram):
    a = STR
    while ram[a] and ram[a + 1] == 3:
        a += ram[a]
    return a


def emit_asm(ram, src_name, pid, hs_attr, hs_power):
    reg = patched_region(ram, pid, hs_attr, hs_power)
    end = DEV + len(reg)
    if end > INFO_ADDR:
        raise SystemExit(f'descriptor block ends at {end:#x}, overlaps the info block')
    info = bytearray(INFO_LEN)
    info[0:4] = b'MCIB'
    info[4] = 1
    p = pid if pid is not None else (ram[DEV + 10] | ram[DEV + 11] << 8)
    info[16] = p & 0xFF
    info[17] = p >> 8
    L = []
    L.append(f'; GENERATED by scripts/re/fx2_desc_extract.py from {src_name} - do not edit.')
    L.append('; MarvinCapture FX2 firmware start-up: vectors, the vendor USB descriptors')
    L.append('; byte for byte at the vendor RAM addresses, and the host info block.')
    L.append('; SPDX-License-Identifier: AGPL-3.0-or-later')
    L.append(f'; patches: PID={p:#06x} HS bmAttributes={reg[HSCFG + 7 - DEV]:#04x} HS bMaxPower={reg[HSCFG + 8 - DEV]:#04x}')
    L.append('\t.module fx2fw_startup')
    # Area order as sdcc emits it for the module holding main(): we have no C
    # main, so this file must provide what the compiler would have (the stack
    # area after the data areas, the GSFINAL jump, the RAM-clear/XINIT hooks).
    for ar in ('RSEG    (ABS,DATA)', 'REG_BANK_0\t(REL,OVR,DATA)', 'DSEG    (DATA)', 'OSEG    (OVR,DATA)',
               'ISEG    (DATA)', 'IABS    (ABS,DATA)', 'BSEG    (BIT)', 'PSEG    (PAG,XDATA)',
               'XSEG    (XDATA)', 'XABS    (ABS,XDATA)', 'XISEG   (XDATA)', 'HOME    (CODE)',
               'GSINIT0 (CODE)', 'GSINIT1 (CODE)', 'GSINIT2 (CODE)', 'GSINIT3 (CODE)', 'GSINIT4 (CODE)',
               'GSINIT5 (CODE)', 'GSINIT  (CODE)', 'GSFINAL (CODE)', 'CSEG    (CODE)'):
        L.append('\t.area ' + ar)
    L.append('\t.globl __sdcc_gsinit_startup')
    L.append('\t.globl __sdcc_program_startup')
    L.append('\t.globl __start__stack')
    L.append('\t.globl __mcs51_genXINIT       ; pull in the xdata initialiser')
    L.append('\t.globl __mcs51_genXRAMCLEAR   ; clear xdata at start')
    L.append('\t.globl __mcs51_genRAMCLEAR    ; clear IRAM at start (the vendor left values in it)')
    L.append('\t.globl _usb_isr')
    L.append('\t.globl _fw_main')
    L.append('\t.globl _fx2fw_desc')
    L.append('\t.globl _fx2fw_info')
    L.append('\t.area VECT (ABS,CODE)')
    L.append('\t.org 0x0000')
    L.append('\tljmp __sdcc_gsinit_startup')
    for v in VECTORS:
        L.append(f'\t.org {v:#06x}')
        L.append('\treti                    ; never enabled')
    L.append('\t.org 0x0043                ; INT2 (USB), no autovectoring (INTSETUP = 0)')
    L.append('\tljmp _usb_isr')
    L.append(f'\t.org {DEV:#06x}               ; INT6 vector 0x0063 lies inside: INT6 is never enabled')
    L.append('_fx2fw_desc:')
    for i in range(0, len(reg), 16):
        L.append('\t.db ' + ', '.join(f'0x{b:02x}' for b in reg[i:i + 16]))
    L.append(f'\t.org {INFO_ADDR:#06x}')
    L.append('_fx2fw_info:')
    for i in range(0, INFO_LEN, 16):
        L.append('\t.db ' + ', '.join(f'0x{b:02x}' for b in info[i:i + 16]))
    L.append('\t.area GSFINAL (CODE)')
    L.append('\tljmp __sdcc_program_startup')
    L.append('\t.area HOME    (CODE)')
    L.append('__sdcc_program_startup:')
    L.append('\tlcall _fw_main')
    L.append('\tsjmp .')
    L.append('\t.area SSEG')
    L.append('__start__stack:')
    L.append('\t.ds 1')
    return '\n'.join(L) + '\n'


def map_symbol(mapfile, sym):
    txt = open(mapfile).read()
    m = re.search(r'C:\s+([0-9A-Fa-f]{8})\s+' + re.escape(sym) + r'\b', txt)
    if not m:
        m = re.search(r'([0-9A-Fa-f]{4,8})\s+' + re.escape(sym) + r'\b', txt)
    if not m:
        raise SystemExit(f'{sym} not found in {mapfile}')
    return int(m.group(1), 16)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('eeprom')
    ap.add_argument('--asm')
    ap.add_argument('--pid', type=lambda x: int(x, 0))
    ap.add_argument('--hs-attr', type=lambda x: int(x, 0))
    ap.add_argument('--hs-power', type=lambda x: int(x, 0))
    ap.add_argument('--flat')
    ap.add_argument('--check', action='store_true')
    ap.add_argument('--verify-bin')
    ap.add_argument('--map')
    ap.add_argument('--compare')
    a = ap.parse_args()
    ee = open(a.eeprom, 'rb').read()
    hdr, ram, loaded = c2_flat(ee)
    blob, offs, d = build_blob(ram)
    if a.flat:
        end = max(loaded) + 1
        open(a.flat, 'wb').write(ram[:end])
    if a.asm:
        open(a.asm, 'w').write(emit_asm(ram, a.eeprom.split('/')[-1], a.pid, a.hs_attr, a.hs_power))
    rc = 0
    if a.check:
        # 1. each part of the blob equals the EEPROM image bytes at the vendor RAM address
        for n, (addr, ln) in d.items():
            o = offs[n]
            if blob[o:o + ln] != ram[addr:addr + ln]:
                print(f'MISMATCH {n}'); rc = 1
            if any(x not in loaded for x in range(addr, addr + ln)):
                print(f'{n}: not fully loaded by the C2 records'); rc = 1
        # 2. the device descriptor PID equals the C2 header PID (= EEPROM[3..4])
        pid = blob[offs['dev'] + 10] | blob[offs['dev'] + 11] << 8
        if pid != hdr['pid']:
            print(f'PID in descriptor {pid:04x} != C2 header {hdr["pid"]:04x}'); rc = 1
        vid = blob[offs['dev'] + 8] | blob[offs['dev'] + 9] << 8
        if vid != hdr['vid']:
            print(f'VID in descriptor {vid:04x} != C2 header {hdr["vid"]:04x}'); rc = 1
        print(f'check: {len(blob)} bytes, VID {vid:04x} PID {pid:04x}, '
              f'HS cfg {d["hs_cfg"][1]} B, FS cfg {d["fs_cfg"][1]} B, '
              f'{sum(1 for k in d if k.startswith("str"))} strings: {"OK" if rc == 0 else "FAILED"}')
    if a.verify_bin:
        fw = open(a.verify_bin, 'rb').read()
        if a.map:
            base = map_symbol(a.map, '_fx2fw_desc')
            if base != DEV:
                print(f'verify-bin: _fx2fw_desc at {base:#06x}, expected {DEV:#06x}'); rc = 1
        want = patched_region(ram, a.pid, a.hs_attr, a.hs_power)
        got = fw[DEV:DEV + len(want)]
        if got != bytes(want):
            diff = [hex(DEV + i) for i in range(len(want)) if i >= len(got) or got[i] != want[i]]
            print(f'verify-bin: {len(diff)} bytes differ: {diff[:16]}'); rc = 1
        else:
            vs = [hex(DEV + i) for i in range(len(want)) if want[i] != ram[DEV + i]]
            print(f'verify-bin: {a.verify_bin.split("/")[-1]}: 0x0060-{DEV + len(want) - 1:#06x} '
                  f'identical to {a.eeprom.split("/")[-1]}' + (f' except the patches at {vs}' if vs else ' (no patches)'))
    if a.compare:
        hdr2, ram2, _ = c2_flat(open(a.compare, 'rb').read())
        blob2, offs2, _ = build_blob(ram2)
        if offs2 != offs:
            print('compare: layouts differ')
        diffs = [(i, blob[i], blob2[i]) for i in range(min(len(blob), len(blob2))) if blob[i] != blob2[i]]
        for i, x, y in diffs:
            part = max((n for n in offs if offs[n] <= i), key=lambda n: offs[n])
            print(f'compare: blob+{i} ({part}+{i - offs[part]}): {x:02x} vs {y:02x}')
        diffs_all = [i for i in range(0x4000) if ram[i] != ram2[i]]
        print(f'compare: whole RAM image differs at {[hex(i) for i in diffs_all]}')
    return rc


if __name__ == '__main__':
    sys.exit(main())
