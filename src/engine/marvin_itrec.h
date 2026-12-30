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

/* Host side of the DV/HDV playout FPGA image "dvout" (docs/reference/fpga-dv.md#the-dvout-image), hardware-free:
 *  - the dvout register map (I2C 0xf0, registers 60-81 and the drain port 9d-ff);
 *  - the OUT record writer: iso packets (tag 1, flags = the DBC an empty packet sent right after it
 *    carries), the underrun template (tag 2), pads; chunks of chunk_packets x 512 bytes alternating
 *    EP 0x02 / 0x06 (the aplay transport, marvin_aplay.h);
 *  - CIP helpers (next DBC of a packet, the empty-packet template of a packet's format);
 *  - the decoder of the status block (registers 60-81);
 *  - the drain parser: the bytes of one I2C read from 9d (fill level, pop count, record bytes) ->
 *    whole stream-0 records, kept across reads, pads skipped, pop-count gaps detected;
 *  - marvin_itrec_model_*: a C model of the FPGA's IT engine (OUT parser with back-pressure, 5 KB packet
 *    ring, block assignment some blocks ahead of the transmission, underrun template / zero-length
 *    packets, debt repay) that turns the writer's chunks into the packets on the wire, one per cycle.
 *
 * Not thread-safe: one object is used from one thread at a time. */

#ifndef MARVIN_ITREC_H
#define MARVIN_ITREC_H

#include <stddef.h>
#include <stdint.h>

#include "marvin_aplay.h"  /* marvin_aplay_chunk_fn, the OUT transport constants */

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ constants */

#define MARVIN_ITREC_DESIGN_DVOUT 5      /* register 01 */
#define MARVIN_ITREC_IDENT0       'D'    /* registers 20, 21 */
#define MARVIN_ITREC_IDENT1       'O'

#define MARVIN_ITREC_MAGIC        0xA5
#define MARVIN_ITREC_HDR          5
#define MARVIN_ITREC_TAG_PAD      0
#define MARVIN_ITREC_TAG_PACKET   1      /* one iso packet (one bus cycle), CIP + data as on the wire */
#define MARVIN_ITREC_TAG_TEMPLATE 2      /* underrun template: the 8-byte CIP of an empty packet */
#define MARVIN_ITREC_MAX_PAYLOAD  4095
#define MARVIN_ITREC_MAX_PACKET   1024   /* bytes of one iso packet record */
#define MARVIN_ITREC_CIP          8
#define MARVIN_ITREC_PACKET       512    /* USB packet */
#define MARVIN_ITREC_DEF_CHUNK    32     /* packets per chunk (reg 61 = 0x1f) */
#define MARVIN_ITREC_MAX_CHUNK    256    /* reg 61 is 8 bits */
#define MARVIN_ITREC_EP_A         0x02
#define MARVIN_ITREC_EP_B         0x06
#define MARVIN_ITREC_RING_BYTES   5120   /* the FPGA's packet ring (M4K) */
#define MARVIN_ITREC_BLOCKS       16     /* IT descriptor blocks */

/* registers (I2C 0xf0) */
#define MARVIN_ITREC_REG_DESIGN   0x01
#define MARVIN_ITREC_REG_IDENT    0x20   /* 'D', 'O', HDL revision, build options */
#define MARVIN_ITREC_REG_CTRL     0x60
#define MARVIN_ITREC_REG_CHUNK    0x61   /* chunk length in packets minus 1 */
#define MARVIN_ITREC_REG_CHAN     0x62   /* b5:0 channel, b7:6 tag */
#define MARVIN_ITREC_REG_SPEED    0x63   /* b2:0 OHCI spd, b7:4 sy */
#define MARVIN_ITREC_REG_STATUS   0x64
#define MARVIN_ITREC_STATUS_FIRST 0x60   /* the status block: 60..81 */
#define MARVIN_ITREC_STATUS_BYTES 0x22
#define MARVIN_ITREC_REG_DRAIN    0x9d   /* 9d fill, 9e-9f pop count, a0.. pop */
#define MARVIN_ITREC_DRAIN_MAX    57     /* record bytes per read: 3 + 57 = 60, the host fx2fw binding limit */

