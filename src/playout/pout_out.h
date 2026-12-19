/*
 * Pinnacle Studio 500-USB open driver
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

/*
 * Where the packetizer's isochronous packets go: the 1394 IT output on the device (not written
 * yet: DV playout on our dvout image, phase 3) or the file output below (--dry-run, no device).
 * The interface is the one in docs/handoff/playout-plan.md; `priv` is the only addition, for an
 * implementation's own state. An implementation embeds pout_out_t as its first member (so a
 * pointer converts both ways) or points `priv` at its state.
 */

#ifndef POUT_OUT_H
#define POUT_OUT_H

#include <stddef.h>
#include <stdint.h>

#include "pout_tape.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pout_out {
    int  (*start)(struct pout_out *o);
    int  (*packet)(struct pout_out *o, const uint8_t *pkt, unsigned len); /* one isochronous packet */
    void (*stop)(struct pout_out *o);
    void (*destroy)(struct pout_out *o);
    /* Optional (NULL = ignore): the stream is in this format from now on. Called after start() with
     * the first format, and at every format switch of a mixed tape once the gap is over, before
     * the first packet of the new format. The file output starts a new file at a DV <-> HDV change. */
    int  (*format)(struct pout_out *o, const pout_frame_fmt_t *fmt);
    void *priv;
} pout_out_t;

/* Adapter for pout_cip_frame(): user is a pout_out_t *. */
static inline int pout_out_send(void *user, const uint8_t *pkt, unsigned len)
{
    pout_out_t *o = (pout_out_t *)user;
    return o->packet(o, pkt, len);
}

/* The no-device output: takes the CIP packets apart again (IEC 61883: DV FMT 0, HDV FMT 0x20 with
 * source packet headers) and writes a raw .dv (DV, whole frames only, from the first DIF block 0
 * on) or a transport stream (HDV: every TS packet received, without the source packet headers) to
 * `path`. Empty packets write nothing. The file is created here (NULL on failure, with the reason
 * in err); start() may be called once, stop() finishes the file (a DV frame cut short is
 * dropped), destroy() stops if needed and frees. A packet that is neither DV nor HDV fails. */
pout_out_t *pout_out_file_create(const char *path, char *err, size_t err_cap);
/* The files a file output has written: `path`, then at each DV <-> HDV switch of the format a new
 * one named like a capture's scenes (NAME-0002.dv / NAME-0003.m2t: the number of the file, the
 * extension of its kind). PAL <-> NTSC stays in one .dv (raw DV allows it). 0 / NULL for an output
 * that is not a file output. */
int pout_out_file_count(const pout_out_t *o);
const char *pout_out_file_name(const pout_out_t *o, int i);
/* Data packets whose DBC did not follow on from the previous data packet (CIP continuity; reset at
 * start() and at a new file). 0 for an output that is not a file output. */
unsigned long pout_out_file_dbc_errors(const pout_out_t *o);

#ifdef __cplusplus
}
#endif

#endif /* POUT_OUT_H */
