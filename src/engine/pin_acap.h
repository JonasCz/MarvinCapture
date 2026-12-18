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

/* The records of the acap image (analog capture, design id 2; docs/handoff/acap-image.md sections
 * 1-3), host side, hardware-free: line segments -> lines -> fields -> frames, audio blocks ->
 * continuous PCM, raw chunks -> bytes with their LLC pair index, all on one A/V timeline.
 *
 * pin_acap_on_record() has the pin_fpkt_record_fn signature: give it to pin_fpkt as on_record with
 * user = the pin_acap_t. Records that pin_fpkt lost or threw away are simply missing; pin_acap copes:
 * a line with a segment missing is incomplete (that row is missing), a missing field start is
 * inferred from the field counter bits in the line records, a missing audio block is a gap in the
 * sample index that is filled with silence.
 *
 * Timeline: the audio sample count is the clock. Frame slot k covers samples
 * [floor(k * spf_num / spf_den), floor((k + 1) * spf_num / spf_den)) (PAL 1920 per slot, NTSC
 * 1601.6). A frame's position is the audio sample position of its first field's vt (LLC pair count,
 * shared with the audio block stamps: pos = stamp index + (vt - stamp vt) * pps_den / pps_num, exact
 * rational arithmetic); slot = floor((pos + slot_offset) / samples per slot). Exactly one frame is
 * emitted per slot, in order, once the audio has passed the slot's end by `latency` samples: the
 * good frame of that slot, else the last good frame again (REPEATED), else black (BLACK). Slots are
 * never skipped; a second frame for a slot is dropped (counted as extra).
 *
 * Frames are UYVY (4:2:2, line_len bytes per row); black is 0x80 0x10 repeated.
 *
 * Not thread-safe: one context is used from one thread at a time. One context per stream session
 * (after a stream restart make a new one: vt, the field counter and the sample index restart). */

#ifndef PIN_ACAP_H
#define PIN_ACAP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* record types (stream 3 video, stream 4 audio) */
enum {
    PIN_ACAP_REC_LINE = 1,       /* stream 3: line segment */
    PIN_ACAP_REC_FIELD = 2,      /* stream 3: field start (13 bytes) */
    PIN_ACAP_REC_RAW = 3,        /* stream 3: raw chunk */
    PIN_ACAP_REC_COMPRESSED = 5, /* stream 3: compressed line segment (not supported yet) */
    PIN_ACAP_REC_AUDIO = 1,      /* stream 4: audio block */
};

/* line flags (trailer byte of a line's last segment) */
enum {
    PIN_ACAP_LINE_SHORT = 0x01,
    PIN_ACAP_LINE_LONG = 0x02,
    PIN_ACAP_LINE_NOEAV = 0x04,
    PIN_ACAP_LINE_PROT = 0x08,
    PIN_ACAP_LINE_FVCHG = 0x10,
    PIN_ACAP_LINE_TIMEOUT = 0x20,
    PIN_ACAP_LINE_LOST = 0x40,
};

/* raw chunk flags (byte 4) */
enum {
    PIN_ACAP_RAW_DECIMATED = 0x01,
    PIN_ACAP_RAW_SECOND = 0x02,
    PIN_ACAP_RAW_FIFO_LOST = 0x04,
    PIN_ACAP_RAW_TEST = 0x08,
};

/* on_frame flags */
enum {
    PIN_ACAP_FRAME_REPEATED = 0x01, /* no usable frame for this slot: the last good one again */
    PIN_ACAP_FRAME_BLACK = 0x02,    /* no usable frame yet at all: black */
    PIN_ACAP_FRAME_DAMAGED = 0x04,  /* accepted with missing / flagged rows (max_bad_rows > 0) */
};

/* row_status values */
enum {
    PIN_ACAP_ROW_GOOD = 0,
    PIN_ACAP_ROW_FLAGGED = 1,  /* line had flags (data as sent) */
    PIN_ACAP_ROW_MISSING = 2,  /* never (completely) received: copied from the previous frame */
};

