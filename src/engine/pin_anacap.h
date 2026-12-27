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

/* Analog capture assembly for the acap and araw images (docs/reference/analog-engine.md),
 * hardware-free. What the session engine calls between the USB reader and the sink:
 *
 *   USB transfers (EP 0x82 / 0x86) -> pin_fpkt -> [araw: pin_rawdec, the decompressor on worker
 *   threads] -> pin_ajoin <- audio packets (EP 0x81, or EP 0x86 on the direct route)
 *   pin_ajoin (records and their samples, joined by sample index) -> pin_acap (lines, audio, Y / C
 *   phase) -> this module -> one callback per frame slot: a 4:2:2 frame (UYVY) and exactly the PCM of
 *   that slot.
 *
 * Time base: the audio sample count (the AC'97 codec runs from LLC, so audio and video never
 * drift). The output is constant frame rate: slot k is output frame k and has (k + 1) * spf_num /
 * spf_den - k * spf_num / spf_den samples (each rounded down): PAL 1920, NTSC 8008 per 5 slots (1601
 * or 1602). Every frame received gets one slot, in order. Where none starts within half a frame of
 * where the next is due, a stand-in fills that frame period (pin_anacap_policy_t below). A part of a
 * frame (under half a frame before the next start) is not shown (frames_extra).
 *
 * The slot's samples start where its frame starts. On a source with whole frames they simply go on,
 * bit for bit; after a jump (an edit, a player restart), or with frames of another length, pin_afit.h
 * resamples a little until they match again. Slot 0 starts at B: acap: the first frame start, so slot
 * 0 is the first whole frame; the part frames at the start and the stop are edges, not losses
 * (pin_acap.h; stats audio_lead, frames_edge, audio_tail); araw: the first decoded frame's start
 * (below). What the transport lost of the audio is silence (counted, flag AUDIO_FILLED).
 *
 * acap (design 2, BT.656): frames from pin_acap's line records. A flagged line (LONG, SHORT,
 * NOEAV, ...) is a bad row under the policy, nothing more (LONG lines are to be fixed at the
 * source: docs/reference/fpga-acap.md#long-line-diagnostics); counted per flag.
 *
 * araw (design 4, raw ADC samples): coded records are decompressed by pin_rawdec (worker threads;
 * no video knowledge there), pin_acap finds the Y / C phase; here lost records are filled
 * (repeats of the last pair: the time base stays right), records from before the phase is known
 * are held and released Y first once it is, and the raw bytes go to a raw frame decoder
 * (pin_anacap_decoder_t: the Rust Y/C decoder through pin_anacap_swdec.h, or a test double); its
 * frames carry the pair position where they start, which is mapped to the sample position through
 * the records' first-sample indexes. While acap.align is set and there is a decoder, nothing goes
 * out (lead-in) until two decoded frames in a row are locked (not REPEATED / NO_VLOCK / NO_HLOCK) and
 * one frame apart (+-3 samples: a start the decoder moved by a line or more, or its first part frame,
 * is not taken); B = the first one's sample position, and the samples before it are audio_lead. No
 * such pair within raw_align_max samples (no signal, snow at the start): B = the last frame that came,
 * locked or not (stats aligned 0).
 * Rows whose records were lost, not
 * decodable or flagged are the frame's bad rows (mapped by the BT.656 line numbers of the
 * geometry: (guess) the decoder's rows follow them). Without a decoder the module still delivers
 * the audio slots (video NULL) and the raw bytes (on_raw).
 *
 * Off-speed sources and VCRs: LLC is line-locked to the source, and the codec runs from LLC, so
 * a source running 1 % fast gives 1 % more lines and samples per host second, and the file plays
 * 1 % slow: picture and sound stay together (nothing is resampled or dropped). The measured speed
 * (samples per host second against 48 kHz, over the last 5 minutes) is in the stats. A VCR stop / unplug makes the SAA7113
 * free-run: synthetic lines (SYNTH), NOVIDEO slots (black), the audio goes on; the first EAV after
 * it (RESYNC) and the next field start bring frames back.
 *
 * Not thread-safe: one context, one thread at a time (the session's USB/parse thread). The slot
 * callback runs inside pin_anacap_feed / _on_record / _poll / _finish. */

#ifndef PIN_ANACAP_H
#define PIN_ANACAP_H

