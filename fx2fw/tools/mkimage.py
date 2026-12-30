#!/usr/bin/env python3
# MarvinCapture FX2 firmware - .ihx -> flat RAM image + C array, with memory-map checks.
# Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
"""Usage (from the Makefile):
  mkimage.py fx2fw.ihx --map fx2fw.map --name NAME --code-size 0x1E00 --xram-loc 0x1E00
             --xram-size 0x200 --bin out.bin --c out.c --h out.h

Checks (exit 1 on failure):
  - every byte of the image lies in 0x0000..code-size-1 (never in the xdata
    area, the audio ring or 0xE000+; the host loader writes only
    [0, len) of this image);
  - the image starts with LJMP (0x02), as marvin_hw_fx2_validate() requires;
  - the descriptor block 0x0060-0x01AF and the info block 0x01B0-0x01CF are
    not overlapped by code (they are ABS areas: the linker does not stop it);
  - the start-up has its GSFINAL jump to fw_main (we have no C main());
  - XINIT / XISEG / PSEG are empty (else the start-up writes __XPAGE to SFR
    0xA0 = IOC);
  - XSEG lies inside the xram window; the stack has >= 32 bytes of IRAM (.mem).
"""
import argparse
import re
import sys

DESC = (0x0060, 0x01B0)
INFO = (0x01B0, 0x01D0)


def read_ihx(path):
    mem = {}
    for line in open(path):
        line = line.strip()
        if not line.startswith(':'):
            continue
        b = bytes.fromhex(line[1:])
        n, addr, typ = b[0], b[1] << 8 | b[2], b[3]
        if (sum(b) & 0xFF) != 0:
            raise SystemExit(f'bad checksum: {line}')
        if typ == 0:
            for i in range(n):
                if addr + i in mem:
                    raise SystemExit(f'overlapping ihx data at {addr + i:#06x}')
                mem[addr + i] = b[4 + i]
        elif typ == 1:
            break
    return mem


