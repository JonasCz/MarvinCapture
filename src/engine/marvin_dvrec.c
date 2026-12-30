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

/* The dv image's isochronous records back into DV frames / MPEG-2 TS packets (marvin_dvrec.h). */

#include "marvin_dvrec.h"

#include <stdlib.h>
#include <string.h>

#define MAX_BLOCKS (12 * MARVIN_DVREC_DIF_SEQ)

struct marvin_dvrec {
    marvin_dvrec_config_t cfg;
    marvin_dvrec_stats_t st;
    uint64_t rec;                 /* records since the reset */
    int have_cip;                 /* a full CIP since the reset */
    uint8_t cip[8];               /* the last full CIP (wire order) */
    marvin_dvrec_cip_t c;         /* in force; c.dbc = the current packet's */
    int dbc_known;
    unsigned dbc_next;
    /* the DV frame in progress */
    uint8_t frame[MARVIN_DVREC_FRAME_MAX];
    uint8_t filled[(MAX_BLOCKS + 7) / 8];
    unsigned nfilled;
    int frame_active, frame_header, frame_50;
    int first_pos;                /* the first placed block's position in the frame, -1 none */
    int last_pos;                 /* the last placed block's position in the frame, -1 none */
    int frame_tainted;            /* something was lost / damaged while the frame was open: never an edge */
    /* a frame closed by marvin_dvrec_reset with only its tail missing: an edge if no record follows (the
     * source ended; the restart came after it), a loss otherwise. Counted when that is known. */
    int pend, pend_join, pend_split;
    unsigned pend_missing;
    int next_pos;                 /* DV: the frame position right after the last record's blocks, -1 unknown */
    /* the blocks the last record placed in the current frame (taken out again on a type 3) */
    unsigned undo[64], n_undo;
    int undo_last_pos;
    int have_prev_rec;            /* a record since the reset (type 3 refers to it) */
    /* bus reset: its gap not seen yet; the next frame may miss its head (after the gap); this one did */
    int reset_gap, reset_join_next, frame_after_reset;
    int ev_reset;                 /* the DBC_BREAK event being sent is a reset's gap */
};

int marvin_dvrec_cip_parse(const uint8_t b[8], marvin_dvrec_cip_t *c)
{
    c->eoh0 = b[0] >> 6;
    c->sid = b[0] & 0x3fu;
    c->dbs = b[1];
    c->fn = b[2] >> 6;
    c->qpc = (b[2] >> 3) & 7u;
    c->sph = (b[2] >> 2) & 1u;
    c->dbc = b[3];
    c->eoh1 = b[4] >> 6;
    c->fmt = b[4] & 0x3fu;
    c->fdf = b[5];
    c->syt = (unsigned)b[6] << 8 | b[7];
    c->block_bytes = 4u * (c->dbs ? c->dbs : 256u);
    if (c->eoh0 == 0 && c->eoh1 == 2)
        return 0;
    if ((b[3] >> 6) == 0 && (b[7] >> 6) == 2)
        return 1;
    return -1;
}

int marvin_dvrec_dif_index(const uint8_t *id, unsigned *seq)
{
    unsigned sct = id[0] >> 5, dbn = id[2];
    if (seq)
        *seq = id[1] >> 4;
    /* ID1's three reserved low bits are 1 in every DIF block (IEC 61834-2 figure 66). An all-zero
     * block (a source file's zero-filled tail, a padded packet) would otherwise read as the header
     * of sequence 0 and open a new 525/60 frame per block (hardware round 13: a 700's dvout sent the
     * last frame of a file whose last 600 blocks were zero; the 500 made 600 phantom frames). */
    if ((id[1] & 0x07u) != 0x07u)
        return -1;
    switch (sct) {
    case 0: return dbn == 0 ? 0 : -1;                       /* header */
    case 1: return dbn < 2 ? (int)(1 + dbn) : -1;           /* subcode */
    case 2: return dbn < 3 ? (int)(3 + dbn) : -1;           /* VAUX */
    case 3: return dbn < 9 ? (int)(6 + 16 * dbn) : -1;      /* audio */
    case 4: return dbn < 135 ? (int)(7 + 16 * (dbn / 15) + dbn % 15) : -1;   /* video */
    default: return -1;
    }
}

static void event_ex(marvin_dvrec_t *r, int kind, unsigned a, unsigned rtype, unsigned len, uint64_t pl, unsigned fl,
                     int resolved)
{
    if (!r->cfg.on_event)
        return;
    marvin_dvrec_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.packets_lost = pl;
    ev.frames_lost = fl;
    ev.resolved = resolved;
    ev.kind = kind;
    ev.cip = r->c;
    ev.blocks_lost = a;
    ev.rtype = rtype;
    ev.len = len;
    ev.record = r->rec;
    ev.bus_reset = kind == MARVIN_DVREC_EV_DBC_BREAK && r->ev_reset;
    r->cfg.on_event(r->cfg.user, &ev);
}

