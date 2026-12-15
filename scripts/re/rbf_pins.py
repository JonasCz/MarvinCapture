"""Report which package pins a (vendor) EP1C3 .rbf uses, using the database from rbf_pad_db.py.

usage: python3 -I rbf_pins.py DB.json image.rbf [image2.rbf ...] [--min 0.9]

For every pin in the database:
  core score  = fraction of the pin's 'core' entries (ADDR=VALUE) that hold in the image
  mode score  = same for each mode's extra entries (IN / OUT / BIDIR / OUT_OD ...)
  features    = feature entries (I/O standard, drive, pull-up, IOE register ...) that fully match
A pin is reported 'used' if core score >= --min; its mode is the best-scoring mode.
Bits are compared directly, so the database baseline must have been built with the same unused-pin
setting as the vendor design (try each baseline; the right one gives near-0/near-1 scores, not 0.5).
"""
import sys, os, json
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rbf_parse as P


def _holds(entry, lookup):
    a, v = entry.rsplit('=', 1)
    return lookup.get(a) == int(v)


def identify(db, bits, keys, minscore=0.9):
    lookup = {':'.join(str(x) for x in k): b for k, b in zip(keys, bits)}
    out = []
    for pin, ent in sorted(db['pins'].items()):
        core = ent['core']
        cs = sum(_holds(e, lookup) for e in core) / len(core) if core else 0.0
        ms = {}
        for m, es in ent['modes'].items():
            ms[m] = sum(_holds(e, lookup) for e in es) / len(es) if es else 0.0
        best = max(ms, key=ms.get) if ms else ''
        feats = [f for f, d in ent['features'].items()
                 if d['set'] and all(_holds(e, lookup) for e in d['set'])]
        out.append({'pin': pin, 'core': round(cs, 3), 'used': cs >= minscore and bool(core),
                    'mode': best if cs >= minscore else '', 'mode_scores': {k: round(v, 2) for k, v in ms.items()},
                    'features': feats})
    return out


def main(argv):
    mins = float(argv[argv.index('--min') + 1]) if '--min' in argv else 0.9
    args = [a for i, a in enumerate(argv) if a != '--min' and (i == 0 or argv[i - 1] != '--min')]
    db = json.load(open(args[0]))
    for path in args[1:]:
        r = P.parse(path)
        keys, bits = P.bitvector(r)
        res = identify(db, bits, keys, mins)
        used = [x for x in res if x['used']]
        print('%s: %d of %d database pins used' % (os.path.basename(path), len(used), len(res)))
        for x in used:
            print('  %-8s %-6s core=%.2f modes=%s features=%s' % (x['pin'], x['mode'], x['core'], x['mode_scores'], ','.join(x['features'])))
        amb = [x for x in res if 0.3 < x['core'] < mins]
        if amb:
            print('  ambiguous (0.3 < core < %.2f): %s' % (mins, ', '.join('%s=%.2f' % (x['pin'], x['core']) for x in amb)))


if __name__ == '__main__':
    if len(sys.argv) < 3:
        print(__doc__); sys.exit(1)
    main(sys.argv[1:])
