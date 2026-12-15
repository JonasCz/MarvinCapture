"""Semi-automatic trace follower on the trace-response map from prep.py.
Follows a bright ridge in 45-degree steps from a start point and direction, steps straight through
silkscreen, and stops at a via, a pad/pour (ridge too wide), or when the ridge fades.
usage (library): Tracer(t_png, silk_png, vias_json).follow((x, y), (dx, dy)) -> dict
CLI: python3 -I tracer.py WORKPREFIX X Y DX DY   (WORKPREFIX_t.png, _silk.png, _vias.json)"""
import sys, os, json, math, cv2, numpy as np

DIRS = [(1, 0), (1, 1), (0, 1), (-1, 1), (-1, 0), (-1, -1), (0, -1), (1, -1)]


def unit(i):
    dx, dy = DIRS[i % 8]
    n = math.hypot(dx, dy)
    return np.array([dx / n, dy / n])


class Tracer:
    def __init__(self, t_png, silk_png, vias_json, extra_vias=()):
        self.t = cv2.imread(t_png, cv2.IMREAD_GRAYSCALE).astype(np.float32)
        self.silk = cv2.imread(silk_png, cv2.IMREAD_GRAYSCALE) > 0
        self.vias = np.array(json.load(open(vias_json)) + list(extra_vias), float).reshape(-1, 3)
        self.h, self.w = self.t.shape

    def val(self, p):
        x, y = int(round(p[0])), int(round(p[1]))
        if 0 <= x < self.w and 0 <= y < self.h:
            return self.t[y, x]
        return 0.0

    def is_silk(self, p, r=3):
        x, y = int(round(p[0])), int(round(p[1]))
        return self.silk[max(0, y - r):y + r + 1, max(0, x - r):x + r + 1].mean() > 0.3

    def seg(self, p, d, a=3, b=15):
        return np.mean([self.val(p + d * s) for s in range(a, b + 1, 2)])

    def width(self, p, d, thr):
        n = np.array([-d[1], d[0]])
        w = 0
        for sgn in (1, -1):
            for s in range(1, 40):
                if self.val(p + sgn * n * s) < thr:
                    break
                w += 1
        return w

    def recentre(self, p, d):
        n = np.array([-d[1], d[0]])
        offs = np.arange(-6, 7)
        v = np.array([self.val(p + n * o) for o in offs])
        v = np.clip(v - np.percentile(v, 30), 0, None)
        if v.sum() <= 0:
            return p
        c = (v * offs).sum() / v.sum()
        return p + n * np.clip(c, -2, 2)

    def follow(self, p, di, thr=None, maxlen=6000, step=3, stop_at=None):
        p = np.array(p, float)
        if not isinstance(di, int):
            ang = math.atan2(di[1], di[0])
            di = int(round(ang / (math.pi / 4))) % 8
        base = np.median(self.t[int(p[1]) - 60:int(p[1]) + 60, int(p[0]) - 60:int(p[0]) + 60])
        thr = thr if thr is not None else max(18.0, base + 12)
        path = [p.copy()]
        silkrun = 0
        notes = []
        L = 0
        while L < maxlen:
            # via stop
            if len(self.vias) and L > 12:
                dd = np.hypot(self.vias[:, 0] - p[0], self.vias[:, 1] - p[1])
                k = int(np.argmin(dd))
                if dd[k] < self.vias[k, 2] + 4:
                    path.append(self.vias[k, :2].copy())
                    return dict(path=path, end='via', at=self.vias[k, :2].tolist(), notes=notes, len=L)
            if stop_at is not None:
                r = stop_at(p)
                if r:
                    return dict(path=path, end=r, at=p.tolist(), notes=notes, len=L)
            if self.is_silk(p + unit(di) * 6):
                silkrun += step
                if silkrun > 90:
                    notes.append('lost under silk at %d,%d' % tuple(p))
                    return dict(path=path, end='silk', at=p.tolist(), notes=notes, len=L)
                p = p + unit(di) * step
                L += step
                path.append(p.copy())
                continue
            if silkrun:
                notes.append('crossed silk %dpx near %d,%d' % (silkrun, p[0], p[1]))
                silkrun = 0
            cands = []
            for k, bias in ((0, 1.12), (1, 1.0), (-1, 1.0)):
                d = unit(di + k)
                cands.append((self.seg(p, d) * bias, k))
            cands.sort(reverse=True)
            sc, k = cands[0]
            if sc < thr:
                return dict(path=path, end='fade', at=p.tolist(), notes=notes, len=L)
            di = (di + k) % 8
            d = unit(di)
            p = p + d * step
            p = self.recentre(p, d)
            L += step
            path.append(p.copy())
            if L > 20 and self.width(p, d, thr) > 34:
                return dict(path=path, end='wide', at=p.tolist(), notes=notes, len=L)
        return dict(path=path, end='maxlen', at=p.tolist(), notes=notes, len=L)


if __name__ == '__main__':
    W = sys.argv[1]
    tr = Tracer(W + '_t.png', W + '_silk.png', W + '_vias.json')
    r = tr.follow((float(sys.argv[2]), float(sys.argv[3])), (float(sys.argv[4]), float(sys.argv[5])))
    pts = r['path']
    simp = [pts[0]] + [pts[i] for i in range(10, len(pts), 10)] + [pts[-1]]
    print(r['end'], [round(v) for v in r['at']], r['notes'])
    print(';'.join('%d,%d' % tuple(q) for q in simp))
