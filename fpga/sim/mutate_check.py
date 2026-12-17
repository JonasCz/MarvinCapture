#!/usr/bin/env python3
"""Self-test of check_stream.py: each mutation of a passing packets.txt must make it fail.

usage: mutate_check.py PACKETS.txt PRODUCER.txt DESIGN_ID STREAMS
"""
import os, subprocess, sys, tempfile, zlib

HERE = os.path.dirname(os.path.abspath(__file__))


def fix_crc(b):
    b = bytearray(b)
    b[508:512] = (zlib.crc32(bytes(b[:508])) & 0xffffffff).to_bytes(4, 'little')
    return bytes(b)


def run(lines, prod, design, streams):
    with tempfile.NamedTemporaryFile('w', delete=False, suffix='.txt') as f:
        f.write(''.join(lines)); name = f.name
    r = subprocess.run([sys.executable, os.path.join(HERE, 'check_stream.py'), name, prod, design, streams],
                       capture_output=True, text=True)
    os.unlink(name)
    return r.returncode


def main(a):
    pk, prod, design, streams = a[1:5]
    lines = open(pk).readlines()
    # mutate in the last session (no saturated drop counts there, so a wrong count is exact)
    last_n = max([i for i, l in enumerate(lines) if l.startswith('N')] + [-1])
    idx = [i for i, l in enumerate(lines) if l.startswith('P ') and i > last_n]
    mid = idx[len(idx) // 2]

    def mut_packet(fn):
        out = list(lines)
        p = out[mid].split()
        p[3] = fn(bytes.fromhex(p[3])).hex()
        out[mid] = ' '.join(p) + '\n'
        return out

    def flip_payload(b):
        b = bytearray(b); b[100] ^= 0x10; return bytes(b)

    def bad_offset(b):
        b = bytearray(b); w = int.from_bytes(b[6:8], 'little')
        w = (w & ~0x3ff) | (((w & 0x3ff) + 1) % 500); b[6:8] = w.to_bytes(2, 'little'); return fix_crc(b)

    def bad_drop(b):
        b = bytearray(b); b[7] = (b[7] + 4) & 0xff; b[0] |= 1; return fix_crc(b)

    def bad_seq(b):
        b = bytearray(b); b[2] ^= 1; return fix_crc(b)

    def bad_byte(b):
        b = bytearray(b); b[300] ^= 0x01; return fix_crc(b)

    cases = {
        'payload bit flipped (CRC)': mut_packet(flip_payload),
        'offset field wrong': mut_packet(bad_offset),
        'drop count wrong': mut_packet(bad_drop),
        'sequence wrong': mut_packet(bad_seq),
        'record byte wrong (CRC fixed)': mut_packet(bad_byte),
        'packet lost': lines[:mid] + lines[mid + 1:],
        'packets swapped on one endpoint': None,
    }
    # swap two packets of the same stream on the same endpoint
    p0 = lines[mid].split()
    for j in idx:
        if j > mid:
            pj = lines[j].split()
            if pj[1] == p0[1] and pj[3][:2] == p0[3][:2]:
                sw = list(lines); sw[mid], sw[j] = sw[j], sw[mid]
                cases['packets swapped on one endpoint'] = sw
                break
    bad = 0
    for name, ls in cases.items():
        if ls is None:
            print('mutation %-34s SKIPPED' % name); continue
        rc = run(ls, prod, design, streams)
        ok = rc != 0
        print('mutation %-34s %s' % (name, 'caught' if ok else 'NOT CAUGHT'))
        bad += not ok
    if run(lines, prod, design, streams) != 0:
        print('unmutated file fails'); bad += 1
    print('MUTATION PASS' if bad == 0 else 'MUTATION FAIL')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
