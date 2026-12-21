#!/usr/bin/env python3
"""Check the packets an fx2_model host took against what the producers committed.

usage: check_stream.py PACKETS.txt PRODUCER.txt DESIGN_ID STREAMS
  STREAMS = comma list of index:type, e.g. 0:3,1:7 (producer stream index -> packet stream type)

packets.txt:  "P <ep> <cycle> <hex>" per packet, "N" = the stream was restarted (new session)
producer.txt: "R <stream> <cycle> <hex record>", "D <stream> <cycle>" (record dropped), "N"

Checks (docs/reference/stream-format.md): packet length, CRC-32, design id / version, known stream
type, per-endpoint sequence order, the EP2/EP6 merge (sequence numbers 0..n-1 without gaps), the
first-packet flag, the first-boundary offset of every packet, pads only as a run to the end of a
packet, records == committed records in order, drop counts in the headers == drops logged, test
record contents (type 7); counts the fill quartiles (byte 0 b3:2) per stream type. Exit 0 = pass.
"""
import sys, zlib, collections

errors = []


def err(msg):
    errors.append(msg)
    if len(errors) <= 30:
        print('ERROR ' + msg)


def sessions(path, kind):
    out, cur = [], []
    for line in open(path):
        p = line.split()
        if not p:
            continue
        if p[0] == 'N':
            out.append(cur); cur = []
        else:
            cur.append(p)
    out.append(cur)
    return out


def parse_packets(pk, design, smap, sn, stats):
    """Check every packet of one session; returns stream index -> [(seq, ep, first, off, dcnt, payload)]."""
    per = collections.defaultdict(list)
    lastseq = {}
    for p in pk:
        ep, data = int(p[1]), bytes.fromhex(p[3])
        stats['packets'] += 1; stats['ep%d' % ep] += 1
        if len(data) != 512:
            err('packet length %d' % len(data)); continue
        crc = zlib.crc32(data[:508]) & 0xffffffff
        if crc != int.from_bytes(data[508:512], 'little'):
            err('session %d: CRC mismatch (ep %d cycle %s)' % (sn, ep, p[2])); continue
        if data[1] != (design << 4) | 1:
            err('byte 1 = %02x' % data[1])
        st = data[0] >> 4
        if st not in smap:
            err('unknown stream type %d' % st); continue
        # b3:2: the stream FIFO's fill quartile at the packet start (pkt_in FILLQ bit of the stream; 0 without it)
        stats['fillq%d_%d' % (st, data[0] >> 2 & 3)] += 1
        s = smap[st]
        seq = int.from_bytes(data[2:6], 'little')
        w = int.from_bytes(data[6:8], 'little')
        off, dc = w & 0x3ff, w >> 10
        if (data[0] & 1) != (dc != 0):
            err('drop flag %d but drop count %d' % (data[0] & 1, dc))
        key = (s, ep)
        if key in lastseq and seq <= lastseq[key]:
            err('stream %d EP%d: sequence %d after %d' % (s, ep, seq, lastseq[key]))
        lastseq[key] = seq
        per[s].append((seq, ep, data[0] & 2, off, dc, data[8:508]))
    return per