#include <stddef.h>
#include <stdint.h>

#include "pin_acap.h"
#include "pin_ajoin.h"
#include "pin_fpkt.h"
#include "pin_rawdec.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PIN_ANACAP_ACAP = 0,       /* BT.656 line records (design id 2) */
    PIN_ANACAP_ARAW = 1,       /* raw ADC records, coded or not (design id 4) */
} pin_anacap_mode_t;

/* slot flags */
enum {
    PIN_ANACAP_V_REPEATED = 0x01,   /* no usable frame: the last delivered frame again */
    PIN_ANACAP_V_BLACK = 0x02,      /* black (before the first frame, or NOVIDEO) */
    PIN_ANACAP_V_DAMAGED = 0x04,    /* the slot's frame had missing / bad rows (see conceal, rows) */
    PIN_ANACAP_V_NOVIDEO = 0x08,    /* the slot saw a sync loss (synthetic lines / decoder unlocked) */
    PIN_ANACAP_V_NONE = 0x10,       /* araw without a decoder: no video at all (video NULL) */
    PIN_ANACAP_V_UNLOCKED = 0x20,   /* the decoder was vertically unlocked (snow, no sync on the tape, a
                                     * rolling picture: pin_acap.h; araw: the software decoder's NO_VLOCK;
                                     * or the SAA7113's status said not locked): policy.unlocked */
    PIN_ANACAP_A_FILLED = 0x100,    /* some of the slot's audio is silence filled for a loss */
    PIN_ANACAP_A_FITTED = 0x200,    /* the slot's audio was resampled to follow the picture (pin_afit.h);
                                     * else it is the samples as received */
};

/* ---- concealment policy ----
 *
 * What a slot shows when its frame is missing or has missing / bad rows (a row is bad when its
 * line came flagged: LONG, SHORT, NOEAV, PROT, ...; araw: its records were lost, not decodable or
 * flagged). Owner's rule (2026-12-19), the defaults:
 *   no frame for the slot                       -> the previous frame (REPEAT)
 *   more than heavy_frac (50 %) of rows bad     -> the previous frame whole (REPEAT)
 *   up to heavy_frac                            -> those rows from the previous frame (PATCH)
 *   sync loss (no video)                        -> black
 *   decoder unlocked                            -> as received (PASS; owner 2026-12-19)
 * Every choice is a strategy, so other policies can be tried (e.g. to compare what USB stalls of
 * different lengths look like); a hook may decide per frame. The slot says what was done and which
 * rows (slot.rows). "Previous frame" = the last frame delivered as fresh (patched or not). */
typedef enum {
    PIN_ANACAP_C_PATCH = 0,    /* bad rows from the previous frame (black if none yet) */
    PIN_ANACAP_C_REPEAT = 1,   /* the previous frame whole (black if none yet) */
    PIN_ANACAP_C_BLACK = 2,    /* black */
    PIN_ANACAP_C_PASS = 3,     /* the frame as received: bad rows as sent, missing rows black, marked */
} pin_anacap_conceal_t;

/* row states (slot.rows; the hook's input uses GOOD / BAD / MISSING) */
enum {
    PIN_ANACAP_ROW_GOOD = 0,
    PIN_ANACAP_ROW_PATCHED = 1,   /* replaced by the previous frame's row */
    PIN_ANACAP_ROW_BAD = 2,       /* flagged / damaged, shown as sent (PASS) or not shown (REPEAT / BLACK) */
    PIN_ANACAP_ROW_MISSING = 3,   /* not received: black (PASS) or not shown (REPEAT / BLACK) */
};

/* the hook's view of a frame with bad rows */
typedef struct {
    uint64_t slot;
    unsigned height;
    const uint8_t *rows;       /* PIN_ANACAP_ROW_GOOD / _BAD / _MISSING per row */
    unsigned rows_bad, rows_missing;
    double frac;               /* (bad + missing) / height */
    int have_prev;             /* a previous frame exists */
} pin_anacap_damage_t;

/* returns the strategy to use; `proposed` is what the thresholds chose */
typedef pin_anacap_conceal_t (*pin_anacap_conceal_fn)(void *user, const pin_anacap_damage_t *d,
                                                      pin_anacap_conceal_t proposed);

