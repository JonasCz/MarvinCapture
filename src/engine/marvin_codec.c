/* Pinnacle Studio 500-USB open driver
 * Copyright (C) 2026 Jonas Cz.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License
 * for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

/* Lossless line codec, reference model. Spec: docs/reference/codec.md. Keep the two in
 * step: every constant and rule below is part of the bitstream format. */

#include "marvin_codec.h"

#include <stdlib.h>
#include <string.h>

/* ---- format constants (spec section 4) ---- */
#define CAP 12u      /* Rice quotient cap: q >= CAP -> CAP zero bits + 8-bit z */
#define A_INIT 512u  /* Rice mean accumulator start (mean 4 x 128) */
#define R_INIT 512u  /* run accumulator start */
#define E_INIT 32u   /* SWITCH error trackers start (4 x 8) */
#define RUN_T4 19u   /* R < RUN_T4 -> groups of 4 */
#define RUN_T2 64u   /* R < RUN_T2 -> groups of 2 */

/* ---- predictor sets (spec section 3) ---- */
enum { CLS_NONE = 0, CLS_ACT2D = 1, CLS_ACT1D = 2 };
enum { REF_X1 = 0, REF_128 = 1 };
#define MAXTAPS 14

typedef struct {
    const char *name;
    uint8_t kind;  /* 0 = LS taps, 1 = LEFT, 2 = MED */
    uint8_t is2d;
    uint8_t ref;   /* REF_X1 / REF_128 */
    uint8_t sh;    /* weights are in units of 2^-sh */
    uint8_t cls;   /* classifier */
    uint8_t thr[3];
    uint8_t ntaps;
    int8_t row[MAXTAPS]; /* 0 = current line, 1 = previous line */
    int8_t dx[MAXTAPS];  /* row 0: -1..-8; row 1: -4..+4 */
    int8_t w[4][MAXTAPS];
} pc_set;

#define T_Y2D_ROW {0, 0, 0, 1, 1, 1}
#define T_Y2D_DX {-2, -3, -4, -1, 0, 1}
#define T_Y1D_ROW {0, 0, 0}
#define T_Y1D_DX {-2, -3, -4}
#define T_C_ROW {0, 0, 0, 0}
#define T_C_DX {-1, -2, -3, -4}
#define T_CV2D_ROW {0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1}
#define T_CV2D_DX {-2, -3, -4, -5, -6, -7, -8, -3, -2, -1, 0, 1, 2, 3}
#define T_CV1D_ROW {0, 0, 0, 0, 0, 0, 0}
#define T_CV1D_DX {-2, -3, -4, -5, -6, -7, -8}

static const pc_set g_sets[MARVIN_CODEC_P_COUNT] = {
    [MARVIN_CODEC_P_LEFT] = {"left", 1, 0, REF_X1, 0, CLS_ACT1D, {6, 10, 18}, 0, {0}, {0}, {{0}}},
    [MARVIN_CODEC_P_MED] = {"med", 2, 1, REF_X1, 0, CLS_ACT2D, {8, 13, 24}, 0, {0}, {0}, {{0}}},
    /* the compression study's sets (2, 4, 5, 6): how they were found, docs/reference/codec.md#prediction */
    [MARVIN_CODEC_P_SV_Y2D] = {"sv-y-2d", 0, 1, REF_X1, 3, CLS_ACT2D, {8, 13, 24}, 6, T_Y2D_ROW,
                            T_Y2D_DX,
                            {{-1, -1, 1, -1, 1, 0},
                             {-4, -1, 1, -1, 1, 0},
                             {-10, 3, 0, -1, 0, 1},
                             {-2, 0, 0, -5, 6, 0}}},
    [MARVIN_CODEC_P_SV_Y1D] = {"sv-y-1d", 0, 0, REF_X1, 3, CLS_ACT1D, {6, 10, 18}, 3, T_Y1D_ROW,
                            T_Y1D_DX, {{0, -2, 2}, {-2, -5, 3}, {-15, 5, 0}, {-4, 1, 0}}},
    [MARVIN_CODEC_P_SV_C_PAL] = {"sv-c-pal", 0, 0, REF_128, 4, CLS_NONE, {0, 0, 0}, 4, T_C_ROW,
                              T_C_DX, {{-6, -3, 13, 4}}},
    [MARVIN_CODEC_P_SV_C_NTSC] = {"sv-c-ntsc", 0, 0, REF_128, 4, CLS_NONE, {0, 0, 0}, 4, T_C_ROW,
                               T_C_DX, {{5, -9, 9, 6}}},
    [MARVIN_CODEC_P_CVBS_2D] = {"cvbs-2d", 0, 1, REF_X1, 5, CLS_ACT2D, {8, 13, 24}, 14, T_CV2D_ROW,
                             T_CV2D_DX,
                             {{-10, 18, -19, 6, 8, -3, -1, -1, 0, -2, 2, -1, 2, -1},
                              {-15, 21, -25, 11, 4, -1, -2, -1, 1, -3, 3, -1, 4, -2},
                              {-27, 24, -29, 21, -3, 1, -2, -1, 1, -6, 4, -1, 6, -3},
                              {-31, 44, -53, 32, -12, 9, -5, 2, -5, -2, -1, 5, 3, 0}}},
    /* least-squares fit on comp-locked (0.2, 0.8) and comp-freerun (0.6): docs/reference/codec.md#prediction */
    [MARVIN_CODEC_P_CVBS_1D] = {"cvbs-1d", 0, 0, REF_X1, 5, CLS_ACT1D, {6, 10, 18}, 7, T_CV1D_ROW,
                             T_CV1D_DX,
                             {{-10, 19, -13, 2, 4, -3, 1},
                              {-14, 19, -17, 5, 5, -4, 1},
                              {-29, 22, -24, 16, 4, -6, 1},
                              {-18, 16, -31, 10, 16, -13, 2}}},
    /* BT.656 sets: fitted on frames 50-53 of the hardware-decoder AVI (colour bars only!) */
    [MARVIN_CODEC_P_YUY2_Y2D] = {"yuy2-y-2d", 0, 1, REF_X1, 3, CLS_ACT2D, {8, 13, 24}, 6, T_Y2D_ROW,
                              T_Y2D_DX,
                              {{-4, -1, 1, 0, 0, 0},
                               {-5, -1, 1, 0, 0, 0},
                               {-6, 0, 1, 0, -1, 1},
                               {-2, -2, 1, -4, 6, 0}}},
    [MARVIN_CODEC_P_YUY2_Y1D] = {"yuy2-y-1d", 0, 0, REF_X1, 3, CLS_ACT1D, {6, 10, 18}, 3, T_Y1D_ROW,
                              T_Y1D_DX, {{-6, -4, 4}, {-5, -3, 3}, {-5, -3, 3}, {-3, -2, 2}}},
    [MARVIN_CODEC_P_YUY2_C2D] = {"yuy2-c-2d", 0, 1, REF_X1, 3, CLS_ACT2D, {8, 13, 24}, 6, T_Y2D_ROW,
                              T_Y2D_DX,
                              {{1, -4, 1, -3, 3, 0},
                               {0, -4, 2, -3, 3, 1},
                               {0, -5, 2, -3, 3, 1},
                               {0, -4, 1, -3, 2, 1}}},
    [MARVIN_CODEC_P_YUY2_C1D] = {"yuy2-c-1d", 0, 0, REF_X1, 3, CLS_ACT1D, {6, 10, 18}, 3, T_Y1D_ROW,
                              T_Y1D_DX, {{1, -6, 2}, {-1, -8, 3}, {0, -5, 1}, {0, 0, -2}}},
};

