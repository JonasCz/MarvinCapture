/* aplay_gen: builds the host OUT stream for tb_aplay with the real host writer (src/engine/marvin_aplay.c),
 * so the bench checks the HDL against the host code. Simulation tool, not part of the app.
 *
 *   aplay_gen OUTDIR CHUNK_PACKETS [VCODE [NTSC]]
 *
 * VCODE (default 1): the writer's lossless video coding on (marvin_aplay_vcode: 1-D / 2-D coded lines, raw
 * when coding does not pay, short lines raw); 0: every line raw. NTSC 1: the same scenario on the NTSC
 * timeline (525 lines, 63.56 us; content lines 23-30 and 285-292, the stall from line 285).
 *
 * Scenario (PAL, TL = frame * 625 + line - 1): a line record for EVERY TL from 0 to 4 frames; each
 * carries the line's audio (A(TL+1) - A(TL) = 3 or 4 samples, marvin_aplay_sample_index), video only on
 * the content-window lines 23-30 and 336-343 (16 lines per frame), all other lines are audio-only.
 *   frame 0: all lines
 *   frame 1: line 26 left out (no record: an "early" repeat, silence filled for its audio), line 28
 *            short (200 bytes), lines 400..410 left out (underrun + silence fill on non-content lines)
 *   frame 2: the records from line 336 on sit behind a host stall (released at TL(2, 343) * 64 us +
 *            2 ms): those lines arrive late (dropped, underrun repeats, silence fill)
 *   frame 3: all lines, on time; four content lines as hand-made records (marvin_aplay_add_raw): line 24
 *            coded 1-D and cut short (the image shows what decodes, the rest black), line 25 coded
 *            1-D with 37 extra bytes (ignored), line 27 coding 3 with 1440 bytes (black), line 29
 *            coding 1 without video bytes (black)
 *   then: one more line record whose magic is corrupted (sticky framing error, code 1)
 * Content: line bytes 0..3 = 0x20 + (TL >> 7k & 0x7f), byte j >= 4 = content(TL, j) (five variants by
 * (TL / 4) % 5, so the coder sees hard, flat, smooth, noise-like lines and runs of nearly equal
 * lines (2-D); tb_aplay.v has the same function);
 * audio sample n (global index): L = ((n*37 + 11) & 0x7fff) | 1, R = ((n*91 + 1234) & 0x7fff) | 1.
 *
 * Outputs in OUTDIR: aplay_out.hex (one byte per line, all chunks), aplay_chunks.txt ("ep release_us"
 * per chunk, release -1 = at once, else microseconds after TL 0), aplay_sent.txt ("L tl n_pixels kind
 * n_samples first_sample" per record, kind 0 normal, 1 behind the stall and due before its release
 * (late), 3 due within 3 ms after the release (late or not: the backlog is still being read), 2 the
 * corrupted one, 4 on time and shown black; first_sample = A(tl)). */
#include "marvin_aplay.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static FILE *fhex, *fchk, *fsent;
static long release_us = -1;
static size_t nbytes;

static void on_chunk(void *user, int ep, const uint8_t *data, size_t len)
{
    (void)user;
    for (size_t i = 0; i < len; i++) fprintf(fhex, "%02x\n", data[i]);
    nbytes += len;
    fprintf(fchk, "%d %ld\n", ep, release_us);
}

static uint16_t aud_l(uint32_t n) { return (uint16_t)(((n * 37u + 11u) & 0x7fffu) | 1u); }
static uint16_t aud_r(uint32_t n) { return (uint16_t)(((n * 91u + 1234u) & 0x7fffu) | 1u); }

/* video byte j >= 4 of line tl (tb_aplay.v exp_b) */
static uint8_t content(uint32_t tl, unsigned j)
{
    switch ((tl >> 2) % 5u) {
    case 0: return (uint8_t)(1 + (tl * 7u + j * 13u) % 253u);              /* steep: barely codable */
    case 1: return (uint8_t)(1 + (tl * 7u + (j >> 4) * 13u) % 253u);       /* flat runs of 16 */
    case 2: return (uint8_t)(1 + (tl * 3u + j) % 253u);                    /* smooth ramp */
    case 3: return (uint8_t)(1 + (j * j * 31u + tl * 17u) % 253u);         /* noise-like: raw */
    default: return (uint8_t)(1 + ((tl >> 3) * 5u + j * 13u) % 253u);      /* the line above again: 2-D */
    }
}