/* reg 60 */
#define MARVIN_ITREC_CTRL_ON    0x01     /* 0 = IT reset (ring, parser, block state, counters) */
#define MARVIN_ITREC_CTRL_REPAY 0x02     /* debt repay */
#define MARVIN_ITREC_CTRL_ZERO_LEN 0x04  /* underrun blocks send zero-length packets (else the template) */
#define MARVIN_ITREC_CTRL_FREE_K2 0x08   /* free block k when k+2 is fetched (no status writebacks) */
#define MARVIN_ITREC_CTRL_FWD_WB  0x10   /* IT writebacks as events (debug) */
#define MARVIN_ITREC_CTRL_EP2_ONLY 0x20
/* reg 64 */
#define MARVIN_ITREC_ST_ON        0x01
#define MARVIN_ITREC_ST_FRAMING   0x02   /* sticky */
#define MARVIN_ITREC_ST_ERR_SHIFT 2      /* b3:2: 1 magic, 2 sequence, 3 bad packet length */
#define MARVIN_ITREC_ST_PLAYING   0x10
#define MARVIN_ITREC_ST_PENDING   0x20
#define MARVIN_ITREC_ST_TEMPLATE  0x40
#define MARVIN_ITREC_ST_OVERRUN   0x80   /* sticky: a block assigned while still in flight */
#define MARVIN_ITREC_ERR_MAGIC    1
#define MARVIN_ITREC_ERR_SEQ      2
#define MARVIN_ITREC_ERR_LEN      3

#define MARVIN_ITREC_EVT_ACK_COMPLETE 0x11

/* ------------------------------------------------------------------ CIP helpers */

/* The DBC a packet that follows pkt carries: DBC + data blocks (payload after the CIP / (4 * DBS),
 * DBS 0 = 256), modulo 256. An empty packet (8 bytes): its own DBC. Returns 0, or -1 when len < 8 or
 * not a multiple of 4 (a zero-length packet has no CIP: the caller keeps the previous value). */
int marvin_itrec_cip_next_dbc(const uint8_t *pkt, size_t len, uint8_t *next_dbc);

/* The underrun template for the format of pkt (len >= 8): its CIP with DBC = the next DBC, and for
 * formats with an SYT field (FMT b5 clear: DV, 61883-1 Table 5) SYT = 0xFFFF; HDV (FMT 0x20) keeps
 * quadlet 1 (FDF). This is what pout_cip's own empty packets look like. 0 or -1. */
int marvin_itrec_cip_template(const uint8_t *pkt, size_t len, uint8_t out[MARVIN_ITREC_CIP]);

/* ------------------------------------------------------------------ writer */

typedef struct {
    int chunk_packets;           /* 1..256 (reg 61 + 1); 0 = 32 */
    int single_ep;               /* nonzero: every chunk on EP 0x02 (reg 60 b5) */
    marvin_aplay_chunk_fn on_chunk; /* required: (user, ep, data, chunk_packets * 512) */
    void *user;
} marvin_itrec_config_t;

typedef struct {
    marvin_itrec_config_t cfg;
    uint8_t *buf;
    size_t cap, len, chunk_bytes;
    uint8_t seq;                 /* seq8 of the next record */
    uint8_t next_dbc;            /* flags of the last packet record (the next DBC) */
    int have_dbc;
    uint32_t chunk_idx;
    uint64_t records, chunks, packets, data_packets, empty_packets, templates, pad_bytes;
} marvin_itrec_writer_t;

void marvin_itrec_config_default(marvin_itrec_config_t *cfg);
/* 0, or -1 for bad arguments / out of memory. */
int marvin_itrec_init(marvin_itrec_writer_t *w, const marvin_itrec_config_t *cfg);
void marvin_itrec_free(marvin_itrec_writer_t *w);
/* Matches an IT reset (reg 60 = 00, alt re-selected): seq8 0, next chunk on EP 0x02, unsent bytes
 * dropped, counters cleared. */