static void event(marvin_dvrec_t *r, int kind, unsigned a, unsigned rtype, unsigned len)
{
    event_ex(r, kind, a, rtype, len, 0, 0, 0);
}

/* --- DV frames ---------------------------------------------------------------------------------- */

enum { EMIT_IN = 0, EMIT_END, EMIT_RESTART, EMIT_RESET };

/* The partial frame's counters: an edge (join / cut; reset: at a bus reset's gap) or a loss (partial,
 * split when closed early). */
static void count_partial(marvin_dvrec_t *r, unsigned missing, int edge, int join, int cut, int early, int reset)
{
    if (edge && reset) {
        r->st.reset_frames++;
        r->st.reset_missing_blocks += missing;
    } else if (edge) {
        r->st.edge_frames++;
        r->st.edge_join += join != 0;
        r->st.edge_cut += cut != 0;
        r->st.edge_missing_blocks += missing;
    } else {
        r->st.partial_frames++;
        r->st.missing_blocks += missing;
        r->st.frame_splits += early != 0;
    }
}

/* The pending frame (see pend) is now known: end = 1 no record followed (an edge), 0 one did (a loss). */
static void pend_resolve(marvin_dvrec_t *r, int end)
{
    if (!r->pend)
        return;
    r->pend = 0;
    count_partial(r, r->pend_missing, end, r->pend_join, 1, r->pend_split, 0);
}

/* The frame in progress goes out. mode: EMIT_IN (inside the stream: the next frame began, a loss, a
 * format change), EMIT_END (marvin_dvrec_flush), EMIT_RESTART (marvin_dvrec_reset). early: it was closed
 * before its last block could arrive (a loss / restart / position going backwards).
 *
 * A partial frame is an edge, not a loss, when its blocks are one unbroken run, nothing was lost or
 * damaged while it was open, and the blocks missing are only the head of the stream's first frame (the
 * capture joined mid-frame) and / or the tail of the last one (the capture or the source stopped
 * mid-frame). A partial frame anywhere else is a loss. */
static void frame_emit(marvin_dvrec_t *r, int mode, int early)
{
    if (!r->frame_active || r->nfilled == 0) {
        r->frame_active = 0;
        return;
    }
    unsigned nb = (r->frame_50 ? 12u : 10u) * MARVIN_DVREC_DIF_SEQ;
    unsigned missing = nb > r->nfilled ? nb - r->nfilled : 0;
    unsigned flags = (missing ? MARVIN_DVREC_FRAME_PARTIAL : 0) | (r->frame_header ? 0 : MARVIN_DVREC_FRAME_NO_HEADER) |
                     (r->frame_50 ? MARVIN_DVREC_FRAME_50 : 0);
    if (missing) {
        int join = r->first_pos > 0, cut = r->last_pos < (int)nb - 1;
        int run = !r->frame_tainted && r->nfilled == (unsigned)(r->last_pos - r->first_pos + 1);
        /* a bus reset's gap: the frame it cut (EMIT_RESET, tail missing) and the first one after it (head) */
        int reset = mode == EMIT_RESET || (join && r->frame_after_reset);
        int edge = run && (!join || r->st.frames == 0 || r->frame_after_reset) && (!cut || mode != EMIT_IN);
        if (edge && cut && mode == EMIT_RESTART) {
            r->pend = 1;                   /* known at the next record (a loss) or at the end (an edge) */
            r->pend_join = join;
            r->pend_split = early;
            r->pend_missing = missing;
        } else {
            if (edge)
                flags |= MARVIN_DVREC_FRAME_EDGE;
            count_partial(r, missing, edge, join, cut, early, reset);
        }
    }
    r->st.frames++;
    if (r->cfg.on_frame)
        r->cfg.on_frame(r->cfg.user, r->frame, nb * MARVIN_DVREC_DIF_BLOCK, missing, flags);
    r->frame_active = 0;
}

/* the frame in progress ends early (a loss / restart / position going backwards) */
static void frame_close(marvin_dvrec_t *r, int mode)
{
    frame_emit(r, mode, 1);
}