static int g_ntsc;

static void line(marvin_aplay_writer_t *w, uint32_t tl, size_t n, int kind)
{
    uint8_t px[1440];
    int16_t lr[2 * 8];
    uint64_t a = marvin_aplay_sample_index(g_ntsc, tl);
    unsigned ns = marvin_aplay_line_samples(g_ntsc, tl);
    for (unsigned k = 0; k < 4; k++) px[k] = (uint8_t)(0x20 + ((tl >> (7 * k)) & 0x7f));
    for (unsigned j = 4; j < 1440; j++) px[j] = content(tl, j);
    for (unsigned i = 0; i < ns; i++) {
        lr[2 * i] = (int16_t)aud_l((uint32_t)a + i);
        lr[2 * i + 1] = (int16_t)aud_r((uint32_t)a + i);
    }
    marvin_aplay_add_line(w, tl, lr, ns, n ? px : NULL, n);
    fprintf(fsent, "L %u %zu %d %u %llu\n", tl, n, kind, ns, (unsigned long long)a);
}

/* a hand-made line record (frame 3): its audio as line() sends it, flags = coding, video as given */
static void special(marvin_aplay_writer_t *w, uint32_t tl, int which)
{
    uint8_t x[1440], c[1640], pay[6 + 4 * 8 + 1640];
    uint64_t a = marvin_aplay_sample_index(g_ntsc, tl);
    unsigned ns = marvin_aplay_line_samples(g_ntsc, tl), i;
    size_t vl = 0, n = 0;
    int coding = 1, kind = 0;
    for (unsigned k = 0; k < 4; k++) x[k] = (uint8_t)(0x20 + ((tl >> (7 * k)) & 0x7f));
    for (unsigned j = 4; j < 1440; j++) x[j] = content(tl, j);
    static uint8_t zero[1440];
    size_t full = marvin_aplay_venc_code(x, zero, MARVIN_APLAY_VC_1D, c, sizeof c);
    if (which == 0) {                    /* cut short: the decoded prefix, then black */
        marvin_aplay_vdec_t d;
        uint8_t out[1440];
        memset(&d, 0, sizeof d);
        vl = full / 2;
        for (;;) {
            n = marvin_aplay_vdec_line(&d, MARVIN_APLAY_VC_1D, c, vl, out);
            /* the bench counts matching bytes: the first black byte must not match the content */
            if (n >= 4 && n < 1440 && x[n] != ((n & 1) ? 0x10 : 0x80)) break;
            vl--;
        }
    } else if (which == 1) {             /* extra bytes after the line */
        for (i = 0; i < 37; i++) c[full + i] = (uint8_t)(i * 71 + 5);
        vl = full + 37;
        n = 1440;
    } else if (which == 2) {             /* coding 3 (reserved): black */
        memcpy(c, x, 1440);
        vl = 1440; coding = 3; kind = 4;
    } else {                             /* coded, but no video bytes: black */
        vl = 0; kind = 4;
    }
    pay[0] = (uint8_t)tl; pay[1] = (uint8_t)(tl >> 8); pay[2] = (uint8_t)(tl >> 16); pay[3] = (uint8_t)(tl >> 24);
    pay[4] = (uint8_t)ns; pay[5] = (uint8_t)coding;
    for (i = 0; i < ns; i++) {
        uint16_t l = aud_l((uint32_t)a + i), r = aud_r((uint32_t)a + i);
        pay[6 + 4 * i] = (uint8_t)l; pay[7 + 4 * i] = (uint8_t)(l >> 8);
        pay[8 + 4 * i] = (uint8_t)r; pay[9 + 4 * i] = (uint8_t)(r >> 8);
    }
    memcpy(pay + 6 + 4 * ns, c, vl);
    marvin_aplay_add_raw(w, MARVIN_APLAY_TAG_LINE, pay, 6 + 4 * ns + vl);
    fprintf(fsent, "L %u %zu %d %u %llu\n", tl, n, kind, ns, (unsigned long long)a);
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: aplay_gen OUTDIR CHUNK_PACKETS [VCODE [NTSC]]\n"); return 2; }
    g_ntsc = argc > 4 ? atoi(argv[4]) : 0;
    char p[1024];
    snprintf(p, sizeof p, "%s/aplay_out.hex", argv[1]); fhex = fopen(p, "w");
    snprintf(p, sizeof p, "%s/aplay_chunks.txt", argv[1]); fchk = fopen(p, "w");
    snprintf(p, sizeof p, "%s/aplay_sent.txt", argv[1]); fsent = fopen(p, "w");
    if (!fhex || !fchk || !fsent) { perror("open"); return 2; }

    marvin_aplay_config_t cfg;
    marvin_aplay_config_default(&cfg);
    cfg.chunk_packets = atoi(argv[2]);
    cfg.on_chunk = on_chunk;
    cfg.vcode = argc > 3 ? atoi(argv[3]) : 1;
    marvin_aplay_writer_t w;
    if (marvin_aplay_init(&w, &cfg) != 0) return 2;

    /* Every line of 4 frames in timeline order (lines at TL * line time). */
    const uint32_t lpf = marvin_aplay_lpf(g_ntsc), f2 = g_ntsc ? 285 : 336;
    const double lus = g_ntsc ? 1716.0 / 27.0 : 64.0;
    int stalled = 0;
    for (uint32_t tl = 0; tl < 4 * lpf; tl++) {
        uint32_t f = tl / lpf, l = tl % lpf + 1;
        int content = (l >= 23 && l <= 30) || (l >= f2 && l <= f2 + 7);
        if (!stalled && tl == marvin_aplay_tl(g_ntsc, 2, f2)) {
            marvin_aplay_flush(&w);
            /* TL(2, f2 + 7) starts at that many line times after TL 0; + 2 ms */
            release_us = (long)((2 * lpf + f2 + 6) * lus) + 2000;
            stalled = 1;
        }
        if (f == 1 && (l == 26 || (l >= 400 && l <= 410))) continue;
        if (f == 3 && (l == 24 || l == 25 || l == 27 || l == 29)) {
            special(&w, tl, l == 24 ? 0 : l == 25 ? 1 : l == 27 ? 2 : 3);
            continue;
        }
        double t = tl * lus;
        line(&w, tl, content ? ((f == 1 && l == 28) ? 200 : 1440) : 0,
             !stalled ? 0 : t < release_us ? 1 : t < release_us + 3000 ? 3 : 0);
    }
    marvin_aplay_flush(&w);
    size_t corrupt_at = nbytes;          /* the next record starts on a chunk boundary */
    line(&w, marvin_aplay_tl(g_ntsc, 5, 23), 1440, 2);
    marvin_aplay_flush(&w);
    /* corrupt the magic of that record (one "xx\n" line per byte in the hex file) */
    fflush(fhex);
    fseek(fhex, (long)(corrupt_at * 3), SEEK_SET);
    fprintf(fhex, "%02x\n", 0xa5 ^ 0x5a);
    fseek(fhex, 0, SEEK_END);
    fprintf(stderr, "aplay_gen: %zu bytes, %llu chunks; video lines raw %llu, 1-D %llu, 2-D %llu, %llu -> %llu bytes\n",
            nbytes, (unsigned long long)w.chunks, (unsigned long long)w.venc.lines_raw,
            (unsigned long long)w.venc.lines_1d, (unsigned long long)w.venc.lines_2d,
            (unsigned long long)w.venc.bytes_video, (unsigned long long)w.venc.bytes_coded);
    marvin_aplay_free(&w);
    fclose(fhex); fclose(fchk); fclose(fsent);
    return 0;
}
