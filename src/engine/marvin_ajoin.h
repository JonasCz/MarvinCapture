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

/* The join of the two streams of the acap / araw images (docs/reference/fpga-acap.md#record-format): line
 * records without samples (EP 0x82 / 0x86, through marvin_fpkt) and 64-byte audio packets (EP 0x81 through the
 * FX2's ring, or EP 0x86 on the direct route). Hardware-free, no clock.
 *
 * The FPGA has one sample counter: a record carries its value at the line start, an audio packet the index
 * of its first sample. Record k owns the samples [index k, index k+1). The join holds record k until its
 * samples are there, then calls on_record and, for the samples it has of that range, on_audio (once per
 * piece without a hole). So the caller sees both in the order the FPGA made them, and a loss on either
 * path never moves audio against video: every call carries the exact, extended (64-bit) index.
 *
 * A record goes out
 *   - as soon as the audio has reached the next record's index (equal indexes: at once, so a stopped codec
 *     does not hold the picture),
 *   - with a hole, when a later audio packet has arrived (the exact loss),
 *   - without its missing samples ("given up") when records worth wait_samples have come since, or
 *     more than max_records / max_bytes are held (also the case of a codec that stops in the middle of a
 *     packet: its last 0-14 samples never come and the counter stands still). Samples that arrive after
 *     their record went out are dropped (late).
 * Time is the stream's own (sample index, line periods), so a host that stalls and then reads everything
 * at once loses nothing.
 *
 * Indexes are 16 bits on the wire (1.37 s). Each stream's is extended with the other's help: while one of
 * them runs, a loss of any length on the other is exact; with both gone, up to 1.37 s. An audio packet
 * more than MARVIN_AJOIN_LEAP samples ahead of everything known (one left over from an earlier stream, or a
 * loss of both) counts only once the packet after it continues it.
 *
 * Not thread-safe. One context per stream (the FPGA's counter starts at 0 with the stream). */

#ifndef MARVIN_AJOIN_H
#define MARVIN_AJOIN_H

#include "marvin_fpkt.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_AJOIN_PACKET      64u    /* bytes per audio packet */
#define MARVIN_AJOIN_PACKET_SAMPLES 15u /* stereo samples in it */
#define MARVIN_AJOIN_MARK        0x71u  /* its first byte (never the op of an EP1 reply) */
#define MARVIN_AJOIN_LEAP        24000u /* see above (0.5 s) */

#define MARVIN_AJOIN_TAIL        134u   /* samples the FPGA may hold back at the end: a part packet, and on
                                         * the direct route up to seven packets of a USB packet */

/* audio packet byte 1 */
enum {
    MARVIN_AJOIN_F_NOT_READY = 0x01,  /* the codec was not ready */
    MARVIN_AJOIN_F_INVALID = 0x02,    /* a sample had an invalid slot (0 sent) */
    MARVIN_AJOIN_F_LOST = 0x04,       /* samples were lost just before this packet */
};

/* 1 if this 512-byte USB packet holds eight audio packets (direct route, EP 0x86) and is no marvin_fpkt one. */
int marvin_ajoin_is_audio(const uint8_t *pkt512);

/* A record (stream 3 type 1 payload), valid during the call; index: of its first sample. */
typedef void (*marvin_ajoin_record_fn)(void *user, const uint8_t *rec, unsigned len, uint64_t index);
/* Samples [first, first + n) (interleaved stereo) of the record delivered last. */
typedef void (*marvin_ajoin_audio_fn)(void *user, uint64_t first, const int16_t *pcm, unsigned n);

typedef struct {
    unsigned wait_samples;     /* 0 = 9600 (200 ms) */
    unsigned max_records;      /* held; 0 = 6400 (200 ms of raw records, 400 ms of lines) */
    size_t max_bytes;          /* held; 0 = 8 MB */
    marvin_ajoin_record_fn on_record;
    marvin_ajoin_audio_fn on_audio;
    void *user;
} marvin_ajoin_config_t;

typedef struct {
    uint64_t records;          /* records in */
    uint64_t rec_index;        /* the newest record's sample index: it stands still without the codec's clock */
    uint64_t unknown;          /* records of other types / streams: ignored (marvin_ajoin_on_record) */
    uint64_t packets;          /* audio packets of this stream */
    uint64_t samples;          /* samples delivered */
    uint64_t malformed;        /* audio packets that are none (length, first byte, reserved bits) */
    uint64_t stray;            /* audio packets of another stream (a leap nothing continued): ignored */
    uint64_t late_samples;     /* came after their record went out, or belong to no record (before the first) */
    uint64_t lost_samples;     /* samples of delivered records that were not there */
    uint64_t lost_runs;        /* ... in this many runs */
    uint64_t lost_max;         /* ... the longest */
    uint64_t tail_samples;     /* of delivered records, behind the last packet at the flush: no loss (the
                                * FPGA sends whole packets only) */
    uint64_t tail_records;     /* records behind the end of the audio at the flush: not delivered */
    uint64_t given_up;         /* records that went out without waiting any longer (wait_samples, max_*) */
    uint64_t overflow_samples; /* audio too far ahead of the records (2.7 s): the oldest thrown away */
    uint64_t not_ready, invalid, lost_flag;    /* packets with the flag */
    unsigned held_max;         /* the most records held */
    size_t held_bytes_max;
} marvin_ajoin_stats_t;

typedef struct marvin_ajoin marvin_ajoin_t;

/* NULL when out of memory. A NULL cfg means the defaults and no callbacks. */
marvin_ajoin_t *marvin_ajoin_new(const marvin_ajoin_config_t *cfg);
void marvin_ajoin_free(marvin_ajoin_t *j);

/* The next record in stream order. One shorter than its header (7 bytes) is passed on in its place. */
void marvin_ajoin_record(marvin_ajoin_t *j, const uint8_t *rec, unsigned len);
/* Audio packets as they came from the USB: any number of whole 64-byte packets. */
void marvin_ajoin_audio(marvin_ajoin_t *j, const uint8_t *data, size_t len);

/* A marvin_fpkt_record_fn, user = the join: stream 3 type 1 records go to marvin_ajoin_record. */
void marvin_ajoin_on_record(void *user, unsigned stream, unsigned rtype, const uint8_t *payload, unsigned len);

/* The endpoint number of the CPU route's audio (EP 0x81) beside marvin_fpkt's 0 (0x82) and 1 (0x86), in the
 * read loop's callback and in marvin_ajoin_feed. */
#define MARVIN_AJOIN_EP_AUDIO 2u
/* The data of one USB transfer, whatever the route: EP 0x81's audio and the audio packets on EP 0x86 (direct
 * route; f then goes by one endpoint, marvin_fpkt_one_endpoint) into the join, the rest into f. */
void marvin_ajoin_feed(marvin_ajoin_t *j, marvin_fpkt_t *f, unsigned ep, const uint8_t *data, size_t len, uint64_t now_ms);
/* End of the stream: what is held goes out, with the audio that is there (the last record: at most as many
 * samples as the one before it had, its end is not known). The stream ends where its audio ends: records
 * more than MARVIN_AJOIN_TAIL samples past the last packet are not delivered (tail_records; on the CPU route
 * the audio stops a little before the video, so they are the stop's edge, not a loss). */
void marvin_ajoin_flush(marvin_ajoin_t *j);

/* Records held now. */
unsigned marvin_ajoin_held(const marvin_ajoin_t *j);
const marvin_ajoin_stats_t *marvin_ajoin_stats(const marvin_ajoin_t *j);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_AJOIN_H */
