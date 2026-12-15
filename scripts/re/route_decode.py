"""Learn which configuration bits select which routing edges (EP1C3), and decode routing from an image.

usage:
  python3 -I route_decode.py learn DESIGNDIR [DESIGNDIR ...] OUT.pkl [--holdout 8]
  python3 -I route_decode.py apply MODEL.pkl image.rbf [image2.rbf ...] [--pins PINMAP.tsv] [--report OUT.txt]

Training data: every DESIGNDIR/*/ that holds top.rbf and top.rcf (routing back-annotation:
`quartus_cdb top --back_annotate=routing`).  rcf_parse.py turns each .rcf into directed edges
driver -> driven (routing resources, IOC_/LC_ cells, sink ports).

Learning (design sets): over the training designs, S_e = designs that use edge e, and for every bit
B_b = designs where the bit is 1.  Routing muxes in Altera parts are one-hot (or two-level one-hot), so
a select bit of the mux in front of resource R is 1 exactly in the designs where R is driven from one
of a fixed subset of its inputs: B_b = union of S_e over that subset.  For every driven resource R
(inputs e_1..e_k, disjoint design sets since R has one driver per design) the bits within R's
frame window whose B_b is such a union are assigned to R with their input subset.  Bits matching
several resources are dropped.  The frame window per X column is learned from exact matches.

Decoding: for resource R, input e is active if every bit assigned to R whose subset contains e is 1
(at least one such bit), and e covers all set bits of R better than any other input.  Edges never
seen in training cannot be decoded (coverage gap; reported).

Validation (--holdout): the last N designs are left out of learning; their routing is decoded from
their .rbf and compared with their .rcf (precision/recall over edges that have bits).

apply: decodes each image and traces from every pad's IO_DATAIN (input) forward and into every
pad's IO_DATAOUT / IO_OE_PIN backward; prints per pad direction and fanout summary.  PINMAP.tsv
(package pin <tab> IOC_Xx_Yy_Nn) labels pads; `route_decode.py pinmap DESIGNDIR... OUT.tsv` builds it
from the reference designs' .rcf (pad nets are named pNNN by gen_coded_designs.py).
"""
import sys, os, re, glob, pickle, collections
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rbf_parse as P
import rcf_parse as C

COORD = re.compile(r'^([A-Z_0-9]+):X(\d+)Y(\d+)S(\d+)I(\d+)$')
CELL = re.compile(r'^(LC|IOC|M4K|PLL|CLKCTRL|[A-Z0-9]+)_X(\d+)_Y(\d+)(?:_N(\d+))?(?::(\S+))?$')


def xy(node):
    m = COORD.match(node)
    if m:
        return int(m.group(2)), int(m.group(3))
    m = CELL.match(node)
    if m:
        return int(m.group(2)), int(m.group(3))
    return None


def designs(dirs):
    out = []
    for d in dirs:
        for sub in sorted(glob.glob(os.path.join(d, '*/'))):
            if os.path.exists(sub + 'top.rbf') and os.path.exists(sub + 'top.rcf'):
                out.append(sub)
    return out


def load_bits(path):
    r = P.parse(path)
    if r['errors']:
        raise SystemExit('%s: %s' % (path, r['errors'][:3]))
    keys, bits = P.bitvector(r)
    return keys, np.array(bits, dtype=np.uint8)


