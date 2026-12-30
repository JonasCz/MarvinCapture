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

/* Analog playout feed for the aplay image (docs/reference/fpga-aplay.md#out-stream-transport,
 * docs/reference/analog-engine.md), hardware-free: frames (UYVY 4:2:2) and 48 kHz stereo PCM in,
 * the OUT stream out (marvin_aplay's writer: one line record per timeline line with its samples and,
 * on content lines, its video; chunks tagged with their endpoint).
 *
 * Timeline: TL 0 = line 1 of the first frame after RUN; frame f = TL f x LPF .. (f + 1) x LPF - 1
 * (LPF 625 / 525). Line TL carries samples A(TL) .. A(TL + 1) - 1, A(TL) = floor(TL x 2HT / 1125):
 * frame f carries exactly samples floor(f x spf_num / spf_den) .. of the PCM pushed (PAL 1920 per
 * frame, NTSC 8008 per 5), so audio and video are locked by construction, as the image plays them.
 * Frame rows: field 0's content window (PAL 23-310, NTSC 23-262) on the even rows when top_field
 * is 0 (PAL), field 1's (336-623 / 285-524) on the even rows when 1 (NTSC). So field 0, sent first,
 * is the top one on PAL and the bottom one on NTSC; a source of the other order is played with
 * marvin_anaplay_set_field_order: field 1 from a frame, field 0 from the frame before, so the rows
 * stay where they are and the two fields go out in the source's order (one field later).
 *
 * Production (marvin_anaplay_produce): a frame's lines are made only when the frame and all of its
 * samples are queued. When the session's transfer queue runs low it may allow an underrun: a
 * missing frame is then the last frame again (or black before any; counted) and missing samples
 * are silence (counted), so the timeline never stalls on the host. The FPGA's own underruns
 * (lines it had to repeat) come from its status block (marvin_anaplay_status).
 *
 * The A/V sync checker (a flash-and-beep source, e.g. the aplay image's own, register 21 = 0x23, played
 * on one box into acap on the other) is here too.
 *
 * Not thread-safe: one context, one thread at a time. */

#ifndef MARVIN_ANAPLAY_H
#define MARVIN_ANAPLAY_H

#include <stddef.h>
#include <stdint.h>

#include "marvin_aplay.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int ntsc;
    marvin_aplay_window_t win; /* content window (marvin_aplay_default_window) */
    unsigned top_field;        /* field whose lines are the even rows: 0 PAL, 1 NTSC */
    unsigned width, height;    /* frame size pushed (720 x 576 / 480) */
    unsigned frames_max;       /* frames queued at most (8) */
    unsigned audio_max;        /* samples queued at most (2 s = 96000) */
    int black_on_underrun;     /* 1: an underrun frame is black, 0: the last frame again (0) */
    marvin_aplay_config_t writer; /* chunk size, endpoints; on_chunk / user required */
} marvin_anaplay_config_t;

void marvin_anaplay_config_default(marvin_anaplay_config_t *cfg, int ntsc);

typedef struct {
    /* host side */
    uint64_t tl;                /* next timeline line to make */
    uint64_t lines, frames;     /* made */
    uint64_t frames_pushed, frames_dropped; /* queue full on push */
    uint64_t frames_repeated;   /* underrun: the last frame again */
    uint64_t frames_black;      /* underrun: black (none yet, or black_on_underrun) */
    uint64_t samples_pushed, samples_dropped, samples_sent;
    uint64_t samples_silence;   /* underrun: silence sent for missing samples */
    uint64_t chunks;
    /* video coding (marvin_aplay_vcode, always on): bytes of the video lines as raw, as sent; lines */
    uint64_t video_bytes_raw, video_bytes_sent;
    uint64_t video_lines_raw, video_lines_1d, video_lines_2d;
    /* FPGA side (status block, counters extended to 64 bits) */
    int have_status;
    uint64_t fpga_tl, fpga_s;
    uint64_t fpga_played, fpga_underrun, fpga_early, fpga_late, fpga_audio_empty, fpga_silence;
    int64_t lead_lines;         /* lines made - the FPGA's TL at the last status (the host's lead) */
    int framing_error;
} marvin_anaplay_stats_t;

typedef struct marvin_anaplay marvin_anaplay_t;

/* NULL for a bad config / out of memory. */
marvin_anaplay_t *marvin_anaplay_new(const marvin_anaplay_config_t *cfg);
void marvin_anaplay_free(marvin_anaplay_t *p);

/* A new run (the image's stream reset and RUN = 1 are the session's): TL 0, seq8 0, queues
 * emptied, counters cleared. */
void marvin_anaplay_start(marvin_anaplay_t *p);

/* Queues a frame (height rows of stride bytes, UYVY). 0, or -1 when the queue is full (counted). */
/* The order of the frames to come: 0 top field first, 1 bottom field first. Default: the
 * standard's own (PAL top, NTSC bottom). Call before the first marvin_anaplay_produce(). */
void marvin_anaplay_set_field_order(marvin_anaplay_t *p, int bff);
int marvin_anaplay_push_frame(marvin_anaplay_t *p, const uint8_t *uyvy, unsigned stride);
/* Queues interleaved stereo samples; returns how many were taken (the rest: queue full, counted). */
unsigned marvin_anaplay_push_audio(marvin_anaplay_t *p, const int16_t *pcm, unsigned n);

