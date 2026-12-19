#!/usr/bin/env python3
"""Safety lint for our own FPGA images (own-bitstreams-plan.md, phase 0).

usage (on the Mac or the build host; the classifier runs locally with this Python, which needs numpy):
  python3 scripts/re/lint_rbf.py IMAGE.rbf --allow PINS --drive NAME [--od PINS] [--pullup PINS]
                                 [--tristate PINS] [--fit FIT.rpt] [--table DRIVE-TABLE]

  PINS is a comma list, e.g. --allow 1,2,3,4,5,6,7,144,127,128,130,131,132 --od 143
  NAME is the image's entry in the drive table (scripts/re/drive-table.txt), e.g. --drive acap30

Two independent gates; both must pass.

1. Bitstream gate: `solve_coded.py classify docs/handoff/fpga-re-data/dbx.json IMAGE.rbf`. A pad outside --allow/--od must
   classify, with an exact match, as U (unused), I (input) or R (registered input); P (input with weak
   pull-up) only for pads in --pullup. Plus drive + slew from the bitstream (rbf_drive.py with
   docs/handoff/fpga-re-data/drive-bits.json): every pad with an output buffer must have the drive and
   slew the table gives for it. The decoded set of pads with an output buffer must equal the fit
   report's Output + Bidir pads (so this gate cannot pass with nothing decoded) and lie within --allow
   + --od.
2. Fit-report gate (IMAGE's Quartus .fit.rpt, default: next to the .rbf, same base name): every output
   or bidir pin must be in --allow or --od; every --od pin must be open drain; no pin has bus hold; a weak
   pull-up only on --pullup pads; in the "All Package Pins" table no pad outside the lists is an output
   or bidir; every --tristate pad (allowed pads that must never be driven permanently, e.g. PCI) has an
   output enable: "Output Enable Register" = yes or a non-empty "Output Enable Source" (or is an input).
   Drive strength and slew: every output or bidir pad has the "Current Strength" and "Slow Slew Rate"
   the drive table gives for the image (--drive NAME); a driven pad the image's table does not list
   fails (no silent default).

Hard floors (both gates, independent of the table: a table edit cannot relax them; review 2026-12-19):
  AC-link 57 / 61, when driven: at most 4 mA (24 mA fast there is the known LLC aggressor);
  FD 1-7, 144 and the FIFO strobes / address 127, 128, 130-133: at least 16 mA (4 mA broke the FIFO);
  PCI pads: at least 16 mA; VPO 47-53, 55: never driven unless the table lists it (no default by omission).

Drive-strength rule: phase 0 found that 4 mA on FD / FIFOADR breaks the FIFO interface; round 11
(2026-12-18) found that the AC'97 SDATA_OUT at 24 mA fast couples onto LLC (pad 17) on the 500. Since
2026-12-19 (owner) every image follows a per-bus table backed by what the vendor bitstreams use
(docs/handoff/crosstalk-audit.md sections 7-8): FD / FIFO strobes 24 mA (fast at 48 MHz, slow at 30 MHz),
PCI 24 mA fast, VPO and AC-link 4 mA slow, SDA 4 mA slow. The table is data
(scripts/re/drive-table.txt), the .qsf assignments are generated from it (drive_table.py qsf), and this
lint checks that Quartus applied exactly that and nothing else.

On success it writes IMAGE.rbf.lint:
  line 1: CRC-32 of the image (lowercase hex), line 2: allow=..., line 3: od=..., line 4: pullup=...,
  line 5: drive=NAME (the drive-table entry checked), line 6: drive_table=SHA-256 of the table file (16 hex)
  (the host ignores keys it does not know: pin_fpkt_lint_parse). With --table FILE (not the default
  table) the gates run but no .lint is written (an image is loadable only against the real table).
The host tool checks it before loading. Exit 0 = pass, 1 = fail, 2 = usage / tool error.
"""
import hashlib, os, re, subprocess, sys, zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import drive_table                      # noqa: E402  (scripts/re)

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

# hard floors, independent of the drive table (pads as in drive-table.txt, copied on purpose)
MA = {'4mA': 4, '8mA': 8, '12mA': 12, '16mA': 16, '24mA': 24}
FLOOR_ACLINK = (57, 61)                                       # at most 4 mA
FLOOR_FIFO = tuple(range(1, 8)) + (144, 127, 128, 130, 131, 132, 133)   # at least 16 mA
FLOOR_PCI = tuple(list(range(67, 80)) + list(range(82, 86)) + [91, 94] + list(range(96, 101)) +
                  list(range(103, 115)) + list(range(119, 124)) + [125, 129])   # at least 16 mA
FLOOR_VPO = (47, 48, 49, 50, 51, 52, 53, 55)                  # only when the table lists it


def floor_check(src, pin, drive, want, errs):
    """The hard floors for one driven pad (src: 'fit' / 'bitstream'); drive as '4mA'..'24mA'."""
    ma = MA.get(drive)
    if ma is None:
        errs.append('%s: pad %d drive %r not understood' % (src, pin, drive))
        return
    if pin in FLOOR_ACLINK and ma > 4:
        errs.append('%s: pad %d (AC-link) drives %s: at most 4mA (hard floor)' % (src, pin, drive))
    if pin in FLOOR_FIFO and ma < 16:
        errs.append('%s: pad %d (FD / FIFO) drives %s: at least 16mA (hard floor)' % (src, pin, drive))
    if pin in FLOOR_PCI and ma < 16:
        errs.append('%s: pad %d (PCI) drives %s: at least 16mA (hard floor)' % (src, pin, drive))
    if pin in FLOOR_VPO and pin not in want:
        errs.append('%s: pad %d (VPO) is driven but the drive table does not list it (hard floor)' % (src, pin))
