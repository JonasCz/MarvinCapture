#!/usr/bin/env python3
"""Check the dv image's isochronous records (stream type 1) against what tb_dv_ir.v sent.

usage: check_dv_ir.py PACKETS.txt SENT.txt

PACKETS.txt: "P <ep> <cycle> <hex>" per USB packet (fx2_model), "N" = streams restarted.
SENT.txt (tb_dv_ir.v): "S <n> <bad> <hex CIP + data>" a non-empty packet the FW3226 model accepted;
"L <n>" one lost in the model's IR FIFO; "K" a DBC jump at the source; "Y" from here the parser
discards (desync / switched off) until "X" (the host (re)started the context and the parser).

Checks (docs/handoff/phase2-dv-capture.md section 3): CRC, design id 1, stream-1 sequence without gaps
and no dropped records in the packet headers; every accepted non-empty packet (outside Y..X) is one
record, in order, with exactly the payload and the record type the rules give: 1 compact (data
only) when the static CIP fields equal the previous record's and DBC = previous DBC + its data blocks
(and the previous packet's status was good, and it is not the first after a start), else 2 full
(CIP + data), 3 full when the previous recorded packet had a bad status. Prints the overhead.
Exit 0 = pass.
"""
import sys, zlib

errors = []


def err(m):
    errors.append(m)
    if len(errors) <= 20:
        print('ERROR ' + m)


def main():
    pk = []
    for line in open(sys.argv[1]):
        p = line.split()
        if not p or p[0] != 'P':
            continue
        d = bytes.fromhex(p[3])
        if len(d) != 512 or zlib.crc32(d[:508]) & 0xffffffff != int.from_bytes(d[508:], 'little'):
            err('bad packet (length / CRC)'); continue
        if d[1] != 0x11:
            err('design id / version byte %02x' % d[1])
        if d[0] >> 4 == 1:
            pk.append(d)
    pk.sort(key=lambda d: int.from_bytes(d[2:6], 'little'))
    for i, d in enumerate(pk):
        if int.from_bytes(d[2:6], 'little') != i:
            err('stream 1: sequence gap at %d' % i); break
        if d[0] & 1 or int.from_bytes(d[6:8], 'little') >> 10:
            err('stream 1: records dropped (packet %d)' % i)
    if pk and int.from_bytes(pk[0][6:8], 'little') & 0x3ff != 0:
        err('first packet does not start at a record')
    data = b''.join(d[8:508] for d in pk)
    recs, i = [], 0
    while i < len(data):
        if data[i] == 0:
            i += 1; continue
        t, n = data[i] >> 4, ((data[i] & 15) << 8) | data[i + 1]
        if i + 2 + n > len(data):
            err('truncated record at the end'); break
        recs.append((t, data[i + 2:i + 2 + n])); i += 2 + n

    exp = []
    need_full, skipping, prev, prev_bad = True, False, None, False
    lost = 0
    for line in open(sys.argv[2]):
        p = line.split()
        if not p:
            continue
        if p[0] == 'Y':
            skipping = True
        elif p[0] == 'X':
            skipping, need_full, prev, prev_bad = False, True, None, False
        elif p[0] == 'L':
            lost += 1
        elif p[0] == 'S' and not skipping:
            b = bytes.fromhex(p[3]); bad = p[2] == '1'
            cip, dat = b[:8], b[8:]
            dbs = cip[1] or 256
            st = (cip[0:3], cip[4:6])
            full = need_full or prev is None or st != prev[0] or cip[3] != (prev[1] + prev[2]) % 256 or prev_bad
            t = (3 if prev_bad else 2) if full else 1
            exp.append((t, (cip + dat) if full else dat, int(p[1])))
            prev = (st, cip[3], len(dat) // (4 * dbs)); prev_bad = bad; need_full = False

    if len(recs) != len(exp):
        err('%d records, %d expected' % (len(recs), len(exp)))
    types = {1: 0, 2: 0, 3: 0}
    for k, (r, e) in enumerate(zip(recs, exp)):
        if r[0] != e[0]:
            err('record %d (packet %d): type %d, expected %d' % (k, e[2], r[0], e[0]))
        if r[1] != e[1]:
            err('record %d (packet %d): payload differs (%d / %d bytes)' % (k, e[2], len(r[1]), len(e[1])))
        types[r[0]] = types.get(r[0], 0) + 1
    payload = sum(len(e[1]) - (8 if e[0] != 1 else 0) for e in exp)
    rec_bytes = sum(2 + len(r[1]) for r in recs)
    usb = 512 * len(pk)
    pads = len(data) - rec_bytes
    if payload:
        print('records %d (type 1: %d, 2: %d, 3: %d); data %d bytes; framing: records %.3f %%, + packet '
              'headers/CRC %.3f %% (without the %d flush pad bytes; with them %.3f %%); %d packets lost at '
              'the source FIFO' %
              (len(recs), types[1], types[2], types.get(3, 0), payload, 100.0 * (rec_bytes - payload) / payload,
               100.0 * (usb - pads - payload) / payload, pads, 100.0 * (usb - payload) / payload, lost))
    if errors:
        print('CHECK FAIL (%d errors)' % len(errors)); return 1
    print('CHECK PASS'); return 0


sys.exit(main())
