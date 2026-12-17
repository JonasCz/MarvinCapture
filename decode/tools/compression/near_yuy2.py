import os, numpy as np
src = open(os.path.join(os.path.dirname(__file__), 'near_study.py')).read().split("N = 300000")[0]
exec(src)
def avi_frames(p, nframes=1, skip=100):
    with open(p, 'rb') as f: buf = f.read(200_000_000)
    out, pos, k = [], buf.find(b'movi'), 0
    while len(out) < nframes:
        pos = buf.find(b'00dc', pos + 4)
        ln = int.from_bytes(buf[pos + 4:pos + 8], 'little')
        if ln == 720 * 576 * 2:
            k += 1
            if k > skip: out.append(np.frombuffer(buf[pos + 8:pos + 8 + ln], np.uint8))
        pos += 8
    return np.concatenate(out)
for fn in ["analog-hardware-decoder-0001.avi"]:
    for skip in (100, 600):
        f = avi_frames(C + "marvincapture-GUI-tests/" + fn, 1, skip).astype(np.int64)
        Y, U, V = f[0::2], f[1::4], f[3::4]
        print(f"\n{fn} frame {skip}")
        for near in (0, 1, 2):
            tot = 0; mse = 0
            for x, W, w in ((Y, 1440, 2), (U, 720, 1), (V, 720, 1)):  # W = same-field line above
                q, e = code_near(x[:250000], W, 'med', near)
                tot += rice_bits(q) * w
            bpp = tot / 4 * 2  # per pixel: Y + (U+V)/2 -> tot counts Y twice
            print(f"  NEAR={near}: {bpp:.2f} b/pixel of 16 -> {16/bpp:.2f}x -> {20.7*bpp/16:.1f} MB/s active PAL")