int marvin_codec_pred_is_2d(unsigned pred)
{
    return pred < MARVIN_CODEC_P_COUNT ? g_sets[pred].is2d : -1;
}

const char *marvin_codec_pred_name(unsigned pred)
{
    return pred < MARVIN_CODEC_P_COUNT ? g_sets[pred].name : "?";
}

const char *marvin_codec_strerror(int err)
{
    switch (err) {
    case MARVIN_CODEC_OK: return "ok";
    case MARVIN_CODEC_EINVAL: return "invalid argument or configuration";
    case MARVIN_CODEC_EHDR: return "bad header";
    case MARVIN_CODEC_ENOREF: return "2-D line without its previous line";
    case MARVIN_CODEC_ECORRUPT: return "corrupt bitstream";
    case MARVIN_CODEC_ETRUNC: return "truncated bitstream";
    case MARVIN_CODEC_ENOSPC: return "output buffer too small";
    default: return "unknown error";
    }
}

size_t marvin_codec_bound(unsigned n, unsigned block_code)
{
    if (block_code >= MARVIN_CODEC_BLOCK_RAWLINE)
        return MARVIN_CODEC_HDR_BYTES + (size_t)n;
    unsigned b = 16u << block_code;
    size_t blocks = (n + b - 1) / b;
    return MARVIN_CODEC_HDR_BYTES + ((size_t)8 * n + blocks + 7) / 8;
}

/* ---- the model: prediction, classes, contexts, adaptive state (spec sections 3, 4) ---- */

#if defined(__GNUC__) || defined(__clang__)
#define PC_INLINE static inline __attribute__((always_inline))
#else
#define PC_INLINE static inline
#endif

#define PAD_L 8 /* current line: 8 virtual samples before sample 0 */
#define PAD_P 4 /* previous line: 4 replicated samples on each side */

typedef struct {
    const pc_set *s;
    unsigned flags;
    const uint8_t *cur;  /* cur[i] = sample i, cur[-1..-8] = edge value */
    const uint8_t *prev; /* prev[-4..n+3], clamped replicas; NULL for 1-D */
    uint32_t A[4];
    uint32_t R;
    uint32_t Em, El;
} model;

typedef struct {
    int p;         /* final prediction */
    int pm, pl;    /* SWITCH candidates */
    unsigned cls, ctx, k, use_med;
} mpred;

static inline int iabs_(int v) { return v < 0 ? -v : v; }
static inline int clip8(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }
/* arithmetic shift right = floor(v / 2^s), defined for negative v too */
static inline int32_t asr(int32_t v, unsigned s) { return v >= 0 ? (v >> s) : ~((~v) >> s); }

static void model_init(model *m, const pc_set *s, unsigned flags)
{
    m->s = s;
    m->flags = flags;
    for (int c = 0; c < 4; c++)
        m->A[c] = A_INIT;
    m->R = R_INIT;
    m->Em = m->El = E_INIT;
}

PC_INLINE unsigned classify(const pc_set *s, const uint8_t *cur, const uint8_t *prev,
                                unsigned i)
{
    int a;
    if (s->cls == CLS_ACT2D) {
        a = iabs_(cur[(int)i - 1] - cur[(int)i - 2]) + iabs_(cur[(int)i - 2] - cur[(int)i - 3]) +
            iabs_(prev[i] - prev[i + 1]) + iabs_(prev[i] - prev[(int)i - 1]);
    } else if (s->cls == CLS_ACT1D) {
        a = iabs_(cur[(int)i - 1] - cur[(int)i - 2]) + iabs_(cur[(int)i - 2] - cur[(int)i - 3]) +
            iabs_(cur[(int)i - 3] - cur[(int)i - 4]);
    } else {
        return 0;
    }
    return a < s->thr[0] ? 0u : a < s->thr[1] ? 1u : a < s->thr[2] ? 2u : 3u;
}

PC_INLINE int med3(int a, int b, int c)
{
    int mx = a > b ? a : b, mn = a < b ? a : b;
    return c >= mx ? mn : (c <= mn ? mx : a + b - c);
}