def reassemble(pl, sn, s, stats):
    """Merge one stream's packets by sequence, check flags and offsets, return (records, drop sum, saturated)."""
    pl = sorted(pl)                                # the two-way merge: order by sequence
    seqs = [x[0] for x in pl]
    if seqs != list(range(len(seqs))):
        err('session %d stream %d: sequence numbers not 0..n-1 after the merge' % (sn, s))
    for x in pl:
        if (x[2] != 0) != (x[0] == 0):
            err('session %d stream %d: first flag %d on sequence %d' % (sn, s, x[2] != 0, x[0]))
    state, rem, hi = 0, 0, 0
    got, cur = [], bytearray()
    dsum, sat = 0, False
    for (seq, ep, fl, off, dc, pay) in pl:
        dsum += dc; sat |= dc == 63
        first_b = None
        padding = False
        stats[('pkt_start_at_boundary', 'pkt_start_header_split', 'pkt_start_in_payload')[state]] += 1
        for i, b in enumerate(pay):
            if padding:
                if b != 0:
                    err('session %d stream %d seq %d: data after a pad byte' % (sn, s, seq))
                    break
                continue
            if state == 0:
                if first_b is None:
                    first_b = i
                if b == 0:
                    padding = True; stats['padded'] += 1
                    continue
                hi = b & 15; cur = bytearray([b]); state = 1
            elif state == 1:
                cur.append(b); rem = (hi << 8) | b
                if rem == 0:
                    got.append(bytes(cur)); state = 0
                else:
                    state = 2
            else:
                cur.append(b); rem -= 1
                if rem == 0:
                    got.append(bytes(cur)); state = 0
        exp = 0x3ff if first_b is None else first_b
        if first_b is None:
            stats['pkt_no_boundary'] += 1
        if off != exp:
            err('session %d stream %d seq %d: offset %d, first boundary at %d' % (sn, s, seq, off, exp))
    if state != 0:
        stats['open_at_end'] += 1
    return got, dsum, sat


def check_test_records(got, sn, drops, trailing):
    last, gaps = None, 0
    for r in got:
        if r[0] >> 4 != 1:
            err('test record type %d' % (r[0] >> 4)); continue
        ctr = int.from_bytes(r[2:6], 'little')
        for i, b in enumerate(r[6:]):
            if b != (ctr + i) & 0xff:
                err('test record %d: byte %d = %02x' % (ctr, i, b)); break
        if last is not None:
            gaps += ctr - last - 1
        elif ctr != 0:
            gaps += ctr
        last = ctr
    if drops is not None and gaps + trailing != drops:
        err('session %d test stream: %d counter gaps + %d trailing drops, %d drops' % (sn, gaps, trailing, drops))
    return gaps


def main(a):
    if len(a) != 5:
        print(__doc__); return 2
    design = int(a[3], 0)
    smap = {}
    for kv in a[4].split(','):
        i, t = kv.split(':'); smap[int(t, 0)] = int(i)
    psess = sessions(a[1], 'P')
    rsess = sessions(a[2], 'R')
    if len(psess) != len(rsess):
        err('session count differs: packets %d producer %d' % (len(psess), len(rsess)))
        return 1
    stats = collections.Counter()
    for sn, (pk, rec) in enumerate(zip(psess, rsess)):
        per = parse_packets(pk, design, smap, sn, stats)
        want = collections.defaultdict(list)
        drops = collections.Counter()
        trailing = collections.Counter()           # drops after the stream's last committed record
        for r in rec:
            if r[0] == 'R':
                want[int(r[1])].append(bytes.fromhex(r[3])); trailing[int(r[1])] = 0
            elif r[0] == 'D':
                drops[int(r[1])] += 1; trailing[int(r[1])] += 1
        for s in sorted(set(list(per.keys()) + list(want.keys()))):
            got, dsum, sat = reassemble(per[s], sn, s, stats)
            w = want[s]
            if got != w:
                n = next((i for i in range(min(len(got), len(w))) if got[i] != w[i]), min(len(got), len(w)))
                err('session %d stream %d: records differ (%d received, %d committed, first difference at %d)'
                    % (sn, s, len(got), len(w), n))
            if dsum != drops[s] and not (sat and dsum <= drops[s]):
                err('session %d stream %d: headers report %d drops, producer dropped %d' % (sn, s, dsum, drops[s]))
            stats['records'] += len(got); stats['drops'] += drops[s]
            st_type = [t for t, i in smap.items() if i == s][0]
            if st_type == 7:
                check_test_records(got, sn, drops[s], trailing[s])
    print('checked: %s' % ', '.join('%s %d' % kv for kv in sorted(stats.items())))
    if errors:
        print('CHECK FAIL: %d errors' % len(errors)); return 1
    print('CHECK PASS'); return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
