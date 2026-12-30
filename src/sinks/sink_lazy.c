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
 * marvin_sink_lazy(): wraps a file sink so that the file is created when the
 * first video unit arrives, not when the sink is opened. A capture that
 * receives no video at all (a blank tape, a deck that never plays) then leaves
 * nothing behind, and an existing file that --overwrite would replace is not
 * touched until there is something to replace it with.
 *
 * open() only remembers the path and parameters (and checks that the
 * directory exists, so the commonest failure still shows when the capture
 * starts). The first write_video()/write_unit() opens the real sink; an open
 * error is returned from that write, so the writer fails and the capture ends
 * with a write error. Audio that arrives before the first video is dropped (an
 * audio-only file is not worth keeping, and the video starts at its own
 * beginning). A unit the real sink rejects at its first write (an
 * open error) is not counted.
 *
 * get_status() reports units_written as the number of video units the real
 * sink accepted, which unlike its own counter is exact at any time (sink_ffv1
 * counts in an encoder thread).
 *
 * Taken names (numbered output, marvin_sink_lazy_set_renumber()): in Android's
 * shared storage (Movies/) an app lists only its own files, and after a
 * reinstall it no longer owns the ones it wrote before. marvin_next_file_number()
 * cannot see those, so it may pick a number whose file exists; creating it then
 * fails (EEXIST from the media provider, or EACCES / EPERM) and the capture
 * would end with a write error at its first frame. So before the real sink
 * creates a numbered file, the name is claimed with an exclusive create (and
 * the empty file removed again at once, so the real sink creates it as
 * before); a name that is taken moves the file to the next number, up to
 * MARVIN_SINK_LAZY_MAX_SKIP times. The engine picks the new name and number up
 * with marvin_sink_lazy_renumbered(). When the name is free nothing changes.
 * Numbered output never overwrites, so an existing file of the same name
 * (which marvin_next_file_number() avoids anyway) counts as taken too. POSIX
 * only: Windows has no such storage.
 */

#include "marvin_sink.h"
#include "../core/marvin_log.h"
#include "../core/marvin_fs.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

typedef struct {
    marvin_sink_t *inner;
    char path[MARVIN_PATH_MAX];  /* written by the writer thread when renumbered: under mtx */
    marvin_sink_params_t params;
    int have_open;              /* open() was called */
    /* set by the writer thread, read by get_status() from others: written under mtx */
    int opened;                 /* the real sink was opened (the file exists) */
    marvin_status_t open_error;
    uint64_t units;             /* video units the real sink took */
    int created_by_open;        /* a failed open() of the real sink left a file that did not exist before */
    /* numbered output: candidates for a taken name (marvin_sink_lazy_set_renumber) */
    marvin_sink_name_fn next;
    void *next_ctx;
    void (*next_free)(void *ctx);
    unsigned skipped;           /* names skipped (under mtx) */
    pthread_mutex_t mtx;
} lazy_priv_t;

static marvin_status_t lazy_open(marvin_sink_t *s, const char *path, const marvin_sink_params_t *params)
{
    lazy_priv_t *p = s->priv;
    if (strlen(path) >= sizeof(p->path))
        return MARVIN_ERR_ARG;
    /* the directory has to be there: report that now, not at the first frame */
    char dir[MARVIN_PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", path);
    char *sep = NULL;
    for (char *c = dir; *c; c++)
        if (*c == '/' || *c == '\\')
            sep = c;
    if (sep && sep > dir && sep[-1] != ':') {
        *sep = 0;
        if (!marvin_fs_is_dir(dir))
            return MARVIN_ERR_IO;
    }
    memcpy(p->path, path, strlen(path) + 1);
    p->params = *params;
    p->have_open = 1;
    return MARVIN_OK;
}

#if !defined(_WIN32)
/* 1 if path cannot become this capture's new file (see "Taken names" above); *err = why. A
 * free name is created and removed again, so the real sink creates it exactly as before. */
static int name_taken(const char *path, int *err)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd >= 0) {
        close(fd);
        unlink(path);
        return 0;
    }
    *err = errno;
    return errno == EEXIST || errno == EACCES || errno == EPERM;
}
#endif