PC_INLINE int ls_pred(const pc_set *s, const uint8_t *cur, const uint8_t *prev, unsigned i,
                          unsigned cls)
{
    int ref = s->ref == REF_128 ? 128 : cur[(int)i - 1];
    int32_t acc = 0;
    const int8_t *w = s->w[cls];
    for (unsigned t = 0; t < s->ntaps; t++) {
        int v = s->row[t] ? prev[(int)i + s->dx[t]] : cur[(int)i + s->dx[t]];
        acc += (int32_t)w[t] * (v - ref);
    }
    return ref + (int)asr(acc + (1 << (s->sh - 1)), s->sh);
}

PC_INLINE unsigned rice_k(uint32_t A)
{
    /* mean = A >> 7; k = 0 while (2 << k) <= mean, up to 7. Equivalently
     * k = clamp(msb(A) - 7, 0, 7), msb = index of the highest set bit (A >= 1 always) */
#if defined(__GNUC__) || defined(__clang__)
    if (A < 256)
        return 0;
    unsigned k = 31u - (unsigned)__builtin_clz(A) - 7u;
    return k < 7 ? k : 7;
#else
    unsigned m = A >> 7, k = 0;
    while (k < 7 && (2u << k) <= m)
        k++;
    return k;
#endif
}

/* s == m->s; passed separately so that the decoder's per-predictor copies fold the table */
PC_INLINE void model_predict(const pc_set *s, const model *m, unsigned i, mpred *o)
{
    const uint8_t *cur = m->cur, *prev = m->prev;
    unsigned cls = classify(s, cur, prev, i);
    int p;
    o->use_med = 0;
    o->pm = o->pl = 0; /* only MARVIN_CODEC_F_SWITCH sets and reads them */
    if (s->kind == 1) {
        p = cur[(int)i - 1];
    } else if (s->kind == 2) {
        p = med3(cur[(int)i - 1], prev[i], prev[(int)i - 1]);
    } else {
        int pl = ls_pred(s, cur, prev, i, cls);
        if (m->flags & MARVIN_CODEC_F_SWITCH) {
            int pm = med3(cur[(int)i - 1], prev[i], prev[(int)i - 1]);
            o->pm = pm;
            o->pl = clip8(pl);
            if (m->El <= m->Em) {
                p = pl;
            } else {
                p = pm;
                o->use_med = 1;
            }
        } else {
            p = pl;
        }
    }
    unsigned ctx = (m->flags & MARVIN_CODEC_F_KCLASS) ? cls : 0;
    o->p = clip8(p);
    o->cls = cls;
    o->ctx = ctx;
    o->k = rice_k(m->A[ctx]);
}

/* x = the sample just coded / decoded, e = wrap8(x - p), z = zigzag(e) */
PC_INLINE void model_update(model *m, const mpred *o, int x, unsigned z)
{
    unsigned c = o->ctx;
    m->A[c] += (z << 4) - (m->A[c] >> 3);
    m->R += (z << 4) - (m->R >> 3);
    if (m->flags & MARVIN_CODEC_F_SWITCH) {
        m->Em += (unsigned)iabs_(x - o->pm) - (m->Em >> 3);
        m->El += (unsigned)iabs_(x - o->pl) - (m->El >> 3);
    }
}

static inline unsigned run_group(const model *m)
{
    return m->R < RUN_T4 ? 4u : (m->R < RUN_T2 ? 2u : 1u);
}

static inline int wrap8(int v) { return ((v + 128) & 255) - 128; }
static inline unsigned zz(int e) { return e >= 0 ? (unsigned)(2 * e) : (unsigned)(-2 * e - 1); }
static inline int unzz(unsigned z) { return (z & 1) ? -(int)((z + 1) >> 1) : (int)(z >> 1); }

static inline unsigned rice_len(unsigned z, unsigned k)
{
    unsigned q = z >> k;
    return q < CAP ? q + 1 + k : CAP + 8;
}

/* ---- bit writer / reader (MSB first) ---- */

typedef struct {
    uint8_t *p;
    size_t cap, pos; /* pos in bytes of the next whole byte */
    uint32_t acc;
    unsigned nacc;
    int over;
} bitw;

static inline void bw_put(bitw *w, uint32_t v, unsigned n) /* n <= 24 */
{
    w->acc = (w->acc << n) | (v & ((1u << n) - 1u));
    w->nacc += n;
    while (w->nacc >= 8) {
        w->nacc -= 8;
        if (w->pos < w->cap)
            w->p[w->pos] = (uint8_t)(w->acc >> w->nacc);
        else
            w->over = 1;
        w->pos++;
    }
}

static inline void bw_flush(bitw *w)
{
    if (w->nacc)
        bw_put(w, 0, 8 - w->nacc);
}

static inline void bw_rice(bitw *w, unsigned z, unsigned k)
{
    unsigned q = z >> k;
    if (q < CAP) {
        bw_put(w, 1, q + 1); /* q zeros then a one */
        if (k)
            bw_put(w, z, k);
    } else {
        bw_put(w, 0, CAP);
        bw_put(w, z, 8);
    }
}

typedef struct {
    const uint8_t *p;
    size_t len, pos;
    uint64_t acc; /* left-aligned */
    unsigned nacc;
    int over;
} bitr;

static inline void br_fill(bitr *r)
{
    if (r->pos + 8 <= r->len) {
        /* 8 bytes at once (big-endian): the bytes that do not fit whole are added again, the same
         * bits at the same place, by the next fill; pos * 8 - nacc stays the bits consumed */
        const uint8_t *q = r->p + r->pos;
        uint64_t v = (uint64_t)q[0] << 56 | (uint64_t)q[1] << 48 | (uint64_t)q[2] << 40 | (uint64_t)q[3] << 32 |
                     (uint64_t)q[4] << 24 | (uint64_t)q[5] << 16 | (uint64_t)q[6] << 8 | (uint64_t)q[7];
        r->acc |= v >> r->nacc;
        r->pos += (63 - r->nacc) >> 3;
        r->nacc |= 56;
        return;
    }
    while (r->nacc <= 56) {
        uint64_t b = 0;
        if (r->pos < r->len)
            b = r->p[r->pos];
        else
            r->over = 1; /* zeros past the end; br_ok() checks the bits actually used */
        r->pos++;
        r->acc |= b << (56 - r->nacc);
        r->nacc += 8;
    }
}

