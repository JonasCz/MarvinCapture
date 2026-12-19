/* Composite (CVBS) predictor study for the araw line coder (decode/codec; docs/handoff/acap-image.md
 * section 15). Research tool, not part of the main build.
 *
 * Models the coder exactly as araw runs it on a one-lane (decimated composite) stream: records of R
 * samples cut from the stream start, adaptive Rice (codec-reference.md section 4), block 32 with the
 * per-block raw escape, a 4-byte lane-set header per record, 2-D only where the L samples before the
 * record are there and not in the records after every 64th (acap_coder.v's refresh). Prints the
 * exact coded size per predictor candidate (bits and the ratio against 8 bits per sample) and
 * least-squares weights for the fitted candidates. The winners are then checked bit-exact through
 * pin_codec (pin_acap_code_raw) by the unit tests; this tool only ranks.
 *
 *   codec_cvbs [-r R] [-L L] [-c chunks] [-n samples_per_chunk] [-f fit_source] SOURCE...
 *   SOURCE = NAME=PATH:STRIDE:PHASE   STRIDE 1: one sample per byte (araw decimated .u8);
 *                                     STRIDE 2: rawcap pairs, take byte PHASE (composite: both equal)
 *          | NAME=sv:PATH:YODD        synthetic composite from an S-Video rawcap: Y + C - 128
 *   The chunks are spread evenly over the file (each its own stream: records from its start). */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define CAP 12u
#define MAXT 16

typedef struct {
    const char *name;
    int kind;              /* 0 LS (taps), 1 LEFT, 2 MED (line above), 3 MED over (x1, x[i-d1], x[i-d2]) */
    int ref128;            /* LS: reference 128 instead of x1 */
    int sh;
    int ncls;              /* 1 or 4 (ACT1D classes for the weights) */
    int kclass;            /* Rice context per class */
    int nt;
    int off[MAXT];         /* samples back; >= Lmin: previous-line taps a[i - (off - L)] */
    int w[4][MAXT];
    int fit;               /* weights are fitted here */
    int d1, d2, d3;        /* kind 3: med(x[i-d1], x[i-d2], x[i-d3]) on the stream history */
    int is2d;              /* needs history before the record (coded since the last restart) */
    int need;              /* that many samples (0: L) */
} cand;

static unsigned R_ = 432, L_ = 864;

static inline int clip8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
static inline int asr(int v, int s) { return v >= 0 ? (v >> s) : ~((~v) >> s); }
static inline int med3(int a, int b, int c)
{
    int mx = a > b ? a : b, mn = a < b ? a : b;
    return c >= mx ? mn : (c <= mn ? mx : a + b - c);
}
static inline unsigned rice_k(uint32_t A)
{
    if (A < 256)
        return 0;
    unsigned k = 31u - (unsigned)__builtin_clz(A) - 7u;
    return k < 7 ? k : 7;
}
static inline unsigned rice_len(unsigned z, unsigned k)
{
    unsigned q = z >> k;
    return q < CAP ? q + 1 + k : CAP + 8;
}
static inline int iabs_(int v) { return v < 0 ? -v : v; }

/* sample access with the spec's edge rules: s = stream, r0 = record start, i = index in the record */
typedef struct {
    const uint8_t *s;
    size_t r0;
    unsigned n;
    int is2d;
} rec_t;

static inline int cur_at(const rec_t *r, int i, int d)
{
    int j = i - d;
    if (j >= 0)
        return r->s[r->r0 + (size_t)j];
    return r->is2d ? r->s[r->r0 - L_] : 128; /* 2-D: a[0]; 1-D: 128 */
}
static inline int prev_at(const rec_t *r, int j)
{
    if (j < 0)
        j = 0;
    if (j >= (int)r->n)
        j = (int)r->n - 1;
    return r->s[r->r0 - L_ + (size_t)j];
}
static inline int tap(const rec_t *r, int i, int off)
{
    if (off >= (int)L_ - 8)
        return prev_at(r, i - (off - (int)L_));
    return cur_at(r, i, off);
}
/* stream history: inside the record, or before it when the record has its history */
static inline int hist(const rec_t *r, int i, int off)
{
    if (off <= i)
        return r->s[r->r0 + (size_t)(i - off)];
    if (r->is2d)
        return r->s[r->r0 + (size_t)i - (size_t)off];
    return 128;
}
static inline unsigned cls1d(const rec_t *r, int i)
{
    int x1 = cur_at(r, i, 1), x2 = cur_at(r, i, 2), x3 = cur_at(r, i, 3), x4 = cur_at(r, i, 4);
    int a = iabs_(x1 - x2) + iabs_(x2 - x3) + iabs_(x3 - x4);
    return a < 6 ? 0u : a < 10 ? 1u : a < 18 ? 2u : 3u;
}

