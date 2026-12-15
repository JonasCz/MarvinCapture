"""Solve the coded reference set (gen_coded_designs.py) into a per-pin bit map, and classify images with it.

usage:
  python3 -I solve_coded.py solve DESIGNDIR OUT.json [--holdout 4] [--min-pins 20]
  python3 -I solve_coded.py classify DB.json image.rbf [image2.rbf ...]
  python3 -I solve_coded.py features DB.json image.rbf [image2.rbf ...]   (one column per image)

solve:   loads DESIGNDIR/dNN/top.rbf and DESIGNDIR/code.csv.  For every configuration bit that is not
         constant over the training designs, find the pins whose mode sequence determines it (for every mode
         all designs with that mode agree on the bit).  A bit explained by exactly one pin goes into that
         pin's map as {address: {mode: value}}.  The last --holdout designs are predicted from the map and
         the mismatches printed (self-test).  Unexplained variable bits are counted (routing, LAB, globals).
classify: for every pin in the map, compare the image's bits with each mode's expected values and print
         the best mode and its mismatch count; a pin with no good match prints its raw bit pattern, so a
         mode outside the code alphabet (other drive, open drain, ...) can be recognised.
"""
import sys, os, json, csv, collections
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rbf_parse as P

MODES = 'UIOTBRQP'


def load(path):
    r = P.parse(path)
    if r['errors']:
        raise SystemExit('%s: %s' % (path, r['errors'][:3]))
    keys, bits = P.bitvector(r)
    return keys, np.array(bits, dtype=np.uint8)


def addr(k):
    return ':'.join(str(x) for x in k)


def solve(ddir, out, holdout, min_pins=20):
    global MODES
    mf = os.path.join(ddir, 'modes.txt')
    if os.path.exists(mf):
        MODES = open(mf).read().strip()
    code = collections.defaultdict(dict)
    for row in csv.DictReader(open(os.path.join(ddir, 'code.csv'))):
        code[row['design']][int(row['pin'])] = row['mode']
    designs = sorted(d for d in code if os.path.exists(os.path.join(ddir, d, 'top.rbf')))
    missing = sorted(set(code) - set(designs))
    if missing:
        print('missing rbf:', ' '.join(missing))
    keys = None
    rows = []
    for d in designs:
        keys, b = load(os.path.join(ddir, d, 'top.rbf'))
        rows.append(b)
    M = np.stack(rows)
    train, test = designs[:len(designs) - holdout], designs[len(designs) - holdout:]
    T = M[:len(train)]
    var = np.where(T.min(0) != T.max(0))[0]
    print('%d designs (%d train, %d holdout); %d bits vary over training' % (len(designs), len(train), len(test), len(var)))
    pins = sorted(code[designs[0]])
    V = T[:, var]
    owner = collections.defaultdict(list)
    for p in pins:
        mv = np.array([MODES.index(code[d][p]) for d in train])
        ok = np.ones(len(var), dtype=bool)
        for k in range(len(MODES)):
            sel = mv == k
            if sel.sum() == 0:
                continue
            g = V[sel]
            ok &= g.min(0) == g.max(0)
        for i in np.where(ok)[0]:
            owner[i].append(p)
    pinmap = collections.defaultdict(dict)
    multi = 0
    for i, ps in owner.items():
        if len(ps) > 1:
            multi += 1
            continue
        p = ps[0]
        mv = [code[d][p] for d in train]
        vals = {}
        for m, v in zip(mv, V[:, i]):
            vals[m] = int(v)
        pinmap[p][addr(keys[var[i]])] = vals
    # keep only bit signatures (value per mode) that occur on at least min_pins pins: a real IOE setting
    # repeats on every pad, a routing bit that matches one pin's code by chance does not
    def sg(vals):
        return ''.join(str(vals.get(m, '.')) for m in MODES)
    npins = collections.Counter()
    for p, ent in pinmap.items():
        for s in set(sg(v) for v in ent.values()):
            npins[s] += 1
    dropped = 0
    for p in list(pinmap):
        for a in list(pinmap[p]):
            if npins[sg(pinmap[p][a])] < min_pins:
                del pinmap[p][a]
                dropped += 1
    print('dropped %d bits whose signature occurs on fewer than %d pins' % (dropped, min_pins))
    unexpl = len(var) - len(owner)
    print('explained by one pin: %d bits; by several: %d; unexplained: %d' % (len(owner) - multi, multi, unexpl))
    noin = [p for p in pins if p not in pinmap]
    print('pins with bits: %d / %d%s' % (len(pinmap), len(pins), ('; none for ' + ','.join(map(str, noin))) if noin else ''))
    # holdout prediction
    kidx = {addr(k): j for j, k in enumerate(keys)}
    for t, d in enumerate(test):
        b = M[len(train) + t]
        bad, tot, unk = 0, 0, 0
        for p, ent in pinmap.items():
            m = code[d][p]
            for a, vals in ent.items():
                if m not in vals:
                    unk += 1
                    continue
                tot += 1
                bad += int(b[kidx[a]] != vals[m])
        print('holdout %s: %d of %d predicted bits wrong (%d not predictable)' % (d, bad, tot, unk))
    # signature classes
    sig = collections.Counter()
    for p, ent in pinmap.items():
        for vals in ent.values():
            sig[''.join(str(vals.get(m, '.')) for m in MODES)] += 1
    print('bit signatures over modes %s (count over all pins):' % MODES)
    for s, n in sig.most_common(30):
        print('  %s %d' % (s, n))
    base = {addr(keys[j]): int(M[0][j]) for j in range(len(keys))}
    json.dump({'modes': MODES, 'pins': {str(p): pinmap[p] for p in sorted(pinmap)},
               'designs': designs, 'n_var': int(len(var))}, open(out, 'w'), indent=0)
    print('wrote', out)


