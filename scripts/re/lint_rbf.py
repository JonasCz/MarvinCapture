#!/usr/bin/env python3
"""Safety lint for our own FPGA images (own-bitstreams-plan.md, phase 0).

usage (on the Mac; the classifier runs in the OrbStack VM "re"):
  python3 scripts/re/lint_rbf.py IMAGE.rbf --allow PINS --drive NAME [--od PINS] [--pullup PINS]
                                 [--tristate PINS] [--fit FIT.rpt] [--table DRIVE-TABLE]

  PINS is a comma list, e.g. --allow 1,2,3,4,5,6,7,144,127,128,130,131,132 --od 143
  NAME is the image's entry in the drive table (scripts/re/drive-table.txt), e.g. --drive acap30

Two independent gates; both must pass.

1. Bitstream gate: `solve_coded.py classify ~/fpga/dbx.json IMAGE.rbf`. A pad outside --allow/--od must
   classify, with an exact match, as U (unused), I (input) or R (registered input); P (input with weak
   pull-up) only for pads in --pullup. Plus drive + slew from the bitstream (rbf_drive.py with
   docs/handoff/fpga-re-data/drive-bits.json): every pad with an output buffer must have the drive and
   slew the table gives for it (24mA fast if the table does not list it).
2. Fit-report gate (IMAGE's Quartus .fit.rpt, default: next to the .rbf, same base name): every output
   or bidir pin must be in --allow or --od; every --od pin must be open drain; no pin has bus hold; a weak
   pull-up only on --pullup pads; in the "All Package Pins" table no pad outside the lists is an output
   or bidir; every --tristate pad (allowed pads that must never be driven permanently, e.g. PCI) has an
   output enable: "Output Enable Register" = yes or a non-empty "Output Enable Source" (or is an input).
   Drive strength and slew: every output or bidir pad has the "Current Strength" and "Slow Slew Rate"
   the drive table gives for the image (--drive NAME); a pad the table does not list must be at the
   Quartus default, 24mA fast.

Drive-strength rule: phase 0 found that 4 mA on FD / FIFOADR breaks the FIFO interface; round 11
(2026-12-18) found that the AC'97 SDATA_OUT at 24 mA fast couples onto LLC (pad 17) on the 500. Since
2026-12-19 (owner) every image follows a per-bus table backed by what the vendor bitstreams use
(docs/handoff/crosstalk-audit.md sections 7-8): FD / FIFO strobes 24 mA (fast at 48 MHz, slow at 30 MHz),
PCI 24 mA fast, VPO and AC-link 4 mA slow, SDA 4 mA slow. The table is data
(scripts/re/drive-table.txt), the .qsf assignments are generated from it (drive_table.py qsf), and this
lint checks that Quartus applied exactly that and nothing else.

On success it writes IMAGE.rbf.lint:
  line 1: CRC-32 of the image (lowercase hex), line 2: allow=..., line 3: od=..., line 4: pullup=...
The host tool checks it before loading. Exit 0 = pass, 1 = fail, 2 = usage / tool error.
"""
import os, re, subprocess, sys, zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import drive_table                      # noqa: E402  (scripts/re)

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DRIVE_BITS = os.path.join(REPO, 'docs', 'handoff', 'fpga-re-data', 'drive-bits.json')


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


def norm_current(cs):
    """Quartus' "Current Strength" text as '4mA' ... '24mA' ("MINIMUM CURRENT" = 4mA)."""
    c = cs.lower().replace(' ', '')
    if 'minimum' in c:
        return '4mA'
    return c.replace('ma', 'mA') if re.fullmatch(r'\d+ma', c) else (cs or '?')


def drive_gate(rbf, want, errs):
    """Bitstream side of the drive rule: decode drive + slew of every pad with an output buffer."""
    import rbf_drive
    db = rbf_drive.json.load(open(DRIVE_BITS))
    n = 0
    for pin, x in sorted(rbf_drive.decode_image(db, rbf).items()):
        if not x['drv']:
            continue
        n += 1
        exp = want.get(pin, drive_table.DEFAULT)
        if (x['drive'], x['slew']) != exp:
            errs.append('bitstream: pad %d drives %s %s, the drive table says %s %s' % (pin, x['drive'], x['slew'], *exp))
    return n


def fit_gate(rpt, allow, od, pullup, errs, tristate=frozenset(), want=None):
    if not os.path.exists(rpt):
        errs.append('fit report missing: %s' % rpt)
        return
    found = set()
    ts_ok = set()
    want = want or {}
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
                cur = norm_current(r.get('Current Strength', ''))
                ss = r.get('Slow Slew Rate', '?')
                slew = {'yes': 'slow', 'no': 'fast'}.get(ss, '?' + ss)
                exp = want.get(pin, drive_table.DEFAULT)
                if (cur, slew) != exp:
                    errs.append('fit: pad %d (%s) drives %s %s, the drive table says %s %s%s' % (
                        pin, name, cur, slew, exp[0], exp[1], '' if pin in want else ' (not in the table: default)'))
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
    for t in ('Input Pins', 'All Package Pins'):
        if t not in found:
            errs.append('fit: table "%s" not found in %s' % (t, rpt))


def main(argv):
    if len(argv) < 2 or argv[1].startswith('-'):
        print(__doc__)
        return 2
    rbf = os.path.abspath(argv[1])
    opt = {'--allow': '', '--od': '', '--pullup': '', '--tristate': '', '--drive': '', '--fit': '', '--table': ''}
    a = argv[2:]
    while a:
        if a[0] not in opt or len(a) < 2:
            print(__doc__)
            return 2
        opt[a[0]], a = a[1], a[2:]
    allow, od, pullup = pins(opt['--allow']), pins(opt['--od']), pins(opt['--pullup'])
    tristate = pins(opt['--tristate'])
    if not allow:
        print('--allow is required')
        return 2
    if not opt['--drive']:
        print('--drive NAME (the entry of the image in the drive table) is required')
        return 2
    try:
        want = drive_table.load(opt['--table'] or None).image(opt['--drive'])
    except (KeyError, ValueError) as e:
        print('drive table: %s' % e)
        return 2
    rpt = opt['--fit'] or re.sub(r'\.rbf$', '.fit.rpt', rbf)
    data = open(rbf, 'rb').read()
    errs = []
    if len(data) != 78422:
        errs.append('%s is %d bytes, not 78,422' % (rbf, len(data)))
    seen = classify_gate(rbf, set(allow), set(od), set(pullup), errs)
    ndrv = drive_gate(rbf, want, errs)
    fit_gate(rpt, set(allow), set(od), set(pullup), errs, set(tristate), want)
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
    nd = {}
    for p, v in want.items():
        nd.setdefault('%s %s' % v, []).append(p)
    print('PASS: %s (%d pads classified, %d output drivers decoded, fit report checked; allow %s, od %s, pullup %s%s; '
          'drive table %s: %s); wrote %s (crc %s)' % (
        os.path.basename(rbf), seen, ndrv, j(allow), j(od) or '-', j(pullup) or '-',
        (', tristate ' + j(tristate)) if tristate else '', opt['--drive'],
        '; '.join('%s %s' % (k, j(sorted(v))) for k, v in sorted(nd.items())), os.path.basename(lint), crc))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