/* Makes up to max_lines line records (whole chunks go to on_chunk as they fill). allow_underrun:
 * a frame (or samples) not queued when due is replaced (last frame / black, silence) instead of
 * stopping there. Returns the lines made. */
unsigned marvin_anaplay_produce(marvin_anaplay_t *p, unsigned max_lines, int allow_underrun);

/* Pads and hands out the last chunk (end of the run). */
int marvin_anaplay_flush(marvin_anaplay_t *p);

/* A status block read from the image (marvin_aplay_status_decode): extends its counters (TL / S 24
 * bits, the event counters 16 bits in this build) and updates the lead. Call often enough (an
 * event counter must not move by 65536 between two calls: ~1 s of lines). */
void marvin_anaplay_status(marvin_anaplay_t *p, const marvin_aplay_status_t *st);

const marvin_anaplay_stats_t *marvin_anaplay_stats(const marvin_anaplay_t *p);

/* First sample of frame f: floor(f x 1920) / floor(f x 8008 / 5). */
uint64_t marvin_anaplay_frame_sample(int ntsc, uint64_t f);

/* The checker: frames (with the sample position where they start) and the PCM of a capture.
 *
 * Flash: a frame whose mean luma (rows 8.., pixels 16.., sampled) is at least luma_delta above
 * the dark level (the mean luma of the last frame that was not a flash) after a frame that was
 * not a flash. Relative, because the real chain's "black" is not 16 (aplay's counter pattern:
 * bands and a moving bar, mean luma 89-128 through composite) and a fixed 128 sat on it.
 *
 * Beep, per channel (the bench cables may be crossed, one channel may be silent or carry
 * something else): armed after quiet_len samples below level_thr / 2; a candidate starts at the
 * first sample above level_thr; it is a beep only if each of the next confirm_win windows of 48
 * samples (one 1 kHz cycle) peaks above level_thr / 2, else it is a spike (counted, the channel
 * stays armed: today's capture had single full-scale samples that the old detector took as beeps).
 * The onset is walked back from the crossing to the last sample at or below the beep's peak / 8
 * (the synthetic sine from phase 0 gives its first sample; a band-limited square edge the sample
 * before the step, past the ADC filter's pre-ringing). The channel with more beeps is used.
 *
 * Pairing: each flash (in order) with the nearest unused beep within max_pair samples; offset =
 * onset - flash start (samples; positive = the sound is late). A flash or beep left over is
 * unpaired, unless its pairing window reaches past the start or end of the capture (edge). */
#define MARVIN_AVSYNC_MAX 1024
typedef struct {
    int64_t onsets[MARVIN_AVSYNC_MAX];
    int peaks[MARVIN_AVSYNC_MAX];
    unsigned lens[MARVIN_AVSYNC_MAX]; /* samples from the onset to the last loud sample (0: not ended) */
    unsigned nonset, spikes;
    unsigned quiet;
    int armed;
    /* candidate */
    int cand;
    int64_t cand_cross;
    unsigned cand_n;           /* samples since the crossing */
    int cand_wpeak, cand_peak, cand_ok;
    int pre[48];               /* |v| of the 48 samples before the crossing */
    int hist[48];              /* ring: |v| of the last 48 samples */
    unsigned hpos;
    int64_t last_loud;         /* after a confirmed beep: its last sample above level_thr / 2 */
    int in_beep;
} marvin_avsync_chan_t;

typedef struct {
    unsigned luma_delta;       /* 64 */
    int level_thr;             /* 1000 */
    unsigned quiet_len;        /* 480 samples */
    unsigned confirm_win;      /* 4 windows of 48 samples */
    unsigned max_pair;         /* samples: farthest pairing (12000 = 250 ms) */
    /* state */
    int have_dark, prev_flash;
    double dark;
    int64_t flashes[MARVIN_AVSYNC_MAX];
    unsigned nflash;
    int64_t video_first, video_last, video_end; /* sample span of the frames seen (-1: none) */
    marvin_avsync_chan_t ch[2];
    int have_audio;
    uint64_t audio_first, samples;
} marvin_avsync_check_t;

void marvin_avsync_check_init(marvin_avsync_check_t *c);
/* A frame (UYVY) starting at sample pos (only fresh frames: pos >= 0). */
void marvin_avsync_check_frame(marvin_avsync_check_t *c, const uint8_t *uyvy, unsigned width, unsigned height,
                               unsigned stride, int64_t pos);
/* PCM, continuous from sample `first`. */
void marvin_avsync_check_audio(marvin_avsync_check_t *c, uint64_t first, const int16_t *pcm, unsigned n);

typedef struct {
    unsigned flashes, onsets, pairs;   /* onsets: beeps on the channel used */
    unsigned unpaired_flashes, unpaired_onsets;   /* not counting the edge ones */
    unsigned edge_flashes, edge_onsets;
    int channel;                       /* channel used (0 L, 1 R) */
    unsigned ch_onsets[2], ch_spikes[2];
    int beep_peak;                     /* largest beep peak (channel used) */
    double beep_len;                   /* mean beep length (samples, channel used, ended beeps) */
    double mean, min, max, spread;     /* offsets in samples (spread = max - min) */
    double mean_ms;
} marvin_avsync_result_t;

void marvin_avsync_check_result(const marvin_avsync_check_t *c, marvin_avsync_result_t *r);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_ANAPLAY_H */
