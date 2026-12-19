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

/* The dv image's isochronous records (stream type 1; docs/handoff/phase2-dv-capture.md section 3)
 * back into the IEC 61883 streams: DV (61883-2) as DIF blocks and whole frames, HDV (61883-4) as
 * MPEG-2 transport stream packets, with the 1394-side losses (DBC breaks) and USB-side losses
 * reported.
 *
 * Records: type 1 compact (the data blocks of one packet; its CIP = the last full CIP with the DBC
 * advanced by the data blocks of every packet since), 2 full (the 8 CIP bytes in wire order + the
 * data blocks), 3 full and the previous packet's xferStatus was bad. The image sends a full CIP on
 * the first packet, on any change of the static fields and on a DBC break; the host keeps the DBC.
 * After a USB loss (pin_dvrec_loss: records that pin_fpkt lost or the FPGA dropped) the DBC is
 * unknown until the next full CIP; DV frames are still assembled by their DIF block IDs.
 *
 * Use: pin_dvrec_on_record() has pin_fpkt_record_fn's signature (user = the pin_dvrec_t; records of
 * other streams are ignored). Call pin_dvrec_loss() when pin_fpkt's stream-1 lost / dropped
 * counters grew, pin_dvrec_reset() when the IR context is (re)started, pin_dvrec_flush() at the end.
 *
 * Frames are never merged across a loss (hardware round 8: the open frame was completed with blocks
 * of a frame 22 frames later). A frame closes (partial) when a block's position in the frame
 * (Dseq * 150 + index) is not after the last placed one, at pin_dvrec_reset(), and at a DBC break
 * that crosses a frame boundary. The DBC is 8 bits, so a break only gives the lost DV packets mod 256
 * (one 61883-2 DV packet = one data block = 6 DIF blocks); with the DIF position before and after the
 * break the true count L is resolved (smallest L = d + 256 m that lands on the new position; 300
 * packets per 625/50 frame, 250 per 525/60), so whole frames lost are counted too. The answer repeats
 * every lcm(256, packets per frame) packets: 19,200 (2.56 s) for 625/50, 32,000 (~4.3 s) for 525/60;
 * a longer gap is counted short by a multiple of that. A record of type 3 (the previous packet's
 * xferStatus was bad: the FW3226 cut it on an IR FIFO overflow and filled its tail) takes the
 * previous record's DIF blocks out of the frame again (zero-filled, the frame partial). */

#ifndef PIN_DVREC_H
#define PIN_DVREC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PIN_DVREC_STREAM      1        /* pin_fpkt stream type of the records */
#define PIN_DVREC_DIF_BLOCK   80
#define PIN_DVREC_DIF_SEQ     150      /* DIF blocks per DIF sequence */
#define PIN_DVREC_FRAME_MAX   (12 * PIN_DVREC_DIF_SEQ * PIN_DVREC_DIF_BLOCK)   /* 144000: 625/50 */
#define PIN_DVREC_TS_PACKET   188
#define PIN_DVREC_SRC_PACKET  192      /* 61883-4 source packet: SPH (4) + TS packet */

/* record types */
enum { PIN_DVREC_REC_COMPACT = 1, PIN_DVREC_REC_FULL = 2, PIN_DVREC_REC_FULL_PREV_BAD = 3 };

/* CIP formats (FMT) */
enum { PIN_DVREC_FMT_DV = 0x00, PIN_DVREC_FMT_MPEG2TS = 0x20 };

/* The CIP header, decoded (IEC 61883-1 6.2). */
typedef struct {
    unsigned eoh0, sid, dbs, fn, qpc, sph, dbc;   /* quadlet 0 */
    unsigned eoh1, fmt, fdf, syt;                 /* quadlet 1 */
    unsigned block_bytes;                         /* 4 * DBS (DBS 0 = 256 quadlets) */
} pin_dvrec_cip_t;

/* Decodes 8 CIP bytes (wire order). Returns 0 if the EOH bits are a two-quadlet CIP (00 / 10),
 * 1 if they look byte-swapped (the quadlets' last bytes carry them: the FW3226's payload byte order
 * would be wrong), -1 otherwise. *c is filled in every case. */
