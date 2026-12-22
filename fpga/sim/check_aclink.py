#!/usr/bin/env python3
"""Check the AC-link runt benches of tb_acap.v (+runt_every, docs/reference/fpga-acap.md#ac-link-audio-on-ifclk).

usage: check_aclink.py DIR [--expect-glitch]

Register 3f (runts the BIT_CLK sampler rejected) is at most the runts injected (a runt shorter than one
sample is seen only sometimes), and at least one with --expect-glitch. The audio itself is checked
bit-exact by check_acap.py on the same bench: no runt may change a sample.
Exit 0 = pass.
"""
import sys


def main():
    reg = {}
    for line in open(sys.argv[1] + '/tb.txt'):
        p = line.split()
        if p and p[0] == 'REG':
            reg[p[1]] = int(p[2])
    nr, seen = reg.get('runts', 0) + reg.get('dips', 0), reg.get('glitch', -1)
    errs = []
    print('  runts + dips injected %d, register 3f %d' % (nr, seen))
    if seen < 0 or seen > nr:
        errs.append('register 3f %d, runts injected %d' % (seen, nr))
    if '--expect-glitch' in sys.argv and seen == 0:
        errs.append('no runt seen by the sampler (register 3f = 0)')
    if nr == 0:
        errs.append('no runt injected')
    for m in errs:
        print('ERROR ' + m)
    print('CHECK FAIL' if errs else 'CHECK PASS')
    sys.exit(1 if errs else 0)


if __name__ == '__main__':
    main()
