#!/usr/bin/env python3
"""Check the AC-link runt benches of tb_acap.v (+runt_every, docs/reference/fpga-acap.md#ac-link-audio-on-ifclk).

usage: check_aclink.py DIR [--old] [--expect-glitch] [--ifclk 48|30]

Default (the shipped receiver, ac97_cap SAMPLED = 1): register 3f (runts the BIT_CLK sampler rejected)
is at most the runts injected (a runt shorter than one sample is seen only sometimes), and at least
one with --expect-glitch. The audio itself is checked bit-exact by check_acap.py on the same bench:
with the sampled receiver no runt may change a sample.

--old (acap_acd: the BIT_CLK-clocked receiver + the AC-link trailer): every record has the 12-byte
trailer; per sample k < 6 the trailer's interval (IFCLK between sample arrivals - NOM) and filtered
BIT_CLK rises - 256. Each runt in codec frame F at bit B (tb RUNT lines; several per frame possible)
is one extra frame-counter step of the old receiver: B < 96 in frame F, B >= 96 in frame F + 1 (the
sample of F is complete by then). A frame with k such steps: interval -k x 3.9 IFCLK (2.44 at 30 MHz)
+-2, filtered rises -k +-1, and (B < 96 only) a wrong sample (B = 10: the tag's ready / valid bits
0-4 are already in, L and R come one bit late, i.e. halved: NR / INV records need a runt in bits 0-4). Every other sample: exact, interval within +-2
(the arrival is quantised twice: BIT_CLK -> IFCLK toggle, then IFCLK), filtered rises 256 +-1.
Exit 0 = pass.
"""
import sys, collections
import check_acap as ca

errs = []


def err(m):
    errs.append(m)
    if len(errs) <= 40:
        print('ERROR ' + m)


def s8(v):
    return v - 256 if v >= 128 else v


def s4(v):
    return v - 16 if v >= 8 else v


def main():
    d = sys.argv[1]
    old = '--old' in sys.argv
    mhz = ca.arg('--ifclk', 48, int)
    reg, runts = {}, collections.defaultdict(list)
    for line in open(d + '/tb.txt'):
        p = line.split()
        if p and p[0] == 'REG':
            reg[p[1]] = int(p[2])
        elif p and p[0] == 'RUNT':
            runts[int(p[1])].append(int(p[2]))
    nr = reg.get('runts', 0) + reg.get('dips', 0)
    early = {f: sum(1 for b in bs if b < 96) for f, bs in runts.items()}
    steps = collections.Counter()
    for f, bs in runts.items():
        for b in bs:
            steps[f if b < 96 else f + 1] += 1
    print('  runts + dips injected %d, register 3f %d' % (nr, reg.get('glitch', -1)))
    if not old:
        if reg.get('glitch', 0) > nr:
            err('register 3f %d > runts injected %d' % (reg['glitch'], nr))
        if '--expect-glitch' in sys.argv and reg.get('glitch', 0) == 0:
            err('no runt seen by the sampler (register 3f = 0)')
        if nr == 0:
            err('no runt injected')
    else:
        ca.err = lambda m: ca.errs.append(m)
        stats = collections.Counter()
        sess = ca.read_packets(d + '/packets.txt')
        recs = [x for x in (ca.parse(r) for r in ca.records(sess[0], stats)) if x is not None]
        a = lambda fr: (fr & 0xffff, ~fr & 0xffff)
        smp = []                                  # (frame index in the stream, value, record, k, dev, drise, gl)
        nxt = idx = None
        for r in recs:
            if r['dg'] is None:
                err('record without the AC-link trailer'); continue
            idx = r['first'] if nxt is None else idx + ((r['first'] - nxt) & 0xffff)
            for k, v in enumerate(r['smp']):
                t = (s8(r['dg'][2 * k]), s4(r['dg'][2 * k + 1] & 15), r['dg'][2 * k + 1] >> 4) if k < 6 else (None,) * 3
                smp.append((idx + k, v, r, k) + t)
            idx += r['n']
            nxt = (r['first'] + r['n']) & 0xffff
        # the codec frame of stream sample 0: the first run of 4 exact samples
        f0 = None
        for i in range(min(10, len(smp) - 4)):
            for c in range(0, 200000):
                if all(a(c + q) == smp[i + q][1] for q in range(4)):
                    f0 = c - smp[i][0]; break
            if f0 is not None:
                break
        if f0 is None:
            err('no exact samples found'); f0 = 0
        per = 1000.0 / 256 if mhz == 48 else 625.0 / 256
        tol = 2
        hit = collections.Counter()
        for j, (i, v, r, k, dev, dr, gl) in enumerate(smp):
            fr = f0 + i
            if j < 2 or dev is None:
                continue
            exact = v == a(fr)
            ks = steps.get(fr, 0)
            want = -ks * per
            if abs(dev - want) > tol:
                err('frame %d: interval %d, want %.1f +-%d (%d runt step(s))' % (fr, dev, want, tol, ks))
            elif ks:
                hit['short'] += 1
            if abs(dr + ks) > 1:
                err('frame %d: filtered BIT_CLK rises %+d, want %+d +-1' % (fr, dr, -ks))
            hit['glitch_seen'] += gl
            if early.get(fr, 0):
                if exact:
                    err('frame %d: runt(s) at bit(s) %s but the sample is exact' % (fr, runts[fr]))
                else:
                    hit['slipped'] += 1
                if runts[fr] == [10]:
                    w = a(fr)
                    if r['nrdy'] or r['inval'] or abs(v[0] - (w[0] >> 1)) > 1:
                        err('frame %d: runt at bit 10: want R/V set, L = %d / 2, got %s NR %d INV %d'
                            % (fr, w[0], v, r['nrdy'], r['inval']))
            elif not exact:
                err('frame %d: sample %s, want %s' % (fr, v, a(fr)))
        print('  samples %d, runt frames %d, short intervals %d, slipped samples %d, trailer runts seen %d'
              % (len(smp), len(runts), hit['short'], hit['slipped'], hit['glitch_seen']))
        # (a frame whose sample is the 7th of its record has no trailer entry; mismatches are errors above)
        if hit['short'] < len(steps) // 2:
            err('short intervals %d for %d runt frames' % (hit['short'], len(steps)))
    if errs:
        print('CHECK FAIL (%d errors)' % len(errs)); sys.exit(1)
    print('CHECK PASS')


if __name__ == '__main__':
    main()