typedef struct {
    double heavy_frac;            /* 0.5: more than this fraction of rows bad = heavy */
    pin_anacap_conceal_t light;   /* PATCH */
    pin_anacap_conceal_t heavy;   /* REPEAT */
    pin_anacap_conceal_t missing; /* no frame for the slot: REPEAT (or BLACK) */
    pin_anacap_conceal_t novideo; /* sync loss (synthetic lines, a dead field): BLACK (or REPEAT) */
    pin_anacap_conceal_t unlocked;/* decoder unlocked (V_UNLOCKED): PASS = the frame as the decoder made it,
                                   * through the rules above (default); BLACK; REPEAT = the last frame
                                   * delivered as fresh (black if none). PATCH counts as PASS */
    pin_anacap_conceal_fn decide; /* optional, per damaged frame */
    void *decide_user;
} pin_anacap_policy_t;

void pin_anacap_policy_default(pin_anacap_policy_t *p);

/* One frame slot. video: height rows of stride bytes, UYVY (Cb Y Cr Y), width pixels; NULL with
 * V_NONE. pcm: nsamples interleaved stereo s16 frames, from sample first_sample of the stream on.
 * All pointers valid during the call only. */
typedef struct {
    uint64_t slot;
    uint64_t first_sample;
    const uint8_t *video;
    unsigned width, height, stride;
    const int16_t *pcm;
    unsigned nsamples;
    unsigned ntaken;           /* the source samples they are made of (nsamples unless A_FITTED) */
    unsigned flags;
    int64_t frame_pos;         /* sample position where the frame starts (its first field's line
                                * 0), -1 when not a fresh frame (repeated / black / none) */
    pin_anacap_conceal_t conceal; /* what was done (DAMAGED, REPEATED, BLACK slots) */
    const uint8_t *rows;       /* height PIN_ANACAP_ROW_* of the slot's frame (also for a frame that
                                * was replaced whole: which rows made it so); NULL: no frame */
    unsigned rows_missing;     /* rows not received */
    unsigned rows_bad;         /* rows received flagged / damaged */
    unsigned rows_patched;     /* rows replaced by the previous frame's */
    int transport_loss;        /* records / packets were lost on the way while the frame was made:
                                * rows it lacks may be the transport's (USB, the FPGA's FIFO); 0: all came,
                                * what it lacks the source / decoder never gave */
} pin_anacap_slot_t;

typedef void (*pin_anacap_slot_fn)(void *user, const pin_anacap_slot_t *s);

/* araw: the raw bytes as they go to the decoder (Y first, two bytes per pair, or one per pair
 * when decimated; lost records filled), in stream order. The rawcap .u8 format (docs/reference/fpga-acap.md#raw-saa7113-samples). */
typedef void (*pin_anacap_raw_fn)(void *user, const uint8_t *data, size_t len);

/* ---- raw frame decoder (araw) ---- */

enum {
    PIN_ANACAP_RF_REPEATED = 0x01, /* the decoder's own stand-in on its frame grid: not used for a slot */
    PIN_ANACAP_RF_NO_HLOCK = 0x02,
    PIN_ANACAP_RF_NO_VLOCK = 0x04, /* not locked to the source's sync (noise, no sync, timing not found
                                    * yet): the slot is V_UNLOCKED, policy.unlocked decides */
    PIN_ANACAP_RF_NO_COLOUR = 0x08,
};

typedef struct {
    unsigned width, height, stride;
    const uint8_t *uyvy;       /* or YUY2 when yuyv is set (converted here) */
    int yuyv;
    uint64_t pair_pos;         /* LLC pair, counted over the bytes pushed (2 per pair, or 1
                                * decimated), where the frame starts */
    unsigned flags;            /* PIN_ANACAP_RF_* */
    const uint8_t *stale;      /* NULL, or height bytes: nonzero = the row was not renewed for this
                                * frame (it is the frame before's): a bad row under the policy */
} pin_anacap_rawframe_t;

