#!/usr/bin/env python3
"""Checks a tb_dvout run (fpga/sim/run_dvout.sh): what the FW3226 model put on the bus against the host
stream dvout_gen built, the event drain, and the image's counters.

usage: check_dvout.py RUNDIR [--stall]

Bus (it_tx.txt against dvout_expect.txt):
  - every isochronous header: speed 0, tag 1, channel 5, tcode 0xA, sy 0;
  - the data packets (longer than 8 bytes) go out in order, each exactly once, byte for byte, none missing
    up to the last one sent; nothing else but empty packets between them;
  - every empty packet is a valid CIP-only packet of the stream's format (the template's bytes) whose DBC is
    the DBC of the next data packet (61883: an empty packet carries the DBC of the next data block), or a
    zero-length packet when reg 60 b2 was set;
  - no "M" lines (the model never lacked a fetched packet at a cycle start);
  - without --stall: the whole host stream goes out unchanged, host packet i in cycle S + i (cycleMatch),
    0 underruns; with --stall: underruns happened, and (debt repay on) the last data packets are back on
    their planned cycle S + i;
  - the image's counters (regs 60-81 at the end) agree: data packets, underruns - skipped = debt.
Drain (drain.txt): the pop count continues from read to read; the bytes parse as stream-0 records (type 1
replies, 2/3 events, 4 notices) and hold the bench's DMA writes (6 quadlets at 01021000, 1 at 01010040).
"""
import sys


