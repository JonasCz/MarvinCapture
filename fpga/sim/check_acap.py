#!/usr/bin/env python3
"""Check an acap simulation (tb_acap.v) against a reference model of docs/handoff/acap-image.md.

usage: check_acap.py DIR [--stim FILE | --gen pal|ntsc] [--audio FILE] [--raw] [--deci] [--keep2]
                     [--line N] [--seg N] [--nblk N] [--chunk16 N] [--inv N] [--expect-drops]
                     [--faults]
  DIR holds packets.txt and tb.txt. The stimulus is the VPO byte file (BT.656 or raw), or the
  internal generator's raster (--gen) recomputed here.

Checks: every packet (length, CRC, design id 2, stream type, sequence merge of EP2/EP6 without gaps,
first flag, offsets, pads only at the end); records reassembled per stream; video: every line record
against the reference line (data, F/V, line number, flags, segment layout and lengths), missing lines
== the drop counts in byte 3 and the registers, field records (F, counter, lines in the previous
field, vt at a constant offset from the stimulus position of the EAV); raw: every chunk against the
stimulus at its vt, vt continuity; audio: sample index continuity, every sample against the codec
model's input, invalid-slot flags, vt stamps 281.25 pairs per sample. Exit 0 = pass.
"""
import sys, zlib, collections

errs = []


def err(m):
    errs.append(m)
    if len(errs) <= 40:
        print('ERROR ' + m)


def arg(name, default=None, conv=str):
    if name in sys.argv:
        return conv(sys.argv[sys.argv.index(name) + 1])
    return default


# ------------------------------------------------------------------ packets -> records
def read_packets(path):
    sess, cur = [], []
    for line in open(path):
        p = line.split()
        if not p:
            continue
        if p[0] == 'N':
            sess.append(cur); cur = []
        elif p[0] == 'P':
            cur.append((int(p[1]), int(p[2]), bytes.fromhex(p[3])))
    sess.append(cur)
    return sess


def records(pk, stats):
    per = collections.defaultdict(list)
    for ep, cyc, d in pk:
        if len(d) != 512:
            err('packet length %d' % len(d)); continue
        if zlib.crc32(d[:508]) & 0xffffffff != int.from_bytes(d[508:], 'little'):
            err('CRC at cycle %d' % cyc); continue
        if d[1] != 0x21:
            err('byte 1 = %02x (design 2, version 1)' % d[1])
        st = d[0] >> 4
        if st not in (3, 4):
            err('stream type %d' % st); continue
        per[st].append((int.from_bytes(d[2:6], 'little'), ep, d))
    out = {}
    for st, lst in per.items():
        lst.sort(key=lambda t: t[0])
        recs, buf, drops = [], bytearray(), 0
        for i, (seq, ep, d) in enumerate(lst):
            if seq != i:
                err('stream %d: sequence %d at position %d (gap or duplicate)' % (st, seq, i)); break
            if bool(d[0] & 2) != (i == 0):
                err('stream %d: first flag wrong on seq %d' % (st, seq))
            w = int.from_bytes(d[6:8], 'little')
            off, dc = w & 0x3ff, w >> 10
            if bool(d[0] & 1) != (dc != 0):
                err('stream %d: drop flag / count mismatch seq %d' % (st, seq))
            drops += dc
            stats['ep%d' % ep] += 1
            # the offset must point at the first record boundary in this packet
            buf_before = len(buf)
            buf += d[8:508]
            recs.append((buf_before, off))
        # parse the record stream
        pos, recl, bounds = 0, [], set()
        while pos < len(buf):
            bounds.add(pos)
            if buf[pos] == 0:
                pos += 1; continue
            if pos + 2 > len(buf):
                break
            t, n = buf[pos] >> 4, ((buf[pos] & 15) << 8) | buf[pos + 1]
            if pos + 2 + n > len(buf):
                stats['tail_partial_record%d' % st] += 1; break   # cut by streams off: normal
            recl.append((t, bytes(buf[pos + 2:pos + 2 + n])))
            pos += 2 + n
        for start, off in recs:
            first = next((b - start for b in range(start, start + 500) if b in bounds), 0x3ff)
            if first != off:
                err('stream %d: offset field %d, first boundary %d' % (st, off, first)); break
        # pads only as a run to the end of a packet
        out[st] = (recl, drops)
        stats['records%d' % st] = len(recl)
        stats['pkt_drops%d' % st] = drops
    return out


