/* aplay_gen: builds the host OUT stream for tb_aplay with the real host writer (src/engine/pin_aplay.c),
 * so the bench checks the HDL against the host code. Simulation tool, not part of the app.
 *
 *   aplay_gen OUTDIR CHUNK_PACKETS
 *
 * Scenario (PAL, content window 23-30 / 336-343 = 16 lines per frame, TL = frame * 625 + line - 1):
 *   audio: records of 192 samples, sent in timeline order with the lines (see the loop)
 *   frame 0: all lines and audio
 *   frame 1: line 26 left out (an "early" repeat), line 28 short (200 bytes), the audio of the second
 *            half of the frame left out (960 frames of silence)
 *   frame 2: field-2 lines and everything after them sit behind a host stall (released at
 *            TL(2, 343) + 2 ms): those lines arrive late (dropped, underrun repeats), audio records
 *            of that time are late (discarded, then silence)
 *   frame 3: all lines and audio, on time
 *   then: one more line record whose magic is corrupted (sticky framing error, code 1)
 * Content: line bytes 0..3 = 0x20 + (TL >> 7k & 0x7f), byte j >= 4 = 1 + (TL*7 + j*13) % 253;
 * audio sample n: L = ((n*37 + 11) & 0x7fff) | 1, R = ((n*91 + 1234) & 0x7fff) | 1.
 *
 * Outputs in OUTDIR: aplay_out.hex (one byte per line, all chunks), aplay_chunks.txt ("ep release_us"
 * per chunk, release -1 = at once, else microseconds after TL 0), aplay_sent.txt ("L tl n kind" with
 * kind 0 normal, 1 behind the stall and due before its release (late); "A first k kind"). */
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
    for (unsigned k = 0; k < 4; k++) px[k] = (uint8_t)(0x20 + ((tl >> (7 * k)) & 0x7f));
    for (unsigned j = 4; j < 1440; j++) px[j] = (uint8_t)(1 + (tl * 7u + j * 13u) % 253u);
    pin_aplay_add_line(w, tl, px, n);
    fprintf(fsent, "L %u %zu %d\n", tl, n, kind);
}

static void audio(pin_aplay_writer_t *w, uint32_t first, size_t k, int kind)
{
    int16_t lr[2 * 1022];
    for (size_t i = 0; i < k; i++) {
        lr[2 * i] = (int16_t)aud_l(first + (uint32_t)i);
        lr[2 * i + 1] = (int16_t)aud_r(first + (uint32_t)i);
    }
    pin_aplay_add_audio(w, first, lr, k);
    fprintf(fsent, "A %u %zu %d\n", first, k, kind);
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

    /* Events in timeline order: lines at TL * 64 us, audio records of AREC samples at first / 48 kHz,
     * an audio record goes out before the lines that play after its first sample (the FPGA's audio
     * FIFO holds 255 samples, so audio must not run ahead of the video by more than that; the
     * parser waits on a full audio FIFO and the lines behind it wait too). */
    const unsigned AREC = 192;
    const unsigned l1[2] = {23, 336};
    uint32_t next_a = 0;
    int stalled = 0;
    for (uint32_t f = 0; f < 4; f++) {
        for (int fld = 0; fld < 2; fld++) {
            for (unsigned l = l1[fld]; l < l1[fld] + 8; l++) {
                uint32_t tl = pin_aplay_tl(0, f, l);
                if (!stalled && f == 2 && fld == 1) {
                    pin_aplay_flush(&w);
                    /* TL(2, 343) starts at (2*625 + 342) * 64 us after TL 0; + 2 ms */
                    release_us = (long)(2 * 625 + 342) * 64 + 2000;
                    stalled = 1;
                }
                /* audio up to 1 ms past this line (its samples are needed before the next line) */
                while ((uint64_t)next_a * 1000 < ((uint64_t)tl * 64 + 1000) * 48 && next_a < 4 * 1920) {
                    /* frame 1, second half: left out (silence) */
                    /* kind 1: behind the stall and due before its release (+1 ms of margin): may be late */
                    if (!(next_a >= 2880 && next_a < 3840))
                        audio(&w, next_a, AREC, (stalled && (long)next_a * 1000 / 48 < release_us + 1000) ? 1 : 0);
                    next_a += AREC;
                }
                if (f == 1 && l == 26) continue;
                line(&w, tl, (f == 1 && l == 28) ? 200 : 1440, (stalled && (long)tl * 64 < release_us) ? 1 : 0);
            }
        }
    }
    while (next_a < 4 * 1920) { audio(&w, next_a, AREC, 1); next_a += AREC; }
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