static inline uint32_t br_get(bitr *r, unsigned n) /* 1 <= n <= 24 */
{
    if (r->nacc < n)
        br_fill(r);
    uint32_t v = (uint32_t)(r->acc >> (64 - n));
    r->acc <<= n;
    r->nacc -= n;
    return v;
}

static inline unsigned clz64(uint64_t v) /* v != 0 */
{
#if defined(__GNUC__) || defined(__clang__)
    return (unsigned)__builtin_clzll(v);
#else
    unsigned n = 0;
    while (!(v & (1ull << 63))) {
        v <<= 1;
        n++;
    }
    return n;
#endif
}

/* Rice decode; returns z, or > 255 for an impossible code */
PC_INLINE unsigned br_rice(bitr *r, unsigned k)
{
    if (r->nacc < 32)
        br_fill(r);
    /* count leading zeros, up to CAP */
    unsigned q;
    if (r->acc == 0) {
        q = CAP;
    } else {
        q = clz64(r->acc);
        if (q > CAP)
            q = CAP;
    }
    if (q >= CAP) {
        r->acc <<= CAP;
        r->nacc -= CAP;
        return br_get(r, 8);
    }
    r->acc <<= q + 1;
    r->nacc -= q + 1;
    unsigned z = q << k;
    if (k)
        z |= br_get(r, k);
    return z;
}

/* ---- header ---- */

int marvin_codec_peek(const uint8_t *in, size_t len, marvin_codec_hdr *h)
{
    if (!in || !h)
        return MARVIN_CODEC_EINVAL;
    if (len < MARVIN_CODEC_HDR_BYTES)
        return MARVIN_CODEC_ETRUNC;
    unsigned v = in[0] >> 4, pred = in[0] & 15u, flags = in[1] & 0x1fu, bc = in[1] >> 5;
    unsigned w = (unsigned)in[2] | ((unsigned)in[3] << 8);
    h->version = v;
    h->pred = pred;
    h->flags = flags;
    h->block_code = bc;
    h->n = w & 0x0fffu;
    h->near_ = (w >> 12) & 3u;
    if ((w >> 14) != 0)
        return MARVIN_CODEC_EHDR;
    return marvin_codec_check_hdr(h);
}

int marvin_codec_check_hdr(const marvin_codec_hdr *h)
{
    if (!h)
        return MARVIN_CODEC_EINVAL;
    unsigned pred = h->pred, flags = h->flags, bc = h->block_code;
    if (h->version != MARVIN_CODEC_VERSION || h->near_ != 0 || h->n == 0 || h->n > MARVIN_CODEC_MAX_N ||
        flags > 0x1fu || bc > MARVIN_CODEC_BLOCK_RAWLINE || pred > 15u || (flags & MARVIN_CODEC_F_RESERVED3))
        return MARVIN_CODEC_EHDR;
    if (bc == MARVIN_CODEC_BLOCK_RAWLINE)
        return MARVIN_CODEC_OK; /* pred / flags are informative only */
    if (pred >= MARVIN_CODEC_P_COUNT)
        return MARVIN_CODEC_EHDR;
    if (((flags & MARVIN_CODEC_F_REF) != 0) != (g_sets[pred].is2d != 0))
        return MARVIN_CODEC_EHDR;
    if ((flags & MARVIN_CODEC_F_SWITCH) && !(g_sets[pred].kind == 0 && g_sets[pred].is2d))
        return MARVIN_CODEC_EHDR;
    return MARVIN_CODEC_OK;
}

static unsigned cfg_flags(const marvin_codec_cfg *cfg)
{
    unsigned f = cfg->flags & (MARVIN_CODEC_F_KCLASS | MARVIN_CODEC_F_RUN | MARVIN_CODEC_F_SWITCH);
    if (g_sets[cfg->pred].is2d)
        f |= MARVIN_CODEC_F_REF;
    return f;
}

static void put_hdr(uint8_t *o, unsigned pred, unsigned flags, unsigned bc, unsigned n)
{
    o[0] = (uint8_t)((MARVIN_CODEC_VERSION << 4) | (pred & 15u));
    o[1] = (uint8_t)((bc << 5) | (flags & 0x1fu));
    o[2] = (uint8_t)(n & 0xffu);
    o[3] = (uint8_t)((n >> 8) & 0x0fu);
}

/* padded line buffers */
typedef struct {
    uint8_t cur[PAD_L + MARVIN_CODEC_MAX_N];
    uint8_t prev[PAD_P + MARVIN_CODEC_MAX_N + PAD_P];
} linebufs;

static void setup_prev(linebufs *b, const uint8_t *prev, unsigned n)
{
    memcpy(b->prev + PAD_P, prev, n);
    for (int j = 0; j < PAD_P; j++) {
        b->prev[j] = prev[0];
        b->prev[PAD_P + n + (unsigned)j] = prev[n - 1];
    }
}

/* ---- encoder ---- */