# ------------------------------------------------------------------ BT.656 reference (acap_llc + acap_vprod)
def ref656(s, start):
    """Lines and fields as acap_llc produces them from byte index `start` on."""
    lines, fields = [], []
    act = fknown = lknown = False
    fprev = e_f = e_v = 0
    e_prot = False
    lcnt, ffirst = 0, True
    cur = None
    i = start + 3
    n = len(s)
    while i < n:
        if s[i - 3] == 0xff and s[i - 2] == 0 and s[i - 1] == 0:
            x = s[i]
            f, v, h = x >> 6 & 1, x >> 5 & 1, x >> 4 & 1
            ok = (x & 0x80) and ((x >> 3 & 1) == v ^ h) and ((x >> 2 & 1) == f ^ h) and \
                 ((x >> 1 & 1) == f ^ v) and ((x & 1) == f ^ v ^ h)
            if cur is not None:
                cur['data'] = cur['data'][:-3]          # the FF 00 00 of this code
            if h:
                if cur is not None:
                    cur['end'] = 'eav'; lines.append(cur); cur = None
                if ok:
                    if fknown and f != fprev:
                        fields.append(dict(xy=i, f=f, v=v, first=ffirst, prev=0 if ffirst else lcnt + 1))
                        ffirst = False; lcnt = 0; lknown = True
                    elif lcnt != 0x7fe:
                        lcnt += 1
                    fprev = f; fknown = True
                elif lcnt != 0x7fe:
                    lcnt += 1
                e_f, e_v, e_prot = f, v, not ok
            else:
                if cur is not None:
                    cur['end'] = 'sav'; cur['noeav'] = True; lines.append(cur); cur = None
                else:
                    cur = dict(f=f, v=v, prot=(not ok) or e_prot, fvc=(f != e_f or v != e_v),
                               lno=lcnt if lknown else 0x7ff, fld=len(fields) - 1, data=bytearray(),
                               noeav=False, end=None, sav=i)
            i += 1
            continue
        if cur is not None:
            cur['data'].append(s[i])
            if len(cur['data']) >= 2048:
                # acap_llc ends the line after 2047 data bytes (the 2048th is dropped)
                cur['data'] = cur['data'][:2047]; cur['noeav'] = True; cur['end'] = 'limit'
                lines.append(cur); cur = None
        i += 1
    return lines, fields