static void frame_start(marvin_dvrec_t *r, int header, int is50)
{
    memset(r->frame, 0, sizeof(r->frame));
    memset(r->filled, 0, sizeof(r->filled));
    r->nfilled = 0;
    r->frame_active = 1;
    r->frame_header = header;
    r->frame_50 = is50;
    r->first_pos = -1;
    r->last_pos = -1;
    r->frame_tainted = 0;
    r->n_undo = 0;
    r->undo_last_pos = -1;
    r->frame_after_reset = r->reset_join_next;
    r->reset_join_next = 0;
}

/* The first valid DIF block of a DV record: its frame position minus its block index in the record
 * (= where the record starts in the frame); -1 none. */
static int dv_base(const uint8_t *d, unsigned n, int is50)
{
    unsigned nseq = is50 ? 12u : 10u;
    for (unsigned o = 0, i = 0; o + MARVIN_DVREC_DIF_BLOCK <= n; o += MARVIN_DVREC_DIF_BLOCK, i++) {
        unsigned seq;
        int idx = marvin_dvrec_dif_index(d + o, &seq);
        if (idx < 0 || (d[o + 1] & 0x08) || seq >= nseq)
            continue;
        int b = (int)(seq * MARVIN_DVREC_DIF_SEQ) + idx - (int)i;
        int nb = (int)(nseq * MARVIN_DVREC_DIF_SEQ);
        return (b % nb + nb) % nb;
    }
    return -1;
}

/* The previous record was bad (type 3): its blocks out of the frame again. */
static void undo_prev(marvin_dvrec_t *r)
{
    r->st.damaged_packets++;
    r->frame_tainted = 1;
    if (!r->frame_active) {
        r->n_undo = 0;
        return;
    }
    for (unsigned k = 0; k < r->n_undo; k++) {
        unsigned pos = r->undo[k];
        if (!(r->filled[pos / 8] & (1u << (pos % 8))))
            continue;
        memset(r->frame + pos * MARVIN_DVREC_DIF_BLOCK, 0, MARVIN_DVREC_DIF_BLOCK);
        r->filled[pos / 8] &= (uint8_t)~(1u << (pos % 8));
        r->nfilled--;
        r->st.damaged_blocks++;
        if (pos == 0)
            r->frame_header = 0;
    }
    if (r->n_undo)
        r->last_pos = r->undo_last_pos;
    r->n_undo = 0;
}

static void dif_feed(marvin_dvrec_t *r, const uint8_t *d, unsigned n)
{
    for (unsigned o = 0; o + MARVIN_DVREC_DIF_BLOCK <= n; o += MARVIN_DVREC_DIF_BLOCK) {
        const uint8_t *b = d + o;
        unsigned seq;
        int idx = marvin_dvrec_dif_index(b, &seq);
        if (idx < 0) {
            r->st.dif_bad_ids++;
            r->frame_tainted = 1;
            continue;
        }
        if (b[1] & 0x08) {                 /* FSC = 1: the second channel of DV50: not assembled */
            r->st.dif_unsupported++;
            continue;
        }
        if (idx == 0 && seq == 0) {        /* the frame's first block */
            frame_emit(r, EMIT_IN, 0);
            frame_start(r, 1, (b[3] & 0x80) != 0);
        } else if (!r->frame_active) {
            frame_start(r, 0, r->have_cip ? (r->c.fdf & 0x80) != 0 : 1);
        }
        if (seq >= (r->frame_50 ? 12u : 10u)) {
            r->st.dif_bad_ids++;
            r->frame_tainted = 1;
            continue;
        }
        unsigned pos = seq * MARVIN_DVREC_DIF_SEQ + (unsigned)idx;
        if ((int)pos <= r->last_pos) {     /* not after the last block: a new frame (its header lost) */
            frame_close(r, EMIT_IN);
            frame_start(r, 0, r->have_cip ? (r->c.fdf & 0x80) != 0 : r->frame_50);
        }
        memcpy(r->frame + pos * MARVIN_DVREC_DIF_BLOCK, b, MARVIN_DVREC_DIF_BLOCK);
        r->filled[pos / 8] |= (uint8_t)(1u << (pos % 8));
        r->nfilled++;
        if (r->first_pos < 0)
            r->first_pos = (int)pos;
        r->last_pos = (int)pos;
        if (r->n_undo < 64)
            r->undo[r->n_undo++] = pos;
    }
}

/* --- HDV ---------------------------------------------------------------------------------------- */