/* Moves a numbered file whose name is taken to the next free number. Any other failure
 * (no directory, read-only volume) is left to the real sink's open, as before. */
static void lazy_renumber(lazy_priv_t *p)
{
#if !defined(_WIN32)
    char cand[MARVIN_PATH_MAX];
    snprintf(cand, sizeof(cand), "%s", p->path);
    int first_err = 0, err = 0;
    unsigned k = 0;
    while (name_taken(cand, &err)) {
        if (k == 0)
            first_err = err;
        if (++k > MARVIN_SINK_LAZY_MAX_SKIP || p->next(p->next_ctx, k, cand, sizeof(cand)) != 0) {
            marvin_logf(MARVIN_LOG_WARN, "sink_lazy: %s cannot be created (%s) and no free number "
                        "follows it\n", p->path, strerror(first_err));
            return;
        }
    }
    if (k == 0)
        return;
    marvin_logf(MARVIN_LOG_INFO, "sink_lazy: %s cannot be created (%s; in Android's shared storage "
                "usually a file left by an earlier installation, which this app cannot see): "
                "writing %s instead\n", p->path, strerror(first_err), cand);
    pthread_mutex_lock(&p->mtx);
    snprintf(p->path, sizeof(p->path), "%s", cand);
    p->skipped = k;
    pthread_mutex_unlock(&p->mtx);
#else
    (void)p;
#endif
}

/* Units the real sink has dropped as damaged so far. A sink counts them inside the write call
 * that drops them and still returns MARVIN_OK, so a unit is "taken" only if this did not grow. */
static uint64_t inner_damaged(lazy_priv_t *p)
{
    marvin_sink_status_t st;
    memset(&st, 0, sizeof(st));
    if (p->inner->get_status)
        p->inner->get_status(p->inner, &st);
    return st.units_damaged;
}

static marvin_status_t lazy_ensure_open(lazy_priv_t *p)
{
    if (p->opened)
        return MARVIN_OK;
    if (p->open_error != MARVIN_OK)
        return p->open_error;
    if (!p->have_open)
        return MARVIN_ERR_STATE;
    if (p->next)
        lazy_renumber(p);
    /* A name that existed before may be an old file the open did not touch (read-only, or
     * refused): only a file that appears during a failed open is ours to remove. */
    int existed = marvin_fs_exists(p->path);
    marvin_status_t st = p->inner->open(p->inner, p->path, &p->params);
    if (st != MARVIN_OK) {
        pthread_mutex_lock(&p->mtx);
        p->open_error = st;
        pthread_mutex_unlock(&p->mtx);
        /* the open can fail after it created the file (header, encoder or thread start) */
        p->created_by_open = !existed && marvin_fs_exists(p->path);
        return st;
    }
    pthread_mutex_lock(&p->mtx);
    p->opened = 1;
    pthread_mutex_unlock(&p->mtx);
    return MARVIN_OK;
}

static marvin_status_t lazy_write_unit(marvin_sink_t *s, const uint8_t *data, size_t len)
{
    lazy_priv_t *p = s->priv;
    marvin_status_t st = lazy_ensure_open(p);
    if (st != MARVIN_OK)
        return st;
    uint64_t damaged = inner_damaged(p);
    st = p->inner->write_unit(p->inner, data, len);
    if (st == MARVIN_OK && inner_damaged(p) == damaged) {
        pthread_mutex_lock(&p->mtx);
        p->units++;
        pthread_mutex_unlock(&p->mtx);
    }
    return st;
}

static marvin_status_t lazy_write_video(marvin_sink_t *s, const uint8_t *yuyv, size_t len)
{
    lazy_priv_t *p = s->priv;
    marvin_status_t st = lazy_ensure_open(p);
    if (st != MARVIN_OK)
        return st;
    uint64_t damaged = inner_damaged(p);
    st = p->inner->write_video(p->inner, yuyv, len);
    if (st == MARVIN_OK && inner_damaged(p) == damaged) {
        pthread_mutex_lock(&p->mtx);
        p->units++;
        pthread_mutex_unlock(&p->mtx);
    }
    return st;
}

