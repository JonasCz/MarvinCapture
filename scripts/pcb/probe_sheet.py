"""Make the continuity-probe sheet for the 700-USB board: one marked crop of top.png per probe group plus an
overview, and a checklist (probe-list.md) to fill in.

usage (VM or any python3 with opencv + numpy):
  python3 -I probe_sheet.py TOP.png OUTDIR

Pad coordinates come from chips.py (top.png pixels, 50 px/mm).  Marks: red = FPGA (U4) pads, cyan = the
other end, yellow = header pins.  'sweep' means: hold one probe on the cyan pad and run the other along the
listed U4 pads until it beeps.  Use resistance mode where a series resistor (47-100 ohm) is in the path.
"""
import sys, os
import numpy as np
import cv2
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import chips

PITCH_HDR = 127   # 2.54 mm at 50 px/mm
ST5_1 = (3036, 4990)
ST13 = {'SCL': (360, 2800), 'GND': (485, 2800), '3V3': (610, 2800), 'SDA': (735, 2800)}


# pins to try first (the expected partner); all other marked pins are the sweep list
FIRST = {
    'P1': {'U4': [16]},
    'P2': {'U4': [128, 130, 131, 132, 133, 127]},
    'P3': {'U4': [141, 140, 139]},
    'P4': {},
    'P5': {'ST5': [1, 3, 5, 9]},
    'P6': {'U4': [47, 48, 49, 50, 51, 52, 53, 55, 134]},
    'P7': {'U4': [57, 59, 61, 93]},
    'P8': {'U4': [125, 16, 92], 'FX2': [13]},
    'P9': {'U4': [142, 143]},
}


def st5(n):
    col, row = (n - 1) % 2, (n - 1) // 2
    return (ST5_1[0] + col * PITCH_HDR, ST5_1[1] + row * PITCH_HDR)


# EP1C3T144 power/ground pins (never sweep them)
U4_POWER = {8, 9, 15, 18, 19, 29, 30, 43, 44, 45, 46, 63, 64, 65, 66, 80, 81, 101, 102, 115, 116, 117, 118,
            135, 136, 137, 138}


def rng(a, b):
    return list(range(a, b + 1))


def urng(a, b):
    """U4 pin range without power/ground pins."""
    return [p for p in range(a, b + 1) if p not in U4_POWER]


