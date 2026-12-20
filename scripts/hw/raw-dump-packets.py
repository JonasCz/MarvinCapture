#!/usr/bin/env python3
"""Convert a fw-acap-capture --raw dump into the HDL simulation's packet file, so test_pin_acap's file
mode can replay a hardware capture (and re-encode every coded raw record with the reference encoder:
the coder's bit-exactness on hardware, docs/reference/fpga-acap.md#composite-coding).

usage: raw-dump-packets.py DUMP.raw OUT.txt [--max-mb N]
then:  test_pin_acap [--ntsc] --design 4 OUT.txt

Dump: per USB transfer an 8-byte header (byte 0 = endpoint 0x82 / 0x86, bytes 4-7 = length, LE) and the
data. Packet file: "P <2|6> <cycle> <1024 hex digits>" per 512-byte packet (a short tail is zero-padded:
pin_fpkt drops a packet without a valid header).
"""
import struct
import sys


def main():
    if len(sys.argv) < 3:
        print(__doc__); sys.exit(2)
    src, dst = sys.argv[1], sys.argv[2]
    lim = None
    if '--max-mb' in sys.argv:
        lim = int(sys.argv[sys.argv.index('--max-mb') + 1]) << 20
    n = done = 0
    with open(src, 'rb') as f, open(dst, 'w') as o:
        while True:
            h = f.read(8)
            if len(h) < 8:
                break
            if h[0] not in (0x82, 0x86):
                sys.exit('not a --raw dump (byte %02x at transfer %d)' % (h[0], n))
            ln = struct.unpack('<I', h[4:8])[0]
            d = f.read(ln)
            if len(d) < ln:
                break
            ep = 6 if h[0] == 0x86 else 2
            for p in range(0, len(d), 512):
                pk = d[p:p + 512]
                if len(pk) < 512:
                    pk = pk + bytes(512 - len(pk))
                o.write('P %d %d %s\n' % (ep, n, pk.hex()))
                n += 1
            done += ln
            if lim is not None and done >= lim:
                break
    print('%s: %d packets (%.1f MB)' % (dst, n, done / 1e6))


if __name__ == '__main__':
    main()
