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

/* Capture outputs of the acap / araw images (docs/handoff/acap-image.md), hardware-free: what
 * MarvinFpgaTool fw-acap-capture does with pin_acap's callbacks, and the register values it
 * writes. pin_acap itself parses the records, fills audio gaps with silence and decodes coded raw
 * records; this file turns its output into files:
 *
 *   - pin_wav_*: a streaming 16-bit PCM WAV (sizes patched at the end)
 *   - pin_acapout_raw_*: raw records (pin_acap on_raw) -> the rawcap .u8 (docs/rawcap.md: one
 *     byte per sample in capture order, Y first in S-Video); records lost in transport are filled
 *     with repeats of the last pair so the time base stays right (as MarvinRawCapture does);
 *     two-byte records delivered before the Y / C phase is known are held (up to hold_max bytes)
 *     and written Y first once it is
 *   - pin_acapout_write_txt: BASE.txt in MarvinRawCapture's key: value form
 *   - pin_acapout_tally: per-record counts pin_acap does not keep (lines per field, samples per record)
 *   - pin_acapout_image_regs / pin_acapout_ac97_init: the image registers and the codec set-up
 *
 * Not thread-safe: one object per thread at a time. */

#ifndef PIN_ACAPOUT_H
#define PIN_ACAPOUT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- WAV ---- */

typedef struct {
    FILE *f;
    unsigned rate, channels;
    uint64_t frames;     /* written */
    int error;
} pin_wav_t;

/* Writes the header (sizes 0) at the current position (the file's start). 0 or -1. */
int pin_wav_open(pin_wav_t *w, FILE *f, unsigned rate, unsigned channels);
/* Interleaved s16 frames, written little-endian. 0 or -1 (sticky). */
int pin_wav_write(pin_wav_t *w, const int16_t *pcm, unsigned frames);
/* Patches the RIFF and data sizes (clipped at the 4 GiB RIFF limit) and flushes; does not close f.
 * 0 or -1 if any write failed. */
int pin_wav_close(pin_wav_t *w);

/* ---- byte pairs ---- */

/* dst[2i] = src[2i + 1], dst[2i + 1] = src[2i] for n bytes (n even; an odd last byte is copied).
 * BT.656 UYVY -> YUY2 (avi_writer), raw Y / C order. dst may equal src. */
void pin_acapout_swap_pairs(uint8_t *dst, const uint8_t *src, size_t n);

/* ---- raw records -> .u8 ---- */

typedef struct {
    uint64_t records;        /* records written */
    uint64_t bytes;          /* bytes written in all (= samples; fill included) */
    uint64_t fill_records;   /* lost records (counter gaps), filled */
    uint64_t fill_bytes;
    uint64_t badcode;        /* coded records pin_acap could not decode (written as delivered: 0x80 filler) */
    uint64_t decimated;      /* one-byte-per-pair records */
    uint64_t held;           /* two-byte records held until the phase was known, then written Y first */
    uint64_t unknown;        /* two-byte records written as they came on VPO: phase never known for them */
    uint64_t unknown_bytes;
    uint64_t out_of_order;   /* record index not after the last one: ignored (pin_acap never does this) */
    uint64_t conflicts;      /* a later record showed the other phase (followed) */
    int phase;               /* the Y / C phase learnt: 0 Y was the 1st byte on VPO, 1 the 2nd, -1 never */
    uint64_t phase_record;   /* the record it was learnt from */
    int write_error;
} pin_acapout_raw_stats_t;

typedef struct pin_acapout_raw pin_acapout_raw_t;

/* f: the .u8 (binary). hold_max: bytes held while the phase is unknown (0 = 16 MiB); beyond it the
 * held records are written as they came (counted unknown). NULL when out of memory. */
pin_acapout_raw_t *pin_acapout_raw_new(FILE *f, size_t hold_max);
/* One record as pin_acap delivers it (flags PIN_ACAP_RAW_*). */
void pin_acapout_raw_record(pin_acapout_raw_t *w, uint64_t record, unsigned flags, const uint8_t *data,
                            unsigned len);
/* A pin_acap_raw_fn: user = the writer. */
void pin_acapout_on_raw(void *user, uint64_t record, unsigned flags, const uint8_t *data, unsigned len);
/* Writes what is still held (as it came if the phase was never known) and flushes. 0 or -1. */
int pin_acapout_raw_finish(pin_acapout_raw_t *w);
const pin_acapout_raw_stats_t *pin_acapout_raw_stats(const pin_acapout_raw_t *w);
void pin_acapout_raw_free(pin_acapout_raw_t *w);

/* BASE.txt of a raw capture (keys as MarvinRawCapture's, docs/rawcap.md) */
typedef struct {
    const char *base;           /* the file names BASE.u8 / BASE.wav */
    const char *source;         /* e.g. "MarvinFpgaTool fw-acap-capture, araw image" */
    int svideo, ntsc;
    unsigned raw_pairs;         /* register 2b x 4 */
    unsigned coder_reg;         /* register 2a as last written (0 = the coder off) */
    uint64_t coded, coded_bytes, coded_raw_bytes, coded_2d, noref; /* pin_acap stats */
    uint64_t audio_frames;      /* in BASE.wav */
    uint64_t audio_fill;        /* silence filled in */
    double pairs_per_sample;    /* measured (0 = not known) */
    double seconds;             /* host time */
} pin_acapout_txt_t;
int pin_acapout_write_txt(FILE *f, const pin_acapout_txt_t *t, const pin_acapout_raw_stats_t *s);

/* ---- record tally ---- */

typedef struct {
    uint64_t records, line_records, raw_records;
    uint64_t samples;            /* audio samples carried */
    uint64_t by_samples[8];      /* records by sample count 0..7 */
    uint64_t payload, stubs, vdrop, synth;
    uint64_t field_starts;
    unsigned fl_min[2], fl_max[2];/* line records from one FSTART to the next, per F of the field */
    uint64_t fields_counted[2];
    unsigned cur_lines;          /* in the field being counted */
    int cur_f;                   /* -1 before the first FSTART */
} pin_acapout_tally_t;

void pin_acapout_tally_init(pin_acapout_tally_t *t);
/* One acap record (stream 3 type 1 payload, as pin_acap_on_record gets it); others are ignored. */
void pin_acapout_tally(pin_acapout_tally_t *t, const uint8_t *p, unsigned len);

/* ---- image and codec set-up ---- */

typedef struct {
    int raw;            /* araw (design 4); else acap (design 2) */
    int ntsc;           /* line_pairs 858 (else 864) */
    int test_pattern;   /* acap: the BT.656 generator (register 20 b1, b2 with ntsc) */
    int decimate;       /* araw: one byte per pair (composite) */
    int keep_second;    /* araw decimate: keep the 2nd byte of each pair */
    int video_off;      /* stubs only (audio) */
    unsigned raw_pairs; /* 0 = 432 */
} pin_acapout_mode_t;

/* The image register writes (20-2b, coder 2a off) for a capture, in order, as (register, value)
 * pairs, written while the streams are off. Returns the count (<= cap; 12). */
#define PIN_ACAPOUT_REGS_MAX 16
size_t pin_acapout_image_regs(const pin_acapout_mode_t *m, uint8_t (*out)[2], size_t cap);

/* The AC'97 codec set-up (MarvinRawCapture's: record source stereo mix, line-in 0 dB, every output
 * muted but master), through image registers 2c-2f: { register, value } */
extern const uint16_t pin_acapout_ac97_init[][2];
extern const unsigned pin_acapout_ac97_init_n;

#ifdef __cplusplus
}
#endif

#endif /* PIN_ACAPOUT_H */
