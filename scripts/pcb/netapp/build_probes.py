"""Write probes.json for the net tracer's "Probe plan" panel (open index.html?probe=1).

usage: python3 -I build_probes.py OUTDIR      (then copy index.html + probes.json next to pins.json)

Pairs are FPGA U4 (EP1C3T144) pad vs FX2 (CY7C68013A, QFN56 numbering) pin.  'expect' is what the CURRENT pin
map (docs/handoff/fpga-own-design.md 2.2/2.3) predicts: 'beep' or 'open'.
"""
import sys, os, json

FX2 = {1: 'RDY0/SLRD', 2: 'RDY1/SLWR', 33: 'PA0', 34: 'PA1', 35: 'PA2/SLOE', 36: 'PA3', 37: 'PA4/FIFOADR0',
       38: 'PA5/FIFOADR1', 39: 'PA6/PKTEND', 40: 'PA7/FLAGD'}
U4 = [124, 127, 128, 129, 130, 131, 132, 133, 134]
MAP = {124: 40, 127: 1, 128: 2, 129: 39, 130: 37, 131: 38, 132: 35, 133: 34, 134: 36}   # current map


def pair(u, f, why=''):
    return {'a': 'U4:%d' % u, 'b': 'FX2:%d' % f, 'expect': 'beep' if MAP[u] == f else 'open', 'why': why}


groups = [
    ('1. FPGA 130 (our FIFOADR0)', [pair(130, f) for f in (37, 38, 39)]),
    ('2. FPGA 131 (our FIFOADR1)', [pair(131, f) for f in (37, 38, 39)]),
    ('3. FPGA 129 (our PKTEND)', [pair(129, f) for f in (37, 38, 39)]),
    ('4. FPGA 133 (PA1, reads steady 1)', [pair(133, f) for f in (34, 35)]),
    ('5. FPGA 132 (SLOE)', [pair(132, 35)]),
]
done = {(p['a'], p['b']) for _, l in groups for p in l}
pulls = []
for u in (130, 131):
    pulls.append({'a': 'U4:%d' % u, 'b': 'GND', 'expect': 'R', 'why': 'resistance to any ground (e.g. U4:9, FX2:41): a pull-down shows kilohms; note the value'})
    pulls.append({'a': 'U4:%d' % u, 'b': '3V3', 'expect': 'R', 'why': 'resistance to 3.3 V (FX2:32 VCC or U4:8 VCCIO): a pull-up shows kilohms; note the value'})
groups.append(('6. Pull resistors on 130 / 131', pulls))
rest = []
for u in U4:
    for f in FX2:
        if ('U4:%d' % u, 'FX2:%d' % f) not in done:
            rest.append(pair(u, f))
groups.append(('7. The rest of the matrix (9 FPGA pads x 10 FX2 pins)', rest))

out = {
    'context': [
        'Board UNPOWERED. Multimeter in continuity (beep) mode; resistance mode where a series resistor (47-100 ohm) may sit in the path.',
        'Why: our image drives FPGA 130 (mapped FX2 PA4/FIFOADR0, pin 37) and 131 (PA5/FIFOADR1, pin 38). On hardware the FX2 ignores 130; 131 high selects an endpoint that swallows data; '
        '129 (PA6/PKTEND, pin 39) and 133 (PA1, pin 34) read a steady 1 although the firmware drives PA1 low. Suspect: the net list for 127-133 is wrong (the trace group fans out at the FPGA; board-nets-700usb.md rates the per-pin order "low").',
        'FX2 numbering is QFN56 (CY7C68013A-56LFXC, 0.5 mm pitch, 14 pins per side; pin 1 top side right end, counter-clockwise; datasheet 38-08032 Table 11 / QFN pin diagram): '
        'SLRD 1, SLWR 2, PA0 33, PA1 34, PA2 35, PA3 36, PA4 37, PA5 38, PA6 39, PA7 40, VCC 32, GND 41. SSOP56 numbering differs (PA0 = 40 ... PA5 = 45, SLRD = 8, SLWR = 9): do not use it.',
        'Probe a pad on the QFN pin itself or its trace stub; hold one lead on the FPGA pad and touch the listed FX2 pins in turn. Record "beep" or "open" (and ohms if not 0), then the row turns green (as expected) or red (mismatch).',
    ],
    'fx2_names': {str(k): v for k, v in FX2.items()},
    'refs': {'GND': ['FX2:41', 'U4:9'], '3V3': ['FX2:32', 'U4:8']},
    'groups': [{'title': t, 'probes': l} for t, l in groups],
}
d = sys.argv[1] if len(sys.argv) > 1 else '.'
json.dump(out, open(os.path.join(d, 'probes.json'), 'w'), indent=1)
print('wrote', os.path.join(d, 'probes.json'), sum(len(l) for _, l in groups), 'probes')
