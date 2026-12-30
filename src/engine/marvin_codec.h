/* Pinnacle Studio 500-USB open driver
 * Copyright (C) 2026 Jonas Cz.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License
 * for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

/* Lossless line codec of the acap FPGA image, reference model (format version 1).
 *
 * The bit-exact golden model for the FPGA coder and the decoder every host app uses. The exact
 * bitstream is specified in docs/reference/codec.md; this file and that doc must agree.
 *
 * Unit of coding: one LANE-LINE = up to 4095 8-bit samples of one channel of one line (S-Video Y,
 * S-Video C, composite, BT.656 Y / Cb / Cr). Every lane-line is coded on its own: all adaptive
 * state resets at its start. A 2-D predictor also reads the previous line of the same lane (the
 * caller keeps it); 1-D predictors need nothing else, so lanes (Y, C) and 1-D lines decode on
 * independent threads.
 *
 * Layers (each switchable per line by the header, so the FPGA can drop any of them):
 *   predictor   LEFT, MED, or a fixed integer least-squares set (marvin_codec_pred)
 *   context     activity classes (pick the LS weights; with KCLASS also the Rice context),
 *               SWITCH (per-sample MED/LS choice)
 *   entropy     adaptive Rice (exponential-decay mean), per-sample escape (quotient cap),
 *               RUN (groups of zero residuals as one bit), per-block raw escape (hard worst case)
 *
 * Integer only, no division, bounded state. Pure C11, no allocation in encode/decode. */

#ifndef MARVIN_CODEC_H
#define MARVIN_CODEC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_CODEC_VERSION 1u
#define MARVIN_CODEC_MAX_N 4095u /* samples per lane-line */
#define MARVIN_CODEC_HDR_BYTES 4u

/* Predictor ids (header byte 0, b3:0). The weight tables are in marvin_codec.c (and the doc). */
enum marvin_codec_pred {
    MARVIN_CODEC_P_LEFT = 0,      /* x1                                                  1-D */
    MARVIN_CODEC_P_MED = 1,       /* LOCO-I median of x1, a0, aL                         2-D */
    MARVIN_CODEC_P_SV_Y2D = 2,    /* raw S-Video luma, 4 classes, 3 left + 3 above taps  2-D */
    MARVIN_CODEC_P_SV_Y1D = 3,    /* raw S-Video luma, 4 classes, 3 left taps            1-D */
    MARVIN_CODEC_P_SV_C_PAL = 4,  /* raw S-Video chroma PAL, x1..x4 around 128           1-D */
    MARVIN_CODEC_P_SV_C_NTSC = 5, /* raw S-Video chroma NTSC                             1-D */
    MARVIN_CODEC_P_CVBS_2D = 6,   /* raw composite, 4 classes, 7 left + 7 above taps     2-D */
    MARVIN_CODEC_P_CVBS_1D = 7,   /* raw composite, 4 classes, 7 left taps               1-D */
    MARVIN_CODEC_P_YUY2_Y2D = 8,  /* BT.656 Y, 4 classes                                 2-D */
    MARVIN_CODEC_P_YUY2_Y1D = 9,  /* BT.656 Y                                            1-D */
    MARVIN_CODEC_P_YUY2_C2D = 10, /* BT.656 Cb or Cr                                     2-D */
    MARVIN_CODEC_P_YUY2_C1D = 11, /* BT.656 Cb or Cr                                     1-D */
    MARVIN_CODEC_P_COUNT = 12  /* 12..15 reserved */
};

/* Header byte 1 flags. */
#define MARVIN_CODEC_F_REF 0x01u  /* uses the previous line of this lane; must equal "pred is 2-D" */
#define MARVIN_CODEC_F_KCLASS 0x02u /* Rice mean per activity class instead of one */
#define MARVIN_CODEC_F_RUN 0x04u  /* run mode: groups of 2 / 4 zero residuals as one bit */
#define MARVIN_CODEC_F_RESERVED3 0x08u /* 0 in version 1 (was LOCO-I bias: measured worse, dropped) */
#define MARVIN_CODEC_F_SWITCH 0x10u /* per-sample MED / LS switch (2-D LS sets only) */
/* b7:5 = block code: block of 16 << code samples (0..6: 16..1024), 7 = the whole line is raw */
#define MARVIN_CODEC_BLOCK_RAWLINE 7u