static int predict(const cand *c, const rec_t *r, int i, unsigned *cls)
{
    *cls = c->ncls == 4 || c->kclass ? cls1d(r, i) : 0;
    int x1 = cur_at(r, i, 1);
    switch (c->kind) {
    case 1: return x1;
    case 2: return med3(x1, prev_at(r, i), prev_at(r, i - 1));
    case 3: return med3(hist(r, i, c->d1), hist(r, i, c->d2), hist(r, i, c->d3));
    case 4: { /* LS on the raw history, ref x1 */
        int acc = 0;
        for (int t = 0; t < c->nt; t++)
            acc += c->w[0][t] * (hist(r, i, c->off[t]) - x1);
        return clip8(x1 + asr(acc + (c->sh ? 1 << (c->sh - 1) : 0), c->sh));
    }
    default: break;
    }
    int ref = c->ref128 ? 128 : x1, acc = 0;
    const int *w = c->w[c->ncls == 4 ? *cls : 0];
    for (int t = 0; t < c->nt; t++)
        acc += w[t] * (tap(r, i, c->off[t]) - ref);
    return clip8(ref + asr(acc + (c->sh ? 1 << (c->sh - 1) : 0), c->sh));
}

/* exact coded bytes of one record (lane-set header 4 + bitstream), block 32 */
static unsigned code_record(const cand *c, const rec_t *r)
{
    uint32_t A[4] = {512, 512, 512, 512};
    unsigned bits = 0, bc = 0, m = 0;
    for (unsigned i = 0; i < r->n; i++) {
        unsigned cl;
        int p = predict(c, r, (int)i, &cl);
        unsigned ctx = c->kclass ? cl : 0;
        int x = r->s[r->r0 + i];
        int e = ((x - p + 128) & 255) - 128;
        unsigned z = e >= 0 ? (unsigned)(2 * e) : (unsigned)(-2 * e - 1);
        bc += rice_len(z, rice_k(A[ctx]));
        A[ctx] += (z << 4) - (A[ctx] >> 3);
        if (++m == 32 || i + 1 == r->n) {
            bits += 1 + (bc > 8 * m ? 8 * m : bc);
            bc = 0;
            m = 0;
        }
    }
    return 4 + (bits + 7) / 8;
}

typedef struct {
    const char *name;
    uint8_t **ch;
    size_t nch, len;
} source;

/* iterate the records of a chunk as the coder cuts them; 2-D where acap_coder allows it */
typedef void (*rec_fn)(void *u, const rec_t *r);
static void for_records(const uint8_t *s, size_t len, unsigned need, rec_fn fn, void *u)
{
    unsigned rcnt = 0, have = 0;
    for (size_t r0 = 0; r0 + R_ <= len; r0 += R_, rcnt++) {
        if (rcnt % 64 == 0)
            have = 0;
        rec_t r = {s, r0, R_, need && have >= need && R_ <= L_};
        fn(u, &r);
        have += R_;
    }
}
static unsigned need_of(const cand *c) { return c->is2d ? (c->need ? (unsigned)c->need : L_) : 0; }

typedef struct {
    const cand *c;
    double bytes, samples;
    unsigned long recs, recs2d;
} evalst;
static void ev_one(void *u, const rec_t *r)
{
    evalst *e = u;
    if (e->c->is2d && !r->is2d) { /* the coder's 1-D fallback for a 2-D predictor: LEFT */
        cand l = {.name = "left", .kind = 1};
        e->bytes += code_record(&l, r);
    } else {
        rec_t q = *r;
        q.is2d = e->c->is2d ? r->is2d : 0;
        e->bytes += code_record(e->c, &q);
    }
    e->samples += r->n;
    e->recs++;
    e->recs2d += r->is2d && e->c->is2d;
}

