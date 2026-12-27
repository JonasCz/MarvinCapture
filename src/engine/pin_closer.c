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

#include "pin_closer.h"
#include "pin_stop.h"
#include "pin_thread_boost.h"
#include "../core/pin_log.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct job {
    struct job *next;
    pin_writer_t *writer;
    pin_sink_t *sink;
    char *path;
    int announced;
    uint64_t bytes, units, reserve;
    pin_closer_frames_t frames;   /* counted by the caller at hand-over */
} job_t;

struct pin_closer {
    pthread_mutex_t lock;
    pthread_cond_t wake, idle;
    pthread_t thread;
    job_t *head, *tail;
    int busy;                 /* a job is being closed (it is off the list) */
    int stop;
    uint64_t pending;         /* reserve of the queued jobs and the one being closed */
    int64_t more_bytes, more_units;
    int64_t more_files;       /* closed files that got their first video unit while closing */
    pin_closer_frames_t more_frames;
    pin_closer_done_fn done;
    void *user;
    unsigned closes;          /* files closed so far (the test seam) */
    unsigned failed;          /* files whose close failed since pin_closer_take_failure() */
    pin_status_t fail_status; /* the first of them */
    char fail_path[PIN_PATH_MAX];
    char saved_path[PIN_PATH_MAX];   /* the last file closed well with video in it */
};

/* Stops the writer, counts, closes. Returns the close status. final_path: the name the file
 * ended up with, which is not the submitted one if the lazy sink had to skip a taken number
 * only after the session handed the file over (sink_lazy.c, "Taken names"). */
static pin_status_t close_job(const job_t *j, int64_t *bytes, int64_t *units, uint64_t *final_units,
                              pin_closer_frames_t *frames, char *final_path, size_t final_cap)
{
    int wfail = j->writer ? pin_writer_stop(j->writer) != 0 : 0;
    if (pin_sink_lazy_renumbered(j->sink, final_path, final_cap) == 0)
        snprintf(final_path, final_cap, "%s", j->path);
    pin_sink_status_t sst;
    memset(&sst, 0, sizeof(sst));
    if (j->sink->get_status) {
        j->sink->get_status(j->sink, &sst);
        *bytes = (int64_t)sst.bytes_written - (int64_t)j->bytes;
        *units = (int64_t)sst.units_written - (int64_t)j->units;
        *final_units = sst.units_written;
    } else {
        *bytes = *units = 0;
        *final_units = j->units;
    }
    /* what a sink that counts its frames still wrote while closing (sink_hdvmux) */
    pin_sink_status_t fst;
    memset(&fst, 0, sizeof(fst));
    j->sink->final_status = &fst;
    pin_status_t st = j->sink->close(j->sink);
    if (fst.bytes_written > sst.bytes_written)
        *bytes = (int64_t)fst.bytes_written - (int64_t)j->bytes;
    frames->frames = (int64_t)fst.frames_out - j->frames.frames;
    frames->error = (int64_t)fst.frames_error - j->frames.error;
    frames->error_video = (int64_t)fst.frames_error_video - j->frames.error_video;
    frames->error_audio = (int64_t)fst.frames_error_audio - j->frames.error_audio;
    frames->repeated = (int64_t)fst.frames_repeated - j->frames.repeated;
    /* A sink that ended the capture on purpose because something the file must have is missing
     * (no audio, ...) still finishes the frames it took: that file is complete, and the stop
     * text already says why the capture ended. We prefer to fail fast, so this is no write
     * error. */
    int reason = fst.fail_reason ? fst.fail_reason : sst.fail_reason;
    if ((reason == PIN_SINK_FAIL_NO_AUDIO || reason == PIN_SINK_FAIL_AUDIO_LATE ||
         reason == PIN_SINK_FAIL_AUDIO_ENCODER) &&
        (st == PIN_OK || st == PIN_ERR_CODEC))
        return PIN_OK;
    return st == PIN_OK && wfail ? PIN_ERR_IO : st;
}

/* Test seam: PIN_TEST_CLOSE_FAIL=<n> makes the n-th file closed fail with an I/O error. */
static pin_status_t close_seam(pin_closer_t *c, pin_status_t st)
{
    const char *v = getenv("PIN_TEST_CLOSE_FAIL");
    unsigned n = v && v[0] ? (unsigned)strtoul(v, NULL, 10) : 0;
    pthread_mutex_lock(&c->lock);
    unsigned k = ++c->closes;
    pthread_mutex_unlock(&c->lock);
    return n && k == n ? PIN_ERR_IO : st;
}