def classify(dbp, images):
    db = json.load(open(dbp))
    for path in images:
        keys, b = load(path)
        kidx = {addr(k): j for j, k in enumerate(keys)}
        print('== %s' % os.path.basename(path))
        summary = collections.Counter()
        for p in sorted(db['pins'], key=int):
            ent = db['pins'][p]
            addrs = sorted(ent)
            have = [int(b[kidx[a]]) for a in addrs]
            score = {}
            for m in db['modes']:
                exp = [ent[a].get(m) for a in addrs]
                score[m] = sum(1 for e, h in zip(exp, have) if e is not None and e != h)
            best = min(score, key=score.get)
            second = sorted(score.values())[1]
            summary[best if score[best] == 0 else best + '?'] += 1
            flag = '' if score[best] == 0 else '  NO EXACT MATCH (%d off); bits %s' % (
                score[best], ''.join(map(str, have)))
            print('  PIN_%-3s %s  (next best %d off, %d bits)%s' % (p, best, second, len(addrs), flag))
        print('  summary:', dict(summary))


FEATURES = {            # bit signature over MODES (U I O T B R Q P) -> feature name
    '01111111': 'used',
    '00111010': 'out',
    '10111010': 'notin',   # 1 for unused and for pins with an output driver; 0 for pure inputs
    '00000100': 'inreg',
    '00000010': 'outreg',
    '10000010': 'U|Q',
    '00000001': 'pullup',
}


def features(dbp, images, show_all=False):
    """Per pin and feature: value of the feature's bits in the image ('1', '0', or 'x' if they disagree)."""
    db = json.load(open(dbp))
    names = list(FEATURES.values())
    res = {}
    for path in images:
        keys, b = load(path)
        kidx = {addr(k): j for j, k in enumerate(keys)}
        rows = {}
        for p in sorted(db['pins'], key=int):
            g = collections.defaultdict(list)
            for a, vals in db['pins'][p].items():
                s = ''.join(str(vals.get(m, '.')) for m in 'UIOTBRQP')   # FEATURES keys use these 8
                if s in FEATURES and not a.startswith('P:'):   # replicated frames: electrical, see notes
                    g[FEATURES[s]].append(int(b[kidx[a]]))
            rows[int(p)] = {f: ('-' if not g[f] else '1' if all(g[f]) else '0' if not any(g[f]) else 'x') for f in names}
        res[os.path.basename(path)] = rows
    return names, res


def print_features(dbp, images):
    names, res = features(dbp, images)
    files = list(res)
    print('pin  ' + '  '.join('%-*s' % (len(names) + 6, f[:len(names) + 6]) for f in files))
    print('     ' + '  '.join('%-*s' % (len(names) + 6, ''.join(n[0] if n != 'outreg' else 'Q' for n in names)) for f in files))
    for p in sorted(res[files[0]]):
        print('%-4d ' % p + '  '.join('%-*s' % (len(names) + 6, ''.join(res[f][p][n] for n in names) + ' ' + short(res[f][p])) for f in files))


def short(r):
    if r['used'] == '0':
        return 'unused' if r['notin'] == '1' else '?'
    if r['used'] != '1':
        return '?'
    s = 'OUT' if r['out'] == '1' else 'IN' if r['out'] == '0' else '?'
    if r['inreg'] == '1': s += '+ri'
    if r['outreg'] == '1': s += '+ro'
    if r['pullup'] == '1': s += '+pu'
    return s


if __name__ == '__main__':
    a = sys.argv[1:]
    if not a:
        print(__doc__); sys.exit(1)
    if a[0] == 'solve':
        h = int(a[a.index('--holdout') + 1]) if '--holdout' in a else 4
        mp = int(a[a.index('--min-pins') + 1]) if '--min-pins' in a else 20
        solve(a[1], a[2], h, mp)
    elif a[0] == 'features':
        print_features(a[1], a[2:])
    elif a[0] == 'classify':
        classify(a[1], a[2:])
    else:
        print(__doc__); sys.exit(1)
