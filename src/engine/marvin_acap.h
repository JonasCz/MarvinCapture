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

/* The records of the acap and araw images (analog capture, design ids 2 and 4, format version 2;
 * docs/reference/fpga-acap.md#what-it-does, #record-format), host side, hardware-free.
 *
 * One stream (type 3), one record type (1), one record per line period: a 7-byte header, then the
 * line's video (PAYLOAD, always CODED: line_len bytes as marvin_acapline.h's bitstream) or nothing (a stub:
 * VBI, VDROP, SYNTH). Raw mode: one record per raw period, the raw bytes (or a lane set, below) as payload.
 * No samples: the audio has its own path, and the record carries the sample index at its start.
 *
 * marvin_ajoin (marvin_ajoin.h) puts the two streams in order: give it marvin_acap_on_record / marvin_acap_on_audio as
 * callbacks. A record comes before the samples of its period; indexes are extended to 64 bits. Records that
 * were lost are simply missing. Samples that are missing show as a gap in the audio's index; they are
 * filled (exactly that many samples, so the audio output is always continuous and the slot clock stays
 * exact) and concealed. The fill waits for the sample after the gap while the gap is shorter than
 * MARVIN_ACAP_FADE (the records' own indexes keep their positions exact meanwhile): a gap of up to
 * MARVIN_ACAP_INTERP_MAX samples is interpolated (a straight line from the last sample to the next record's first); a longer one fades
 * the audio out (the audio before it mirrored, raised cosine over MARVIN_ACAP_FADE samples), is silent,
 * and the received samples after it fade in over MARVIN_ACAP_FADE (audio_plain_fill: zeros). A line whose record is
 * missing is a missing row; a missing field start (FSTART) is inferred from the F / field counter
 * bits of the next line.
 *
 * Timeline: the audio sample count is the clock (sample position = the FPGA's sample index,
 * extended). Frame slot k covers samples [B + floor(k * spf_num / spf_den), B + floor((k + 1) *
 * spf_num / spf_den)) (PAL 1920 per slot, NTSC 1601.6). A frame's position is the sample position of
 * its first field's FSTART record (if that record is missing: estimated from the first record seen
 * of the frame, its line number and the nominal pairs per line and per sample); slot =
 * floor((pos - B + slot_offset) / samples per slot), + half a slot when aligned (below).
 *
 * Start and stop edges (hardware 2026-12-19: a stream starts anywhere in a frame, and the FPGA's
 * sample index counts the samples that arrived before its first record opened: acap_vprod.v drops
 * them, the first record's index is 0-3, not 0). align (default, BT.656 records): B = the position of
 * the first frame start (the FSTART record of a first_f field, line 0); the records before it are
 * the lead-in: their lines make no slot (a part frame there is counted frames_lead) and their audio
 * is not delivered (audio_lead), so slot 0 is the first whole frame with exactly its own samples,
 * and every slot's audio starts with its frame. Frames are placed by rounding (a frame up to half a
 * slot early or late keeps its slot). No frame start within align_max samples (no video, video off
 * without stubs ...; a gap in the lead-in, a host stall or a transport loss, restarts that window
 * after it; at most 16 x align_max samples in all): B = 0, the held lead-in audio is delivered as it came (unaligned, as with
 * align = 0 and for raw records). Unaligned, the samples before the first record are silence
 * (the time base stays the FPGA's index) counted audio_start_fill, not as a loss; a first index of more
 * than one slot's samples is no start offset: an audio jump, not filled. At the stop
 * (marvin_acap_flush) the frame being assembled was cut by the stop, not lost: it is counted
 * frames_cut and, if it is a video frame (it has rows, or the stop came in its first blanking after
 * a frame with rows; not a field of stubs: video off), neither its slot nor
 * any later one is emitted (their audio is the tail; aligned, that slot's audio is incomplete anyway).
 * Exactly one frame is emitted per slot, in order, once the audio has passed the slot's end by
 * `latency` samples: the good frame of that slot, else black if the slot saw synthetic lines (sync
 * loss, novideo_black), else the last good frame again (REPEATED), else black (before the first
 * good frame). Slots are never skipped; a second frame for a slot is dropped (counted as extra).
 *
 * Frames are UYVY (4:2:2, line_len bytes per row); black is 0x80 0x10 repeated.
 *
 * Fields and vertical sync (2026-12-19, docs/reference/analog-engine.md "Fields without a field
 * start"). On a bad tape the SAA7113 keeps its vertical blanking (V) every 312/313 lines but its F
 * bit stops toggling, so no field start comes and the FPGA's line number runs on (it saturates at
 * 2046, then 0x7ff): one "field" of up to 2000+ lines that holds several real fields. The host
 * keeps its own line count (records, with the line numbers' gaps for lost records) and:
 * - vcut: at the first line with V = 0 after V blanking, when no field start (FSTART or an
 *   inferred one) came since the previous end of V blanking and vcut_min..vcut_max lines passed
 *   since it, a new field begins there: the other parity than the field before (F alternates),
 *   the next field number, that line is its first active row. Rows are placed by the host's line
 *   count from a field's first active row; at most field_lines rows per field, the rest are
 *   dropped (lines_outside). A field start still starts a field as before (its F is followed).
 * - dead_lines: a field that runs that many lines from its line 0 with neither a field start nor a
 *   valid cut is dead: the frame being built is closed, its lines are not placed (lines_dead), and
 *   its slots are NOVIDEO (black, or the caller's no-video policy), until the next field start or
 *   valid cut. Nothing is allocated by field length.
 * - Lock: the V period (lines from one end of V blanking to the next) of a locked decoder is
 *   lock_min..lock_max. unlock_n periods in a row outside it: the decoder is taken as vertically
 *   unlocked (VCR snow, no sync on the tape, a rolling picture while it pulls in) until relock_n
 *   periods in a row are in range. The fields of that stretch (from the first of the bad periods;
 *   not the in-range periods that ended it) mark their slots FRAME_UNLOCKED; frames are assembled
 *   as always, the caller decides what an unlocked slot shows. Marks reach slots not yet emitted
 *   (the latency covers unlock_n fields).
 *
 * - Cadence (on_move set): field starts of a steady source are field_total lines apart, whatever the
 *   decoder makes of a damaged vertical sync. Once the V periods have shown it, a field whose V
 *   blanking ends more than a line off it opens a stretch in which the fields are placed as above and
 *   remembered. If two V blankings in a row end on the old cadence again, the source's timing never
 *   changed: every field of the stretch that was placed elsewhere is moved (on_move, by whole lines),
 *   and its unlocked marks are taken back. If V settles on another cadence (CAD_NEW periods) or on
 *   none (CAD_MAX fields), nothing is moved: a new recording, snow, a gap.
 * - Own timing (on_move set): where the vertical interval is noise (tracking), the decoder's V ends a
 *   line early or late every few fields, now and then 9 lines, and for stretches anywhere, while the
 *   lines keep the source's field_total rhythm. Once nearly all of the last 32 ends of V were near one
 *   such timing but several not on it, fields begin by it (the host's line count); V and F are only
 *   watched. Fields count as unlocked only after 80 of them with hardly any V near the timing. V is
 *   followed again when it keeps another timing for 30 fields, hardly ever comes near this one for 800,
 *   or is exactly on it 200 times in a row. 25 in a row late, or early: the timing moves a line. A
 *   decoder that is steady never gets here.
 *
 * Not thread-safe: one context is used from one thread at a time. One context per stream session
 * (after a stream restart make a new one: the sample index and the counters restart). */

