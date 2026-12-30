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

/* The USB stream of our own FPGA images (docs/reference/stream-format.md), host
 * side, hardware-free: CRC-32, packet header check, the two-way merge of the packets that arrive
 * on EP 0x82 and EP 0x86 back into each stream's sequence order, loss counting, and the
 * reassembly of each stream's record stream into records.
 *
 * Feed it the bytes of every completed bulk transfer (whole 512-byte packets) with the endpoint
 * they came from; it calls back once per complete record, in each stream's order. Packets of one
 * stream arrive in order on each endpoint; the merge holds a packet that is ahead of the next
 * expected sequence number until the missing one arrives on the other endpoint, or until both
 * endpoints have delivered a later packet of that stream (then the missing one is lost), or until
 * the hold limit (marvin_fpkt_config_t.window packets) or the time limit (timeout_ms, checked in
 * marvin_fpkt_feed() and marvin_fpkt_poll()) is reached (then it is counted lost too).
 *
 * Not thread-safe: one context is used from one thread at a time. */

#ifndef MARVIN_FPKT_H
#define MARVIN_FPKT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_FPKT_SIZE     512
#define MARVIN_FPKT_HEADER   8
#define MARVIN_FPKT_PAYLOAD  500
#define MARVIN_FPKT_VERSION  1       /* format version (header byte 1 b3:0, register 02) of dv, dvout, aplay */
#define MARVIN_FPKT_VERSION_ANALOG 2 /* ... of acap / araw / usbtest: records without samples, audio on its own path */
#define MARVIN_FPKT_NO_BOUNDARY 0x3ff
#define MARVIN_FPKT_STREAMS    16    /* stream types 0..15 (8..15 reserved) */
#define MARVIN_FPKT_EPS        2     /* 0 = EP 0x82 (FX2 EP2), 1 = EP 0x86 (FX2 EP6) */
#define MARVIN_FPKT_MAX_RECORD 4095

/* stream types */
enum {
    MARVIN_FPKT_ST_STATUS = 0,
    MARVIN_FPKT_ST_ISO = 1,
    MARVIN_FPKT_ST_ASYNC = 2,
    MARVIN_FPKT_ST_VIDEO = 3,
    MARVIN_FPKT_ST_AUDIO = 4,
    MARVIN_FPKT_ST_RAW = 5,
    MARVIN_FPKT_ST_MONITOR = 6,
    MARVIN_FPKT_ST_TEST = 7,
};

/* design ids */
enum {
    MARVIN_FPKT_DESIGN_DV = 0x1,
    MARVIN_FPKT_DESIGN_ACAP = 0x2,
    MARVIN_FPKT_DESIGN_APLAY = 0x3,
    MARVIN_FPKT_DESIGN_ARAW = 0x4,    /* raw analog capture + line coder (acap's records, raw mode) */
    MARVIN_FPKT_DESIGN_DVOUT = 0x5,   /* DV / HDV playout + virtual deck (docs/reference/fpga-dv.md#the-dvout-image) */
    MARVIN_FPKT_DESIGN_USBTEST = 0x6, /* USB stress test generator (MarvinUSBtest): acap's stream format */
};

/* common registers (I2C 0xf0) */
enum {
    MARVIN_FPKT_REG_MAGIC = 0x00,   /* 0x4D */
    MARVIN_FPKT_REG_DESIGN = 0x01,
    MARVIN_FPKT_REG_VERSION = 0x02,
    MARVIN_FPKT_REG_REVISION = 0x03,
    MARVIN_FPKT_REG_CTRL = 0x04,      /* b0 streams on, b1 test source on */
    MARVIN_FPKT_REG_FX2 = 0x05,       /* b1:0 full flag, b4 EP2 only; other bits read 0 */
    MARVIN_FPKT_REG_FLAGS = 0x06,     /* b0-3 FLAGA..D, b4 overflow since last read */
    MARVIN_FPKT_REG_TEST_LEN = 0x07,  /* payload 4n bytes (0: 4) */
    MARVIN_FPKT_REG_TEST_RATE = 0x08, /* 0 = flat out, n = one record every n us */
    MARVIN_FPKT_REG_PACKETS = 0x0c,   /* u32 LE */
    MARVIN_FPKT_REG_DROPPED = 0x10,   /* u32 LE */
    MARVIN_FPKT_REG_UPTIME = 0x14,    /* u32 LE, IFCLK cycles */
    MARVIN_FPKT_REG_IMAGE = 0x20,     /* image registers from here */
};
#define MARVIN_FPKT_MAGIC 0x4D
#define MARVIN_FPKT_CTRL_STREAMS 0x01
#define MARVIN_FPKT_CTRL_TEST  0x02
#define MARVIN_FPKT_FX2_EP2_ONLY 0x10

