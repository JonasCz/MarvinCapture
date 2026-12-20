#!/usr/bin/env python3
"""Check an acap simulation (tb_acap.v) against a reference model of docs/reference/fpga-acap.md,
format version 2 (one record per line period, with that period's audio).

usage: check_acap.py DIR [--stim FILE | --gen pal|ntsc] [--audio FILE] [--raw] [--deci] [--keep2]
                     [--line N] [--lpairs N] [--rawp N] [--inv N] [--expect-vdrop] [--faults] [--synth]
                     [--decoded FILE [--expect-coded N]] [--design N] [--llc-stop] [--slip-guard]
  DIR holds packets.txt and tb.txt. The stimulus is the VPO byte file (BT.656 or raw), or the
  internal generator's raster (--gen) recomputed here.

Checks: every packet (length, CRC, design id 2, stream type 3, sequence merge of EP2/EP6 without
gaps, first flag, offsets); records reassembled; every record against the reference period
sequence (BT.656: EAV-to-EAV periods and synthetic ones after line_pairs + 32 pairs without an EAV;
raw: fixed periods): flags, line numbers, field counter, payload bytes (truncated / padded),
line flags; VDROP stubs and dropped records accounted; audio: the sample index runs on exactly
(gaps only where records are missing), every sample equals the codec model's input at its index,
invalid-slot flags, and each record's samples belong to its period (index vs period start within
+-2 samples). Coded raw records (byte 0 b2, the line coder): their payload is taken from --decoded
(test_pin_acap --raw-out: the host decoder's output, "rec flags hex" per raw record, "N" between
sessions) and must equal the stimulus like an uncoded one; --expect-coded N: at least N coded.
--llc-stop (raw): LLC stopped during the stream (tb +llc_stop_at): the first record after the LLC
side's restart carries line flag b7 CLK (at least one required) and is anchored in the stimulus anew;
the record the stop cut (SHORT or TIMEOUT) is not compared. Without it, CLK is an error.
--slip-guard (raw, LLC clocked directly with glitch edges): every record that differs from the
stimulus must be followed within 6 records by one with line flag b3 SLIP (the slip guard skipped a
byte), after which the records match again at the same offset; at least one SLIP. Without it, SLIP
is an error.
Exit 0 = pass.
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


PAIRS_PER_SAMPLE = 281.25
DIAG_TRAILER = 12                         # acap_diag record trailer (record byte 5 b6)
DESIGN = arg('--design', 2, int)          # 2 acap, 4 araw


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
    lst = []
    for ep, cyc, d in pk:
        if len(d) != 512:
            err('packet length %d' % len(d)); continue
        if zlib.crc32(d[:508]) & 0xffffffff != int.from_bytes(d[508:], 'little'):
            err('CRC at cycle %d' % cyc); continue
        if d[1] != (DESIGN << 4 | 1):
            err('byte 1 = %02x (design %d, version 1)' % (d[1], DESIGN))
        if d[0] >> 4 != 3:
            err('stream type %d' % (d[0] >> 4)); continue
        lst.append((int.from_bytes(d[2:6], 'little'), ep, d))
        stats['ep%d' % ep] += 1
    lst.sort(key=lambda t: t[0])
    buf, starts, drops = bytearray(), [], 0
    for i, (seq, ep, d) in enumerate(lst):
        if seq != i:
            err('sequence %d at position %d' % (seq, i)); break
        if bool(d[0] & 2) != (i == 0):
            err('first flag wrong on seq %d' % seq)
        w = int.from_bytes(d[6:8], 'little')
        off, dc = w & 0x3ff, w >> 10
        if bool(d[0] & 1) != (dc != 0):
            err('drop flag / count mismatch seq %d' % seq)
        drops += dc
        starts.append((len(buf), off, dc))
        buf += d[8:508]
    pos, recl, bounds, pads = 0, [], {}, set()
    while pos < len(buf):
        if buf[pos] == 0:
            pads.add(pos); pos += 1; continue
        if pos + 2 > len(buf):
            break
        t, n = buf[pos] >> 4, ((buf[pos] & 15) << 8) | buf[pos + 1]
        if pos + 2 + n > len(buf):
            stats['tail_partial_record'] += 1; break
        bounds[pos] = len(recl)
        recl.append([t, bytes(buf[pos + 2:pos + 2 + n]), 0])
        pos += 2 + n
    for start, off, dc in starts:
        if start + 500 > pos:
            break                                 # the parse stopped earlier (a record cut at the end)
        fb = next((b - start for b in range(start, start + 500) if b in bounds or b in pads), 0x3ff)
        if fb != off:
            err('offset field %d, first boundary %d' % (off, fb)); break
        # the drop count belongs before the first record that starts in this packet (or a later one)
        if dc:
            nb = next((b for b in range(start, len(buf)) if b in bounds), None)
            if nb is not None:
                recl[bounds[nb]][2] += dc
    stats['pkt_drops'] += drops
    return recl


def parse(r):
    b = r[1]
    if r[0] != 1 or len(b) < 7:
        err('record type %d length %d' % (r[0], len(b))); return None
    n = b[5] & 7
    dg = None
    if b[5] & 0x40:                           # acap_diag: a 12-byte trailer after the samples
        if len(b) < 7 + 4 * n + DIAG_TRAILER:
            err('record too short for its diag trailer'); return None
        dg, b = b[len(b) - DIAG_TRAILER:], b[:len(b) - DIAG_TRAILER]
    plen = len(b) - 7 - 4 * n
    if plen < 0:
        err('record too short for %d samples' % n); return None
    smp = [(int.from_bytes(b[7 + plen + 4 * k:9 + plen + 4 * k], 'little'),
            int.from_bytes(b[9 + plen + 4 * k:11 + plen + 4 * k], 'little')) for k in range(n)]
    return dict(f=b[0] & 1, v=b[0] >> 1 & 1, fstart=b[0] >> 2 & 1, synth=b[0] >> 3 & 1, resync=b[0] >> 4 & 1,
                vdrop=b[0] >> 5 & 1, pay=b[0] >> 6 & 1, raw=b[0] >> 7, coded=(b[0] >> 7) & (b[0] >> 2) & 1, w12=int.from_bytes(b[1:3], 'little'),
                first=int.from_bytes(b[3:5], 'little'), n=n, sovf=b[5] >> 3 & 1, nrdy=b[5] >> 4 & 1,
                inval=b[5] >> 5 & 1, lfl=b[6], payload=b[7:7 + plen], smp=smp, drops=r[2], dg=dg)


# ------------------------------------------------------------------ BT.656 reference (acap_llc)
def ref656(s, start, lpairs):
    """Line periods as acap_llc cuts them from byte index `start` on: list of dicts (start byte,
    F, V, flags, line number, data)."""
    per = []
    fknown = lknown = synth_run = False
    synth_n = 0
    fprev = 0
    lcnt = 0
    cur = None
    i = start + 3
    n = len(s)
    last_b = None
    limit = 2 * (lpairs + 32)

    def close(c, noeav):
        if c is None:
            return
        c['noeav'] = c['noeav'] or noeav
        per.append(c)

    while i < n:
        # the timer: no boundary for line_pairs + 32 pairs
        if last_b is not None and i - last_b >= limit:
            act = cur is not None and cur['act']
            close(cur, act)
            if lcnt != 0x7fe:
                lcnt += 1
            cur = dict(start=i, f=cur['f'] if cur else 0, v=cur['v'] if cur else 0, fstart=0, synth=1,
                       resync=0, lno=lcnt if lknown else 0x7ff, prot=False, fvc=False, act=False,
                       had_sav=False, data=bytearray(), noeav=False, lknown=lknown)
            synth_run = True
            synth_n += 1
            last_b = i
        if s[i - 3] == 0xff and s[i - 2] == 0 and s[i - 1] == 0:
            x = s[i]
            f, v, h = x >> 6 & 1, x >> 5 & 1, x >> 4 & 1
            ok = bool(x & 0x80) and ((x >> 3 & 1) == v ^ h) and ((x >> 2 & 1) == f ^ h) and \
                ((x >> 1 & 1) == f ^ v) and ((x & 1) == f ^ v ^ h)
            if cur is not None and cur['act']:
                cur['data'] = cur['data'][:-3]          # the FF 00 00 of this code
            if h:
                close(cur, False)
                long_loss = synth_run and synth_n >= 2
                fs = ok and fknown and f != fprev and not long_loss
                synth_n = 0
                if long_loss:
                    lknown = False                # numbers unknown until the next F change
                elif fs:
                    lcnt = 0; lknown = True
                elif lcnt != 0x7fe:
                    lcnt += 1
                cur = dict(start=i, f=f, v=v, fstart=int(fs), synth=0, resync=int(synth_run),
                           lno=(lcnt if lknown else 0x7ff), prot=not ok, fvc=False, act=False,
                           had_sav=False, data=bytearray(), noeav=False, lknown=lknown)
                if ok:
                    fprev = f; fknown = True
                synth_run = False
                last_b = i
            elif cur is not None:
                if cur['act']:
                    cur['act'] = False; cur['noeav'] = True
                elif not cur['had_sav']:
                    cur['act'] = True; cur['had_sav'] = True; cur['sav'] = i
                    cur['prot'] = cur['prot'] or not ok
                    cur['fvc'] = f != cur['f'] or v != cur['v']
                    if cur['synth']:
                        cur['fvc'] = False
            i += 1
            continue
        if cur is not None and cur['act']:
            cur['data'].append(s[i])
        i += 1
    return per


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
    return bytes(out)


# ------------------------------------------------------------------ checks
def check_656(recs, per, line_len, stats, faults, sn):
    """recs: parsed records of one session; per: reference periods (from the LLC start)."""
    j = 0
    fc = 31
    skipped = 0
    for k, r in enumerate(recs):
        # records dropped whole: the drop count comes in a later packet header, so realign by content
        def match(x):
            return (x['f'], x['v'], x['fstart'], x['synth'], x['lno']) == \
                   (r['f'], r['v'], r['fstart'], r['synth'], r['w12'] & 0x7ff)
        if j < len(per) and not match(per[j]):
            jj = next((t for t in range(j + 1, min(len(per), j + 300)) if match(per[t])), None)
            if jj is not None:
                for t in range(j, jj):
                    fc = (fc + per[t]['fstart']) & 31
                skipped += jj - j; j = jj
        if j >= len(per):
            err('record %d beyond the reference (%d periods)' % (k, len(per))); return
        x = per[j]; j += 1
        if x['fstart']:
            fc = (fc + 1) & 31
        want_pay = x['lknown'] and not x['v'] and not x['synth']
        for key in ('f', 'v', 'fstart', 'synth', 'resync'):
            if r[key] != x[key]:
                err('record %d (period at byte %d): %s %d, reference %d' % (k, x['start'], key, r[key], x[key])); break
        lno = r['w12'] & 0x7ff
        if lno != x['lno'] or (x['lknown'] and (r['w12'] >> 11) != fc):
            err('record %d: line %d field %d, reference %d / %d' % (k, lno, r['w12'] >> 11, x['lno'], fc))
        if r['raw']:
            err('record %d: RAW flag in BT.656 mode' % k)
        if r['pay'] != (want_pay and not r['vdrop']) or (r['vdrop'] and not want_pay):
            err('record %d: payload %d vdrop %d, window wants %d' % (k, r['pay'], r['vdrop'], want_pay))
        stats['vdrop'] += r['vdrop']
        stats['synth'] += r['synth']
        n = len(x['data'])
        lf = (0x04 if x['noeav'] else 0) | (0x08 if x['prot'] else 0) | (0x10 if x['fvc'] else 0)
        if r['pay']:
            stats['lines'] += 1
            exp = bytes(x['data'][:line_len]) + bytes(max(0, line_len - n))
            if n < line_len:
                lf |= 0x01
            if n > line_len:
                lf |= 0x02
            if r['payload'] != exp:
                if len(r['payload']) != len(exp):
                    err('record %d: payload %d bytes, expected %d' % (k, len(r['payload']), len(exp)))
                else:
                    d = next(i for i in range(len(exp)) if r['payload'][i] != exp[i])
                    err('record %d (line F%d %d): payload differs at byte %d' % (k, x['f'], x['lno'], d))
        else:
            stats['stubs'] += 1
            if r['payload']:
                err('record %d: payload bytes without the PAYLOAD flag' % k)
        # no payload: SHORT / LONG are not applied; the LLC flags still are
        if r['lfl'] != lf and not (x['synth'] and r['lfl'] & ~0x04 == lf & ~0x04):
            err('record %d (line F%d %d%s): line flags %02x, expected %02x'
                % (k, x['f'], x['lno'], ' synth' if x['synth'] else '', r['lfl'], lf))
        if r['lfl'] and r['pay']:
            stats['flagged_%02x' % r['lfl']] += 1
        r['pstart'] = x['start']
        r['pidx'] = j - 1
    stats['records_dropped'] += skipped
    if faults:
        want = {0x01, 0x02, 0x08}
        seen = {int(k[8:], 16) for k in stats if k.startswith('flagged_')}
        if not want <= seen:
            err('fault lines: flags seen %s, want at least %s' % (sorted(seen), sorted(want)))


def read_decoded(path):
    sess, cur = [], {}
    for line in open(path):
        p = line.split()
        if not p:
            continue
        if p[0] == 'N':
            sess.append(cur); cur = {}
            continue
        cur[int(p[0]) & 0xffff] = (int(p[1], 16), bytes.fromhex(p[2]) if len(p) > 2 else b'')
    sess.append(cur)
    return sess


def check_raw(recs, stim, deci, keep2, rawp, stats, dec=None, llc_stop=False, slip_guard=False):
    off = None
    last_b = 0
    bad = []                                  # slip guard: differing records not yet resolved
    for k, r in enumerate(recs):
        if r['raw'] and r['lfl'] & 0x08:
            stats['slip_fixed'] += 1
            if not slip_guard:
                err('raw record %d (counter %d): SLIP without glitches' % (k, r['w12']))
            for q in bad:
                if k - q > 6:
                    err('raw record %d differs, the SLIP came %d records later' % (q, k - q))
            stats['slip_records'] += len(bad)
            bad = []
        if not r['raw']:
            err('record %d without RAW' % k); continue
        cnt = r['w12']
        if r['lfl'] & 0x80:
            stats['clk_restart'] += 1
            if not llc_stop:
                err('raw record %d (counter %d): CLK (LLC side restarted) without an LLC stop' % (k, cnt))
            off = None                        # a new LLC time base: anchor again
        cut = llc_stop and r['lfl'] & 0x21 and off is not None
        if cut:
            stats['raw_cut'] += 1
        stats['raw_records'] += 1
        if r['drops']:
            stats['records_dropped'] += r['drops']
        if not r['pay']:
            stats['vdrop'] += r['vdrop']
            continue
        data = r['payload']
        if r['coded']:
            stats['coded'] += 1
            stats['coded_bytes'] += len(data)
            if dec is None or cnt not in dec:
                err('coded record %d (counter %d): no decoded payload' % (k, cnt)); continue
            fl, data = dec[cnt]
            if fl & 0x40000:
                err('coded record %d (counter %d): not decodable' % (k, cnt)); continue
            if fl & 0x80000:                  # the host put Y first: back to VPO order
                data = bytes(data[i ^ 1] for i in range(len(data)))
                stats['host_swapped'] += 1
            stats['coded_raw_bytes'] += len(data)
        if len(data) != (rawp if deci else 2 * rawp):
            err('raw record %d: %d bytes' % (k, len(data))); continue
        if off is None:
            sel = (lambda o: bytes(stim[o + 2 * i + keep2] for i in range(64))) if deci else (lambda o: stim[o:o + 64])
            c = [o for o in range(last_b, min(len(stim) - 4 * len(data), last_b + 300000)) if sel(o) == data[:64]]
            if not c:
                err('raw record %d (counter %d) not found in the stimulus' % (k, cnt)); return
            off = c[0] - 2 * rawp * cnt
            stats.setdefault('raw_offset', off)
        b = off + 2 * rawp * cnt
        last_b = b
        exp = bytes(stim[b + 2 * i + keep2] for i in range(rawp)) if deci else stim[b:b + 2 * rawp]
        if cut:
            pass                              # cut by the LLC stop: padded / truncated, not compared
        elif r['lfl'] & 0x40:
            stats['raw_lost'] += 1
        elif data != exp:
            if slip_guard and not r['lfl'] & 0x08:
                bad.append(k)
            elif not slip_guard:
                err('raw record %d (counter %d) differs from the stimulus' % (k, cnt))
        r['pstart'] = b
    for q in bad:
        if len(recs) - q > 6:
            err('raw record %d differs from the stimulus (no SLIP after it)' % q)


def check_audio(recs, aud, inv, stats):
    def a(fr):
        if aud is None:
            return (fr & 0xffff, ~fr & 0xffff)
        o = 4 * fr
        return (int.from_bytes(aud[o:o + 2], 'little'), int.from_bytes(aud[o + 2:o + 4], 'little')) \
            if 0 <= o and o + 4 <= len(aud) else (0, 0)
    f0 = None
    nxt = None
    idx_ext = None
    fit = None
    for k, r in enumerate(recs):
        if r['nrdy']:
            err('record %d: codec not ready' % k)
        if r['sovf'] and not ('--llc-stop' in sys.argv and r['lfl'] & 0x21):
            err('record %d: sample overflow' % k)   # (the record an LLC stop cut: the codec model ran on)
        if r['lfl'] & 0x80 and r['raw']:
            fit = None                        # a new LLC time base (LLC stopped, the codec model ran on)
        if nxt is not None:
            gap = (r['first'] - nxt) & 0xffff
            if gap:
                stats['samples_lost'] += gap
            idx_ext += gap
        else:
            idx_ext = r['first']
        stats['samples'] += r['n']
        stats['n%d' % r['n']] += 1
        if r['n'] and f0 is None:
            for c in range(0, 30000):
                if all(a(c + q) == r['smp'][q] for q in range(min(r['n'], 4))) and \
                        all(a(c + q) != (0, 0) or True for q in range(1)):
                    f0 = c - idx_ext; break
            if f0 is None:
                err('first samples not found in the codec input'); return
            stats['audio_f0'] = f0
        bad = 0
        for q, s in enumerate(r['smp']):
            fr = f0 + idx_ext + q
            invalid = inv <= fr < inv + 5
            bad += invalid
            if s != ((0, 0) if invalid else a(fr)):
                err('record %d sample %d (index %d): %s, want %s' % (k, q, idx_ext + q, s, a(fr))); break
        if bool(r['inval']) != (bad > 0):
            err('record %d: invalid flag %d, invalid samples %d' % (k, r['inval'], bad))
        stats['audio_invalid'] += bad
        # the samples belong to this record's period: index vs period start (pairs / 281.25)
        if 'pstart' in r:
            e = (r['pstart'] / 2) / PAIRS_PER_SAMPLE - idx_ext
            if fit is None:
                fit = e
            elif abs(e - fit) > 2.0:
                err('record %d: first sample index %d is %.1f samples off its period' % (k, idx_ext, e - fit))
                fit = e
        idx_ext += r['n']
        nxt = (r['first'] + r['n']) & 0xffff


def main():
    d = sys.argv[1]
    stats = collections.Counter()
    tb = {}
    for line in open(d + '/tb.txt'):
        p = line.split()
        if p and p[0] == 'REG':
            tb[p[1]] = int(p[2])
        elif p and p[0] in ('LLCSTART', 'CODEC'):
            tb.setdefault(p[0], int(p[1]))
    raw, deci, keep2 = '--raw' in sys.argv, '--deci' in sys.argv, '--keep2' in sys.argv
    line_len = arg('--line', 1440, int)
    lpairs = arg('--lpairs', 864, int)
    rawp = arg('--rawp', 432, int)
    inv = arg('--inv', -100, int)
    gen = arg('--gen')
    stimf = arg('--stim')
    audf = arg('--audio')
    stim = gen656(gen == 'ntsc', 8) if gen else (open(stimf, 'rb').read() if stimf else b'')
    aud = open(audf, 'rb').read() if audf else None
    sess = read_packets(d + '/packets.txt')
    decf = arg('--decoded')
    if decf and not decf.startswith('/'):
        decf = d + '/' + decf                 # relative to DIR (the repository path has spaces)
    decs = read_decoded(decf) if decf else None
    tot_drops = 0
    for sn, pk in enumerate(sess):
        recs = [x for x in (parse(r) for r in records(pk, stats)) if x is not None]
        stats['records'] += len(recs)
        tot_drops += sum(r['drops'] for r in recs)
        if raw:
            check_raw(recs, stim, deci, keep2, rawp, stats, decs[sn] if decs and sn < len(decs) else None,
                      '--llc-stop' in sys.argv, '--slip-guard' in sys.argv)
        elif any(r['raw'] == 0 and r['coded'] for r in recs):
            err('CODED flag outside raw mode')
        elif stim:
            start = 0 if gen else tb.get('LLCSTART', 0)
            per = ref656(stim + bytes([0x80]) * 1500000, max(0, start), lpairs)
            check_656(recs, per, line_len, stats, '--faults' in sys.argv, sn)
        check_audio(recs, aud, inv, stats)
    if '--expect-vdrop' in sys.argv and stats['vdrop'] == 0:
        err('expected VDROP stubs (host stall) but saw none')
    if '--slip-guard' in sys.argv and stats['slip_fixed'] == 0:
        err('expected a record with SLIP (slip guard) but saw none')
    if '--llc-stop' in sys.argv and stats['clk_restart'] == 0:
        err('expected a record with CLK (LLC side restarted) but saw none')
    if '--synth' in sys.argv and stats['synth'] == 0:
        err('expected synthetic lines but saw none')
    if not raw and len(sess) == 1 and stats['records_dropped'] != stats['pkt_drops']:
        err('records missing %d, packet drop counts %d' % (stats['records_dropped'], stats['pkt_drops']))
    if len(sess) == 1 and tb.get('drops') != stats['pkt_drops']:
        err('register drops %s, packet header drop counts %d' % (tb.get('drops'), stats['pkt_drops']))
    if stats['records'] == 0:
        err('no records')
    if stats['coded_bytes']:
        print('  coded ratio: %.3f (%d raw bytes in %d coded payload bytes)'
              % (stats['coded_raw_bytes'] / stats['coded_bytes'], stats['coded_raw_bytes'], stats['coded_bytes']))
    if stats['coded'] < arg('--expect-coded', 0, int):
        err('coded records %d, expected at least %s' % (stats['coded'], arg('--expect-coded')))
    for k in sorted(stats):
        print('  %s: %s' % (k, stats[k]))
    if errs:
        print('CHECK FAIL (%d errors)' % len(errs)); sys.exit(1)
    print('CHECK PASS')


if __name__ == '__main__':
    main()