void marvin_itrec_reset(marvin_itrec_writer_t *w);

/* One iso packet (tag 1): pkt = CIP + data as on the wire, len a multiple of 4, 0..1024. Flags =
 * marvin_itrec_cip_next_dbc(pkt) (a zero-length packet: the previous packet's, 0 if none). 0 or -1. */
int marvin_itrec_add_packet(marvin_itrec_writer_t *w, const uint8_t *pkt, size_t len);
/* The underrun template (tag 2, 8 bytes): after each reset before the first packet, and at a format
 * switch. 0 or -1. */
int marvin_itrec_add_template(marvin_itrec_writer_t *w, const uint8_t cip[MARVIN_ITREC_CIP]);
/* Any record (tests): tag 0..15, flags, len <= 4095. */
int marvin_itrec_add_raw(marvin_itrec_writer_t *w, unsigned tag, uint8_t flags, const uint8_t *payload, size_t len);
/* Pads to the next chunk boundary and hands the chunk out (no-op on a boundary); marvin_aplay_flush's rule. */
int marvin_itrec_flush(marvin_itrec_writer_t *w);
/* Bytes waiting for the current chunk to fill. */
size_t marvin_itrec_pending(const marvin_itrec_writer_t *w);

/* ------------------------------------------------------------------ status block (60..81) */

typedef struct {
    uint8_t control, chunk_m1, chan_tag, speed_sy, status;
    unsigned channel, tag, speed, sy;
    int on, framing_error, err_code, playing, pending, template_ok, block_overrun;
    unsigned next_assign, next_free;     /* reg 65 b3:0, b7:4 */
    unsigned ring_free_quadlets;         /* 0..1280 */
    uint16_t data_packets, host_empties, underruns, skipped;
    uint8_t debt, wb_errors;             /* writebacks whose event code != 0x11 (sat) */
    uint32_t last_wb, first_wb;          /* 72-75 (read 0 in the image); 76-79: timeStamp of the first block that took a host packet, 78 b0 = it came (0 = none) */
    uint16_t records, out_packets;
    uint8_t odd_fetches, writebacks, seq_expected;
    uint8_t in_flight;                   /* reg 81: blocks assigned and not yet freed (5 bits, saturating at 31) */
} marvin_itrec_status_t;

/* regs = the bytes read from register 0x60 on, len >= 0x22. 0 or -1. */
int marvin_itrec_status_decode(marvin_itrec_status_t *st, const uint8_t *regs, size_t len);

/* Writeback quadlet fields: event code (xferStatus 4:0), timeStamp cycle (12:0), seconds low 3 bits (15:13). */
unsigned marvin_itrec_wb_event(uint32_t wb);
unsigned marvin_itrec_wb_cycle(uint32_t wb);
unsigned marvin_itrec_wb_sec3(uint32_t wb);
/* 1 if the writeback's timeStamp is cycle S (seconds*8000 + count; seconds low 3 bits compared). */
int marvin_itrec_wb_is_cycle(uint32_t wb, uint32_t s);
/* Extends a wrapping 16-bit counter: returns the 64-bit total given the previous total. */
uint64_t marvin_itrec_extend16(uint64_t prev, uint16_t now);
/* The same for an 8-bit counter (reg 6e, host empties skipped). */
uint64_t marvin_itrec_extend8(uint64_t prev, uint8_t now);
/* The status line text (one line, no newline) for tools. */
void marvin_itrec_status_line(const marvin_itrec_status_t *st, char *out, size_t cap);

/* ------------------------------------------------------------------ drain parser (9d..) */

/* One record of the stream-0 record stream: type 1 reply, 2 event, 3 event+, 4 notice. */
typedef void (*marvin_itrec_rec_fn)(void *user, unsigned type, const uint8_t *payload, unsigned len);