typedef struct marvin_codec_cfg {
    uint8_t pred;       /* enum marvin_codec_pred */
    uint8_t flags;      /* MARVIN_CODEC_F_*; REF is set by the encoder itself (from pred) */
    uint8_t block_code; /* 0..6 (block = 16 << code samples), 7 = raw line; default 2 (64) */
} marvin_codec_cfg;
/* cfg.flags b7, encoder only (never in the header): send every block raw (the FPGA coder's
 * escape-only bring-up step). The stream is an ordinary one; the decoder needs nothing. */
#define MARVIN_CODEC_ENC_FORCE_RAW 0x80u

typedef struct marvin_codec_hdr {
    unsigned version, pred, flags, block_code, n, near_;
} marvin_codec_hdr;

enum {
    MARVIN_CODEC_OK = 0,
    MARVIN_CODEC_EINVAL = -1, /* bad arguments, or an unknown / unsupported configuration */
    MARVIN_CODEC_EHDR = -2,   /* header: version, reserved bits, predictor, flags inconsistent */
    MARVIN_CODEC_ENOREF = -3, /* 2-D line but no previous line (or of a different length) */
    MARVIN_CODEC_ECORRUPT = -4, /* impossible code in the bitstream */
    MARVIN_CODEC_ETRUNC = -5, /* the input ended before the line was complete */
    MARVIN_CODEC_ENOSPC = -6  /* output buffer too small */
};

/* 1 if the predictor reads the previous line, 0 if not, -1 for an unknown id. */
int marvin_codec_pred_is_2d(unsigned pred);
const char *marvin_codec_pred_name(unsigned pred);
const char *marvin_codec_strerror(int err);

/* Worst-case coded size of a lane-line of n samples with this block code (header included):
 * 4 + ceil((8n + number of blocks) / 8) bytes; raw line: 4 + n. */
size_t marvin_codec_bound(unsigned n, unsigned block_code);

/* Encode one lane-line. prev = the previous line of the same lane (n samples), needed if pred is
 * 2-D (the encoder then sets REF), ignored otherwise. Returns MARVIN_CODEC_OK and *out_len, or an
 * error. out_cap >= marvin_codec_bound() always suffices. */
int marvin_codec_encode(const marvin_codec_cfg *cfg, const uint8_t *x, unsigned n, const uint8_t *prev,
                        uint8_t *out, size_t out_cap, size_t *out_len);

/* Per-sample trace of the encoder for HDL test benches (golden vectors). */
typedef struct marvin_codec_trace {
    unsigned i;       /* sample index in the line */
    unsigned x;       /* sample */
    int p;            /* prediction, 0..255 */
    unsigned cls;     /* activity class 0..3 (0 without a classifier) */
    unsigned ctx;     /* Rice context (cls with KCLASS, else 0) */
    unsigned k;       /* Rice parameter used */
    unsigned z;       /* zigzag residual 0..255 */
    unsigned A;       /* Rice accumulator of ctx before the update */
    unsigned R;       /* run accumulator before the update (RUN) */
    unsigned use_med; /* SWITCH: 1 if MED was chosen */
    int block_raw;    /* 1 if the sample's block was sent raw */
    unsigned group;   /* RUN: group size starting here (0 = inside a group, 1 = single) */
} marvin_codec_trace;
typedef void (*marvin_codec_trace_fn)(void *user, const marvin_codec_trace *t);
int marvin_codec_encode_trace(const marvin_codec_cfg *cfg, const uint8_t *x, unsigned n,
                              const uint8_t *prev, uint8_t *out, size_t out_cap, size_t *out_len,
                              marvin_codec_trace_fn fn, void *user);

