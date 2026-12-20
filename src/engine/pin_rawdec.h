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

/* The araw decompressor on worker threads (docs/reference/analog-engine.md#the-araw-decompressor): coded raw
 * records (docs/reference/fpga-acap.md#the-line-coder-in-araw, the lane sets of the FPGA's line coder) in, the same records
 * with their payload decompressed out, in the same order. Hardware-free, plain C + pthreads.
 *
 * It knows only the record format and the codec (pin_acap_decode_raw, which is stateless: it takes
 * the 2-D reference line as an argument). Nothing about video decoding: its output is the raw ADC
 * bytes in capture order, which pin_acap / pin_anacap then pass to whatever frame decoder is
 * plugged in (pin_anacap_decoder_t; the Rust Y/C decoder through pin_anacap_swdec.h).
 *
 * Records are collected into batches (default 1024 records, ~33 ms of araw). A full batch is cut
 * into independent segments and decoded on the workers while the next batch fills; it is
 * delivered (on the caller's thread, in order) when the next one is full, or by pin_rawdec_flush.
 * Independence: a coded record whose lane 0 is 2-D (MED) reads as its reference the lane-0
 * samples `line_pairs` pairs earlier (record k: [k n - L, k n - L + n)); the FPGA restarts 1-D every
 * 64 records. A cut is made before record p only when no 2-D record from p on reaches back before
 * p, so segments never depend on each other; the first segment of a batch may use the end of the
 * previous batch, which is complete by then. A reference that is missing (lost records, or a
 * reference record that was not decodable) gives what pin_acap gives: such records are passed on
 * still coded, flagged PIN_RAWDEC_BAD, and pin_acap's own decoder reports them (BADCODE / noref).
 *
 * Not thread-safe towards its caller: push / flush / free from one thread. */

#ifndef PIN_RAWDEC_H
#define PIN_RAWDEC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* output flags */
enum {
    PIN_RAWDEC_DECODED = 0x01,  /* was coded: CODED cleared, payload = the raw bytes */
    PIN_RAWDEC_2D = 0x02,       /* ... its lane 0 was 2-D */
    PIN_RAWDEC_BAD = 0x04,      /* coded and not decodable here (corrupt / no reference): the
                                 * original record, still coded */
};

/* One record (stream 3, type 1 payload), valid during the call. */
typedef void (*pin_rawdec_out_fn)(void *user, const uint8_t *rec, unsigned len, unsigned flags);

typedef struct {
    int threads;               /* 0 = auto (cores - 1, at most 8), 1 = no threads: decoded on the
                                * caller's thread, N >= 2 = N workers */
    unsigned batch;            /* records per batch (1024) */
    unsigned line_pairs;       /* 2-D reference distance, = register 23-24 (864 PAL, 858 NTSC) */
    unsigned min_segment;      /* do not cut segments shorter than this (16) */
    pin_rawdec_out_fn on_record;
    void *user;
} pin_rawdec_config_t;

void pin_rawdec_config_default(pin_rawdec_config_t *cfg);

typedef struct {
    uint64_t records, coded, decoded, decoded_2d, bad, passed; /* passed: not coded raw records */
    uint64_t batches, segments;
    uint64_t coded_bytes, raw_bytes;
    unsigned threads;          /* workers running (0 = on the caller's thread) */
} pin_rawdec_stats_t;

typedef struct pin_rawdec pin_rawdec_t;

pin_rawdec_t *pin_rawdec_new(const pin_rawdec_config_t *cfg);
void pin_rawdec_free(pin_rawdec_t *d);   /* drops what is still held: flush first */

/* Any record of the stream (BT.656, raw, coded, malformed): order is kept. */
void pin_rawdec_push(pin_rawdec_t *d, const uint8_t *rec, unsigned len);
/* Decodes and delivers everything held (waits for the workers). */
void pin_rawdec_flush(pin_rawdec_t *d);
/* Records held now (filling + in flight). */
unsigned pin_rawdec_held(const pin_rawdec_t *d);

const pin_rawdec_stats_t *pin_rawdec_stats(const pin_rawdec_t *d);

/* Online CPUs (1 if not known). */
unsigned pin_rawdec_cpus(void);

#ifdef __cplusplus
}
#endif

#endif /* PIN_RAWDEC_H */
