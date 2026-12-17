#!/usr/bin/env python3
"""Check tb_pinmon's output against fpga/pinmon/README.md.

usage: check_pinmon.py pinmon_packets.txt pinmon_i2c.txt

Packets (CRC, sequence merge, offsets) as check_stream.py; then the monitor stream: snapshot records
(type 1: numbering, uptime steps, levels, edge counters, frequencies), trace records (type 2: 16
chunks, trigger position, the trigger edge and the other stimuli in the samples), the I2C copy of
a snapshot (equal to the streamed snapshot with the same number) and the test records.
"""
import collections, os, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, '..', 'pinmon'))
import check_stream as cs   # noqa: E402
import gen_pads as gp       # noqa: E402

err = cs.err
IDX = {p: i for i, p in enumerate(gp.PADS)}


def snap_fields(p):
    return {
        'uptime': int.from_bytes(p[0:4], 'little'), 'num': int.from_bytes(p[4:6], 'little'),
        'trace': p[6], 'fsel': p[7],
        'lvl': int.from_bytes(p[8:19], 'little'),
        'freq': [int.from_bytes(p[19 + 2 * i:21 + 2 * i], 'little') for i in range(4)],
        'cnt': list(p[27:27 + len(gp.PADS)]),
    }


def near(v, want, tol):
    return abs(v - want) <= tol