/* hb = header bytes: MARVIN_CODEC_HDR_BYTES (lane-line with its header) or 0 (body only) */
static int encode_impl(const marvin_codec_cfg *cfg, const uint8_t *x, unsigned n, const uint8_t *prev,
                       uint8_t *out, size_t out_cap, size_t *out_len, marvin_codec_trace_fn fn,
                       void *user, unsigned hb)
{
    if (!cfg || !x || !out || !out_len || n == 0 || n > MARVIN_CODEC_MAX_N)
        return MARVIN_CODEC_EINVAL;
    if (cfg->block_code > MARVIN_CODEC_BLOCK_RAWLINE)
        return MARVIN_CODEC_EINVAL;
    *out_len = 0;
    if (cfg->block_code == MARVIN_CODEC_BLOCK_RAWLINE) {
        if (out_cap < hb + (size_t)n)
            return MARVIN_CODEC_ENOSPC;
        unsigned pred = cfg->pred < MARVIN_CODEC_P_COUNT ? cfg->pred : 0;
        if (hb)
            put_hdr(out, pred, 0, MARVIN_CODEC_BLOCK_RAWLINE, n);
        memcpy(out + hb, x, n);
        *out_len = hb + (size_t)n;
        return MARVIN_CODEC_OK;
    }
    if (cfg->pred >= MARVIN_CODEC_P_COUNT)
        return MARVIN_CODEC_EINVAL;
    const pc_set *s = &g_sets[cfg->pred];
    unsigned flags = cfg_flags(cfg);
    if ((flags & MARVIN_CODEC_F_SWITCH) && !(s->kind == 0 && s->is2d))
        return MARVIN_CODEC_EINVAL;
    if (s->is2d && !prev)
        return MARVIN_CODEC_ENOREF;

    linebufs b; /* about 20 KB of stack in all */
    uint8_t zs[MARVIN_CODEC_MAX_N], ks[MARVIN_CODEC_MAX_N], gs[MARVIN_CODEC_MAX_N];
    marvin_codec_trace *tr = NULL;
    if (fn) {
        tr = (marvin_codec_trace *)calloc(n, sizeof *tr); /* the trace path only */
        if (!tr)
            return MARVIN_CODEC_EINVAL;
    }

    model m;
    model_init(&m, s, flags);
    memcpy(b.cur + PAD_L, x, n);
    memset(b.cur, s->is2d ? prev[0] : 128, PAD_L);
    m.cur = b.cur + PAD_L;
    if (s->is2d) {
        setup_prev(&b, prev, n);
        m.prev = b.prev + PAD_P;
    } else {
        m.prev = NULL;
    }

    /* pass 1: the model over the whole line (its state depends on the samples only) */
    for (unsigned i = 0; i < n; i++) {
        mpred o;
        model_predict(s, &m, i, &o);
        int e = wrap8((int)x[i] - o.p);
        unsigned z = zz(e);
        zs[i] = (uint8_t)z;
        ks[i] = (uint8_t)o.k;
        gs[i] = (uint8_t)run_group(&m);
        if (fn) {
            marvin_codec_trace *t = &tr[i];
            t->i = i;
            t->x = x[i];
            t->p = o.p;
            t->cls = o.cls;
            t->ctx = o.ctx;
            t->k = o.k;
            t->z = z;
            t->A = m.A[o.ctx];
            t->R = m.R;
            t->use_med = o.use_med;
        }
        model_update(&m, &o, x[i], z);
    }

    /* pass 2: per block, coded or raw; groups never cross a block */
    bitw w = {out, out_cap, hb, 0, 0, 0};
    unsigned B = 16u << cfg->block_code;
    int run = (flags & MARVIN_CODEC_F_RUN) != 0;
    for (unsigned b0 = 0; b0 < n; b0 += B) {
        unsigned b1 = b0 + B < n ? b0 + B : n;
        unsigned long cost = 0;
        for (unsigned i = b0; i < b1;) {
            unsigned g = run ? gs[i] : 1;
            if (g > b1 - i)
                g = b1 - i;
            if (g > 1) {
                unsigned any = 0;
                unsigned long c = 0;
                for (unsigned j = i; j < i + g; j++) {
                    any |= zs[j];
                    c += rice_len(zs[j], ks[j]);
                }
                cost += 1 + (any ? c : 0);
            } else {
                cost += rice_len(zs[i], ks[i]);
            }
            if (fn) {
                tr[i].group = g;
                for (unsigned j = i + 1; j < i + g; j++)
                    tr[j].group = 0;
            }
            i += g;
        }
        int raw = (cfg->flags & MARVIN_CODEC_ENC_FORCE_RAW) || cost > 8ul * (b1 - b0);
        bw_put(&w, (uint32_t)raw, 1);
        if (raw) {
            for (unsigned i = b0; i < b1; i++)
                bw_put(&w, x[i], 8);
        } else {
            for (unsigned i = b0; i < b1;) {
                unsigned g = run ? gs[i] : 1;
                if (g > b1 - i)
                    g = b1 - i;
                if (g > 1) {
                    unsigned any = 0;
                    for (unsigned j = i; j < i + g; j++)
                        any |= zs[j];
                    bw_put(&w, any ? 1u : 0u, 1);
                    if (any)
                        for (unsigned j = i; j < i + g; j++)
                            bw_rice(&w, zs[j], ks[j]);
                } else {
                    bw_rice(&w, zs[i], ks[i]);
                }
                i += g;
            }
        }
        if (fn)
            for (unsigned i = b0; i < b1; i++)
                tr[i].block_raw = raw;
    }
    bw_flush(&w);
    if (fn) {
        if (!w.over)
            for (unsigned i = 0; i < n; i++)
                fn(user, &tr[i]);
        free(tr);
    }
    if (w.over || out_cap < hb)
        return MARVIN_CODEC_ENOSPC;
    if (hb)
        put_hdr(out, cfg->pred, flags, cfg->block_code, n);
    *out_len = w.pos;
    return MARVIN_CODEC_OK;
}

int marvin_codec_encode_trace(const marvin_codec_cfg *cfg, const uint8_t *x, unsigned n,
                              const uint8_t *prev, uint8_t *out, size_t out_cap, size_t *out_len,
                              marvin_codec_trace_fn fn, void *user)
{
    return encode_impl(cfg, x, n, prev, out, out_cap, out_len, fn, user, MARVIN_CODEC_HDR_BYTES);
}

