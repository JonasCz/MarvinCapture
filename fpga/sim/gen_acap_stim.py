#!/usr/bin/env python3
"""Stimulus files for the acap benches (fpga/sim/run_acap.sh). Inputs are the local captures in
decode/captures (not in git); outputs go where the caller says.

usage:
  gen_acap_stim.py bt656 AVI FIRST NFRAMES OUT.bin [--faults]
      PAL BT.656 (625 x 1728, the raster of acap_gen656) built from YUY2 720x576 frames of an AVI
      (the vendor hardware-decoder capture): frame row 2k -> F = 0 line 23 + k, row 2k + 1 -> F = 1
      line 336 + k; values clipped to 1..254. --faults injects, in the second frame: a short line
      (1000 bytes), a long line (1500), an EAV with a protection error, a missing EAV, an SAV with a
      protection error (lines listed in OUT.bin.faults).
  gen_acap_stim.py raw U8 OFFSET NBYTES OUT.bin       bytes of a rawcap capture, as they came off VPO
  gen_acap_stim.py wav WAV OFFSET NFRAMES OUT.bin     s16 stereo frames (L, R) of a WAV, raw
"""
import struct, sys


def xy(f, v, h):
    return 0x80 | f << 6 | v << 5 | h << 4 | (v ^ h) << 3 | (f ^ h) << 2 | (f ^ v) << 1 | (f ^ v ^ h)


def pal_fv(ln):
    f = 1 if ln >= 313 else 0
    v = 1 if (ln <= 22 or 311 <= ln <= 335 or ln >= 624) else 0
    return f, v


def avi_frames(path, first, n):
    data = open(path, 'rb').read()
    out, pos, k = [], 0, 0
    while len(out) < n:
        pos = data.find(b'00dc', pos)
        if pos < 0:
            raise SystemExit('not enough frames')
        size = struct.unpack('<I', data[pos + 4:pos + 8])[0]
        if size == 720 * 576 * 2:
            if k >= first:
                out.append(data[pos + 8:pos + 8 + size])
            k += 1
        pos += 8
    return out


def bt656(frames, faults):
    blank = bytes([0x80, 0x10]) * 140
    out = bytearray()
    flist = []
    for fi, fr in enumerate(frames):
        for ln in range(1, 626):
            f, v = pal_fv(ln)
            eav = bytes([0xff, 0, 0, xy(f, v, 1)])
            sav = bytes([0xff, 0, 0, xy(f, v, 0)])
            if not v and (23 <= ln <= 310 or 336 <= ln <= 623):
                row = 2 * (ln - 23) if ln <= 310 else 2 * (ln - 336) + 1
                yuy2 = fr[row * 1440:(row + 1) * 1440]
                act = bytearray(1440)
                for i in range(0, 1440, 4):       # YUY2 Y0 U Y1 V -> BT.656 Cb Y Cr Y
                    act[i], act[i + 1], act[i + 2], act[i + 3] = yuy2[i + 1], yuy2[i], yuy2[i + 3], yuy2[i + 2]
                act = bytearray(min(254, max(1, b)) for b in act)
            else:
                act = bytearray(blank * 5 + blank[:40])     # 1440 bytes of blanking (VBI)
            if faults and fi == 1:
                if ln == 100:
                    act = act[:1000]; flist.append((fi, ln, 'short'))
                elif ln == 120:
                    act = act + act[:60]; flist.append((fi, ln, 'long'))
                elif ln == 141:
                    eav = eav[:3] + bytes([eav[3] ^ 0x01]); flist.append((fi, 140, 'eav-prot'))
                elif ln == 161:
                    eav = bytes([0x80, 0x10, 0x80, 0x10]); flist.append((fi, 160, 'no-eav'))
                elif ln == 400:
                    sav = sav[:3] + bytes([sav[3] ^ 0x02]); flist.append((fi, ln, 'sav-prot'))
            out += eav + blank + sav + act
    return bytes(out), flist


def main():
    a = sys.argv[1:]
    if not a:
        raise SystemExit(__doc__)
    if a[0] == 'bt656':
        frames = avi_frames(a[1], int(a[2]), int(a[3]))
        data, fl = bt656(frames, '--faults' in a)
        open(a[4], 'wb').write(data)
        with open(a[4] + '.faults', 'w') as fh:
            for f in fl:
                fh.write('%d %d %s\n' % f)
    elif a[0] == 'raw':
        with open(a[1], 'rb') as fh:
            fh.seek(int(a[2]))
            open(a[4], 'wb').write(fh.read(int(a[3])))
    elif a[0] == 'wav':
        d = open(a[1], 'rb').read()
        i = d.find(b'data')
        pcm = d[i + 8:]
        o = int(a[2]) * 4
        open(a[4], 'wb').write(pcm[o:o + int(a[3]) * 4])
    else:
        raise SystemExit(__doc__)


if __name__ == '__main__':
    main()
