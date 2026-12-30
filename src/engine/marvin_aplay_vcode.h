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

/* Lossless video coding of aplay line records (docs/reference/fpga-aplay.md#video-line-coding): the host
 * encoder and a bit-exact C model of the FPGA decoder (fpga/aplay/aplay_dec.v).
 *
 * A content line (1440 bytes Cb Y Cr Y ...) is sent raw (flags b1:0 = 0) or coded:
 *   1 = 1-D: every byte predicted from the previous byte of its lane (Y: 2 bytes back, Cb / Cr: 4);
 *   2 = 2-D: MED (LOCO-I median of left, up, up-left) with "up" = the REFERENCE line, i.e. the
 *       bytes of the previous line record that carried video (raw or coded), as the FPGA wrote them.
 * Coded video bytes are a bitstream, bits LSB first within each byte, fields LSB first: 180 blocks
 * of 8 output bytes, each a 6-bit header (b2:0 width code of the chroma bytes = even positions,
 * b5:3 of the luma bytes = odd positions; code 0..6 = width 0..6 bits, 7 = 8 bits), then the 8
 * residuals e in two's complement of their lane's width (width 0: e = 0, no bits). Output byte
 * x = clip((p + e) mod 256), clip: 0x00 -> 0x01, 0xFF -> 0xFE. Predictor history before byte 0:
 * the bytes -4..-1 are Cb 128, Y 16, Cr 128, Y 16, for the line itself and for the reference.
 * The decoder stops after 1440 bytes (any bytes left in the record are ignored) or when the record
 * ends before a field is complete (the line then has the bytes decoded so far, the rest is black).
 *
 * The encoder picks the shortest of 1-D, 2-D (only when the reference is fully known: a 1440-byte
 * video line was sent since the last stream reset) and raw (when coding would not be shorter than
 * the 1440 raw bytes), so a coded line never costs more USB bandwidth than a raw one. */

#ifndef MARVIN_APLAY_VCODE_H
#define MARVIN_APLAY_VCODE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_APLAY_VC_LINE   1440       /* bytes of a codable line (MARVIN_APLAY_LINE_BYTES) */
#define MARVIN_APLAY_VC_BLOCK  8          /* output bytes per block */
#define MARVIN_APLAY_VC_RAW    0          /* coding values (line record flags b1:0) */
#define MARVIN_APLAY_VC_1D     1
#define MARVIN_APLAY_VC_2D     2

typedef struct {
    uint8_t ref[MARVIN_APLAY_VC_LINE];    /* the FPGA's reference line as the host knows it */
    int ref_known;                        /* all 1440 bytes of ref are what the FPGA holds */
    int allow_2d;                         /* 1 (default): may use 2-D */
    /* counters since the last reset */
    uint64_t lines_raw, lines_1d, lines_2d;   /* video lines sent each way (raw: incl. short lines) */
    uint64_t bytes_video;                 /* video bytes in (the raw size) */
    uint64_t bytes_coded;                 /* video bytes out (coded or raw as sent) */
} marvin_aplay_venc_t;

/* Stream reset (the FPGA's parser reset): the reference becomes unknown, counters cleared. */
void marvin_aplay_venc_reset(marvin_aplay_venc_t *e);

/* Codes one line of n video bytes (n <= 1440; only n == 1440 can be coded, shorter lines go raw).
 * out must hold n bytes (a coded line is always shorter than n). Returns the bytes written to out
 * and sets *coding (MARVIN_APLAY_VC_*). The raw output is the input with 0x00 / 0xFF clipped to
 * 0x01 / 0xFE (what the FPGA does to raw bytes anyway). Updates the reference. */
size_t marvin_aplay_venc_line(marvin_aplay_venc_t *e, const uint8_t *pix, size_t n, uint8_t *out, int *coding);

/* The coded size in bytes of a line with the given coding (1-D, or 2-D against ref), without
 * changing any state; x = 1440 clipped bytes. For tests / benches. */
size_t marvin_aplay_venc_size(const uint8_t *x, const uint8_t *ref, int coding);

/* Codes x (1440 clipped bytes) with coding 1 or 2 (ref used for 2) into out (cap >= 1575 bytes:
 * the worst case before the raw decision, 1440 * 8.75 / 8; with less room the result is cut at cap
 * and the return value, the full size, is larger than cap). Returns the
 * byte count. No state. */
size_t marvin_aplay_venc_code(const uint8_t *x, const uint8_t *ref, int coding, uint8_t *out, size_t cap);

/* ---- C model of the FPGA decoder (aplay_dec.v) ---- */

typedef struct {
    uint8_t ref[MARVIN_APLAY_VC_LINE];    /* reference line (written by every video line) */
} marvin_aplay_vdec_t;

/* A raw video line of n bytes (already clipped) as written to the slot: updates ref[0..n). */
void marvin_aplay_vdec_raw(marvin_aplay_vdec_t *d, const uint8_t *pix, size_t n);

/* Decodes a coded line (coding 1 or 2) from the record's len video bytes into out (1440 bytes of
 * room). Returns the bytes decoded (1440 unless the record was too short); updates ref[0..ret). */
size_t marvin_aplay_vdec_line(marvin_aplay_vdec_t *d, int coding, const uint8_t *in, size_t len, uint8_t *out);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_APLAY_VCODE_H */
