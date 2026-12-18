#!/usr/bin/env python3
"""Compare the HDL coder's per-sample trace (tb_acap +ctrace: ctrace.txt) with the reference
encoder's (test_pin_acap --trace-out: pin_codec_encode_trace on the decoded records).

usage: compare_ctrace.py HDL_TRACE REF_TRACE
Both: "R" starts a coded record, then "lane x p k z" per sample (HDL: in arrival order, lanes
interleaved; reference: lane 0 then lane 1). Records are matched in order; the HDL may have a few
more at the end (records opened but not yet seen by the host). Exit 0 = every sample equal."""
import sys


def load(path):
    recs, cur = [], None
    for line in open(path):
        p = line.split()
        if not p:
            continue
        if p[0] == 'R':
            cur = ([], []); recs.append(cur)
        elif cur is not None:
            cur[int(p[0])].append(tuple(int(v) for v in p[1:]))
    return recs


h, r = load(sys.argv[1]), load(sys.argv[2])
bad = 0
for k, rr in enumerate(r):
    if k >= len(h):
        print('ERROR reference record %d has no HDL record' % k); bad += 1; break
    for lane in (0, 1):
        a, b = h[k][lane], rr[lane]
        if a != b:
            i = next((i for i in range(min(len(a), len(b))) if a[i] != b[i]), min(len(a), len(b)))
            bad += 1
            if bad <= 5:
                print('ERROR record %d lane %d sample %d: HDL %s, reference %s (lengths %d / %d)'
                      % (k, lane, i, a[i] if i < len(a) else None, b[i] if i < len(b) else None, len(a), len(b)))
n = sum(len(x[0]) + len(x[1]) for x in r)
print('ctrace: %d records, %d samples compared (x, p, k, z), %d records differ' % (len(r), n, bad))
sys.exit(1 if bad else 0)
