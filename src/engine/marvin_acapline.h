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

/* acap's line coder ("coder A", docs/reference/codec.md, docs/reference/fpga-acap.md): the video bytes of one
 * BT.656 line, lossless. Every line stands alone. Each component (Cb, Y, Cr) is predicted by its own
 * previous sample (128 at the line start); the residual modulo 256 is zigzag mapped to z and coded with an
 * adaptive Rice code (escape: 12 zeros and the 8 bits of z), one state for Y and one for Cb and Cr. The
 * bitstream is MSB first and padded with zeros to a byte. No header: the line length is the image's
 * register 21-22, the coded length the record's. */

#ifndef MARVIN_ACAPLINE_H
#define MARVIN_ACAPLINE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_ACAPLINE_MAX 2047u                    /* the longest line (register 21-22) */
/* the most bytes n samples can take (every one an escape: 20 bits) */
#define MARVIN_ACAPLINE_BOUND(n) (((size_t)(n) * 20u + 7u) / 8u)

enum {
    MARVIN_ACAPLINE_OK = 0,
    MARVIN_ACAPLINE_EINVAL = -1,  /* n is 0 or over MARVIN_ACAPLINE_MAX, a NULL pointer, no room */
    MARVIN_ACAPLINE_ETRUNC = -2,  /* the codes run past the last byte */
    MARVIN_ACAPLINE_ETAIL = -3,   /* bytes left over, or padding bits that are not zero */
    MARVIN_ACAPLINE_ECODE = -4,   /* a code no encoder makes (z above 255) */
};

/* The reference encoder (the FPGA coder's golden model): n bytes in wire order (Cb Y Cr Y ...). */
int marvin_acapline_encode(const uint8_t *line, unsigned n, uint8_t *out, size_t cap, size_t *len);

/* Decodes exactly n bytes from exactly len bytes. Never reads outside in[0 .. len) or writes outside
 * line[0 .. n), whatever the input. On an error the line's content is not usable (all n bytes are
 * written if n and the pointers are valid). */
int marvin_acapline_decode(const uint8_t *in, size_t len, uint8_t *line, unsigned n);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_ACAPLINE_H */
