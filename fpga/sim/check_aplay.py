#!/usr/bin/env python3
"""Checks the logs of tb_aplay (fpga/sim/run_aplay.sh). Usage: check_aplay.py RUNDIR MODE [STATUS_IN 1/0]

MODE 0 (host playout scenario, fpga/sim/aplay_gen.c):
  - every content line after the timeline start is either the host line for exactly this TL (played,
    with the sent length), or a repeat of the previous content line (black before the first played
    line); never a line at the wrong TL, never a line that was sent behind the stall (late);
  - every line sent on time (kind 0) is played; counters in the status block (I2C) match the output:
    played, underrun + early = repeats, late = lines behind the stall, early >= 1 (the missing line);
  - audio: every frame of the AC-link while playing carries either silence or exactly sample S
    (L = g(S), R = h(S)); every sent sample before the latch is played or (late record only)
    discarded; status counters match; S tracks TL (48000 / 15625 samples per line);
  - sticky framing error code 1 (the corrupted record); status IN packets: CRC, design id 3, stream 0,
    status records (type 1, 48 bytes, version 1) with non-decreasing TL.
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
    d, mode = sys.argv[1], int(sys.argv[2])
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
    if mode != 0:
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
    s_sil, s_disc, s_recs, s_bytes = u32(st, 28), u32(st, 32), u32(st, 36), u32(st, 40)
    flags = st[1]

    sent = {}
    sent_audio = []
    for l in open(os.path.join(d, "aplay_sent.txt")):
        f = l.split()
        if f[0] == "L":
            sent[int(f[1])] = (int(f[2]), int(f[3]))
        else:
            sent_audio.append(tuple(int(x) for x in f[1:]))

    # ---------------------------------------------------------------- video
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
            elif sent[tl][1] != 0:
                errs.append("TL %d played although it was sent late/corrupted" % tl)
            elif sent[tl][0] != n:
                errs.append("TL %d played with %d good bytes, sent %d" % (tl, n, sent[tl][0]))
            played.add(tl)
            prev = (kind, tlc)
        elif kind == 1 and prev == (1, tlc) and tlc < tl:
            repeats += 1
        elif kind == 0 and prev is None:
            repeats += 1
        else:
            errs.append("TL %d: wrong content (kind %d, tlc %d, n %d, previous %s)" % (tl, kind, tlc, n, prev))
    for tl, (n, kind) in sent.items():
        if kind == 0 and tl < s_tl and tl not in played:
            errs.append("TL %d sent on time but not played" % tl)
    nlate = sum(1 for tl, (n, k) in sent.items() if k == 1)
    if s_played != len(played):
        errs.append("status played %d, seen %d" % (s_played, len(played)))
    if s_under + s_early != repeats:
        errs.append("status underrun %d + early %d != repeats seen %d" % (s_under, s_early, repeats))
    if s_late != nlate:
        errs.append("status late %d, lines due before the stall release %d" % (s_late, nlate))
    if s_early < 1 or s_under < 8:
        errs.append("expected early >= 1 and underrun >= 8: %d %d" % (s_early, s_under))
    if not (flags & 2) or ((flags >> 2) & 3) != 1:
        errs.append("framing error flags %02x (want error, code 1)" % flags)

    # ---------------------------------------------------------------- audio
    sil, ok, seen = 0, 0, set()
    for l in open(os.path.join(d, "aplay_audio.txt")):
        f = l.split()
        on, s, L, R = int(f[2]), int(f[3]), int(f[4], 16), int(f[5], 16)
        if not on or s >= s_s:
            continue
        if L == 0 and R == 0:
            sil += 1
        elif L == g(s) and R == h(s):
            ok += 1
            seen.add(s)
        else:
            errs.append("audio frame S=%d: %04x %04x, want %04x %04x or silence" % (s, L, R, g(s), h(s)))
            if len(errs) > 30:
                break
    late_missing = 0
    for first, k, kind in sent_audio:
        for n in range(first, first + k):
            if n >= s_s:
                continue
            if n not in seen:
                if kind == 1:
                    late_missing += 1
                else:
                    errs.append("audio sample %d sent on time, not played" % n)
                    break
    if s_sil != sil:
        errs.append("status silence %d, seen %d" % (s_sil, sil))
    if s_disc != late_missing or s_disc == 0:
        errs.append("status discarded %d, late samples not played %d (want equal, > 0)" % (s_disc, late_missing))
    if sil < 960:
        errs.append("expected >= 960 silent frames (missing record), saw %d" % sil)
    if abs(s_s - s_tl * 48000 / 15625) > 8:
        errs.append("S %d does not track TL %d" % (s_s, s_tl))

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

    report(errs, "played %d, repeats %d (underrun %d, early %d), late %d; audio ok %d, silence %d, "
           "discarded %d; %d status records, %d IN packets; records %d, OUT packets %d"
           % (len(played), repeats, s_under, s_early, s_late, ok, sil, s_disc, recs, len(pk), s_recs, s_bytes))


def report(errs, summary):
    for e in errs[:30]:
        print("ERROR", e)
    print(summary)
    print("CHECK FAIL" if errs else "CHECK PASS")
    sys.exit(1 if errs else 0)


if __name__ == "__main__":
    main()
