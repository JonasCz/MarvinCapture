"""Build a pad-bit database for Cyclone EP1C3 from Quartus-generated single-pin reference .rbf files.

usage:
  python3 -I rbf_pad_db.py build MANIFEST.csv OUT.json [--shared-k 3]
  python3 -I rbf_pad_db.py selftest            (synthetic data only, no vendor/Quartus files)

MANIFEST.csv columns (header line required; written by gen_ref_designs.py):
  rbf      path of the .rbf (relative paths are relative to the manifest)
  kind     'baseline' or 'pin'
  pin      package pin name, e.g. PIN_37 (empty for baselines)
  mode     IN | OUT | BIDIR | OUT_OD | ... optionally with feature suffixes, e.g. OUT:LVTTL:16mA, IN:PU, IN:REG
  anchor   the helper pin that closes the path (e.g. PIN_1); designs of one (pin,mode) should exist
           with at least two different anchors so that anchor and routing bits cancel out
  ref_mode optional: for feature rows, the mode the feature is measured against (default: the part
           before the first ':'), e.g. OUT:REG_IOE is measured against OUT:REG_LAB
  baseline name of the baseline row to diff against (the 'pin' column of a baseline row holds its name,
           e.g. 'unused_input_tristate'); empty = the first baseline in the file

Method (all on the 595,664 payload bits addressed as A:bit, P:frame:bit, F:frame:bit, see rbf_parse.bitvector):
  1. delta(D) = set of (address, new value) where design D differs from its baseline.
  2. per (pin, mode): intersect delta over all anchor variants -> removes anchor-specific routing.
  3. anchor bits: intersect delta over all designs that use a given anchor -> subtracted everywhere.
  4. shared bits: an entry present in the (pin,mode) signatures of >= K distinct pins is global
     (clock spine, bank setting, I/O-standard reference) and is moved to 'shared'.
  5. per pin: core = intersection over its basic modes (IN, OUT, BIDIR) = 'pad is used';
     mode bits = signature(mode) - core; feature bits = signature(mode:feature) - signature(mode).
Output JSON keeps every entry as "ADDR=VALUE" so bits that are 1 in the baseline and cleared by use
(unused-pin default) are kept, too.
"""
import sys, os, csv, json, random, itertools, collections
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rbf_parse as P

BASIC = ('IN', 'OUT', 'BIDIR')


def addr(k):
    return ':'.join(str(x) for x in k)


def load_bits(src):
    r = P.parse(src)
    if r['errors']:
        raise SystemExit('%s: not a valid EP1C3 image: %s' % (r['path'], r['errors'][:3]))
    keys, bits = P.bitvector(r)
    return keys, bits


def delta(keys, base, bits):
    return frozenset('%s=%d' % (addr(keys[i]), bits[i]) for i in range(len(bits)) if bits[i] != base[i])


def build_db(rows, loader=load_bits, shared_k=3):
    baselines, designs = {}, []
    keys = None
    for row in rows:
        k, bits = loader(row['rbf'])
        keys = keys or k
        if row['kind'] == 'baseline':
            baselines[row.get('pin') or 'baseline%d' % len(baselines)] = bits
        else:
            designs.append((row, bits))
    if not baselines:
        raise SystemExit('manifest has no baseline row')
    first = next(iter(baselines))
    D, ref_mode = [], {}
    for row, bits in designs:
        base = baselines[row.get('baseline') or first]
        D.append((row['pin'], row['mode'], row.get('anchor', ''), delta(keys, base, bits)))
        if row.get('ref_mode'): ref_mode[(row['pin'], row['mode'])] = row['ref_mode']
    # 3. anchor bits
    by_anchor = collections.defaultdict(list)
    for pin, mode, anc, d in D:
        if anc: by_anchor[anc].append(d)
    anchor_bits = {a: frozenset.intersection(*ds) for a, ds in by_anchor.items() if len(ds) > 1}
    # 2. per (pin,mode) intersection over anchors
    groups = collections.defaultdict(list)
    for pin, mode, anc, d in D:
        groups[(pin, mode)].append(d - anchor_bits.get(anc, frozenset()))
    sig = {pm: frozenset.intersection(*ds) for pm, ds in groups.items()}
    single_variant = sorted('%s/%s' % pm for pm, ds in groups.items() if len(ds) < 2)
    # 4. shared entries
    per_entry_pins = collections.defaultdict(set)
    for (pin, mode), s in sig.items():
        for e in s: per_entry_pins[e].add(pin)
    shared = frozenset(e for e, pins in per_entry_pins.items() if len(pins) >= shared_k)
    sig = {pm: s - shared for pm, s in sig.items()}
    # 5. per pin structure
    pins = collections.defaultdict(dict)
    for (pin, mode), s in sig.items():
        pins[pin][mode] = s
    out = {'meta': {'n_designs': len(D), 'baselines': list(baselines), 'shared_k': shared_k,
                    'single_variant_groups': single_variant},
           'anchors': {a: sorted(s) for a, s in anchor_bits.items()},
           'shared': sorted(shared), 'pins': {}}
    for pin, modes in sorted(pins.items()):
        basic = [modes[m] for m in BASIC if m in modes]
        core = frozenset.intersection(*basic) if basic else frozenset()
        ent = {'core': sorted(core), 'modes': {}, 'features': {}}
        for m, s in modes.items():
            base_mode = ref_mode.get((pin, m), m.split(':')[0])
            if ':' in m and base_mode in modes:
                ent['features'][m] = {'ref': base_mode, 'set': sorted(s - modes[base_mode]),
                                      'unset': sorted(modes[base_mode] - s)}
            else:
                ent['modes'][m] = sorted(s - core)
        out['pins'][pin] = ent
    return out