#ifndef MARVIN_ACAP_H
#define MARVIN_ACAP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_ACAP_REC_LINE 1  /* the only record type (stream 3) */
#define MARVIN_ACAP_HEADER   7  /* payload bytes before the video / raw bytes */
/* Audio gap concealment (48 kHz). Up to 2 ms (a stall of up to ~31 lines) a straight line from the
 * last sample to the next one is a short dull spot, not a click; a longer straight line is audible as
 * a dropout anyway, so it fades out / in instead. 3 ms raised-cosine fades: no click (the step is
 * spread over ~170 Hz and below), short enough to keep most of the audio around a gap. */
#define MARVIN_ACAP_INTERP_MAX 96 /* gaps up to this many samples are interpolated */
#define MARVIN_ACAP_FADE   144    /* fade-out / fade-in length around a longer gap, samples */

/* header byte 0 */
enum {
    MARVIN_ACAP_H_F = 0x01,
    MARVIN_ACAP_H_V = 0x02,
    MARVIN_ACAP_H_FSTART = 0x04, /* first line of a field (line 0) */
    MARVIN_ACAP_H_SYNTH = 0x08,  /* synthetic line (no EAV: sync loss), no video */
    MARVIN_ACAP_H_RESYNC = 0x10, /* first real EAV after synthetic lines */
    MARVIN_ACAP_H_VDROP = 0x20,  /* video dropped (FIFO full) */
    MARVIN_ACAP_H_PAYLOAD = 0x40, /* video / raw bytes follow */
    MARVIN_ACAP_H_RAW = 0x80,  /* raw-mode record */
};

