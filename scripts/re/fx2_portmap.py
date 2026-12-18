#!/usr/bin/env python3
"""List every FX2 port / pin-config / endpoint-config access in an 8051 image (static, never executes it).

Usage:
  python3 -I fx2_portmap.py image.bin [entry_hex ...]          raw RAM image (e.g. firmware/fx2-marvin.bin)
  python3 -I fx2_portmap.py --c2 eeprom.bin [entry_hex ...]    Cypress C2 boot EEPROM (e.g. ee700.bin)
  python3 -I fx2_portmap.py --desc-diff a.bin --c2 b.bin        byte diff of the descriptor area 0x0060-0x01AF

Prints, by address: port bit ops (SETB/CLR/JB/JNB on IOA/IOB/IOC/IOD), whole-byte port and OEx accesses
(IOA..IOE, OEA..OEE, SCON1/SBUF1) and XDATA register writes (MOV DPTR,#E6xx ... MOVX @DPTR,A) with the
value in A when it is a constant loaded just before (MOV A,#imm / CLR A). Entry points: 0 and the 8051
vectors are always used; add the INT2/INT4 jump-table targets for full coverage.
Uses dis8051.py from the same directory (loaded by path, so -I works)."""
import importlib.util, os, sys

here = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location('dis8051', os.path.join(here, 'dis8051.py'))
dis = importlib.util.module_from_spec(spec); spec.loader.exec_module(dis)

PORT_SFR = {0x80, 0x90, 0xA0, 0xB0, 0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xC0, 0xC1}
BIT_BASES = {0x80, 0x90, 0xA0, 0xB0, 0xC0}


def load(path, c2):
    raw = open(path, 'rb').read()
    if not c2:
        return raw
    if raw[0] != 0xC2:
        sys.exit(f'{path}: not a C2 image (first byte {raw[0]:#04x})')
    img = bytearray(0x4000); p = 8; top = 0
    while True:
        ln = raw[p] << 8 | raw[p + 1]; last = ln & 0x8000; ln &= 0x3FF
        a = raw[p + 2] << 8 | raw[p + 3]
        if a < len(img):
            img[a:a + ln] = raw[p + 4:p + 4 + ln]; top = max(top, a + ln)
        else:
            print(f'; C2 record to {a:#06x}: {raw[p + 4:p + 4 + ln].hex()}')
        p += 4 + ln
        if last:
            break
    return bytes(img[:top])


def main(argv):
    if '--desc-diff' in argv:
        i = argv.index('--desc-diff'); rest = argv[i + 1:]
        imgs = []; c2 = False
        for x in rest:
            if x == '--c2': c2 = True; continue
            imgs.append(load(x, c2)); c2 = False
        a, b = imgs[0][0x60:0x1B0], imgs[1][0x60:0x1B0]
        for k in range(len(a)):
            if a[k] != b[k]:
                print(f'{0x60 + k:#06x}: {a[k]:02x} -> {b[k]:02x}')
        return
    c2 = '--c2' in argv
    args = [x for x in argv if x != '--c2']
    img = load(args[0], c2)
    entries = [0, 0x33, 0x43, 0x4B, 0x53] + [int(x, 16) for x in args[1:]]
    seen, _ = dis.analyse(img, entries)
    acc = None; dptr = None
    for pc in sorted(seen):
        ln, txt = seen[pc]
        b = img[pc:pc + ln]; c = b[0] if b else None
        note = None
        if c == 0x74: acc = b[1]
        elif c == 0xE4: acc = 0
        elif c == 0x90: dptr = b[1] << 8 | b[2]
        elif c == 0xF0 and dptr is not None and 0xE600 <= dptr <= 0xE6FF:
            v = f'{acc:#04x}' if acc is not None else '?'
            note = f'{dis.XREG.get(dptr, hex(dptr))} := {v}'
        elif c in (0xD2, 0xC2, 0x20, 0x30, 0x10, 0xA2, 0x92) and (b[1] & 0xF8) in BIT_BASES:
            note = txt
        elif ln >= 2 and c in (0x75, 0xF5, 0xE5, 0x43, 0x53, 0x63, 0x85) and (b[1] in PORT_SFR or (c == 0x85 and b[2] in PORT_SFR)):
            note = txt + (f'   ; A = {acc:#04x}' if c == 0xF5 and acc is not None else '')
        if c not in (0x74, 0xE4, 0x90, 0x00) and not (c == 0xF0):
            # anything else may change A; keep the constant only across NOP/MOV DPTR/MOVX-write chains
            if c not in (0xA3,):
                acc = acc if c in (0x75, 0xF5, 0xD2, 0xC2) else None
        if note:
            print(f'{pc:04X}: {note}')


if __name__ == '__main__':
    main(sys.argv[1:])
