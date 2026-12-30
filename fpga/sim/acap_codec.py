"""Python reference of the two line coders, written from docs/reference/codec.md (not from the HDL or
marvin_codec.c), for check_acap.py. Both decoders also check that the bits are the ones the encoder rules give
(escapes, raw blocks, padding, length), so a stream that decodes to the right samples without an error is
bit-exact."""


class CodeError(Exception):
    pass


def bits(b):
    return bin(int.from_bytes(b'\x01' + b, 'big'))[3:]


def end(s, pos):
    if len(s) - pos >= 8 or '1' in s[pos:] or pos > len(s):
        raise CodeError('%d bits left at the end' % (len(s) - pos))


def kof(a):
    return max(0, min(7, a.bit_length() - 8))


def zz(e):                                  # e mod 256 -> z
    return 2 * e if e < 128 else 511 - 2 * e


def code(z, k):
    q = z >> k
    if q >= 12:
        return '0' * 12 + format(z, '08b')
    return '0' * q + '1' + (format(z & ((1 << k) - 1), '0%db' % k) if k else '')


def rice(s, pos, k):                        # -> z, next position
    one = s.find('1', pos, pos + 12)
    if one < 0:
        z, pos = int(s[pos + 12:pos + 20] or '0', 2), pos + 20
        if z >> k < 12:
            raise CodeError('escape for z %d, k %d' % (z, k))
    else:
        z = (one - pos) << k
        pos = one + 1 + k
        if k:
            z |= int(s[one + 1:pos] or '0', 2)
        if z > 255:
            raise CodeError('z %d' % z)
    if pos > len(s):
        raise CodeError('the code runs past the end')
    return z, pos


# ---------------------------------------------------------------- coder A (acap)
def enc_a(x):
    prev, A, out = [128, 128, 128], [512, 512], []
    for i, v in enumerate(x):
        c = (1, 0, 2, 0)[i & 3]             # Cb Y Cr Y; component 0 = Y
        st = 1 if c else 0
        z = zz((v - prev[c]) & 255)
        prev[c] = v
        out.append(code(z, kof(A[st])))
        A[st] += 16 * z - (A[st] >> 3)
    s = ''.join(out)
    s += '0' * (-len(s) % 8)
    return int('1' + s, 2).to_bytes(len(s) // 8 + 1, 'big')[1:]


def dec_a(b, n):
    s, pos = bits(b), 0
    prev, A, out = [128, 128, 128], [512, 512], bytearray()
    for i in range(n):
        c = (1, 0, 2, 0)[i & 3]
        st = 1 if c else 0
        z, pos = rice(s, pos, kof(A[st]))
        A[st] += 16 * z - (A[st] >> 3)
        prev[c] = (prev[c] + (z >> 1 if not z & 1 else 255 - (z >> 1))) & 255
        out.append(prev[c])
    end(s, pos)
    return bytes(out)


# ---------------------------------------------------------------- the lane set (araw)
LS4 = {4: (-6, -3, 13, 4), 5: (5, -9, 9, 6)}


class Lane:
    def __init__(self, pred, ref):
        self.pred, self.ref, self.A, self.x = pred, ref, 512, []

    def predict(self):
        x, i = self.x, len(self.x)
        if self.pred == 0:
            return x[-1] if i else 128
        if self.pred == 1:
            r = self.ref
            x1, al, a0 = (x[-1], r[i - 1], r[i]) if i else (r[0], r[0], r[0])
            hi, lo = max(x1, a0), min(x1, a0)
            return lo if al >= hi else hi if al <= lo else x1 + a0 - al
        s = sum(w * ((x[i - 1 - t] if i > t else 128) - 128) for t, w in enumerate(LS4[self.pred]))
        return max(0, min(255, 128 + ((s + 8) >> 4)))

    def z(self, v):                         # advance with sample v; -> its residual code length
        z = zz((v - self.predict()) & 255)
        k = kof(self.A)
        self.A += 16 * z - (self.A >> 3)
        self.x.append(v)
        return 20 if z >> k >= 12 else (z >> k) + 1 + k


def dec_lanes(b, ref, force_raw=False):
    """b: a coded record's payload; ref(): lane 0's reference samples (called for MED only).
    -> payload bytes in VPO order, lane-0 samples, dict of header fields"""
    p0, p1 = b[0] & 15, b[0] >> 4
    w = int.from_bytes(b[2:4], 'little')
    n, swap, two = w & 0xfff, w >> 12 & 1, p1 != 15
    if b[1] != 0x20 or w >> 13 != 3 or p0 > 1 or p1 not in (4, 5, 15) or n == 0 or (swap and not two):
        raise CodeError('lane-set header %s' % b[:4].hex())
    r = None
    if p0 == 1:
        r = ref(n)
        if r is None:
            raise CodeError('MED without its reference')
    lanes = [Lane(p0, r)] + ([Lane(p1, None)] if two else [])
    s, pos = bits(b[4:]), 0
    nraw = 0
    for b0 in range(0, n, 32):
        m = min(32, n - b0)
        for ln in lanes:
            raw = s[pos:pos + 1] == '1'
            pos += 1
            cost = 0
            if raw:
                if pos + 8 * m > len(s):
                    raise CodeError('raw block past the end')
                for _ in range(m):
                    cost += ln.z(int(s[pos:pos + 8], 2))
                    pos += 8
                nraw += 1
            else:
                for _ in range(m):
                    z, pos = rice(s, pos, kof(ln.A))
                    e = z >> 1 if not z & 1 else 255 - (z >> 1)
                    cost += ln.z((ln.predict() + e) & 255)
            if raw != (force_raw or cost > 8 * m):
                raise CodeError('block at %d: raw %d, coded size %d bits for %d samples' % (b0, raw, cost, m))
    end(s, pos)
    if two:
        out = bytearray(2 * n)
        out[swap::2] = bytes(lanes[0].x)
        out[1 - swap::2] = bytes(lanes[1].x)
    else:
        out = lanes[0].x
    return bytes(out), lanes[0].x, dict(pred0=p0, pred1=p1, swap=swap, n=n, raw_blocks=nraw)