DRIVE_BITS = os.path.join(REPO, 'docs', 'handoff', 'fpga-re-data', 'drive-bits.json')
# the classifier's per-pad bit map (solve_coded.py solve on the coded reference designs, 2026-12-15;
# copied from ~/fpga/dbx.json of the VM "re" on 2026-12-19, sha256 23cc2c0f...)
DBX = os.path.join(REPO, 'docs', 'handoff', 'fpga-re-data', 'dbx.json')


def pins(s):
    return sorted({int(x) for x in s.split(',') if x.strip()}) if s else []


def classify_gate(rbf, allow, od, pullup, errs):
    r = subprocess.run([sys.executable, '-I', os.path.join(REPO, 'scripts', 're', 'solve_coded.py'), 'classify',
                        DBX, os.path.abspath(rbf)], capture_output=True, text=True, cwd=REPO)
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


def drive_gate(rbf, want, errs, fit_drv, allow, od):
    """Bitstream side of the drive rule: decode drive + slew of every pad with an output buffer. The
    decoded drivers must be exactly the fit report's Output + Bidir pads (fit_drv; None: the fit
    report was unreadable, an error already) and lie within allow + od."""
    import rbf_drive
    db = rbf_drive.json.load(open(DRIVE_BITS))
    dec = set()
    for pin, x in sorted(rbf_drive.decode_image(db, rbf).items()):
        if not x['drv']:
            continue
        dec.add(pin)
        if pin not in want:
            errs.append('bitstream: pad %d drives %s %s but the image\'s drive table does not list it' % (pin, x['drive'], x['slew']))
        elif (x['drive'], x['slew']) != want[pin]:
            errs.append('bitstream: pad %d drives %s %s, the drive table says %s %s' % (pin, x['drive'], x['slew'], *want[pin]))
        floor_check('bitstream', pin, x['drive'], want, errs)
    if not dec:
        errs.append('bitstream: no output driver decoded (drive bits database?)')
    if fit_drv is not None and dec != fit_drv:
        errs.append('bitstream: decoded drivers %s differ from the fit report\'s output / bidir pads %s (only decoded %s, only in the fit %s)'
                    % (sorted(dec), sorted(fit_drv), sorted(dec - fit_drv), sorted(fit_drv - dec)))
    if dec - set(allow) - set(od):
        errs.append('bitstream: drivers outside --allow / --od: %s' % sorted(dec - set(allow) - set(od)))
    return len(dec)


def fit_gate(rpt, allow, od, pullup, errs, tristate=frozenset(), want=None):
    if not os.path.exists(rpt):
        errs.append('fit report missing: %s' % rpt)
        return None
    found = set()
    drv = set()                    # output / bidir pads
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
                drv.add(pin)
                cur = norm_current(r.get('Current Strength', ''))
                ss = r.get('Slow Slew Rate', '?')
                slew = {'yes': 'slow', 'no': 'fast'}.get(ss, '?' + ss)
                if pin not in want:
                    errs.append('fit: pad %d (%s) drives %s %s but the image\'s drive table does not list it' % (
                        pin, name, cur, slew))
                elif (cur, slew) != want[pin]:
                    errs.append('fit: pad %d (%s) drives %s %s, the drive table says %s %s' % (
                        pin, name, cur, slew, want[pin][0], want[pin][1]))
                floor_check('fit', pin, cur, want, errs)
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
    return drv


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
    table_path = os.path.realpath(opt['--table'] or drive_table.TABLE)
    real_table = table_path == os.path.realpath(drive_table.TABLE)
    try:
        want = drive_table.load(table_path).image(opt['--drive'])
    except (KeyError, ValueError) as e:
        print('drive table: %s' % e)
        return 2
    rpt = opt['--fit'] or re.sub(r'\.rbf$', '.fit.rpt', rbf)
    data = open(rbf, 'rb').read()
    errs = []
    if len(data) != 78422:
        errs.append('%s is %d bytes, not 78,422' % (rbf, len(data)))
    seen = classify_gate(rbf, set(allow), set(od), set(pullup), errs)
    fit_drv = fit_gate(rpt, set(allow), set(od), set(pullup), errs, set(tristate), want)
    ndrv = drive_gate(rbf, want, errs, fit_drv, allow, od)
    lint = rbf + '.lint'
    if errs:
        if real_table and os.path.exists(lint):
            os.remove(lint)
        print('FAIL: %s' % os.path.basename(rbf))
        for e in errs:
            print('  ' + e)
        return 1
    crc = '%08x' % (zlib.crc32(data) & 0xffffffff)
    j = lambda l: ','.join(map(str, l))
    thash = hashlib.sha256(open(table_path, 'rb').read()).hexdigest()[:16]
    if real_table:
        open(lint, 'w').write('%s\nallow=%s\nod=%s\npullup=%s\ndrive=%s\ndrive_table=%s\n' % (
            crc, j(allow), j(od), j(pullup), opt['--drive'], thash))
        wrote = 'wrote ' + os.path.basename(lint)
    else:
        wrote = 'no .lint written (--table is not the default table)'
    nd = {}
    for p, v in want.items():
        nd.setdefault('%s %s' % v, []).append(p)
    print('PASS: %s (%d pads classified, %d output drivers decoded, fit report checked; allow %s, od %s, pullup %s%s; '
          'drive table %s: %s); %s (crc %s)' % (
        os.path.basename(rbf), seen, ndrv, j(allow), j(od) or '-', j(pullup) or '-',
        (', tristate ' + j(tristate)) if tristate else '', opt['--drive'],
        '; '.join('%s %s' % (k, j(sorted(v))) for k, v in sorted(nd.items())), wrote, crc))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
