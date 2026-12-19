"""Test patterns for the decoder comparison (decode/ycdecode/README.md "Comparison").

Writes raw yuv422p frames (720 x 576, BT.601 limited range, progressive: both fields the same
picture) to stdout or a file: python gen_patterns.py OUT.yuv [SECONDS_PER_PATTERN]

Patterns, in order (each SECONDS_PER_PATTERN, default 2 s at 25 fps):
  bars      EBU 75 % colour bars (100 % white)
  burst     luma multiburst 0.5 / 1 / 2 / 3 / 4 / 4.8 MHz, a 0.5-5.5 MHz sweep and a grey ramp
  zone      luma zone plate (circular, up to ~5.5 MHz / ~200 c/aph) on mid grey
  edges     saturated colour squares with sharp edges, fine text on colour and on grey,
            skin-tone patches, a colour ramp
Every frame carries its index as a 16-bit code in rows 4-19 (excluded from the metrics).
"""
import sys

import cv2
import numpy as np

W, H = 720, 576
FS = 13.5e6  # luma sample rate of BT.601


def rgb_to_ycbcr(r, g, b):
    """r, g, b in 0..1 (gamma-corrected) -> limited-range Y, Cb, Cr floats."""
    y = 0.299 * r + 0.587 * g + 0.114 * b
    cb = (b - y) / 1.772
    cr = (r - y) / 1.402
    return 16 + 219 * y, 128 + 224 * cb, 128 + 224 * cr


def blank():
    return np.full((H, W), 16.0), np.full((H, W), 128.0), np.full((H, W), 128.0)


def bars():
    y, cb, cr = blank()
    cols = [(1, 1, 1), (.75, .75, 0), (0, .75, .75), (0, .75, 0), (.75, 0, .75), (.75, 0, 0), (0, 0, .75), (0, 0, 0)]
    for i, c in enumerate(cols):
        x0, x1 = i * W // 8, (i + 1) * W // 8
        yy, bb, rr = rgb_to_ycbcr(*c)
        y[:, x0:x1], cb[:, x0:x1], cr[:, x0:x1] = yy, bb, rr
    return y, cb, cr


def burst():
    y, cb, cr = blank()
    x = np.arange(W)
    # multiburst: 6 packets, top third
    freqs = [0.5e6, 1e6, 2e6, 3e6, 4e6, 4.8e6]
    row = np.full(W, 126.0)
    pw = (W - 60) // len(freqs)
    for i, f in enumerate(freqs):
        a = 30 + i * pw + 6
        b = a + pw - 12
        row[a:b] = 126 + 80 * np.sin(2 * np.pi * f / FS * (x[a:b] - a))
    y[24:200] = row
    # sweep 0.5 -> 5.5 MHz over the line
    f = 0.5e6 + (5.5e6 - 0.5e6) * x / W
    ph = 2 * np.pi * np.cumsum(f) / FS
    y[200:380] = 126 + 80 * np.sin(ph)
    # grey ramp 16 .. 235 and steps
    y[380:470] = 16 + 219 * x / (W - 1)
    steps = np.floor(x / (W / 11)) * (219 / 10) + 16
    y[470:576] = steps
    return y, cb, cr


def zone():
    y, cb, cr = blank()
    yy, xx = np.mgrid[0:H, 0:W].astype(float)
    # frame lines: the vertical frequency counts in frame lines (both fields woven)
    cx, cy = W / 2, H / 2
    # phase k r^2: horizontal frequency at x = k (x - cx) / pi cycles/sample; 0.41 c/s (5.5 MHz) at the edge
    kx = 0.41 * np.pi / cx
    ky = 0.5 * np.pi / cy * 0.9
    ph = kx * (xx - cx) ** 2 + ky * (yy - cy) ** 2
    y[:] = 126 + 90 * np.cos(ph)
    return y, cb, cr