/* header bytes 3-4: u16 LE sample index at the record's start; byte 5 (other bits 0): */
enum {
    MARVIN_ACAP_5_CODED = 0x80,  /* BT.656 records with a payload: it is the line's bitstream (marvin_acapline.h);
                                 * without this bit such a record is malformed, except with DIAG: acap_diag
                                 * has no coder, the payload is the line_len bytes */
    MARVIN_ACAP_5_DIAG = 0x40,  /* acap_diag: a MARVIN_ACAP_DIAG_TRAILER-byte trailer ends the record (after
                                 * the payload; marvin_acapdiag.h); marvin_acap strips it and hands it to on_diag */
};
#define MARVIN_ACAP_DIAG_TRAILER 12

/* line flags (header byte 6). Raw records: SHORT, LONG (more than raw_pairs pairs came before the
 * period's end: truncated), STRAY (b2: a word that is neither data nor a period start came through
 * the FPGA's clock-crossing FIFO, or data with no record open: a damaged word), SLIP (b3, araw HDL rev
 * 4: the slip guard skipped a byte to restore the Y/C pairing; the record and up to ~3 lines before
 * it may have the bytes one position off), TIMEOUT, LOST. CLK (b7, HDL rev 4, both modes): the LLC
 * clock (PLL) was lost and the FPGA's LLC side restarted before this record: a new time base (raw: the
 * record counter goes on but the pairs are not contiguous with the previous record, and the Y/C pair
 * phase may have changed). */
enum {
    MARVIN_ACAP_LINE_SHORT = 0x01,
    MARVIN_ACAP_LINE_LONG = 0x02,
    MARVIN_ACAP_LINE_NOEAV = 0x04,
    MARVIN_ACAP_LINE_STRAY = 0x04,  /* raw records */
    MARVIN_ACAP_LINE_PROT = 0x08,
    MARVIN_ACAP_LINE_FVCHG = 0x10,
    MARVIN_ACAP_LINE_TIMEOUT = 0x20,
    MARVIN_ACAP_LINE_LOST = 0x40,
    MARVIN_ACAP_LINE_SLIP = 0x08, /* raw records (HDL rev 4) */
    MARVIN_ACAP_LINE_CLK = 0x80,  /* HDL rev 4 */
};

/* raw-mode header byte 0, b2: the payload is coded (the FPGA's lossless line coder, below) */
#define MARVIN_ACAP_H_CODED 0x04

/* on_raw flags: b7:0 header byte 0, b15:8 header byte 6, plus: */
#define MARVIN_ACAP_RAW_DECIMATED 0x10000u /* payload = raw_pairs bytes (one per pair) */
#define MARVIN_ACAP_RAW_CODED   0x20000u   /* the record was coded; data = the decoded bytes */
#define MARVIN_ACAP_RAW_BADCODE 0x40000u   /* coded, but not decodable (corrupt, or a 2-D lane whose
                                          * reference samples are missing): data = 0x80 filler from
                                          * the first undecodable sample of each lane on */
#define MARVIN_ACAP_RAW_SWAPPED  0x80000u  /* the two bytes of every pair were exchanged so that Y is
                                          * first (raw_y_first; Y came second on VPO) */
#define MARVIN_ACAP_RAW_PHASE_UNKNOWN 0x100000u /* two-byte record, Y / C phase not known (yet): bytes
                                          * as they came */

/* ---- Y / C phase of raw S-Video (two bytes per pair) ----
 *
 * The SAA7113 in ADC bypass gives no phase marker on VPO, and which byte of a pair is Y depends on
 * where the image's pair counter started (docs/reference/fpga-acap.md#raw-saa7113-samples). marvin_acap finds it from the content: Y has
 * sync tips (ADC codes below `phase_thr`, ~60 per line) that chroma, centred on 128, never reaches
 * (rawcap captures: 0 chroma samples below 0x30 in any line, PAL / NTSC / bars / DVD; Y 8-860 per
 * line). Over each line's worth of records (pairs_per_line pairs) it counts the samples below the
 * threshold per byte position; one position with >= 16 and the other with < 4 is evidence for that
 * phase; `phase_n` lines in a row with the same evidence set the phase, `phase_n` lines without
 * evidence (no signal, composite: both bytes have tips) make it unknown again. It looks at every
 * two-byte raw record, coded ones after decoding, so a host can start the stream with the coder off,
 * wait for the phase, then set register 2a b3 (marvin_acap_coder_reg) and switch the coder on: the
 * coder takes 2a at each record's start. With raw_y_first (default) on_raw gets Y first. */

