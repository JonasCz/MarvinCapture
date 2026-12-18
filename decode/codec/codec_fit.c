/* Least-squares fit of a pin_codec predictor set's weights (decode/codec), with the codec's own
 * tap layout, classifier, line padding and rounding, so the result drops straight into the
 * g_sets table of src/engine/pin_codec.c. Research tool: changing a weight changes the format
 * (bump PIN_CODEC_VERSION or add a new predictor id, update the doc and the golden vector).
 *
 *   codec_fit PRED SOURCE...      SOURCE = raw:REL_PATH:FRAC:LANE:W:LINES   (LANE 0 = even byte)
 *                                        | avi:REL_PATH:SKIP:FRAMES:PLANE    (PLANE 0 Y, 1 Cb, 2 Cr)
 * Paths are relative to decode/captures (or $MARVIN_CAPTURES). Prints the C initializer. */

#include "../../src/engine/pin_codec.c" /* g_sets, classify(), the padding: one definition */
#include "codec_io.h"

#include <math.h>
#include <stdio.h>

static double A_[4][MAXTAPS * MAXTAPS], b_[4][MAXTAPS];
static unsigned long cnt_[4];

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
            for (int c = 0; c < n; c++) {
                double t = A[i * n + c];
                A[i * n + c] = A[pv * n + c];
                A[pv * n + c] = t;
            }
            double t = b[i];
            b[i] = b[pv];
            b[pv] = t;
        }
        for (int r = i + 1; r < n; r++) {
            double f = A[r * n + i] / A[i * n + i];
            for (int c = i; c < n; c++)
                A[r * n + c] -= f * A[i * n + c];
            b[r] -= f * b[i];
        }
    }
    for (int i = n - 1; i >= 0; i--) {
        double s = b[i];
        for (int c = i + 1; c < n; c++)
            s -= A[i * n + c] * b[c];
        b[i] = s / A[i * n + i];
    }
    return 0;
}

static void accumulate(const pc_set *s, const lane_t *L)
{
    static linebufs bufs;
    for (unsigned y = 1; y < L->nlines; y++) {
        if (L->field_lines && y % L->field_lines == 0)
            continue;
        const uint8_t *x = L->d + (size_t)y * L->W, *pv = x - L->W;
        unsigned n = L->W;
        memcpy(bufs.cur + PAD_L, x, n);
        memset(bufs.cur, s->is2d ? pv[0] : 128, PAD_L);
        setup_prev(&bufs, pv, n);
        const uint8_t *cur = bufs.cur + PAD_L, *prev = bufs.prev + PAD_P;
        for (unsigned i = 0; i < n; i++) {
            unsigned c = classify(s, cur, prev, i);
            int ref = s->ref == REF_128 ? 128 : cur[(int)i - 1];
            double f[MAXTAPS];
            for (unsigned t = 0; t < s->ntaps; t++)
                f[t] = (s->row[t] ? prev[(int)i + s->dx[t]] : cur[(int)i + s->dx[t]]) - ref;
            double yv = (double)x[i] - ref;
            for (unsigned a = 0; a < s->ntaps; a++) {
                b_[c][a] += f[a] * yv;
                for (unsigned bb = 0; bb < s->ntaps; bb++)
                    A_[c][a * s->ntaps + bb] += f[a] * f[bb];
            }
            cnt_[c]++;
        }
    }
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: codec_fit PRED SOURCE...\n");
        return 2;
    }
    unsigned pred = (unsigned)atoi(argv[1]);
    if (pred >= PIN_CODEC_P_COUNT || g_sets[pred].kind != 0) {
        fprintf(stderr, "predictor %u has no weights\n", pred);
        return 2;
    }
    const pc_set *s = &g_sets[pred];
    for (int a = 2; a < argc; a++) {
        char spec[1024];
        snprintf(spec, sizeof spec, "%s", argv[a]);
        char *kind = strtok(spec, ":"), *path = strtok(NULL, ":");
        if (!kind || !path)
            return 2;
        if (!strcmp(kind, "raw")) {
            double frac = atof(strtok(NULL, ":"));
            int lane = atoi(strtok(NULL, ":"));
            unsigned W = (unsigned)atoi(strtok(NULL, ":")), nl = (unsigned)atoi(strtok(NULL, ":"));
            uint8_t *ev, *od;
            if (load_raw(path, frac, W, nl, &ev, &od)) {
                fprintf(stderr, "cannot read %s\n", path);
                return 1;
            }
            lane_t L = {path, W, nl, 0, lane ? od : ev};
            accumulate(s, &L);
            free(ev);
            free(od);
        } else {
            int skip = atoi(strtok(NULL, ":")), nfr = atoi(strtok(NULL, ":"));
            int plane = atoi(strtok(NULL, ":"));
            lane_t l[3] = {{0}};
            if (load_avi(path, skip, nfr, &l[0], &l[1], &l[2])) {
                fprintf(stderr, "cannot read %s\n", path);
                return 1;
            }
            accumulate(s, &l[plane]);
            for (int p = 0; p < 3; p++)
                free(l[p].d);
        }
    }
    unsigned ncls = s->cls == CLS_NONE ? 1 : 4, nt = s->ntaps;
    printf("/* %s: %u taps, x 2^-%u, samples per class:", s->name, nt, s->sh);
    for (unsigned c = 0; c < ncls; c++)
        printf(" %lu", cnt_[c]);
    printf(" */\n{");
    for (unsigned c = 0; c < ncls; c++) {
        for (unsigned t = 0; t < nt; t++)
            A_[c][t * nt + t] += 1e-3;
        double w[MAXTAPS];
        memcpy(w, b_[c], sizeof w);
        if (cnt_[c] < nt * 4 || solve(A_[c], w, (int)nt))
            memset(w, 0, sizeof w);
        printf("%s{", c ? ",\n " : "");
        for (unsigned t = 0; t < nt; t++) {
            long q = lround(w[t] * (1 << s->sh));
            q = q < -128 ? -128 : q > 127 ? 127 : q;
            printf("%s%ld", t ? ", " : "", q);
        }
        printf("}");
    }
    printf("}\n");
    return 0;
}