/* least-squares fit over the records (1-D or 2-D records as the candidate needs) */
typedef struct {
    const cand *c;
    double A[4][MAXT * MAXT], b[4][MAXT];
    unsigned long n[4];
} fitst;
static void fit_one(void *u, const rec_t *r)
{
    fitst *f = u;
    const cand *c = f->c;
    if (c->is2d && !r->is2d)
        return;
    rec_t q = *r;
    q.is2d = c->is2d;
    for (unsigned i = 8; i < r->n; i++) {
        unsigned cl = c->ncls == 4 ? cls1d(&q, (int)i) : 0;
        int x1 = cur_at(&q, (int)i, 1), ref = c->ref128 ? 128 : x1;
        double v[MAXT], y = (double)r->s[r->r0 + i] - ref;
        for (int t = 0; t < c->nt; t++)
            v[t] = (c->kind == 4 ? hist(&q, (int)i, c->off[t]) : tap(&q, (int)i, c->off[t])) - ref;
        for (int a = 0; a < c->nt; a++) {
            f->b[cl][a] += v[a] * y;
            for (int b = 0; b < c->nt; b++)
                f->A[cl][a * c->nt + b] += v[a] * v[b];
        }
        f->n[cl]++;
    }
}
static int solve(double *A, double *b, int n)
{
    for (int i = 0; i < n; i++) {
        int pv = i;
        for (int r = i + 1; r < n; r++)
            if (fabs(A[r * n + i]) > fabs(A[pv * n + i]))
                pv = r;
        if (fabs(A[pv * n + i]) < 1e-12)
            return -1;
        if (pv != i) {
            for (int k = 0; k < n; k++) {
                double t = A[i * n + k];
                A[i * n + k] = A[pv * n + k];
                A[pv * n + k] = t;
            }
            double t = b[i];
            b[i] = b[pv];
            b[pv] = t;
        }
        for (int r = i + 1; r < n; r++) {
            double fct = A[r * n + i] / A[i * n + i];
            for (int k = i; k < n; k++)
                A[r * n + k] -= fct * A[i * n + k];
            b[r] -= fct * b[i];
        }
    }
    for (int i = n - 1; i >= 0; i--) {
        double s = b[i];
        for (int k = i + 1; k < n; k++)
            s -= A[i * n + k] * b[k];
        b[i] = s / A[i * n + i];
    }
    return 0;
}
static void do_fit(cand *c, const source *src)
{
    fitst *f = calloc(1, sizeof *f);
    f->c = c;
    for (size_t k = 0; k < src->nch; k++)
        for_records(src->ch[k], src->len, need_of(c), fit_one, f);
    for (int cl = 0; cl < c->ncls; cl++) {
        for (int t = 0; t < c->nt; t++)
            f->A[cl][t * c->nt + t] += 1e-3;
        double w[MAXT];
        memcpy(w, f->b[cl], sizeof w);
        if (f->n[cl] < 100 || solve(f->A[cl], w, c->nt))
            memset(w, 0, sizeof w);
        for (int t = 0; t < c->nt; t++)
            c->w[cl][t] = (int)lround(w[t] * (1 << c->sh));
    }
    free(f);
}

static void print_cand(const cand *c)
{
    printf("  %-14s", c->name);
    if (c->kind == 0) {
        printf(" ref %s sh %d taps", c->ref128 ? "128" : "x1", c->sh);
        for (int t = 0; t < c->nt; t++)
            printf(" %d", c->off[t]);
        printf(" w");
        for (int cl = 0; cl < c->ncls; cl++) {
            printf(" {");
            for (int t = 0; t < c->nt; t++)
                printf("%s%d", t ? "," : "", c->w[cl][t]);
            printf("}");
        }
    }
    printf("\n");
}

static uint8_t *load(const char *spec, size_t nch, size_t len, uint8_t ***out)
{
    char buf[2048];
    snprintf(buf, sizeof buf, "%s", spec);
    int sv = !strncmp(buf, "sv:", 3);
    char *p = sv ? buf + 3 : buf;
    char *c1 = strrchr(p, ':');
    if (!c1)
        return NULL;
    *c1 = 0;
    int a1 = atoi(c1 + 1), stride = 2, phase = 0, yodd = 0;
    if (sv) {
        yodd = a1;
    } else {
        phase = a1;
        char *c2 = strrchr(p, ':');
        if (!c2)
            return NULL;
        *c2 = 0;
        stride = atoi(c2 + 1);
    }
    FILE *f = fopen(p, "rb");
    if (!f)
        return NULL;
    fseeko(f, 0, SEEK_END);
    off_t sz = ftello(f);
    size_t per = len * (size_t)(sv ? 2 : stride);
    uint8_t **ch = calloc(nch, sizeof *ch), *tmp = malloc(per);
    for (size_t k = 0; k < nch; k++) {
        off_t o = (off_t)((double)(sz - (off_t)per) * (k + 0.5) / nch) & ~(off_t)1;
        fseeko(f, o, SEEK_SET);
        if (fread(tmp, 1, per, f) != per) {
            fclose(f);
            return NULL;
        }
        ch[k] = malloc(len);
        for (size_t i = 0; i < len; i++) {
            if (sv) {
                int y = tmp[2 * i + yodd], c = tmp[2 * i + !yodd];
                ch[k][i] = (uint8_t)clip8(y + c - 128);
            } else {
                ch[k][i] = tmp[i * stride + phase];
            }
        }
    }
    free(tmp);
    fclose(f);
    *out = ch;
    return ch[0];
}