static marvin_status_t lazy_write_audio(marvin_sink_t *s, const int16_t *pcm, size_t frames)
{
    lazy_priv_t *p = s->priv;
    /* Before the first video: dropped. The file is created by its first video unit, so when
     * the audio packet of frame F is delivered ahead of video frame F, the file starts with the
     * audio of F+1: about one frame (40 ms) of audio is missing at the start. That is accepted;
     * holding audio back until the video arrives would need a queue for a loss this small. */
    if (!p->opened)
        return MARVIN_OK;
    return p->inner->write_audio(p->inner, pcm, frames);
}

static void lazy_get_status(marvin_sink_t *s, marvin_sink_status_t *out)
{
    lazy_priv_t *p = s->priv;
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&p->mtx);
    int opened = p->opened;
    uint64_t units = p->units;
    marvin_status_t open_error = p->open_error;
    pthread_mutex_unlock(&p->mtx);
    /* the inner sink's own get_status() is safe from any thread once it is open */
    if (opened && p->inner->get_status)
        p->inner->get_status(p->inner, out);
    out->units_written = units;
    if (open_error != MARVIN_OK)
        out->last_error = open_error;
}

static marvin_status_t lazy_close(marvin_sink_t *s)
{
    lazy_priv_t *p = s->priv;
    p->inner->final_status = p->opened ? s->final_status : NULL;
    marvin_status_t rc = p->inner->close(p->inner);
    if (s->final_status) {
        if (!p->opened)
            memset(s->final_status, 0, sizeof(*s->final_status));
        s->final_status->units_written = p->units;
    }
    if (!p->opened)
        rc = MARVIN_OK;     /* nothing on disk, the inner sink was only freed */
    if ((p->opened && p->units == 0) || p->created_by_open)
        marvin_fs_remove(p->path);  /* no video reached it (or its open failed half-way): an empty container */
    if (rc == MARVIN_OK && p->open_error != MARVIN_OK)
        rc = p->open_error;
    if (p->next_free)
        p->next_free(p->next_ctx);
    pthread_mutex_destroy(&p->mtx);
    free(p);
    free(s);
    return rc;
}

void marvin_sink_lazy_set_renumber(marvin_sink_t *s, marvin_sink_name_fn next, void *ctx,
                                   void (*ctx_free)(void *ctx))
{
    if (!s || s->open != lazy_open || !next) {
        if (ctx_free)
            ctx_free(ctx);
        return;
    }
    lazy_priv_t *p = s->priv;
    if (p->next_free)
        p->next_free(p->next_ctx);
    p->next = next;
    p->next_ctx = ctx;
    p->next_free = ctx_free;
}

unsigned marvin_sink_lazy_renumbered(marvin_sink_t *s, char *out, size_t cap)
{
    if (!s || s->open != lazy_open)
        return 0;
    lazy_priv_t *p = s->priv;
    pthread_mutex_lock(&p->mtx);
    unsigned k = p->skipped;
    if (k && out && cap)
        snprintf(out, cap, "%s", p->path);
    pthread_mutex_unlock(&p->mtx);
    return k;
}

marvin_sink_t *marvin_sink_lazy(marvin_sink_t *inner)
{
    if (!inner)
        return NULL;
    marvin_sink_t *s = calloc(1, sizeof(*s));
    lazy_priv_t *p = calloc(1, sizeof(*p));
    if (!s || !p) {
        free(s);
        free(p);
        inner->close(inner);
        return NULL;
    }
    p->inner = inner;
    pthread_mutex_init(&p->mtx, NULL);
    s->priv = p;
    s->open = lazy_open;
    s->write_unit = lazy_write_unit;
    s->write_video = lazy_write_video;
    s->write_audio = lazy_write_audio;
    s->close = lazy_close;
    s->get_status = lazy_get_status;
    s->supports_title = inner->supports_title;
    return s;
}
