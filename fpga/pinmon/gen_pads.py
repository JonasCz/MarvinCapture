#!/usr/bin/env python3
"""Generates the pad tables of the pin monitor (the single source for them):
  pinmon_pads.vh   port declarations, the pad vector and the four trace groups (included by pinmon.v)
  pinmon_pads.qsf  pin locations of the monitored pads (sourced by pinmon.qsf)
  README.md        the pad and group tables (between the "pads begin" / "pads end" markers)
  pinmon_pullups.qsf  weak pull-ups on the PCI pads (the pinmon_pu variant: build.sh pu)
  ../sim/pinmon_tbconn.vh  port connections for the testbench (.pin_NNN(pw[NNN]))
Run it after changing a list below: python3 fpga/pinmon/gen_pads.py
"""
import os

HERE = os.path.dirname(os.path.abspath(__file__))

# All user I/O pads of the EP1C3T144 except the clock inputs (16, 17, 92, 93), the configuration and
# JTAG pins and the pads this image drives (FD 144/1-7, SLRD 127, SLWR 128, PKTEND 130, FIFOADR0 131,
# FIFOADR1 132, SLOE 133; FX2 map measured 2026-12-17 for 130/131/133, 132 inferred). 143 (SDA, open
# drain) is monitored through its input buffer.
PADS = ([10, 11, 12, 25, 26, 27, 28] + list(range(31, 43)) + list(range(47, 63)) + list(range(67, 80)) +
        list(range(82, 86)) + [91, 94] + list(range(96, 101)) + list(range(103, 115)) + list(range(119, 127)) +
        [129, 134, 139, 140, 141, 142, 143])
assert len(PADS) == 86 and len(set(PADS)) == 86

# IOE of each pad (pin -> IOC_X, Y, N), from the Quartus 11 fit report (fixed by the package).
# 143 (SDA) is the bidir i2c_sda port.
IOE = {10: (0, 10, 1), 11: (0, 9, 0), 12: (0, 9, 1), 25: (0, 5, 0),
       26: (0, 5, 1), 27: (0, 4, 0), 28: (0, 4, 1), 31: (0, 3, 0), 32: (0, 3, 1), 33: (0, 2, 0), 34: (0, 2,
       1), 35: (0, 1, 0), 36: (0, 1, 1), 37: (2, 0, 1), 38: (2, 0, 0), 39: (4, 0, 1), 40: (4, 0, 0), 41: (6,
       0, 1), 42: (6, 0, 0), 47: (8, 0, 2), 48: (8, 0, 1), 49: (8, 0, 0), 50: (10, 0, 1), 51: (10, 0, 0), 52:
       (12, 0, 2), 53: (12, 0, 1), 54: (12, 0, 0), 55: (16, 0, 2), 56: (16, 0, 1), 57: (16, 0, 0), 58: (18, 0,
       1), 59: (18, 0, 0), 60: (20, 0, 2), 61: (20, 0, 1), 62: (20, 0, 0), 67: (22, 0, 1), 68: (22, 0, 0), 69:
       (24, 0, 1), 70: (24, 0, 0), 71: (26, 0, 1), 72: (26, 0, 0), 73: (27, 1, 1), 74: (27, 1, 0), 75: (27, 2,
       1), 76: (27, 2, 0), 77: (27, 3, 1), 78: (27, 3, 0), 79: (27, 4, 1), 82: (27, 4, 0), 83: (27, 5, 1), 84:
       (27, 5, 0), 85: (27, 7, 1), 91: (27, 7, 0), 94: (27, 8, 1), 96: (27, 8, 0), 97: (27, 9, 1), 98: (27, 9,
       0), 99: (27, 10, 1), 100: (27, 10, 0), 103: (27, 11, 1), 104: (27, 11, 0), 105: (27, 12, 1), 106: (27,
       12, 0), 107: (27, 13, 1), 108: (27, 13, 0), 109: (26, 14, 0), 110: (26, 14, 1), 111: (24, 14, 0), 112:
       (24, 14, 1), 113: (22, 14, 0), 114: (22, 14, 1), 119: (20, 14, 0), 120: (20, 14, 1), 121: (20, 14, 2),
       122: (18, 14, 0), 123: (18, 14, 1), 124: (16, 14, 0), 125: (16, 14, 1), 126: (16, 14, 2), 129: (12, 14,
       2), 133: (8, 14, 1), 134: (8, 14, 2), 139: (6, 14, 0), 140: (6, 14, 1), 141: (4, 14, 0), 142: (4, 14,
       1), 143: (2, 14, 0)}


