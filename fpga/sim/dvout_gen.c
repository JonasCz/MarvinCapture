/* dvout_gen: the host side of tb_dvout (fpga/sim/run_dvout.sh). Builds an IEC 61883 packet stream with
 * the real packetizer (src/playout/pout_cip.c) and frames it with the real OUT record writer
 * (src/engine/marvin_itrec.c), as fw-dv-out does, then writes:
 *   OUTDIR/aplay_out.hex     the OUT byte stream (one byte per line; aplay_fx2_model loads it)
 *   OUTDIR/aplay_chunks.txt  per chunk "EP RELEASE_US" (-1 = at once)
 *   OUTDIR/dvout_expect.txt  "T hex" (the underrun template), then per packet "P n flags len hex(wire bytes)"
 * usage: dvout_gen OUTDIR pal|ntsc|hdv FRAMES CHUNK [STALL_PKT STALL_US [BLANK]]
 *   BLANK: periods of empty packets before the frames (a deck stopped before PLAY: the ring pre-fills
 *   with empties only; 2 PAL periods = 640 empties, more than the 341 the ring holds; review B1).
 *   STALL_PKT -1 = no stall.
 *   With a stall, every chunk that holds a record of packet STALL_PKT or later is released only
 *   STALL_PKT * 125 + STALL_US us after t0 (the bench raises t0 at the context's first cycle), so the
 *   FPGA's ring runs dry for about STALL_US: underruns.
 * The payload is a deterministic pattern (frame and byte index), so a packet sent twice or in the wrong
 * place shows. */
#include "marvin_itrec.h"
#include "pout_cip.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static FILE *fhex, *fchk, *fexp;
static marvin_itrec_writer_t w;
static long n_pkt, stall_pkt = -1, stall_us, blank;
static unsigned long chunks;
static size_t nbytes;

static void on_chunk(void *user, int ep, const uint8_t *data, size_t len)
{
    (void)user;
    for (size_t i = 0; i < len; i++) fprintf(fhex, "%02x\n", data[i]);
    nbytes += len;
    /* n_pkt records are in the stream so far; this chunk holds the end of record n_pkt - 1 or later */
    long rel = (stall_pkt >= 0 && n_pkt > stall_pkt) ? stall_pkt * 125 + stall_us : -1;
    fprintf(fchk, "%d %ld\n", ep == MARVIN_ITREC_EP_A ? 0 : 1, rel);
    chunks++;
}

static int on_pkt(void *user, const uint8_t *pkt, unsigned len)
{
    (void)user;
    uint8_t nd = 0;
    marvin_itrec_cip_next_dbc(pkt, len, &nd);
    fprintf(fexp, "P %ld %02x %u ", n_pkt, nd, len);
    for (unsigned i = 0; i < len; i++) fprintf(fexp, "%02x", pkt[i]);
    fprintf(fexp, "\n");
    n_pkt++;
    return marvin_itrec_add_packet(&w, pkt, len) != 0;
}

int main(int argc, char **argv)
{
    if (argc < 5) { fprintf(stderr, "usage: dvout_gen OUTDIR pal|ntsc|hdv FRAMES CHUNK [STALL_PKT STALL_US]\n"); return 2; }
    char p[1024];
    const char *kind = argv[2];
    int frames = atoi(argv[3]);
    int chunk = atoi(argv[4]);
    if (argc >= 7) { stall_pkt = atol(argv[5]); stall_us = atol(argv[6]); }
    if (argc >= 8) blank = atol(argv[7]);
    snprintf(p, sizeof p, "%s/aplay_out.hex", argv[1]); fhex = fopen(p, "w");
    snprintf(p, sizeof p, "%s/aplay_chunks.txt", argv[1]); fchk = fopen(p, "w");
    snprintf(p, sizeof p, "%s/dvout_expect.txt", argv[1]); fexp = fopen(p, "w");
    if (!fhex || !fchk || !fexp) { perror("dvout_gen"); return 1; }

    marvin_itrec_config_t cfg;
    marvin_itrec_config_default(&cfg);
    cfg.chunk_packets = chunk;
    cfg.on_chunk = on_chunk;
    if (marvin_itrec_init(&w, &cfg) != 0) { fprintf(stderr, "dvout_gen: writer init\n"); return 1; }

    int hdv = !strcmp(kind, "hdv"), pal = strcmp(kind, "ntsc") != 0;
    pout_cip_t c;
    pout_cip_init(&c, hdv ? POUT_CIP_HDV : POUT_CIP_DV, pal, 0);
    pout_cip_set_cycle(&c, 0);

    /* the template: the CIP of an empty packet of this format (pout_cip's own empty packet, DBC 0) */
    uint8_t cip[8] = { 0 }, t[8];
    if (hdv) { cip[1] = 0x06; cip[2] = 0xc4; cip[4] = 0xa0; }
    else { cip[1] = 0x78; cip[4] = 0x80; cip[5] = pal ? 0x80 : 0x00; cip[6] = 0xff; cip[7] = 0xff; }
    if (marvin_itrec_cip_template(cip, 8, t) != 0 || marvin_itrec_add_template(&w, t) != 0) return 1;
    fprintf(fexp, "T ");
    for (int i = 0; i < 8; i++) fprintf(fexp, "%02x", t[i]);
    fprintf(fexp, "\n");

    for (long b = 0; b < blank; b++)
        if (pout_cip_blank(&c, on_pkt, NULL) < 0) { fprintf(stderr, "dvout_gen: blank\n"); return 1; }
    static uint8_t buf[POUT_CIP_DV_FRAME_PAL];
    for (int f = 0; f < frames; f++) {
        /* HDV: about 25 Mb/s = 166 TS packets per 40 ms period (at most 3 per cycle) */
        size_t len = hdv ? (pal ? 166u : 139u) * POUT_CIP_TS_PACKET : pal ? POUT_CIP_DV_FRAME_PAL : POUT_CIP_DV_FRAME_NTSC;
        for (size_t i = 0; i < len; i++) buf[i] = (uint8_t)(i * 7 + (size_t)f * 13 + (i >> 8));
        if (hdv) for (size_t i = 0; i < len; i += POUT_CIP_TS_PACKET) buf[i] = 0x47;
        if (pout_cip_frame(&c, buf, len, on_pkt, NULL) < 0) { fprintf(stderr, "dvout_gen: packetizer\n"); return 1; }
    }
    marvin_itrec_flush(&w);
    fclose(fhex); fclose(fchk); fclose(fexp);
    fprintf(stderr, "dvout_gen: %s, %d frames, %ld packets, %zu bytes, %lu chunks of %d packets%s, %ld blank periods\n", kind, frames, n_pkt,
            nbytes, chunks, chunk, stall_pkt >= 0 ? " (stall)" : "", blank);
    marvin_itrec_free(&w);
    return 0;
}
