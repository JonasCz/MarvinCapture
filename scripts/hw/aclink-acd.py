#!/usr/bin/env python3
"""AC-link evidence from an acap_acd capture (acap-image.md section 16.5) or clicks in a WAV.

usage: aclink-acd.py FILE.acd [--ifclk 48|30]   (MarvinFpgaTool fw-acap-capture --acd-out FILE.acd)
       aclink-acd.py FILE.wav                    (any 16-bit stereo capture: clicks only)

FILE.acd: per record u16 LE first sample index, u8 record byte 5 (b2:0 n, b3 SOVF, b4 NR, b5 INV),
n x (s16 L, s16 R), 12 trailer bytes: per sample k < 6 byte 2k = IFCLK between this sample's arrival
and the previous one's minus the nominal frame (1000 at 48 MHz), signed; byte 2k+1 = {b7:4 extra BIT_CLK
edges the IFCLK sampler ignored in that interval, b3:0 its accepted BIT_CLK rises - 256, signed}.

Clicks (section 16.4 rule, per channel): |x[n] - (x[n-1] + x[n+1]) / 2| >= 16384 while |x[n-1] - x[n+1]|,
|x[n-2] - x[n-1]|, |x[n+1] - x[n+2]| < 2048. A slip that only halves a value is not a click; the
interval column of an .acd file shows those too.

Prints: samples, clicks (L, R, frames), NR / INV records, the interval histogram, short frames
(interval <= -2: the BIT_CLK-clocked receiver counted an extra edge), how many clicks fall on a short
frame, the extra-edge counts the sampler saw, and the accepted-rise deviations.
"""
import sys, struct, collections


def clicks(x):
    out = []
    for n in range(2, len(x) - 2):
        a, b, c = x[n - 1], x[n], x[n + 1]
        if abs(b - (a + c) / 2) >= 16384 and abs(a - c) < 2048 and abs(x[n - 2] - a) < 2048 and abs(c - x[n + 2]) < 2048:
            out.append(n)
    return out


def s8(v):
    return v - 256 if v >= 128 else v


def s4(v):
    return v - 16 if v >= 8 else v


def wav(path):
    d = open(path, 'rb').read()
    i = 12
    while i + 8 <= len(d):
        cid, sz = d[i:i + 4], struct.unpack('<I', d[i + 4:i + 8])[0]
        if cid == b'data':
            pcm = d[i + 8:i + 8 + sz]
            n = len(pcm) // 4
            v = struct.unpack('<%dh' % (2 * n), pcm[:4 * n])
            L, R = v[0::2], v[1::2]
            cl, cr = clicks(L), clicks(R)
            print('%s: %d samples (%.1f s), clicks L %d, R %d, frames %d' % (path, n, n / 48000, len(cl), len(cr),
                                                                             len(set(cl) | set(cr))))
            for k in sorted(set(cl) | set(cr))[:30]:
                print('  click at sample %d (%.3f s): L %d R %d' % (k, k / 48000, L[k], R[k]))
            return
        i += 8 + sz + (sz & 1)
    print('no data chunk')


def acd(path):
    d = open(path, 'rb').read()
    i = 0
    L, R, dev, dr, gl, nrdy, inv, recs = [], [], [], [], [], 0, 0, 0
    nxt = None
    gaps = 0
    while i + 3 <= len(d):
        first, b5 = struct.unpack('<HB', d[i:i + 3])
        n = b5 & 7
        if i + 3 + 4 * n + 12 > len(d):
            break
        if nxt is not None and first != nxt:
            gaps += (first - nxt) & 0xffff
        nxt = (first + n) & 0xffff
        sm = struct.unpack('<%dh' % (2 * n), d[i + 3:i + 3 + 4 * n])
        tr = d[i + 3 + 4 * n:i + 15 + 4 * n]
        recs += 1
        nrdy += (b5 >> 4) & 1
        inv += (b5 >> 5) & 1
        for k in range(n):
            L.append(sm[2 * k]); R.append(sm[2 * k + 1])
            if k < 6:
                dev.append(s8(tr[2 * k])); dr.append(s4(tr[2 * k + 1] & 15)); gl.append(tr[2 * k + 1] >> 4)
            else:
                dev.append(None); dr.append(None); gl.append(None)
        i += 15 + 4 * n
    ns = len(L)
    cl, cr = clicks(L), clicks(R)
    cf = sorted(set(cl) | set(cr))
    print('%s: %d records, %d samples (%.1f s), index gaps %d samples' % (path, recs, ns, ns / 48000, gaps))
    print('clicks: L %d, R %d, frames %d; records with NR %d, INV %d' % (len(cl), len(cr), len(cf), nrdy, inv))
    hd = collections.Counter(v for v in dev if v is not None)
    print('interval - nominal (IFCLK): ' + ', '.join('%+d: %d' % (k, hd[k]) for k in sorted(hd)))
    short = [j for j, v in enumerate(dev) if v is not None and v <= -2]
    print('short frames (<= -2): %d' % len(short))
    sset = set(short)
    on = sum(1 for k in cf if k in sset)
    print('clicks on a short frame: %d of %d' % (on, len(cf)))
    hr = collections.Counter(v for v in dr if v is not None)
    print('accepted BIT_CLK rises - 256: ' + ', '.join('%+d: %d' % (k, hr[k]) for k in sorted(hr)))
    print('extra BIT_CLK edges seen (sum over samples): %d, samples with any: %d'
          % (sum(v for v in gl if v), sum(1 for v in gl if v)))
    gs = [j for j, v in enumerate(gl) if v]
    print('short frames with an extra edge seen: %d of %d; extra edges outside short frames: %d samples'
          % (sum(1 for j in short if gl[j]), len(short), sum(1 for j in gs if j not in sset)))
    for k in cf[:20]:
        print('  click at sample %d (%.3f s): L %d R %d, interval %s, rises %s, extra edges %s'
              % (k, k / 48000, L[k], R[k], dev[k], dr[k], gl[k]))
    for j in short[:20]:
        print('  short frame at sample %d: interval %d, L %d R %d (neighbours L %d/%d R %d/%d), extra edges %s'
              % (j, dev[j], L[j], R[j], L[j - 1] if j else 0, L[j + 1] if j + 1 < ns else 0,
                 R[j - 1] if j else 0, R[j + 1] if j + 1 < ns else 0, gl[j]))


def main():
    if len(sys.argv) < 2:
        print(__doc__); sys.exit(2)
    p = sys.argv[1]
    if p.endswith('.wav'):
        wav(p)
    else:
        acd(p)


if __name__ == '__main__':
    main()
