#!/usr/bin/env python3
"""Checks the logs of tb_aplay (fpga/sim/run_aplay.sh). Usage: check_aplay.py RUNDIR MODE [STATUS_IN 1/0]

MODE 0 (host playout scenario, fpga/sim/aplay_gen.c: one line record per TL, audio inside):
  - every content line after the timeline start is either the host line for exactly this TL (shown,
    with the sent length), or a repeat of the previous content line (black before the first shown
    line); never a line at the wrong TL, never a line sent behind the stall (late);
  - status counters (all timeline lines): played = on-time records, played + underrun + early = TL,
    late = records due before the stall release, early >= 1, underrun >= 8;
  - audio: every AC-link frame while playing is silence or a sample that was sent; sample index minus
    frame index is one constant (A/V lock); no sample of a late line; every sample of an on-time line
    is played; silent frames = status silence fill + empty frames; S tracks A(TL);
  - sticky framing error code 1 (the corrupted record); status IN packets: CRC, design id 3, stream 0,
    status records (type 1, 48 bytes, version 1) with non-decreasing TL.
MODE 3: as MODE 0 on the NTSC timeline (525 lines, content lines 23-30 and 285-292).
MODE 1/2: frames were observed (the bench checks the raster and the pattern); MODE 2 also the tone.
"""
import os
import sys
import zlib

LPF = 625
WIN = [(23, 30), (336, 343)]


def g(n):
    return ((n * 37 + 11) & 0x7FFF) | 1


def h(n):
    return ((n * 91 + 1234) & 0x7FFF) | 1


def u32(b, o):
    return b[o] | b[o + 1] << 8 | b[o + 2] << 16 | b[o + 3] << 24


