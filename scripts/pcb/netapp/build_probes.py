"""Write probes.json for the net tracer's "Probe plan" panel (open index.html?probe=1).

usage: python3 -I build_probes.py OUTDIR      (then copy index.html + probes.json next to pins.json)

The plan holds only what software cannot settle (docs/handoff/board-unknowns.md: everything else is a
pin-monitor or register experiment there, E1-E9).  Ids are pins.json ids (U4 = EP1C3T144 FPGA,
FX2 = CY7C68013A QFN56, U3 = FW3226, U6 = SAA7113H, U7 = ADV7179, U1 = EMP202) or a reference name
from 'refs'.  'expect': 'beep' / 'open' (the current map predicts it), '?' (record what you find),
'R' (note the resistance).  'result' marks a pair already measured (shown as done, read-only).
'board': which board the probe needs.
"""
import sys, os, json


def pr(a, b, expect, why='', board='700', result=None):
    d = {'a': a, 'b': b, 'expect': expect, 'why': why, 'board': board}
    if result:
        d['result'] = result
    return d


CLK_WHY = ('ADV7179 CLOCK is a chip input: software can only see whether it is LLC (E5); the playout clock data '
           '(video on the FX2 crystal, audio on the SAA7113 crystal) points to an FPGA PLL output, and an '
           'unknown pad cannot be driven to find out. A series resistor (R29, marked 101 = 100 ohm, left of U7) '
           'may sit in the path: read ohms, 0-150 ohm counts as connected')
SYNC_WHY = ('Safety check before E6 (encoder in main mode drives these pins). In the current slave mode they are '
            'inputs, so a pin monitor cannot tell a hard tie to a rail from a pull-up or an FPGA pad. '
            '0-10 ohm = hard tie (then E6 must not run); kilohms = pull resistor, note the value; open = fine')
PA1_WHY = ('FX2 PA1 can only change state with opcode 0c, which stops IFCLK or unconfigures the FPGA, so no pin '
           'monitor can watch it. The photos lose its trace at vias near the FPGA top-left corner (pads 10-12)')

groups = [
    ('1. ADV7179 CLOCK: where does it come from? (700, needed unless E5 shows CLOCK = LLC)', [
        pr('U7:1', 'U4:26', '?', CLK_WHY + ' | U4 26 = PLL1_OUTp, the only PLL output pads of the EP1C3'),
        pr('U7:1', 'U4:27', '?', 'PLL1_OUTn'),
        pr('U7:1', 'U4:17', '?', 'FPGA CLK1 = LLC on the FPGA side of R53'),
        pr('U7:1', 'U6:17', '?', 'SAA7113 LLC pin itself (the decoder side of R53)'),
    ]),
    ('2. ADV7179 HSYNC / FIELD / BLANK: tied to a rail? (700, before E6)', [
        pr('U7:13', 'VAA', 'R', SYNC_WHY),
        pr('U7:13', 'GND', 'R', ''),
        pr('U7:14', 'VAA', 'R', ''),
        pr('U7:14', 'GND', 'R', ''),
        pr('U7:15', 'VAA', 'R', ''),
        pr('U7:15', 'GND', 'R', ''),
    ]),
    ('3. FX2 PA1: only if E1 shows an unknown FPGA pad held low (700)', [
        pr('FX2:34', 'U4:10', '?', PA1_WHY, board='700'),
        pr('FX2:34', 'U4:11', '?', '', board='700'),
        pr('FX2:34', 'U4:12', '?', '', board='700'),
    ]),
    ('Done: measured by the owner 2026-12-17', [
        pr('U4:130', 'FX2:39', 'beep', 'PA6/PKTEND', result='beep'),
        pr('U4:131', 'FX2:37', 'beep', 'PA4/FIFOADR0', result='beep'),
        pr('U4:133', 'FX2:35', 'beep', 'PA2/SLOE', result='beep'),
        pr('U4:129', 'U3:46', 'beep', 'FW3226 PCI_PAR (no pull-up on the board)', result='beep'),
    ]),
]

out = {
    'context': [
        'Board UNPOWERED, 700-USB. Continuity (beep) mode; resistance mode where noted (series resistors, pull resistors).',
        'This list holds only what software cannot settle. Everything else (SAA7113 RTS0/RTS1/RTCO, codec clock, ADV7179 '
        'RESET and pixel bus, FW3226 PERR#/SERR#/ROM, the FX2 PA1 pad if it is on the FPGA at all) is a pin-monitor or register '
        'experiment in docs/handoff/board-unknowns.md (E1-E9). Group 3 is conditional on E1; group 1 on E5.',
        'U7 = ADV7179 (LFCSP-40, pin 1 bottom-left at the index dot, counter-clockwise; U7 21 SCLOCK <-> FPGA 142 is measured, '
        'which confirms the orientation). VAA = U7 pin 2 or 10 (the encoder supply, behind ferrite L5). GND = U7 pin 6, FX2 41 or FPGA 9.',
        'FX2 numbering is QFN56 (pin 1 top side right end, counter-clockwise): PA1 = 34. Click a row to zoom to the pair; '
        'record beep/open (and ohms if not 0). Rows turn green (as expected), red (mismatch) or blue (recorded, no expectation).',
    ],
    'refs': {'GND': ['U7:6', 'FX2:41', 'U4:9'], 'VAA': ['U7:2', 'U7:10'], '3V3': ['FX2:32', 'U4:8']},
    'groups': [{'title': t, 'probes': l} for t, l in groups],
}
d = sys.argv[1] if len(sys.argv) > 1 else '.'
json.dump(out, open(os.path.join(d, 'probes.json'), 'w'), indent=1)
print('wrote', os.path.join(d, 'probes.json'), sum(len(l) for t, l in groups if not t.startswith('Done')), 'probes to do')