/* ---- Coded raw records (docs/reference/fpga-acap.md#the-line-coder-in-araw, docs/reference/codec.md#block-interleaved-lanes) ----
 *
 * Raw-mode records with header byte 0 b2 (CODED) carry, instead of the raw bytes, a LANE SET: the
 * raw bytes split into lanes (two lanes: lane 0 = one byte of each pair (S-Video Y), lane 1 = the
 * other (C); one lane: the decimated bytes), coded as marvin_codec lane-lines whose blocks are
 * interleaved into one bitstream (marvin_codec_encode_ilv: lane 0 block 0, lane 1 block 0, lane 0
 * block 1, ...), padded to a byte at the end:
 *
 *   byte 0     b3:0 lane 0 predictor, b7:4 lane 1 predictor (15 = no lane 1)
 *   byte 1     b7:5 block code (0..6), b4:0 marvin_codec flags (REF and RUN 0; REF follows each lane's
 *              predictor)
 *   byte 2-3   u16 LE: b11:0 n = samples per lane, b12 SWAP (lane 0 is the 2nd byte of each pair),
 *              b15:13 lane-set version (3)
 *   4 ..       the interleaved bitstream
 *
 * A record decodes on its own except for a 2-D lane 0 (MED), which reads as its previous line the n
 * lane-0 samples `line_pairs` pairs (marvin_acap_config_t.pairs_per_line, = register 23-24) earlier in
 * the stream: record k's reference is samples [k R - L, k R - L + n) of lane 0 (R = n pairs per
 * record). The FPGA uses 2-D only when those samples are in coded records it sent without a gap, and
 * restarts 1-D every 64 records: so a host decodes groups of records on parallel threads (and
 * recovers from a lost record within 64). */
#define MARVIN_ACAP_LANESET_HDR 4
#define MARVIN_ACAP_LANESET_VERSION 3
#define MARVIN_ACAP_LANE_NONE 15

typedef struct {
    unsigned pred0;      /* lane 0 predictor (marvin_codec id; the FPGA: 0 LEFT, 1 MED) */
    unsigned pred1;      /* lane 1 predictor (FPGA: 4 / 5 S-Video C PAL / NTSC), or MARVIN_ACAP_LANE_NONE */
    unsigned block_code; /* marvin_codec block code (FPGA: 1 = 32 samples) */
    unsigned flags;      /* marvin_codec flags without REF (FPGA: 0) */
    unsigned swap;       /* two lanes: lane 0 is the second byte of each pair */
    unsigned force_raw;  /* every block raw (the FPGA's escape-only bring-up step) */
} marvin_acap_code_cfg_t;

/* Reference encoder (the FPGA coder's golden model). raw / plen: the raw payload (two lanes: plen
 * even, n = plen / 2 pairs; one lane: n = plen). prev0: lane 0's reference line (n samples) if
 * pred0 is 2-D. Writes the lane set to out. Returns 0 or a MARVIN_CODEC_E* error. ~40 KB of stack. */
int marvin_acap_code_raw(const marvin_acap_code_cfg_t *c, const uint8_t *raw, unsigned plen,
                         const uint8_t *prev0, uint8_t *out, size_t out_cap, size_t *out_len);
/* Reads a lane set's header: cfg (swap and predictors), n, the number of raw bytes it decodes to.
 * Returns 0 or MARVIN_CODEC_EHDR / MARVIN_CODEC_ETRUNC. */
int marvin_acap_laneset_peek(const uint8_t *in, unsigned len, marvin_acap_code_cfg_t *cfg, unsigned *n,
                             unsigned *raw_len);
/* Decodes a lane set to the raw bytes (raw_cap >= raw_len of the peek). prev0 / prev_n: lane 0's
 * reference line if lane 0 is 2-D (else ignored, may be NULL). Returns 0 or an error; lane 1 is
 * decoded even when lane 0 lacks its reference (ENOREF: lane 0 is 0x80 then); undecodable samples
 * are 0x80. */
int marvin_acap_decode_raw(const uint8_t *in, unsigned len, const uint8_t *prev0, unsigned prev_n,
                           uint8_t *raw, unsigned raw_cap, unsigned *raw_len);

/* on_frame flags */
enum {
    MARVIN_ACAP_FRAME_REPEATED = 0x01, /* no usable frame for this slot: the last good one again */
    MARVIN_ACAP_FRAME_BLACK = 0x02,   /* black: no good frame yet, or no video (with NOVIDEO) */
    MARVIN_ACAP_FRAME_DAMAGED = 0x04, /* accepted with missing / flagged rows (max_bad_rows > 0) */
    MARVIN_ACAP_FRAME_NOVIDEO = 0x08, /* the slot saw synthetic lines (sync loss) or a dead field
                                     * (dead_lines without a field start), and had no frame */
    MARVIN_ACAP_FRAME_UNLOCKED = 0x10, /* a field of the slot came while the decoder was vertically
                                     * unlocked (below): the frame is what the decoder made (snow,
                                     * a rolling picture); any of the flags above may come with it */
};