typedef struct {
    void *ctx;
    /* Raw bytes in stream order. Returns 0, or -1 (counted, the stream goes on). */
    int (*push)(void *ctx, const uint8_t *data, size_t len);
    /* 1 = *out holds a frame (valid until the next call on the decoder), 0 = none ready. */
    int (*pull)(void *ctx, pin_anacap_rawframe_t *out);
    /* End of stream: decode everything pushed (may be NULL). */
    void (*drain)(void *ctx);
    /* Waits for the oldest work the decoder has in flight (its worker threads): 1 = waited (pull
     * again), 0 = none in flight (may be NULL: a decoder whose frames are out when push returns).
     * A slot that is due and has no frame yet waits for this before it is given up as missing:
     * a threaded decoder's frames come out up to its queue later than their input, which input
     * fed faster than real time (a replay, the backlog after a host stall) would overtake. */
    int (*wait)(void *ctx);
} pin_anacap_decoder_t;

/* ---- configuration ---- */

typedef struct {
    pin_anacap_mode_t mode;
    int ntsc;
    pin_acap_config_t acap;    /* geometry, timing, raw_pairs, phase detector: pin_acap_config_pal /
                                * _ntsc; its callbacks and long_ok / max_bad_rows are set here */
    pin_anacap_policy_t policy;   /* concealment (pin_anacap_policy_default) */
    pin_rawdec_config_t rawdec;   /* araw: the decompressor (threads 0 = auto, batch 1024);
                                   * its line_pairs / on_record are set here */
    unsigned rawdec_hold_ms;      /* araw: a part batch is decoded by pin_anacap_poll once it is this
                                   * old (40 ms) */
    unsigned latency;          /* samples past a slot's end before it is delivered (0 = default:
                                * 3 slots; acap: to know where a field of a short loss of vertical
                                * sync belongs, pin_acap.h "Cadence"; araw: the decoder's delay) */
    unsigned raw_hold_max;     /* araw: bytes held while the Y / C phase is unknown (0 = 1 MiB);
                                * beyond it the bytes go on as they came (counted) */
    unsigned raw_align_max;    /* araw: samples from the stream start to wait for the decoder's first
                                * frames to align slot 0 (0 = 1 s); acap.align 0: no wait */
    unsigned width;            /* araw: decoder frame size (720 x 576 / 480 by default) */
    unsigned height;
    int full_y;                /* araw: whole frames (the decoder's MCD_FULL_FRAME; width / height are
                                * theirs): the picture's first row in them; 0 = the picture only */
    pin_fpkt_config_t fpkt;    /* used by pin_anacap_feed (on_record / user are set here) */
    pin_ajoin_config_t join;   /* waiting limits (0 = pin_ajoin's; the callbacks are set here) */
    pin_fpkt_record_fn on_record; /* optional: every record as it came from pin_fpkt (tools' tallies) */
    pin_anacap_decoder_t decoder; /* araw: push NULL = no decoder */
    pin_anacap_slot_fn on_slot;
    pin_anacap_raw_fn on_raw;
    void *user;
} pin_anacap_config_t;

/* Defaults for a mode and standard: pin_acap_config_pal / _ntsc, raw_pairs 432, the default policy,
 * pin_rawdec defaults, pin_fpkt defaults with the design id of the mode. */
void pin_anacap_config_default(pin_anacap_config_t *cfg, pin_anacap_mode_t mode, int ntsc);

/* ---- counters ---- */

