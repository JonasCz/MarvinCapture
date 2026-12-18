"""Decode per-pad output drive strength and slew rate from EP1C3T144 .rbf images.

usage:
  python3 -I rbf_drive.py build SOLVED_DB.json OUT.json     (in the VM, after the drive sweep, see below)
  python3 -I rbf_drive.py decode DRIVE.json image.rbf [image2.rbf ...] [--all]
  python3 -I rbf_drive.py verify DRIVE.json image.rbf FIT.rpt   (bitstream vs. the Quartus fit report)

DRIVE.json in git: docs/handoff/fpga-re-data/drive-bits.json.

How the bit map was made (2026-12-18, Quartus 11.0 in the VM "re"):
  gen_coded_designs.py /tmp/drv --designs 66 --seed 11 --modes UIOWDEKGHLM ; /tmp/drv/run_all.sh
  solve_coded.py solve /tmp/drv /tmp/drv/db.json --holdout 6     (0-2 of 1288 bits wrong per holdout)
  rbf_drive.py build /tmp/drv/db.json drive-bits.json
Modes: U unused, I input, O output (24 mA default), W minimum current, D 4 mA, E 8 mA, K 12 mA, G 16 mA,
H 24 mA explicit, L slow slew (24 mA), M slow slew + minimum current; all 3.3-V LVTTL, every user pad.

Result: per pad 8 bits in the 4 replicated frames (P:k:bit) hold the electrical output setting:
  7 drive bits (one pattern per 4 / 8 / 12 / 16 / 24 mA; MINIMUM CURRENT = the 4 mA pattern;
    pure inputs have all 7 at 0, unused pads the 24 mA pattern)
  1 slew bit (1 = fast; 0 = slow slew, and unused pads)
plus in the column/row frames 'used' (2 bits), 'out' (1) and input-only / unused markers. A used pad has an
output buffer iff its drive bits are not all 0; 'out' is 0 for a bidir whose OE comes from the IOE OE
register (verified on our dv_48 FD bus), so it is not the output indicator.
decode prints for each pad with an output buffer: drive (or '?' + raw bits + nearest pattern) and slew.
verify checks every output/bidir pin of a fit report (checked on all 19 own images with reports in
fpga/*/out and 6 held-out sweep designs: 0 mismatches).
The slew bit is meaningful on outputs only: Quartus 11 writes 1 on every input (even with SLOW_SLEW_RATE
ON on all pins); the vendor's older Quartus writes 0 on inputs in capture and on the design's inputs in
render.
Only 3.3-V LVTTL was swept; another I/O standard (LVCMOS 2-12 mA, 2.5 V ...) may use other patterns and
shows as '?'.
"""
import sys, os, json, re
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rbf_parse as P

MODES = 'UIOWDEKGHLM'
DRIVE_MODE = {'4mA': 'D', '8mA': 'E', '12mA': 'K', '16mA': 'G', '24mA': 'O'}


def sig_role(sig):
    """Role of a bit from its value signature over MODES."""
    v = dict(zip(MODES, sig))
    outs = 'OWDEKGHLM'
    if all(v[m] == '1' for m in outs) and v['U'] == '0' and v['I'] == '0':
        return 'out'
    if all(v[m] == '1' for m in 'IOWDEKGH') and v['L'] == '0' and v['M'] == '0':
        return 'slew'
    if all(v[m] == '1' for m in 'I' + outs) and v['U'] == '0':
        return 'used'
    if v['I'] == '1' and all(v[m] == '0' for m in 'U' + outs):
        return 'inonly'
    if v['U'] == '1' and all(v[m] == '0' for m in 'I' + outs):
        return 'unused'
    if len({v[m] for m in 'ODEKG'}) == 2:
        return 'drive'
    return None


def build(src, out):
    db = json.load(open(src))
    if db['modes'] != MODES:
        raise SystemExit('expected modes %s, got %s' % (MODES, db['modes']))
    pins, sigs = {}, set()
    for p, ent in db['pins'].items():
        r = {'drive': [], 'used': []}
        for a, vals in ent.items():
            s = ''.join(str(vals.get(m, '.')) for m in MODES)
            role = sig_role(s)
            if role == 'drive':
                r['drive'].append((s, a))
                sigs.add(s)
            elif role == 'used':
                r['used'].append(a)
            elif role in ('out', 'slew', 'inonly', 'unused'):
                r[role] = a
        r['drive'].sort()
        pins[p] = r
    sigs = sorted(sigs)
    bad = [p for p, r in pins.items() if [s for s, _ in r['drive']] != sigs or 'slew' not in r or 'out' not in r]
    if bad:
        raise SystemExit('incomplete pads: %s' % ','.join(sorted(bad, key=int)))
    pat = {d: ''.join(s[MODES.index(m)] for s in sigs) for d, m in DRIVE_MODE.items()}
    pat['input'] = ''.join(s[MODES.index('I')] for s in sigs)
    pat['unused'] = ''.join(s[MODES.index('U')] for s in sigs)
    for m, d in (('W', '4mA'), ('H', '24mA'), ('M', '4mA'), ('L', '24mA')):
        assert ''.join(s[MODES.index(m)] for s in sigs) == pat[d], m
    res = {'note': 'rbf_drive.py: per pad bit addresses (A:bit, P:frame:bit, F:frame:bit); drive bits in the '
                   'order of drive_sigs; patterns = drive bit values per setting',
           'modes': MODES, 'drive_sigs': sigs, 'patterns': pat,
           'pins': {p: {'drive': [a for _, a in r['drive']], 'slew': r['slew'], 'out': r['out'],
                        'used': sorted(r['used'])} for p, r in sorted(pins.items(), key=lambda x: int(x[0]))}}
    json.dump(res, open(out, 'w'), indent=1)
    print('%d pads, %d drive bits each; patterns: %s -> %s' % (len(pins), len(sigs), pat, out))