/* CRC-32 IEEE 802.3 / zlib: crc = marvin_fpkt_crc32(0, data, n), or continued with the previous
 * value. */
uint32_t marvin_fpkt_crc32(uint32_t crc, const void *data, size_t n);

typedef struct {
    unsigned stream;      /* b7:4 of byte 0 */
    unsigned flags;       /* b3:0 of byte 0 */
    unsigned design;      /* b7:4 of byte 1 */
    unsigned version;     /* b3:0 of byte 1 */
    uint32_t seq;
    unsigned offset;      /* 0..499, or MARVIN_FPKT_NO_BOUNDARY */
    unsigned dropped;     /* 0..63 (63 = 63 or more) */
} marvin_fpkt_header_t;

#define MARVIN_FPKT_FLAG_DROPPED 0x1
#define MARVIN_FPKT_FLAG_START  0x2
/* b3:2: the stream FIFO's fill quartile when the packet started (dv HDL rev 8, acap / araw rev 7;
 * 0 in older images and the others; docs/reference/device-buffers.md) */
#define MARVIN_FPKT_FLAG_FILLQ(f) (((f) >> 2) & 3u)

/* The format version packets of this design must have. */
unsigned marvin_fpkt_version_of(unsigned design);

/* Header check results */
enum {
    MARVIN_FPKT_OK = 0,
    MARVIN_FPKT_BAD_CRC = -1,
    MARVIN_FPKT_BAD_VERSION = -2,
    MARVIN_FPKT_BAD_DESIGN = -3,  /* 0 / 0xF, or not the expected one */
    MARVIN_FPKT_BAD_OFFSET = -4,  /* 500..0x3fe */
    MARVIN_FPKT_BAD_STREAM = -5,  /* reserved stream type 8..15 */
};

/* Parses and checks one 512-byte packet: CRC first, then the design's format version, the design id (any valid one
 * with expect_design 0) and the offset field. h is filled whenever the CRC is good. */
int marvin_fpkt_parse_header(const uint8_t *pkt, unsigned expect_design, marvin_fpkt_header_t *h);

/* Builds a packet (the FPGA's job; for tests and tools): header fields from h, 500 payload bytes,
 * CRC. */
void marvin_fpkt_build(uint8_t *pkt, const marvin_fpkt_header_t *h, const uint8_t *payload);

/* Called once per complete record, in stream order. payload is valid during the call only. */
typedef void (*marvin_fpkt_record_fn)(void *user, unsigned stream, unsigned rtype, const uint8_t *payload,
                                      unsigned len);

typedef struct {
    unsigned expect_design;   /* 0 = any valid design id */
    unsigned endpoints;       /* 2 (default; 0 = 2): EP2 and EP6; 1: single-endpoint mode (reg 05 b4) */
    unsigned window;          /* packets held per stream while waiting for a missing one; power of
                               * two, default 4096 (2 MB); more than the transfers queued on one
                               * endpoint, so a slow-completing endpoint never forces a loss */
    unsigned timeout_ms;      /* a missing packet is given up after this long (default 1000) */
    marvin_fpkt_record_fn on_record;
    void *user;
} marvin_fpkt_config_t;

typedef struct {
    uint64_t packets;         /* delivered in order (good CRC) */
    uint64_t lost;            /* sequence numbers never delivered */
    uint64_t loss_events;     /* runs of consecutive lost packets */
    uint64_t lost_by_timeout; /* of lost: given up on time or the hold limit, not on the two-endpoint rule */
    uint64_t cut_at_stop;     /* of lost: decided only by marvin_fpkt_flush, at the end of the stream: missing
                               * packets behind the last ones received, i.e. a read cut at the stop (its
                               * data not delivered), not a loss on the USB while streaming
                               * (docs/reference/fpga-acap.md#usb-loss-findings), and the packets held behind the first of
                               * them (not delivered: the stream ends at the cut, marvin_fpkt_flush). Report
                               * it apart from lost */
    uint64_t duplicates;      /* already delivered / held, or from before a restart */
    uint64_t restarts;        /* packets with the "first after (re)start" flag */
    uint64_t records;
    uint64_t record_bytes;    /* payload bytes of the records */
    uint64_t pad_bytes;
    uint64_t dropped;         /* records dropped by the FPGA, from the headers (sum of the counts) */
    uint64_t fillq[4];        /* delivered packets per fill quartile of the stream's FPGA FIFO (header
                               * byte 0 b3:2: below 1/4, 1/2, 3/4, from 3/4 up; all in [0] for images
                               * without it) */
    uint64_t drop_saturated;  /* packets whose drop count was 63 (63 or more) */
    uint64_t framing_errors;  /* offset field disagrees with the record stream: resynchronised */
    uint64_t broken_records;  /* partial records thrown away (loss or framing error) */
    uint64_t skipped_bytes;   /* bytes skipped while resynchronising */
    uint32_t next_seq;        /* next expected sequence number */
    unsigned held;            /* packets held now */
    unsigned held_max;
} marvin_fpkt_stream_stats_t;

