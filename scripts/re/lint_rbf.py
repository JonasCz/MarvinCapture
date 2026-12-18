#!/usr/bin/env python3
"""Safety lint for our own FPGA images (own-bitstreams-plan.md, phase 0).

usage (on the Mac; the classifier runs in the OrbStack VM "re"):
  python3 scripts/re/lint_rbf.py IMAGE.rbf --allow PINS [--od PINS] [--pullup PINS] [--tristate PINS]
                                 [--lowdrive PINS] [--fit FIT.rpt]

  PINS is a comma list, e.g. --allow 1,2,3,4,5,6,7,144,127,128,130,131,132 --od 143

Two independent gates; both must pass.

1. Bitstream gate: `solve_coded.py classify ~/fpga/dbx.json IMAGE.rbf`. A pad outside --allow/--od must
   classify, with an exact match, as U (unused), I (input) or R (registered input); P (input with weak
   pull-up) only for pads in --pullup.
2. Fit-report gate (IMAGE's Quartus .fit.rpt, default: next to the .rbf, same base name): every output
   or bidir pin must be in --allow or --od; every --od pin must be open drain; no pin has bus hold; a weak
   pull-up only on --pullup pads; in the "All Package Pins" table no pad outside the lists is an output
   or bidir; every --tristate pad (allowed pads that must never be driven permanently, e.g. PCI) has an
   output enable: "Output Enable Register" = yes or a non-empty "Output Enable Source" (or is an input).
   Drive strength: every output or bidir pad drives at 24 mA ("Current Strength" 24mA), except the pads
   in --lowdrive, which must be at minimum current. --lowdrive may only name the AC-link outputs 57
   (SDATA_OUT) and 61 (SYNC) (LOWDRIVE_OK).

Drive-strength rule (rule change 2026-12-18, hardware round 11): "outputs at 24 mA only" came from
phase 0, where minimum current (4 mA) on FD / FIFOADR (48 MHz IFCLK bus into the FX2) broke the FIFO
interface. On the 500 the AC'97 SDATA_OUT at 24 mA couples onto the LLC input (pad 17) and glitches the
LLC clock; at minimum current it does not (docs/handoff/acap-image.md section 12, round 11). The AC-link
is slow (BIT_CLK 12.288 MHz, one CMOS load through 100 ohm), so 4 mA is ample there. Hence: exactly pads
57 and 61 may (and in acap / araw / aplay, via --lowdrive, must) be at minimum current; every other
output stays at 24 mA.

On success it writes IMAGE.rbf.lint:
  line 1: CRC-32 of the image (lowercase hex), line 2: allow=..., line 3: od=..., line 4: pullup=...
The host tool checks it before loading. Exit 0 = pass, 1 = fail, 2 = usage / tool error.
"""
import os, re, subprocess, sys, zlib

# the only pads that may drive at minimum current (AC-link SDATA_OUT, SYNC; see the docstring)
LOWDRIVE_OK = frozenset({57, 61})
DRIVE_STD = '24mA'

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def pins(s):
    return sorted({int(x) for x in s.split(',') if x.strip()}) if s else []


def sh(s):
    return "'" + s.replace("'", "'\\''") + "'"


