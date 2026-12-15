"""Build pins.json for the net-tracing web app (netapp): every pad of every chip on the 700-USB board with its
coordinate in top.png (50 px/mm), its name (where known) and the suggested partner pads.

usage: python3 -I build_data.py FW322_PINOUT.md OUT.json

Sources: ../chips.py (pad coordinates), the datasheet pin lists summarised below (paraphrased names only),
docs/handoff/fw322-07-pinout.md (FW322 pin names), the bitstream / photo hypotheses of
docs/handoff/fpga-pinout-re.md and board-nets-700usb.md (suggestions).
"""
import sys, os, re, json
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import chips

U4_NAMES = {88: 'TCK', 89: 'TMS', 90: 'TDO', 95: 'TDI', 13: 'DATA0', 14: 'nCONFIG', 20: 'nCEO', 21: 'nCE',
            22: 'MSEL0', 23: 'MSEL1', 24: 'DCLK', 86: 'CONF_DONE', 87: 'nSTATUS', 1: 'IO/INIT_DONE',
            3: 'IO/CLKUSR', 12: 'IO/nCSO', 25: 'IO/ASDO', 143: 'IO/DEV_OE', 144: 'IO/DEV_CLRn',
            16: 'CLK0', 17: 'CLK1', 93: 'CLK2', 92: 'CLK3', 15: 'VCCA_PLL1', 18: 'GNDA_PLL1', 19: 'GNDG_PLL1',
            26: 'IO/PLL1_OUTp', 27: 'IO/PLL1_OUTn'}
for p in (28, 10, 134, 119, 100, 82, 62, 47):
    U4_NAMES[p] = U4_NAMES.get(p, 'IO') + '/DPCLK'
for p in (46, 64, 117, 135):
    U4_NAMES[p] = 'VCCINT'
for p in (8, 29, 44, 66, 81, 102, 115, 137):
    U4_NAMES[p] = 'VCCIO'
for p in (9, 30, 43, 45, 63, 65, 80, 101, 116, 118, 136, 138):
    U4_NAMES[p] = 'GND'

FX2_NAMES = {1: 'RDY0/SLRD', 2: 'RDY1/SLWR', 3: 'AVCC', 4: 'XTALOUT', 5: 'XTALIN', 6: 'AGND', 7: 'AVCC',
             8: 'D+', 9: 'D-', 10: 'AGND', 11: 'VCC', 12: 'GND', 13: 'IFCLK', 14: 'RESERVED', 15: 'SCL', 16: 'SDA',
             17: 'VCC', 26: 'GND', 27: 'VCC', 28: 'GND', 29: 'CTL0/FLAGA', 30: 'CTL1/FLAGB', 31: 'CTL2/FLAGC',
             32: 'VCC', 33: 'PA0/INT0#', 34: 'PA1/INT1#', 35: 'PA2/SLOE', 36: 'PA3/WU2', 37: 'PA4/FIFOADR0',
             38: 'PA5/FIFOADR1', 39: 'PA6/PKTEND', 40: 'PA7/FLAGD/SLCS#', 41: 'GND', 42: 'RESET#', 43: 'VCC',
             44: 'WAKEUP', 53: 'GND', 54: 'CLKOUT', 55: 'VCC', 56: 'GND'}
for i in range(8):
    FX2_NAMES[18 + i] = 'PB%d/FD%d' % (i, i)
    FX2_NAMES[45 + i] = 'PD%d' % i

U6_NAMES = {12: 'VPO7', 13: 'VPO6', 14: 'VPO5', 15: 'VPO4', 17: 'LLC', 19: 'VPO3', 20: 'VPO2', 21: 'VPO1',
            22: 'VPO0', 23: 'SDA', 24: 'SCL', 25: 'RTCO', 26: 'RTS0', 27: 'RTS1', 32: 'XTALI', 40: 'CE'}
U7_NAMES = {1: 'CLOCK', 2: 'VAA', 3: 'P5', 4: 'P6', 5: 'P7', 6: 'GND', 7: 'GND', 8: 'GND', 9: 'GND', 10: 'VAA',
             11: 'GND', 12: 'GND', 13: 'HSYNC#', 14: 'FIELD/VSYNC#', 15: 'BLANK#', 16: 'ALSB', 17: 'GND', 18: 'VAA',
             19: 'GND', 20: 'RESET#', 21: 'SCLOCK', 22: 'SDATA', 23: 'COMP', 24: 'DAC C', 25: 'VAA', 26: 'GND',
             27: 'VAA', 28: 'DAC B', 29: 'DAC A', 30: 'VREF', 31: 'RSET', 32: 'SCRESET/RTC', 33: 'TTXREQ', 34: 'TTX',
             35: 'P0', 36: 'P1', 37: 'P2', 38: 'P3', 39: 'P4', 40: 'GND'}
