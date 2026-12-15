"""Extract an Altera Quartus II 11.x device archive (.qda) into a Quartus install directory.

usage: python3 -I qda_extract.py FILE.qda QUARTUS_ROOTDIR [--list]
Layout (reverse-engineered from cyclone.qda of 11.0): u32 header, then entries of u32 compressed size,
u16 0, u16 namelen, name, zlib stream.
"""
import sys, os, struct, zlib

def entries(d):
    o = 4
    while o + 8 <= len(d):
        size, c, n = struct.unpack_from('<IHH', d, o)
        name = d[o + 8:o + 8 + n].decode()
        data = zlib.decompress(d[o + 8 + n:o + 8 + n + size])
        yield name, data, (size, c)
        o += 8 + n + size

def main():
    d = open(sys.argv[1], 'rb').read()
    for name, data, hdr in entries(d):
        if '--list' in sys.argv:
            print(name, len(data), hdr); continue
        p = os.path.join(sys.argv[2], name)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        open(p, 'wb').write(data)
    print('done')

main()