/* Adds one closed file's counts to what pin_closer_take() hands out. Before report(): whoever
 * reacts to PIN_EVT_FILE_CLOSED and asks for the status sees the file in the totals. */
static void add_counts(pin_closer_t *c, const job_t *j, int64_t bytes, int64_t units,
                       uint64_t final_units, const pin_closer_frames_t *fr)
{
    pthread_mutex_lock(&c->lock);
    c->more_bytes += bytes;
    c->more_units += units;
    if (final_units > 0 && j->units == 0)
        c->more_files++;      /* its first unit came out of the queue: the caller did not count it */
    c->more_frames.frames += fr->frames;
    c->more_frames.error += fr->error;
    c->more_frames.error_video += fr->error_video;
    c->more_frames.error_audio += fr->error_audio;
    c->more_frames.repeated += fr->repeated;
    pthread_mutex_unlock(&c->lock);
}

static void report(pin_closer_t *c, const job_t *j, pin_status_t st, uint64_t units, const char *path)
{
    if (st != PIN_OK) {
        pin_logf(PIN_LOG_WARN, "closer: %s: %s\n", path, pin_strerror(st));
        pthread_mutex_lock(&c->lock);
        if (c->failed++ == 0) {
            c->fail_status = st;
            snprintf(c->fail_path, sizeof(c->fail_path), "%s", path ? path : "");
        }
        pthread_mutex_unlock(&c->lock);
    } else if (units > 0) {
        pthread_mutex_lock(&c->lock);
        snprintf(c->saved_path, sizeof(c->saved_path), "%s", path ? path : "");
        pthread_mutex_unlock(&c->lock);
    }
    pin_closer_done_t d = { .status = st, .units = units, .announced = j->announced, .path = path };
    if (c->done)
        c->done(c->user, &d);
}

static void *closer_thread(void *arg)
{
    pin_closer_t *c = arg;
    pthread_mutex_lock(&c->lock);
    for (;;) {
        while (!c->head && !c->stop)
            pthread_cond_wait(&c->wake, &c->lock);
        job_t *j = c->head;
        if (!j)
            break;                      /* stopped and nothing left */
        c->head = j->next;
        if (!c->head)
            c->tail = NULL;
        c->busy = 1;
        pthread_mutex_unlock(&c->lock);

        int64_t bytes, units;
        uint64_t final_units;
        pin_closer_frames_t fr;
        char final_path[PIN_PATH_MAX];
        pin_status_t st = close_job(j, &bytes, &units, &final_units, &fr, final_path, sizeof(final_path));
        st = close_seam(c, st);
        add_counts(c, j, bytes, units, final_units, &fr);
        report(c, j, st, final_units, final_path);

        pthread_mutex_lock(&c->lock);
        c->pending -= j->reserve;
        c->busy = 0;
        free(j->path);
        free(j);
        if (!c->head)
            pthread_cond_broadcast(&c->idle);
    }
    pthread_mutex_unlock(&c->lock);
    return NULL;
}

pin_closer_t *pin_closer_create(pin_closer_done_fn done, void *user)
{
    pin_closer_t *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->done = done;
    c->user = user;
    pthread_mutex_init(&c->lock, NULL);
    pthread_cond_init(&c->wake, NULL);
    pthread_cond_init(&c->idle, NULL);
    if (pin_thread_create_normal(&c->thread, closer_thread, c) != 0) {
        pthread_mutex_destroy(&c->lock);
        pthread_cond_destroy(&c->wake);
        pthread_cond_destroy(&c->idle);
        free(c);
        return NULL;
    }
    return c;
}