U1_NAMES = {2: 'XTL-IN', 3: 'XTL-OUT', 5: 'SDATA_OUT', 6: 'BIT_CLK', 8: 'SDATA_IN', 10: 'SYNC', 11: 'RESET#'}


def fw_names(md):
    out = {}
    for line in open(md):
        m = re.match(r'^\|\s*(\d+)\s*\|\s*([^|]+?)\s*\|', line)
        if m and int(m.group(1)) not in out:
            out[int(m.group(1))] = m.group(2).replace('PCI_', '')
    return out


# nets that can legitimately have several partners (shared buses, clocks, I2C, GPIO fan-out): these stay
# suggested even after one connection has been found
MULTI = ({'U6:%d' % p for p in (12, 13, 14, 15, 17, 19, 20, 21, 22)} | {'U4:%d' % p for p in range(47, 57)} |
         {'U4:%d' % p for p in (16, 17, 92, 93, 142, 143)} |
         {'FX2:%d' % p for p in [13, 15, 16, 42] + list(range(45, 53))} |
         {'U7:%d' % p for p in range(1, 41)} | {'ST13:SCL', 'ST13:SDA', 'U1:11', 'U6:40'} |
         {'U4:124', 'U3:6', 'U4:125', 'U4:92', 'U3:11', 'FX2:36', 'FX2:34', 'U4:133', 'U4:134'})   # INTA# also reaches FX2 PA7; PCLK may loop back


def prio(k, chip, nm):
    if k in CRUCIAL:
        return 'crucial'
    if k in LATER or chip in ('U3', 'U7', 'ST5'):
        return 'later'
    return 'done'


def key(c, p):
    return '%s:%s' % (c, p)


PCI_JSON = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'pci_candidates.json')


def pci_candidates():
    """Photo-traced PCI candidates (board-nets-pci-700usb.md): {U3 pin id: ([partner ids], why)}."""
    if not os.path.exists(PCI_JSON):
        return {}, []
    d = json.load(open(PCI_JSON))
    out = {}
    for k, v in d.items():
        if k == 'crucial':
            continue
        ids = [c['to'] for c in v if re.match(r'^(U4|FX2|U3|U1|U6|U7):\d+$', c['to'])]
        txt = '; '.join('%s (%s)' % (c['to'], c['conf']) for c in v)
        out[k] = (ids, 'photo trace: ' + txt)
    return out, d.get('crucial', [])