def areas(mapfile):
    """{area: (addr, size)} from the sdcc .map."""
    out = {}
    for m in re.finditer(r'^(\w+)\s+([0-9A-F]{8})\s+([0-9A-F]{8}) =\s+\d+\. bytes', open(mapfile).read(), re.M):
        name, a, s = m.group(1), int(m.group(2), 16), int(m.group(3), 16)
        if name in out:
            continue
        out[name] = (a, s)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ihx')
    ap.add_argument('--map', required=True)
    ap.add_argument('--name', required=True)
    ap.add_argument('--code-size', type=lambda x: int(x, 0), required=True)
    ap.add_argument('--xram-loc', type=lambda x: int(x, 0), required=True)
    ap.add_argument('--xram-size', type=lambda x: int(x, 0), required=True)
    ap.add_argument('--ram-top', type=lambda x: int(x, 0), default=0x2000,
                    help='end of the main RAM: 0x2000 (FX2, Deluxe; default) or 0x4000 (FX2LP)')
    ap.add_argument('--bin', required=True)
    ap.add_argument('--c', required=True)
    ap.add_argument('--h', required=True)
    a = ap.parse_args()

    mem = read_ihx(a.ihx)
    err = []
    top = max(mem) + 1
    if top > a.code_size:
        err.append(f'image ends at {top:#06x}, above the code limit {a.code_size:#06x}')
    if a.code_size > a.xram_loc:
        err.append('code window overlaps the xram window')
    if a.ram_top not in (0x2000, 0x4000):
        err.append(f'--ram-top {a.ram_top:#06x}: 0x2000 (FX2) or 0x4000 (FX2LP)')
    scratch = a.xram_loc >= 0xE000 and a.xram_loc + a.xram_size <= 0xE200    # the 512 B scratch RAM
    if a.xram_loc + a.xram_size > a.ram_top and not scratch:
        err.append(f'xram window above {a.ram_top - 1:#06x} ({a.ram_top >> 10} KB part)')
    if mem.get(0) != 0x02:
        err.append('image does not start with LJMP')
    ar = areas(a.map)
    for name, (addr, size) in ar.items():
        if size == 0 or name.startswith('VECT') or name.startswith('CABS'):
            continue
        attrs = re.search(r'^' + name + r'\s.*\((.*)\)', open(a.map).read(), re.M)
        if attrs and 'CODE' in attrs.group(1):
            for lo, hi in (DESC, INFO):
                if addr < hi and addr + size > lo:
                    err.append(f'code area {name} {addr:#06x}+{size:#x} overlaps {lo:#06x}-{hi - 1:#06x}')
    # Initialised xdata (XINIT/XISEG) or pdata (PSEG) would make the sdcc
    # start-up run its xdata copy / clear loops, which load __XPAGE into SFR
    # 0xA0 - on the FX2 that is IOC (port C latch). Keep them empty.
    # Empty areas are not in the area table: read the linker's l_<area> lengths.
    maptxt = open(a.map).read()
    for name in ('XINIT', 'XISEG', 'PSEG'):
        m = re.search(r'^\s*C:\s+([0-9A-F]{8})\s+l_' + name + r'\s*$', maptxt, re.M)
        if not m:
            err.append(f'l_{name} not found in the map (cannot prove it is empty)')
        elif int(m.group(1), 16):
            err.append(f'{name} is {int(m.group(1), 16)} bytes: the start-up would write __XPAGE '
                       'to SFR 0xA0 (IOC)')
    if ar.get('GSFINAL', (0, 0))[1] < 3:
        err.append('no GSFINAL jump: the start-up would fall through into the first function')
    xs = ar.get('XSEG', (a.xram_loc, 0))
    if xs[1] and not (a.xram_loc <= xs[0] and xs[0] + xs[1] <= a.xram_loc + a.xram_size):
        err.append(f'XSEG {xs} outside the xram window')
    # IRAM: the linker's own summary (.mem) is authoritative
    mem_txt = open(re.sub(r'\.map$', '.mem', a.map)).read()
    m = re.search(r'Stack starts at: (0x[0-9a-fA-F]+) \(sp set to 0x[0-9a-fA-F]+\) with (\d+) bytes available', mem_txt)
    if not m:
        err.append('stack line not found in .mem')
        sstart, stack_free = 0, 0
    else:
        sstart, stack_free = int(m.group(1), 16), int(m.group(2))
    if stack_free < 32:
        err.append(f'stack: only {stack_free} bytes of IRAM')
    img = bytes(mem.get(i, 0) for i in range(top))
    open(a.bin, 'wb').write(img)
    used = len(mem)
    print(f'{a.name}: image 0x0000-{top - 1:#06x} ({top} B, {used} B used), '
          f'code limit {a.code_size:#06x}, xdata {xs[0]:#06x}+{xs[1]} '
          f'(window {a.xram_loc:#06x}-{a.xram_loc + a.xram_size - 1:#06x}), '
          f'stack {sstart:#04x}-0xFF ({stack_free} B)')
    with open(a.c, 'w') as f:
        f.write(f'/* GENERATED by fx2fw/tools/mkimage.py - do not edit. SPDX-License-Identifier: AGPL-3.0-or-later */\n')
        f.write(f'#include "{a.name}.h"\n\n')
        f.write(f'const unsigned char {a.name}_image[{a.name.upper()}_LEN] = {{\n')
        for i in range(0, len(img), 16):
            f.write('    ' + ', '.join(f'0x{x:02x}' for x in img[i:i + 16]) + ',\n')
        f.write('};\n')
    with open(a.h, 'w') as f:
        g = a.name.upper()
        f.write(f'/* GENERATED by fx2fw/tools/mkimage.py - do not edit. */\n#ifndef {g}_H\n#define {g}_H\n')
        f.write(f'#define {g}_LEN {top}u\n')
        f.write(f'extern const unsigned char {a.name}_image[{g}_LEN];\n#endif\n')
    if err:
        for e in err:
            print('ERROR:', e)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
