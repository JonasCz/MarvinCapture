"""Per-pin routing evidence from the coded reference set: is a pad's input, output or OE wired into the core?

usage:
  python3 -I route_coded.py build DESIGNDIR DB.json OUT.json [--holdout 6] [--min 0.2]
  python3 -I route_coded.py check ROUTE.json image.rbf [image2.rbf ...]

IOE configuration bits (solve_coded.py) cannot tell an unused pad that old Quartus versions reserve as an
input from a real input, nor a tri-state/bidir pad from a plain output (OE is driven through routing).
Routing can: for every pin P we collect
  IN   bits set in >= --min (fraction) of the designs where P's input is used (I B R P) and in no design where it is not (U O T Q)
  OUT  bits set in >= --min (fraction) of the designs where P drives data (O T B Q) and in none where it does not (U I R P)
  OE   bits set in >= --min designs with a dynamic OE (T B) and in none with a constant one (U I O R Q P)
restricted to frames near the pin's own IOE bits (the first hop out of / into the IOE is local).
Per pin and class a greedy set cover picks the few bits that between them are set in nearly every 'yes'
design (the pad's first-hop route options); an image is judged by how many of these: any set bit is evidence of use, and the holdout designs give the false-positive rate.
"""
import sys, os, json, csv, collections
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rbf_parse as P

MODES = 'UIOTBRQP'
CLASSES = {'IN': ('IBRPib', 'UOTQo'), 'OUT': ('OTBQob', 'UIRPi'), 'OE': ('TBb', 'UIORQPio')}


def load(path):
    r = P.parse(path)
    if r['errors']:
        raise SystemExit('%s: %s' % (path, r['errors'][:3]))
    keys, bits = P.bitvector(r)
    return keys, np.array(bits, dtype=np.uint8)


def addr(k):
    return ':'.join(str(x) for x in k)


def build(ddir, dbp, out, holdout, mn, window=12):
    global MODES
    mf = os.path.join(ddir, 'modes.txt')
    if os.path.exists(mf):
        MODES = open(mf).read().strip()
    code = collections.defaultdict(dict)
    for row in csv.DictReader(open(os.path.join(ddir, 'code.csv'))):
        code[row['design']][int(row['pin'])] = row['mode']
    designs = sorted(d for d in code if os.path.exists(os.path.join(ddir, d, 'top.rbf')))
    keys = None
    rows = []
    for d in designs:
        keys, b = load(os.path.join(ddir, d, 'top.rbf'))
        rows.append(b)
    M = np.stack(rows)
    frame = np.array([k[1] if k[0] == 'F' else -1 for k in keys])
    db = json.load(open(dbp))
    train = designs[:len(designs) - holdout]
    T = M[:len(train)]
    res = {}
    for p in sorted(code[designs[0]]):
        fr = sorted({int(a.split(':')[1]) for a in db['pins'][str(p)] if a.startswith('F:')})
        near = np.zeros(len(keys), dtype=bool)
        for f in fr:
            near |= (frame >= f - window) & (frame <= f + window)
        mv = np.array([code[d][p] for d in train])
        ent = {}
        for cls, (yes, no) in CLASSES.items():
            ys = np.isin(mv, [m for m in yes if m in MODES])
            ns = np.isin(mv, [m for m in no if m in MODES])
            pool = np.where(near & (T[ys].sum(0) >= 2) & (T[ns].sum(0) == 0))[0]
            # greedy set cover: the few bits that together are set in (almost) every 'yes' design are the
            # route options of the pad's first hop; chance bits from other nets cover only a few designs
            Y = T[ys][:, pool].astype(bool)
            left = np.ones(Y.shape[0], dtype=bool)
            chosen = []
            while left.any() and len(pool):
                gain = Y[left].sum(0)
                j = int(gain.argmax())
                if gain[j] < max(2, mn * ys.sum()):
                    break
                chosen.append(pool[j])
                left &= ~Y[:, j]
            ent[cls] = [addr(keys[i]) for i in chosen]
        res[p] = ent
    # holdout check: does "any candidate bit set" predict the class?
    kidx = {addr(k): j for j, k in enumerate(keys)}
    conf = collections.Counter()
    for t, d in enumerate(designs[len(train):]):
        b = M[len(train) + t]
        for p, ent in res.items():
            m = code[d][p]
            for cls, (yes, no) in CLASSES.items():
                hit = any(b[kidx[a]] for a in ent[cls])
                conf[(cls, m in yes, hit)] += 1
    print('candidate bits per pin (median): ' + ', '.join(
        '%s %d' % (c, int(np.median([len(e[c]) for e in res.values()]))) for c in CLASSES))
    for cls in CLASSES:
        tp, fn = conf[(cls, True, True)], conf[(cls, True, False)]
        fp, tn = conf[(cls, False, True)], conf[(cls, False, False)]
        print('holdout %-3s: used&hit %d, used&miss %d, unused&hit %d, unused&miss %d' % (cls, tp, fn, fp, tn))
    json.dump({str(p): e for p, e in res.items()}, open(out, 'w'))
    print('wrote', out)


def check(rp, images):
    res = json.load(open(rp))
    for path in images:
        keys, b = load(path)
        kidx = {addr(k): j for j, k in enumerate(keys)}
        print('== %s   (hits / candidates)' % os.path.basename(path))
        for p in sorted(res, key=int):
            s = []
            for cls in CLASSES:
                c = res[p][cls]
                h = sum(int(b[kidx[a]]) for a in c)
                s.append('%s %2d/%-3d' % (cls, h, len(c)))
            print('  PIN_%-3s %s' % (p, '  '.join(s)))


if __name__ == '__main__':
    a = sys.argv[1:]
    if len(a) >= 4 and a[0] == 'build':
        h = int(a[a.index('--holdout') + 1]) if '--holdout' in a else 6
        mn = float(a[a.index('--min') + 1]) if '--min' in a else 0.2
        build(a[1], a[2], a[3], h, mn)
    elif len(a) >= 3 and a[0] == 'check':
        check(a[1], a[2:])
    else:
        print(__doc__); sys.exit(1)
