/* aplay_dec_gen: stimulus for tb_aplay_dec.v (the aplay line decoder alone) from the host encoder and
 * the C model of the decoder (src/engine/marvin_aplay_vcode.c). Simulation tool, not part of the app.
 *
 *   aplay_dec_gen OUTDIR NLINES SEED
 *
 * A stream of video lines of mixed content (noise, flat, bars, ramps, smooth noisy, extremes 00/FF,
 * sparse spikes), each coded by the encoder as the writer would (raw / 1-D / 2-D), and as records:
 * some raw lines are short, some coded records are cut short (the decoder keeps what it could decode)
 * or carry extra bytes after the line (ignored). The expected bytes come from the decoder model, so a
 * cut record also checks the reference line the next 2-D line reads. Also records of random bytes and
 * random length sent as coding 1 / 2 (the model is normative for any input, not only the encoder's),
 * and aborted records (the bench asserts clr, as a stream reset would, halfway through: nothing is
 * compared, then a full raw line resynchronises the reference).
 * Outputs: dec_rec.hex (record bytes, one per line), dec_desc.hex (3 words per record: coding (b8:
 * abort with clr after half the bytes), length, expected decoded count), dec_exp.hex (expected decoded bytes of the coded records). */
#include "marvin_aplay_vcode.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t rng;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

static void gen(unsigned kind, unsigned row, uint8_t *x)
{
    for (unsigned i = 0; i < 1440; i++) {
        unsigned px = i / 2, lane = i & 3;
        switch (kind) {
        case 0: x[i] = (uint8_t)rnd(); break;
        case 1: x[i] = (lane & 1) ? 16 : 128; break;
        case 2: { static const uint8_t b[8] = { 180, 162, 131, 112, 84, 65, 35, 16 };
                  x[i] = (lane & 1) ? b[(i / 180) & 7] : (uint8_t)(44 + 20 * ((i / 180) & 7) + lane); break; }
        case 3: x[i] = (lane & 1) ? (uint8_t)(16 + px * 219 / 720) : 128; break;
        case 4: x[i] = (uint8_t)((lane & 1) ? 60 + (px * 3 + row * 2) % 140 + rnd() % 5
                                           : 108 + (px + row) % 40 + rnd() % 3); break;
        case 5: x[i] = (rnd() & 1) ? 0 : 255; break;
        case 6: x[i] = (rnd() % 40 == 0) ? (uint8_t)rnd() : (uint8_t)((lane & 1) ? 100 : 128); break;
        default: x[i] = (uint8_t)((lane & 1) ? px + row * 3 : 128 + ((px >> 3) & 15)); break;
        }
    }
}

int main(int argc, char **argv)
{
    if (argc < 4) { fprintf(stderr, "usage: aplay_dec_gen OUTDIR NLINES SEED\n"); return 2; }
    char p[1024];
    unsigned nl = (unsigned)atoi(argv[2]);
    rng = (uint32_t)strtoul(argv[3], NULL, 0) | 1u;
    snprintf(p, sizeof p, "%s/dec_rec.hex", argv[1]); FILE *fr = fopen(p, "w");
    snprintf(p, sizeof p, "%s/dec_desc.hex", argv[1]); FILE *fd = fopen(p, "w");
    snprintf(p, sizeof p, "%s/dec_exp.hex", argv[1]); FILE *fe = fopen(p, "w");
    if (!fr || !fd || !fe) { perror("open"); return 2; }
    marvin_aplay_venc_t e;
    marvin_aplay_vdec_t d;
    memset(&e, 0, sizeof e);
    e.allow_2d = 1;
    marvin_aplay_venc_reset(&e);
    memset(d.ref, 0x55, sizeof d.ref);    /* the bench clears the HDL's REF to 0x55 too */
    unsigned long nbytes = 0, nexp = 0, ncut = 0, nextra = 0, nrand = 0, nabort = 0, nc[3] = { 0, 0, 0 };
    for (unsigned r = 0; r < nl; r++) {
        uint8_t x[1440], c[1640], out[1440];
        size_t n = 1440, len, exp = 0;
        int coding;
        unsigned sp = rnd() % 23;
        if (sp == 0) {                         /* random bytes as a coded record */
            coding = 1 + (int)(rnd() % 2);
            len = 1 + rnd() % 1600;
            for (size_t i = 0; i < len; i++) c[i] = (uint8_t)rnd();
            exp = marvin_aplay_vdec_line(&d, coding, c, len, out);
            for (size_t i = 0; i < exp; i++) fprintf(fe, "%02x\n", out[i]);
            for (size_t i = 0; i < len; i++) fprintf(fr, "%02x\n", c[i]);
            nexp += exp; nbytes += len; nrand++;
            fprintf(fd, "%08x\n%08x\n%08x\n", (unsigned)coding, (unsigned)len, (unsigned)exp);
            continue;
        }
        if (sp == 1) {                         /* aborted coded record, then a full raw line */
            gen(rnd() % 8, r, x);
            len = marvin_aplay_venc_code(x, d.ref, 1 + (int)(rnd() % 2), c, sizeof c);
            coding = 1 + (int)(rnd() % 2);
            for (size_t i = 0; i < len; i++) fprintf(fr, "%02x\n", c[i]);
            nbytes += len; nabort++;
            fprintf(fd, "%08x\n%08x\n%08x\n", 0x100u | (unsigned)coding, (unsigned)len, 0u);
            gen(rnd() % 8, r, x);
            for (size_t i = 0; i < 1440; i++) x[i] = x[i] == 0 ? 1 : x[i] == 255 ? 254 : x[i];
            marvin_aplay_vdec_raw(&d, x, 1440);
            marvin_aplay_venc_reset(&e);       /* the writer resets with the stream */
            for (size_t i = 0; i < 1440; i++) fprintf(fr, "%02x\n", x[i]);
            nbytes += 1440;
            fprintf(fd, "%08x\n%08x\n%08x\n", 0u, 1440u, 0u);
            continue;
        }
        gen(rnd() % 8, r, x);
        if (rnd() % 17 == 0) n = 1 + rnd() % 1439;
        len = marvin_aplay_venc_line(&e, x, n, c, &coding);
        nc[coding]++;
        if (coding == MARVIN_APLAY_VC_RAW) {
            marvin_aplay_vdec_raw(&d, c, len);
        } else {
            unsigned t = rnd() % 13;
            if (t == 0 && len > 1) { len = 1 + rnd() % (len - 1); ncut++; }        /* cut short */
            else if (t == 1) { unsigned k = 1 + rnd() % 40; for (unsigned i = 0; i < k; i++) c[len + i] = (uint8_t)rnd(); len += k; nextra++; }
            exp = marvin_aplay_vdec_line(&d, coding, c, len, out);
            for (size_t i = 0; i < exp; i++) fprintf(fe, "%02x\n", out[i]);
            nexp += exp;
        }
        for (size_t i = 0; i < len; i++) fprintf(fr, "%02x\n", c[i]);
        nbytes += len;
        fprintf(fd, "%08x\n%08x\n%08x\n", (unsigned)coding, (unsigned)len, (unsigned)exp);
    }
    fprintf(fd, "ffffffff\n");
    fclose(fr); fclose(fd); fclose(fe);
    printf("aplay_dec_gen: %u lines (raw %lu, 1-D %lu, 2-D %lu; %lu cut, %lu with extra bytes; %lu random, %lu aborted),"
           " %lu record bytes, %lu decoded bytes\n", nl, nc[0], nc[1], nc[2], ncut, nextra, nrand, nabort, nbytes, nexp);
    return 0;
}