def classify_gate(rbf, allow, od, pullup, errs):
    cmd = 'cd %s && python3 -I scripts/re/solve_coded.py classify ~/fpga/dbx.json %s' % (sh(REPO), sh(rbf))
    r = subprocess.run(['orb', '-m', 're', 'bash', '-c', cmd], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(print(r.stdout + r.stderr) or 2)
    seen = 0
    for line in r.stdout.splitlines():
        m = re.match(r'\s+PIN_(\d+)\s+(\S)\s', line)
        if not m:
            continue
        seen += 1
        pin, mode = int(m.group(1)), m.group(2)
        if pin in allow or pin in od:
            continue
        ok = set('UIR') | (set('P') if pin in pullup else set())
        if mode not in ok or 'NO EXACT MATCH' in line:
            errs.append('bitstream: ' + line.strip())
    if seen < 90:
        errs.append('bitstream: classifier listed only %d pads' % seen)
    return seen


def tables(rpt):
    """Yield (table title, list of row dicts) for the pin tables of a Quartus fit report."""
    lines = open(rpt, errors='replace').read().splitlines()
    i = 0
    while i < len(lines):
        m = re.match(r';\s*(Input Pins|Output Pins|Bidir Pins|All Package Pins)\s*;', lines[i])
        if not m:
            i += 1
            continue
        title, i = m.group(1), i + 1
        while i < len(lines) and not lines[i].startswith('; '):
            i += 1
        head = [c.strip() for c in lines[i].strip().strip(';').split(';')]
        i += 1
        rows = []
        while i < len(lines) and (lines[i].startswith('+') or lines[i].startswith('; ')):
            if lines[i].startswith('; '):
                rows.append(dict(zip(head, [c.strip() for c in lines[i].strip().strip(';').split(';')])))
            elif rows:
                break
            i += 1
        yield title, rows


def is_min_current(cs):
    """Quartus' "Current Strength" text for the "MINIMUM CURRENT" setting."""
    c = cs.lower().replace(' ', '')
    return 'minimum' in c or c == '4ma'


def fit_gate(rpt, allow, od, pullup, errs, tristate=frozenset(), lowdrive=frozenset()):
    if not os.path.exists(rpt):
        errs.append('fit report missing: %s' % rpt)
        return
    found = set()
    ts_ok = set()
    low_ok = set()
    for title, rows in tables(rpt):
        found.add(title)
        for r in rows:
            if title == 'All Package Pins':
                loc = r.get('Location', '')
                m = re.match(r'(?:PIN_)?(\d+)$', loc)
                if not m:
                    continue
                pin, d = int(m.group(1)), r.get('Dir.', '').lower()
                if r.get('Pin Name/Usage', '')[:1] in '^#~':   # dedicated config/JTAG pins
                    continue
                if d in ('output', 'bidir') and pin not in allow and pin not in od:
                    errs.append('fit: pad %d is %s (%s)' % (pin, d, r.get('Pin Name/Usage')))
                continue
            try:
                pin = int(r.get('Pin #', ''))
            except ValueError:
                continue
            name = r.get('Name')
            if title in ('Output Pins', 'Bidir Pins') and pin not in allow and pin not in od:
                errs.append('fit: %s %d (%s) is not allowed to drive' % (title[:-5].lower(), pin, name))
            if pin in od and r.get('Open Drain', 'no') != 'yes':
                errs.append('fit: pad %d (%s) must be open drain' % (pin, name))
            if r.get('Bus Hold', 'no') != 'no':
                errs.append('fit: pad %d (%s) has bus hold' % (pin, name))
            if r.get('Weak Pull Up', 'Off') != 'Off' and pin not in pullup:
                errs.append('fit: pad %d (%s) has a weak pull-up' % (pin, name))
            if title in ('Output Pins', 'Bidir Pins'):
                cs = r.get('Current Strength', '')
                if pin in lowdrive:
                    low_ok.add(pin)
                    if not is_min_current(cs):
                        errs.append('fit: pad %d (%s) must be at minimum current, is %s' % (pin, name, cs or '?'))
                elif cs.replace(' ', '') != DRIVE_STD:
                    errs.append('fit: pad %d (%s) drives at %s, not %s' % (pin, name, cs or '?', DRIVE_STD))
            if title in ('Output Pins', 'Bidir Pins') and pin in tristate:
                oer = r.get('Output Enable Register', 'no') == 'yes'
                src = r.get('Output Enable Source', '-') not in ('', '-')
                ts_ok.add(pin)
                if not (oer or src):
                    errs.append('fit: pad %d (%s) must be tri-statable but has no output enable' % (pin, name))
            elif title == 'Input Pins' and pin in tristate:
                ts_ok.add(pin)   # an input never drives
    for pin in sorted(set(tristate) - ts_ok):
        errs.append('fit: --tristate pad %d not found in the pin tables' % pin)
    for pin in sorted(set(lowdrive) - low_ok):
        errs.append('fit: --lowdrive pad %d is not an output in the pin tables' % pin)
    for t in ('Input Pins', 'All Package Pins'):
        if t not in found:
            errs.append('fit: table "%s" not found in %s' % (t, rpt))


def main(argv):
    if len(argv) < 2 or argv[1].startswith('-'):
        print(__doc__)
        return 2
    rbf = os.path.abspath(argv[1])
    opt = {'--allow': '', '--od': '', '--pullup': '', '--tristate': '', '--lowdrive': '', '--fit': ''}
    a = argv[2:]
    while a:
        if a[0] not in opt or len(a) < 2:
            print(__doc__)
            return 2
        opt[a[0]], a = a[1], a[2:]
    allow, od, pullup = pins(opt['--allow']), pins(opt['--od']), pins(opt['--pullup'])
    tristate, lowdrive = pins(opt['--tristate']), pins(opt['--lowdrive'])
    if not allow:
        print('--allow is required')
        return 2
    if set(lowdrive) - LOWDRIVE_OK:
        print('--lowdrive may only name pads %s' % ','.join(map(str, sorted(LOWDRIVE_OK))))
        return 2
    rpt = opt['--fit'] or re.sub(r'\.rbf$', '.fit.rpt', rbf)
    data = open(rbf, 'rb').read()
    errs = []
    if len(data) != 78422:
        errs.append('%s is %d bytes, not 78,422' % (rbf, len(data)))
    seen = classify_gate(rbf, set(allow), set(od), set(pullup), errs)
    fit_gate(rpt, set(allow), set(od), set(pullup), errs, set(tristate), set(lowdrive))
    lint = rbf + '.lint'
    if errs:
        if os.path.exists(lint):
            os.remove(lint)
        print('FAIL: %s' % os.path.basename(rbf))
        for e in errs:
            print('  ' + e)
        return 1
    crc = '%08x' % (zlib.crc32(data) & 0xffffffff)
    j = lambda l: ','.join(map(str, l))
    open(lint, 'w').write('%s\nallow=%s\nod=%s\npullup=%s\n' % (crc, j(allow), j(od), j(pullup)))
    print('PASS: %s (%d pads classified, fit report checked; allow %s, od %s, pullup %s%s%s); wrote %s (crc %s)' % (
        os.path.basename(rbf), seen, j(allow), j(od) or '-', j(pullup) or '-',
        (', tristate ' + j(tristate)) if tristate else '',
        (', minimum current ' + j(lowdrive)) if lowdrive else '', os.path.basename(lint), crc))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