typedef struct {
    /* slots (one callback each) */
    uint64_t slots, slots_good, slots_damaged, slots_repeated, slots_black, slots_novideo;
    uint64_t slots_unlocked;   /* slots with V_UNLOCKED (not in slots_good; in the others as shown) */
    uint64_t slots_patched;    /* damaged frames shown with rows patched */
    uint64_t slots_passed;     /* damaged frames shown as received (PASS) */
    uint64_t frames_heavy;     /* frames with more than heavy_frac of their rows bad */
    uint64_t frames_missing;   /* slots without a frame (not counting sync loss) */
    uint64_t frames_extra;     /* parts of frames: less than half a frame before the next start (a jump, a
                                * new time base cut it): not shown, no loss */
    uint64_t frames_late;      /* frames that came after stand-ins for them went out: dropped */
    /* lines (acap) */
    uint64_t lines;            /* line records with video */
    uint64_t lines_long;       /* LONG: more than line_len bytes between EAVs (truncated) */
    uint64_t lines_short;      /* SHORT: padded */
    uint64_t lines_other_flags;/* NOEAV, PROT, FVCHG, TIMEOUT, LOST (any of them) */
    uint64_t lines_missing;    /* line records not received (lost in transport, FPGA drops) */
    uint64_t lines_vdrop;      /* video dropped by the FPGA (its FIFO full: the host was slow); araw: records */
    uint64_t lines_coded;      /* acap: lines that came with video, their coded bytes (raw: x line_len) */
    uint64_t lines_coded_bytes;
    uint64_t lines_badcode;    /* ... not decodable: missing rows */
    uint64_t rows_missing;     /* rows not received, in frames that reached a slot */
    uint64_t rows_bad;         /* rows flagged / damaged, in frames that reached a slot */
    uint64_t rows_patched;     /* rows shown from the previous frame */
    /* sync and clock */
    uint64_t sync_losses;      /* runs of synthetic lines (no EAV: source stopped / unplugged) */
    uint64_t synth_lines;
    uint64_t resyncs;
    uint64_t clk_restarts;     /* records with CLK (_pll images: the LLC PLL lost lock and the LLC
                                * side restarted) = lock drops seen in the stream */
    uint64_t field_parity;     /* F not alternating with the field counter */
    /* vertical sync (acap, pin_acap.h "Fields and vertical sync") */
    uint64_t fields_vcut;      /* fields started at the end of V blanking (the decoder's F stuck) */
    uint64_t fields_moved;     /* fields the decoder had put in the wrong place, moved back (whole lines) */
    uint64_t fields_unmoved;   /* ... shown before that was known, or their frame was not shown */
    uint64_t fields_timed;     /* fields begun by the host's own timing (the decoder's V jitters) */
    uint64_t fields_dead;      /* fields without a start for too long: their slots no video */
    uint64_t unlocks;          /* times the decoder was taken as vertically unlocked (V periods) */
    uint64_t vperiods_bad;     /* V periods outside the locked range */
    /* raw (araw) */
    uint64_t raw_records, raw_lost, raw_fill_bytes;
    uint64_t raw_long, raw_short, raw_stray;
    uint64_t yc_slips;         /* SLIP records (the slip guard restored the Y / C pairing) */
    uint64_t yc_phase_changes; /* the host's Y / C phase changed after it was first known */
    uint64_t raw_coded, raw_badcode, raw_noref;
    uint64_t raw_decoded_mt;   /* decoded by pin_rawdec (the rest of raw_coded by pin_acap: bad ones) */
    uint64_t raw_held, raw_unknown; /* records held until the phase was known / sent as they came */
    uint64_t dec_frames, dec_repeated, dec_nolock, dec_errors;
    uint64_t dec_waits;        /* due slots that waited for the decoder's threads (pin_anacap_decoder_t
                                * wait): input ahead of them by more than the latency */
    /* audio */
    uint64_t audio_samples;    /* delivered in slots */
    uint64_t audio_fill;       /* silence for lost samples */
    uint64_t audio_gaps;
    uint64_t audio_fitted;     /* slots whose audio was resampled to follow the picture (pin_afit.h) */
    uint64_t audio_cuts;       /* ... that needed a cut (too far off to work off) */
    double av_offset, av_offset_max; /* frame start - its audio's start, samples: now / the largest */
    uint64_t audio_jumps;      /* index jumps too long to fill (more than ~0.68 s lost) */
    uint64_t audio_tail;       /* samples after the last whole slot at the end: not delivered */
    /* start / stop edges (pin_acap.h: not losses; slot 0 = the first whole frame) */
    uint64_t audio_lead;       /* samples before slot 0 (acap: before the first frame start): not delivered */
    uint64_t audio_start_fill; /* samples the FPGA counted before its first record (unaligned: silence) */
    uint64_t frames_edge;      /* part frames at the start (before slot 0) and the stop (cut, or whole
                                * but their slot's audio incomplete): not delivered */
    uint64_t slot0_sample;     /* the sample position (FPGA index) of slot 0 */
    int aligned;               /* slot 0 starts at a frame start (acap: pin_acap's; araw: the decoder's) */
    uint64_t audio_packets;    /* audio packets, and how many said "codec not ready" / "invalid slot" */
    uint64_t audio_not_ready, audio_invalid;
    uint64_t audio_late;       /* samples that came after their record was given up on (in audio_fill) */
    uint64_t audio_lost_max;   /* the longest gap, samples */
    unsigned join_held_max;    /* the most records that waited for their audio */
    /* transport (pin_fpkt, only through pin_anacap_feed) */
    uint64_t packets, packets_lost, crc_errors, fpga_dropped_records;
    uint64_t packets_cut;          /* missing behind the last reads at the stop (pin_fpkt cut_at_stop; not in packets_lost) */
    uint64_t fillq[4];             /* packets per fill quartile of the FPGA record FIFO (pin_fpkt fillq) */
    uint64_t usb_bytes;            /* bytes read on both endpoints */
    /* speed */
    double speed;              /* samples per host second / 48000 over the last 5 min (1.0 = nominal), 0 = not known */
} pin_anacap_stats_t;

