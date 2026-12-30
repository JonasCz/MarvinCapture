/*
 * Pinnacle Studio 500-USB open driver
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

/*
 * File-output layer. A marvin_sink_t is the thing that turns whole units
 * (a DV frame, an HDV picture's TS packets, one analog video frame, one
 * analog audio block) into bytes on disk in some container/codec. It never
 * touches USB and is always driven from the marvin_writer consumer thread (see
 * marvin_writer.h), so a slow disk or a slow encoder never blocks capture --
 * marvin_writer already dropped-and-counted before a sink ever sees a unit.
 *
 * One sink instance handles one output file (or, for sink_avi/sink_rewrap
 * over the size limit their underlying writer imposes, one logical
 * recording spanning several segment files -- transparent to the caller).
 */

#ifndef MARVIN_SINK_H
#define MARVIN_SINK_H

#include "../api/marvin_api.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A field of the file's metadata, by its own name ("MARVINCAPTURE_DECK_GUID"). */
#define MARVIN_SINK_TAGS 16
typedef struct {
    char key[40], value[128];
} marvin_sink_tag_t;

typedef struct {
    marvin_kind_t kind;          /* MARVIN_KIND_ANALOG / _DV / _HDV */
    int width, height;
    int fps_num, fps_den;        /* PAL 25/1, NTSC 30000/1001; HDV: the stream's */
    int interlaced;              /* analog: 1; DV: field order still applies (BB);
                                    HDV: from the stream, 0 for 720p / 1080p */
    int top_field_first;         /* analog: the field order setting; HDV: the stream's; DV: 0 (BFF) */
    marvin_aspect_t aspect;      /* display aspect; MARVIN_ASPECT_AUTO resolved by the caller
                                    before this point -- a sink never guesses */
    int sample_aspect_num, sample_aspect_den;  /* derived from aspect + geometry, see sink_ffv1.c */
    marvin_matrix_t colour_matrix; /* BT.601 SD / BT.709 HDV */
    int audio_rate;                /* 48000, 44100 or 32000 */
    int audio_channels;            /* 2, or 4 for the 32 kHz 12-bit DV mode (two stereo pairs) */
    char title[MARVIN_TEXT_MAX];   /* UTF-8, "" for none */
    /* marvin_sink_tag_add(). MOV and MKV: fields by these names. AVI, which knows only its own: all in the comment, "NAME=value; ...". */
    marvin_sink_tag_t tags[MARVIN_SINK_TAGS];
    int ntags;
    /* The format settings of marvin_capture_opts_t (marvin_format_options()); a sink ignores the
     * ones that are not its own. A zeroed struct is FFV1 "fast" and keep-fields, but quality
     * 0 = the best (largest) H.264 / HEVC: set video_quality. */
    int deinterlace;             /* sink_hwenc: a marvin_deinterlace_t */
    int video_quality;           /* sink_hwenc: 0..51, lower = better (marvin_hwenc.h) */
    int ffv1_compression;        /* sink_ffv1: a marvin_ffv1_compression_t */
    int pcm_audio;               /* sink_hdvmux: the MP2 audio decoded to 16-bit PCM; 0: copied */
    int timecode_track;          /* sink_rewrap (MOV), sink_hdvmux: the tape's timecode, MOV a track, MKV a tag */
} marvin_sink_params_t;

/* Adds a field; NULL or an empty value: nothing. The value (UTF-8) becomes one line without blanks at its ends, and is cut on a
 * character boundary to 127 bytes. */
void marvin_sink_tag_add(marvin_sink_params_t *p, const char *key, const char *value);

typedef struct {
    uint64_t bytes_written;
    uint64_t units_written;
    uint64_t units_damaged;      /* e.g. a DV/HDV unit that didn't pass the sequence-count check */
    uint64_t audio_padded_samples; /* silence inserted to keep audio in sync with video */
    uint64_t bytes_queued;       /* sink_hdvmux: bytes taken but not in the file yet (GOPs waiting
                                    to be checked, pictures waiting behind a repair); at most
                                    MARVIN_HDVMUX_QUEUE_MAX */
    int encoder_behind;          /* sink_ffv1, sink_hwenc: the encode thread's queue is backing up */
    int pipe_closed;             /* stdout sinks: the reading program is gone (not a disk error) */
    int reencode_behind;         /* sink_hdvmux: checking or repairing GOPs cannot keep up; the
                                    sink failed with MARVIN_ERR_CODEC and the capture ends */
    int fail_reason;             /* a MARVIN_SINK_FAIL_* (marvin_stop.h): the sink failed on purpose, with
                                    last_error MARVIN_ERR_CODEC, because something the file must have
                                    is missing (no audio, ...); 0 otherwise */
    /* sink_hdvmux (HDV MOV / MKV), what the file got: frames written; of them, frames "with
     * error" (re-encoded: _video, played with audio replaced by silence: _audio, maybe both); and frames that repeat a
     * neighbour because their picture was lost (they are "with error" too). Other sinks: 0. */
    uint64_t frames_out;
    uint64_t frames_error, frames_error_video, frames_error_audio;
    uint64_t frames_repeated;
    marvin_status_t last_error;
} marvin_sink_status_t;

/* sink_hdvmux's queues: GOPs waiting for its decode thread, and what waits in front of the muxer
 * behind a repair. More than that and the sink fails (reencode_behind). Together the most a
 * HDV MOV / MKV file can still grow by after the session last looked at its size, before its
 * trailer (marvin_stop_file_cap_queued()). */