# id, title, [(chip, [pins])...] U4 pads red, others cyan; headers as ('ST5', [n]) / ('ST13', [names]); text
PROBES = [
    ('P1', 'IFCLK: FX2 13 <-> U4 16 (CLK0)', [('FX2', [13]), ('U4', [16, 17, 92, 93])],
     'beep FX2 13 against U4 16. If no beep, sweep U4 17, 92, 93 (the other clock pins).'),
    ('P2', 'FX2 strobes -> U4 127..133', [('FX2', [1, 2, 35, 36, 37, 38, 39]), ('U4', urng(127, 133))],
     'for each FX2 pin 1 (SLRD), 2 (SLWR), 35 (SLOE), 36 (PA3), 37 (FIFOADR0), 38 (FIFOADR1), 39 (PKTEND): '
     'sweep U4 127..133, note which beeps (or none).'),
    ('P3', 'FX2 flags / PA lines -> U4 corner', [('FX2', [29, 30, 31, 33, 34, 40]), ('U4', urng(134, 144) + urng(1, 10))],
     'for FX2 29 (FLAGA, expect U4 141), 30 (FLAGB, expect 140), 31 (FLAGC), 33 (PA0), 34 (PA1), 40 (FLAGD): '
     'sweep U4 134..144 and 1..10.'),
    ('P4', 'FPGA config pins -> FX2', [('U4', [13, 14, 24, 86, 87]), ('FX2', rng(1, 56))],
     'for U4 13 (DATA0), 14 (nCONFIG), 24 (DCLK), 86 (CONF_DONE), 87 (nSTATUS): sweep all FX2 pins '
     '(QFN: touch the pad edge just outside the body). Note any that go elsewhere (pull-up resistor?).'),
    ('P5', 'JTAG U4 <-> ST5', [('U4', [88, 89, 90, 95]), ('ST5', rng(1, 10))],
     'for U4 88 (TCK), 89 (TMS), 90 (TDO), 95 (TDI): find the ST5 pin. Also: is ST5 pin 4 at 3.3 V / '
     'which ST5 pins are GND (beep against a ground pad)?'),
    ('P6', 'SAA7113 video bus -> U4', [('U6', [12, 13, 14, 15, 17, 19, 20, 21, 22, 25, 26, 27]), ('U4', urng(37, 62) + [134])],
     'resistance mode (47 ohm packs RN5/RN6 and R53 in series). For U6 pins 12-15 (VPO7-4), 19-22 (VPO3-0), '
     '17 (LLC), 25-27 (RTCO, RTS0, RTS1): sweep U4 37..62 and 134; note the reading.'),
    ('P7', 'EMP202 AC-link -> U4', [('U1', [5, 6, 8, 10, 11]), ('U4', urng(37, 72) + urng(73, 108))],
     'resistance mode (series resistors below U1). For U1 5 (SDATA_OUT), 6 (BIT_CLK), 8 (SDATA_IN), '
     '10 (SYNC), 11 (RESET#): sweep U4 37..72 first (expected 57/59/61), then 73..108 (93 = CLK2).'),
    ('P8', 'FW3226 PCI spot checks', [('U3', [11, 13, 30, 46, 60, 69]), ('U4', urng(67, 126) + [16, 17, 92, 93]), ('FX2', [13])],
     'U3 11 (PCI clock): sweep U4 16/17/92/93 and FX2 13. U3 13, 30, 46, 60, 69: sweep U4 67..126 '
     '(the guess maps U3 13..69 onto U4 125..67 in reverse order). Three hits validate the whole PCI table.'),
    ('P9', 'I2C header ST13 -> U4 / FX2', [('ST13', ['SCL', 'SDA']), ('U4', [142, 143]), ('FX2', [15, 16])],
     'ST13 SCL and SDA against U4 142, 143 and FX2 15 (SCL), 16 (SDA).'),
]


def compact(pl):
    if not all(isinstance(x, int) for x in pl):
        return ', '.join(map(str, pl))
    out, a = [], None
    for x in sorted(set(pl)) + [None]:
        if a is None:
            a = b = x
        elif x is not None and x == b + 1:
            b = x
        else:
            out.append(str(a) if a == b else '%d-%d' % (a, b))
            a = b = x
    return ', '.join(out)


def pt(chip, p):
    if chip == 'ST5':
        return st5(p)
    if chip == 'ST13':
        return ST13[p]
    return tuple(chips.pins(chip)[p][0])


def draw(img, probes, scale=1.0, labels=True):
    for chip, pl in probes:
        col = (0, 0, 255) if chip == 'U4' else (0, 255, 255) if chip in ('ST5', 'ST13') else (255, 255, 0)
        for p in pl:
            x, y = pt(chip, p)
            c = (int(x * scale), int(y * scale))
            cv2.circle(img, c, max(3, int(9 * scale)), col, max(1, int(2 * scale)))
            if labels:
                n = chips.pins(chip)[p][1] if chip not in ('ST5', 'ST13') else np.array((0, -1.0))
                o = (int(c[0] + n[0] * 22 * scale - 10), int(c[1] + n[1] * 22 * scale + 5))
                cv2.putText(img, str(p), o, cv2.FONT_HERSHEY_SIMPLEX, 0.45, col, 1, cv2.LINE_AA)