int marvin_codec_encode(const marvin_codec_cfg *cfg, const uint8_t *x, unsigned n, const uint8_t *prev,
                        uint8_t *out, size_t out_cap, size_t *out_len)
{
    return encode_impl(cfg, x, n, prev, out, out_cap, out_len, NULL, NULL, MARVIN_CODEC_HDR_BYTES);
}

int marvin_codec_encode_body(const marvin_codec_cfg *cfg, const uint8_t *x, unsigned n,
                             const uint8_t *prev, uint8_t *out, size_t out_cap, size_t *out_len,
                             marvin_codec_trace_fn fn, void *user)
{
    return encode_impl(cfg, x, n, prev, out, out_cap, out_len, fn, user, 0);
}

size_t marvin_codec_body_bound(unsigned n, unsigned block_code)
{
    return marvin_codec_bound(n, block_code) - MARVIN_CODEC_HDR_BYTES;
}

/* ---- decoder ---- */

PC_INLINE int br_ok(const bitr *r) /* consumed bits still inside the input */
{
    return r->pos * 8 - r->nacc <= r->len * 8;
}

PC_INLINE int dec_one(const pc_set *s, model *m, bitr *r, unsigned i, int zero)
{
    mpred o;
    model_predict(s, m, i, &o);
    unsigned z = 0;
    if (!zero) {
        z = br_rice(r, o.k);
        if (z > 255)
            return MARVIN_CODEC_ECORRUPT;
    }
    int x = (o.p + unzz(z)) & 255;
    ((uint8_t *)m->cur)[i] = (uint8_t)x;
    model_update(m, &o, x, z);
    return MARVIN_CODEC_OK;
}

/* the block loop; *done = samples whose bits all lie inside the input */
PC_INLINE int dec_line(const pc_set *s, model *m, bitr *r, unsigned n, unsigned bsz, int run,
                       unsigned *done)
{
    int rc = MARVIN_CODEC_OK;
    for (unsigned b0 = 0; b0 < n && rc == MARVIN_CODEC_OK; b0 += bsz) {
        unsigned b1 = b0 + bsz < n ? b0 + bsz : n;
        unsigned raw = br_get(r, 1);
        for (unsigned i = b0; i < b1 && rc == MARVIN_CODEC_OK;) {
            if (raw) {
                mpred o;
                model_predict(s, m, i, &o);
                int x = (int)br_get(r, 8);
                ((uint8_t *)m->cur)[i] = (uint8_t)x;
                model_update(m, &o, x, zz(wrap8(x - o.p)));
                i++;
            } else {
                unsigned g = run ? run_group(m) : 1u;
                if (g > b1 - i)
                    g = b1 - i;
                int zero = 0;
                if (g > 1)
                    zero = br_get(r, 1) == 0;
                for (unsigned j = 0; j < g && rc == MARVIN_CODEC_OK; j++)
                    rc = dec_one(s, m, r, i + j, zero);
                if (rc != MARVIN_CODEC_OK)
                    break;
                i += g;
            }
            if (!br_ok(r))
                return MARVIN_CODEC_ETRUNC;
            *done = i;
        }
    }
    return rc;
}

/* one block [b0, b1) of a lane (the interleaved decoder); as dec_line's loop body. Inlined into
 * one copy per predictor (dec_block_p), so the predictor's table is constant-folded as in dec_line */
PC_INLINE int dec_block(const pc_set *s, model *m, bitr *r, unsigned b0, unsigned b1, int run,
                     unsigned *done)
{
    int rc = MARVIN_CODEC_OK;
    unsigned raw = br_get(r, 1);
    for (unsigned i = b0; i < b1 && rc == MARVIN_CODEC_OK;) {
        if (raw) {
            mpred o;
            model_predict(s, m, i, &o);
            int x = (int)br_get(r, 8);
            ((uint8_t *)m->cur)[i] = (uint8_t)x;
            model_update(m, &o, x, zz(wrap8(x - o.p)));
            i++;
        } else {
            unsigned g = run ? run_group(m) : 1u;
            if (g > b1 - i)
                g = b1 - i;
            int zero = 0;
            if (g > 1)
                zero = br_get(r, 1) == 0;
            for (unsigned j = 0; j < g && rc == MARVIN_CODEC_OK; j++)
                rc = dec_one(s, m, r, i + j, zero);
            if (rc != MARVIN_CODEC_OK)
                break;
            i += g;
        }
        if (!br_ok(r))
            return MARVIN_CODEC_ETRUNC;
        *done = i;
    }
    return rc;
}

#define DEC_BLOCK_CASE(P)                                                                    \
    case P: return dec_block(&g_sets[P], m, r, b0, b1, 0, done);

static int dec_block_p(unsigned pred, model *m, bitr *r, unsigned b0, unsigned b1, unsigned *done)
{
    switch (pred) {
        DEC_BLOCK_CASE(0) DEC_BLOCK_CASE(1) DEC_BLOCK_CASE(2) DEC_BLOCK_CASE(3) DEC_BLOCK_CASE(4)
        DEC_BLOCK_CASE(5) DEC_BLOCK_CASE(6) DEC_BLOCK_CASE(7) DEC_BLOCK_CASE(8) DEC_BLOCK_CASE(9)
        DEC_BLOCK_CASE(10) DEC_BLOCK_CASE(11)
    default: return MARVIN_CODEC_EHDR;
    }
}

/* one copy of the line decoder per predictor, with its table constant-folded */
#define DEC_CASE(P)                                                                          \
    case P: rc = dec_line(&g_sets[P], &m, &r, n, bsz, run, &done); break;