def suggestions(fw):
    s = {}

    def add(a, bs):
        s.setdefault(a, [])
        for b in bs:
            if b not in s[a]:
                s[a].append(b)
            s.setdefault(b, [])
            if a not in s[b]:
                s[b].append(a)
    u4 = lambda *ps: [key('U4', p) for p in ps]
    for i, p in enumerate([7, 6, 5, 4, 3, 2, 1, 144]):
        add(key('FX2', 18 + i), u4(p))
    add(key('FX2', 13), u4(16))
    for f, p in ((29, 141), (30, 140), (31, 139)):
        add(key('FX2', f), u4(p))
    for f, p in ((1, 127), (2, 128), (35, 132), (36, 134), (37, 130), (38, 131), (39, 129), (34, 133)):
        add(key('FX2', f), u4(p))
    add(key('FX2', 40), u4(*([p for p in range(119, 145) if p not in (135, 136, 137, 138)] + list(range(1, 8)) + [10, 11, 12])))
    for cfg in (13, 14, 24, 86, 87):
        add(key('U4', cfg), [key('FX2', p) for p in list(range(33, 41)) + list(range(45, 53))])
    add(key('FX2', 15), [key('ST13', 'SCL')] + u4(142, 143))
    add(key('FX2', 16), [key('ST13', 'SDA')] + u4(142, 143))
    add(key('ST13', 'SCL'), u4(142, 143))
    add(key('ST13', 'SDA'), u4(142, 143))
    vpo = [12, 13, 14, 15, 19, 20, 21, 22]
    for p in vpo + [25, 26, 27]:
        add(key('U6', p), u4(47, 48, 49, 50, 51, 52, 53, 55, 54, 56))
    add(key('U6', 17), u4(17, 93, 92, 62, 47, 28, 10))
    add(key('U6', 40), [key('FX2', p) for p in range(45, 53)])
    for p in (5, 8, 10, 11):
        add(key('U1', p), u4(57, 59, 61, 58, 60, 143))
    add(key('U1', 6), u4(93, 17, 92, 62))
    for p in range(45, 53):
        add(key('FX2', p), u4(14, 13, 24, 86, 87, 143, 144) + [key('U6', 40), key('U1', 11)])
    add(key('FX2', 40), u4(126, 124, 125, 142))
    for st, p in ((1, 88), (3, 90), (5, 89), (9, 95)):
        add(key('ST5', st), u4(88, 89, 90, 95))
    # PCI: order-preserving guess (fpga-pinout-re.md section 12)
    guess = {'AD[31]': 125, 'AD[30]': 123, 'AD[29]': 122, 'AD[28]': 121, 'AD[27]': 120, 'AD[26]': 119,
             'AD[25]': 114, 'AD[24]': 113, 'CBEN[3]': 112, 'CBEN[2]': 103, 'FRAMEN': 100, 'IRDYN': 99,
             'TRDYN': 98, 'DEVSELN': 97, 'STOPN': 96, 'PAR': 94, 'CBEN[1]': 91, 'CBEN[0]': 75}
    for i, p in enumerate(range(111, 103, -1)):
        guess['AD[%d]' % (23 - i)] = p
    for i, p in enumerate([85, 84, 83, 82, 79, 78, 77, 76]):
        guess['AD[%d]' % (15 - i)] = p
    for i, p in enumerate(range(74, 66, -1)):
        guess['AD[%d]' % (7 - i)] = p
    add(key('U3', 23), u4(111, 75)); add(key('U3', 58), u4(75))
    add(key('U3', 69), u4(67, 68)); add(key('U3', 68), u4(68, 67))
    add(key('U3', 11), [key('FX2', 54), key('FX2', 13)] + u4(125, 92))
    add(key('U3', 7), u4(123)); add(key('U3', 8), u4(122))
    add(key('U4', 142), [key('U6', 24)]); add(key('U4', 143), [key('U6', 23)])
    add(key('ST13', 'SCL'), u4(142) + [key('U6', 24), key('U7', 21)])
    add(key('ST13', 'SDA'), u4(143) + [key('U6', 23), key('U7', 22)])
    add(key('U4', 143), [key('U6', 23), key('U7', 22)])
    traced, _ = pci_candidates()
    for k, (ids, _) in traced.items():
        if ids:
            add(k, ids)
    for n, name in fw.items():
        if key('U3', n) in traced and traced[key('U3', n)][0]:
            continue
        if name in guess:
            g = guess[name]
            near = [q for q in range(g - 2, g + 3) if 67 <= q <= 125 and q not in (80, 81, 101, 102, 115, 116, 117, 118)]
            add(key('U3', n), u4(g, *[q for q in near if q != g]))
        elif name in ('REQN', 'INTAN', 'GNTN', 'PRSTN', 'IDSEL'):
            add(key('U3', n), u4(124, 126) + [key('FX2', p) for p in range(45, 53)])
        elif name == 'PCLK':
            add(key('U3', n), u4(16, 17, 92, 93) + [key('FX2', 13), key('FX2', 54)])
    return s


# What to measure now.  crucial: needed for a first own design and not settled by photos + bitstream;
# later: only for PCI/1394, playout or JTAG work; everything else is settled or safely guessable
# (FX2 FD bus = U4 144,1-7 from photos + bitstream; FX2 strobes/flags/IFCLK measured).
# Decoder/encoder I2C: FPGA 142 = SCL (measured to SAA7113 24 via 50 ohm and to ADV7179 21). The vendor designs
# never drive 142, so the master is the FX2: confirm that the FX2 bus (easy probe point: header ST13) reaches it.
CRUCIAL = {
    'ST13:SCL': 'header SCL (= FX2 SCL) against U4 142 / SAA7113 24, resistance mode (expect tens-hundreds of ohm)',
    'ST13:SDA': 'header SDA (= FX2 SDA) against U4 143 / SAA7113 23 / ADV7179 22',
    'U4:143': 'SDA: against SAA7113 23 and ADV7179 22',
}
# 1394 / PCI: needed so an own 1394 design does not get stuck (fpga-own-design.md 2.8, section 6)
CRUCIAL.update({
    'U3:23': 'PCI C/BE3#: recorded on U4 75; expected U4 111 (between AD24 112 and AD23 110)',
    'U3:58': 'PCI C/BE0#: photos say U4 75 (settles the C/BE3# conflict)',
    'U3:69': 'PCI AD0 read 160k to a plane: probe U3 68/69/70 against U4 67/68',
    'U3:68': 'PCI AD1: expected U4 68 (with the AD0 check)',
    'U3:11': 'PCI clock (-> U4 92): source? FX2 54 CLKOUT, FX2 13 IFCLK or U4 125',
    'U3:7': 'PCI PRST#: FPGA pin (123?) or tied to a reset network? (pin count says not FPGA)',
    'U3:8': 'PCI GNT#: FPGA pin (122?) or tied low? (pin count says not FPGA)',
})
LATER_PCI = {}
_traced, _ = pci_candidates()
LATER = {'U6:25': 'RTCO', 'U6:26': 'RTS0', 'U6:27': 'RTS1', 'U6:40': 'CE (from FX2 PD?)'}
LATER.update(LATER_PCI)
for p in (13, 14, 24, 86, 87):
    LATER['U4:%d' % p] = 'FPGA config pin (only for an own FX2 loader)'
