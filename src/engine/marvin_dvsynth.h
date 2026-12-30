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

/* A synthesizer of the dv image's USB stream (hardware-free; for tests, fixtures and tools): DV
 * frames (IEC 61883-2) and HDV transport stream packets (61883-4) in, the 512-byte packets the dv
 * image sends on EP 0x82 / EP 0x86 out, exactly as the image makes them:
 *
 *  1. Isochronous packets as a camera sends them. DV: one packet per 6 DIF blocks (480 bytes) behind
 *     the CIP (SID cfg.sid, DBS 0x78, FN 0, FMT 0x00, FDF 0x80 for 625/50 else 0x00, DBC +1 per
 *     packet; SYT: a cycle-based value on a frame's first packet, 0xFFFF on the others). HDV: n source
 *     packets (4-byte SPH + 188-byte TS packet) behind the CIP (DBS 6, FN 3, SPH 1, FMT 0x20, FDF 0,
 *     DBC +8 per source packet).
 *  2. The records of fpga/dv/dv_ir.v (docs/reference/fpga-dv.md#ir-records) on stream 1: one
 *     per non-empty packet; type 2 (full: the 8 CIP bytes + the data) on the first record after a
 *     (re)start, when the static fields (CIP bytes 0-2, 4-5) differ from the previous non-empty
 *     packet's, when the DBC is not the previous record's DBC + its data blocks, and after a packet
 *     with a bad xferStatus; type 3 instead of 2 for the record right after a damaged one; type 1
 *     (compact: the data only) otherwise. Empty (CIP-only) packets give no record and change nothing
 *     (they carry the DBC of the next data block). SYT is never compared.
 *  3. The common packetizer (docs/reference/stream-format.md): the record stream cut into 500-byte
 *     payloads, header (stream 1, design id 1, version 1, sequence number from 0, offset of the first
 *     record boundary, flag "start" on the first packet after a (re)start, no drops: dv_ir never
 *     drops, it back-pressures), CRC-32. The rest of a packet is padded with 0x00 only by
 *     marvin_dvsynth_pad() / marvin_dvsynth_flush() / marvin_dvsynth_restart() (the image pads after 1 ms
 *     without a full packet; at DV/HDV rates that happens only when the data stops).
 *  4. The endpoints (cfg.ep_mode): 0 = alternating EP 0x82 / EP 0x86, starting on EP 0x82 (the image
 *     prefers the endpoint it did not use last, and both have room when the host keeps up); 1 =
 *     EP 0x82 only (register 05 b4); 2 = alternating, but now and then (pseudo-random, cfg.seed) the
 *     preferred endpoint is "full" and the packet goes to the same one as the last. Arrival order
 *     (cfg.xfer_packets): 0 = each packet is output as it is made; n = per endpoint, packets are held
 *     and output n at a time, as host bulk transfers of n x 512 bytes complete (so the two endpoints'
 *     packets arrive interleaved in runs, as on a real host); marvin_dvsynth_flush() outputs the rest.
 *
 * Faults (all off by default; the indices count from the synthesizer's creation):
 *  - 1394-side loss: data packets (non-empty isochronous packets, index from 0) that never reach the
 *    image. Their DBC still advances, so the next record is full with a DBC break (unless the loss
 *    is a multiple of 256 data blocks: the image cannot see that either).
 *  - USB-side loss: USB packets (index = order made, from 0) that are made (sequence number used) but
 *    never output: a marvin_fpkt loss.
 *  - Damaged packets: recorded with a bad xferStatus (the FW3226 cut it on an IR FIFO overflow and
 *    filled its tail: the second half of its data is overwritten with a fill quadlet); the next
 *    record is type 3 (full).
 *  - Empty packets: cfg.empty_every inserts one after every n DV data packets (no record: only
 *    counted); marvin_dvsynth_iso() with n = 0 does the same by hand.
 *
 * Not thread-safe. Pure C11, no I/O. */

#ifndef MARVIN_DVSYNTH_H
#define MARVIN_DVSYNTH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The "dv image USB dump" file (replay fixtures, tests/make_dvusb.c): the 8-byte magic, then units
 * of MARVIN_DVUSB_UNIT bytes: 1 byte endpoint index (0 = EP 0x82, 1 = EP 0x86) + the 512-byte packet,
 * in arrival order. */
#define MARVIN_DVUSB_MAGIC  "MCDVUSB1"
#define MARVIN_DVUSB_MAGIC_LEN 8
#define MARVIN_DVUSB_UNIT   513

/* 1 if head (n bytes, the start of a file) begins with MARVIN_DVUSB_MAGIC, else 0. */
int marvin_dvusb_is_dump(const uint8_t *head, size_t n);

#define MARVIN_DVSYNTH_DV_PACKET 480  /* 6 DIF blocks */
#define MARVIN_DVSYNTH_MAX_DATA  4079 /* the image's limit: dataLength 8 + data <= 4087 */

