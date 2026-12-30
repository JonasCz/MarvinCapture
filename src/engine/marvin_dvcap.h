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

/* The pure parts of MarvinFpgaTool fw-dv-capture (docs/reference/fpga-tool.md, docs/reference/fpga-dv.md#hardware-results):
 * the receive channel from the source's oPCR, the capture summary (framing overhead,
 * 1394-side vs USB-side loss, throughput), and the decoder of the dv image's raw IR mode (register
 * 98 b2: the FW3226's buffer-fill + isochHeader writes, header / payload / trailer quadlets as they
 * were written, handed over by p1394_tunnel_t.ir_raw_fn) with its dump file format. The raw decoder
 * answers the phase-2 open questions 1-3 and 5: the header and trailer layout, the payload byte
 * order and the xferStatus event codes, and whether every packet starts a buffer (descriptor re-read). */

#ifndef MARVIN_DVCAP_H
#define MARVIN_DVCAP_H

#include "marvin_dvrec.h"

#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- the channel ------------------------------------------------------------------------------ */

#define MARVIN_DVCAP_BROADCAST_CHANNEL 63

enum { MARVIN_DVCAP_CH_OVERRIDE = 0, MARVIN_DVCAP_CH_OPCR, MARVIN_DVCAP_CH_BROADCAST };

/* The IR channel: override (0-63; -1 = none) wins; else the oPCR's channel (bits 21:16) when an oPCR
 * was read (have_opcr) and it is on-line (bit 31); else 63, the DV broadcast channel. *why (may be
 * NULL) gets MARVIN_DVCAP_CH_*. */
unsigned marvin_dvcap_channel(int override, int have_opcr, uint32_t opcr, int *why);

/* --- the capture summary ----------------------------------------------------------------------- */

typedef struct {
    double secs;                   /* receive time (IR start to stop) */
    double data_secs;              /* first to last record (0: use secs): the rates and the empty-packet
                                    * estimate, so a deck that starts late does not count as empties */
    const marvin_dvrec_stats_t *rec;  /* marvin_dvrec's counters */
    /* marvin_fpkt, stream 1 */
    uint64_t s1_packets, s1_lost, s1_dropped, s1_framing_errors, s1_records, s1_record_bytes, s1_pad_bytes;
    uint64_t usb_bytes;            /* bytes read on both endpoints, every stream */
    /* the image and the host's IR handling */
    uint64_t ir_resyncs;           /* the image's parser resynchronised at a packet boundary (dv register 9b,
                                    * u8 deltas summed): FW3226 IR FIFO overflows / cut packets */
    uint64_t ir_restarts;          /* the host restarted IR (a desync that did not resync, a silent context) */
    uint64_t ir_restarts_end;      /* of those, the silent restarts after the source ended (marvin_dvcap_wd_end_restarts):
                                    * no packet at all, nor a record, came after them: an edge, not a loss */
} marvin_dvcap_sum_in_t;

typedef struct {
    int fmt;                       /* MARVIN_DVREC_FMT_DV / _MPEG2TS of the last CIP, -1 none */
    double data_mb_s, usb_mb_s, frames_s, ts_s;
    /* framing overhead over the data bytes (DIF blocks / source packets): the records' own (2-byte
     * headers + full CIPs) and with the 512-byte USB packets of stream 1 (12-byte header + CRC and
     * the flush padding) */
    double record_overhead_pct, usb_overhead_pct;
    /* empty (CIP-only) packets the image skipped: DV sends one packet per 125 us cycle, so
     * 8000 / s - data packets; an estimate (0 for HDV / no data) */
    uint64_t empty_est;
    /* loss: 1394 side = DBC breaks (data blocks; for DV one block = one packet), USB side =
     * stream-1 packets lost + records the FPGA dropped */
    uint64_t lost_1394_blocks, lost_usb_packets, lost_usb_records;
    /* DV, resolved past the 8-bit DBC (marvin_dvrec): packets and whole frames lost; breaks not resolved;
     * packets dropped as damaged (type 3: cut by an overflow) */
    uint64_t lost_1394_packets, lost_frames, breaks_unresolved, damaged_packets;
    int no_data;                   /* no record arrived at all (nothing lost: not a loss / damage result) */
    int clean;                     /* no loss, no desync-type damage (bad records, byte order, partial frames);
                                    * edges (marvin_dvrec's edge frames, ir_restarts_end) do not count */
    uint64_t edge_frames;          /* DV frames partial only at the join / cut (marvin_dvrec edge_frames) */
} marvin_dvcap_sum_t;

