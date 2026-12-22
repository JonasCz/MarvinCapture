#!/usr/bin/env python3
"""Source-level pin check of our own FPGA designs (no Quartus, no images; ctest fpga_pin_assignments).

Owner 2026-12-20: we trust Quartus to do what the .qsf says, so the check that matters is that the .qsf
says the right thing. For every shipped design (DESIGNS):

  - every port of the top-level module (ANSI port list, `include files inlined) has a
    set_location_assignment PIN_n in the design's .qsf (with its `source` files): nothing is left for
    Quartus to place;
  - every pin a port is assigned to is the board net the table BOARD below gives for that port name,
    no pin carries two ports, and every pin assignment in the .qsf files (also those to nodes the
    design does not have, e.g. from the shared board file fpga/common/marvin700_pins.qsf) agrees with
    the table;
  - every pin the design uses is in the design's allow set (DESIGNS: the pads the design may touch at
    all, inputs included);
  - RESERVE_ALL_UNUSED_PINS is "AS INPUT TRI-STATED".

What may be DRIVEN (outputs, open drain, pull-ups, drive strength) is checked on the fit report by
scripts/re/lint_rbf.py, which every build runs. Exit 0 = pass, 1 = fail.

  python3 -I scripts/re/check_pins.py [--root DIR]
"""
import os
import re
import sys

# The board: port name -> FPGA pad (fpga/common/marvin700_pins.qsf and the board docs). One name
# per net; a design that names a net differently fails until the table is extended.
BOARD = {
    'ifclk': 16, 'llc': 17, 'ac_bitclk': 93, 'pci_clk': 92,
    'fd[0]': 7, 'fd[1]': 6, 'fd[2]': 5, 'fd[3]': 4, 'fd[4]': 3, 'fd[5]': 2, 'fd[6]': 1, 'fd[7]': 144,
    'slrd': 127, 'slwr': 128, 'sloe': 133, 'fifoadr[0]': 131, 'fifoadr[1]': 132, 'pktend': 130,
    'flaga': 141, 'flagb': 140, 'flagc': 139, 'flagd': 124,
    'fx2_pa3': 134,
    'vpo[0]': 52, 'vpo[1]': 50, 'vpo[2]': 48, 'vpo[3]': 47, 'vpo[4]': 49, 'vpo[5]': 51, 'vpo[6]': 53,
    'vpo[7]': 55,
    'ac_sdata_out': 57, 'ac_sdata_in': 59, 'ac_sync': 61,
    'i2c_scl': 142, 'i2c_sda': 143,
    # PCI to the FW3226
    'pci_frame_n': 100, 'pci_irdy_n': 99, 'pci_trdy_n': 98, 'pci_devsel_n': 97, 'pci_stop_n': 96,
    'pci_cbe_n[0]': 111, 'pci_cbe_n[1]': 94, 'pci_cbe_n[2]': 91, 'pci_cbe_n[3]': 75,
    'pci_gnt_n': 125, 'pci_par': 129,
    'pci_inta_n': 126,      # FW3226 INTA# (pin 6): traced on the photos and measured 2026-12-20 (docs/reference/fpga-dv.md#inta-interrupts)
}
# PCI AD: the measured map (dv.qsf / dvout.qsf)
_AD = [67, 68, 69, 70, 71, 72, 73, 74, 76, 77, 78, 79, 82, 83, 84, 85,
       103, 104, 105, 106, 107, 108, 109, 110, 112, 113, 114, 119, 120, 121, 122, 123]

PCI_PADS = {67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 82, 83, 84, 85, 91, 94, 96, 97, 98, 99,
            100, 103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114, 119, 120, 121, 122, 123, 125,
            129}
FX2 = {1, 2, 3, 4, 5, 6, 7, 144, 127, 128, 130, 131, 132, 133, 139, 140, 141, 124, 134, 16}
I2C = {142, 143}

# design: (top-level Verilog, .qsf, allow set: every pad the design may use)
DESIGNS = {
    'dv': ('fpga/dv/dv.v', 'fpga/dv/dv.qsf', FX2 | I2C | PCI_PADS | {126}),
    'dvout': ('fpga/dvout/dvout.v', 'fpga/dvout/dvout.qsf', FX2 | I2C | PCI_PADS | {126}),
    'acap': ('fpga/acap/acap.v', 'fpga/acap/acap.qsf', FX2 | I2C | {17, 93, 47, 48, 49, 50, 51, 52, 53, 55,
                                                                      57, 59, 61}),
    'aplay': ('fpga/aplay/aplay.v', 'fpga/aplay/aplay.qsf', FX2 | I2C | {17, 93, 47, 48, 49, 50, 51, 52, 53,
                                                                          55, 57, 59, 61}),
    'usbtest': ('fpga/usbtest/usbtest.v', 'fpga/usbtest/usbtest.qsf', FX2 | I2C),
}

PORT_RE = re.compile(r'^\s*(input|output|inout)\b\s*(?:wire|reg)?\s*(?:signed\s*)?(\[\s*(\d+)\s*:\s*(\d+)\s*\])?\s*'
                     r'([A-Za-z_][\w$]*(?:\s*,\s*[A-Za-z_][\w$]*)*)')


def strip_comments(text):
    text = re.sub(r'/\*.*?\*/', '', text, flags=re.S)
    return re.sub(r'//[^\n]*', '', text)