int main(int argc, char **argv)
{
    size_t nch = 4, len = 864 * 625 * 8; /* 8 frames per chunk */
    int fit_src = 0, ai = 1;
    for (; ai < argc && argv[ai][0] == '-'; ai += 2) {
        if (ai + 1 >= argc)
            return 2;
        switch (argv[ai][1]) {
        case 'r': R_ = (unsigned)atoi(argv[ai + 1]); break;
        case 'L': L_ = (unsigned)atoi(argv[ai + 1]); break;
        case 'c': nch = (size_t)atoi(argv[ai + 1]); break;
        case 'n': len = (size_t)atol(argv[ai + 1]); break;
        case 'f': fit_src = atoi(argv[ai + 1]); break;
        default: return 2;
        }
    }
    int ns = argc - ai;
    if (ns < 1) {
        fprintf(stderr, "usage: codec_cvbs [-r R] [-L L] [-c chunks] [-n len] [-f fitsrc] NAME=SPEC...\n");
        return 2;
    }
    source *src = calloc((size_t)ns, sizeof *src);
    for (int s = 0; s < ns; s++) {
        char *eq = strchr(argv[ai + s], '=');
        if (!eq)
            return 2;
        *eq = 0;
        src[s].name = argv[ai + s];
        src[s].nch = nch;
        src[s].len = len;
        if (!load(eq + 1, nch, len, &src[s].ch)) {
            fprintf(stderr, "cannot load %s\n", eq + 1);
            return 1;
        }
    }

    const int L = (int)L_;
    cand C[] = {
        {.name = "left", .kind = 1},
        {.name = "med", .kind = 2, .is2d = 1},
        {.name = "med-x3x4", .kind = 3, .d1 = 1, .d2 = 3, .d3 = 4},
        {.name = "med x3,a0,a3", .kind = 3, .d1 = 3, .d2 = L, .d3 = L + 3, .is2d = 1, .need = L + 3},
        {.name = "x3+a0-a3", .kind = 4, .nt = 3, .off = {3, L, L + 3}, .w = {{1, 1, -1}}, .is2d = 1, .need = L + 3},
        {.name = "grad x1+a0-aL", .kind = 4, .nt = 3, .off = {1, L, L + 1}, .w = {{1, 1, -1}}, .is2d = 1, .need = L + 1},
        {.name = "4L", .kind = 4, .nt = 1, .off = {4 * L}, .w = {{1}}, .is2d = 1, .need = 4 * L},
        {.name = "4L+x1-x4L+1", .kind = 4, .nt = 3, .off = {4 * L, 1, 4 * L + 1}, .w = {{1, 1, -1}}, .is2d = 1, .need = 4 * L + 1},
        {.name = "med x1,4L,4L+1", .kind = 3, .d1 = 1, .d2 = 4 * L, .d3 = 4 * L + 1, .is2d = 1, .need = 4 * L + 1},
        {.name = "fit 2L taps", .kind = 4, .sh = 5, .nt = 6, .off = {2, 3, 4, 2 * L - 1, 2 * L, 2 * L + 1}, .fit = 1, .is2d = 1, .need = 2 * L + 1},
        {.name = "x1+x3-x4", .kind = 0, .sh = 0, .ncls = 1, .nt = 2, .off = {3, 4}, .w = {{1, -1}}},
        {.name = "sv-c-pal(4)", .kind = 0, .ref128 = 1, .sh = 4, .ncls = 1, .nt = 4, .off = {1, 2, 3, 4},
         .w = {{-6, -3, 13, 4}}},
        {.name = "cvbs-1d(7)", .kind = 0, .sh = 5, .ncls = 4, .nt = 7, .off = {2, 3, 4, 5, 6, 7, 8},
         .w = {{-10, 19, -13, 2, 4, -3, 1}, {-14, 19, -17, 5, 5, -4, 1}, {-29, 22, -24, 16, 4, -6, 1},
               {-18, 16, -31, 10, 16, -13, 2}}},
        {.name = "cvbs-1d+K", .kind = 0, .sh = 5, .ncls = 4, .kclass = 1, .nt = 7, .off = {2, 3, 4, 5, 6, 7, 8},
         .w = {{-10, 19, -13, 2, 4, -3, 1}, {-14, 19, -17, 5, 5, -4, 1}, {-29, 22, -24, 16, 4, -6, 1},
               {-18, 16, -31, 10, 16, -13, 2}}},
        {.name = "cvbs-2d(6)+K", .kind = 0, .sh = 5, .ncls = 4, .kclass = 1, .nt = 14, .is2d = 1,
         .off = {2, 3, 4, 5, 6, 7, 8, L + 3, L + 2, L + 1, L, L - 1, L - 2, L - 3},
         .w = {{-10, 18, -19, 6, 8, -3, -1, -1, 0, -2, 2, -1, 2, -1},
               {-15, 21, -25, 11, 4, -1, -2, -1, 1, -3, 3, -1, 4, -2},
               {-27, 24, -29, 21, -3, 1, -2, -1, 1, -6, 4, -1, 6, -3},
               {-31, 44, -53, 32, -12, 9, -5, 2, -5, -2, -1, 5, 3, 0}}},
        /* note: cvbs-2d's classifier is ACT2D in pin_codec; ACT1D here (ranking only) */
        {.name = "fit r128 x1-4", .kind = 0, .ref128 = 1, .sh = 4, .ncls = 1, .nt = 4, .off = {1, 2, 3, 4}, .fit = 1},
        {.name = "fit r128 x1-4/5", .kind = 0, .ref128 = 1, .sh = 5, .ncls = 1, .nt = 4, .off = {1, 2, 3, 4}, .fit = 1},
        {.name = "fit x1 x2-4/4", .kind = 0, .sh = 4, .ncls = 1, .nt = 3, .off = {2, 3, 4}, .fit = 1},
        {.name = "fit x1 x2-5/4", .kind = 0, .sh = 4, .ncls = 1, .nt = 4, .off = {2, 3, 4, 5}, .fit = 1},
        {.name = "fit x1 x2-6/5", .kind = 0, .sh = 5, .ncls = 1, .nt = 5, .off = {2, 3, 4, 5, 6}, .fit = 1},
        {.name = "fit x1 x2-8/5", .kind = 0, .sh = 5, .ncls = 1, .nt = 7, .off = {2, 3, 4, 5, 6, 7, 8}, .fit = 1},
        {.name = "fit x1 x2-4 c4", .kind = 0, .sh = 4, .ncls = 4, .nt = 3, .off = {2, 3, 4}, .fit = 1},
        {.name = "fit x1 x2-4+a0", .kind = 0, .sh = 4, .ncls = 1, .nt = 5, .is2d = 1,
         .off = {2, 3, 4, L + 1, L}, .fit = 1},
        {.name = "fit x1 x2-4+a3", .kind = 0, .sh = 4, .ncls = 1, .nt = 6, .is2d = 1,
         .off = {2, 3, 4, L + 1, L, L - 1}, .fit = 1},
    };
    int nc = (int)(sizeof C / sizeof C[0]);
    for (int k = 0; k < nc; k++)
        if (C[k].fit)
            do_fit(&C[k], &src[fit_src]);
    printf("records of %u samples, line %u, %zu chunks x %zu samples per source; weights fitted on %s\n",
           R_, L_, nch, len, src[fit_src].name);
    for (int k = 0; k < nc; k++)
        print_cand(&C[k]);
    printf("\n%-16s", "b/sample");
    for (int s = 0; s < ns; s++)
        printf(" %14s", src[s].name);
    printf("\n");
    for (int k = 0; k < nc; k++) {
        printf("%-16s", C[k].name);
        for (int s = 0; s < ns; s++) {
            evalst e = {&C[k], 0, 0, 0, 0};
            for (size_t q = 0; q < src[s].nch; q++)
                for_records(src[s].ch[q], src[s].len, need_of(&C[k]), ev_one, &e);
            double b = 8.0 * e.bytes / e.samples;
            printf("  %5.3f (%4.2fx)", b, 8.0 / b);
        }
        printf("\n");
        fflush(stdout);
    }
    return 0;
}
