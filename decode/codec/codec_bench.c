/* Codec bench: compression per layer combination, round-trip check, encoder / decoder speed of
 * src/engine/pin_codec.c on the local captures (decode/captures, or $MARVIN_CAPTURES) and on
 * synthetic natural-ish pictures (codec_synth.h). Also dumps golden-vector traces for the HDL.
 *
 *   codec_bench [-f frames] [-s source-substring] [-q] [-c bytes]   the tables; -c cuts every
 *          line record into segments of that many bytes (acap seg_len), each lane its share
 *   codec_bench -t pred flags block source line [count]    trace CSV of lines to stdout
 *
 * Sources that are missing on this machine are skipped. See decode/codec/README.md. */

#include "pin_codec.h"
#include "codec_io.h"
#include "codec_synth.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    const char *name;
    uint8_t pred, flags, bc;
} cfg_t;

/* configurations per lane kind */
#define K PIN_CODEC_F_KCLASS
#define RU PIN_CODEC_F_RUN
#define SW PIN_CODEC_F_SWITCH
static const cfg_t cfg_svy[] = {
    {"left (1-D, no line buffer)", PIN_CODEC_P_LEFT, 0, 2},
    {"MED", PIN_CODEC_P_MED, 0, 2},
    {"MED + k/class", PIN_CODEC_P_MED, K, 2},
    {"LS 1-D 4-class", PIN_CODEC_P_SV_Y1D, 0, 2},
    {"LS 1-D 4-class + k/class", PIN_CODEC_P_SV_Y1D, K, 2},
    {"LS 2-D 4-class", PIN_CODEC_P_SV_Y2D, 0, 2},
    {"LS 2-D + k/class  [rec.]", PIN_CODEC_P_SV_Y2D, K, 2},
    {"LS 2-D + k/class + run", PIN_CODEC_P_SV_Y2D, K | RU, 2},
    {"LS 2-D + k/class + switch", PIN_CODEC_P_SV_Y2D, K | SW, 2},
    {"LS 2-D all layers (k/class + run + switch)", PIN_CODEC_P_SV_Y2D, K | RU | SW, 2},
    {"LS 2-D + k/class, block 32", PIN_CODEC_P_SV_Y2D, K, 1},
    {"LS 2-D + k/class, block 128", PIN_CODEC_P_SV_Y2D, K, 3},
    {"LS 2-D + k/class, block 1024", PIN_CODEC_P_SV_Y2D, K, 6},
};
static const cfg_t cfg_svc_pal[] = {
    {"left", PIN_CODEC_P_LEFT, 0, 2},
    {"LS4 PAL  [rec.]", PIN_CODEC_P_SV_C_PAL, 0, 2},
    {"LS4 PAL + run", PIN_CODEC_P_SV_C_PAL, RU, 2},
    {"LS4 PAL, block 128", PIN_CODEC_P_SV_C_PAL, 0, 3},
    {"LS4 NTSC set (wrong standard)", PIN_CODEC_P_SV_C_NTSC, 0, 2},
};
static const cfg_t cfg_svc_ntsc[] = {
    {"left", PIN_CODEC_P_LEFT, 0, 2},
    {"LS4 NTSC  [rec.]", PIN_CODEC_P_SV_C_NTSC, 0, 2},
    {"LS4 NTSC + run", PIN_CODEC_P_SV_C_NTSC, RU, 2},
    {"LS4 PAL set (wrong standard)", PIN_CODEC_P_SV_C_PAL, 0, 2},
};
static const cfg_t cfg_cvbs[] = {
    {"left", PIN_CODEC_P_LEFT, 0, 2},
    {"MED", PIN_CODEC_P_MED, 0, 2},
    {"LS 1-D 7 taps 4-class + k/class", PIN_CODEC_P_CVBS_1D, K, 2},
    {"LS 2-D 7+7 taps 4-class", PIN_CODEC_P_CVBS_2D, 0, 2},
    {"LS 2-D + k/class  [rec.]", PIN_CODEC_P_CVBS_2D, K, 2},
    {"LS 2-D all layers", PIN_CODEC_P_CVBS_2D, K | RU | SW, 2},
};
static const cfg_t cfg_yuy2_y[] = {
    {"left", PIN_CODEC_P_LEFT, 0, 2},
    {"MED", PIN_CODEC_P_MED, 0, 2},
    {"LS 1-D + k/class", PIN_CODEC_P_YUY2_Y1D, K, 2},
    {"LS 2-D + k/class", PIN_CODEC_P_YUY2_Y2D, K, 2},
    {"LS 2-D + k/class + run", PIN_CODEC_P_YUY2_Y2D, K | RU, 2},
    {"LS 2-D + k/class + switch  [rec.]", PIN_CODEC_P_YUY2_Y2D, K | SW, 2},
    {"LS 2-D all layers", PIN_CODEC_P_YUY2_Y2D, K | RU | SW, 2},
    {"raw S-Video luma set 2-D + k/class", PIN_CODEC_P_SV_Y2D, K, 2},
};
static const cfg_t cfg_yuy2_c[] = {
    {"left", PIN_CODEC_P_LEFT, 0, 2},
    {"MED", PIN_CODEC_P_MED, 0, 2},
    {"LS 1-D + k/class + run", PIN_CODEC_P_YUY2_C1D, K | RU, 2},
    {"LS 2-D + k/class", PIN_CODEC_P_YUY2_C2D, K, 2},
    {"LS 2-D + k/class + run", PIN_CODEC_P_YUY2_C2D, K | RU, 2},
    {"LS 2-D + k/class + switch  [rec.]", PIN_CODEC_P_YUY2_C2D, K | SW, 2},
    {"LS 2-D all layers", PIN_CODEC_P_YUY2_C2D, K | RU | SW, 2},
};

