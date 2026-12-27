/* Synthetic "natural-ish" test pictures for the codec bench (decode/codec). Not real footage:
 * a 1/f-like texture (octaves of smoothed value noise) with soft-edged shapes, band-limited,
 * plus tape-like coloured noise; rendered (after sy_bandlimit_vhs()) as raw S-Video lanes (Y with sync / blanking, C as a
 * PAL-modulated carrier with burst) or as BT.656 planes. Deterministic (fixed seed). */
#ifndef CODEC_SYNTH_H
#define CODEC_SYNTH_H

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define SY_W 720
#define SY_H 576

typedef struct {
    float y[SY_H][SY_W], u[SY_H][SY_W], v[SY_H][SY_W];
} sy_pic;

static uint32_t sy_rng = 1;
static float sy_uni(void)
{
    sy_rng = sy_rng * 1664525u + 1013904223u;
    return (float)(sy_rng >> 8) / 16777216.0f;
}
static float sy_gauss(void) { return (sy_uni() + sy_uni() + sy_uni() + sy_uni() - 2.0f) * 1.732f; }

static float sy_smooth(float t) { return t * t * (3 - 2 * t); }

/* value noise octave with cell size c */
static void sy_octave(float (*dst)[SY_W], int c, float amp)
{
    int gw = SY_W / c + 2, gh = SY_H / c + 2;
    float *g = (float *)malloc(sizeof(float) * (size_t)gw * gh);
    for (int i = 0; i < gw * gh; i++)
        g[i] = sy_uni() * 2 - 1;
    for (int y = 0; y < SY_H; y++)
        for (int x = 0; x < SY_W; x++) {
            int gx = x / c, gy = y / c;
            float fx = sy_smooth((float)(x % c) / c), fy = sy_smooth((float)(y % c) / c);
            float a = g[gy * gw + gx], b = g[gy * gw + gx + 1], d = g[(gy + 1) * gw + gx],
                  e = g[(gy + 1) * gw + gx + 1];
            dst[y][x] += amp * ((a * (1 - fx) + b * fx) * (1 - fy) + (d * (1 - fx) + e * fx) * fy);
        }
    free(g);
}

static void sy_make(sy_pic *p, uint32_t seed)
{
    sy_rng = seed;
    memset(p, 0, sizeof *p);
    static const int cells[] = {180, 90, 45, 22, 11, 5, 3};
    for (int o = 0; o < 7; o++) {
        float a = powf((float)cells[o] / 180.0f, 0.9f);
        sy_octave(p->y, cells[o], 70 * a);
        if (o < 4) {
            sy_octave(p->u, cells[o], 25 * a);
            sy_octave(p->v, cells[o], 25 * a);
        }
    }
    /* shapes: soft-edged disks and boxes with their own luma / colour and some texture */
    for (int s = 0; s < 40; s++) {
        float cx = sy_uni() * SY_W, cy = sy_uni() * SY_H, r = 10 + sy_uni() * 120;
        float ly = (sy_uni() - 0.5f) * 140, lu = (sy_uni() - 0.5f) * 60, lv = (sy_uni() - 0.5f) * 60;
        int box = sy_uni() < 0.5f;
        float soft = 0.7f + sy_uni() * 2.5f;
        for (int y = 0; y < SY_H; y++)
            for (int x = 0; x < SY_W; x++) {
                float d = box ? fmaxf(fabsf(x - cx), fabsf((y - cy) * 1.2f)) - r
                              : sqrtf((x - cx) * (x - cx) + (y - cy) * (y - cy)) - r;
                float m = 0.5f - d / (2 * soft);
                if (m <= 0)
                    continue;
                if (m > 1)
                    m = 1;
                p->y[y][x] = p->y[y][x] * (1 - m) + (ly + 0.3f * p->y[y][x]) * m;
                p->u[y][x] = p->u[y][x] * (1 - m) + lu * m;
                p->v[y][x] = p->v[y][x] * (1 - m) + lv * m;
            }
    }
}

/* VHS-like band limits for the raw rendering: luma [1 2 1]/4 (about 3 MHz at 13.5 MS/s),
 * chroma U / V two passes of a 5-tap box (about 1 MHz) */