typedef struct {
    uint64_t packets[MARVIN_FPKT_EPS];  /* packets fed per endpoint (all) */
    uint64_t bytes[MARVIN_FPKT_EPS];
    uint64_t crc_errors[MARVIN_FPKT_EPS];
    uint64_t bad_headers;              /* good CRC but wrong version / design / offset / stream */
    uint64_t short_bytes;              /* bytes of a transfer that were not a whole packet */
    marvin_fpkt_stream_stats_t stream[MARVIN_FPKT_STREAMS];
} marvin_fpkt_stats_t;

typedef struct marvin_fpkt marvin_fpkt_t;

/* NULL when out of memory. A NULL cfg means the defaults and no callback. */
marvin_fpkt_t *marvin_fpkt_new(const marvin_fpkt_config_t *cfg);
void marvin_fpkt_free(marvin_fpkt_t *f);

/* Feeds the data of one completed transfer from endpoint ep (0 = 0x82, 1 = 0x86); len should be
 * a multiple of 512 (the rest is counted in short_bytes and ignored). now_ms: a monotonic clock,
 * for the timeout. */
void marvin_fpkt_feed(marvin_fpkt_t *f, unsigned ep, const uint8_t *data, size_t len, uint64_t now_ms);

/* From now on the packets come on EP 0x82 only (the direct audio route: EP 0x86 has none): a missing one is
 * lost as soon as a later one arrives. */
void marvin_fpkt_one_endpoint(marvin_fpkt_t *f);

/* Gives up missing packets that have been waited for longer than timeout_ms. Call it now and then
 * when no data comes (an endpoint went quiet). */
void marvin_fpkt_poll(marvin_fpkt_t *f, uint64_t now_ms);

/* End of stream: the held packets are delivered in order; a missing one that every endpoint got past
 * is lost as while streaming. The first missing one above the lowest endpoint's last packet is a read
 * cut at the stop: the stream ends there (what is held behind it, from the other endpoint, cannot be
 * whole), and it and everything behind it, held or missing, is counted lost and cut_at_stop. */
void marvin_fpkt_flush(marvin_fpkt_t *f);

const marvin_fpkt_stats_t *marvin_fpkt_stats(const marvin_fpkt_t *f);

/* The lint gate: IMAGE.rbf.lint (scripts/re/lint_rbf.py writes it only when the image passes) must
 * exist and its first line hold the lowercase hex CRC-32 of the image. Then, one per line (each may
 * be missing in an old file; lists may be empty; other keys are ignored):
 *   allow=<pads>    pads the image may drive (push-pull)
 *   od=<pads>       open-drain pads
 *   pullup=<pads>   pads with a pull-up
 *   drive=<name>    the drive-table entry the lint checked (scripts/re/drive-table.txt; names the
 *                   image it was built as: araw for araw_cvbs)
 * <pads> = comma-separated pin numbers. */
enum {
    MARVIN_FPKT_LINT_OK = 0,
    MARVIN_FPKT_LINT_NO_IMAGE = -1, /* cannot read the image */
    MARVIN_FPKT_LINT_MISSING = -2,  /* no IMAGE.lint */
    MARVIN_FPKT_LINT_MISMATCH = -3, /* the .lint is for another image (or unreadable text) */
};
#define MARVIN_FPKT_LINT_MAX_PADS 160
typedef struct {
    uint32_t image_crc;     /* computed from the image */
    uint32_t lint_crc;      /* line 1 of the .lint */
    int has_lists;          /* an allow= line was there */
    unsigned nallow, nod, npullup;
    uint8_t allow[MARVIN_FPKT_LINT_MAX_PADS], od[MARVIN_FPKT_LINT_MAX_PADS], pullup[MARVIN_FPKT_LINT_MAX_PADS];
    char drive[48];         /* drive= ("" if missing) */
} marvin_fpkt_lint_t;

/* Reads the image and its .lint into *l; returns a MARVIN_FPKT_LINT_* value. */
int marvin_fpkt_lint_read(const char *image_path, marvin_fpkt_lint_t *l);
/* The .lint text against an image CRC (the part of marvin_fpkt_lint_read() after the file reads). */
int marvin_fpkt_lint_parse(const char *text, uint32_t image_crc, marvin_fpkt_lint_t *l);
/* crc_out (may be NULL) receives the image's CRC-32 when the image was read. */
int marvin_fpkt_lint_check(const char *image_path, uint32_t *crc_out);
const char *marvin_fpkt_lint_text(int result);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_FPKT_H */