/* the bitstream after the header (in, len: the body only); h checked */
static int decode_impl(const marvin_codec_hdr *hp, const uint8_t *in, size_t len, const uint8_t *prev,
                       unsigned prev_n, uint8_t *out, unsigned out_cap, unsigned *n_out,
                       size_t *consumed)
{
    marvin_codec_hdr h = *hp;
    int rc;
    unsigned n = h.n;
    if (out_cap < n)
        return MARVIN_CODEC_ENOSPC;

    if (h.block_code == MARVIN_CODEC_BLOCK_RAWLINE) {
        size_t avail = len;
        unsigned k = avail < n ? (unsigned)avail : n;
        memcpy(out, in, k);
        *n_out = k;
        *consumed = k;
        if (k < n) {
            memset(out + k, 0x80, n - k);
            return MARVIN_CODEC_ETRUNC;
        }
        return MARVIN_CODEC_OK;
    }

    const pc_set *s = &g_sets[h.pred];
    if (s->is2d && (!prev || prev_n != n)) {
        memset(out, 0x80, n);
        return MARVIN_CODEC_ENOREF;
    }

    linebufs b;
    model m;
    model_init(&m, s, h.flags);
    memset(b.cur, s->is2d ? prev[0] : 128, PAD_L);
    m.cur = b.cur + PAD_L;
    if (s->is2d) {
        setup_prev(&b, prev, n);
        m.prev = b.prev + PAD_P;
    } else {
        m.prev = NULL;
    }

    bitr r = {in, len, 0, 0, 0, 0};
    unsigned bsz = 16u << h.block_code;
    int run = (h.flags & MARVIN_CODEC_F_RUN) != 0;
    unsigned done = 0;
    switch (h.pred) {
        DEC_CASE(0) DEC_CASE(1) DEC_CASE(2) DEC_CASE(3) DEC_CASE(4) DEC_CASE(5)
        DEC_CASE(6) DEC_CASE(7) DEC_CASE(8) DEC_CASE(9) DEC_CASE(10) DEC_CASE(11)
    default: rc = MARVIN_CODEC_EHDR; break;
    }
    memcpy(out, b.cur + PAD_L, done);
    if (done < n)
        memset(out + done, 0x80, n - done);
    *n_out = done;
    size_t used = (r.pos * 8 - r.nacc + 7) / 8;
    *consumed = used > len ? len : used;
    return rc;
}

int marvin_codec_decode(const uint8_t *in, size_t len, const uint8_t *prev, unsigned prev_n,
                        uint8_t *out, unsigned out_cap, unsigned *n_out, size_t *consumed)
{
    unsigned dummy_n;
    size_t dummy_c;
    if (!n_out)
        n_out = &dummy_n;
    if (!consumed)
        consumed = &dummy_c;
    *n_out = 0;
    *consumed = 0;
    if (!in || !out)
        return MARVIN_CODEC_EINVAL;
    marvin_codec_hdr h;
    int rc = marvin_codec_peek(in, len, &h);
    if (rc != MARVIN_CODEC_OK)
        return rc;
    rc = decode_impl(&h, in + MARVIN_CODEC_HDR_BYTES, len - MARVIN_CODEC_HDR_BYTES, prev, prev_n, out,
                     out_cap, n_out, consumed);
    if (rc != MARVIN_CODEC_ENOSPC && rc != MARVIN_CODEC_ENOREF)
        *consumed += MARVIN_CODEC_HDR_BYTES;
    return rc;
}

int marvin_codec_decode_body(const marvin_codec_hdr *h, const uint8_t *in, size_t len,
                             const uint8_t *prev, unsigned prev_n, uint8_t *out, unsigned out_cap,
                             unsigned *n_out, size_t *consumed)
{
    unsigned dummy_n;
    size_t dummy_c;
    if (!n_out)
        n_out = &dummy_n;
    if (!consumed)
        consumed = &dummy_c;
    *n_out = 0;
    *consumed = 0;
    if (!h || (!in && len) || !out)
        return MARVIN_CODEC_EINVAL;
    int rc = marvin_codec_check_hdr(h);
    if (rc != MARVIN_CODEC_OK)
        return rc;
    static const uint8_t none[1];
    return decode_impl(h, in ? in : none, len, prev, prev_n, out, out_cap, n_out, consumed);
}

/* ---- block-interleaved lanes (spec section 10) ---- */

/* copies nbits bits from src at bit position sp into dst at bit position dp (MSB first) */
static void bitcopy(uint8_t *dst, size_t dp, const uint8_t *src, size_t sp, size_t nbits)
{
    for (size_t i = 0; i < nbits; i++, dp++, sp++) {
        unsigned b = (src[sp >> 3] >> (7 - (sp & 7))) & 1u;
        if (b)
            dst[dp >> 3] |= (uint8_t)(0x80u >> (dp & 7));
        else
            dst[dp >> 3] &= (uint8_t)~(0x80u >> (dp & 7));
    }
}

typedef struct {
    size_t *pos; /* bit position after each block */
    unsigned bsz;
    size_t bits;
    unsigned j;
} ilv_trace;

static void ilv_cb(void *user, const marvin_codec_trace *t)
{
    ilv_trace *it = user;
    if (t->i % it->bsz == 0) {
        if (t->i)
            it->pos[it->j++] = it->bits;
        it->bits += 1; /* block flag */
    }
    if (t->block_raw) {
        it->bits += 8;
    } else if (t->group != 0) {
        /* RUN groups are not supported in the interleaved form (the FPGA has no RUN) */
        unsigned q = t->z >> t->k;
        it->bits += q < CAP ? q + 1 + t->k : CAP + 8;
    }
}

size_t marvin_codec_ilv_bound(unsigned nlanes, unsigned n, unsigned block_code)
{
    if (block_code >= MARVIN_CODEC_BLOCK_RAWLINE || nlanes == 0)
        return 0;
    unsigned b = 16u << block_code;
    size_t blocks = (n + b - 1) / b;
    return ((size_t)nlanes * (8 * (size_t)n + blocks) + 7) / 8;
}