#define MARVIN_HDVMUX_GQ_LIMIT (64ull << 20)
#define MARVIN_HDVMUX_PEND_LIMIT (160ull << 20)
#define MARVIN_HDVMUX_QUEUE_MAX (MARVIN_HDVMUX_GQ_LIMIT + MARVIN_HDVMUX_PEND_LIMIT)

typedef struct marvin_sink marvin_sink_t;

struct marvin_sink {
    /* Opens `path` (extension may be added/changed by the sink to match its
     * container). Returns MARVIN_OK, or an error that marvin_strerror() explains. */
    marvin_status_t (*open)(marvin_sink_t *s, const char *path, const marvin_sink_params_t *params);

    /* DV: one whole reassembled frame (marvin_dvunits' `write` callback).
     * HDV: one whole picture's TS packets. Sinks that don't accept a kind
     * (e.g. sink_avi is analog-only) return MARVIN_ERR_ARG. A DV unit that is
     * not a whole frame (a replay of a damaged file, a future source) must
     * not reach a muxer: every sink here rejects anything that is not exactly
     * DV_SEQ_COUNT_NTSC (10) or DV_SEQ_COUNT_PAL (12) whole sequences and
     * counts it as damaged instead of feeding a malformed frame to a muxer
     * or codec that assumes a fixed frame size. */
    marvin_status_t (*write_unit)(marvin_sink_t *s, const uint8_t *data, size_t len);

    /* Analog only. */
    marvin_status_t (*write_video)(marvin_sink_t *s, const uint8_t *yuyv, size_t len);
    marvin_status_t (*write_audio)(marvin_sink_t *s, const int16_t *pcm, size_t frames);

    /* Finalises (indexes, remux-at-close fallback if the sink used one,
     * flushes an encoder thread) and frees *s. Always callable, even after
     * an earlier write failed. */
    marvin_status_t (*close)(marvin_sink_t *s);

    void (*get_status)(marvin_sink_t *s, marvin_sink_status_t *out);

    int supports_title;

    /* Set by the closer before close(): a sink that counts frames itself (frames_out) stores its
     * last status there, with what close() still wrote. NULL: nobody asks. */
    marvin_sink_status_t *final_status;

    void *priv;
};

/* Allocates and returns the right marvin_sink_t for `format`, not yet open()ed.
 * NULL if the format is unknown / not implemented. Free with sink->close()
 * (which frees *sink too, matching how open() failures are handled --
 * see each sink_*.c). */
marvin_sink_t *marvin_sink_create(marvin_format_t format);

/* Wraps a file sink (from marvin_sink_create(), not yet open()ed) so its file is created by the
 * first video unit instead of by open(): a capture that gets no video leaves no file and does
 * not touch one that is already there. Takes over `inner` (close() closes it); NULL if inner is NULL.
 * get_status().units_written counts the video units the real sink accepted. See sink_lazy.c. */
marvin_sink_t *marvin_sink_lazy(marvin_sink_t *inner);

/* Numbered output (marvin_capture_opts_t.first_number >= 1): what a lazy sink does when its file
 * cannot be created under its name because the name is taken (Android shared storage: a file
 * this app cannot see; see sink_lazy.c). next(ctx, k, out, cap) writes the name k numbers further
 * on (k = 1, 2, ...) and returns 0, or -1 if there is none; at most MARVIN_SINK_LAZY_MAX_SKIP are
 * tried. The sink owns ctx from here on and calls ctx_free(ctx) when it is closed (at once if s
 * is not a lazy sink). Call before open(). */
#define MARVIN_SINK_LAZY_MAX_SKIP 1000
typedef int (*marvin_sink_name_fn)(void *ctx, unsigned k, char *out, size_t cap);
void marvin_sink_lazy_set_renumber(marvin_sink_t *s, marvin_sink_name_fn next, void *ctx,
                                   void (*ctx_free)(void *ctx));

/* How many numbers a lazy sink skipped for its file (0: it kept its name, or it is no lazy
 * sink, or the file does not exist yet) and, if that is not 0, the name it used in out. Safe from
 * any thread while the writer feeds the sink. */
unsigned marvin_sink_lazy_renumbered(marvin_sink_t *s, char *out, size_t cap);

/* Where a sink would write a temporary file: NULL or "" = next to the output file (the default),
 * else this directory. Process-wide (marvin_set_app_dirs()), for sinks opened afterwards. -1 if dir
 * is too long. No sink writes one at present (HDV to MOV / MKV is written live). */
int marvin_sink_set_temp_dir(const char *dir);

/* The sink for `--capture -` (open() it with the path "-"): DV raw DIF, HDV
 * MPEG-TS, analog NUT (rawvideo YUY2 + pcm_s16le). NULL for an unknown kind. */
marvin_sink_t *marvin_sink_create_stdout(marvin_kind_t kind);

/* Routes FFmpeg's own log messages into the core log (marvin_log.h) instead of stderr: once per
 * process, from whoever uses FFmpeg first (sink_avlog.c). With marvin_sink_av_log_quiet(1) the
 * calling thread's messages go to the debug level (an encoder probe whose attempts may fail);
 * marvin_sink_av_log_quiet(0) ends that. */
void marvin_sink_av_log_install(void);
void marvin_sink_av_log_quiet(int quiet);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_SINK_H */