def to_masks(M):
    """M: designs x bits (uint8) -> words (nw x bits uint64); design i is bit i%64 of word i//64."""
    n = M.shape[0]
    nw = (n + 63) // 64
    W = np.zeros((nw, M.shape[1]), dtype=np.uint64)
    for i in range(n):
        W[i // 64] |= M[i].astype(np.uint64) << np.uint64(i % 64)
    return W


def as_int(W, j):
    v = 0
    for w in range(W.shape[0]):
        v |= int(W[w, j]) << (64 * w)
    return v


def learn(dirs, out, holdout):
    ds = designs(dirs)
    train, test = ds[:len(ds) - holdout], ds[len(ds) - holdout:]
    print('%d designs: %d train, %d holdout' % (len(ds), len(train), len(test)))
    keys, rows, E = None, [], []
    for d in train:
        keys, b = load_bits(d + 'top.rbf')
        rows.append(b)
        E.append(C.edges(d + 'top.rcf'))
    M = np.stack(rows)
    n = len(train)
    var = np.where(M.min(0) != M.max(0))[0]
    W = to_masks(M[:, var])
    nw = W.shape[0]
    frame = np.array([k[1] if k[0] == 'F' else -1 for k in keys])[var]
    # edge design sets
    S = collections.defaultdict(int)
    for i, es in enumerate(E):
        for e in es:
            S[e] |= 1 << i
    inputs = collections.defaultdict(list)
    for e in S:
        inputs[e[1]].append(e)
    # first frame window per X from exact matches (edges used in >= 8 designs whose set equals a bit's set)
    full = {}
    for j in range(len(var)):
        full.setdefault(as_int(W, j), []).append(j)
    xf = collections.defaultdict(list)
    for e, m in S.items():
        if bin(m).count('1') >= 8 and m in full:
            c = xy(e[1])
            if c:
                xf[c[0]] += [frame[j] for j in full[m] if frame[j] >= 0]
    win = {x: (np.median(v) - 40, np.median(v) + 40) for x, v in xf.items() if len(v) >= 5}
    nonF = frame < 0

    def window(x):
        if x in win:
            return win[x]
        ks = sorted(win)
        c = float(np.interp(x, ks, [(win[k][0] + win[k][1]) / 2 for k in ks]))
        return c - 40, c + 40

    def assign():
        owner = collections.defaultdict(list)
        for R, ins in inputs.items():
            c = xy(R)
            if c is None:
                continue
            f0, f1 = window(c[0])
            sel = nonF | ((frame >= f0) & (frame <= f1))
            U = 0
            for e in ins:
                U |= S[e]
            for w in range(nw):
                uw = np.uint64((U >> (64 * w)) & (2**64 - 1))
                sel &= (W[w] & ~uw) == 0
            for j in np.where(sel)[0]:
                B = as_int(W, j)
                sub = [e for e in ins if S[e] & B == S[e]]
                u = 0
                for e in sub:
                    u |= S[e]
                if u == B and sub:
                    owner[j].append((R, frozenset(sub)))
        return owner
    owner = assign()
    # second pass: frame window per X from the unambiguous assignments (p2..p98, +-3 frames)
    xf2 = collections.defaultdict(list)
    for j, lst in owner.items():
        if len(lst) == 1 and frame[j] >= 0:
            xf2[xy(lst[0][0])[0]].append(frame[j])
    win = {x: (np.percentile(v, 2) - 3, np.percentile(v, 98) + 3) for x, v in xf2.items() if len(v) >= 20}
    owner = assign()
    model = {}
    nb = 0
    for j, lst in owner.items():
        if len(lst) == 1:
            R, sub = lst[0]
            model.setdefault(R, []).append((int(var[j]), sub))
            nb += 1
    edges_with_bits = set()
    for R, lst in model.items():
        for _, sub in lst:
            edges_with_bits |= sub
    print('varying bits %d; assigned to one resource %d; ambiguous %d' % (
        len(var), nb, sum(1 for l in owner.values() if len(l) > 1)))
    print('edges seen %d, with bits %d; driven resources with bits %d' % (len(S), len(edges_with_bits), len(model)))
    seen = set(S)
    # global clock source muxes: whole-bitstream search for bits equal (or inverse) to an edge's design set
    cols = {}
    for j in range(len(var)):
        cols.setdefault(as_int(W, j), []).append(j)
    allm = (1 << n) - 1
    clock = {}
    for e, m in S.items():
        if e[1].startswith('GLOBAL_CLK_H') and bin(m).count('1') >= 2:
            clock[e] = [(int(var[j]), 1) for j in cols.get(m, [])] + [(int(var[j]), 0) for j in cols.get(allm ^ m, [])]
    pickle.dump({'model': model, 'keys': keys, 'seen': seen, 'inputs': {R: list(v) for R, v in inputs.items()},
                 'clock': clock}, open(out, 'wb'))
    # validation
    if test:
        tp = fp = fn = 0
        unseen = 0
        for d in test:
            _, b = load_bits(d + 'top.rbf')
            truth = C.edges(d + 'top.rcf')
            pred = decode(model, b)
            known = {e for e in truth if e in edges_with_bits}
            unseen += sum(1 for e in truth if e not in seen)
            tp += len(pred & known)
            fp += len(pred - known)
            fn += len(known - pred)
        print('holdout: decodable edges recall %.4f precision %.4f (tp %d fp %d fn %d); unseen edges %d' % (
            tp / max(1, tp + fn), tp / max(1, tp + fp), tp, fp, fn, unseen))
        # pad level: is the pad's input / output / OE routed?  (truth from the .rcf, prediction from bits)
        conf = collections.Counter()
        for d in test:
            _, b = load_bits(d + 'top.rbf')
            truth = C.edges(d + 'top.rcf')
            pred = decode(model, b)
            cells = {x for e in truth for x in e if x.startswith('IO_DATAIN') or x.startswith('IO_DATAOUT')
                     or x.startswith('IO_OE_PIN')}
            pads = {re.sub(r'I\d+$', '', re.sub(r'^IO_[A-Z_]+:', '', c)) for c in cells}
            for pd in pads:
                for kind in ('IO_DATAIN', 'IO_DATAOUT', 'IO_OE_PIN'):
                    r = '%s:%s' % (kind, pd)
                    if kind == 'IO_DATAIN':
                        t = any(e[0].startswith(r + 'I') for e in truth)
                        q = any(e[0].startswith(r + 'I') for e in pred)
                    else:
                        t = any(e[1] == r + 'I0' for e in truth)
                        q = any(e[1] == r + 'I0' for e in pred)
                    conf[(kind, t, q)] += 1
        for kind in ('IO_DATAIN', 'IO_DATAOUT', 'IO_OE_PIN'):
            print('holdout pads %-10s used: found %d missed %d; not used: false %d' % (
                kind, conf[(kind, True, True)], conf[(kind, True, False)], conf[(kind, False, True)]))
    print('wrote', out)


def decode(model, b):
    """-> set of active edges."""
    act = set()
    for R, lst in model.items():
        on = [sub for j, sub in lst if b[j]]
        if not on:
            continue
        cand = collections.Counter()
        need = collections.Counter()
        for j, sub in lst:
            for e in sub:
                need[e] += 1
                if b[j]:
                    cand[e] += 1
        full = [e for e in cand if cand[e] == need[e]]
        if not full:
            continue
        # prefer the input that explains the most set bits; ties -> all (ambiguous)
        best = max(cand[e] for e in full)
        top = [e for e in full if cand[e] == best]
        if len(top) == 1:
            act.add(top[0])
    return act


def pinmap(dirs, out):
    pm = {}
    for d in designs(dirs):
        for net, n in C.parse(d + 'top.rcf').items():
            m = re.match(r'^p(\d+)$', net)
            if m and n['src'].startswith('IOC_'):
                pm[int(m.group(1))] = n['src']
            for cell, port, node in n['dests']:
                m = re.match(r'^p(\d+)$', node)
                if m and cell.startswith('IOC_'):
                    pm[int(m.group(1))] = cell
            if net == 'clk':
                pm.setdefault(16, n['src'])
    with open(out, 'w') as fh:
        for p in sorted(pm):
            fh.write('%d\t%s\n' % (p, pm[p]))
    print('%d pins -> %s' % (len(pm), out))


def trace(act):
    fwd = collections.defaultdict(set)
    bwd = collections.defaultdict(set)
    for a, b in act:
        fwd[a].add(b)
        bwd[b].add(a)
    return fwd, bwd


def reach(start, nxt, limit=100000):
    seen, todo = set(), list(start)
    while todo and len(seen) < limit:
        x = todo.pop()
        for y in nxt.get(x, ()):
            if y not in seen:
                seen.add(y)
                todo.append(y)
    return seen


def hardwired(md):
    """Edges into resources that never showed a choice and own no bits (LC -> LE_BUFFER, ...)."""
    hw = set()
    for R, ins in md['inputs'].items():
        if R not in md['model'] and len(ins) == 1:
            hw.add(ins[0])
    return hw


CLKPAD = {'CLK_BUFFER:X0Y8S2I0': 'CLK0 pin 16', 'CLK_BUFFER:X0Y7S0I0': 'CLK1 pin 17',
          'CLK_BUFFER:X27Y8S3I0': 'CLK2 pin 93', 'CLK_BUFFER:X27Y8S4I0': 'CLK3 pin 92',
          'DQSPIN_NODELAY:X0Y4S0I0': 'DPCLK pin 28', 'DQSPIN_NODELAY:X0Y10S0I0': 'DPCLK pin 10',
          'DQSPIN_NODELAY:X8Y14S0I0': 'DPCLK pin 134', 'DQSPIN_NODELAY:X20Y14S0I0': 'DPCLK pin 119',
          'DQSPIN_NODELAY:X27Y10S0I0': 'DPCLK pin 100', 'DQSPIN_NODELAY:X27Y4S0I0': 'DPCLK pin 82',
          'DQSPIN_NODELAY:X20Y0S0I0': 'DPCLK pin 62', 'DQSPIN_NODELAY:X8Y0S0I0': 'DPCLK pin 47'}


def clocks(md, b, act):
    """Per global clock line: source (from the learned source-mux bits) and how many LAB/IO clock
    muxes select it (decoded edges out of GLOBAL_CLK_V ... Ik)."""
    out = ['  global clocks (GCLK k = GLOBAL_CLK_H Ik):']
    by = collections.defaultdict(list)
    for e, bits in md.get('clock', {}).items():
        by[e[1]].append((e[0], bits))
    use = collections.Counter()
    for a, c in act:
        m = re.match(r'GLOBAL_CLK_V:X\d+Y\d+S0I(\d+)', a)
        if m:
            use[int(m.group(1))] += 1
    for k in range(8):
        g = 'GLOBAL_CLK_H:X0Y5S0I%d' % k
        srcs = []
        for src, bits in by.get(g, []):
            if bits and all(b[j] == pol for j, pol in bits):
                srcs.append(CLKPAD.get(src, src))
        dflt = [CLKPAD.get(src, src) for src, bits in by.get(g, []) if not bits]
        s = ', '.join(srcs) if srcs else ('default: %s' % '/'.join(dflt) if dflt else 'unknown')
        out.append('    GCLK%d  source %-40s  LAB/IO clock muxes using it: %d' % (k, s, use[k]))
    return out


def apply(modelp, images, pinp, rep):
    md = pickle.load(open(modelp, 'rb'))
    model = md['model']
    hw = hardwired(md)
    known_first = collections.Counter()      # per IO_DATAIN resource: first-hop edges that have bits
    for R, lst in model.items():
        for _, sub in lst:
            for e in sub:
                if e[0].startswith(('IO_DATAIN', 'IO_RAW_DATAIN')):
                    known_first[e] += 1
    first_by_pad = collections.defaultdict(set)
    for e in known_first:
        first_by_pad[e[0]].add(e)
    pins = {}
    if pinp:
        for line in open(pinp):
            p, c = line.split()
            pins[c] = int(p)
    out = []
    for path in images:
        _, b = load_bits(path)
        act = decode(model, b)
        fwd, bwd = trace(act | hw)
        out.append('== %s: %d decoded edges' % (os.path.basename(path), len(act)))
        out.append('  pin  IOC cell          dir          first-hop(on/known) fanout: LC-inputs LCs M4K global-clock')
        cells = sorted(set(pins) | {x.split(':')[0] for e in act for x in e if x.startswith('IOC_')},
                       key=lambda c: pins.get(c, 999))
        for cell in cells:
            m = re.match(r'IOC_X(\d+)_Y(\d+)_N(\d+)', cell)
            if not m:
                continue
            # IO_DATAIN ...I0 = combinational input, ...I1 = IOE input register output; IO_RAW_DATAIN on DPCLK pads
            dins = ['%s:X%sY%sS%sI%d' % ((t,) + m.groups() + (i,)) for t in ('IO_DATAIN', 'IO_RAW_DATAIN') for i in (0, 1)]
            dout = 'IO_DATAOUT:X%sY%sS%sI0' % m.groups()
            oep = 'IO_OE_PIN:X%sY%sS%sI0' % m.groups()
            first_on = [e for e in act if e[0] in dins]
            reg_in = any(e[0].endswith('I1') for e in first_on)
            fan = reach([e[0] for e in first_on], fwd) if first_on else set()
            sinks = [x for x in fan if x.startswith(('LC_', 'M4K', 'IOC_')) and ':' in x]
            lcs = {x.split(':')[0] for x in sinks if x.startswith('LC_')}
            m4k = {x.split(':')[0] for x in sinks if x.startswith('M4K')}
            gcl = {x for x in fan if x.startswith('GLOBAL_CLK')}
            is_out = any(e[1] == dout for e in act)
            is_oe = any(e[1] == oep for e in act)
            d = '+'.join(t for t, f in (('in' + ('(reg)' if reg_in else ''), bool(first_on)), ('out', is_out),
                                         ('oe', is_oe)) if f) or '-'
            known = sum(len(first_by_pad.get(x, ())) for x in dins)
            out.append('  %-4s %-17s %-12s %d/%-12d %3d %3d %d %d' % (
                pins.get(cell, '?'), cell, d, len(first_on), known,
                len(sinks), len(lcs), len(m4k), len(gcl)))
        out += clocks(md, b, act)
    txt = '\n'.join(out)
    print(txt)
    if rep:
        open(rep, 'w').write(txt + '\n')


if __name__ == '__main__':
    a = sys.argv[1:]
    if a and a[0] == 'learn':
        h = int(a[a.index('--holdout') + 1]) if '--holdout' in a else 8
        rest = [x for i, x in enumerate(a[1:]) if x != '--holdout' and (i == 0 or a[i] != '--holdout')]
        learn(rest[:-1], rest[-1], h)
    elif a and a[0] == 'pinmap':
        pinmap(a[1:-1], a[-1])
    elif a and a[0] == 'apply':
        pinp = a[a.index('--pins') + 1] if '--pins' in a else None
        rep = a[a.index('--report') + 1] if '--report' in a else None
        imgs = [x for i, x in enumerate(a[2:]) if not x.startswith('--') and a[i + 1] not in ('--pins', '--report')]
        apply(a[1], imgs, pinp, rep)
    else:
        print(__doc__)
        sys.exit(1)
