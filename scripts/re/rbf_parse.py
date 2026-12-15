"""Parse an Altera Cyclone (EP1C3) passive-serial .rbf as found in the Marvin/MovieBox driver.

Layout (verified on fpga-ohci/capture/render.bin):
  [0,16)    0xFF preamble padding
  [16,43)   3 identical copies of a 9-byte option block: 6A D7 FF 40 00 u0 u1 u2 u3
  43        0x00
  [44,76)   0xFF x32
  76..      configuration data:
            block A : 00 + 40 data bytes + CRC16 (43 bytes)
            39 x 0x01
            4 'replicated' frames: each byte sent 4x; de-replicated = 82-byte frame
            938 main frames of 82 bytes: 00 + 79 data bytes + CRC16
  trailer   0xFF padding to end (36 bytes)
CRC16 = CRC-16/MODBUS (reflected poly 0xA001, init 0xFFFF, no xorout) over the 79 (or 40)
data bytes, stored little-endian.
Bit order: Altera PS sends LSB of each byte first; frame bit i = (byte[i>>3] >> (i&7)) & 1
counting from data byte 1 of the frame.
"""
import sys
HDR = 76
FLEN = 82

def crc16(data, init=0xFFFF):
    c = init
    for b in data:
        c ^= b
        for _ in range(8):
            c = (c >> 1) ^ 0xA001 if c & 1 else c >> 1
    return c

def parse(path):
    """path: file name, or the image itself as bytes."""
    d = bytes(path) if isinstance(path, (bytes, bytearray)) else open(path, 'rb').read()
    if not isinstance(path, str): path = '<mem>'
    assert len(d) == 78422, len(d)
    out = {'path': path, 'raw': d, 'errors': []}
    out['pad0'] = d[:16]
    out['opt'] = [d[16 + 9*i:16 + 9*i + 9] for i in range(3)]
    s = d[HDR:]
    a = s[:43]
    out['blockA'] = a[1:41]
    if a[0] != 0 or crc16(a[1:41]) != (a[41] | a[42] << 8):
        out['errors'].append('blockA crc')
    out['ones_run'] = s[43:82]
    rep = []
    for k in range(4):
        raw = s[82 + 328*k: 82 + 328*(k+1)]
        if any(raw[4*i:4*i+4] != bytes([raw[4*i]])*4 for i in range(82)):
            out['errors'].append('rep frame %d not 4x replicated' % k)
        fr = raw[::4]
        if fr[0] != 0 or crc16(fr[1:80]) != (fr[80] | fr[81] << 8):
            out['errors'].append('rep frame %d crc' % k)
        rep.append(fr[1:80])
    out['rep'] = rep
    main = []
    base = HDR + 82 + 4*328
    for i in range(938):
        fr = d[base + FLEN*i: base + FLEN*(i+1)]
        if fr[0] != 0 or crc16(fr[1:80]) != (fr[80] | fr[81] << 8):
            out['errors'].append('main frame %d crc' % i)
        main.append(fr[1:80])
    out['main'] = main
    end = base + FLEN*938
    out['trailer'] = d[end:]
    out['main_base'] = base
    return out

def frame_bits(fr):
    """79-byte frame -> list of 632 bits, LSB-first per byte."""
    return [(fr[i >> 3] >> (i & 7)) & 1 for i in range(len(fr)*8)]

# ---------------------------------------------------------------------------
# helpers shared by rbf_pad_db.py / rbf_pins.py

def bitvector(r):
    """Flatten the configuration payload of a parsed image into one bit list with
    stable addresses: ('A', bit) block A, ('P', k, bit) replicated frame k, ('F', frame, bit) main.
    Returns (keys, bits) where bits is a bytes-like 0/1 sequence aligned with keys."""
    keys, bits = [], []
    a = frame_bits(r['blockA'])
    keys += [('A', i) for i in range(len(a))]; bits += a
    for k, fr in enumerate(r['rep']):
        b = frame_bits(fr)
        keys += [('P', k, i) for i in range(len(b))]; bits += b
    for f, fr in enumerate(r['main']):
        b = frame_bits(fr)
        keys += [('F', f, i) for i in range(len(b))]; bits += b
    return keys, bits

def build(blockA, rep, main, opt=bytes.fromhex('6ad7ff4000ffffffff')):
    """Construct a structurally valid 78,422-byte image (used only for synthetic self-tests)."""
    def fr82(data79):
        c = crc16(data79)
        return bytes([0]) + bytes(data79) + bytes([c & 0xFF, c >> 8])
    assert len(blockA) == 40 and len(rep) == 4 and len(main) == 938
    out = bytearray(b'\xff' * 16) + opt * 3 + b'\x00' + b'\xff' * 32
    c = crc16(blockA)
    out += b'\x00' + bytes(blockA) + bytes([c & 0xFF, c >> 8]) + b'\x01' * 39
    for fr in rep:
        out += bytes(b for b in fr82(fr) for _ in range(4))
    for fr in main:
        out += fr82(fr)
    out += b'\xff' * (78422 - len(out))
    assert len(out) == 78422
    return bytes(out)

def parse_bytes(d, name='<mem>'):
    r = parse(bytes(d)); r['path'] = name
    return r


if __name__ == '__main__':
    for p in sys.argv[1:]:
        r = parse(p)
        print(p)
        print('  option block x3 identical:', len(set(r['opt'])) == 1, r['opt'][0].hex())
        print('  blockA:', r['blockA'].hex())
        print('  0x01 run len', len(r['ones_run']), 'all 01:', set(r['ones_run']) == {1})
        print('  main frames at file offset', r['main_base'], 'count', len(r['main']))
        print('  trailer', len(r['trailer']), 'bytes, all FF:', set(r['trailer']) == {0xFF})
        print('  errors:', r['errors'] or 'none')