/* row_status values */
enum {
    MARVIN_ACAP_ROW_GOOD = 0,
    MARVIN_ACAP_ROW_FLAGGED = 1, /* line had flags (data as sent) */
    MARVIN_ACAP_ROW_MISSING = 2, /* not received / VDROP / stub: copied from the previous frame */
};

typedef struct {
    int64_t pos;               /* sample position of the frame's first field start (rounded down) */
    int pos_exact;             /* 0: estimated (the FSTART record of its first field was missing) */
    unsigned field;            /* field counter bits 4:0 of the frame's first field */
    unsigned rows_missing;
    unsigned rows_flagged;
    const uint8_t *row_status; /* height entries, MARVIN_ACAP_ROW_*; for REPEATED: the repeated frame's */
    uint64_t fid[2];           /* per F: the id of the field on its rows (on_move), 0 = none came */
    int transport_loss;        /* records were lost or dropped (missing line records, VDROP, jumps of the
                                * records' sample index, undecodable lines) while the frame was assembled: its missing rows may be the
                                * transport's; 0: every record came, rows missing are the source's */
} marvin_acap_frame_info_t;

/* One per slot, in order. frame: height rows of line_len bytes, valid during the call only. For
 * BLACK, info is NULL. */
typedef void (*marvin_acap_frame_fn)(void *user, uint64_t slot, const uint8_t *frame, unsigned line_len,
                                     unsigned height, unsigned flags, const marvin_acap_frame_info_t *info);
/* Continuous stereo PCM: first_sample is the running sample position (the slot clock; equal to the
 * FPGA's sample index unless a jump of max_audio_gap or more was seen). Gaps come concealed
 * (interpolated, or faded out / silence / faded in; above), or as zeros with audio_plain_fill. */
typedef void (*marvin_acap_audio_fn)(void *user, uint64_t first_sample, const int16_t *interleaved,
                                     unsigned nframes);
/* Every frame as it ends, without slots (marvin_anacap places them itself): on_every set, there is no slot
 * grid after the lead-in: no repeats, no drops, on_frame is not called, max_bad_rows not used. frame:
 * rows that are MISSING hold old data (row_status says which). The rest comes as marks. */
typedef void (*marvin_acap_every_fn)(void *user, const uint8_t *frame, const marvin_acap_frame_info_t *info);
enum {
    MARVIN_ACAP_MARK_NOVIDEO = 0, /* a synthetic line, or a line of a dead field, at pos */
    MARVIN_ACAP_MARK_UNLOCKED, /* a field of the unlocked decoder; pos: the middle of its picture */
    MARVIN_ACAP_MARK_RELOCKED, /* ... that field was fine after all (the decoder locked again there) */
};
typedef void (*marvin_acap_mark_fn)(void *user, int mark, int64_t pos);
/* Field `fid` (of a frame on_every had, or not) was placed `lines` field lines too high: its rows (F's,
 * marvin_acap_move_rows) go down by that many (negative: up). dpos: what its start position, and so that
 * of a frame it begins, changes by (samples). */
typedef void (*marvin_acap_move_fn)(void *user, uint64_t fid, unsigned F, int lines, int64_t dpos);
/* Raw record: its index (the 16-bit record counter extended; record k covers LLC pairs
 * k * raw_pairs ...), flags (above), the raw bytes. */
typedef void (*marvin_acap_raw_fn)(void *user, uint64_t record, unsigned flags, const uint8_t *data, unsigned len);
/* acap_diag: a record with a diagnostics trailer (header byte 5 b6). rec / len: the record without the
 * trailer (its 7-byte header first), trailer: MARVIN_ACAP_DIAG_TRAILER bytes (marvin_acapdiag_parse). Called
 * for every well-formed record that has one, before the record's own processing. */
typedef void (*marvin_acap_diag_fn)(void *user, const uint8_t *rec, unsigned len, const uint8_t *trailer);