for p in range(1, 11):
    LATER['ST5:%d' % p] = 'JTAG header'


def main(fwmd, out):
    fw = fw_names(fwmd)
    names = {'U4': U4_NAMES, 'FX2': FX2_NAMES, 'U6': U6_NAMES, 'U1': U1_NAMES, 'U3': fw, 'U7': U7_NAMES}
    pins = []
    for chip in ('U4', 'FX2', 'U3', 'U1', 'U6', 'U7'):
        for p, (xy, n) in chips.pins(chip).items():
            nm = names[chip].get(p, 'IO' if chip == 'U4' else '')
            pins.append({'id': key(chip, p), 'chip': chip, 'pin': p, 'name': nm,
                         'x': round(float(xy[0]), 1), 'y': round(float(xy[1]), 1), 'nx': float(n[0]), 'ny': float(n[1]),
                         'multi': key(chip, p) in MULTI, 'prio': prio(key(chip, p), chip, nm), 'why': CRUCIAL.get(key(chip, p), LATER.get(key(chip, p), _traced.get(key(chip, p), ([], ''))[1])),
                         'power': bool(re.match(r'^(VCC|VDD|VSS|Vss|GND|AGND|AVCC|VSSA|VDDA|PLLV|AVDD|DVDD|DVSS|AVSS)', nm))})
    for i in range(1, 11):
        col, row = (i - 1) % 2, (i - 1) // 2
        pins.append({'id': key('ST5', i), 'chip': 'ST5', 'pin': i, 'name': '', 'prio': 'later', 'why': 'JTAG header', 'multi': False, 'x': 3036 + col * 127,
                     'y': 4990 + row * 127, 'nx': -1 if col == 0 else 1, 'ny': 0, 'power': False})
    for nm, x in (('SCL', 360), ('GND', 485), ('3V3', 610), ('SDA', 735)):
        pins.append({'id': key('ST13', nm), 'chip': 'ST13', 'pin': nm, 'name': nm, 'prio': prio(key('ST13', nm), 'ST13', nm), 'why': CRUCIAL.get(key('ST13', nm), ''), 'multi': key('ST13', nm) in MULTI, 'x': x, 'y': 2800,
                     'nx': 0, 'ny': -1, 'power': nm in ('GND', '3V3')})
    # findings from the first continuity session (probe-list.md)
    found = [('FX2:13', 'U4:16', '50 ohm'), ('U4:134', 'FX2:36', ''), ('U4:132', 'FX2:35', ''),
             ('U4:131', 'FX2:38', ''), ('U4:130', 'FX2:37', ''), ('U4:129', 'FX2:39', ''), ('U4:128', 'FX2:2', ''),
             ('U4:127', 'FX2:1', ''), ('FX2:29', 'U4:141', ''), ('FX2:30', 'U4:140', ''), ('FX2:31', 'U4:139', ''),
             ('FX2:34', 'U4:133', '')]
    notes = {'FX2:33': 'goes to the FPGA side of R64'}
    json.dump({'pins': pins, 'suggest': suggestions(fw),
               'found': [{'a': a, 'b': b, 'note': n} for a, b, n in found], 'notes': notes},
              open(out, 'w'))
    print('%d pins -> %s' % (len(pins), out))


if __name__ == '__main__':
    if len(sys.argv) != 3:
        print(__doc__); sys.exit(1)
    main(sys.argv[1], sys.argv[2])