# Placements that differ from lab_next_to(): found by trial (fpga/pinmon/README.md, "Lint"): with these,
# no pad's input route uses a routing-mux setting the lint's classifier has only seen with other modes.
S1_LOC = {
    50: 'LC_X9_Y1_N3',
    109: 'LC_X24_Y13_N5',
}


def lab_next_to(p):
    """The LE in the LAB next to pad p's IOE (LAB columns X1-X26 without the M4K column X13, rows Y1-Y13)."""
    if p in S1_LOC:
        return S1_LOC[p]
    x, y, n = IOE[p]
    if x == 0: x, n = 1, n + 5             # side IOEs use LEs 5-9 (corner LABs are shared)
    elif x == 27: x, n = 26, n + 5
    elif y == 0: y = 1
    else: y = 13
    return 'LC_X%d_Y%d_N%d' % (x, y, n)


NAMES = {
    47: 'VPO3', 48: 'VPO2', 49: 'VPO4', 50: 'VPO1', 51: 'VPO5', 52: 'VPO0', 53: 'VPO6', 55: 'VPO7',
    54: 'enc?', 56: 'enc?', 58: '?', 60: '?', 62: '?',
    57: 'AC SDATA_OUT', 59: 'AC SDATA_IN', 61: 'AC SYNC',
    100: 'FRAME#', 99: 'IRDY#', 98: 'TRDY#', 97: 'DEVSEL#', 96: 'STOP#',
    111: 'C/BE0#', 94: 'C/BE1#', 91: 'C/BE2#', 75: 'C/BE3#', 125: 'GNT#', 126: 'PAR?',
    67: 'AD0', 68: 'AD1', 85: 'AD15', 109: 'AD22', 110: 'AD23', 112: 'AD24',
    124: 'FLAGD/INTA#', 129: 'PCI PAR (measured 2026-12-17)', 134: 'FX2 PA3',
    139: 'FLAGC', 140: 'FLAGB', 141: 'FLAGA', 142: 'SCL', 143: 'SDA',
}
PCI_CTRL = {75, 91, 94, 96, 97, 98, 99, 100, 111, 125, 126}
PCI = [p for p in PADS if 67 <= p <= 126 and p != 124]
AD = [p for p in PCI if p not in PCI_CTRL]
assert len(PCI) == 43 and len(AD) == 32

GROUPS = [
    # 0: board signals: I2C, FX2 GPIO, flags, the shared video bus (VPO + encoder candidates), AC-link,
    #    then unknown pads
    [142, 143, 35, 134, 124, 129, 141, 140, 139,
     52, 50, 48, 47, 49, 51, 53, 55,                     # VPO0..7
     54, 56, 58, 60, 62, 57, 59, 61,
     10, 11, 12, 25, 26, 27, 28, 31, 32, 33, 34],
    # 1: PCI pads in pin order, first 36
    PCI[:36],
    # 2: the other 7 PCI pads, PCI control in signal order, INTA#, then unknown pads and context
    PCI[36:] + [100, 99, 98, 97, 96, 111, 94, 91, 75, 124] + list(range(35, 43)) +
    [142, 143, 60, 134, 129, 141, 140, 139, 54, 56, 58],
    # 3: the 32 AD candidates in pin order + FRAME#, IRDY#, TRDY#, DEVSEL# (a config cycle at a glance)
    AD + [100, 99, 98, 97],
]
for g in GROUPS:
    assert len(g) == 36, len(g)
    assert all(p in PADS for p in g)