def put_text(img, text, org, scale, colour, thick=1):
    cv2.putText(img, text, org, cv2.FONT_HERSHEY_SIMPLEX, scale, colour, thick, cv2.LINE_AA)


def edges():
    rgb = np.full((H, W, 3), 0.5)
    sq = [(1, 0, 0), (0, 1, 0), (0, 0, 1), (1, 1, 0), (0, 1, 1), (1, 0, 1), (.75, 0, 0), (0, 0, .75)]
    for i, c in enumerate(sq):
        x0 = 20 + (i % 4) * 175
        y0 = 30 + (i // 4) * 120
        rgb[y0:y0 + 100, x0:x0 + 160] = c
        # a thin white and a thin black line through each square
        rgb[y0 + 40:y0 + 42, x0:x0 + 160] = 1
        rgb[y0 + 60:y0 + 62, x0:x0 + 160] = 0
        rgb[y0:y0 + 100, x0 + 80:x0 + 82] = 1
    # skin tones (light to dark) and a colour ramp
    skins = [(.96, .80, .69), (.90, .70, .55), (.78, .57, .44), (.60, .42, .31), (.42, .28, .20), (.30, .20, .15)]
    for i, c in enumerate(skins):
        rgb[280:340, 20 + i * 115:20 + i * 115 + 105] = c
    hue = np.linspace(0, 1, W, endpoint=False)
    h6 = hue * 6
    r = np.clip(np.abs(h6 - 3) - 1, 0, 1)
    g = np.clip(2 - np.abs(h6 - 2), 0, 1)
    b = np.clip(2 - np.abs(h6 - 4), 0, 1)
    rgb[350:400] = np.stack([r, g, b], axis=1)[None, :, :] * 0.75
    img = (np.clip(rgb, 0, 1) * 255).astype(np.uint8)[:, :, ::-1].copy()  # BGR for cv2
    # fine text on grey, on red, on blue
    img[410:576, :] = (128, 128, 128)
    img[430:470, 360:720] = (0, 0, 200)
    img[490:530, 360:720] = (200, 0, 0)
    for k, yv in enumerate((450, 510, 560)):
        put_text(img, "The quick brown fox 0123456789", (10, yv), 0.55, (255, 255, 255))
        put_text(img, "jumps over the lazy dog ABCDEF", (370, yv), 0.5, (255, 255, 255) if k < 2 else (0, 0, 0))
    put_text(img, "Small print: MarvinCapture decoder test 1.0 mm", (10, 425), 0.4, (0, 0, 0))
    f = img[:, :, ::-1].astype(float) / 255
    return rgb_to_ycbcr(f[:, :, 0], f[:, :, 1], f[:, :, 2])


def stamp(y, idx):
    """16-bit frame index in rows 4-19: 16 blocks of 36 samples from x = 72."""
    for bit in range(16):
        v = 235 if (idx >> (15 - bit)) & 1 else 16
        y[4:20, 72 + bit * 36:72 + bit * 36 + 36] = v


def to422(y, cb, cr):
    cb2 = (cb[:, 0::2] + cb[:, 1::2]) / 2
    cr2 = (cr[:, 0::2] + cr[:, 1::2]) / 2
    q = lambda a: np.clip(np.rint(a), 1, 254).astype(np.uint8)
    return q(y).tobytes() + q(cb2).tobytes() + q(cr2).tobytes()


def main():
    out = open(sys.argv[1], "wb")
    secs = float(sys.argv[2]) if len(sys.argv) > 2 else 2.0
    start = int(sys.argv[3]) if len(sys.argv) > 3 else 0
    idx = start
    for gen in (bars, burst, zone, edges):
        y, cb, cr = gen()
        for _ in range(int(secs * 25)):
            yy = y.copy()
            stamp(yy, idx)
            out.write(to422(yy, cb, cr))
            idx += 1
    print(idx - start, "frames", file=sys.stderr)


if __name__ == "__main__":
    main()