typedef struct {
    unsigned line_len;         /* video bytes per line, = register 21-22 (1440) */
    unsigned field_first[2];   /* per F: first active line in field (PAL 22 / 23) */
    unsigned v_skip[2];        /* per F: lines from the end of V blanking to that line (NTSC 2 / 1) */
    unsigned field_lines[2];   /* per F: active lines (PAL 288 / 288); top = bottom or bottom + 1 */
    unsigned field_total[2];   /* per F: lines in the field (PAL 312 / 313), for estimates */
    unsigned pairs_per_line;   /* LLC pairs per line (PAL 864, NTSC 858), for estimates; and the
                                * reference distance of 2-D coded raw records (= register 23-24) */
    unsigned top_f;            /* F of the field on the even rows (PAL 0) */
    unsigned first_f;          /* F of the field that starts a frame (0) */
    unsigned spf_num, spf_den; /* audio samples per frame slot (PAL 1920/1, NTSC 8008/5) */
    unsigned pps_num, pps_den; /* LLC pairs per audio sample (1125/4 = 281.25), for estimates */
    unsigned raw_pairs;        /* raw record period, = register 2b x 4 (432); 0 = any payload size */
    int raw_y_first;           /* exchange the bytes of each pair when Y came second (1) */
    unsigned phase_thr;        /* Y / C phase: sync-tip threshold (0x30) */
    unsigned phase_n;          /* Y / C phase: lines of the same evidence to decide (4) */
    int64_t slot_offset;       /* samples added to a frame's position before taking its slot (0) */
    int align;                 /* BT.656: slot 0 starts at the first frame start (1; above) */
    unsigned align_max;        /* lead-in samples to wait for a frame start after its (re)start (0 = 2 slots) */
    unsigned latency;          /* samples past a slot's end before it is final (1.5 slots) */
    unsigned max_bad_rows;     /* frames with up to this many missing + flagged rows are used (0) */
    int long_ok;               /* rows flagged LONG only (over-long line, its first line_len bytes
                                * kept) count as good rows, not flagged ones (1; composite sources
                                * give a few per second: hardware 2026-12-18) */
    unsigned max_audio_gap;    /* sample index jumps of this or more are not filled (0x8000) */
    int audio_plain_fill;      /* gaps are plain zeros, no interpolation / fades (0; exact-compare tools) */
    int novideo_black;         /* slots with synthetic lines and no frame: black, not repeated (1) */
    /* Fields without a field start (F stuck), and the decoder's vertical lock (below, "Fields and
     * vertical sync"). 0 in vcut / dead_lines / lock_max switches that part off. */
    int vcut;                  /* start a field at the end of V blanking that had no field start (1) */
    unsigned vcut_min, vcut_max; /* V periods (lines) such a cut accepts: PAL 280-350, NTSC 235-294 */
    unsigned dead_lines;       /* lines since the field's line 0 with neither a field start nor a
                                * valid cut: the field is dead (PAL 700, NTSC 588) */
    unsigned lock_min, lock_max; /* V periods of a locked decoder: PAL 310-315, NTSC 260-265 */
    unsigned unlock_n;         /* this many V periods in a row outside lock_min..max: unlocked (3) */
    unsigned relock_n;         /* this many in range: locked again (2); both 1..8 */
    unsigned pending;          /* frames held for their slot (0 = from latency) */
    marvin_acap_frame_fn on_frame;
    marvin_acap_every_fn on_every; /* every frame, no slots (above); with on_mark */
    marvin_acap_mark_fn on_mark;
    marvin_acap_move_fn on_move;  /* with on_every: misplaced fields, once known (NULL: not looked for) */
    marvin_acap_audio_fn on_audio;
    marvin_acap_raw_fn on_raw;
    marvin_acap_diag_fn on_diag;
    void *user;
} marvin_acap_config_t;

/* PAL / NTSC defaults, no callbacks. NTSC geometry is from the data sheets, not measured. */
void marvin_acap_config_pal(marvin_acap_config_t *cfg);
void marvin_acap_config_ntsc(marvin_acap_config_t *cfg);

