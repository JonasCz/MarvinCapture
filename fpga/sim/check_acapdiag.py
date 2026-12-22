#!/usr/bin/env python3
"""Check an acap_diag simulation (tb_acap.v with -P tb_acap.DIAG=1, docs/reference/fpga-acap.md#long-line-diagnostics): the
12-byte record trailers, the detection totals (registers 36-38) and the trace ring, against the
bench's own log of the LLC edge faults it injected (tb.txt GLITCH / MISS: the LLC side's period index
and its edge count at that moment) and the stimulus' periods (check_acap.py's BT.656 reference).

usage: check_acapdiag.py DIR --stim FILE [--inject HEX] [--expect-det N] [--trig-man] [--dn-off N]

Checks:
- every record has a trailer, and its LLC and IFCLK period counters agree (both describe the record);
- L (LLC edges EAV to EAV) = the stimulus' period length + extra edges - missing edges in it, for every
  record; S (edges to the SAV) likewise (the faults before the SAV);
- every injected fault has exactly one detection of its sign, positioned at most 4 LLC edges before
  and 40 after it (the detector works on 2-block windows of 18 LLC periods), in its record or (a fault
  near the end of a period) at the start of the next; no detection without a fault (false positives);
- dN (the step detector's LLC edge count over the IFCLK period, mod 32) - L = --dn-off +-1 in every
  record, plus K for a counter-only jump of K (tb +llc_jump: D = K B, saturated at 127);
- registers 36-38 = the detections in the records (+-1 at the stream's ends);
- the trace: frozen, the trigger half a ring back from the write address, the N[5:0] column steps by
  +1 (or -1) against the IFCLK time base across the trigger, and the page read over I2C equals the ring;
- the windows: SLWR cycles per 2-block window within 0..2B, the control windows' mean SLWR duty within
  0.5-1.5 x the duty of the packets the FX2 took; with --inject 1 (every FD bit, every idle cycle) the
  control FD edge count is at least 8 per idle cycle of the window (minus the data edges at its ends), but
  for the windows in which the FX2's CPU reads audio off FD (the injector pauses: at most 12 %).
Exit 0 = pass.
"""
import sys, collections
import check_acap as ca

errs = []


def err(m):
    errs.append(m)
    if len(errs) <= 40:
        print('ERROR ' + m)


def trailer(dg):
    u = lambda i: dg[i] | dg[i + 1] << 8
    w0, w2, w5 = u(0), u(2), u(5)
    d = dg[9] - 256 if dg[9] >= 128 else dg[9]
    dn = (dg[1] >> 7) | (dg[7] >> 6 & 3) << 1 | (dg[10] >> 6 & 3) << 3
    return dict(L=w0 & 0x7ff, lseq=w0 >> 11 & 15, S=w2 & 0x7ff, iseq=w2 >> 11 & 15, i2c=w5 >> 13,
                cp=dg[4] & 3, cn=dg[4] >> 2 & 3, inj=dg[4] >> 4 & 1, eso=dg[4] >> 5,
                pos=w5 & 0x7ff, sign=w5 >> 11 & 1, esd=w5 >> 12 & 1, esl=dg[7] & 63, efe=dg[8], d=d,
                csl=dg[10] & 63, cfe=dg[11], dn=dn)