/* 1-D fallback for the first line of a lane / field */
static unsigned fallback(unsigned pred)
{
    switch (pred) {
    case PIN_CODEC_P_MED: return PIN_CODEC_P_LEFT;
    case PIN_CODEC_P_SV_Y2D: return PIN_CODEC_P_SV_Y1D;
    case PIN_CODEC_P_CVBS_2D: return PIN_CODEC_P_CVBS_1D;
    case PIN_CODEC_P_YUY2_Y2D: return PIN_CODEC_P_YUY2_Y1D;
    case PIN_CODEC_P_YUY2_C2D: return PIN_CODEC_P_YUY2_C1D;
    default: return pred;
    }
}

typedef struct {
    double bits;          /* per sample */
    double enc_ns, dec_ns; /* per sample */
    unsigned long mismatch, raw_blocks, lines;
} result_t;

static uint8_t g_buf[1u << 26];
static size_t g_off[8192 * 8];

/* 0: one lane-line per line; else the interleaved line record (raw pairs: 2 W bytes, BT.656: 1440)
 * is cut into segments of g_chunk bytes, as acap's seg_len: each lane gets its share */
static unsigned g_chunk = 0;

static result_t run_cfg(const lane_t *L, const cfg_t *c)
{
    result_t r = {0};
    size_t total = 0;
    unsigned W = L->W, bpl = L->bpl ? L->bpl : 2 * W;
    unsigned C = g_chunk ? (unsigned)((unsigned long)g_chunk * W / bpl) : W;
    if (C == 0 || C > W)
        C = W;
    unsigned nch = (W + C - 1) / C;
    uint8_t *dec = malloc((size_t)W * L->nlines);
    double t0 = now_s();
    for (unsigned y = 0; y < L->nlines; y++) {
        const uint8_t *x = L->d + (size_t)y * W;
        int intra = y == 0 || (L->field_lines && y % L->field_lines == 0);
        pin_codec_cfg cfg = {intra ? (uint8_t)fallback(c->pred) : c->pred, c->flags, c->bc};
        if ((cfg.flags & PIN_CODEC_F_SWITCH) && pin_codec_pred_is_2d(cfg.pred) != 1)
            cfg.flags &= (uint8_t)~PIN_CODEC_F_SWITCH;
        for (unsigned j = 0; j < nch; j++) {
            unsigned c0 = j * C, n = W - c0 < C ? W - c0 : C;
            size_t len;
            g_off[y * nch + j] = total;
            int rc = pin_codec_encode(&cfg, x + c0, n, intra ? NULL : x - W + c0, g_buf + total,
                                      sizeof g_buf - total, &len);
            if (rc) {
                fprintf(stderr, "encode error %d\n", rc);
                exit(1);
            }
            total += len;
        }
    }
    double t1 = now_s();
    g_off[L->nlines * nch] = total;
    /* decode; the decoder's own previous output is its reference */
    double best = 1e9;
    for (int rep = 0; rep < 3; rep++) {
        double d0 = now_s();
        for (unsigned y = 0; y < L->nlines; y++)
            for (unsigned j = 0; j < nch; j++) {
                unsigned nd, c0 = j * C, n = W - c0 < C ? W - c0 : C;
                size_t k = (size_t)y * nch + j;
                const uint8_t *pv = y ? dec + (size_t)(y - 1) * W + c0 : NULL;
                int rc = pin_codec_decode(g_buf + g_off[k], g_off[k + 1] - g_off[k], pv, n,
                                          dec + (size_t)y * W + c0, n, &nd, NULL);
                if (rc && rep == 0)
                    r.mismatch++;
            }
        double d1 = now_s();
        if (d1 - d0 < best)
            best = d1 - d0;
    }
    for (size_t i = 0; i < (size_t)W * L->nlines; i++)
        if (dec[i] != L->d[i]) {
            r.mismatch++;
            break;
        }
    free(dec);
    double n = (double)W * L->nlines;
    r.bits = 8.0 * total / n;
    r.enc_ns = (t1 - t0) * 1e9 / n;
    r.dec_ns = best * 1e9 / n;
    r.lines = L->nlines;
    return r;
}