void marvin_dvcap_summary(const marvin_dvcap_sum_in_t *in, int fmt, marvin_dvcap_sum_t *out);

/* The summary as text lines ("fw-dv-capture: " prefixed). */
void marvin_dvcap_summary_print(FILE *fp, const marvin_dvcap_sum_in_t *in, const marvin_dvcap_sum_t *s);

/* --- the IR watchdog (fw-dv-capture's restart decision) ---------------------------------------- */

/* Fed once per poll (~100 ms) with the dv image's parser status and the stream state; says when the
 * host should restart IR (stop the context, 98 = 0, 1, start; then marvin_dvrec_reset). Hardware round 8:
 * a FW3226 IR FIFO overflow desynced revision 3's parser until the host's next 1 s status poll (~0.9 s
 * of tape lost each time). Revision 4 resyncs by itself (99 b0 only while it hunts, 9b counts); the host
 * restarts only on a desync lasting two polls (revision 3: the first), a dead / stopped context, or a
 * silent one (data came, then for silent_ms neither a record nor a packet (9a) while it runs; the wait
 * doubles after each silent restart, up to 8 s: a source that really stopped sends nothing either).
 * Bounded: one restart per gap_ms; max_restarts in all for a desync or a dead context, and max_restarts in a row for silence:
 * once the source sends again they count from 0, and after 10 s of that the wait is back at its shortest, so that an evening
 * of stopped decks does not use up what a real fault needs. Silence that is expected (quiet) is not looked at. */
enum { MARVIN_DVCAP_WD_NONE = 0, MARVIN_DVCAP_WD_DESYNC, MARVIN_DVCAP_WD_DEAD, MARVIN_DVCAP_WD_SILENT };

typedef struct {
    /* configuration (marvin_dvcap_wd_init: 300 / 2000 / 20) */
    unsigned silent_ms0, gap_ms, max_restarts;
    int self_resync;               /* image revision 4: the parser resyncs by itself, 9b exists */
    /* counters */
    unsigned restarts, restarts_desync, restarts_dead, restarts_silent, refused;
    unsigned trailing_silent;      /* silent restarts since the last IR activity (a record or a packet, 9a) */
    uint64_t resyncs;              /* 9b deltas */
    unsigned last_resyncs;         /* resyncs counted by the last poll */
    /* state */
    unsigned silent_ms;
    int have_regs, desync_polls;
    uint8_t p9a, r9b;
    uint64_t records, t_quiet, t_restart;
} marvin_dvcap_wd_t;

typedef struct {
    uint64_t now_ms;
    int regs_ok;                   /* 99 / 9a / 9b read */
    uint8_t s99, p9a, r9b;
    uint64_t records;              /* marvin_dvrec records so far */
    int had_data;                  /* a record has arrived since IR start */
    int quiet;                     /* the source is not expected to send now: a deck that winds */
    int ctl_ok;                    /* ContextControl read this poll */
    uint32_t ctl;
} marvin_dvcap_wd_in_t;

void marvin_dvcap_wd_init(marvin_dvcap_wd_t *w, int self_resync, uint64_t now_ms);

/* One poll: MARVIN_DVCAP_WD_* (NONE, or the reason to restart now). *refused (may be NULL) = 1 when a
 * restart was due but the bound held it back. Call marvin_dvcap_wd_restarted() after the restart. */