# PCI pads without a pull-up in the pinmon_pu variant: the lint's reference set counts a routing-mux
# bit (F:900:82, set by unrelated routes in some builds) as part of pad 109's pull-up pattern, so a real
# pull-up on 109 never classifies exactly (README.md, "Pull-up variant").
PULLUP_SKIP = [109]


def name(p):
    return 'pin_%03d' % p if p != 143 else 'i2c_sda'


def main():
    idx = {p: i for i, p in enumerate(PADS)}
    v = ['// Generated by gen_pads.py: do not edit.', '// Pad index i = PADS[i] (README.md, "Pads").',
         '`define PINMON_NPADS %d' % len(PADS)]
    vports = ['    input  wire %s,' % name(p) for p in PADS if p != 143]
    v.append('`ifdef PINMON_PORTS')
    v += vports
    v.append('`else')
    v.append('localparam NPADS = %d;' % len(PADS))
    v.append('wire [NPADS-1:0] pads_raw = {%s};' % ', '.join(name(p) for p in reversed(PADS)))
    for gi, g in enumerate(GROUPS):
        v.append('wire [35:0] tgrp%d = {%s};' % (gi, ', '.join('lvl[%d]' % idx[p] for p in reversed(g))))
    v.append('`endif')
    open(os.path.join(HERE, 'pinmon_pads.vh'), 'w').write('\n'.join(v) + '\n')

    q = ['# Generated by gen_pads.py: do not edit. Monitored pads (inputs only).']
    for p in PADS:
        if p != 143:
            q.append('set_location_assignment PIN_%-3d -to %s' % (p, name(p)))
    # The first synchroniser stage of each pad in the LAB next to its IOE: a short, direct route from
    # the pad. With free placement the router sometimes leaves an IOE through its second data output,
    # which the lint's classifier only knows from registered inputs (README, "Lint").
    for i, p in enumerate(PADS):
        q.append('set_location_assignment %s -to s1[%d]' % (lab_next_to(p), i))
    open(os.path.join(HERE, 'pinmon_pads.qsf'), 'w').write('\n'.join(q) + '\n')

    pu = [p for p in PCI if p not in PULLUP_SKIP]
    u = ['# Generated by gen_pads.py: do not edit. Variant pinmon_pu (build.sh pu): weak pull-ups on',
         '# %d PCI pads (not %s, see PULLUP_SKIP), to tell floating lines from pulled-up ones.' % (len(pu), PULLUP_SKIP),
         '# Lint with --pullup %s' % ','.join(map(str, pu))]
    for p in pu:
        u.append('set_instance_assignment -name WEAK_PULL_UP_RESISTOR ON -to %s' % name(p))
    open(os.path.join(HERE, 'pinmon_pullups.qsf'), 'w').write('\n'.join(u) + '\n')

    t = ['// Generated by fpga/pinmon/gen_pads.py: do not edit.']
    t += ['        .%s(pw[%d]),' % (name(p), p) for p in PADS if p != 143]
    open(os.path.join(HERE, '..', 'sim', 'pinmon_tbconn.vh'), 'w').write('\n'.join(t) + '\n')

    m = ['| Index | Pin | Net |', '|---|---|---|']
    for i, p in enumerate(PADS):
        n = NAMES.get(p, '')
        if p in AD and not n:
            n = 'AD (order unknown)'
        m.append('| %d | %d | %s |' % (i, p, n))
    m.append('')
    for gi, g in enumerate(GROUPS):
        m.append('**Group %d** (bit = channel): ' % gi + ', '.join('%d: %d' % (c, p) for c, p in enumerate(g)))
        m.append('')
    rd = os.path.join(HERE, 'README.md')
    txt = open(rd).read()
    a, b = txt.index('<!-- pads begin -->'), txt.index('<!-- pads end -->')
    txt = txt[:a] + '<!-- pads begin -->\n' + '\n'.join(m) + '\n' + txt[b:]
    open(rd, 'w').write(txt)


if __name__ == '__main__':
    main()