static void ts_feed(marvin_dvrec_t *r, const uint8_t *d, unsigned n)
{
    unsigned o = 0;
    for (; o + MARVIN_DVREC_SRC_PACKET <= n; o += MARVIN_DVREC_SRC_PACKET) {
        uint32_t sph = (uint32_t)d[o] << 24 | (uint32_t)d[o + 1] << 16 | (uint32_t)d[o + 2] << 8 | d[o + 3];
        const uint8_t *ts = d + o + 4;
        r->st.ts_packets++;
        if (ts[0] != 0x47)
            r->st.ts_sync_errors++;
        if (r->cfg.on_ts)
            r->cfg.on_ts(r->cfg.user, ts, sph);
    }
    if (o != n)
        r->st.ts_partial++;
}

/* --- records ------------------------------------------------------------------------------------ */

marvin_dvrec_t *marvin_dvrec_new(const marvin_dvrec_config_t *cfg)
{
    marvin_dvrec_t *r = calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    if (cfg)
        r->cfg = *cfg;
    r->first_pos = r->last_pos = r->next_pos = r->undo_last_pos = -1;
    return r;
}

void marvin_dvrec_free(marvin_dvrec_t *r)
{
    free(r);
}

void marvin_dvrec_reset(marvin_dvrec_t *r)
{
    frame_close(r, EMIT_RESTART);         /* a frame still pending stays so: no record came since */
    r->have_cip = 0;
    r->dbc_known = 0;
    r->frame_active = 0;
    r->rec = 0;
    r->first_pos = -1;
    r->last_pos = -1;
    r->next_pos = -1;
    r->n_undo = 0;
    r->have_prev_rec = 0;
}

void marvin_dvrec_loss(marvin_dvrec_t *r)
{
    r->st.usb_losses++;
    r->dbc_known = 0;
    r->frame_tainted = 1;
    pend_resolve(r, 0);                    /* records were lost after the restart: not the source's end */
    event(r, MARVIN_DVREC_EV_USB_LOSS, 0, 0, 0);
}

void marvin_dvrec_bus_reset(marvin_dvrec_t *r)
{
    r->st.bus_resets++;
    r->reset_gap = 1;
}

void marvin_dvrec_flush(marvin_dvrec_t *r)
{
    pend_resolve(r, 1);
    frame_emit(r, EMIT_END, 0);
}

const marvin_dvrec_stats_t *marvin_dvrec_stats(const marvin_dvrec_t *r)
{
    return &r->st;
}