int pin_dvrec_cip_parse(const uint8_t cip[8], pin_dvrec_cip_t *c);

enum {
    PIN_DVREC_EV_FORMAT = 1,     /* a full CIP whose static fields differ from the previous (or the first) */
    PIN_DVREC_EV_DBC_BREAK,      /* a full CIP whose DBC is not the expected one: blocks lost on 1394 */
    PIN_DVREC_EV_BAD_STATUS,     /* record type 3: the previous packet had a bad xferStatus */
    PIN_DVREC_EV_USB_LOSS,       /* pin_dvrec_loss(): records lost between the image and the host */
    PIN_DVREC_EV_BYTE_ORDER,     /* a full CIP with swapped EOH bits (payload byte order wrong) */
    PIN_DVREC_EV_BAD_RECORD,     /* a record that cannot be a packet (length, type, compact without a CIP) */
};

typedef struct {
    int kind;
    pin_dvrec_cip_t cip;         /* the CIP in force after the record (FORMAT, DBC_BREAK, BYTE_ORDER) */
    unsigned blocks_lost;        /* DBC_BREAK: (DBC - expected) mod 256 data blocks */
    uint64_t packets_lost;       /* DBC_BREAK, DV: the true number of packets lost (resolved; 0 if not) */
    unsigned frames_lost;        /* DBC_BREAK, DV: whole frames lost (resolved) */
    int resolved;                /* DBC_BREAK: 1 = packets_lost / frames_lost are known */
    unsigned rtype, len;         /* BAD_RECORD */
    uint64_t record;             /* index of the record (0 = first since the reset) */
    int bus_reset;               /* DBC_BREAK: the gap of a 1394 bus reset (pin_dvrec_bus_reset), not a loss */
} pin_dvrec_event_t;

/* Frame flags (on_frame) */
#define PIN_DVREC_FRAME_PARTIAL   0x1   /* blocks missing (zero-filled) */
#define PIN_DVREC_FRAME_NO_HEADER 0x2   /* the frame's first header block (sequence 0) was not seen */
#define PIN_DVREC_FRAME_50        0x4   /* 625/50 (12 DIF sequences), else 525/60 (10) */
#define PIN_DVREC_FRAME_EDGE      0x8   /* partial only at the stream's edge: the capture joined mid-frame (the
                                         * first frame) or stopped mid-frame (pin_dvrec_flush), or at a bus
                                         * reset's gap (pin_dvrec_bus_reset); not a loss */

typedef struct {
    /* Each packet's data blocks (DV: 6 DIF blocks; HDV: n source packets). cip: the CIP in force
     * (NULL before the first full one); dbc_known: 0 after a USB loss until the next full CIP. */
    void (*on_packet)(void *user, const pin_dvrec_cip_t *cip, int dbc_known, const uint8_t *data, unsigned len);
    /* DV (FMT 0): whole frames assembled by DIF block ID, missing blocks zero-filled. */
    void (*on_frame)(void *user, const uint8_t *frame, unsigned len, unsigned missing_blocks, unsigned flags);
    /* HDV (FMT 0x20): each transport stream packet (188 bytes) and its source packet header. */
    void (*on_ts)(void *user, const uint8_t *ts, uint32_t sph);
    void (*on_event)(void *user, const pin_dvrec_event_t *ev);
    void *user;
} pin_dvrec_config_t;