def read_verilog(path):
    out = []
    for line in open(path, encoding='utf-8', errors='replace').read().splitlines():
        m = re.match(r'\s*`include\s+"([^"]+)"', line)
        if m:
            out.append(read_verilog(os.path.join(os.path.dirname(path), m.group(1))))
        else:
            out.append(line)
    return '\n'.join(out)


def ports(path, top):
    """Port bits of module top: ['fd[0]', ..., 'slwr', ...]."""
    text = strip_comments(read_verilog(path))
    m = re.search(r'\bmodule\s+' + re.escape(top) + r'\b', text)
    if not m:
        raise ValueError('%s: module %s not found' % (path, top))
    i = m.end()
    if text[i:].lstrip().startswith('#'):                  # skip the parameter list
        i = text.index('(', i)
        depth = 0
        for j in range(i, len(text)):
            depth += {'(': 1, ')': -1}.get(text[j], 0)
            if depth == 0:
                i = j + 1
                break
    i = text.index('(', i)
    depth, j = 0, i
    for j in range(i, len(text)):
        depth += {'(': 1, ')': -1}.get(text[j], 0)
        if depth == 0:
            break
    body = text[i + 1:j]
    bits = []
    for decl in re.split(r',\s*(?=(?:input|output|inout)\b)', body):
        pm = PORT_RE.match(decl)
        if not pm:
            continue
        names = [n.strip() for n in pm.group(5).split(',') if n.strip()]
        for n in names:
            if pm.group(2):
                hi, lo = int(pm.group(3)), int(pm.group(4))
                for k in range(min(hi, lo), max(hi, lo) + 1):
                    bits.append('%s[%d]' % (n, k))
            else:
                bits.append(n)
    if not bits:
        raise ValueError('%s: no ports found in module %s' % (path, top))
    return bits


def qsf_lines(path, root):
    """The .qsf's lines with its `source` files inlined (looked up next to the file, then fpga/common)."""
    out = []
    for line in open(path, encoding='utf-8', errors='replace').read().splitlines():
        m = re.match(r'\s*source\s+(\S+)', line)
        if m:
            cands = [os.path.join(os.path.dirname(path), m.group(1)),
                     os.path.join(root, 'fpga', 'common', os.path.basename(m.group(1)))]
            src = next((c for c in cands if os.path.exists(c)), None)
            if src is None:
                raise ValueError('%s: source %s not found' % (path, m.group(1)))
            out.extend(qsf_lines(src, root))
        else:
            out.append(line.split(';#')[0] if ';#' in line else line)
    return out


def check(name, vfile, qfile, allow, root, errs):
    top = None
    lines = qsf_lines(os.path.join(root, qfile), root)
    for l in lines:
        m = re.match(r'\s*set_global_assignment\s+-name\s+TOP_LEVEL_ENTITY\s+(\S+)', l)
        if m:
            top = m.group(1)
    top = top or name
    try:
        bits = ports(os.path.join(root, vfile), top)
    except ValueError as e:
        errs.append('%s: %s' % (name, e))
        return 0
    loc = {}
    reserve = None
    for l in lines:
        m = re.match(r'\s*set_location_assignment\s+PIN_(\d+)\s+-to\s+"?([^\s"]+)"?', l)
        if m:
            pin, node = int(m.group(1)), m.group(2).replace('\\', '')
            if node in loc and loc[node] != pin:
                errs.append('%s: %s assigned to pins %d and %d' % (name, node, loc[node], pin))
            loc[node] = pin
            continue
        m = re.match(r'\s*set_global_assignment\s+-name\s+RESERVE_ALL_UNUSED_PINS\s+(.+?)\s*$', l)
        if m:
            reserve = m.group(1).strip('"')
    if reserve != 'AS INPUT TRI-STATED':
        errs.append('%s: RESERVE_ALL_UNUSED_PINS is %r, not "AS INPUT TRI-STATED"' % (name, reserve))
    board = dict(BOARD)
    for k, p in enumerate(_AD):
        board['pci_ad[%d]' % k] = p

    for node, pin in sorted(loc.items()):
        w = board.get(node)
        if w is None:
            errs.append('%s: %s on pin %d is not a board net the check knows (BOARD in check_pins.py)'
                        % (name, node, pin))
        elif w != pin:
            errs.append('%s: %s on pin %d, the board has it on pin %d' % (name, node, pin, w))
    used = {}
    for b in bits:
        if b not in loc:
            errs.append('%s: port %s has no pin assignment (Quartus would place it)' % (name, b))
            continue
        p = loc[b]
        if p in used:
            errs.append('%s: ports %s and %s both on pin %d' % (name, used[p], b, p))
        used[p] = b
        if p not in allow:
            errs.append('%s: port %s on pin %d, which is not in the design\'s allow set' % (name, b, p))
    return len(bits)


def main(argv):
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    if len(argv) == 3 and argv[1] == '--root':
        root = argv[2]
    elif len(argv) != 1:
        print(__doc__)
        return 2
    errs = []
    total = 0
    for name, (v, q, allow) in DESIGNS.items():
        total += check(name, v, q, allow, root, errs)
    if errs:
        print('FAIL: pin assignments')
        for e in errs:
            print('  ' + e)
        return 1
    print('PASS: %d designs, %d port bits, every one assigned to its board pin' % (len(DESIGNS), total))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
