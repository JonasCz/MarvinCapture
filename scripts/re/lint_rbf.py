#!/usr/bin/env python3
"""Safety lint for our own FPGA images (own-bitstreams-plan.md, phase 0).

usage (on the Mac; the classifier runs in the OrbStack VM "re"):
  python3 scripts/re/lint_rbf.py IMAGE.rbf PIN[,PIN...]     e.g. 1,2,3,4,5,6,7,144,127,128,130,131,132,143

Runs `solve_coded.py classify ~/fpga/dbx.json IMAGE.rbf` and checks every pad: a pad outside the
allow-list must classify as U (unused), I (input), R (registered input) or P (input with pull-up),
with an exact match. Anything else (an output mode, or no exact match) fails the lint. On success
it writes IMAGE.rbf.lint holding the CRC-32 of the image (hex), which the host tool checks before
loading. Exit 0 = pass, 1 = fail, 2 = usage / classifier error.
"""
import os, re, subprocess, sys, zlib

SAFE = set('UIRP')
REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def main(argv):
    if len(argv) != 3:
        print(__doc__)
        return 2
    rbf = os.path.abspath(argv[1])
    allow = {int(x) for x in argv[2].split(',') if x.strip()}
    data = open(rbf, 'rb').read()
    if len(data) != 78422:
        print('FAIL: %s is %d bytes, not 78,422' % (rbf, len(data)))
        return 1
    cmd = 'cd %s && python3 -I scripts/re/solve_coded.py classify ~/fpga/dbx.json %s' % (
        sh(REPO), sh(rbf))
    r = subprocess.run(['orb', '-m', 're', 'bash', '-c', cmd], capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stdout + r.stderr)
        return 2
    bad, seen, drivers = [], 0, []
    for line in r.stdout.splitlines():
        m = re.match(r'\s+PIN_(\d+)\s+(\S)\s', line)
        if not m:
            continue
        seen += 1
        pin, mode = int(m.group(1)), m.group(2)
        exact = 'NO EXACT MATCH' not in line
        if pin in allow:
            if mode not in SAFE or not exact:
                drivers.append(pin)
            continue
        if mode not in SAFE or not exact:
            bad.append(line.strip())
    if seen < 90:
        print('FAIL: classifier listed only %d pads' % seen)
        print(r.stdout[-2000:])
        return 2
    if bad:
        print('FAIL: %s: pads outside the allow-list that are not plain inputs:' % os.path.basename(rbf))
        for b in bad:
            print('  ' + b)
        return 1
    crc = '%08x' % (zlib.crc32(data) & 0xffffffff)
    open(rbf + '.lint', 'w').write(crc + '\n')
    print('PASS: %s (%d pads checked; driving or unclear, all allowed: %s); wrote %s.lint (crc %s)' % (
        os.path.basename(rbf), seen, ','.join(map(str, sorted(drivers))) or 'none',
        os.path.basename(rbf), crc))
    return 0


def sh(s):
    return "'" + s.replace("'", "'\\''") + "'"


if __name__ == '__main__':
    sys.exit(main(sys.argv))