/* One USB packet (MARVIN_FPKT_SIZE = 512 bytes) for endpoint index ep (0 = EP 0x82, 1 = EP 0x86);
 * pkt is valid during the call only. */
typedef void (*marvin_dvsynth_out_fn)(void *user, unsigned ep, const uint8_t *pkt);

typedef struct {
    marvin_dvsynth_out_fn out;
    void *user;
    unsigned ep_mode;         /* 0 alternate, 1 EP 0x82 only, 2 alternate with random "full" */
    unsigned xfer_packets;    /* 0 = output each packet at once; n = n per endpoint at a time */
    uint32_t seed;            /* ep_mode 2 */
    unsigned sid;             /* CIP source node id (0..63) of the DV / HDV helpers */
    unsigned dbc_start;       /* first DBC of the DV / HDV helpers (0..255) */
    unsigned empty_every;     /* DV helper: an empty CIP-only packet after every n data packets (0: none) */
    /* faults (n = 0: off) */
    uint64_t drop_iso_at;     /* 1394 loss: data packets drop_iso_at .. + drop_iso_n - 1 */
    unsigned drop_iso_n;
    uint64_t drop_usb_at;     /* USB loss: USB packets drop_usb_at .. + drop_usb_n - 1 */
    unsigned drop_usb_n;
    uint64_t damage_at;       /* bad xferStatus: data packets damage_at .. + damage_n - 1 */
    unsigned damage_n;
} marvin_dvsynth_config_t;

typedef struct {
    uint64_t iso_packets;       /* data packets offered (dropped ones included) */
    uint64_t empty_packets;     /* empty packets (no record) */
    uint64_t iso_dropped;       /* lost on 1394 (no record) */
    uint64_t damaged;           /* recorded with a bad status */
    uint64_t records, compact, full, full_prev_bad;
    uint64_t record_bytes;      /* headers included */
    uint64_t usb_packets;       /* made (sequence numbers used) */
    uint64_t usb_dropped;       /* made but never output */
    uint64_t usb_out[2];        /* output per endpoint */
    uint64_t pad_bytes;
    uint64_t restarts;
    uint64_t dv_frames, ts_packets;
} marvin_dvsynth_stats_t;

typedef struct marvin_dvsynth marvin_dvsynth_t;

/* NULL when out of memory. cfg may not be NULL (cfg->out may be, then nothing is output). */
marvin_dvsynth_t *marvin_dvsynth_new(const marvin_dvsynth_config_t *cfg);
/* Frees without flushing (call marvin_dvsynth_flush() first to get everything out). */
void marvin_dvsynth_free(marvin_dvsynth_t *s);

/* One isochronous packet with the caller's CIP (8 bytes, wire order; its DBC is used as given) and
 * n data bytes (n = 0: an empty packet; n must be a whole number of data blocks of the CIP's DBS for
 * the DBC rule, and <= MARVIN_DVSYNTH_MAX_DATA). The fault indices apply. 0, or -1 for a bad n. */
int marvin_dvsynth_iso(marvin_dvsynth_t *s, const uint8_t cip[8], const uint8_t *data, unsigned n);

/* One DV frame: len 144000 (625/50) or 120000 (525/60), as len / 480 packets (plus the empty ones
 * of cfg.empty_every). 0, or -1 for another len. */
int marvin_dvsynth_dv_frame(marvin_dvsynth_t *s, const uint8_t *frame, size_t len);

/* One HDV isochronous packet of count TS packets (188 bytes each, back to back in ts; count 0 = an
 * empty packet), each behind its SPH: sph[i] if sph is not NULL, else a cycle-based time stamp.
 * count <= 21. 0, or -1 for a bad count. */
int marvin_dvsynth_hdv_packet(marvin_dvsynth_t *s, const uint8_t *ts, unsigned count, const uint32_t *sph);

/* Faults from now on (on top of the configured ones): the next n data packets are lost on 1394;
 * the next n USB packets made are not output; the next data packet is damaged. */
void marvin_dvsynth_drop_iso(marvin_dvsynth_t *s, unsigned n);
void marvin_dvsynth_damage_next(marvin_dvsynth_t *s);

/* The image's idle padding: the open packet (if any) is padded with 0x00 and made. */
void marvin_dvsynth_pad(marvin_dvsynth_t *s);
/* Streams off and on again (register 04 b0 = 0, 1, and the IR parser reset 98 = 0, 1): the open
 * packet is padded and made, every held packet output, the sequence numbers restart at 0 with the
 * start flag, the next record is full. A record never spans a restart. */
void marvin_dvsynth_restart(marvin_dvsynth_t *s);
/* End: the open packet padded and made, every held packet output. */
void marvin_dvsynth_flush(marvin_dvsynth_t *s);

/* The DBC the next DV / HDV helper packet gets. */
unsigned marvin_dvsynth_dbc(const marvin_dvsynth_t *s);

const marvin_dvsynth_stats_t *marvin_dvsynth_stats(const marvin_dvsynth_t *s);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_DVSYNTH_H */