static int g_quiet = 0;
static unsigned long g_mismatch_total = 0, g_cfg_runs = 0;

static double table(const lane_t *L, const cfg_t *cfgs, unsigned nc, unsigned rec_idx)
{
    double rec = 0;
    if (!g_quiet)
        printf("\n== %s (%u lines x %u)\n", L->name, L->nlines, L->W);
    for (unsigned i = 0; i < nc; i++) {
        result_t r = run_cfg(L, &cfgs[i]);
        g_mismatch_total += r.mismatch;
        g_cfg_runs++;
        if (i == rec_idx)
            rec = r.bits;
        if (!g_quiet)
            printf("  %-42s %6.3f b/sample %5.2fx  enc %5.1f ns  dec %5.1f ns/sample (%5.1f MS/s)%s\n",
                   cfgs[i].name, r.bits, 8 / r.bits, r.enc_ns, r.dec_ns, 1e3 / r.dec_ns,
                   r.mismatch ? "  ROUND TRIP MISMATCH" : "");
    }
    return rec;
}

#define NC(a) (unsigned)(sizeof a / sizeof a[0])

typedef struct {
    const char *name, *path;
    double frac;
    unsigned yodd, W, ntsc;
} rawsrc;

#define BARS "colorbars-pal-locked/sv-pal-bars-gain-3db.u8"
#define VT "marvin-rawcap-vhs-test/"
static const rawsrc g_raw[] = {
    {"VHS vhs.u8", VT "vhs.u8", 0.5, 1, 864, 0},
    {"worn bars", BARS, 0.40, 1, 864, 0},
    {"good bars", BARS, 0.90, 1, 864, 0},
    {"blank tape", BARS, 0.10, 1, 864, 0},
    {"DVD (clean)", VT "dvd-sv1.u8", 0.5, 1, 864, 0},
    {"bad tape (held out)", "bad-pal-tape-locked/sv-pal-badtape-locked-gain-3db.u8", 0.5, 0, 864, 0},
    {"NTSC tape (held out)", VT "sv-ntsc-tape-locked-gain-3db.u8", 0.5, 0, 858, 1},
    {"S-Video free-run (held out)", VT "sv-tape-freerun.u8", 0.6, 1, 864, 0},
};

static void trace_cb(void *u, const pin_codec_trace *t)
{
    (void)u;
    printf("%u,%u,%d,%u,%u,%u,%u,%u,%u,%u,%d,%u\n", t->i, t->x, t->p, t->cls, t->ctx, t->k,
           t->z, t->A, t->R, t->use_med, t->block_raw, t->group);
}

static int do_trace(int argc, char **argv)
{
    /* -t pred flags block source line [count] */
    if (argc < 7)
        return 2;
    pin_codec_cfg cfg = {(uint8_t)strtoul(argv[2], 0, 0), (uint8_t)strtoul(argv[3], 0, 0),
                         (uint8_t)strtoul(argv[4], 0, 0)};
    const char *src = argv[5];
    unsigned line = (unsigned)strtoul(argv[6], 0, 0), count = argc > 7 ? (unsigned)strtoul(argv[7], 0, 0) : 1;
    static sy_pic pic;
    uint8_t Y[625][864], C[625][864];
    sy_make(&pic, 1);
    sy_bandlimit_vhs(&pic);
    for (unsigned l = 0; l < 625; l++)
        sy_raw_line(&pic, (int)l, Y[l], C[l]);
    const uint8_t (*lane)[864] = strcmp(src, "synth-c") == 0 ? (const uint8_t (*)[864])C : (const uint8_t (*)[864])Y;
    printf("# pin_codec trace: pred %u flags 0x%02x block %u, source %s (synthetic), lines %u..%u\n"
           "# i,x,p,cls,ctx,k,z,A,R,use_med,block_raw,group; then the coded bytes in hex\n",
           cfg.pred, cfg.flags, cfg.block_code, src, line, line + count - 1);
    for (unsigned l = line; l < line + count && l < 625; l++) {
        uint8_t out[2000];
        size_t len;
        const uint8_t *prev = l ? lane[l - 1] : NULL;
        int rc = pin_codec_encode_trace(&cfg, lane[l], 864, prev, out, sizeof out, &len, trace_cb, NULL);
        if (rc) {
            fprintf(stderr, "encode: %s\n", pin_codec_strerror(rc));
            return 1;
        }
        printf("# line %u: %zu bytes\n", l, len);
        for (size_t i = 0; i < len; i++)
            printf("%02x%s", out[i], (i % 32 == 31 || i == len - 1) ? "\n" : "");
    }
    return 0;
}