int marvin_codec_encode_ilv(const marvin_codec_cfg *cfg, unsigned nlanes, const uint8_t *const *x, unsigned n,
                            const uint8_t *const *prev, uint8_t *out, size_t out_cap, size_t *out_len)
{
    if (!cfg || !x || !out || !out_len || nlanes == 0 || nlanes > MARVIN_CODEC_ILV_MAX || n == 0 ||
        n > MARVIN_CODEC_MAX_N)
        return MARVIN_CODEC_EINVAL;
    *out_len = 0;
    unsigned bc = cfg[0].block_code;
    if (bc >= MARVIN_CODEC_BLOCK_RAWLINE)
        return MARVIN_CODEC_EINVAL;
    unsigned bsz = 16u << bc, nb = (n + bsz - 1) / bsz;
    uint8_t body[MARVIN_CODEC_ILV_MAX][MARVIN_CODEC_MAX_N + MARVIN_CODEC_MAX_N / 16 + 8];
    size_t pos[MARVIN_CODEC_ILV_MAX][MARVIN_CODEC_MAX_N / 16 + 2];
    for (unsigned l = 0; l < nlanes; l++) {
        if (cfg[l].block_code != bc || (cfg[l].flags & MARVIN_CODEC_F_RUN))
            return MARVIN_CODEC_EINVAL;
        ilv_trace it = {pos[l], bsz, 0, 0};
        size_t len;
        int rc = encode_impl(&cfg[l], x[l], n, prev ? prev[l] : NULL, body[l], sizeof body[l], &len, ilv_cb,
                             &it, 0);
        if (rc != MARVIN_CODEC_OK)
            return rc;
        pos[l][nb - 1] = it.bits;
    }
    size_t total = 0;
    for (unsigned l = 0; l < nlanes; l++)
        total += pos[l][nb - 1];
    if ((total + 7) / 8 > out_cap)
        return MARVIN_CODEC_ENOSPC;
    memset(out, 0, (total + 7) / 8);
    size_t dp = 0;
    for (unsigned j = 0; j < nb; j++)
        for (unsigned l = 0; l < nlanes; l++) {
            size_t a = j ? pos[l][j - 1] : 0, b = pos[l][j];
            bitcopy(out, dp, body[l], a, b - a);
            dp += b - a;
        }
    *out_len = (total + 7) / 8;
    return MARVIN_CODEC_OK;
}

int marvin_codec_decode_ilv(const marvin_codec_hdr *h, unsigned nlanes, const uint8_t *in, size_t len,
                            const uint8_t *const *prev, const unsigned *prev_n, uint8_t *const *out,
                            unsigned out_cap, unsigned *n_done, size_t *consumed)
{
    size_t dummy_c;
    if (!consumed)
        consumed = &dummy_c;
    *consumed = 0;
    if (!h || (!in && len) || !out || nlanes == 0 || nlanes > MARVIN_CODEC_ILV_MAX)
        return MARVIN_CODEC_EINVAL;
    unsigned n = h[0].n, bc = h[0].block_code;
    for (unsigned l = 0; l < nlanes; l++) {
        if (n_done)
            n_done[l] = 0;
        int rc = marvin_codec_check_hdr(&h[l]);
        if (rc != MARVIN_CODEC_OK)
            return rc;
        if (h[l].n != n || h[l].block_code != bc || bc == MARVIN_CODEC_BLOCK_RAWLINE || (h[l].flags & MARVIN_CODEC_F_RUN))
            return MARVIN_CODEC_EHDR;
        if (!out[l] || out_cap < n)
            return MARVIN_CODEC_ENOSPC;
    }
    static const uint8_t none[1];
    linebufs b[MARVIN_CODEC_ILV_MAX];
    model m[MARVIN_CODEC_ILV_MAX];
    unsigned done[MARVIN_CODEC_ILV_MAX] = {0};
    int rc = MARVIN_CODEC_OK;
    for (unsigned l = 0; l < nlanes; l++) {
        const pc_set *s = &g_sets[h[l].pred];
        const uint8_t *pv = prev ? prev[l] : NULL;
        if (s->is2d && (!pv || !prev_n || prev_n[l] != n)) {
            rc = MARVIN_CODEC_ENOREF; /* the other lanes are still decoded: their blocks are skipped through */
        }
        model_init(&m[l], s, h[l].flags);
        memset(b[l].cur, s->is2d ? (pv && prev_n && prev_n[l] == n ? pv[0] : 128) : 128, PAD_L);
        m[l].cur = b[l].cur + PAD_L;
        if (s->is2d) {
            if (pv && prev_n && prev_n[l] == n)
                setup_prev(&b[l], pv, n);
            else
                memset(b[l].prev, 128, sizeof b[l].prev); /* decodes as garbage, flagged ENOREF */
            m[l].prev = b[l].prev + PAD_P;
        } else {
            m[l].prev = NULL;
        }
    }
    bitr r = {in ? in : none, len, 0, 0, 0, 0};
    unsigned bsz = 16u << bc;
    int brc = MARVIN_CODEC_OK;
    for (unsigned b0 = 0; b0 < n && brc == MARVIN_CODEC_OK; b0 += bsz) {
        unsigned b1 = b0 + bsz < n ? b0 + bsz : n;
        for (unsigned l = 0; l < nlanes && brc == MARVIN_CODEC_OK; l++)
            brc = dec_block_p(h[l].pred, &m[l], &r, b0, b1, &done[l]);
    }
    for (unsigned l = 0; l < nlanes; l++) {
        unsigned d = done[l];
        if (rc == MARVIN_CODEC_ENOREF && g_sets[h[l].pred].is2d)
            d = 0;
        memcpy(out[l], b[l].cur + PAD_L, d);
        if (d < n)
            memset(out[l] + d, 0x80, n - d);
        if (n_done)
            n_done[l] = d;
    }
    size_t used = (r.pos * 8 - r.nacc + 7) / 8;
    *consumed = used > len ? len : used;
    return rc != MARVIN_CODEC_OK ? rc : brc;
}