typedef struct {
    int64_t vt;                /* vt of the frame's first field (extended to 64 bits) */
    int vt_exact;              /* 0: estimated (that field start record was missing) */
    uint32_t field;            /* field counter (16 bits) of the frame's first field */
    unsigned rows_missing;
    unsigned rows_flagged;
    const uint8_t *row_status; /* height entries, PIN_ACAP_ROW_*; for REPEATED: the repeated frame's */
} pin_acap_frame_info_t;

/* One per slot, in order. frame: height rows of line_len bytes, valid during the call only. For
 * BLACK, info is NULL. */
typedef void (*pin_acap_frame_fn)(void *user, uint64_t slot, const uint8_t *frame, unsigned line_len,
                                  unsigned height, unsigned flags, const pin_acap_frame_info_t *info);
/* Continuous stereo PCM: first_sample is the running sample position (the slot clock; equal to the
 * FPGA's sample index unless an index jump bigger than max_audio_gap was seen). Gaps come as
 * zeros. */
typedef void (*pin_acap_audio_fn)(void *user, uint64_t first_sample, const int16_t *interleaved,
                                  unsigned nframes);
/* Raw chunk: vt of the first byte (extended), flags PIN_ACAP_RAW_*, the bytes. */
typedef void (*pin_acap_raw_fn)(void *user, int64_t vt, unsigned flags, const uint8_t *data, unsigned len);

typedef struct {
    unsigned line_len;         /* bytes per line record, = register 21-22 (1440) */
    unsigned field_first[2];   /* per F: first active line in field (PAL 22 / 23) */
    unsigned field_lines[2];   /* per F: active lines (PAL 288 / 288); top = bottom or bottom + 1 */
    unsigned field_total[2];   /* per F: lines (EAVs) in the field (PAL 312 / 313), for estimates */
    unsigned pairs_per_line;   /* LLC pairs per line (PAL 864, NTSC 858) */
    unsigned top_f;            /* F of the field on the even rows (PAL 0) */
    unsigned first_f;          /* F of the field that starts a frame (0) */
    unsigned spf_num, spf_den; /* audio samples per frame slot (PAL 1920/1, NTSC 8008/5) */
    unsigned pps_num, pps_den; /* LLC pairs per audio sample (1125/4 = 281.25) */
    int64_t slot_offset;       /* samples added to a frame's position before taking its slot (0) */
    unsigned latency;          /* samples past a slot's end before it is final (1.5 slots) */
    unsigned max_bad_rows;     /* frames with up to this many missing + flagged rows are used (0) */
    unsigned max_audio_gap;    /* a bigger forward jump of the sample index is not filled (480000) */
    unsigned pending;          /* frames held for their slot (0 = from latency) */
    pin_acap_frame_fn on_frame;
    pin_acap_audio_fn on_audio;
    pin_acap_raw_fn on_raw;
    void *user;
} pin_acap_config_t;

/* PAL / NTSC defaults, no callbacks. NTSC geometry is a (guess) until checked on hardware. */
void pin_acap_config_pal(pin_acap_config_t *cfg);
void pin_acap_config_ntsc(pin_acap_config_t *cfg);

