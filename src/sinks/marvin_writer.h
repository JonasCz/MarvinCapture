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
 * Portable producer/consumer queue for the sinks layer. The producer is
 * always the USB thread (or, for analog, the
 * capture-assembly thread) and must never block on disk I/O -- a filesystem
 * stall must never make the FPGA's receive FIFO overrun. So marvin_writer_push()
 * either copies the caller's bytes in and returns immediately, or -- if the
 * queue is already full -- drops them and counts an overflow. It never waits.
 *
 * The queue is unit-aware: a push carries a
 * `kind` and monotonic `index` alongside the bytes, so the consumer thread
 * (which drives a marvin_sink_t) always sees whole frames/pictures/audio
 * blocks, never a partial one split across the ring's wraparound. Each
 * unit's bytes are still stored in one shared circular byte buffer (a
 * separate malloc per unit would be needless allocator traffic at capture
 * rates); a small ring of per-unit headers records where each one starts.
 */

#ifndef MARVIN_WRITER_H
#define MARVIN_WRITER_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MARVIN_UNIT_VIDEO = 0,
    MARVIN_UNIT_AUDIO,
    MARVIN_UNIT_RAW,   /* sink_raw / sink_rewrap: one DV frame or one HDV picture */
} marvin_unit_kind_t;

#define MARVIN_WRITER_DEFAULT_CAPACITY (64u << 20)
#define MARVIN_WRITER_PIPE_CAPACITY (256u << 20)  /* queue in front of a pipe (stdout) */
#define MARVIN_WRITER_ANALOG_CAPACITY (512u << 20) /* analog: raw frames at ~21 MB/s, so ~25 s;
                                                   64 MiB would ride out only ~3 s of disk stall */
#define MARVIN_WRITER_MAX_QUEUED_UNITS 4096

typedef struct marvin_writer marvin_writer_t;

/* Called on the consumer thread, once per queued unit, in push order.
 * Returning non-zero marks the writer failed; no more units are delivered
 * after that (marvin_writer_stop() still joins the thread). */
typedef int (*marvin_writer_consume_fn)(marvin_unit_kind_t kind, uint64_t index,
                                        const uint8_t *data, size_t len, void *user);

typedef struct {
    uint64_t backlog_bytes;     /* queued now */
    uint64_t backlog_high_water;
    uint64_t overflow_count;    /* units dropped because the queue was full */
    uint64_t units_pushed;
    uint64_t units_consumed;
    uint64_t bytes_pushed;
    int failed;                 /* the consumer returned an error: nothing more reaches the file */
    int overflowed;             /* MARVIN_WRITER_OVERFLOW_FATAL: the queue was full once; nothing was
                                   queued since (a hole in the stream must not be papered over) */
} marvin_writer_stats_t;

/* marvin_writer_start_ex() flags. */
#define MARVIN_WRITER_OVERFLOW_FATAL 1u  /* a full queue is an error, not a counted drop: a gap
                                          would corrupt a pipe's stream, and in a file it would
                                          shift the audio against the video for the rest of it
                                          (the sinks count frames, not time). The units queued
                                          before the overflow are still delivered; later pushes
                                          are refused. */
#define MARVIN_WRITER_REPEATS 2u       /* marvin_writer_push_repeat() is used: the consumer keeps
                                          a copy of the last MARVIN_UNIT_VIDEO unit it took */

/* capacity_bytes == 0 means MARVIN_WRITER_DEFAULT_CAPACITY. Starts the consumer
 * thread; returns NULL on allocation/thread-creation failure. */
marvin_writer_t *marvin_writer_start(size_t capacity_bytes, marvin_writer_consume_fn consume, void *user);
marvin_writer_t *marvin_writer_start_ex(size_t capacity_bytes, marvin_writer_consume_fn consume, void *user,
                                        unsigned flags);

/* Never blocks. Copies data in and wakes the consumer, or -- if there is not
 * room for it (byte capacity or MARVIN_WRITER_MAX_QUEUED_UNITS units already
 * queued) -- drops the whole unit and counts one overflow. Returns 1 if
 * queued, 0 if dropped. Safe to call after the consumer has failed (it will
 * just keep counting overflow, cheaply) but not after marvin_writer_stop(). */
int marvin_writer_push(marvin_writer_t *w, marvin_unit_kind_t kind, uint64_t index,
                       const uint8_t *data, size_t len);

/* Never blocks. Queues `count` more copies of the last MARVIN_UNIT_VIDEO unit pushed (needs
 * MARVIN_WRITER_REPEATS and a video unit pushed before): the stand-ins for lost frames, which then
 * take no room in the queue, so a long gap cannot fill it however fast it is pushed. They still
 * count in backlog_bytes (the file gets them), and the sink writes each one: the units pushed
 * behind them wait for that, and a sink slower than the gap needs can still fill the queue. Repeats
 * pushed one after another join one queue entry. They reach the consumer one unit at a time,
 * with the indexes from `index` on. Returns 1 if queued, 0 if refused (as marvin_writer_push()). */
int marvin_writer_push_repeat(marvin_writer_t *w, uint64_t index, uint32_t count);

/* Snapshot, cheap, any thread. */
void marvin_writer_get_stats(marvin_writer_t *w, marvin_writer_stats_t *out);

/* Lets the consumer drain everything already queued, joins its thread, frees
 * *w. Returns the consume callback's failure status: 0 if every unit that
 * was queued was consumed without the callback ever returning non-zero, -1
 * otherwise. A MARVIN_WRITER_OVERFLOW_FATAL overflow is not a failure here: the file ends
 * where the queue overflowed, and the owner decides what that means (marvin_writer_stats_t
 * overflowed). Safe with NULL. */
int marvin_writer_stop(marvin_writer_t *w);

/* Discards what is still queued and refuses further pushes; the consumer thread
 * ends after the unit it is in. For a pipe whose reader stalled: draining the
 * queue into it would block the capture's end for as long as the reader sleeps.
 * marvin_writer_stop() still has to be called. Safe with NULL. */
void marvin_writer_abort(marvin_writer_t *w);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_WRITER_H */