typedef struct {
    /* records */
    uint64_t records;
    uint64_t malformed;        /* impossible per the format (lengths, reserved bits): ignored */
    uint64_t diag_records;     /* records with an acap_diag trailer (stripped) */
    uint64_t clk_records;      /* records with line flag b7 CLK (the _pll images: the LLC side restarted
                                * after a PLL1 lock loss; BT.656: the frame being built is closed) */
    uint64_t record_gaps;      /* BT.656 records whose sample index jumped by several lines (records lost) */
    uint64_t records_missing;  /* line numbers skipped inside a field (lost or dropped records) */
    /* lines (BT.656 records) */
    uint64_t lines_ok;         /* with video, flags 0 */
    uint64_t lines_flagged;    /* with video, flags != 0 */
    uint64_t line_flag[8];     /* per flag bit, lines with video */
    uint64_t lines_truncated;  /* LONG-only lines used as good rows (long_ok) */
    uint64_t lines_vdrop;      /* video dropped by the FPGA (FIFO full) */
    uint64_t lines_coded;      /* lines that came with (coded) video, and their coded bytes */
    uint64_t lines_coded_bytes;
    uint64_t lines_badcode;    /* ... not decodable: damaged, no video (in none of the other counts) */
    uint64_t stubs;            /* no video, not VDROP / SYNTH (VBI, video off) */
    uint64_t synth;            /* synthetic lines (sync loss) */
    uint64_t resyncs;
    uint64_t lines_outside;    /* with video but outside the active window of the geometry */
    uint64_t lines_unplaced;   /* with video but line number unknown (0x7ff) / inconsistent field */
    uint64_t lines_duplicate;  /* row already filled in this frame */
    uint64_t lines_late;       /* for a frame already closed / a field cut by sync loss */
    /* fields */
    uint64_t field_starts;     /* FSTART records */
    uint64_t fields_inferred;  /* FSTART record missing: field taken from the line records */
    uint64_t field_parity;     /* F not alternating with the field counter */
    uint64_t fields_vcut;      /* fields started at the end of V blanking, no field start (F stuck) */
    uint64_t parity_alt;       /* field starts placed by the alternation against their F (F taken
                                * once it disagrees PAR_FOLLOW (4) times in a row, or while unlocked) */
    uint64_t fields_dead;      /* fields that ran dead_lines with no start or valid cut (slots NOVIDEO) */
    uint64_t lines_dead;       /* lines with video in a dead field: not placed */
    uint64_t vperiods;         /* V periods measured (end of V blanking to the next) */
    uint64_t vperiods_bad;     /* ... outside lock_min..lock_max */
    uint64_t unlocks;          /* times the decoder was taken as vertically unlocked */
    uint64_t fields_unlocked;  /* fields taken as unlocked (net of those a relock gave back) */
    int unlocked;              /* the decoder is taken as vertically unlocked now */
    uint64_t fields_moved;     /* fields moved back to the source's cadence (on_move) */
    uint64_t fields_timed;      /* fields begun by the host's own timing ("Own timing" above) */
    /* frames */
    uint64_t frames;           /* closed (good or not) */
    uint64_t frames_good;      /* every row present, flags 0 */
    uint64_t frames_flagged;   /* every row present, some flagged */
    uint64_t frames_incomplete;/* rows missing */
    uint64_t frames_rejected;  /* more bad rows than max_bad_rows */
    uint64_t frames_extra;     /* a second frame for a slot */
    uint64_t frames_late;      /* for a slot already emitted */
    uint64_t frames_unplaced;  /* no room to hold */
    uint64_t frames_unemitted; /* held at flush beyond the end of the audio (a stop edge) */
    uint64_t frames_lead;      /* part frames before slot 0 (the start edge, not a loss) */
    uint64_t frames_cut;       /* the frame being assembled when the stream stopped (not a loss) */
    /* slots (on_frame calls) */
    uint64_t slots;
    uint64_t slots_good;
    uint64_t slots_damaged;
    uint64_t slots_repeated;
    uint64_t slots_black;      /* NOVIDEO included */
    uint64_t slots_novideo;
    uint64_t slots_unlocked;   /* slots with FRAME_UNLOCKED (in any of the counts above) */
    /* start edge */
    uint64_t lead_records;     /* records before slot 0's first record (aligned): not placed */
    uint64_t lead_restarts;    /* gaps in the lead-in: its window restarted after each */
    uint64_t audio_lead;       /* samples before slot 0 (aligned: B): not emitted */
    uint64_t audio_start_fill; /* the first record's sample index: samples the FPGA counted before its
                                * first record (unaligned: emitted as silence; not a loss) */
    uint64_t slot0_sample;     /* B: the sample position of slot 0 */
    int aligned;               /* slot 0 starts at a frame start */
    /* audio */
    uint64_t audio_samples;    /* emitted, fill included */
    uint64_t audio_received;   /* samples that came */
    uint64_t audio_gaps;
    uint64_t audio_fill;       /* samples filled in for gaps (concealed: interpolated or faded / silence) */
    uint64_t audio_gaps_interp;/* of audio_gaps: interpolated (up to MARVIN_ACAP_INTERP_MAX samples) */
    uint64_t audio_jumps;      /* index jumps of max_audio_gap or more: not filled */
    /* raw */
    uint64_t raw_records;
    uint64_t raw_bytes;
    uint64_t raw_decimated;    /* records with one byte per pair */
    uint64_t raw_gaps;
    uint64_t raw_lost;         /* records missing (counter gaps) */
    uint64_t raw_vdrop;        /* records without their bytes: cut, the FPGA's FIFO was full */
    uint64_t raw_empty;        /* ... without them for another reason (video off) */
    uint64_t raw_next;         /* next expected record index */
    uint64_t raw_coded;        /* coded records */
    uint64_t raw_coded_bytes;  /* their coded payload bytes (lane-set header included) */
    uint64_t raw_coded_raw;    /* the raw payload bytes they stand for (ratio = raw_coded_raw / raw_coded_bytes) */
    uint64_t raw_coded_2d;     /* ... whose lane 0 is 2-D */
    uint64_t raw_noref;        /* 2-D records whose reference samples were missing (BADCODE) */
    uint64_t raw_badcode;      /* coded records not decodable (corrupt; noref included) */
    uint64_t raw_phase_unknown;/* two-byte records delivered while the Y / C phase was unknown */
    uint64_t raw_phase_changes;/* the phase was set or changed (unknown -> known counts) */
    uint64_t raw_flagged;      /* raw records with line flags (byte 6) != 0 */
    uint64_t raw_line_flag[8]; /* per flag bit, raw records */
} marvin_acap_stats_t;