void pin_closer_submit(pin_closer_t *c, pin_writer_t *writer, pin_sink_t *sink, const char *path,
                       int announced, uint64_t bytes, uint64_t units, uint64_t reserve,
                       const pin_closer_frames_t *frames)
{
    pin_closer_frames_t counted = { 0 };
    if (frames)
        counted = *frames;
    job_t *j = calloc(1, sizeof(*j));
    char *p = strdup(path ? path : "");
    if (!c || !j || !p) {
        free(j);
        free(p);
        job_t now = { .writer = writer, .sink = sink, .path = (char *)(path ? path : ""),
                      .announced = announced, .bytes = bytes, .units = units, .frames = counted };
        int64_t b, u;
        uint64_t final_units;
        pin_closer_frames_t fr;
        char final_path[PIN_PATH_MAX];
        pin_status_t st = close_job(&now, &b, &u, &final_units, &fr, final_path, sizeof(final_path));
        if (c) {
            st = close_seam(c, st);
            add_counts(c, &now, b, u, final_units, &fr);
            report(c, &now, st, final_units, final_path);
        }
        return;
    }
    *j = (job_t){ .writer = writer, .sink = sink, .path = p, .announced = announced,
                  .bytes = bytes, .units = units, .reserve = reserve, .frames = counted };
    pthread_mutex_lock(&c->lock);
    if (c->tail)
        c->tail->next = j;
    else
        c->head = j;
    c->tail = j;
    c->pending += reserve;
    pthread_cond_signal(&c->wake);
    pthread_mutex_unlock(&c->lock);
}

void pin_closer_wait(pin_closer_t *c)
{
    if (!c)
        return;
    pthread_mutex_lock(&c->lock);
    while (c->head || c->busy)
        pthread_cond_wait(&c->idle, &c->lock);
    pthread_mutex_unlock(&c->lock);
}

int pin_closer_busy(pin_closer_t *c)
{
    if (!c)
        return 0;
    pthread_mutex_lock(&c->lock);
    int busy = c->head || c->busy;
    pthread_mutex_unlock(&c->lock);
    return busy;
}

void pin_closer_take(pin_closer_t *c, int64_t *bytes, int64_t *units, pin_closer_frames_t *frames)
{
    *bytes = *units = 0;
    if (frames)
        memset(frames, 0, sizeof(*frames));
    if (!c)
        return;
    pthread_mutex_lock(&c->lock);
    *bytes = c->more_bytes;
    *units = c->more_units;
    if (frames)
        *frames = c->more_frames;
    memset(&c->more_frames, 0, sizeof(c->more_frames));
    c->more_bytes = c->more_units = 0;
    pthread_mutex_unlock(&c->lock);
}

int64_t pin_closer_take_files(pin_closer_t *c)
{
    if (!c)
        return 0;
    pthread_mutex_lock(&c->lock);
    int64_t n = c->more_files;
    c->more_files = 0;
    pthread_mutex_unlock(&c->lock);
    return n;
}

unsigned pin_closer_failures(pin_closer_t *c)
{
    if (!c)
        return 0;
    pthread_mutex_lock(&c->lock);
    unsigned n = c->failed;
    pthread_mutex_unlock(&c->lock);
    return n;
}

unsigned pin_closer_take_failure(pin_closer_t *c, pin_status_t *status, char *path, size_t cap)
{
    if (!c)
        return 0;
    pthread_mutex_lock(&c->lock);
    unsigned n = c->failed;
    if (n) {
        if (status)
            *status = c->fail_status;
        if (path && cap)
            snprintf(path, cap, "%s", c->fail_path);
    }
    c->failed = 0;
    pthread_mutex_unlock(&c->lock);
    return n;
}

void pin_closer_take_saved(pin_closer_t *c, char *path, size_t cap)
{
    if (path && cap)
        path[0] = 0;
    if (!c)
        return;
    pthread_mutex_lock(&c->lock);
    if (path && cap)
        snprintf(path, cap, "%s", c->saved_path);
    c->saved_path[0] = 0;
    pthread_mutex_unlock(&c->lock);
}

uint64_t pin_closer_pending_bytes(pin_closer_t *c)
{
    if (!c)
        return 0;
    pthread_mutex_lock(&c->lock);
    uint64_t n = c->pending;
    pthread_mutex_unlock(&c->lock);
    return n;
}

void pin_closer_destroy(pin_closer_t *c)
{
    if (!c)
        return;
    pthread_mutex_lock(&c->lock);
    c->stop = 1;
    pthread_cond_signal(&c->wake);
    pthread_mutex_unlock(&c->lock);
    pthread_join(c->thread, NULL);
    pthread_mutex_destroy(&c->lock);
    pthread_cond_destroy(&c->wake);
    pthread_cond_destroy(&c->idle);
    free(c);
}