def main():
    d = sys.argv[1]
    stall = '--stall' in sys.argv
    errs = []
    tmpl = None
    host = []
    for line in open(d + '/dvout_expect.txt'):
        f = line.split()
        if f[0] == 'T':
            tmpl = bytes.fromhex(f[1])
        elif f[0] == 'P':
            host.append((int(f[1], 16), int(f[3]), bytes.fromhex(f[4]) if len(f) > 4 else b''))
    info = {}
    for line in open(d + '/tb.txt'):
        f = line.split()
        info[f[0]] = f[1:]
    S = int(info['S'][0])
    ctl = int(info['CTL'][0])
    zl = bool(ctl & 4)
    repay = bool(ctl & 2)
    regs = bytes.fromhex(info['REGS'][0]) if 'REGS' in info else b''
    tx = []
    miss = 0
    resets = []
    for line in open(d + '/it_tx.txt'):
        f = line.split()
        if f[0] == 'R':
            resets.append(int(f[1]))
        elif f[0] == 'M':
            miss += 1
        elif f[0] == 'T':
            tx.append((int(f[1]), int(f[2]), int(f[3], 16), bytes.fromhex(f[4]) if len(f) > 4 else b''))
    if miss:
        errs.append('%d cycles without a fetched packet (M)' % miss)
    for cyc, ln, hdr, data in tx:
        if (hdr >> 16) & 7 != 0 or (hdr >> 14) & 3 != 1 or (hdr >> 8) & 0x3f != 5 or (hdr >> 4) & 0xf != 0xa or hdr & 0xf:
            errs.append('cycle %d: iso header %08x' % (cyc, hdr))
            break
        if len(data) != ln:
            errs.append('cycle %d: %d bytes logged, length %d' % (cyc, len(data), ln))
    hdata = [(i, p) for i, p in enumerate(host) if p[1] > 8]
    k = 0                                   # next expected data packet (index into hdata)
    empties = zero = 0
    pending_empty = []                      # empties since the last data packet: DBC checked at the next one
    first_data_cycle = None
    for cyc, ln, hdr, data in tx:
        if ln > 8:
            if k >= len(hdata):
                errs.append('cycle %d: a data packet after the end of the stream' % cyc)
                break
            hi, (fl, hl, hb) = hdata[k]
            if data != hb:
                errs.append('cycle %d: data packet %d (host %d) differs' % (cyc, k, hi))
                break
            for c, e in pending_empty:
                if e[3] != hb[3]:
                    errs.append('cycle %d: empty packet DBC %02x, the next data packet has %02x' % (c, e[3], hb[3]))
            pending_empty = []
            if first_data_cycle is None:
                first_data_cycle = cyc
            hdata[k] = (hi, (fl, hl, hb), cyc)
            k += 1
        elif ln == 8:
            if data[:3] != tmpl[:3] or data[4:] != tmpl[4:]:
                errs.append('cycle %d: empty packet %s is not of the stream format %s' % (cyc, data.hex(), tmpl.hex()))
                break
            empties += 1
            pending_empty.append((cyc, data))
        elif ln == 0:
            if not zl:
                errs.append('cycle %d: zero-length packet without reg 60 b2' % cyc)
            zero += 1
        else:
            errs.append('cycle %d: packet of %d bytes' % (cyc, ln))
    sent_data = k
    if sent_data < len(hdata):
        errs.append('only %d of %d data packets sent' % (sent_data, len(hdata)))
    under = 0
    if not stall:
        n = min(len(tx), len(host))
        for i in range(n):
            # a bus reset (R lines) moves every later packet by the cycles it lost
            sh = sum(1 for r in resets if r < tx[i][0])
            if tx[i][3] != host[i][2] or tx[i][0] != S + i + sh:
                errs.append('no stall: transmitted packet %d (cycle %d) is not host packet %d at cycle %d' % (i, tx[i][0], i, S + i))
                break
        if len(tx) < len(host):
            errs.append('no stall: %d packets sent, %d in the stream' % (len(tx), len(host)))
    else:
        if repay and sent_data:
            hi, _, cyc = hdata[sent_data - 1]
            if cyc != S + hi + len(resets):
                errs.append('stall: the last data packet (host %d) went out in cycle %d, planned %d (debt not repaid)' % (hi, cyc, S + hi))
        late = [h for h in hdata[:sent_data] if h[2] != S + h[0]]
        under = len(late)
    # the image's counters
    if len(regs) >= 0x22:
        n_data = regs[8] | regs[9] << 8
        n_under = regs[0xc] | regs[0xd] << 8
        n_skip = regs[0xe] | regs[0xf] << 8
        debt = regs[0x10]
        st = regs[4]
        if st & 0x82:
            errs.append('status %02x: framing error or block overrun' % st)
        if n_data != sent_data:
            errs.append('reg 68: %d data packets, %d sent' % (n_data, sent_data))
        if repay and n_under - n_skip != debt:
            errs.append('underruns %d - skipped %d != debt %d' % (n_under, n_skip, debt))
        # review S3: writebacks with an event other than ack_complete (the model's BADWB knob) free nothing
        # and are counted in 71; the next good one frees past them, so the stream is unchanged
        nbad = int(info['BADWB'][0]) if 'BADWB' in info else 0
        if regs[0x11] != min(nbad, 255):
            errs.append('reg 71: %d bad writebacks, the model wrote %d' % (regs[0x11], nbad))
        if regs[0x1e]:
            errs.append('reg 7e: %d odd fetches / writebacks / swallowed writes' % regs[0x1e])
        tail = len(tx) - sum(1 for t in tx if t[0] <= hdata[-1][2]) if sent_data == len(hdata) and len(hdata[-1]) > 2 else 0
        if not stall and n_under > tail + 4:          # blocks fetched ahead after the stream ended
            errs.append('no stall: %d underruns (tail after the stream: %d)' % (n_under, tail))
        if stall and n_under == 0:
            errs.append('stall: no underrun counted')
        print('regs: data %d, underruns %d, skipped %d, debt %d, first data ts %04x (S %d = %04x)' % (
            n_data, n_under, n_skip, debt, regs[0x16] | regs[0x17] << 8, S,
            ((S // 8000) % 8) << 13 | S % 8000))
        # 76-78: the writeback of the first block that took a host packet (a data or a host empty packet:
        # the HDL's e_data), i.e. host packet 0 in the start cycle S (cycleMatch)
        if (regs[0x16] | regs[0x17] << 8) != (((S // 8000) % 8) << 13 | S % 8000) or not regs[0x18] & 1:
            errs.append('first host packet writeback timeStamp is not the start cycle S')
    # drain
    stream = b''
    pops = None
    for line in open(d + '/drain.txt'):
        f = line.split()
        p, b = int(f[1]), bytes.fromhex(f[3]) if len(f) > 3 else b''
        if pops is not None and p != pops:
            errs.append('drain: pop count %d, expected %d' % (p, pops))
        pops = (p + len(b)) & 0xff
        stream += b
    i = 0
    recs = {1: 0, 2: 0, 3: 0, 4: 0}
    ev = []
    nxt = 0
    while i < len(stream):
        if stream[i] == 0:
            i += 1
            continue
        if i + 2 > len(stream):
            errs.append('drain: record header cut at the end')
            break
        t, ln = stream[i] >> 4, (stream[i] & 0xf) << 8 | stream[i + 1]
        pay = stream[i + 2:i + 2 + ln]
        if len(pay) < ln:
            break                                   # the last record may continue (not drained yet)
        recs[t] = recs.get(t, 0) + 1
        if t == 2:
            a = int.from_bytes(pay[0:4], 'little')
            ev.append((a, int.from_bytes(pay[5:9], 'little')))
            nxt = a + 4
        elif t == 3:
            ev.append((nxt, int.from_bytes(pay[0:4], 'little')))
            nxt += 4
        i += 2 + ln
    want = [(0x01021000 + 4 * j, 0x5a000000 + j) for j in range(6)] + [(0x01010040, 0xc0ffee01)]
    for w in want:
        if w not in ev:
            errs.append('drain: event %08x = %08x missing' % w)
    if 'ARLIKE' in info:                            # AR-like pairs of the model: whole, except at a loss (counted by the bench)
        ev = [e for e in ev if not (e[0] >> 12 == 0x01028 and e[1] >> 24 in (0xab, 0xcd) and
                                    (e[0] & 4 != 0) == (e[1] >> 24 == 0xcd))]
    stray = [e for e in ev if e not in want]
    if stray:
        errs.append('drain: %d unexpected events, first %08x = %08x' % (len(stray), stray[0][0], stray[0][1]))
    print('bus: %d packets, %d data (of %d), %d empty, %d zero-length, %d late data packets, %d reset cycles; drain: %d bytes, records %s, %d events' % (
        len(tx), sent_data, len(hdata), empties, zero, under, len(resets), len(stream), recs, len(ev)))
    for e in errs[:20]:
        print('ERROR ' + e)
    print('CHECK PASS' if not errs else 'CHECK FAIL (%d)' % len(errs))
    return 1 if errs else 0


if __name__ == '__main__':
    sys.exit(main())