void marvin_dvrec_record(marvin_dvrec_t *r, unsigned rtype, const uint8_t *p, unsigned len)
{
    const uint8_t *data = p;
    unsigned n = len;
    pend_resolve(r, 0);                    /* data after the restart: the frame closed there was a loss */
    r->st.records++;
    r->st.record_bytes += len;
    if (rtype == MARVIN_DVREC_REC_FULL || rtype == MARVIN_DVREC_REC_FULL_PREV_BAD) {
        if (len < 8) {
            r->st.bad_records++;
            event(r, MARVIN_DVREC_EV_BAD_RECORD, 0, rtype, len);
            r->rec++;
            return;
        }
        r->st.full++;
        if (rtype == MARVIN_DVREC_REC_FULL_PREV_BAD) {
            r->st.full_prev_bad++;
            if (r->have_prev_rec)
                undo_prev(r);            /* the previous packet's blocks are not trusted */
            event(r, MARVIN_DVREC_EV_BAD_STATUS, 0, rtype, len);
        }
        marvin_dvrec_cip_t c;
        int rc = marvin_dvrec_cip_parse(p, &c);
        int same = r->have_cip && !memcmp(p, r->cip, 3) && !memcmp(p + 4, r->cip + 4, 2);
        int was_known = r->have_cip && r->dbc_known;
        unsigned expect = r->dbc_next;
        memcpy(r->cip, p, 8);
        r->c = c;
        if (rc != 0) {
            r->st.byte_order += rc > 0;
            r->st.bad_records += rc < 0;
            event(r, rc > 0 ? MARVIN_DVREC_EV_BYTE_ORDER : MARVIN_DVREC_EV_BAD_RECORD, 0, rtype, len);
        }
        if (!same) {
            if (r->have_cip)
                r->st.format_changes++;
            if (c.fmt != MARVIN_DVREC_FMT_DV)
                frame_emit(r, EMIT_IN, 0);           /* DV -> another format: the frame in progress ends */
            event(r, MARVIN_DVREC_EV_FORMAT, 0, rtype, len);
        } else if (was_known && c.dbc != expect) {
            unsigned lost = (c.dbc - expect) & 0xffu;
            /* the first break after a bus reset is the reset's gap (the stream stopped until the
             * connection was made again): counted apart, the frame it cut closed as a reset edge */
            int gap = r->reset_gap;
            r->reset_gap = 0;
            if (gap) {
                r->st.reset_gaps++;
            } else {
                r->frame_tainted = 1;        /* the frame open at the break */
                r->st.dbc_breaks++;
                r->st.blocks_lost += lost;
            }
            uint64_t L = 0;
            unsigned fl = 0;
            int res = 0;
            if (c.fmt == MARVIN_DVREC_FMT_DV && c.dbs == 120) {
                /* DV: one packet = one data block = 6 DIF blocks; resolve the true count from the positions */
                int is50 = (c.fdf & 0x80) != 0;
                uint64_t nb = (is50 ? 12u : 10u) * MARVIN_DVREC_DIF_SEQ;
                int pb = dv_base(p + 8, len - 8, is50);
                if (r->next_pos >= 0 && pb >= 0) {
                    for (uint64_t m = 0; m <= nb / 6; m++) {
                        uint64_t l = lost + 256u * m;
                        if (l && ((uint64_t)r->next_pos + 6u * l) % nb == (uint64_t)pb) {
                            L = l;
                            res = 1;
                            break;
                        }
                    }
                }
                if (res) {
                    uint64_t crossed = ((uint64_t)r->next_pos + 6u * L) / nb;
                    if (crossed) {
                        frame_close(r, gap ? EMIT_RESET : EMIT_IN);
                        fl = (unsigned)(crossed - 1);
                        r->reset_join_next = gap;   /* the next frame may miss its head */
                    }
                    if (gap) {
                        r->st.reset_packets += L;
                        r->st.reset_frames_missed += fl;
                    } else {
                        r->st.packets_lost += L;
                        r->st.frames_lost += fl;
                    }
                } else {
                    if (!gap)
                        r->st.breaks_unresolved++;
                    frame_close(r, gap ? EMIT_RESET : EMIT_IN);   /* never merge across a gap of unknown size */
                    r->reset_join_next = gap;
                }
            } else if (!gap) {
                r->st.breaks_unresolved++;
            }
            r->ev_reset = gap;
            event_ex(r, MARVIN_DVREC_EV_DBC_BREAK, lost, rtype, len, L, fl, res);
            r->ev_reset = 0;
        }
        r->have_cip = 1;
        r->dbc_known = 1;
        data = p + 8;
        n = len - 8;
    } else if (rtype == MARVIN_DVREC_REC_COMPACT) {
        r->st.compact++;
        if (!r->have_cip) {
            r->st.compact_without_cip++;
        } else {
            if (!r->dbc_known)
                r->st.compact_unknown_dbc++;
            r->c.dbc = r->dbc_next;
        }
    } else {
        r->st.unknown_type++;
        event(r, MARVIN_DVREC_EV_BAD_RECORD, 0, rtype, len);
        r->rec++;
        return;
    }
    r->st.data_bytes += n;
    if (r->have_cip) {
        unsigned bb = r->c.block_bytes;
        if (n % bb) {
            r->st.bad_records++;
            event(r, MARVIN_DVREC_EV_BAD_RECORD, 0, rtype, len);
        }
        r->dbc_next = (r->c.dbc + n / bb) & 0xffu;
    }
    if (r->cfg.on_packet)
        r->cfg.on_packet(r->cfg.user, r->have_cip ? &r->c : NULL, r->have_cip && r->dbc_known, data, n);
    r->n_undo = 0;
    r->undo_last_pos = r->last_pos;
    if (r->have_cip ? r->c.fmt == MARVIN_DVREC_FMT_MPEG2TS
                    : (n % MARVIN_DVREC_SRC_PACKET == 0 && n >= MARVIN_DVREC_SRC_PACKET && data[4] == 0x47)) {
        ts_feed(r, data, n);
    } else if (!r->have_cip || r->c.fmt == MARVIN_DVREC_FMT_DV) {
        int is50 = r->have_cip ? (r->c.fdf & 0x80) != 0 : r->frame_50;
        int nb = (is50 ? 12 : 10) * MARVIN_DVREC_DIF_SEQ, k = (int)(n / MARVIN_DVREC_DIF_BLOCK);
        int base = dv_base(data, n, is50);
        dif_feed(r, data, n);
        if (base >= 0)
            r->next_pos = base + k;
        else if (r->next_pos >= 0)
            r->next_pos += k;
        if (r->next_pos > nb)
            r->next_pos = -1;
    }
    r->have_prev_rec = 1;
    r->rec++;
}

void marvin_dvrec_on_record(void *user, unsigned stream, unsigned rtype, const uint8_t *payload, unsigned len)
{
    if (stream == MARVIN_DVREC_STREAM)
        marvin_dvrec_record((marvin_dvrec_t *)user, rtype, payload, len);
}