def main(top, out):
    os.makedirs(out, exist_ok=True)
    img = cv2.imread(top)
    md = ['# 700-USB continuity probes', '', 'Board unpowered. Marks: red = FPGA U4 pads, cyan = other chip, '
          'yellow = header; a green ring = try that pin first, then sweep the other numbered pins. Images: P*.jpg (crops of top.png), overview.jpg.', '',
          '| Probe | Test | Result (pin that beeps / ohms) |', '|---|---|---|']
    ov = cv2.resize(img, None, fx=0.3, fy=0.3, interpolation=cv2.INTER_AREA)
    for pid, title, probes, text in PROBES:
        pts = np.array([pt(c, p) for c, pl in probes for p in pl], float)
        x0, y0 = (pts.min(0) - 220).astype(int).clip(0)
        x1, y1 = (pts.max(0) + 220).astype(int)
        crop = img[y0:y1, x0:x1].copy()
        s = min(1.0, 2400.0 / max(crop.shape[:2]))
        crop = cv2.resize(crop, None, fx=s, fy=s, interpolation=cv2.INTER_AREA) if s < 1 else crop
        shifted = [(c, pl) for c, pl in probes]
        # draw in crop coordinates
        for chip, pl in shifted:
            for p in pl:
                x, y = pt(chip, p)
                cx, cy = (x - x0) * s, (y - y0) * s
                col = (0, 0, 255) if chip == 'U4' else (0, 255, 255) if chip in ('ST5', 'ST13') else (255, 255, 0)
                cv2.circle(crop, (int(cx), int(cy)), 9, col, 2)
                if p in FIRST.get(pid, {}).get(chip, []):
                    cv2.circle(crop, (int(cx), int(cy)), 14, (0, 255, 0), 2)
                n = chips.pins(chip)[p][1] if chip not in ('ST5', 'ST13') else np.array((0, -1.0))
                k = 0 if not isinstance(p, int) else p % 3           # stagger labels on fine-pitch rows
                d = 30 + 30 * k
                tx, ty = int(cx + n[0] * d), int(cy + n[1] * d)
                cv2.line(crop, (int(cx + n[0] * 10), int(cy + n[1] * 10)), (tx, ty), col, 1, cv2.LINE_AA)
                (w, h), _ = cv2.getTextSize(str(p), cv2.FONT_HERSHEY_SIMPLEX, 0.6, 2)
                org = (tx - w // 2 + int(n[0] * w // 2), ty + h // 2 + int(n[1] * h // 2))
                cv2.putText(crop, str(p), org, cv2.FONT_HERSHEY_SIMPLEX, 0.6, (0, 0, 0), 5, cv2.LINE_AA)
                cv2.putText(crop, str(p), org, cv2.FONT_HERSHEY_SIMPLEX, 0.6, col, 2, cv2.LINE_AA)
        legend = 'green ring = try first; other numbered pins = sweep list'
        cv2.putText(crop, legend, (20, 80), cv2.FONT_HERSHEY_SIMPLEX, 0.7, (0, 0, 0), 6, cv2.LINE_AA)
        cv2.putText(crop, legend, (20, 80), cv2.FONT_HERSHEY_SIMPLEX, 0.7, (0, 255, 0), 2, cv2.LINE_AA)
        cv2.putText(crop, '%s  %s' % (pid, title), (20, 40), cv2.FONT_HERSHEY_SIMPLEX, 1.0, (0, 0, 0), 8, cv2.LINE_AA)
        cv2.putText(crop, '%s  %s' % (pid, title), (20, 40), cv2.FONT_HERSHEY_SIMPLEX, 1.0, (255, 255, 255), 2, cv2.LINE_AA)
        cv2.imwrite(os.path.join(out, '%s.jpg' % pid), crop, [cv2.IMWRITE_JPEG_QUALITY, 90])
        draw(ov, probes, 0.3, labels=False)
        c = (pts.mean(0) * 0.3).astype(int)
        cv2.putText(ov, pid, (int(c[0]), int(c[1])), cv2.FONT_HERSHEY_SIMPLEX, 1.0, (255, 255, 255), 3, cv2.LINE_AA)
        first = '; '.join('%s %s' % (c, ', '.join(map(str, v))) for c, v in FIRST.get(pid, {}).items())
        sweep = '; '.join('%s %s' % (c, compact(pl)) for c, pl in probes)
        md.append('| %s | **%s**: %s<br>Try first: %s<br>Marked (sweep): %s | |' % (pid, title, text, first or '-', sweep))
    cv2.imwrite(os.path.join(out, 'overview.jpg'), ov, [cv2.IMWRITE_JPEG_QUALITY, 88])
    open(os.path.join(out, 'probe-list.md'), 'w').write('\n'.join(md) + '\n')
    print('wrote', out)


if __name__ == '__main__':
    if len(sys.argv) != 3:
        print(__doc__); sys.exit(1)
    main(sys.argv[1], sys.argv[2])
