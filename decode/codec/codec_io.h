/* Capture loaders shared by codec_bench and codec_fit (decode/codec). */
#ifndef CODEC_IO_H
#define CODEC_IO_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>

typedef struct {
    const char *name;
    unsigned W, nlines, field_lines; /* field_lines: first line of each field is coded 1-D */
    uint8_t *d;                      /* nlines * W */
    unsigned bpl; /* bytes per line of the interleaved record this lane is part of (0 = 2 W) */
} lane_t;

static inline const char *capdir(void)
{
    const char *e = getenv("MARVIN_CAPTURES");
    return e ? e : "../captures";
}

static inline double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* raw rawcap file: nlines x W pairs from fraction frac; lane 0 = even bytes, 1 = odd bytes */
static inline int load_raw(const char *rel, double frac, unsigned W, unsigned nlines, uint8_t **even,
                    uint8_t **odd)
{
    char path[2048];
    snprintf(path, sizeof path, "%s/%s", capdir(), rel);
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    fseeko(f, 0, SEEK_END);
    off_t sz = ftello(f);
    size_t n = (size_t)W * nlines;
    off_t o = ((off_t)(sz * frac)) & ~(off_t)1;
    if (o + (off_t)(2 * n) > sz) {
        fclose(f);
        return -1;
    }
    uint8_t *b = malloc(2 * n);
    fseeko(f, o, SEEK_SET);
    size_t got = fread(b, 1, 2 * n, f);
    fclose(f);
    if (got != 2 * n) {
        free(b);
        return -1;
    }
    *even = malloc(n);
    *odd = malloc(n);
    for (size_t i = 0; i < n; i++) {
        (*even)[i] = b[2 * i];
        (*odd)[i] = b[2 * i + 1];
    }
    free(b);
    return 0;
}

/* YUY2 AVI (MarvinCapture's hardware-decoder recordings): frames [skip, skip + nfr) as field-
 * sequential planes; returns 0 and lanes Y (720), Cb (360), Cr (360) */
static inline int load_avi(const char *rel, int skip, int nfr, lane_t *ly, lane_t *lb, lane_t *lr)
{
    char path[2048];
    snprintf(path, sizeof path, "%s/%s", capdir(), rel);
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    size_t cap = 300u << 20;
    uint8_t *b = malloc(cap);
    size_t sz = fread(b, 1, cap, f);
    fclose(f);
    ly->d = malloc((size_t)720 * 576 * nfr);
    lb->d = malloc((size_t)360 * 576 * nfr);
    lr->d = malloc((size_t)360 * 576 * nfr);
    unsigned ln = 0;
    int k = 0;
    for (size_t pos = 0; pos + 8 < sz && k < skip + nfr;) {
        uint32_t len;
        memcpy(&len, b + pos + 4, 4);
        if (memcmp(b + pos, "00dc", 4) == 0 && len == 720 * 576 * 2 && pos + 8 + len <= sz) {
            if (k >= skip) {
                const uint8_t *fr = b + pos + 8;
                for (int fld = 0; fld < 2; fld++)
                    for (int y = fld; y < 576; y += 2, ln++)
                        for (int x = 0; x < 720; x++) {
                            ly->d[(size_t)ln * 720 + x] = fr[y * 1440 + 2 * x];
                            if (!(x & 1)) {
                                lb->d[(size_t)ln * 360 + x / 2] = fr[y * 1440 + 2 * x + 1];
                                lr->d[(size_t)ln * 360 + x / 2] = fr[y * 1440 + 2 * x + 3];
                            }
                        }
            }
            k++;
            pos += 8 + len;
            continue;
        }
        pos++;
    }
    free(b);
    if (k < skip + nfr)
        return -1;
    ly->W = 720, lb->W = lr->W = 360;
    ly->nlines = lb->nlines = lr->nlines = ln;
    ly->field_lines = lb->field_lines = lr->field_lines = 288;
    ly->bpl = lb->bpl = lr->bpl = 1440;
    return 0;
}

#endif
