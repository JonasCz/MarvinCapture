#!/usr/bin/env python3
"""Check an acap simulation (tb_acap.v) against a reference model of docs/reference/fpga-acap.md: packet
format version 2 (HDL rev 8): one record per line period with its video, audio packets beside them.

usage: check_acap.py DIR [--stim FILE | --gen pal|ntsc] [--audio FILE] [--raw] [--deci] [--keep2]
                     [--line N] [--lpairs N] [--rawp N] [--inv N] [--direct] [--expect-vdrop] [--expect-aloss]
                     [--faults] [--synth] [--expect-coded N] [--expect-uncoded N] [--force-raw] [--design N]
                     [--llc-stop] [--slip-guard] [--llc-ppm N] [--expect-lost]
  DIR holds packets.txt and tb.txt. The stimulus is the VPO byte file (BT.656 or raw), or the
  internal generator's raster (--gen) recomputed here.

Checks: every video packet (length, CRC, design id, format version, stream type 3, sequence merge of
EP2/EP6 without gaps, first flag, offsets; --direct: all on EP2, EP6 has the audio, 8 packets per 512
bytes); records reassembled; every record against the reference period sequence (BT.656: EAV-to-EAV
periods and synthetic ones after line_pairs + 32 pairs without an EAV; raw: fixed periods): flags, line
numbers, field counter, payload bytes (truncated / padded), line flags; coded payloads are decoded with
acap_codec.py, which also proves them bit-exact; coder A lines are re-encoded and compared, too. VDROP
records and dropped records are accounted; without --expect-vdrop there must be none. The records missing
(line numbers, raw counter) must equal the register's drop count. The header's fill quartile must be that of
the fill the bench counted (tb.txt FILL), and the records must reach the end of the stream (STREAMOFF).
Audio packets: the index runs on in steps of 15 (a gap only with the LOST flag, and only with
--expect-aloss), every sample equals the codec model's input at its index, invalid-slot flags; every
record's sample index fits its period (index vs period start within +-2 samples: no shift between
audio and video, across gaps too), and the audio reaches the end of the stream.
--expect-lost (raw): records with line flag b6 LOST (CDC FIFO overflow) are allowed, else an error.
--expect-coded N / --expect-uncoded N (raw): at least N records with a payload of that kind. --force-raw: the
coder runs at level 1 (every block raw).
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
import acap_codec

errs = []


def err(m):
    errs.append(m)
    if len(errs) <= 40:
        print('ERROR ' + m)


def arg(name, default=None, conv=str):
    if name in sys.argv:
        return conv(sys.argv[sys.argv.index(name) + 1])
    return default


PAIRS_PER_SAMPLE = 281.25 / (1 + arg('--llc-ppm', 0, int) / 1e6)   # (the bench's BIT_CLK does not follow +llc_ppm)
DIAG_TRAILER = 12                         # acap_diag record trailer (record byte 5 b6)
DIRECT = '--direct' in sys.argv
DIAG_FIFO = '--diag-image' in sys.argv    # acap_diag: 4 KB record FIFO
DESIGN = arg('--design', 2, int)          # 2 acap, 4 araw


# ------------------------------------------------------------------ packets -> records
def read_packets(path):
    """-> per session [(endpoint, cycle, bytes)]; endpoint 1 = a 64-byte audio packet (either route)"""
    sess, cur = [], []
    for line in open(path):
        p = line.split()
        if not p:
            continue
        if p[0] == 'N':
            sess.append(cur); cur = []
        elif p[0] == 'P':
            ep, d = int(p[1]), bytes.fromhex(p[3])
            if DIRECT and ep == 6:
                cur += [(1, int(p[2]), d[i:i + 64]) for i in range(0, 512, 64)]
            else:
                cur.append((ep, int(p[2]), d))
        elif p[0] == 'A':
            cur.append((1, int(p[1]), bytes.fromhex(p[2])))
    sess.append(cur)
    return sess


def records(pk, stats, fill=None):
    lst = []
    for ep, cyc, d in pk:
        if ep == 1:
            continue
        if len(d) != 512:
            err('packet length %d' % len(d)); continue
        if zlib.crc32(d[:508]) & 0xffffffff != int.from_bytes(d[508:], 'little'):
            err('CRC at cycle %d' % cyc); continue
        if d[1] != (DESIGN << 4 | 2):
            err('byte 1 = %02x (design %d, version 2)' % (d[1], DESIGN))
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
        stats['drop_count_saturated'] += dc == 63
        if fill is not None:
            q, size = d[0] >> 2 & 3, 4096 if DESIGN == 4 or DIAG_FIFO else 5632
            stats['fill_quarter_%d' % q] += 1
            if i >= len(fill):
                err('packet %d has no FILL line' % seq); break
            if q not in {min(3, 4 * f // size) for f in fill[i]}:
                err('packet %d: fill quartile %d, the FIFO held %s of %d bytes' % (seq, q, fill[i], size))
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
    if b[5] & 0x3f:
        err('record byte 5 = %02x' % b[5])
    dg = None
    if b[5] & 0x40:                           # acap_diag: a 12-byte trailer after the video
        if len(b) < 7 + DIAG_TRAILER:
            err('record too short for its diag trailer'); return None
        dg, b = b[len(b) - DIAG_TRAILER:], b[:len(b) - DIAG_TRAILER]
    raw = b[0] >> 7
    if raw and b[5] & 0x80:
        err('BT.656 CODED flag in a raw record')
    if b[0] & 0x60 == 0x60:
        err('PAYLOAD and VDROP together')
    if len(b) > 7 and not b[0] & 0x40:
        err('payload bytes without the PAYLOAD flag')
    if not b[0] & 0x40 and (b[6] & 3 or (b[5] & 0x80) or (raw and b[0] & 4)):
        err('a record without a payload has SHORT / LONG / CODED: %s' % b.hex())
    return dict(f=b[0] & 1, v=b[0] >> 1 & 1, fstart=b[0] >> 2 & 1, synth=b[0] >> 3 & 1, resync=b[0] >> 4 & 1,
                vdrop=b[0] >> 5 & 1, pay=b[0] >> 6 & 1, raw=raw, coded=(b[0] >> 2 & 1) if raw else b[5] >> 7,
                w12=int.from_bytes(b[1:3], 'little'), first=int.from_bytes(b[3:5], 'little'), lfl=b[6],
                payload=b[7:], drops=r[2], dg=dg)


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
def check_656(recs, per, line_len, stats, faults):
    """recs: parsed records of one session; per: reference periods (from the LLC start)."""
    j = 0
    fc = 31
    skipped = 0
    for k, r in enumerate(recs):
        # records dropped whole: the drop count comes in a later packet header, so realign by content
        # (line and field counter: unique for 32 fields)
        g = fc
        for t in range(j, len(per)):
            x = per[t]
            g = (g + x['fstart']) & 31
            if (x['f'], x['v'], x['fstart'], x['synth'], x['lno']) == \
                    (r['f'], r['v'], r['fstart'], r['synth'], r['w12'] & 0x7ff) and \
                    (not x['lknown'] or r['w12'] >> 11 == g):
                if t > j:
                    fc = (g - x['fstart']) & 31
                    skipped += t - j
                    j = t
                break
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
            stats['coded' if r['coded'] else 'uncoded'] += 1
            if bool(r['coded']) != (r['dg'] is None):       # acap codes every line, acap_diag none
                err('record %d: CODED flag %d' % (k, r['coded']))
            if r['coded']:
                stats['coded_bytes'] += len(r['payload'])
                stats['coded_raw_bytes'] += line_len
                enc = r['payload']
                try:
                    r['payload'] = acap_codec.dec_a(enc, line_len)
                except acap_codec.CodeError as e:
                    err('record %d: undecodable: %s' % (k, e)); continue
                if acap_codec.enc_a(exp) != enc:
                    err('record %d: the coded bytes are not the reference encoder\'s' % k)
            if r['payload'] != exp:
                if len(r['payload']) != len(exp):
                    err('record %d: payload %d bytes, expected %d' % (k, len(r['payload']), len(exp)))
                else:
                    d = next(i for i in range(len(exp)) if r['payload'][i] != exp[i])
                    err('record %d (line F%d %d): payload differs at byte %d' % (k, x['f'], x['lno'], d))
        else:
            stats['stubs'] += 1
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


def check_raw(recs, stim, deci, keep2, rawp, stats, lpairs, llc_stop=False, slip_guard=False):
    off = None
    last_b = 0
    bad = []                                  # slip guard: differing records not yet resolved
    hist = {}                                 # record -> lane-0 samples, coded records only (MED's reference)
    ext = -1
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
        gap = (cnt - ext) & 0xffff
        ext += gap
        stats['records_dropped'] += gap - 1
        if r['lfl'] & 0x80:
            stats['clk_restart'] += 1
            if not llc_stop:
                err('raw record %d (counter %d): CLK (LLC side restarted) without an LLC stop' % (k, cnt))
            off = None                        # a new LLC time base: anchor again
        cut = llc_stop and r['lfl'] & 0x21 and off is not None
        if cut:
            stats['raw_cut'] += 1
        stats['raw_records'] += 1
        if not r['pay']:
            stats['vdrop'] += r['vdrop']
            if not r['vdrop']:
                err('raw record %d (counter %d): neither PAYLOAD nor VDROP' % (k, cnt))
            if off is not None:
                r['pstart'] = off + 2 * rawp * cnt
            continue
        data = r['payload']
        stats['coded' if r['coded'] else 'uncoded'] += 1
        if r['coded']:
            stats['coded_bytes'] += len(data)

            def ref(n):
                a, h = ext * n - lpairs, bytearray()
                for q in range(a // n, (a + n - 1) // n + 1):
                    if q not in hist:
                        return None
                    h += bytes(hist[q])
                return h[a % n:a % n + n]
            try:
                data, y, h = acap_codec.dec_lanes(data, ref, '--force-raw' in sys.argv)
            except acap_codec.CodeError as e:
                err('coded record %d (counter %d): %s' % (k, cnt, e)); continue
            hist[ext] = y
            hist.pop(ext - 8, None)
            stats['coded_2d'] += h['pred0']
            stats['raw_blocks'] += h['raw_blocks']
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
            if '--expect-lost' not in sys.argv:
                err('raw record %d (counter %d): LOST (CDC FIFO overflow)' % (k, cnt))
        elif data != exp:
            if slip_guard and not r['lfl'] & 0x08:
                bad.append(k)
            elif not slip_guard:
                err('raw record %d (counter %d) differs from the stimulus' % (k, cnt))
        r['pstart'] = b
    for q in bad:
        if len(recs) - q > 6:
            err('raw record %d differs from the stimulus (no SLIP after it)' % q)


def check_audio(recs, pk, aud, inv, stats, dur=None):
    def a(fr):
        if aud is None:
            return (fr & 0xffff, ~fr & 0xffff)
        o = 4 * fr
        return (int.from_bytes(aud[o:o + 2], 'little'), int.from_bytes(aud[o + 2:o + 4], 'little')) \
            if 0 <= o and o + 4 <= len(aud) else (0, 0)
    # the packets: index extended to more than 16 bits
    ext, f0, bad = None, None, False
    ap = [d for ep, cyc, d in pk if ep == 1]
    for k, d in enumerate(ap):
        idx = int.from_bytes(d[2:4], 'little')
        if d[0] != 0x71 or d[1] & 0xf8:
            err('audio packet %d: header %s' % (k, d[:4].hex())); return
        nxt = 0 if ext is None else ext + 15
        gap = (idx - nxt) & 0xffff
        ext = nxt + gap
        if bool(gap) != bool(d[1] & 4):
            err('audio packet %d (index %d): gap %d, LOST flag %d' % (k, ext, gap, d[1] >> 2 & 1))
        if gap:
            stats['samples_lost'] += gap
            stats['audio_gaps'] += 1
        if d[1] & 1:
            err('audio packet %d: codec not ready' % k)
        smp = [(int.from_bytes(d[4 + 4 * q:6 + 4 * q], 'little'), int.from_bytes(d[6 + 4 * q:8 + 4 * q], 'little'))
               for q in range(15)]
        if f0 is None:
            f0 = next((c for c in range(0, 60000) if all(a(c + q) == smp[q] for q in range(15))), None)
            if f0 is None:
                err('first samples not found in the codec input'); return
            stats['audio_f0'] = f0
        inval = [inv <= f0 + ext + q < inv + 5 for q in range(15)]
        stats['audio_invalid'] += sum(inval)
        for q, s in enumerate(smp):
            if s != ((0, 0) if inval[q] else a(f0 + ext + q)):
                err('audio packet %d sample %d (index %d): %s, want %s' % (k, q, ext + q, s, a(f0 + ext + q))); break
        # the header goes out with sample 0: it covers that one and the samples after the previous header
        if not gap and bool(d[1] & 2) != (bad or inval[0]):
            err('audio packet %d: invalid flag %d, expected %d' % (k, d[1] >> 1 & 1, bad or inval[0]))
        bad = any(inval[1:])
        stats['audio_packets'] += 1
    if ext is None:
        err('no audio packets'); return
    # the records' indices against their periods
    idx, fit = 0, None
    for k, r in enumerate(recs):
        d = (r['first'] - idx) & 0xffff
        idx += d
        stats['smp_per_rec_%s' % (d if d < 5 else 'more')] += k > 0
        if r['lfl'] & 0x80 and r['raw']:
            fit = None                        # a new LLC time base (LLC stopped, the codec model ran on)
        if 'pstart' in r:
            e = (r['pstart'] / 2) / PAIRS_PER_SAMPLE - idx
            if fit is None:
                fit = e
            elif abs(e - fit) > 2.0:
                err('record %d: sample index %d is %.1f samples off its period' % (k, idx, e - fit))
                fit = e
    # what the audio path still holds at the end: a part of a packet and what is on its way (direct: up to
    # 7 packets of an unfinished USB packet)
    if ext + 15 < idx - (150 if DIRECT else 60):
        err('the audio ends at index %d, the records at %d' % (ext + 15, idx))
    # the last record: at most 1 ms (flush) + the host's time before the stream went off (dur: ms)
    if dur is not None and idx < 48 * (dur - 2):
        err('the records end at %.2f ms of %.2f ms' % (idx / 48, dur))
    if stats['samples_lost'] and '--expect-aloss' not in sys.argv:
        err('%d samples lost' % stats['samples_lost'])


def main():
    d = sys.argv[1]
    stats = collections.Counter()
    tb, ses = {}, []                          # ses: per session [on (ps), off, fills at the packet starts]
    for line in open(d + '/tb.txt'):
        p = line.split()
        if p and p[0] == 'REG':
            tb[p[1]] = int(p[2])
        elif p and p[0] == 'LLCSTART':        # one per session (and per restart of the LLC side)
            tb.setdefault(p[0], []).append(int(p[1]))
        elif p and p[0] in ('START', 'RESTART'):
            ses.append([int(p[1]), None, []])
        elif p and p[0] == 'STREAMOFF':
            ses[-1][1] = int(p[1])
        elif p and p[0] == 'FILL':
            ses[-1][2].append((int(p[1]), int(p[2])))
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
    for sn, pk in enumerate(sess):
        recs = [x for x in (parse(r) for r in records(pk, stats, ses[sn][2])) if x is not None]
        stats['records'] += len(recs)
        if raw:
            check_raw(recs, stim, deci, keep2, rawp, stats, lpairs, '--llc-stop' in sys.argv, '--slip-guard' in sys.argv)
        elif stim:
            start = 0 if gen else (tb.get('LLCSTART', []) + [0] * len(sess))[sn]
            per = ref656(stim + bytes([0x80]) * 1500000, max(0, start), lpairs)
            check_656(recs, per, line_len, stats, '--faults' in sys.argv)
        check_audio(recs, pk, aud, inv, stats, (ses[sn][1] - ses[sn][0]) / 1e9)
    if '--expect-vdrop' in sys.argv and stats['vdrop'] == 0:
        err('expected VDROP records (host stall) but saw none')
    if '--expect-vdrop' not in sys.argv and stats['vdrop'] + stats['pkt_drops']:
        err('%d VDROP records, %d dropped without a stall' % (stats['vdrop'], stats['pkt_drops']))
    if '--expect-aloss' in sys.argv and stats['samples_lost'] == 0:
        err('expected lost samples but saw none')
    if '--slip-guard' in sys.argv and stats['slip_fixed'] == 0:
        err('expected a record with SLIP (slip guard) but saw none')
    if '--llc-stop' in sys.argv and stats['clk_restart'] == 0:
        err('expected a record with CLK (LLC side restarted) but saw none')
    if '--synth' in sys.argv and stats['synth'] == 0:
        err('expected synthetic lines but saw none')
    # the header's count stops at 63 per packet, the register's does not
    if len(sess) == 1 and stats['records_dropped'] != tb.get('drops'):
        err('records missing %d, register drops %s' % (stats['records_dropped'], tb.get('drops')))
    if len(sess) == 1 and tb.get('drops') != stats['pkt_drops'] and \
            not (stats['drop_count_saturated'] and tb.get('drops', 0) > stats['pkt_drops']):
        err('register drops %s, packet header drop counts %d' % (tb.get('drops'), stats['pkt_drops']))
    if stats['records'] == 0:
        err('no records')
    if stats['coded_bytes']:
        print('  coded ratio: %.3f (%d raw bytes in %d coded payload bytes)'
              % (stats['coded_raw_bytes'] / stats['coded_bytes'], stats['coded_raw_bytes'], stats['coded_bytes']))
    if stats['coded'] < arg('--expect-coded', 0, int):
        err('coded records %d, expected at least %s' % (stats['coded'], arg('--expect-coded')))
    if raw and '--expect-coded' not in sys.argv and stats['coded']:
        err('%d coded records with the coder off' % stats['coded'])
    if stats['uncoded'] < arg('--expect-uncoded', 0, int):
        err('uncoded records %d, expected at least %s' % (stats['uncoded'], arg('--expect-uncoded')))
    if '--expect-coded' in sys.argv and '--expect-uncoded' not in sys.argv and stats['uncoded']:
        err('%d uncoded records with the coder on' % stats['uncoded'])
    for k in sorted(stats):
        print('  %s: %s' % (k, stats[k]))
    if errs:
        print('CHECK FAIL (%d errors)' % len(errs)); sys.exit(1)
    print('CHECK PASS')


if __name__ == '__main__':
    main()
