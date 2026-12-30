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

/* Test shorthand: a record and its samples in one buffer, straight into marvin_acap (no marvin_ajoin). The
 * number of samples (0-7) stands in header byte 5 b2:0 and the samples (s16 LE L, R) follow the payload,
 * before a diagnostics trailer; the FPGA's records have neither. A line's video stands there as its 1440
 * bytes and is coded here. The sample index is extended here. */

#ifndef ACAP_INLINE_H
#define ACAP_INLINE_H

#include <string.h>

#include "marvin_acap.h"
#include "marvin_acapline.h"

static inline void acap_inline(marvin_acap_t *a, const uint8_t *rec, unsigned len)
{
    static uint64_t next;      /* of the one marvin_acap_t in use */
    static uint8_t buf[8192];
    if (!marvin_acap_stats(a)->records)
        next = 0;
    if (!rec || len < MARVIN_ACAP_HEADER || len > sizeof(buf)) {
        marvin_acap_on_record(a, rec, len, next);
        return;
    }
    unsigned n = rec[5] & 7u, tl = rec[5] & MARVIN_ACAP_5_DIAG ? MARVIN_ACAP_DIAG_TRAILER : 0;
    uint64_t idx = next + (((unsigned)(rec[3] | rec[4] << 8) - (unsigned)next) & 0xffffu);
    memcpy(buf, rec, len);
    if (len < MARVIN_ACAP_HEADER + 4 * n + tl) {  /* not all there: byte 5 stays: malformed */
        marvin_acap_on_record(a, buf, len, idx);
        return;
    }
    const uint8_t *sp = rec + len - tl - 4 * n;
    int16_t pcm[14];
    for (unsigned i = 0; i < 2 * n; i++)
        pcm[i] = (int16_t)(uint16_t)(sp[2 * i] | sp[2 * i + 1] << 8);
    unsigned end = (unsigned)(sp - rec);
    buf[5] &= 0xf8;
    if ((buf[0] & (MARVIN_ACAP_H_PAYLOAD | MARVIN_ACAP_H_RAW)) == MARVIN_ACAP_H_PAYLOAD && !(buf[5] & MARVIN_ACAP_5_CODED) &&
        end == MARVIN_ACAP_HEADER + 1440u) {
        size_t cl = 0;
        if (marvin_acapline_encode(rec + MARVIN_ACAP_HEADER, 1440, buf + MARVIN_ACAP_HEADER, sizeof(buf) - 64, &cl) != 0)
            return;
        end = MARVIN_ACAP_HEADER + (unsigned)cl;
        buf[5] |= MARVIN_ACAP_5_CODED;
    }
    memcpy(buf + end, sp + 4 * n, tl);
    marvin_acap_on_record(a, buf, end + tl, idx);
    marvin_acap_on_audio(a, idx, pcm, n);
    next = idx + n;
}

#endif /* ACAP_INLINE_H */