def main():
    d = sys.argv[1]
    mhz = 48                                  # IFCLK
    B = mhz // 3
    inject = int(ca.arg('--inject', '0'), 16)
    faults, reg, trace, tpage = [], {}, {}, {}
    for line in open(d + '/tb.txt'):
        p = line.split()
        if not p:
            continue
        if p[0] in ('GLITCH', 'MISS', 'JUMP'):
            faults.append(dict(kind=p[0], p=int(p[1]), b=int(p[2]), k=int(p[3]) if len(p) > 3 else 1, hit=0))
        elif p[0] == 'REG':
            reg[p[1]] = int(p[2])
        elif p[0] == 'TRACE':
            trace[int(p[1])] = int(p[2])
        elif p[0] == 'TPAGE':
            tpage[(int(p[1]), int(p[2]))] = int(p[3])
        elif p[0] in ('LLCSTART',):
            reg.setdefault(p[0], int(p[1]))
    # check_acap's errors are expected with faults (LONG lines): collected, not reported here
    ca.err = lambda m: ca.errs.append(m)
    stats = collections.Counter()
    sess = ca.read_packets(d + '/packets.txt')
    if len(sess) != 1:
        err('one session expected, %d' % len(sess))
    recs = [x for x in (ca.parse(r) for r in ca.records(sess[0], stats)) if x is not None]
    stim = open(ca.arg('--stim'), 'rb').read()
    per = ca.ref656(stim + bytes([0x80]) * 1500000, max(0, reg.get('LLCSTART', 0)), 864)
    ca.check_656(recs, per, 1440, stats, False)
    pkt_bytes = (stats['ep2'] + stats['ep6']) * 512

    # an extra and a missing edge within a few edges of each other cancel (no step, L unchanged)
    for f in faults:
        for g in faults:
            if f['kind'] == 'GLITCH' and g['kind'] == 'MISS' and f['p'] == g['p'] and abs(f['b'] - g['b']) <= 18:
                f['cancel'] = g['cancel'] = 1
    faults = [f for f in faults if not f.get('cancel')]
    byp = collections.defaultdict(list)            # faults per LLC period index
    for f in faults:
        byp[f['p']].append(f)
    sgn = lambda f: 0 if f['kind'] == 'JUMP' else 1 if f['kind'] == 'GLITCH' else -1
    # the counter's view (dN): extra / missing edges as the data path, plus the jumps
    nsg = lambda f: f['k'] if f['kind'] == 'JUMP' else sgn(f)
    dn_off = ca.arg('--dn-off', 0, int)   # dN - L of a clean period (the IFCLK period vs EAV to EAV)
    n = 0
    prev_p = 0
    dets = []
    st = collections.Counter()
    for k, r in enumerate(recs):
        if r['dg'] is None:
            err('record %d without a trailer' % k); continue
        t = trailer(r['dg'])
        st['records'] += 1
        if t['lseq'] != t['iseq']:
            err('record %d: LLC period counter %d, IFCLK %d' % (k, t['lseq'], t['iseq']))
        p = prev_p + ((t['lseq'] - prev_p) % 16 or 16) if k else 1
        if k == 0 and t['lseq'] != 1:
            err('first record: period counter %d, expected 1' % t['lseq'])
        prev_p = p
        t['p'] = p
        fl = byp.get(p, [])
        # L and S against the stimulus (the record's reference period)
        j = r.get('pidx')
        if j is not None and j + 1 < len(per):
            lr = per[j + 1]['start'] - per[j]['start']
            # the code bytes reach the parser 2 edges after the pin: a fault within 3 edges of a
            # boundary may count on either side of it
            le = lr + sum(sgn(f) for f in fl if f['b'] < lr - 3)
            amb = [sgn(f) for f in fl if f['b'] >= lr - 3] + [-sgn(f) for f in byp.get(p - 1, []) if f['b'] >= 1700]
            ok = {le + sum(x for i, x in enumerate(amb) if m >> i & 1) for m in range(1 << len(amb))}
            # a fault inside the next EAV's four bytes: the code is lost, the line timer ends the period
            # (1792 edges) and the EAV after it the next one, which is that much shorter
            hit = lambda q: any(f['kind'] != 'JUMP' and f['b'] >= lr - 5 for f in byp.get(q, []))
            late = {0, 1, -1} if hit(p - 1) else set()
            if hit(p):
                ok.add(1792)
            ok |= {2 * lr - 1792 + x for x in late}
            if t['L'] not in ok:
                err('record %d (period %d): L %d, expected %s (stimulus %d)' % (k, p, t['L'], sorted(ok), lr))
            if t['L'] != lr:
                st['L_off'] += 1
            else:
                st['L_nominal'] += 1
            sr = per[j].get('sav')
            if sr is not None:
                sr -= per[j]['start']
                se = sr + sum(sgn(f) for f in fl if f['b'] < sr - 3)
                amb = [sgn(f) for f in fl if sr - 3 <= f['b'] <= sr]
                ok = {se + sum(x for i, x in enumerate(amb) if m >> i & 1) for m in range(1 << len(amb))}
                ok |= {sr + lr - 1792 + x for x in late}
                if t['S'] not in ok:
                    err('record %d (period %d): S %d, expected %s' % (k, p, t['S'], sorted(ok)))
            elif t['S'] != 0x7ff:
                err('record %d: S %d without a SAV in the reference' % (k, t['S']))
        # dN against L: off by dn_off (+-1: the two synchronisers) plus the counter-only steps
        dd = (t['dn'] - t['L'] - dn_off + 16) % 32 - 16
        st['dn_minus_L %+d' % dd] += 1
        jk = [nsg(f) - sgn(f) for f in fl if f['kind'] == 'JUMP']
        amb = [nsg(f) for f in fl if f['b'] >= 1700] + [nsg(f) for f in byp.get(p - 1, []) if f['b'] >= 1700]
        okd = {sum(jk) + sum(x for i, x in enumerate(amb) if m >> i & 1) for m in range(1 << len(amb))}
        if k > 0 and not any(abs(dd - x) <= 1 for x in okd):
            err('record %d (period %d): dN - L %+d, expected %s +-1' % (k, p, dd, sorted(okd)))
        if not (0 <= t['esl'] <= 2 * B and 0 <= t['csl'] <= 2 * B):
            err('record %d: window SLWR counts %d / %d beyond %d' % (k, t['esl'], t['csl'], 2 * B))
        if t['cp'] + t['cn']:
            dets.append(t)
            st['det_records'] += 1
        elif t['pos'] != 0x7ff:
            err('record %d: a position without a detection' % k)
        st['csl'] += t['csl']
        st['inj'] += t['inj']
        if inject == 0x01 and t['inj'] and t['csl'] < 2 * B - 2:
            want = min(255, 8 * (2 * B - t['csl']) - 24)
            st['inj_quiet'] += t['cfe'] < want
            st['inj_windows'] += 1
        recs[k]['t'] = t
    # the injector pauses while the FX2's CPU reads audio off FD: ~7 % of the time, none on the direct route
    if st['inj_quiet'] > (0 if ca.DIRECT else 0.12 * st['inj_windows']):
        err('injector on, but %d of %d control windows have too few FD edges' % (st['inj_quiet'], st['inj_windows']))
    # detections against the faults
    last_p = prev_p
    for t in dets:
        for sign, cnt in ((0, t['cp']), (1, t['cn'])):
            for _ in range(cnt):
                kinds = ('MISS',) if sign else ('GLITCH', 'JUMP')
                cand = [f for f in byp.get(t['p'], []) if f['kind'] in kinds and not f['hit']]
                cand += [f for f in byp.get(t['p'] - 1, []) if f['kind'] in kinds and not f['hit']]
                if not cand:
                    err('period %d: a %s detection (position %d, D %d) without a fault' %
                        (t['p'], '-' if sign else '+', t['pos'], t['d']))
                    continue
                f = cand[0]
                f['hit'] = 1
                if t['sign'] == sign and t['cp'] + t['cn'] == 1:
                    off = t['pos'] - f['b'] if f['p'] == t['p'] else None
                    if off is None:
                        st['det_next_period'] += 1
                        if t['pos'] > 40:
                            err('period %d: detection at %d for a fault at the end of the previous period' % (t['p'], t['pos']))
                    else:
                        st['pos_off_sum'] += off
                        st['pos_off_n'] += 1
                        st['pos_off_max'] = max(st['pos_off_max'], off)
                        st['pos_off_min'] = min(st['pos_off_min'], off)
                        if not -4 <= off <= 40:
                            err('period %d: detection at %d, fault at %d (%+d)' % (t['p'], t['pos'], f['b'], off))
                    th = reg.get('dthresh', 10)
                    kb = f['k'] * B                  # a step of k edges: D up to k B (D8 saturates at 127)
                    if f['kind'] == 'JUMP':
                        okD = th <= abs(t['d']) <= min(127, kb + 3)   # first crossing: k B (1 - f)
                        st['jump_D_max'] = max(st['jump_D_max'], abs(t['d']))
                    else:
                        okD = th <= abs(t['d']) <= B + 3
                    if not okD or (t['d'] < 0) != bool(sign):
                        err('period %d: D %d at the detection (threshold %d, the step %d)' % (t['p'], t['d'], th, kb))
    for f in faults:
        if f['p'] < 1 or f['p'] >= last_p:
            continue                       # before the first record / in a period not sent
        if not f['hit']:
            err('%s in period %d at edge %d: not detected' % (f['kind'], f['p'], f['b']))
        else:
            st['faults_detected'] += 1
    st['faults'] = sum(1 for f in faults if 1 <= f['p'] < last_p)
    # totals
    ng = sum(1 for f in faults if f['kind'] in ('GLITCH', 'JUMP'))
    nm = sum(1 for f in faults if f['kind'] == 'MISS')
    if not (ng - 2 <= reg.get('det_p', -9) <= ng):
        err('register 36-37: %s + detections, %d extra edges injected' % (reg.get('det_p'), ng))
    if not (nm - 2 <= reg.get('det_n', -9) <= nm):
        err('register 38: %s - detections, %d missing edges injected' % (reg.get('det_n'), nm))
    if ca.arg('--expect-det', None, int) is not None and st['faults_detected'] < ca.arg('--expect-det', 0, int):
        err('detected faults %d, expected at least %s' % (st['faults_detected'], ca.arg('--expect-det')))
    # control windows vs the packets' SLWR duty (stream time ~ records x 64 us)
    duty_c = st['csl'] / (2.0 * B * st['records']) if st['records'] else 0
    duty_p = pkt_bytes / (st['records'] * 64.0 * mhz) if st['records'] else 0
    print('  SLWR duty: control windows %.3f, packets %.3f' % (duty_c, duty_p))
    if duty_p > 0.05 and not 0.5 * duty_p <= duty_c <= 1.5 * duty_p:
        err('control windows SLWR duty %.3f, packets %.3f' % (duty_c, duty_p))
    # trace
    if trace:
        stt, wa = reg.get('dstatus', 0), reg.get('dwa', 0)
        if '--trig-man' in sys.argv or faults:
            if stt & 3 != 3:
                err('trace status %02x: not triggered and frozen' % stt)
            order = [trace[(wa + i) % 512] for i in range(512)]
            trig = [i for i, v in enumerate(order) if v >> 16 & 1]
            if faults and not trig:
                err('trace: no detection entry')
            if trig and faults:
                ti = trig[0]
                if ti != 255:
                    err('trace: first detection at entry %d of the ring (oldest first), expected 255' % ti)
                # N from its 6 low bits, against the IFCLK time base
                nn, last, acc = [], order[0] & 63, 0
                for v in order:
                    acc += ((v & 63) - last) % 64
                    last = v & 63
                    nn.append(acc)
                res = [nn[i] - i * 27.0 / mhz for i in range(512)]
                a = sum(res[ti - 200:ti - 100]) / 100.0
                b = sum(res[ti + 100:ti + 200]) / 100.0
                step = b - a
                print('  trace: detection at entry %d, N step %+.2f across it' % (ti, step))
                ks = {1} | {f['k'] for f in faults if f['kind'] == 'JUMP'}
                if min(abs(abs(step) - kk) for kk in ks) > 0.35:
                    err('trace: N steps by %.2f across the detection, expected +-%s' % (step, sorted(ks)))
            for (pg, kk), v in tpage.items():
                e = trace[pg * 32 + kk // 4]
                want = [e & 255, e >> 8 & 255, e >> 16 & 3, 0][kk % 4]
                if v != want:
                    err('trace page %d byte %d over I2C: %02x, ring %02x' % (pg, kk, v, want)); break
            if inject and not any(v >> 17 & 1 for v in trace.values()):
                err('trace: injector never active')
    for k in sorted(st):
        print('  %s: %s' % (k, st[k]))
    print('  check_acap differences (expected with faults: LONG / SHORT lines): %d' % len(ca.errs))
    if not faults and ca.errs:
        err('no faults injected, but check_acap found %d differences (first: %s)' % (len(ca.errs), ca.errs[0]))
    if errs:
        print('CHECK FAIL (%d errors)' % len(errs)); sys.exit(1)
    print('CHECK PASS')


if __name__ == '__main__':
    main()
