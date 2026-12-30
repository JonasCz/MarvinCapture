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

/* Per-implementation constructors, wired up by the format switch in
 * marvin_sink_factory.c. Not part of the public sinks API (marvin_sink.h). */

#ifndef SINKS_INTERNAL_H
#define SINKS_INTERNAL_H

#include "marvin_sink.h"
#include "../core/marvin_cond.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* DV frames a sink holds back while looking for one with audio (the streams are fixed by the header). */
#define DV_HOLD_MAX 8

#ifdef __cplusplus
extern "C" {
#endif

marvin_sink_t *sink_raw_create(void);
marvin_sink_t *sink_nut_create(void);     /* analog to stdout: NUT, YUY2 + PCM */
marvin_sink_t *sink_avi_create(void);     /* MARVIN_FMT_ANALOG_AVI */
marvin_sink_t *sink_ffv1_create(void);    /* MARVIN_FMT_ANALOG_FFV1_MKV */

/* Tests only: start sink_ffv1's timelines at the given video frame and
 * audio sample instead of 0, to check timestamp handling as if the capture
 * had already run for hours. Call between create and open. */
void sink_ffv1_test_set_start(marvin_sink_t *s, int64_t video_frame, int64_t audio_sample);
marvin_sink_t *sink_rewrap_create(marvin_format_t format); /* DV_AVI, DV_MOV */
marvin_sink_t *sink_hdvmux_create(marvin_format_t format); /* HDV_MOV, HDV_MKV, HDV_TS_REPAIR: live, repairs damaged GOPs */
/* Tests only: sink_hdvmux's limit of bytes waiting for a repair before it gives up (behind), and
 * a delay each repair takes on top. Call between create and open. */
void sink_hdvmux_test_set(marvin_sink_t *s, uint64_t pend_limit, int worker_delay_ms);
/* Marks a closed MOV's open-GOP I pictures as random access points for players that read only
 * 'stss' (mov_rap.c). The bytes the file grew by, 0 if it has none, -1 on an error (the file
 * still plays, as it was). */
long long mov_add_rap_group(const char *path);
/* Gives a MOV's or MKV's video stream the tape's timecode (sink_timecode.c), before avformat_write_header()
 * and with avg_frame_rate set: the file's first frame is `back` frames before hh:mm:ss:ff
 * (negative: after). -1 if that is no timecode at this frame rate; the file then has none. */
struct AVStream;
int marvin_sink_set_timecode(struct AVStream *v, int hh, int mm, int ss, int ff, int drop, int64_t back);

/* The title and the fields of params (sink_tags.c), before avformat_write_header(), into a muxer; as one comment. */
#define MARVIN_SINK_COMMENT_MAX (MARVIN_SINK_TAGS * (int)(sizeof(marvin_sink_tag_t) + 4))
struct AVFormatContext;
void marvin_sink_set_metadata(struct AVFormatContext *fmt, const marvin_sink_params_t *p);
void marvin_sink_tags_comment(const marvin_sink_params_t *p, char *out, size_t cap);

/* Tests only (marvin_sink_fault.c): the seam MARVIN_TEST_WRITE_FAIL_AFTER=<bytes>, a file that takes
 * that many bytes and refuses the rest, as a full drive would. marvin_sink_fault_budget() is a new
 * file's budget (UINT64_MAX: the seam is off); marvin_sink_fault_fwrite() is fwrite() within
 * *left (short, errno ENOSPC, where it runs out). */
uint64_t marvin_sink_fault_budget(void);
size_t marvin_sink_fault_fwrite(const void *data, size_t len, FILE *f, uint64_t *left);

/* The output file of a muxer (marvin_sink_fault.c), instead of avio_open(): FFmpeg's own writes 32 KB or 256 KB at a time and
 * may flush after every packet; this one gathers MARVIN_SINK_AVIO_BUF, so that a drive that several things write to does not
 * seek between small pieces. (With one of the seams above or below set: small pieces, so that they strike where they say.) 0 or
 * negative. Closing (NULL is fine): negative when the final flush, a write before or the close failed. */
#define MARVIN_SINK_AVIO_BUF (1 << 20)
struct AVIOContext;
int marvin_sink_avio_open(struct AVIOContext **pb, const char *path);
int marvin_sink_avio_close(struct AVIOContext **pb);
marvin_sink_t *sink_hwenc_create(marvin_format_t format);  /* ANALOG_ / DV_ H264_MKV, HEVC_MKV */

/* Tests only (marvin_sink_fault.c): MARVIN_TEST_WRITE_STALL=<bytes>:<ms> makes a file opened through
 * marvin_sink_avio_open() stop for <ms> once, at the first
 * write past <bytes>, as a drive that spins up or a share that stalls would.
 * MARVIN_TEST_STALL_TIMEOUT_MS=<ms> replaces the encoder sinks' watchdog (STALL_TIMEOUT_S) and
 * close()'s patience with a thread stuck in a write (MARVIN_SINK_CLOSE_STALL_S) by <ms>. */
long marvin_sink_fault_stall_timeout_ms(long dflt_ms);

/* A sink's status as its writer thread last left it, for readers on other threads (the
 * session's status, the size and disk checks): the writer thread updates its own copy freely and
 * publishes it after each call, so a reader never sees a half-updated struct. */
typedef struct {
    pthread_mutex_t m;
    marvin_sink_status_t st;
} marvin_sink_status_pub_t;

static inline void marvin_sink_status_pub_init(marvin_sink_status_pub_t *p)
{
    pthread_mutex_init(&p->m, NULL);
    memset(&p->st, 0, sizeof(p->st));
}

static inline void marvin_sink_status_pub_destroy(marvin_sink_status_pub_t *p)
{
    pthread_mutex_destroy(&p->m);
}

static inline void marvin_sink_status_publish(marvin_sink_status_pub_t *p, const marvin_sink_status_t *st)
{
    pthread_mutex_lock(&p->m);
    p->st = *st;
    pthread_mutex_unlock(&p->m);
}

static inline void marvin_sink_status_read(marvin_sink_status_pub_t *p, marvin_sink_status_t *out)
{
    pthread_mutex_lock(&p->m);
    *out = p->st;
    pthread_mutex_unlock(&p->m);
}

/* The encoder sinks (FFV1, H.264 / HEVC) write the file from their own threads. This tells a
 * drive that stalls (a thread is inside a file write) from an encoder that hangs (none is), and
 * lets close() give up on threads stuck in a write to a share that is gone instead of waiting for
 * the OS forever. */
#define MARVIN_SINK_CLOSE_STALL_S 60
typedef struct {
    pthread_mutex_t m;
    pthread_cond_t c;
    int in_write;        /* threads inside a file write */
    uint64_t writes;     /* file writes finished */
    int done;            /* threads that ended */
} marvin_sink_watch_t;

static inline void marvin_sink_watch_init(marvin_sink_watch_t *w)
{
    pthread_mutex_init(&w->m, NULL);
    marvin_cond_init_timed(&w->c);
    w->in_write = 0;
    w->writes = 0;
    w->done = 0;
}

static inline void marvin_sink_watch_destroy(marvin_sink_watch_t *w)
{
    pthread_mutex_destroy(&w->m);
    pthread_cond_destroy(&w->c);
}

static inline void marvin_sink_watch_write(marvin_sink_watch_t *w, int begin)
{
    pthread_mutex_lock(&w->m);
    if (begin) {
        w->in_write++;
    } else {
        w->in_write--;
        w->writes++;
    }
    pthread_cond_broadcast(&w->c);
    pthread_mutex_unlock(&w->m);
}

/* 1 while a thread is inside a file write: a full queue is the drive's doing, not the encoder's */
static inline int marvin_sink_watch_writing(marvin_sink_watch_t *w)
{
    pthread_mutex_lock(&w->m);
    int n = w->in_write;
    pthread_mutex_unlock(&w->m);
    return n > 0;
}

/* A thread's last act. */
static inline void marvin_sink_watch_thread_done(marvin_sink_watch_t *w)
{
    pthread_mutex_lock(&w->m);
    w->done++;
    pthread_cond_broadcast(&w->c);
    pthread_mutex_unlock(&w->m);
}

/* Waits until `threads` threads have called marvin_sink_watch_thread_done(), as long as something
 * moves (a thread ends or a write finishes) at least every stall_ms. 0: they ended (join them);
 * -1: stuck that long, most likely in a write that never returns (a share that is gone). */
static inline int marvin_sink_watch_wait_done(marvin_sink_watch_t *w, int threads, long stall_ms)
{
    pthread_mutex_lock(&w->m);
    for (;;) {
        if (w->done >= threads) {
            pthread_mutex_unlock(&w->m);
            return 0;
        }
        uint64_t writes = w->writes;
        int done = w->done;
        if (marvin_cond_timedwait_ms(&w->c, &w->m, stall_ms) == ETIMEDOUT && w->writes == writes &&
            w->done == done && w->done < threads) {
            pthread_mutex_unlock(&w->m);
            return -1;
        }
    }
}

/* Shared by the sinks and the engine: PAL/NTSC DV sample aspect ratios per the
 * FFmpeg dv profile tables (documented at their point of use), and HDV's from its
 * raster. height is used for HDV (SD takes 576 / 480 lines from is_pal). */
void marvin_sink_sar_for(marvin_kind_t kind, int is_pal, marvin_aspect_t aspect, int width, int height,
                         int *sar_num, int *sar_den);

/* sink_rewrap.c's per-frame DV audio rule, shared with its test. A track
 * that has written apts samples is handed avail more for the frame whose
 * end is target_after samples into the file. DV frames carry a varying
 * number of samples (1067 or 1068 at 32 kHz / 29.97 fps, 1600 or 1602 at
 * 48 kHz), so every sample is kept while the track stays within half a
 * frame of the video. Only beyond that (a frame whose audio did not demux,
 * or the demuxer returning two frames' worth) is it trimmed or padded back
 * onto the video timeline. frame is the samples in one frame. */
static inline void marvin_dv_audio_fit(int64_t apts, int64_t avail, int64_t target_after,
                                       int64_t frame, int64_t *take, int64_t *pad)
{
    int64_t tol = frame / 2;
    *take = avail;
    *pad = 0;
    if (apts + avail > target_after + tol)
        *take = target_after > apts ? target_after - apts : 0;
    else if (apts + avail < target_after - tol)
        *pad = target_after - (apts + avail);
}

#ifdef __cplusplus
}
#endif

#endif /* SINKS_INTERNAL_H */