/* -w FILE [frames] [yodd]: synthetic raw S-Video as rawcap / the acap raw stimulus writes it (pairs
 * of C, Y with yodd = 1, the default; Y, C with 0), 625 lines of 864 pairs per frame */
static int do_write(int argc, char **argv)
{
    if (argc < 3)
        return 2;
    unsigned frames = argc > 3 ? (unsigned)strtoul(argv[3], 0, 0) : 1;
    unsigned yodd = argc > 4 ? (unsigned)strtoul(argv[4], 0, 0) : 1;
    FILE *f = fopen(argv[2], "wb");
    if (!f)
        return 1;
    static sy_pic pic;
    uint8_t y[864], c[864], pr[2 * 864];
    for (unsigned fr = 0; fr < frames; fr++) {
        sy_make(&pic, 1 + fr);
        sy_bandlimit_vhs(&pic);
        for (unsigned l = 0; l < 625; l++) {
            sy_raw_line(&pic, (int)l, y, c);
            for (unsigned i = 0; i < 864; i++) {
                pr[2 * i + yodd] = y[i];
                pr[2 * i + (yodd ^ 1)] = c[i];
            }
            fwrite(pr, 1, sizeof pr, f);
        }
    }
    fclose(f);
    return 0;
}

int main(int argc, char **argv)
{
    unsigned frames = 2;
    const char *only = NULL;
    if (argc > 1 && strcmp(argv[1], "-t") == 0)
        return do_trace(argc, argv);
    if (argc > 1 && strcmp(argv[1], "-w") == 0)
        return do_write(argc, argv);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-f") && i + 1 < argc)
            frames = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "-s") && i + 1 < argc)
            only = argv[++i];
        else if (!strcmp(argv[i], "-q"))
            g_quiet = 1;
        else if (!strcmp(argv[i], "-c") && i + 1 < argc)
            g_chunk = (unsigned)atoi(argv[++i]);
    }
    printf("pin_codec bench: %u frame(s) per source, captures in %s, chunk %u\n", frames, capdir(), g_chunk);
    printf("pair = Y + C lanes, raw 16 bits; 2-D configurations code the first line 1-D\n");

    /* raw S-Video */
    for (unsigned s = 0; s < NC(g_raw); s++) {
        const rawsrc *R = &g_raw[s];
        if (only && !strstr(R->name, only))
            continue;
        unsigned nl = frames * (R->ntsc ? 525 : 625);
        uint8_t *ev, *od;
        if (load_raw(R->path, R->frac, R->W, nl, &ev, &od)) {
            printf("\n(skipped %s: %s not found)\n", R->name, R->path);
            continue;
        }
        char ny[128], nc[128];
        snprintf(ny, sizeof ny, "%s: Y", R->name);
        snprintf(nc, sizeof nc, "%s: C", R->name);
        lane_t ly = {ny, R->W, nl, 0, R->yodd ? od : ev}, lc = {nc, R->W, nl, 0, R->yodd ? ev : od};
        double by = table(&ly, cfg_svy, NC(cfg_svy), 6);
        double bc = R->ntsc ? table(&lc, cfg_svc_ntsc, NC(cfg_svc_ntsc), 1)
                            : table(&lc, cfg_svc_pal, NC(cfg_svc_pal), 1);
        printf("  -> pair, recommended: %.2f + %.2f = %.2f bits of 16: %.2fx, %.1f MB/s at 27 MS/s\n",
               by, bc, by + bc, 16 / (by + bc), 13.5 * (by + bc) / 8);
        free(ev);
        free(od);
    }

    /* composite */
    if (!only || strstr("composite", only)) {
        uint8_t *ev, *od;
        if (load_raw(VT "comp-locked.u8", 0.5, 864, frames * 625, &ev, &od) == 0) {
            lane_t l = {"composite (comp-locked, 13.5 MS/s)", 864, frames * 625, 0, ev, 864};
            double b = table(&l, cfg_cvbs, NC(cfg_cvbs), 4);
            printf("  -> composite recommended %.2f b: %.2fx of 8 bits, %.1f MB/s at 13.5 MS/s\n", b,
                   8 / b, 13.5 * b / 8);
            free(ev);
            free(od);
        } else {
            printf("\n(skipped composite)\n");
        }
    }

    /* BT.656 / YUY2 from the hardware decoder */
    if (!only || strstr("yuy2 avi", only)) {
        lane_t ly = {"YUY2 Y (hardware decoder AVI, bars)", 0, 0, 0, 0}, lb = {"YUY2 Cb", 0, 0, 0, 0},
               lr = {"YUY2 Cr", 0, 0, 0, 0};
        if (load_avi("marvincapture-GUI-tests/analog-hardware-decoder-0001.avi", 100, frames, &ly, &lb, &lr) == 0) {
            double by = table(&ly, cfg_yuy2_y, NC(cfg_yuy2_y), 5);
            double bb = table(&lb, cfg_yuy2_c, NC(cfg_yuy2_c), 5);
            double br = table(&lr, cfg_yuy2_c, NC(cfg_yuy2_c), 5);
            double bpp = by + (bb + br) / 2;
            printf("  -> YUY2 recommended: %.2f bits per pixel of 16: %.2fx, %.1f MB/s of active PAL\n",
                   bpp, 16 / bpp, 20.7 * bpp / 16);
            free(ly.d);
            free(lb.d);
            free(lr.d);
        } else {
            printf("\n(skipped the YUY2 AVI)\n");
        }
    }

    /* synthetic natural-ish */
    if (!only || strstr("synthetic", only)) {
        static sy_pic pic;
        unsigned nl = frames * 625;
        lane_t ly = {"synthetic raw S-Video Y", 864, nl, 0, malloc((size_t)864 * nl)};
        lane_t lc = {"synthetic raw S-Video C (PAL)", 864, nl, 0, malloc((size_t)864 * nl)};
        lane_t yy = {"synthetic YUY2 Y", 720, frames * 576, 288, malloc((size_t)720 * 576 * frames), 1440};
        lane_t yb = {"synthetic YUY2 Cb", 360, frames * 576, 288, malloc((size_t)360 * 576 * frames), 1440};
        lane_t yr = {"synthetic YUY2 Cr", 360, frames * 576, 288, malloc((size_t)360 * 576 * frames), 1440};
        for (unsigned f = 0; f < frames; f++) {
            sy_make(&pic, 1 + f);
            for (unsigned fl = 0; fl < 2; fl++)
                for (unsigned r = 0; r < 288; r++) {
                    size_t ln = (size_t)f * 576 + fl * 288 + r;
                    sy_yuy2_row(&pic, (int)(2 * r + fl), yy.d + ln * 720, yb.d + ln * 360, yr.d + ln * 360);
                }
            sy_bandlimit_vhs(&pic);
            for (unsigned l = 0; l < 625; l++)
                sy_raw_line(&pic, (int)l, ly.d + ((size_t)f * 625 + l) * 864, lc.d + ((size_t)f * 625 + l) * 864);
        }
        double by = table(&ly, cfg_svy, NC(cfg_svy), 6);
        double bc = table(&lc, cfg_svc_pal, NC(cfg_svc_pal), 1);
        printf("  -> pair, recommended: %.2f + %.2f = %.2f bits of 16: %.2fx\n", by, bc, by + bc,
               16 / (by + bc));
        by = table(&yy, cfg_yuy2_y, NC(cfg_yuy2_y), 5);
        double bb = table(&yb, cfg_yuy2_c, NC(cfg_yuy2_c), 5);
        double br = table(&yr, cfg_yuy2_c, NC(cfg_yuy2_c), 5);
        double bpp = by + (bb + br) / 2;
        printf("  -> YUY2 recommended: %.2f bits per pixel of 16: %.2fx\n", bpp, 16 / bpp);
    }

    printf("\nround trip: %lu configuration runs, %lu with a mismatch\n", g_cfg_runs, g_mismatch_total);
    return g_mismatch_total ? 1 : 0;
}