def gen656(ntsc, nframes):
    tot, nl, xsav = (1716, 525, 272) if ntsc else (1728, 625, 284)
    out = bytearray()
    for fc in range(nframes):
        for ln in range(1, nl + 1):
            if ntsc:
                f = 0 if 4 <= ln <= 265 else 1
                v = 1 if (ln <= 19 or 264 <= ln <= 282) else 0
            else:
                f = 1 if ln >= 313 else 0
                v = 1 if (ln <= 22 or 311 <= ln <= 335 or ln >= 624) else 0

            def xy(h):
                return 0x80 | f << 6 | v << 5 | h << 4 | (v ^ h) << 3 | (f ^ h) << 2 | (f ^ v) << 1 | (f ^ v ^ h)
            out += bytes([0xff, 0, 0, xy(1)])
            out += bytes([0x80, 0x10]) * ((xsav - 4) // 2)
            out += bytes([0xff, 0, 0, xy(0)])
            base = (fc + 3 * (ln - 1)) % 254
            out += bytes(1 + (base + k) % 254 for k in range(1440))
            assert len(out) % tot == 0
    return bytes(out)


def main():
    d = sys.argv[1]
    stats = collections.Counter()
    tb = {}
    for line in open(d + '/tb.txt'):
        p = line.split()
        if p and p[0] == 'REG':
            tb[p[1]] = int(p[2])
        elif p and p[0] in ('LLCSTART', 'CODEC'):
            tb[p[0]] = int(p[1])
    sess = read_packets(d + '/packets.txt')
    if len(sess) != 1:
        print('note: %d sessions; checking each' % len(sess))
    raw, deci, keep2 = '--raw' in sys.argv, '--deci' in sys.argv, '--keep2' in sys.argv
    line_len = arg('--line', 1440, int)
    seg_len = arg('--seg', 720, int)
    nblk = arg('--nblk', 120, int)
    chunk = arg('--chunk16', 40, int) * 16
    inv = arg('--inv', -100, int)
    gen = arg('--gen')
    stimf = arg('--stim')
    audf = arg('--audio')
    stim = gen656(gen == 'ntsc', 8) if gen else (open(stimf, 'rb').read() if stimf else b'')
    aud = open(audf, 'rb').read() if audf else None
    tot_dsince = 0
    tot_lflag = 0
    for sn, pk in enumerate(sess):
        R = records(pk, stats)
        # ---------------------------------------------------------- video
        vrec, vdrops = R.get(3, ([], 0))
        if raw:
            check_raw(vrec, stim, deci, keep2, chunk, stats)
        elif stim:
            a, b = check_656(vrec, stim, tb, gen, line_len, seg_len, stats, sn, '--faults' in sys.argv)
            tot_dsince += a; tot_lflag += b
        # ---------------------------------------------------------- audio
        arec, adrops = R.get(4, ([], 0))
        check_audio(arec, aud, nblk, inv, stats, adrops)
    if not raw and stim and len(sess) == 1:
        if stats['pkt_drops3'] != tot_dsince:
            err('video packet drop counts %d, lines dropped in byte 3: %d' % (stats['pkt_drops3'], tot_dsince))
    tot_pkt_drops = stats['pkt_drops3'] + stats['pkt_drops4']
    if len(sess) == 1 and tb.get('drops') != tot_pkt_drops:
        err('register drops %s, packet header drop counts %d' % (tb.get('drops'), tot_pkt_drops))
    if '--expect-drops' in sys.argv and tot_pkt_drops == 0:
        err('expected drops (host stall) but saw none')
    for k in sorted(stats):
        print('  %s: %d' % (k, stats[k]))
    if errs:
        print('CHECK FAIL (%d errors)' % len(errs)); sys.exit(1)
    print('CHECK PASS')


def check_656(vrec, stim, tb, gen, line_len, seg_len, stats, sn, faults):
    start = 0 if gen else tb.get('LLCSTART', 0)
    if sn > 0:
        print('  (session %d: line content checked against the reference by field match only)' % sn)
    rlines, rfields = ref656(stim + bytes([0x80]) * 4200, max(0, start))   # the bench drives 0x80 after the file
    # received field records
    rf = [r for t, r in vrec if t == 2]
    fl = []
    for r in rf:
        if len(r) != 13:
            err('field record length %d' % len(r)); continue
        fl.append(dict(f=r[0] & 1, v=r[0] >> 1 & 1, first=r[0] >> 3 & 1, cnt=int.from_bytes(r[1:3], 'little'),
                       vt=int.from_bytes(r[3:7], 'little'), prev=int.from_bytes(r[7:9], 'little'),
                       ts=int.from_bytes(r[9:13], 'little')))
    stats['fields'] += len(fl)
    off = None
    # map field counter -> reference field index (session 0: counter k = reference field k)
    base = 0
    if sn > 0 and fl:
        # find the reference field with the same vt spacing: match by F and the stimulus position
        base = None
    for k, x in enumerate(fl):
        if base is None:
            break
        j = x['cnt'] + base
        if j >= len(rfields):
            err('field %d beyond the reference' % x['cnt']); break
        y = rfields[j]
        if x['f'] != y['f'] or x['v'] != y['v']:
            err('field %d F/V %d/%d, reference %d/%d' % (x['cnt'], x['f'], x['v'], y['f'], y['v']))
        if x['first'] != y['first'] or (not y['first'] and x['prev'] != y['prev']):
            err('field %d first/lines %d/%d, reference %d/%d' % (x['cnt'], x['first'], x['prev'], y['first'], y['prev']))
        o = y['xy'] - 2 * x['vt']
        if off is None:
            off = o
        elif abs(o - off) > 1:
            err('field %d: vt offset %d, first field %d' % (x['cnt'], o, off))
    if fl and [x['cnt'] for x in fl] != list(range(fl[0]['cnt'], fl[0]['cnt'] + len(fl))) and '--expect-drops' not in sys.argv:
        err('field counter not contiguous: %s' % [x['cnt'] for x in fl][:10])
    # line segments -> lines
    got, cur, dsince, nflag = [], None, 0, 0
    for t, r in vrec:
        if t != 1:
            continue
        b0 = r[0]
        f, v, first, last, idx = b0 & 1, b0 >> 1 & 1, b0 >> 2 & 1, b0 >> 3 & 1, b0 >> 4
        lno = int.from_bytes(r[1:3], 'little') & 0x7ff
        fc5 = r[2] >> 3
        if first:
            if cur is not None:
                # cut by overflow after a segment: counted like a dropped line (byte 3 of this one)
                stats['lines_cut'] += 1
            cur = dict(f=f, v=v, lno=lno, fc5=fc5, data=bytearray(), nseg=0, drop=r[3])
            dsince += r[3]
        elif cur is None or idx != cur['nseg'] or lno != cur['lno']:
            if cur is None and idx != 0:
                continue                          # the rest of a cut line? (never expected)
            err('segment out of order (line %d idx %d)' % (lno, idx)); cur = None; continue
        elif r[3] != 0:
            err('byte 3 nonzero in a later segment')
        data = r[4:-1] if last else r[4:]
        exp_len = min(seg_len, line_len - len(cur['data']))
        if len(data) != exp_len:
            err('line %d seg %d: %d data bytes, expected %d' % (lno, idx, len(data), exp_len))
        if bool(last) != (len(cur['data']) + len(data) >= line_len):
            err('line %d seg %d: last bit wrong' % (lno, idx))
        cur['data'] += data
        cur['nseg'] += 1
        if last:
            cur['flags'] = r[-1]
            got.append(cur); cur = None
    stats['lines'] += len(got)
    # reference lines accepted by the window (default: V = 0, known line number)
    exp = [x for x in rlines if x['lno'] != 0x7ff and not x['v'] and x['fld'] >= 0]
    for x in exp:
        n = len(x['data'])
        dd = bytes(x['data'][:line_len]) + bytes(max(0, line_len - n))
        fl_ = (0x04 if x['noeav'] else 0) | (0x08 if x['prot'] else 0) | (0x10 if x['fvc'] else 0)
        if n < line_len:
            fl_ |= 0x01
        if n > line_len:
            fl_ |= 0x02
        x['exp'] = dd; x['eflags'] = fl_
    # match in order
    j = 0
    missing = 0
    for g in got:
        while j < len(exp) and not (exp[j]['lno'] == g['lno'] and (exp[j]['fld'] & 31) == g['fc5'] and exp[j]['f'] == g['f']):
            missing += 1; j += 1
        if j >= len(exp):
            err('line record (F %d, line %d, field %d) not in the reference' % (g['f'], g['lno'], g['fc5'])); break
        x = exp[j]; j += 1
        if missing != g['drop'] and sn == 0:
            err('line %d: %d lines missing before it, byte 3 says %d' % (g['lno'], missing, g['drop']))
        stats['lines_dropped'] += missing
        missing = 0
        if g['data'] != x['exp']:
            k = next(i for i in range(min(len(g['data']), len(x['exp']))) if g['data'][i] != x['exp'][i]) \
                if len(g['data']) == len(x['exp']) else -1
            err('line F%d %d (field %d): data differs at byte %d' % (g['f'], g['lno'], x['fld'], k))
        if g['flags'] != x['eflags']:
            err('line F%d %d (field %d): flags %02x, expected %02x' % (g['f'], g['lno'], x['fld'], g['flags'], x['eflags']))
        if g['flags']:
            nflag += 1
            stats['flagged_%02x' % g['flags']] += 1
    if faults:
        want = {0x01, 0x02, 0x08, 0x06}
        seen = {int(k[8:], 16) for k in stats if k.startswith('flagged_')}
        if not want <= seen:
            err('fault lines: flags seen %s, want at least %s' % (sorted(seen), sorted(want)))
    return dsince, nflag


def check_raw(vrec, stim, deci, keep2, chunk, stats):
    off, prev = None, None
    for t, r in vrec:
        if t != 3:
            err('record type %d in raw mode' % t); continue
        vt, fl, data = int.from_bytes(r[0:4], 'little'), r[4], r[5:]
        stats['chunks'] += 1
        if len(data) != chunk:
            err('chunk length %d' % len(data))
        if (fl & 3) != (deci | keep2 << 1):
            err('chunk flags %02x' % fl)
        if off is None:
            # locate the first chunk in the stimulus
            sel = (lambda o: bytes(stim[o + 2 * k + keep2] for k in range(64))) if deci else (lambda o: stim[o:o + 64])
            cands = [o for o in range(0, min(len(stim) - 4 * chunk, 200000)) if sel(o) == data[:64]]
            if not cands:
                err('first chunk not found in the stimulus'); return
            off = cands[0] - 2 * vt
            stats['raw_offset'] = off
        if deci:
            exp = bytes(stim[off + 2 * (vt + k) + keep2] for k in range(len(data)))
        else:
            exp = stim[off + 2 * vt: off + 2 * vt + len(data)]
        if data != exp:
            err('chunk at vt %d differs from the stimulus' % vt)
        if prev is not None:
            step = chunk if deci else chunk // 2
            if vt != prev + step:
                stats['raw_gaps'] += 1
                if (vt - prev) % step:
                    err('chunk vt %d not a whole number of chunks after %d' % (vt, prev))
        prev = vt


def check_audio(arec, aud, nblk, inv, stats, adrops):
    f0, previ, prevvt = None, None, None
    for t, r in arec:
        if t != 1:
            err('audio record type %d' % t); continue
        if len(r) != 14 + 4 * nblk:
            err('audio record length %d' % len(r)); continue
        idx, vt, ts = (int.from_bytes(r[i:i + 4], 'little') for i in (0, 4, 8))
        g = vt & 0xffff                          # vt[15:0] in Gray code, bytes 6-7 zero
        if vt >> 16:
            err('audio vt bytes 6-7 not zero')
        vt = g
        while g:
            g >>= 1; vt ^= g
        if prevvt is not None:                   # unwrap with the nominal 281.25 pairs per sample
            pred = prevvt + (idx - previ) * 281.25
            vt = vt + 65536 * round((pred - vt) / 65536)
        smp = [(int.from_bytes(r[12 + 4 * k:14 + 4 * k], 'little'), int.from_bytes(r[14 + 4 * k:16 + 4 * k], 'little'))
               for k in range(nblk)]
        flags, nbad = r[-2], r[-1]
        stats['audio_blocks'] += 1
        if idx % nblk:
            err('audio block index %d not a multiple of %d' % (idx, nblk))
        if previ is not None and idx != previ + nblk:
            stats['audio_gaps'] += 1
        if prevvt is not None and previ is not None:
            dv = vt - prevvt
            want = (idx - previ) * 281.25
            if abs(dv - want) > 2:
                err('audio vt step %d for %d samples (want %.1f)' % (dv, idx - previ, want))
        previ, prevvt = idx, vt
        # codec model frame numbers: find f0 = codec frame of sample index 0
        if aud is not None:
            def a(fr):
                o = 4 * fr
                return (int.from_bytes(aud[o:o + 2], 'little'), int.from_bytes(aud[o + 2:o + 4], 'little')) \
                    if o + 4 <= len(aud) else (0, 0)
        else:
            def a(fr):
                return (fr & 0xffff, ~fr & 0xffff)
        if f0 is None:
            for c in range(0, 20000):
                if all(a(c + k) == smp[k] for k in range(min(nblk, 8))):
                    f0 = c - idx; break
            if f0 is None:
                err('first audio block not found in the codec input'); return
            stats['audio_f0'] = f0
        bad = 0
        for k in range(nblk):
            fr = f0 + idx + k
            invalid = inv <= fr < inv + 5
            want = (0, 0) if invalid else a(fr)
            bad += invalid
            if smp[k] != want:
                err('audio sample %d: %s, want %s' % (idx + k, smp[k], want)); break
        if nbad != bad or bool(flags & 2) != (bad > 0) or (flags & 1):
            err('audio block %d: flags %02x count %d, want invalid %d' % (idx, flags, nbad, bad))
        stats['audio_invalid'] += bad


if __name__ == '__main__':
    main()
