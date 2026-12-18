/* aplay_gen: builds the host OUT stream for tb_aplay with the real host writer (src/engine/pin_aplay.c),
 * so the bench checks the HDL against the host code. Simulation tool, not part of the app.
 *
 *   aplay_gen OUTDIR CHUNK_PACKETS
 *
 * Scenario (PAL, TL = frame * 625 + line - 1): a line record for EVERY TL from 0 to 4 frames; each
 * carries the line's audio (A(TL+1) - A(TL) = 3 or 4 samples, pin_aplay_sample_index), video only on
 * the content-window lines 23-30 and 336-343 (16 lines per frame), all other lines are audio-only.
 *   frame 0: all lines
 *   frame 1: line 26 left out (no record: an "early" repeat, silence filled for its audio), line 28
 *            short (200 bytes), lines 400..410 left out (underrun + silence fill on non-content lines)
 *   frame 2: the records from line 336 on sit behind a host stall (released at TL(2, 343) * 64 us +
 *            2 ms): those lines arrive late (dropped, underrun repeats, silence fill)
 *   frame 3: all lines, on time
 *   then: one more line record whose magic is corrupted (sticky framing error, code 1)
 * Content: line bytes 0..3 = 0x20 + (TL >> 7k & 0x7f), byte j >= 4 = 1 + (TL*7 + j*13) % 253;
 * audio sample n (global index): L = ((n*37 + 11) & 0x7fff) | 1, R = ((n*91 + 1234) & 0x7fff) | 1.
 *
 * Outputs in OUTDIR: aplay_out.hex (one byte per line, all chunks), aplay_chunks.txt ("ep release_us"
 * per chunk, release -1 = at once, else microseconds after TL 0), aplay_sent.txt ("L tl n_pixels kind
 * n_samples first_sample" per record, kind 0 normal, 1 behind the stall and due before its release
 * (late), 3 due within 3 ms after the release (late or not: the backlog is still being read), 2 the
 * corrupted one; first_sample = A(tl)). */
#include "pin_aplay.h"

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

static void line(pin_aplay_writer_t *w, uint32_t tl, size_t n, int kind)
{
    uint8_t px[1440];
    int16_t lr[2 * 8];
    uint64_t a = pin_aplay_sample_index(0, tl);
    unsigned ns = pin_aplay_line_samples(0, tl);
    for (unsigned k = 0; k < 4; k++) px[k] = (uint8_t)(0x20 + ((tl >> (7 * k)) & 0x7f));
    for (unsigned j = 4; j < 1440; j++) px[j] = (uint8_t)(1 + (tl * 7u + j * 13u) % 253u);
    for (unsigned i = 0; i < ns; i++) {
        lr[2 * i] = (int16_t)aud_l((uint32_t)a + i);
        lr[2 * i + 1] = (int16_t)aud_r((uint32_t)a + i);
    }
    pin_aplay_add_line(w, tl, lr, ns, n ? px : NULL, n);
    fprintf(fsent, "L %u %zu %d %u %llu\n", tl, n, kind, ns, (unsigned long long)a);
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: aplay_gen OUTDIR CHUNK_PACKETS\n"); return 2; }
    char p[1024];
    snprintf(p, sizeof p, "%s/aplay_out.hex", argv[1]); fhex = fopen(p, "w");
    snprintf(p, sizeof p, "%s/aplay_chunks.txt", argv[1]); fchk = fopen(p, "w");
    snprintf(p, sizeof p, "%s/aplay_sent.txt", argv[1]); fsent = fopen(p, "w");
    if (!fhex || !fchk || !fsent) { perror("open"); return 2; }

    pin_aplay_config_t cfg;
    pin_aplay_config_default(&cfg);
    cfg.chunk_packets = atoi(argv[2]);
    cfg.on_chunk = on_chunk;
    pin_aplay_writer_t w;
    if (pin_aplay_init(&w, &cfg) != 0) return 2;

    /* Every line of 4 frames in timeline order (lines at TL * 64 us). */
    int stalled = 0;
    for (uint32_t tl = 0; tl < 4 * 625; tl++) {
        uint32_t f = tl / 625, l = tl % 625 + 1;
        int content = (l >= 23 && l <= 30) || (l >= 336 && l <= 343);
        if (!stalled && tl == pin_aplay_tl(0, 2, 336)) {
            pin_aplay_flush(&w);
            /* TL(2, 343) starts at (2*625 + 342) * 64 us after TL 0; + 2 ms */
            release_us = (long)(2 * 625 + 342) * 64 + 2000;
            stalled = 1;
        }
        if (f == 1 && (l == 26 || (l >= 400 && l <= 410))) continue;
        line(&w, tl, content ? ((f == 1 && l == 28) ? 200 : 1440) : 0,
             !stalled ? 0 : (long)tl * 64 < release_us ? 1 : (long)tl * 64 < release_us + 3000 ? 3 : 0);
    }
    pin_aplay_flush(&w);
    size_t corrupt_at = nbytes;          /* the next record starts on a chunk boundary */
    line(&w, pin_aplay_tl(0, 5, 23), 1440, 2);
    pin_aplay_flush(&w);
    /* corrupt the magic of that record (one "xx\n" line per byte in the hex file) */
    fflush(fhex);
    fseek(fhex, (long)(corrupt_at * 3), SEEK_SET);
    fprintf(fhex, "%02x\n", 0xa5 ^ 0x5a);
    fseek(fhex, 0, SEEK_END);
    fprintf(stderr, "aplay_gen: %zu bytes, %llu chunks\n", nbytes, (unsigned long long)w.chunks);
    pin_aplay_free(&w);
    fclose(fhex); fclose(fchk); fclose(fsent);
    return 0;
}