typedef struct marvin_acap marvin_acap_t;

/* NULL when out of memory or the geometry is invalid. A NULL cfg means PAL defaults. */
marvin_acap_t *marvin_acap_new(const marvin_acap_config_t *cfg);
void marvin_acap_free(marvin_acap_t *a);

/* A marvin_ajoin_record_fn: user = the marvin_acap_t; index = its first sample's (extended). */
void marvin_acap_on_record(void *user, const uint8_t *rec, unsigned len, uint64_t index);
/* A marvin_ajoin_audio_fn: samples [first, first + n), interleaved stereo, of the record given last (or, if
 * records are missing, of its and their periods). */
void marvin_acap_on_audio(void *user, uint64_t first, const int16_t *pcm, unsigned n);
/* The sample position (slot clock) of the record handled last; valid in on_raw. */
uint64_t marvin_acap_record_pos(const marvin_acap_t *a);

/* Emits the slots that are final (also done after every record): never past the audio it was given. */
void marvin_acap_poll(marvin_acap_t *a);

/* End of stream: closes the frame being assembled and emits every slot the audio covers fully. */
void marvin_acap_flush(marvin_acap_t *a);

const marvin_acap_stats_t *marvin_acap_stats(const marvin_acap_t *a);
unsigned marvin_acap_height(const marvin_acap_t *a);

/* Y / C phase of the raw stream: 0 = Y is the 1st byte of each pair on VPO, 1 = the 2nd, -1 unknown. */
int marvin_acap_raw_phase(const marvin_acap_t *a);

/* Register 2a value: coder level (0-3), chroma set (ntsc), and b3 from the phase (unknown: 0, the
 * documented default: Y taken as the 1st byte). One-lane (decimated composite) records ignore b2 and
 * b3: write marvin_acap_coder_reg(level, ntsc, -1) at the stream start, no phase needed. */
unsigned marvin_acap_coder_reg(unsigned level, int ntsc, int phase);

/* Register 3d b5 (araw since 2026-12-19, docs/reference/fpga-acap.md#composite-coding): the coder also codes one-lane
 * (decimated composite) records. An image without it passes composite through uncoded. */
#define MARVIN_ACAP_3D_CODER_ONE_LANE 0x20u

/* How many lanes the araw coder will code for this input: 2 = S-Video (two-lane pair records; the
 * coder goes on once the Y / C phase is known), 1 = composite (decimated, one lane; on at once) if the
 * image says it codes one-lane records (r3d = register 3d), 0 = the records stay uncoded. */
unsigned marvin_acap_coder_lanes(int svideo, unsigned r3d);

/* First sample of slot k: B + floor(k * spf_num / spf_den) (B: see the start edge above; 0 until known). */
uint64_t marvin_acap_slot_start(const marvin_acap_t *a, uint64_t k);

/* on_every only. The frame being built: 1 and the sample position it starts at, 0 = none. */
int marvin_acap_open_frame(const marvin_acap_t *a, int64_t *pos);
/* Moves the rows of field F in a frame of cfg's geometry down by `lines` field lines (negative: up). The rows
 * that nothing moves to get the status `missing`, their pixels stay. */
void marvin_acap_move_rows(const marvin_acap_config_t *cfg, uint8_t *pix, uint8_t *rows, unsigned F, int lines,
                           uint8_t missing);
/* Ends it now (on_every gets it as it is). */
void marvin_acap_close_frame(marvin_acap_t *a);
/* After marvin_acap_flush: where the video frame that the stop cut starts (what follows is not a whole
 * frame), -1 = none. */
int64_t marvin_acap_cut_pos(const marvin_acap_t *a);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_ACAP_H */