/* Parse and check the 4-byte header. */
int marvin_codec_peek(const uint8_t *in, size_t len, marvin_codec_hdr *h);

/* Check header fields (version, pred, flags incl. REF, block code, n, NEAR) as marvin_codec_peek
 * does; for the headerless functions below, whose caller carries the fields elsewhere. */
int marvin_codec_check_hdr(const marvin_codec_hdr *h);

/* Headerless lane-lines: the bitstream of spec section 2 without the 4-byte header, for record
 * formats that carry predictor, flags, block code and n in a shared header (the acap coded raw
 * record, marvin_acap.h). Same rules and results as the functions with a header; the body is
 * exactly the coded output after those 4 bytes. marvin_codec_body_bound() = marvin_codec_bound() - 4. */
size_t marvin_codec_body_bound(unsigned n, unsigned block_code);
int marvin_codec_encode_body(const marvin_codec_cfg *cfg, const uint8_t *x, unsigned n,
                             const uint8_t *prev, uint8_t *out, size_t out_cap, size_t *out_len,
                             marvin_codec_trace_fn fn, void *user);
/* h: version MARVIN_CODEC_VERSION, pred, flags (REF set exactly for 2-D predictors), block_code, n,
 * near_ 0 (checked with marvin_codec_check_hdr). in / len: the body. Otherwise as marvin_codec_decode. */
int marvin_codec_decode_body(const marvin_codec_hdr *h, const uint8_t *in, size_t len,
                             const uint8_t *prev, unsigned prev_n, uint8_t *out, unsigned out_cap,
                             unsigned *n_out, size_t *consumed);

/* Decode one lane-line. prev / prev_n = the previous decoded line of the same lane (may be NULL
 * when the line is 1-D). Writes hdr.n samples to out (out_cap >= n), sets *n_out = samples
 * decoded exactly (== n on success) and *consumed = bytes used. On an error the samples from
 * *n_out on are set to 0x80. Never reads in[] past len, never writes out[] past out_cap. */
int marvin_codec_decode(const uint8_t *in, size_t len, const uint8_t *prev, unsigned prev_n,
                        uint8_t *out, unsigned out_cap, unsigned *n_out, size_t *consumed);

/* Block-interleaved lanes (spec section 10; the acap FPGA coder's raw records): nlanes lane-lines
 * of the same n and block code, each with its own predictor and flags (RUN not allowed), coded as
 * ONE bitstream: lane 0's block 0, lane 1's block 0, ..., lane 0's block 1, ... (each block exactly
 * as in the lane's own body), zero-padded to a byte at the end only. prev[l]: lane l's previous
 * line (2-D lanes; prev may be NULL if none is 2-D). */
#define MARVIN_CODEC_ILV_MAX 3
size_t marvin_codec_ilv_bound(unsigned nlanes, unsigned n, unsigned block_code);
int marvin_codec_encode_ilv(const marvin_codec_cfg *cfg, unsigned nlanes, const uint8_t *const *x, unsigned n,
                            const uint8_t *const *prev, uint8_t *out, size_t out_cap, size_t *out_len);
/* h[l]: as for marvin_codec_decode_body (same n and block code for all). out[l]: n samples each
 * (out_cap >= n); n_done[l] (may be NULL): samples decoded exactly. A 2-D lane without its
 * previous line gives MARVIN_CODEC_ENOREF, but every lane is still decoded as far as the stream allows
 * (the 2-D lane itself as 0x80): the lanes share one bitstream. */
int marvin_codec_decode_ilv(const marvin_codec_hdr *h, unsigned nlanes, const uint8_t *in, size_t len,
                            const uint8_t *const *prev, const unsigned *prev_n, uint8_t *const *out,
                            unsigned out_cap, unsigned *n_done, size_t *consumed);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_CODEC_H */
