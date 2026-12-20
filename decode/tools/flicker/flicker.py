"""Brightness flicker of a decoded PAL video (720x576: AVI from MarvinCaptureCLI, y4m from ycdec).

Measures the Y of a static, flat background area per field: the QR test DVD's white margin by
default (the code in the middle changes every frame, the margin does not). Anything that moves
there is the decoder's (or the source's) doing.

  python flicker.py hw.avi sw.avi [more files ...] [--skip FRAMES] [--regions r0:r1:c0:c1,...]

Per file it prints:
  bg          the background's average Y
  frame std   std of the per-frame level (both fields averaged): slow brightness wander
  f2f d       frame-to-frame change of that level, median and p99: flicker over several frames
  0.5-12.5Hz  power of the per-frame level in that band (the visible flicker), relative to the first file
  field off   field 1 (even rows) minus field 2 on the background: 25 Hz interlace flicker
  profile     that field difference down the picture (frame rows 20 .. 560): flat = a level the source
              has, a slope at the top = a clamp lagging the DC after the vertical interval
  line noise  std of the difference of neighbouring background line means (a fast clamp's noise)
"""
import argparse
import subprocess
import numpy as np

W, H = 720, 576


def frames(path, skip):
    p = subprocess.Popen(["ffmpeg", "-v", "error", "-i", path, "-vf", "extractplanes=y",
                          "-f", "rawvideo", "-pix_fmt", "gray", "-"], stdout=subprocess.PIPE)
    k = 0
    while True:
        b = p.stdout.read(W * H)
        if len(b) < W * H:
            break
        k += 1
        if k > skip:
            yield np.frombuffer(b, np.uint8).reshape(H, W).astype(np.float32)


def measure(path, regions, skip):
    lv, noise, prof = [], [], []
    for f in frames(path, skip):
        for fld in (0, 1):
            vals, lines = [], []
            for r0, r1, c0, c1 in regions:
                x = f[r0 + fld:r1:2, c0:c1]
                vals.append(x.mean())
                lines.append(x.mean(axis=1))
            lv.append(np.mean(vals))
            noise.append(np.std(np.diff(np.concatenate(lines))))
        prof.append(f[:, regions[1][2]:regions[1][3]].mean(axis=1))
    lv = np.array(lv)
    n = len(lv) // 2 * 2
    f1, f2 = lv[0:n:2], lv[1:n:2]
    fr = (f1 + f2) / 2
    x = fr - fr.mean()
    pw = np.abs(np.fft.rfft(x * np.hanning(len(x)))) ** 2
    fq = np.fft.rfftfreq(len(x), 1 / 25)
    pm = np.mean(prof, axis=0)
    pd = pm[0::2] - pm[1::2]
    return dict(bg=lv.mean(), fstd=fr.std(), d50=np.median(np.abs(np.diff(fr))),
                d99=np.percentile(np.abs(np.diff(fr)), 99), band=pw[fq >= 0.5].sum(),
                foff=np.mean(f1 - f2), noise=np.mean(noise),
                profile=[pd[r // 2] for r in (20, 60, 120, 200, 300, 400, 500, 560)])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("files", nargs="+")
    ap.add_argument("--skip", type=int, default=10, help="frames to skip at the start (lock-in)")
    ap.add_argument("--regions", default="30:90:60:660,120:460:30:150,120:460:580:690",
                    help="background rectangles, frame rows/cols r0:r1:c0:c1, comma separated; "
                         "the second also gives the profile's columns")
    a = ap.parse_args()
    regions = [tuple(int(v) for v in r.split(":")) for r in a.regions.split(",")]
    ref = None
    for path in a.files:
        m = measure(path, regions, a.skip)
        ref = ref or m["band"]
        print(f"{path}")
        print(f"  bg {m['bg']:.1f}  frame std {m['fstd']:.3f}  f2f d median {m['d50']:.3f} "
              f"p99 {m['d99']:.3f}  0.5-12.5Hz {m['band'] / ref:.2f}x  field off {m['foff']:+.2f}  "
              f"line noise {m['noise']:.3f}")
        print("  profile " + " ".join(f"{v:+.2f}" for v in m["profile"]))


if __name__ == "__main__":
    main()