def lookup_of(path):
    r = P.parse(path)
    if r['errors']:
        raise SystemExit('%s: %s' % (path, r['errors'][:3]))
    keys, bits = P.bitvector(r)
    return {':'.join(str(x) for x in k): b for k, b in zip(keys, bits)}


def decode_image(db, path):
    lk = lookup_of(path)
    pats = db['patterns']
    res = {}
    for p, ent in db['pins'].items():
        raw = ''.join(str(lk[a]) for a in ent['drive'])
        used = all(lk[a] for a in ent['used'])
        anyused = any(lk[a] for a in ent['used'])
        out = lk[ent['out']] == 1
        slew = 'fast' if lk[ent['slew']] else 'slow'
        name = next((d for d in ('4mA', '8mA', '12mA', '16mA', '24mA') if pats[d] == raw), None)
        if name is None:
            if raw == pats['input']:
                name = 'none'
            else:
                near = min(('4mA', '8mA', '12mA', '16mA', '24mA'),
                           key=lambda d: sum(x != y for x, y in zip(pats[d], raw)))
                off = sum(x != y for x, y in zip(pats[near], raw))
                name = '?%s~%s(%d off)' % (raw, near, off)
        drv = anyused and raw != pats['input']     # Quartus 11: pure inputs have all drive bits 0
        res[int(p)] = {'used': used, 'out': out, 'drv': drv, 'drive': name, 'slew': slew, 'raw': raw}
    return res


def fmt(x):
    """Pads with an output buffer ('drv'): '<drive> <slew>', '+oereg' when the 'out' bit is 0 (Quartus 11 does
    that for a bidir whose OE comes from the IOE output-enable register, e.g. dv_48 FD), '(used bits
    partial)' if only one of the two 'used' bits is set (vendor render 47-55). Otherwise 'in' / 'unused';
    an unused pad shows its drive bits unless they hold Quartus 11's unused default (24 mA pattern)."""
    if x['drv']:
        return '%s %s%s%s' % (x['drive'], x['slew'], '' if x['out'] else ' +oereg',
                              '' if x['used'] else ' (used bits partial)')
    if x['used'] or x['out']:
        return 'in'
    return 'unused' + ('' if x['drive'] in ('24mA', 'none') else ' [drive bits %s]' % x['drive'])


def decode(dbp, images, show_all=False):
    db = json.load(open(dbp))
    res = [decode_image(db, im) for im in images]
    w = max(26, *(len(os.path.basename(i)) + 2 for i in images))
    print('pad  ' + ''.join('%-*s' % (w, os.path.basename(i)) for i in images))
    for p in sorted(res[0]):
        if not show_all and not any(r[p]['drv'] for r in res):
            continue
        print('%-4d ' % p + ''.join('%-*s' % (w, fmt(r[p])) for r in res))


def fit_outputs(rpt):
    """{pad: (current strength, slow slew)} for output/bidir pins of a Quartus fit report."""
    out, cols = {}, None
    sect = None
    for line in open(rpt, errors='replace'):
        m = re.match(r';\s*(Output Pins|Bidir Pins|Input Pins|All Package Pins)\s*;', line)
        if m:
            sect, cols = m.group(1), None
            continue
        if sect in ('Output Pins', 'Bidir Pins') and line.startswith(';'):
            f = [x.strip() for x in line.strip().strip(';').split(';')]
            if 'Pin #' in f:
                cols = f
            elif cols and len(f) == len(cols) and f[cols.index('Pin #')].isdigit():
                out[int(f[cols.index('Pin #')])] = (f[cols.index('Current Strength')],
                                                     'slow' if f[cols.index('Slow Slew Rate')] == 'yes' else 'fast')
        elif not line.startswith(';') and not line.startswith('+'):
            sect = None if line.strip() == '' else sect
    return out


def verify(dbp, image, rpt):
    db = json.load(open(dbp))
    res = decode_image(db, image)
    fit = fit_outputs(rpt)
    bad = 0
    for p, (cur, slew) in sorted(fit.items()):
        x = res.get(p)
        if x is None:
            continue
        ok = x['drv'] and x['drive'] == cur and x['slew'] == slew
        bad += not ok
        print('  pad %-3d fit %-5s %-4s  bitstream %-24s %s' % (p, cur, slew, fmt(x), 'ok' if ok else 'MISMATCH'))
    extra = [p for p, x in res.items() if x['drv'] and p not in fit]
    print('%s: %d output/bidir pads in the fit report, %d mismatches; output drivers not in the report: %s'
          % (os.path.basename(image), len(fit), bad, extra or 'none'))
    return bad == 0 and not extra


if __name__ == '__main__':
    a = sys.argv[1:]
    if len(a) >= 3 and a[0] == 'build':
        build(a[1], a[2])
    elif len(a) >= 3 and a[0] == 'decode':
        decode(a[1], [x for x in a[2:] if x != '--all'], '--all' in a)
    elif len(a) == 4 and a[0] == 'verify':
        sys.exit(0 if verify(a[1], a[2], a[3]) else 1)
    else:
        print(__doc__); sys.exit(1)