typedef struct pin_anacap pin_anacap_t;

/* NULL when out of memory or the configuration is invalid. */
pin_anacap_t *pin_anacap_new(const pin_anacap_config_t *cfg);
void pin_anacap_free(pin_anacap_t *c);

/* One completed bulk IN transfer (ep 0 = 0x82, 1 = 0x86, PIN_AJOIN_EP_AUDIO = 0x81: 64-byte audio
 * packets), now_ms a monotonic clock. The audio route (EP 0x81 or 0x86) shows in the data. */
void pin_anacap_feed(pin_anacap_t *c, unsigned ep, const uint8_t *data, size_t len, uint64_t now_ms);
/* Now and then when no data comes: pin_fpkt's timeouts, the speed estimate. */
void pin_anacap_poll(pin_anacap_t *c, uint64_t now_ms);
/* A pin_fpkt_record_fn (user = the pin_anacap_t), for callers that run pin_fpkt themselves. */
void pin_anacap_on_record(void *user, unsigned stream, unsigned rtype, const uint8_t *payload, unsigned len);
/* ... and the audio packets for them (any number of whole 64-byte packets). */
void pin_anacap_on_audio(pin_anacap_t *c, const uint8_t *data, size_t len);
/* End of stream: everything held is decoded and delivered, every slot the audio covers fully. */
void pin_anacap_finish(pin_anacap_t *c);

/* Counters, brought up to date. */
const pin_anacap_stats_t *pin_anacap_stats(pin_anacap_t *c);
const pin_acap_stats_t *pin_anacap_acap_stats(const pin_anacap_t *c);
const pin_fpkt_stats_t *pin_anacap_fpkt_stats(const pin_anacap_t *c);
const pin_ajoin_stats_t *pin_anacap_join_stats(const pin_anacap_t *c);

/* ---- araw line coder control (register 2a) ----
 *
 * The policy MarvinFpgaTool fw-acap-capture uses, for the session: the coder starts off; once the
 * Y / C phase is known 2a = pin_acap_coder_reg(level, ntsc, phase); after 0.5 s without a phase it
 * is switched on with Y taken as the 1st byte (still lossless, less compression), rewritten when
 * the phase shows up. Later the phase can only change after a CLK record (the LLC side restarted),
 * so a change is followed at most once per CLK event. Call pin_anacap_coder_poll() from the
 * session's tick with the seconds since the stream started: it returns 1 and the value when 2a
 * must be written; after the write succeeded call pin_anacap_coder_written(). level 0 = never on. */
void pin_anacap_coder_level(pin_anacap_t *c, unsigned level);
/* The lanes the coder codes for this session (pin_acap_coder_lanes): 2 = S-Video (the policy above,
 * the default), 1 = composite (decimated, one lane: no Y / C phase, so 2a is written at once),
 * 0 = never on (the image does not code these records). */
void pin_anacap_coder_lanes(pin_anacap_t *c, unsigned lanes);
int pin_anacap_coder_poll(pin_anacap_t *c, double t, uint8_t *reg);
void pin_anacap_coder_written(pin_anacap_t *c, uint8_t reg, double t);
int pin_anacap_raw_phase(const pin_anacap_t *c);

/* The decoder's own lock as last read (the SAA7113's status, 1 = locked): while 0, every slot is
 * V_UNLOCKED. Call from the thread that feeds (the session's status poll); default locked. */
void pin_anacap_set_decoder_lock(pin_anacap_t *c, int locked);
/* A new policy for the slots still to come (the same thread). */
void pin_anacap_set_policy(pin_anacap_t *c, const pin_anacap_policy_t *p);

/* "PAL", "acap", ... one line of the counters for logs (buf >= 256). */
void pin_anacap_summary(pin_anacap_t *c, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* PIN_ANACAP_H */