def main(a):
    if len(a) != 3:
        print(__doc__); return 2
    stats = collections.Counter()
    sess = cs.sessions(a[1], 'P')                  # "N" = streams restarted (the PA3 interlock case)
    mon, test, dsum0, dsum1, bounds = [], [], 0, 0, []
    for sn, pk in enumerate(sess):
        per = cs.parse_packets(pk, 0xd, {6: 0, 7: 1}, sn, stats)
        m, d0, _ = cs.reassemble(per[0], sn, 0, stats)
        t, d1, _ = cs.reassemble(per[1], sn, 1, stats)
        cs.check_test_records(t, sn, None, 0)
        if not t:
            err('session %d: no test records' % sn)
        mon += [(sn, r) for r in m]; test += t; dsum0 += d0; dsum1 += d1
    print('%d stream sessions' % len(sess))
    snaps, chunks = [], []
    for sn, r in mon:
        t, ln = r[0] >> 4, ((r[0] & 15) << 8) | r[1]
        if ln != len(r) - 2:
            err('record length field %d, %d bytes' % (ln, len(r) - 2))
        if t == 1:
            if ln != 27 + len(gp.PADS):
                err('snapshot length %d' % ln)
            f = snap_fields(r[2:]); f['session'] = sn
            snaps.append(f)
        elif t == 2:
            if ln != 328:
                err('trace record length %d' % ln)
            chunks.append(r[2:])
        else:
            err('monitor record type %d' % t)
    print('monitor: %d snapshots, %d trace records; test: %d records; drops reported %d / %d'
          % (len(snaps), len(chunks), len(test), dsum0, dsum1))
    if len(snaps) < 15:
        err('only %d snapshots' % len(snaps))
    # --- snapshots
    for a_, b_ in zip(snaps, snaps[1:]):
        if a_['session'] != b_['session']:
            continue
        if b_['num'] != (a_['num'] + 1) & 0xffff:
            err('snapshot number %d after %d' % (b_['num'], a_['num']))
        if not near(b_['uptime'] - a_['uptime'], 30000, 450):
            err('snapshot uptime step %d' % (b_['uptime'] - a_['uptime']))
        d129 = (b_['cnt'][IDX[129]] - a_['cnt'][IDX[129]]) & 0xff
        if not near(d129, 200, 3):
            err('pad 129 (100 kHz): %d edges between snapshots, want ~200' % d129)
    last = snaps[-1]
    if not (last['lvl'] >> IDX[47]) & 1:
        err('pad 47 level 0, driven high')
    if (last['lvl'] >> IDX[48]) & 1:
        err('pad 48 level 1, driven low')
    if not (last['lvl'] >> IDX[58]) & 1:
        err('pad 58 level 0 after the trigger edge')
    if last['cnt'][IDX[54]] != 40:
        err('pad 54: counter %d, want 40' % last['cnt'][IDX[54]])
    if last['cnt'][IDX[134]] != 2 * (len(sess) - 1):
        err('pad 134 (PA3): counter %d, want %d' % (last['cnt'][IDX[134]], 2 * (len(sess) - 1)))
    if last['cnt'][IDX[58]] != 1:
        err('pad 58: counter %d, want 1' % last['cnt'][IDX[58]])
    quiet = [i for i, p in enumerate(gp.PADS) if p not in (54, 58, 129, 134, 47, 142, 143, 139, 140, 141, 124)]
    if any(last['cnt'][i] for i in quiet):
        err('edges on quiet pads: %s' % [gp.PADS[i] for i in quiet if last['cnt'][i]])
    f = last['freq']
    print('frequencies (last gate): LLC/8 %d (%.4f MHz), BIT_CLK/8 %d (%.4f MHz), PCI/8 %d (%.4f MHz), pad %d %d (%.1f kHz)'
          % (f[0], f[0] * 800e-6, f[1], f[1] * 800e-6, f[2], f[2] * 800e-6, last['fsel'], f[3], f[3] * 0.1))
    for v, want, name in ((f[0], 33750, 'LLC'), (f[1], 15360, 'BIT_CLK'), (f[2], 37500, 'PCI clock'), (f[3], 1000, 'pad')):
        if not near(v, want, 2):
            err('%s meter %d, want %d' % (name, v, want))
    if last['fsel'] != IDX[129]:
        err('frequency pad index %d' % last['fsel'])
    if last['trace'] != 0x04:
        err('trace status in the snapshot %02x' % last['trace'])
    # --- trace
    if len(chunks) != 16:
        err('%d trace records, want 16' % len(chunks))
    else:
        samples = []
        for n, c in enumerate(chunks):
            idx, pre = int.from_bytes(c[0:2], 'little'), int.from_bytes(c[2:4], 'little')
            grp, cap, div, fl = c[4], c[5], c[6], c[7]
            if idx != 64 * n or pre != 100 or grp != 0 or cap != 1 or div != 1 or fl != 0:
                err('trace record %d header: idx %d pre %d group %d capture %d div %d flags %d'
                    % (n, idx, pre, grp, cap, div, fl))
            for k in range(64):
                v = int.from_bytes(c[8 + 5 * k:13 + 5 * k], 'little')
                if v >> 36:
                    err('trace sample bits 39:36 set'); break
                samples.append(v)
        ch58, ch129, ch47 = gp.GROUPS[0].index(58), gp.GROUPS[0].index(129), gp.GROUPS[0].index(47)
        b58 = [(s >> ch58) & 1 for s in samples]
        if any(b58[:100]) or not all(b58[100:]):
            err('trace: pad 58 should be 0 for samples 0-99 and 1 from 100 (trigger), got first 1 at %s'
                % (b58.index(1) if 1 in b58 else None))
        if not all((s >> ch47) & 1 for s in samples):
            err('trace: pad 47 not high in every sample')
        b129 = [(s >> ch129) & 1 for s in samples]
        edges = [i for i in range(1, 1024) if b129[i] != b129[i - 1]]
        gaps = [y - x for x, y in zip(edges, edges[1:])]
        if not gaps or min(gaps) < 74 or max(gaps) > 76:
            err('trace: pad 129 edges every %s samples, want 75 (5 us at IFCLK/2)' % sorted(set(gaps)))
        print('trace: 1024 samples, trigger at 100, pad 129 edge spacing %s samples' % sorted(set(gaps)))
    # --- I2C copy
    i2c = [bytes.fromhex(l.strip()) for l in open(a[2]) if l.strip()]
    for blob in i2c:
        if len(blob) != 27 + len(gp.PADS):
            err('I2C snapshot %d bytes' % len(blob)); continue
        sf = snap_fields(blob)
        same = [dict(s) for s in snaps if s['num'] == sf['num']]
        for s_ in same:
            del s_['session']
        if not same:
            err('I2C snapshot %d not in the stream' % sf['num'])
        elif same[0] != sf:
            err('I2C snapshot %d differs from the streamed one' % sf['num'])
        else:
            print('I2C snapshot %d equals the streamed snapshot' % sf['num'])
    print('checked: %s' % ', '.join('%s %d' % kv for kv in sorted(stats.items())))
    if cs.errors:
        print('CHECK FAIL: %d errors' % len(cs.errors)); return 1
    print('CHECK PASS'); return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