typedef struct {
    marvin_itrec_rec_fn on_record;
    void *user;
    int synced;                  /* 0: skipping to a record boundary (start, after a gap) */
    int pops_valid;
    uint16_t pops;               /* expected pop count of the next read */
    uint16_t skip_to;            /* resync: the stream position of the next boundary */
    int skip_valid;
    unsigned hdr;                /* header bytes collected (0..2) */
    uint8_t h0;
    unsigned type, len, have;
    uint8_t rec[4096];
    unsigned waiting;            /* reg 9d of the last read */
    uint64_t reads, bytes, pads, records, gaps, skipped;
} marvin_itrec_drain_t;

void marvin_itrec_drain_init(marvin_itrec_drain_t *d, marvin_itrec_rec_fn fn, void *user);
/* Back to the start state (unsynced). */
void marvin_itrec_drain_reset(marvin_itrec_drain_t *d);
/* rd = the n bytes of one read from 9d (n >= 3): fill, pop count u16 LE, then n - 3 popped bytes.
 * Pads (0x00 where a record would start) pop nothing (GUESS: the FIFO returns 0x00 when empty and
 * does not count it). A pop count other than the expected one (previous + non-pad bytes) is a gap:
 * the partial record is dropped and the parser skips to the boundary 9e-9f + 9d of a read (records
 * are committed whole, so committed = popped + waiting is a boundary). The first read syncs at once
 * when its pop count is 0 (GUESS: the count starts at 0 with the FIFO), else the same way.
 * Returns the records delivered, -1 for n < 3, -2 when a gap was seen in this read. */
int marvin_itrec_drain_feed(marvin_itrec_drain_t *d, const uint8_t *rd, size_t n);

/* ------------------------------------------------------------------ FPGA IT engine model */

typedef struct {
    unsigned len;                /* bytes on the wire (0, 8, data) */
    uint8_t data[MARVIN_ITREC_MAX_PACKET];
    int underrun;                /* 1: an underrun block (template / zero length) */
    long host_index;             /* index of the host packet record (0 = first after reset), -1 underrun */
    uint32_t cycle;              /* seconds*8000 + count it went out in */
} marvin_itrec_wire_t;

typedef struct {
    int chunk_packets;           /* 0 = 32 */
    int fetch_ahead;             /* blocks assigned ahead of the one transmitted (P); 0 = 2 */
    uint8_t wb_event;            /* event code of the status writebacks; 0 = ack_complete (0x11) */
    int no_status;               /* 1: the FW3226 writes no IT status (phase3 open question 3) */
    uint8_t control;             /* reg 60 (b0 must be set to run) */
    uint32_t start_cycle;        /* seconds*8000 + count of the first transmitted block */
} marvin_itrec_model_config_t;

typedef struct marvin_itrec_model marvin_itrec_model_t;

/* NULL on bad config / out of memory. */
marvin_itrec_model_t *marvin_itrec_model_new(const marvin_itrec_model_config_t *cfg);
void marvin_itrec_model_free(marvin_itrec_model_t *m);
/* An IT reset (60 = 00 then 60 = control): everything cleared, next chunk EP 0x02. */
void marvin_itrec_model_reset(marvin_itrec_model_t *m, uint8_t control);
/* One bulk OUT transfer (ep 0x02 / 0x06, a multiple of 512 bytes), queued (the FX2 + host side is
 * unbounded here) and parsed as far as the ring has room. 0 or -1. */
int marvin_itrec_model_feed(marvin_itrec_model_t *m, int ep, const uint8_t *data, size_t len);
/* OUT bytes received but not yet parsed (held by back-pressure). */
size_t marvin_itrec_model_queued(const marvin_itrec_model_t *m);
/* One bus cycle: assigns blocks up to fetch_ahead ahead, transmits the oldest, frees its ring space
 * (status writeback ack_complete), parses more OUT bytes. Fills *out. */
void marvin_itrec_model_cycle(marvin_itrec_model_t *m, marvin_itrec_wire_t *out);
/* The register block 60..81 as the FPGA would return it. */
void marvin_itrec_model_regs(const marvin_itrec_model_t *m, uint8_t regs[MARVIN_ITREC_STATUS_BYTES]);

#ifdef __cplusplus
}
#endif

#endif