int marvin_dvcap_wd_poll(marvin_dvcap_wd_t *w, const marvin_dvcap_wd_in_t *in, int *refused);

/* After the restart: the new 9a / 9b values (regs_ok 0: unknown), the time. */
void marvin_dvcap_wd_restarted(marvin_dvcap_wd_t *w, int why, uint64_t now_ms, int regs_ok, uint8_t p9a, uint8_t r9b);

/* Whether a ContextControl read is wanted this poll (a desync or silence is pending). */
int marvin_dvcap_wd_wants_ctl(const marvin_dvcap_wd_t *w, const marvin_dvcap_wd_in_t *in);

const char *marvin_dvcap_wd_reason(int why);

/* At the stop: the silent restarts that came after the source ended (no record and no packet, 9a,
 * after them; records = marvin_dvrec's records at the stop, so a record after the last poll counts). The
 * channel was silent before such a restart and stayed silent after it: the talker had stopped; had the
 * context been stuck, the restart would have brought the packets back. Any other restart is a loss
 * (sum_in ir_restarts). */
unsigned marvin_dvcap_wd_end_restarts(const marvin_dvcap_wd_t *w, uint64_t records);

/* --- the raw IR mode decoder -------------------------------------------------------------------- */

#define MARVIN_DVCAP_RAW_BUF     4096u    /* the raw buffer (region 2 + 0xF000) */
#define MARVIN_DVCAP_RAW_MAX_LEN 4096u    /* longest dataLength taken as a header */
#define MARVIN_DVCAP_FILL_RUN    4u       /* identical fill quadlets that mark a cut packet */

/* One packet as the FW3226 wrote it (buffer-fill + isochHeader, OHCI 1.1 10.6). */
typedef struct {
    uint64_t index;                /* packets since the start */
    uint32_t off;                  /* buffer offset of its header quadlet */
    uint32_t header;               /* the header quadlet as written (a value) */
    unsigned len, tag, channel, tcode, sy;
    int header_swapped;            /* 1: the header only made sense byte-swapped (taken so) */
    uint32_t trailer;              /* xferStatus 31:16 (ContextControl 15:0), timeStamp 15:0 */
    unsigned xfer_status, event, run, timestamp, cycle;   /* cycle = timeStamp 12:0 */
    int truncated;                 /* a gap cut the payload short (no trailer seen) */
    /* FW3226 IR FIFO overflow fill (hardware round 8): a run of >= MARVIN_DVCAP_FILL_RUN identical payload
     * quadlets that look like an xferStatus with run clear (b31 0, bits 30:21 0, event 20:16 != 0,
     * e.g. 00144233 repeated): the packet was cut there and its tail filled. fill_at = payload byte
     * offset of the run (-1 none), fill_quadlets its length, fill_value the quadlet. */
    int fill_at;
    unsigned fill_quadlets;
    uint32_t fill_value;
    /* payload bytes as AD[7:0] first (wire order if the FW3226 does not swap), up to len */
    const uint8_t *payload;
    unsigned payload_len;
    /* the CIP read in that order (cip_rc) and with each quadlet byte-reversed (cip_rc_swapped):
     * marvin_dvrec_cip_parse's 0 ok / 1 swapped / -1 bad; -2 = no CIP (len < 8) */
    int cip_rc, cip_rc_swapped;
    marvin_dvrec_cip_t cip;
} marvin_dvcap_raw_packet_t;

