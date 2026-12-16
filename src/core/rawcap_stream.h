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

/* The packet stream of the rawcap FPGA design (fpga/rawcap/README.md): 512-byte packets on
 * EP 0x82, each an 8-byte header and 504 bytes of payload. No libusb here: the parser only
 * takes bytes, so it is unit-tested (tests/test_rawcap_stream.c) and usable from any front end.
 *
 * Header: [0] 'V' (0x56) video or 'A' (0x41) audio; [1] format (bits 5:0, the design's
 * register 03) | 0x40 video samples were dropped since the last video header | 0x80 audio
 * overflow; [2..5] sequence number (u32 LE, every packet, from 0 at stream start);
 * [6..7] u16 LE: video = sample pairs dropped since the last video header (0xffff = at least
 * that many), audio = frames in the packet (125).
 * Video payload: an MSB-first bit stream of samples of 8, 7 or 6 bits (format bits 1:0 = 0, 1, 2);
 * 504 bytes always hold whole samples (504, 576, 672).
 * Audio payload: u32 LE time stamp (video sample-pair clock, LLC/2, of the first frame) and 125
 * frames of s16 LE left, right. */

#ifndef RAWCAP_STREAM_H
#define RAWCAP_STREAM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RAWCAP_PACKET        512
#define RAWCAP_HEADER        8
#define RAWCAP_PAYLOAD       504
#define RAWCAP_AUDIO_FRAMES  125
#define RAWCAP_MAX_SAMPLES   672   /* samples in one video packet at 6 bits */

/* format register (design register 03, header byte 1 bits 5:0) */
#define RAWCAP_FMT_DEPTH_MASK  0x03   /* 0 = 8 bits, 1 = 7, 2 = 6 */
#define RAWCAP_FMT_ROUND       0x04   /* round to nearest instead of truncating */
#define RAWCAP_FMT_DECIMATE    0x08   /* one byte per LLC/2 pair instead of both */
#define RAWCAP_FMT_SECOND      0x10   /* with DECIMATE: keep the pair's second byte */

#define RAWCAP_FLAG_VDROP      0x40
#define RAWCAP_FLAG_AOVF       0x80

int rawcap_fmt_bits(uint8_t fmt);                 /* 8, 7 or 6 */
size_t rawcap_fmt_samples(uint8_t fmt);           /* samples per video packet */

/* What the design makes of the 8-bit value v in format fmt, as the host sees it after
 * rawcap_unpack(): reduced (truncated or rounded, saturating) and shifted back up. */
uint8_t rawcap_reduce(uint8_t v, uint8_t fmt);

/* Unpacks one video payload into 8-bit samples (the reduced value shifted back up: a 6-bit v
 * becomes v << 2). out holds RAWCAP_MAX_SAMPLES. Returns the sample count. */
size_t rawcap_unpack(const uint8_t *payload, int bits, uint8_t *out);

typedef struct {
    /* video samples in capture order: with both bytes of each pair, even and odd samples are the
     * two ADC phases (Y and C in S-Video mode) */
    void (*video)(void *user, const uint8_t *samples, size_t n);
    /* the FPGA dropped this many sample pairs before the next video samples */
    void (*video_gap)(void *user, uint64_t pairs, int saturated);
    void (*audio)(void *user, const int16_t *lr, size_t frames, uint32_t ts);
    /* a packet sequence gap (packets lost between the device and the parser) */
    void (*seq_gap)(void *user, uint32_t expected, uint32_t got);
    void *user;
} rawcap_sink_t;

typedef struct {
    rawcap_sink_t sink;
    int have_seq;
    uint32_t next_seq;
    int have_fmt;
    uint8_t fmt;
    uint64_t packets, video_packets, audio_packets, bad_packets;
    uint64_t seq_gaps, lost_packets;
    uint64_t dropped_pairs, drop_saturated;
    uint64_t video_samples, audio_frames;
    int audio_overflow;
    int format_changed;
} rawcap_parser_t;

void rawcap_parser_init(rawcap_parser_t *p, const rawcap_sink_t *sink);

/* One 512-byte packet. Returns 0, or -1 for a packet that is neither video nor audio (counted in
 * bad_packets, not passed on). */
int rawcap_parse_packet(rawcap_parser_t *p, const uint8_t *pkt);

/* Builds a packet (for tests and the loopback): header from the fields, payload as given. */
void rawcap_build_header(uint8_t *pkt, char type, uint8_t flags_fmt, uint32_t seq, uint16_t extra);

/* Packs n samples (their top bits) MSB-first into out (the FPGA's packer, for tests).
 * Returns the bytes written; n * bits must be a multiple of 8. */
size_t rawcap_pack(const uint8_t *samples, size_t n, int bits, uint8_t *out);

#ifdef __cplusplus
}
#endif

#endif /* RAWCAP_STREAM_H */
