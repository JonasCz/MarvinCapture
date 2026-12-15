"""Brute-force the per-frame CRC-16 of Cyclone .rbf frames (82-byte frames, last 2 bytes = check)."""
import sys, numpy as np, itertools
def crc_generic(data, poly, init, refin, refout, xorout):
    crc = init
    for byte in data:
        if refin:
            byte = int('{:08b}'.format(byte)[::-1], 2)
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ poly) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    if refout:
        crc = int('{:016b}'.format(crc)[::-1], 2)
    return crc ^ xorout
def main(path, hdr=76, flen=82, nfr=955):
    d = open(path, 'rb').read()
    frames = [d[hdr + i*flen: hdr + (i+1)*flen] for i in range(nfr)]
    hits = []
    for poly in (0x8005, 0x1021, 0x3D65, 0x8BB7, 0xA097, 0xC867, 0x0589, 0x5935):
        for init in (0, 0xFFFF):
            for refin, refout in ((True, True), (False, False), (True, False), (False, True)):
                for span in ((0, flen-2), (1, flen-2)):
                    ok = 0
                    for fr in frames[:20]:
                        c = crc_generic(fr[span[0]:span[1]], poly, init, refin, refout, 0)
                        stored_le = fr[-2] | fr[-1] << 8
                        stored_be = fr[-2] << 8 | fr[-1]
                        if c == stored_le: ok += 1
                        elif c == stored_be: ok += 100
                    if ok:
                        hits.append((ok, hex(poly), hex(init), refin, refout, span))
    for h in sorted(hits, reverse=True)[:10]:
        print(h)
if __name__ == '__main__':
    main(sys.argv[1])