typedef struct {
    uint64_t records, compact, full, full_prev_bad, unknown_type;
    uint64_t data_bytes, record_bytes;           /* payload data blocks; record payloads (headers excluded) */
    uint64_t dbc_breaks, blocks_lost;            /* 1394 side */
    uint64_t usb_losses, compact_unknown_dbc;    /* USB side: loss events; compact records after one */
    uint64_t compact_without_cip, bad_records, byte_order;
    uint64_t format_changes;
    uint64_t frames, partial_frames, missing_blocks, dif_bad_ids, dif_unsupported;
    uint64_t ts_packets, ts_sync_errors, ts_partial;
    uint64_t damaged_packets;    /* records taken out again because the next one was type 3 */
    uint64_t damaged_blocks;     /* DIF blocks un-placed for that (DV) */
    uint64_t packets_lost;       /* DV: lost packets at DBC breaks, resolved (true count, not mod 256) */
    uint64_t frames_lost;        /* DV: whole frames never seen, resolved */
    uint64_t breaks_unresolved;  /* DBC breaks whose true packet count could not be resolved */
    uint64_t frame_splits;       /* partial frames closed early: loss, restart, position going backwards */
    /* Edges, not loss (not in partial_frames / missing_blocks / frame_splits): partial frames whose blocks
     * are one unbroken run with nothing lost or damaged while open, missing only the head of the stream's
     * first frame (join: the capture started mid-frame) and / or the tail of its last (cut: the capture
     * stopped mid-frame, or the source ended and only IR restarts (pin_dvrec_reset) followed). frames
     * counts them too. */
    uint64_t edge_frames, edge_join, edge_cut, edge_missing_blocks;
    /* Bus resets (pin_dvrec_bus_reset): a 1394 bus reset stops every isochronous stream until its
     * connection is made again (IEC 61883-1 plug rules); the talker resumes where it is then (a deck keeps
     * running). The first DBC break after the reset is its gap: counted here, not in dbc_breaks /
     * blocks_lost / packets_lost / frames_lost; the frame cut by it (tail missing) and the first frame
     * after it (head missing) are reset_frames, not partial_frames, when their blocks are one unbroken run. */
    uint64_t bus_resets, reset_gaps, reset_packets, reset_frames_missed, reset_frames, reset_missing_blocks;
} pin_dvrec_stats_t;

typedef struct pin_dvrec pin_dvrec_t;

/* NULL when out of memory. cfg may be NULL (statistics only). */
pin_dvrec_t *pin_dvrec_new(const pin_dvrec_config_t *cfg);
void pin_dvrec_free(pin_dvrec_t *r);

/* A new IR run: no CIP known, the frame in progress delivered (partial; never merged with the next
 * run's blocks), statistics kept. A partial frame closed here that misses only its tail is counted when
 * it is known what it was: a loss if a record (or pin_dvrec_loss) follows, an edge (cut) if
 * pin_dvrec_flush comes first (the source had ended; on_frame has no EDGE flag for it). */
void pin_dvrec_reset(pin_dvrec_t *r);

/* One record of stream type 1. */
void pin_dvrec_record(pin_dvrec_t *r, unsigned rtype, const uint8_t *payload, unsigned len);

/* pin_fpkt_record_fn: user = the pin_dvrec_t; only stream PIN_DVREC_STREAM is taken. */
void pin_dvrec_on_record(void *user, unsigned stream, unsigned rtype, const uint8_t *payload, unsigned len);

/* Records were lost between the image and the host (pin_fpkt: lost packets or dropped records of
 * stream 1): the DBC is unknown until the next full CIP. */
void pin_dvrec_loss(pin_dvrec_t *r);

/* A 1394 bus reset happened (the caller saw the bus generation change): the next DBC break is its gap,
 * the expected consequence of the reset, not a loss (see bus_resets in the stats). Call it before the
 * first record after the gap arrives (a gap that came first is counted as a loss: conservative). A
 * reset with no gap (the stream kept going, or stopped for good) costs nothing. */
void pin_dvrec_bus_reset(pin_dvrec_t *r);

/* End of stream: the frame in progress is delivered (partial: an edge if only its tail is missing). */
void pin_dvrec_flush(pin_dvrec_t *r);

const pin_dvrec_stats_t *pin_dvrec_stats(const pin_dvrec_t *r);

/* The position of a DIF block in its DIF sequence (0..149) from its 3-byte ID (IEC 61834-2: header
 * 0, subcode 1-2, VAUX 3-5, then 9 x (audio, 15 video)); -1 for an invalid ID, including one whose
 * ID1 reserved bits (low 3) are not all 1, so an all-zero block is never a header. *seq gets Dseq. */
int pin_dvrec_dif_index(const uint8_t *id, unsigned *seq);

#ifdef __cplusplus
}
#endif

#endif /* PIN_DVREC_H */