typedef struct {
    /* records */
    uint64_t records;
    uint64_t malformed;        /* impossible per the format (lengths, bits, trailer): ignored */
    uint64_t unknown;          /* reserved record types / other streams */
    uint64_t compressed;       /* record type 5: not supported yet, ignored */
    /* lines */
    uint64_t segments;
    uint64_t lines_ok;         /* complete, flags 0 */
    uint64_t lines_flagged;    /* complete, flags != 0 */
    uint64_t line_flag[8];     /* per flag bit */
    uint64_t lines_incomplete; /* segments missing (loss): thrown away */
    uint64_t lines_dropped;    /* dropped by the FPGA (byte 3 of first segments) */
    uint64_t lines_drop_saturated; /* byte 3 was 255 (255 or more) */
    uint64_t lines_outside;    /* complete but outside the active window of the geometry */
    uint64_t lines_unplaced;   /* before any field start / inconsistent field: not placed */
    uint64_t lines_duplicate;  /* row already filled in this frame */
    uint64_t lines_late;       /* for a frame already closed */
    /* fields */
    uint64_t field_starts;
    uint64_t fields_inferred;  /* field start record missing: placed from the line records */
    uint64_t field_prot;       /* field starts with the PROT bit */
    uint64_t field_parity;     /* F not alternating with the field counter */
    uint64_t restarts;         /* "first field start" flag seen again */
    unsigned last_field_lines; /* bytes 3-4 of the last field start */
    /* frames */
    uint64_t frames;           /* closed (good or not) */
    uint64_t frames_good;      /* every row present, flags 0 */
    uint64_t frames_flagged;   /* every row present, some flagged */
    uint64_t frames_incomplete;/* rows missing */
    uint64_t frames_rejected;  /* more bad rows than max_bad_rows */
    uint64_t frames_extra;     /* a second frame for a slot */
    uint64_t frames_late;      /* for a slot already emitted */
    uint64_t frames_unplaced;  /* no audio stamp yet / no room to hold */
    uint64_t frames_unemitted; /* held at flush beyond the end of the audio */
    /* slots (on_frame calls) */
    uint64_t slots;
    uint64_t slots_good;
    uint64_t slots_damaged;
    uint64_t slots_repeated;
    uint64_t slots_black;
    /* audio */
    uint64_t audio_blocks;
    uint64_t audio_samples;    /* emitted, fill included */
    uint64_t audio_gaps;
    uint64_t audio_fill;       /* samples of silence filled in */
    uint64_t audio_not_ready;  /* blocks with "codec not ready" */
    uint64_t audio_invalid;    /* samples with slot 3/4 invalid (sum of the trailer counts) */
    uint64_t audio_backwards;  /* blocks with an index before the expected one: ignored */
    uint64_t audio_jumps;      /* index jumps beyond max_audio_gap: not filled */
    int have_stamp;            /* latest audio stamp: */
    uint64_t stamp_pos;        /* sample position of the block's first sample */
    int64_t stamp_vt;
    uint32_t stamp_ifclk;
    /* raw */
    uint64_t raw_chunks;
    uint64_t raw_bytes;
    uint64_t raw_gaps;
    uint64_t raw_lost_pairs;
    uint64_t raw_overlaps;     /* a chunk starting before the previous one ended */
    uint64_t raw_fifo_lost;    /* chunks with "data lost in the LLC FIFO before" */
    int64_t raw_next_vt;
} pin_acap_stats_t;

typedef struct pin_acap pin_acap_t;

/* NULL when out of memory or the geometry is invalid. A NULL cfg means PAL defaults. */
pin_acap_t *pin_acap_new(const pin_acap_config_t *cfg);
void pin_acap_free(pin_acap_t *a);

/* A pin_fpkt_record_fn: user = the pin_acap_t. Stream 3 / 4 records; others are counted unknown. */
void pin_acap_on_record(void *user, unsigned stream, unsigned rtype, const uint8_t *payload, unsigned len);

/* Emits the slots that are final (also done after every audio block). */
void pin_acap_poll(pin_acap_t *a);

/* End of stream: closes the frame being assembled and emits every slot the audio covers fully. */
void pin_acap_flush(pin_acap_t *a);

const pin_acap_stats_t *pin_acap_stats(const pin_acap_t *a);
unsigned pin_acap_height(const pin_acap_t *a);

/* First sample of slot k: floor(k * spf_num / spf_den). */
uint64_t pin_acap_slot_start(const pin_acap_t *a, uint64_t k);

#ifdef __cplusplus
}
#endif

#endif /* PIN_ACAP_H */