def main():
    global LPF, WIN
    d, mode = sys.argv[1], int(sys.argv[2])
    if mode == 3:
        LPF, WIN = 525, [(23, 30), (285, 292)]
    si = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    errs = []
    lines = []
    run_frame = None
    for l in open(os.path.join(d, "aplay_lines.txt")):
        f = l.split()
        if f[0] == "RUN":
            run_frame = int(f[1])
        elif f[0] == "L":
            lines.append(tuple(int(x) for x in f[1:]))
    tb = {}
    for l in open(os.path.join(d, "aplay_tb.txt")):
        f = l.split()
        tb[f[0]] = f[1:]
    frames = len({x[0] for x in lines})
    if mode not in (0, 3):
        if frames < 1:      # the bench itself checks the line count of each complete frame
            errs.append("no complete frame observed")
        if mode == 2:
            vals = []
            for l in open(os.path.join(d, "aplay_audio.txt")):
                f = l.split()
                vals.append((int(f[4], 16), int(f[5], 16)))
            while vals and vals[0] == (0, 0):     # frames before the link was switched on
                vals.pop(0)
            if len(vals) < 1000:
                errs.append("too few audio frames %d" % len(vals))
            for i, (a, b) in enumerate(vals):
                if a not in (0x2000, 0xE000) or a != b:
                    errs.append("tone sample %d: %04x %04x" % (i, a, b))
                    break
            runs = []
            cur, n = None, 0
            for a, _ in vals:
                if a == cur:
                    n += 1
                else:
                    if cur is not None:
                        runs.append(n)
                    cur, n = a, 1
            if any(r != 24 for r in runs[1:]):
                errs.append("tone half-periods not 24 samples: %s" % runs[:10])
        report(errs, "mode %d: %d frames, %d active lines" % (mode, frames, len(lines)))
        return

    st = bytes(int(x, 16) for x in tb["STATUS"])
    s_tl, s_s = u32(st, 4), u32(st, 8)
    s_played, s_under, s_early, s_late = u32(st, 12), u32(st, 16), u32(st, 20), u32(st, 24)
    s_empty, s_fill, s_recs, s_bytes = u32(st, 28), u32(st, 32), u32(st, 36), u32(st, 40)
    flags = st[1]

    # sent: one line record per TL: (n_pixels, kind, n_samples, first_sample)
    sent = {}
    for l in open(os.path.join(d, "aplay_sent.txt")):
        f = l.split()
        if f[0] == "L":
            sent[int(f[1])] = tuple(int(x) for x in f[2:6])

    # ---------------------------------------------------------------- video (content lines)
    if run_frame is None:
        errs.append("no RUN marker")
        run_frame = 1 << 30
    played, repeats, prev = set(), 0, None
    for frm, ln, F, V, kind, tlc, n in lines:
        inwin = any(a <= ln <= b for a, b in WIN)
        if not inwin:
            continue
        if frm < run_frame:
            if kind != 0:
                errs.append("content line before the timeline start not black: frame %d line %d" % (frm, ln))
            continue
        tl = (frm - run_frame) * LPF + ln - 1
        if tl >= s_tl:
            continue
        if kind == 1 and tlc == tl:
            if tl not in sent:
                errs.append("TL %d played but never sent" % tl)
            elif sent[tl][1] in (1, 2):
                errs.append("TL %d played although it was sent late/corrupted" % tl)
            elif sent[tl][0] != n:
                errs.append("TL %d played with %d good bytes, sent %d" % (tl, n, sent[tl][0]))
            played.add(tl)
            prev = (kind, tlc)
        elif kind == 0 and tl in sent and sent[tl][1] == 4:   # sent on time, shown black (coding 3 / no video)
            played.add(tl)
            prev = None
        elif kind == 1 and prev == (1, tlc) and tlc < tl:
            repeats += 1
        elif kind == 0 and prev is None:
            repeats += 1
        else:
            errs.append("TL %d: wrong content (kind %d, tlc %d, n %d, previous %s)" % (tl, kind, tlc, n, prev))
    for tl, (n, kind, ns, a0) in sent.items():
        if kind in (0, 4) and (n > 0 or kind == 4) and tl < s_tl and tl not in played:
            errs.append("content TL %d sent on time but not shown" % tl)
    # every timeline line counts now (content or not): lines decided = TL now (+- the current one)
    # kind 3 (due just after the stall release): may be late or not
    exp_played = sum(1 for tl, v in sent.items() if v[1] in (0, 4) and tl < s_tl)
    n3 = sum(1 for tl, v in sent.items() if v[1] == 3 and tl < s_tl)
    nlate = sum(1 for tl, v in sent.items() if v[1] == 1)
    if not (exp_played - 1 <= s_played <= exp_played + n3 + 1):
        errs.append("status played %d, on-time records before TL %d: %d (+ up to %d)" % (s_played, s_tl, exp_played, n3))
    if abs(s_played + s_under + s_early - s_tl) > 1:
        errs.append("played %d + underrun %d + early %d != lines %d" % (s_played, s_under, s_early, s_tl))
    if not (nlate <= s_late <= nlate + n3):
        errs.append("status late %d, lines due before the stall release %d (+ up to %d)" % (s_late, nlate, n3))
    if s_played + s_late + s_under + s_early < s_tl - 1 or s_played + s_late > exp_played + nlate + n3 + 1:
        errs.append("line accounting off")
    if s_early < 1 or s_under < 8:
        errs.append("expected early >= 1 and underrun >= 8: %d %d" % (s_early, s_under))
    if not (flags & 2) or ((flags >> 2) & 3) != 1:
        errs.append("framing error flags %02x (want error, code 1)" % flags)

    # ---------------------------------------------------------------- audio (per line)
    # the AC-link carries exactly the samples of the lines played, silence for the others, so the
    # sample index n and the AC'97 frame index S differ by one constant (A/V lock, never shifted)
    lookup, owner = {}, {}
    for tl, (n, kind, ns, a0) in sent.items():
        for i in range(a0, a0 + ns):
            lookup[(g(i), h(i))] = i
            owner[i] = (tl, kind)
    sil, ok, seen, offs = 0, 0, set(), set()
    for l in open(os.path.join(d, "aplay_audio.txt")):
        f = l.split()
        on, s, L, R = int(f[2]), int(f[3]), int(f[4], 16), int(f[5], 16)
        if not on or s >= s_s:
            continue
        if L == 0 and R == 0:
            sil += 1
            continue
        n = lookup.get((L, R))
        if n is None:
            errs.append("audio frame S=%d: %04x %04x is no sample that was sent" % (s, L, R))
            break
        offs.add(n - s)
        if n in seen:
            errs.append("audio sample %d played twice" % n)
        if owner[n][1] in (1, 2):
            errs.append("audio sample %d of a late line (TL %d) played" % (n, owner[n][0]))
        seen.add(n)
        ok += 1
    if len(offs) != 1:
        errs.append("audio not locked to the timeline: sample - frame offsets %s" % sorted(offs)[:8])
    off = min(offs) if offs else 0
    for tl, (n, kind, ns, a0) in sent.items():
        if kind in (0, 4) and a0 + ns - off < s_s - 8:
            missing = [i for i in range(a0, a0 + ns) if i not in seen]
            if missing:
                errs.append("samples %s of on-time TL %d not played" % (missing, tl))
                break
    if abs(sil - (s_fill + s_empty)) > 8:
        errs.append("silent frames %d vs status fill %d + empty %d" % (sil, s_fill, s_empty))
    if s_fill < 30:
        errs.append("expected silence fill for the missing lines, got %d" % s_fill)
    a_tl = s_tl * (3432 if mode == 3 else 3456) // 1125
    if not (0 <= a_tl - (s_s + off) <= 24):
        errs.append("S %d (+ offset %d) does not track TL %d (A = %d)" % (s_s, off, s_tl, a_tl))

    # ---------------------------------------------------------------- status IN
    pk = []
    for l in open(os.path.join(d, "aplay_in.txt")):
        f = l.split()
        b = bytes.fromhex(f[3])
        if zlib.crc32(b[:508]) != u32(b, 508):
            errs.append("IN packet CRC")
            continue
        if b[0] >> 4 != 0 or b[1] != 0x31:
            errs.append("IN packet header %02x %02x" % (b[0], b[1]))
        pk.append(b)
    pk.sort(key=lambda b: u32(b, 2))
    stream = b""
    for i, b in enumerate(pk):
        if u32(b, 2) != i:
            errs.append("IN sequence gap at %d" % i)
            break
        stream += b[8:508]
    i, recs, last_tl = 0, 0, -1
    while i < len(stream):
        if stream[i] == 0:
            i += 1
            continue
        t, ln = stream[i] >> 4, (stream[i] & 15) << 8 | stream[i + 1]
        p = stream[i + 2:i + 2 + ln]
        if t != 1 or ln != 48 or len(p) != 48 or p[0] != 1:
            errs.append("status record type %d len %d" % (t, ln))
            break
        tl = u32(p, 4)
        if tl < last_tl:
            errs.append("status record TL went back %d -> %d" % (last_tl, tl))
        last_tl, recs = tl, recs + 1
        i += 2 + ln
    if si and recs < 4:
        errs.append("only %d status records on the IN stream" % recs)

    report(errs, "lines played %d (content %d), underrun %d, early %d, late %d, content repeats %d; audio "
           "ok %d, silent %d (fill %d, empty %d), offset %d; %d status records, %d IN packets; records %d, "
           "OUT packets %d" % (s_played, len(played), s_under, s_early, s_late, repeats, ok, sil, s_fill,
                               s_empty, off, recs, len(pk), s_recs, s_bytes))


def report(errs, summary):
    for e in errs[:30]:
        print("ERROR", e)
    print(summary)
    print("CHECK FAIL" if errs else "CHECK PASS")
    sys.exit(1 if errs else 0)


if __name__ == "__main__":
    main()