static void sy_hfilter(float (*a)[SY_W], const float *k, int nk)
{
    static float row[SY_W];
    for (int y = 0; y < SY_H; y++) {
        for (int x = 0; x < SY_W; x++) {
            float acc = 0;
            for (int j = 0; j < nk; j++) {
                int xx = x + j - nk / 2;
                xx = xx < 0 ? 0 : xx >= SY_W ? SY_W - 1 : xx;
                acc += k[j] * a[y][xx];
            }
            row[x] = acc;
        }
        memcpy(a[y], row, sizeof row);
    }
}
static void sy_bandlimit_vhs(sy_pic *p)
{
    static const float ky[3] = {0.25f, 0.5f, 0.25f}, kc[5] = {0.2f, 0.2f, 0.2f, 0.2f, 0.2f};
    sy_hfilter(p->y, ky, 3);
    for (int pass = 0; pass < 2; pass++) {
        sy_hfilter(p->u, kc, 5);
        sy_hfilter(p->v, kc, 5);
    }
}

/* raw S-Video, PAL, 864 samples per line per lane at 13.5 MS/s; line = 0..624 in time order
 * (field 1 = picture rows 0, 2, ..; field 2 = 1, 3, ..). Tape noise: AR(1) 0.75, sigma ~2. */
static void sy_raw_line(const sy_pic *p, int line, uint8_t *Y, uint8_t *C)
{
    const double w = 2 * 3.14159265358979 * 4.43361875 / 13.5;
    int field = line >= 313, l = field ? line - 313 : line; /* 312 / 313 lines per field */
    int row = 2 * (l - 23) + field;                        /* active picture rows */
    float ny = 0, nc = 0;
    for (int i = 0; i < 864; i++) {
        float y, c;
        double ph = w * ((double)line * 864 + i);
        int act = row >= 0 && row < SY_H && i >= 140 && i < 140 + SY_W;
        if (i < 64)
            y = 14; /* sync tip */
        else
            y = 60; /* blanking */
        c = 128;
        if (i >= 76 && i < 106) /* burst: +-135 deg PAL swing */
            c = 128 + 30 * (float)sin(ph + ((line & 1) ? 2.356 : -2.356));
        if (act) {
            int x = i - 140;
            float lum = 128 + p->y[row][x];
            y = 60 + (lum < 0 ? 0 : lum > 255 ? 255 : lum) * 0.62f;
            float U = p->u[row][x], V = p->v[row][x] * ((line & 1) ? -1 : 1);
            c = 128 + (float)(U * sin(ph) + V * cos(ph)) * 1.4f;
        }
        ny = 0.75f * ny + 1.3f * sy_gauss();
        nc = 0.5f * nc + 1.0f * sy_gauss();
        int yi = (int)lrintf(y + ny), ci = (int)lrintf(c + nc);
        Y[i] = (uint8_t)(yi < 0 ? 0 : yi > 255 ? 255 : yi);
        C[i] = (uint8_t)(ci < 0 ? 0 : ci > 255 ? 255 : ci);
    }
}

/* BT.656 planes of one picture row (720 Y, 360 Cb, 360 Cr), decoder-like noise (sigma ~1.5) */
static void sy_yuy2_row(const sy_pic *p, int row, uint8_t *Y, uint8_t *Cb, uint8_t *Cr)
{
    float n = 0;
    for (int x = 0; x < SY_W; x++) {
        n = 0.6f * n + 1.2f * sy_gauss();
        int y = (int)lrintf(16 + (128 + p->y[row][x]) * 219.0f / 255.0f + n);
        Y[x] = (uint8_t)(y < 1 ? 1 : y > 254 ? 254 : y);
    }
    for (int x = 0; x < SY_W / 2; x++) {
        int u = (int)lrintf(128 + 1.6f * (p->u[row][2 * x] + p->u[row][2 * x + 1]) / 2 + sy_gauss() * 0.8f);
        int v = (int)lrintf(128 + 1.6f * (p->v[row][2 * x] + p->v[row][2 * x + 1]) / 2 + sy_gauss() * 0.8f);
        Cb[x] = (uint8_t)(u < 1 ? 1 : u > 254 ? 254 : u);
        Cr[x] = (uint8_t)(v < 1 ? 1 : v > 254 ? 254 : v);
    }
}

#endif
