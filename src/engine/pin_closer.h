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
 * pin_closer -- finishes output files on a thread of its own.
 *
 * Closing a file drains its writer queue and finalises the container (for
 * HDV to MOV / MKV it waits for the GOP repairs still running, sink_hdvmux.c);
 * a big queue can take a while. Done on the USB read thread under the session lock (as it was), a
 * scene split lost the stream for that long and froze status calls. Here a
 * file is handed over (its writer and sink) and the capture goes on into the
 * next file at once. Files close one at a time, in the order handed over.
 *
 * The closer thread never takes the session lock, so the session may wait
 * for it (pin_closer_wait()) while holding that lock.
 */
#ifndef PIN_CLOSER_H
#define PIN_CLOSER_H

#include "../api/pin_api.h"
#include "../sinks/pin_sink.h"
#include "../sinks/pin_writer.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pin_closer pin_closer_t;

/* One file, closed. */
typedef struct {
    pin_status_t status;     /* the sink's close(), or PIN_ERR_IO if a write failed while draining */
    uint64_t units;          /* video units in the file (0: it was never created) */
    int announced;           /* as handed over: PIN_EVT_FILE_OPENED was sent for it */
    const char *path;
} pin_closer_done_t;

/* Frame counts of a sink that counts what its file got (sink_hdvmux: frames_out, frames_error,
 * _video, _audio, frames_repeated of pin_sink_status_t). */
typedef struct {
    int64_t frames, error, error_video, error_audio, repeated;
} pin_closer_frames_t;

/* Called on the closer thread, without its lock, after each file; the file's counts are in
 * pin_closer_take() by then. */
typedef void (*pin_closer_done_fn)(void *user, const pin_closer_done_t *d);

pin_closer_t *pin_closer_create(pin_closer_done_fn done, void *user);

/* Hands over a file: stops `writer` (it delivers what is queued, to `sink`
 * only: its consumer must not look the sink up anywhere else), takes the
 * sink's final counts and closes it. bytes / units / frames (NULL: none): what the
 * caller has already counted for it; the rest is added to pin_closer_take()'s totals
 * (the frames from the status the sink leaves in final_status when it closes).
 * reserve: disk space the close still needs (the queued data); counted in
 * pin_closer_pending_bytes() until the file is closed. If the job cannot be
 * queued, the file is closed here and now. */
void pin_closer_submit(pin_closer_t *c, pin_writer_t *writer, pin_sink_t *sink, const char *path,
                       int announced, uint64_t bytes, uint64_t units, uint64_t reserve,
                       const pin_closer_frames_t *frames);

/* Returns once every file handed over is closed. */
void pin_closer_wait(pin_closer_t *c);

/* A file handed over is not closed yet. */
int pin_closer_busy(pin_closer_t *c);

/* Bytes, video units and (frames != NULL) frame counts the closed files had beyond what
 * submit() was told, since the last call (then zeroed). */
void pin_closer_take(pin_closer_t *c, int64_t *bytes, int64_t *units, pin_closer_frames_t *frames);

/* Files whose first video unit came out of the writer queue while closing (submitted with units
 * 0, closed with some), since the last call (then zeroed): the caller counts a file that had
 * units when it handed it over itself. Like pin_closer_take(), already counted when the done
 * callback of a file runs. */
int64_t pin_closer_take_files(pin_closer_t *c);

/* Disk space the files not yet closed still need. */
/* Files whose close failed (the sink's close(), or a write error while draining) and that
 * pin_closer_take_failure() has not yet taken. */
unsigned pin_closer_failures(pin_closer_t *c);

/* Returns that count and clears it; *status and path (cap bytes) get the first failed file's
 * status and name. */
unsigned pin_closer_take_failure(pin_closer_t *c, pin_status_t *status, char *path, size_t cap);

/* The path of the last file closed without an error and with video in it since the last call, "" for
 * none; cleared. path may be NULL. */
void pin_closer_take_saved(pin_closer_t *c, char *path, size_t cap);

uint64_t pin_closer_pending_bytes(pin_closer_t *c);

/* Closes what is still queued and ends the thread. */
void pin_closer_destroy(pin_closer_t *c);

#ifdef __cplusplus
}
#endif

#endif