typedef struct {
    uint64_t quadlets, packets, empty, data, truncated;
    uint64_t bad_headers;          /* quadlets skipped looking for a header */
    uint64_t gaps;                 /* offset jumps / marvin_dvcap_raw_gap(): events lost on the way */
    uint64_t header_swapped;
    uint64_t at_buffer_start;      /* packets whose header was at offset 0 */
    uint64_t descriptor_wraps;     /* packets that continued from offset 0xffc to 0 */
    uint64_t cip_wire, cip_swapped, cip_bad;      /* data packets' CIP: ok as written / ok byte-reversed / neither */
    uint64_t dif_ok_wire, dif_ok_swapped;          /* DV: first DIF block ID valid as written / byte-reversed */
    uint64_t run_clear;            /* trailers without b31 (run) */
    uint64_t fill_packets;         /* packets cut and filled (fill_at >= 0): FW3226 IR FIFO overflow */
    uint64_t fill_quadlets;        /* fill quadlets in them */
    uint32_t first_fill;           /* the first fill quadlet seen */
    uint64_t events[32];           /* xferStatus event codes */
    uint64_t dbc_breaks;           /* DBC not continuous across data packets (as written) */
    uint64_t cycle_jumps;          /* timeStamp cycle not +1 from the previous packet (mod 8000) */
    uint64_t channels;             /* bit n: channel n seen */
    unsigned tags;                 /* bit n: tag n seen */
    unsigned len_min, len_max;     /* data packets' dataLength */
    uint64_t len_hist[4];          /* dataLength 8 / 488 (DV) / 8 + k * 192 (HDV) / other */
    uint32_t first_header, first_trailer, first_data_header, first_data_trailer;
    uint8_t first_cip[8];
} marvin_dvcap_raw_stats_t;

typedef void (*marvin_dvcap_raw_packet_fn)(void *user, const marvin_dvcap_raw_packet_t *p);

typedef struct {
    marvin_dvcap_raw_stats_t st;
    marvin_dvcap_raw_packet_fn on_packet;
    void *user;
    /* state */
    int state;                     /* 0 header, 1 payload, 2 trailer */
    int have_off;
    uint32_t next_off;
    marvin_dvcap_raw_packet_t cur;
    unsigned need;                 /* payload quadlets still to come */
    uint8_t buf[MARVIN_DVCAP_RAW_MAX_LEN + 4];
    unsigned nbuf;
    int have_prev_dbc, have_prev_cycle;
    unsigned prev_dbc_next, prev_cycle;
    uint32_t pkt_first_off;
} marvin_dvcap_raw_t;

void marvin_dvcap_raw_init(marvin_dvcap_raw_t *d, marvin_dvcap_raw_packet_fn fn, void *user);
/* One raw IR write: off = offset in the 4 KB raw buffer, q = the quadlet (AD[7:0] = its low byte). */
void marvin_dvcap_raw_feed(marvin_dvcap_raw_t *d, uint32_t off, uint32_t q);
/* Events were lost (a stream-0 loss): the packet in progress ends truncated, the next header is searched. */
void marvin_dvcap_raw_gap(marvin_dvcap_raw_t *d);
/* End: a packet in progress is delivered truncated. */
void marvin_dvcap_raw_finish(marvin_dvcap_raw_t *d);

/* The answers to the open questions from the counters, as text lines. Returns 1 if the layout is as
 * docs/reference/fpga-dv.md#what-the-fw3226-writes assumes (headers parse unswapped, CIPs in wire order, trailers
 * with run set, ack_complete on every packet), 0 if anything differs. */
int marvin_dvcap_raw_report(FILE *fp, const marvin_dvcap_raw_stats_t *s);

/* One packet as a line (header, trailer, CIP, first payload bytes). */
void marvin_dvcap_raw_packet_print(FILE *fp, const marvin_dvcap_raw_packet_t *p);

/* OHCI event code name ("ack_complete", "evt_overrun", ...; "?" if reserved). */
const char *marvin_dvcap_event_name(unsigned code);

/* --- the raw dump file (text): "# ..." comment lines, "OFF DATA" (3 + 8 hex digits) per quadlet,
 * "gap" where events were lost. */
void marvin_dvcap_dump_quadlet(FILE *fp, uint32_t off, uint32_t q);
void marvin_dvcap_dump_gap(FILE *fp);
/* A dump line: 1 = a quadlet (*off, *q), 2 = a gap, 0 = comment / blank, -1 = not a dump line. */
int marvin_dvcap_dump_parse(const char *line, uint32_t *off, uint32_t *q);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_DVCAP_H */