def read_manifest(path):
    base = os.path.dirname(os.path.abspath(path))
    rows = list(csv.DictReader(open(path, newline='')))
    for r in rows:
        if not os.path.isabs(r['rbf']): r['rbf'] = os.path.join(base, r['rbf'])
    return rows


# ---------------------------------------------------------------- synthetic self-test

def synth(seed=1):
    """Synthetic 'device': pads own fixed bit groups in IO-like frames; anchors and routing add noise."""
    rnd = random.Random(seed)
    npins = 16
    pad_core = {('PIN_%d' % p): [(f, rnd.randrange(632)) for f in rnd.sample(range(0, 16), 3)] for p in range(npins)}
    pad_mode = {p: {m: [(rnd.choice(range(922, 935)), rnd.randrange(632))] for m in BASIC} for p in pad_core}
    struct = [(rnd.randrange(938), rnd.randrange(632)) for _ in range(3000)]
    global_bits = [(940 - 3, 5), (936, 7)]   # e.g. a bank/IO-standard bit set by any used pin

    def image(used, noise_seed):
        main = [bytearray(79) for _ in range(938)]
        def put(f, b, v=1):
            if v: main[f][b >> 3] |= 1 << (b & 7)
            else: main[f][b >> 3] &= ~(1 << (b & 7))
        for f, b in struct: put(f, b)
        r2 = random.Random(noise_seed)
        for pin, mode in used:
            for f, b in pad_core[pin]: put(f, b)
            for f, b in pad_mode[pin][mode.split(':')[0]]: put(f, b)
            for f, b in global_bits: put(f, b)
            for _ in range(40): put(r2.randrange(23, 914), r2.randrange(632))   # routing
        return P.build(bytes(40), [bytes(79)] * 4, [bytes(x) for x in main])
    return pad_core, pad_mode, image


def selftest():
    pad_core, pad_mode, image = synth()
    store = {}
    rows = [{'rbf': 'base', 'kind': 'baseline', 'pin': 'unused', 'mode': '', 'anchor': '', 'baseline': ''}]
    store['base'] = image([], 0)
    anchors = ['PIN_0', 'PIN_1']
    n = 0
    for pin in pad_core:
        for mode in BASIC:
            for anc in anchors:
                if anc == pin: continue
                n += 1
                name = 'd%d' % n
                store[name] = image([(pin, mode), (anc, 'OUT' if mode == 'IN' else 'IN')], 1000 + n)
                rows.append({'rbf': name, 'kind': 'pin', 'pin': pin, 'mode': mode, 'anchor': anc, 'baseline': ''})
    for pin in ('PIN_0', 'PIN_1'):   # anchors themselves need a third anchor
        for mode in BASIC:
            for anc in ('PIN_2', 'PIN_3'):
                n += 1; name = 'd%d' % n
                store[name] = image([(pin, mode), (anc, 'OUT' if mode == 'IN' else 'IN')], 1000 + n)
                rows.append({'rbf': name, 'kind': 'pin', 'pin': pin, 'mode': mode, 'anchor': anc, 'baseline': ''})
    db = build_db(rows, loader=lambda k: load_bits(store[k]))
    ok = 0
    for pin, core in pad_core.items():
        want = {'F:%d:%d=1' % fb for fb in core}
        got = set(db['pins'][pin]['core'])
        ok += want <= got and len(got - want) <= 2
    print('selftest: %d designs, pins whose core signature was recovered: %d/%d' % (n, ok, len(pad_core)))
    # identification on a synthetic 'vendor' image
    import rbf_pins
    vend = image([('PIN_5', 'OUT'), ('PIN_6', 'IN'), ('PIN_9', 'BIDIR')], 99)
    res = rbf_pins.identify(db, load_bits(vend)[1], load_bits(vend)[0], 0.9)
    print('selftest identification:', [(r['pin'], r['mode']) for r in res if r['used']])
    return ok == len(pad_core)


if __name__ == '__main__':
    if len(sys.argv) >= 2 and sys.argv[1] == 'selftest':
        sys.exit(0 if selftest() else 1)
    if len(sys.argv) >= 4 and sys.argv[1] == 'build':
        k = int(sys.argv[sys.argv.index('--shared-k') + 1]) if '--shared-k' in sys.argv else 3
        db = build_db(read_manifest(sys.argv[2]), shared_k=k)
        json.dump(db, open(sys.argv[3], 'w'), indent=1)
        print('pins: %d, shared entries: %d, anchors: %d -> %s' % (len(db['pins']), len(db['shared']), len(db['anchors']), sys.argv[3]))
        sys.exit(0)
    print(__doc__)
