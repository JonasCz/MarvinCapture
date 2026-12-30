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

#define _FILE_OFFSET_BITS 64
#include "marvin_spool.h"

#include "../core/marvin_fs.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#define SEEK64(f, o) _fseeki64((f), (o), SEEK_SET)
#else
#include <unistd.h>
#define SEEK64(f, o) fseeko((f), (off_t)(o), SEEK_SET)
#endif

struct marvin_spool_block {
    marvin_spool_t *sp;
    uint8_t *data;              /* NULL: only in the file */
    size_t len;
    int64_t off;
    int dirty;                  /* data is not in the file yet */
    int lost;                   /* could not be read back */
    int busy;                   /* the thread reads or writes it */
    int dropped;                /* freed meanwhile: the thread frees it */
    int queued_w, queued_r;
    int kept;                   /* in the keep list */
    marvin_spool_block_t *next_w, *next_r, *keep_prev, *keep_next;
};

struct marvin_spool {
    pthread_mutex_t mu;
    pthread_cond_t work, done;
    pthread_t th;
    int quit, failed;
    char dir[1024];
    FILE *f;                    /* the thread's */
    char path[1200];            /* ... */
    int64_t end;
    size_t blocks;              /* that have a place in the file */
    size_t waiting;
    marvin_spool_block_t *w_head, *w_tail, *r_head, *r_tail;
    marvin_spool_block_t *keep_old, *keep_new;
    size_t kept, keep_max;
    unsigned delay_ms;          /* tests: MARVIN_TEST_SPOOL_DELAY_MS, a slow drive */
};

/* ---- under the lock ---------------------------------------------------- */

static void keep_remove(marvin_spool_t *sp, marvin_spool_block_t *b)
{
    if (!b->kept)
        return;
    *(b->keep_prev ? &b->keep_prev->keep_next : &sp->keep_old) = b->keep_next;
    *(b->keep_next ? &b->keep_next->keep_prev : &sp->keep_new) = b->keep_prev;
    b->keep_prev = b->keep_next = NULL;
    b->kept = 0;
    sp->kept -= b->len;
}

/* Out of memory with it, when the file has it and nobody asked for it. */
static void let_go(marvin_spool_block_t *b)
{
    if (b->data && !b->dirty && !b->kept && !b->busy) {
        free(b->data);
        b->data = NULL;
    }
}

static void keep_add(marvin_spool_t *sp, marvin_spool_block_t *b)
{
    keep_remove(sp, b);
    b->keep_prev = sp->keep_new;
    *(sp->keep_new ? &sp->keep_new->keep_next : &sp->keep_old) = b;
    sp->keep_new = b;
    b->kept = 1;
    sp->kept += b->len;
    while (sp->kept > sp->keep_max && sp->keep_old != b) {
        marvin_spool_block_t *o = sp->keep_old;
        keep_remove(sp, o);
        let_go(o);
    }
}

static void queue_write(marvin_spool_t *sp, marvin_spool_block_t *b)
{
    if (!b->dirty) {
        b->dirty = 1;
        sp->waiting += b->len;
    }
    if (b->queued_w)
        return;
    b->queued_w = 1;
    b->next_w = NULL;
    *(sp->w_tail ? &sp->w_tail->next_w : &sp->w_head) = b;
    sp->w_tail = b;
    pthread_cond_signal(&sp->work);
}

static void queue_read(marvin_spool_t *sp, marvin_spool_block_t *b)
{
    if (b->data || b->lost || b->queued_r || b->busy)
        return;
    b->queued_r = 1;
    b->next_r = NULL;
    *(sp->r_tail ? &sp->r_tail->next_r : &sp->r_head) = b;
    sp->r_tail = b;
    pthread_cond_signal(&sp->work);
}

/* A dropped block that no queue and no read or write holds any more. */
static void reap(marvin_spool_block_t *b)
{
    if (b->dropped && !b->queued_w && !b->queued_r && !b->busy)
        free(b);
}

/* ---- the thread -------------------------------------------------------- */

static void test_delay(const marvin_spool_t *sp)
{
    if (sp->delay_ms) {
        struct timespec ts = { .tv_sec = sp->delay_ms / 1000, .tv_nsec = (long)(sp->delay_ms % 1000) * 1000000L };
        nanosleep(&ts, NULL);
    }
}

static int file_open(marvin_spool_t *sp)
{
    static unsigned seq;        /* __atomic */
    const char *dir = sp->dir[0] ? sp->dir : ".";
    size_t dl = strlen(dir);
    int sep = dir[dl - 1] == '/' || dir[dl - 1] == '\\';
#ifdef _WIN32
    const unsigned long pid = (unsigned long)GetCurrentProcessId();
#else
    const unsigned long pid = (unsigned long)getpid();
#endif
    /* a name of this process's own, and never a file that is there: another process may hold one in the same folder */
    do
        snprintf(sp->path, sizeof(sp->path), "%s%s.marvin-retry-%lu-%u.tmp", dir, sep ? "" : "/", pid,
                 __atomic_add_fetch(&seq, 1u, __ATOMIC_RELAXED));
    while (marvin_fs_exists(sp->path));
    sp->f = marvin_fs_fopen(sp->path, "w+b");
    return sp->f ? 0 : -1;
}

static void do_read(marvin_spool_t *sp, marvin_spool_block_t *b)
{
    b->busy = 1;
    pthread_mutex_unlock(&sp->mu);
    test_delay(sp);
    uint8_t *d = malloc(b->len ? b->len : 1);
    if (d && (!sp->f || SEEK64(sp->f, b->off) != 0 || fread(d, 1, b->len, sp->f) != b->len)) {
        free(d);
        d = NULL;
    }
    pthread_mutex_lock(&sp->mu);
    b->busy = 0;
    if (b->dropped || b->data) {        /* (set() gave it new contents meanwhile) */
        free(d);
    } else if (d) {
        b->data = d;
        let_go(b);                      /* others were asked for since */
    } else {
        b->lost = 1;
    }
    pthread_cond_broadcast(&sp->done);
}

static void do_write(marvin_spool_t *sp, marvin_spool_block_t *b)
{
    uint8_t *d = b->data;
    b->busy = 1;
    b->dirty = 0;
    pthread_mutex_unlock(&sp->mu);
    test_delay(sp);
    int ok = sp->f && SEEK64(sp->f, b->off) == 0 && fwrite(d, 1, b->len, sp->f) == b->len;
    pthread_mutex_lock(&sp->mu);
    b->busy = 0;
    if (!ok)
        sp->failed = 1;
    if (b->data != d) {                 /* set() or free() meanwhile: this copy is nobody's (a new one counts by itself) */
        free(d);
        sp->waiting -= b->len;
    } else if (ok) {
        sp->waiting -= b->len;
        let_go(b);
    } else {
        b->dirty = 1;                   /* stays in memory */
    }
}

static void *spool_main(void *arg)
{
    marvin_spool_t *sp = arg;
    int opened = file_open(sp) == 0;
    pthread_mutex_lock(&sp->mu);
    if (!opened)
        sp->failed = 1;
    for (;;) {
        marvin_spool_block_t *b;
        if (sp->quit)
            break;
        if ((b = sp->r_head) != NULL) {         /* reads first: somebody needs them soon */
            sp->r_head = b->next_r;
            if (!sp->r_head) sp->r_tail = NULL;
            b->queued_r = 0;
            if (!b->dropped && !b->data)
                do_read(sp, b);
            reap(b);
        } else if (!sp->failed && (b = sp->w_head) != NULL) {
            sp->w_head = b->next_w;
            if (!sp->w_head) sp->w_tail = NULL;
            b->queued_w = 0;
            if (!b->dropped)
                do_write(sp, b);
            reap(b);
        } else {
            pthread_cond_wait(&sp->work, &sp->mu);
        }
    }
    pthread_mutex_unlock(&sp->mu);
    if (sp->f) {
        fclose(sp->f);
        marvin_fs_remove(sp->path);
    }
    return NULL;
}

/* ---- the owner --------------------------------------------------------- */

marvin_spool_t *marvin_spool_open(const char *dir, size_t keep_bytes)
{
    marvin_spool_t *sp = calloc(1, sizeof(*sp));
    if (!sp)
        return NULL;
    snprintf(sp->dir, sizeof(sp->dir), "%s", dir ? dir : "");
    sp->keep_max = keep_bytes;
    const char *v = getenv("MARVIN_TEST_SPOOL_DELAY_MS");
    sp->delay_ms = v ? (unsigned)atoi(v) : 0;
    pthread_mutex_init(&sp->mu, NULL);
    pthread_cond_init(&sp->work, NULL);
    pthread_cond_init(&sp->done, NULL);
    if (pthread_create(&sp->th, NULL, spool_main, sp) != 0) {
        pthread_cond_destroy(&sp->done);
        pthread_cond_destroy(&sp->work);
        pthread_mutex_destroy(&sp->mu);
        free(sp);
        return NULL;
    }
    return sp;
}

void marvin_spool_close(marvin_spool_t *sp)
{
    if (!sp)
        return;
    pthread_mutex_lock(&sp->mu);
    sp->quit = 1;
    pthread_cond_signal(&sp->work);
    pthread_mutex_unlock(&sp->mu);
    pthread_join(sp->th, NULL);
    /* dropped blocks still in a queue */
    for (marvin_spool_block_t *b = sp->r_head, *n; b; b = n) {
        n = b->next_r;
        b->queued_r = 0;
        reap(b);
    }
    for (marvin_spool_block_t *b = sp->w_head, *n; b; b = n) {
        n = b->next_w;
        b->queued_w = 0;
        reap(b);
    }
    pthread_cond_destroy(&sp->done);
    pthread_cond_destroy(&sp->work);
    pthread_mutex_destroy(&sp->mu);
    free(sp);
}

marvin_spool_block_t *marvin_spool_put(marvin_spool_t *sp, uint8_t *data, size_t len)
{
    marvin_spool_block_t *b = calloc(1, sizeof(*b));
    if (!b)
        return NULL;
    b->sp = sp;
    b->data = data;
    b->len = len;
    pthread_mutex_lock(&sp->mu);
    b->off = sp->end;
    sp->end += (int64_t)len;
    sp->blocks++;
    queue_write(sp, b);
    pthread_mutex_unlock(&sp->mu);
    return b;
}

void marvin_spool_free(marvin_spool_block_t *b)
{
    if (!b)
        return;
    marvin_spool_t *sp = b->sp;
    pthread_mutex_lock(&sp->mu);
    keep_remove(sp, b);
    if (b->dirty) {
        b->dirty = 0;
        sp->waiting -= b->len;
    }
    /* what is being written is the thread's to free (do_write(): b->data is another then) */
    if (!b->busy || b->queued_w)
        free(b->data);
    b->data = NULL;
    b->dropped = 1;
    if (--sp->blocks == 0)
        sp->end = 0;            /* the thread does one thing after the other: nothing old is written over what comes */
    reap(b);
    pthread_mutex_unlock(&sp->mu);
}

void marvin_spool_want(marvin_spool_t *sp, marvin_spool_block_t *b)
{
    pthread_mutex_lock(&sp->mu);
    keep_add(sp, b);
    queue_read(sp, b);
    pthread_mutex_unlock(&sp->mu);
}

int marvin_spool_ready(marvin_spool_t *sp, marvin_spool_block_t *b)
{
    pthread_mutex_lock(&sp->mu);
    int r = b->data || b->lost;
    pthread_mutex_unlock(&sp->mu);
    return r;
}

int marvin_spool_get(marvin_spool_t *sp, marvin_spool_block_t *b, uint8_t *out)
{
    pthread_mutex_lock(&sp->mu);
    while (!b->data && !b->lost) {
        keep_add(sp, b);
        queue_read(sp, b);
        pthread_cond_wait(&sp->done, &sp->mu);
    }
    int ok = b->data != NULL;
    if (ok)
        memcpy(out, b->data, b->len);
    pthread_mutex_unlock(&sp->mu);
    return ok ? 0 : -1;
}

int marvin_spool_set(marvin_spool_t *sp, marvin_spool_block_t *b, const uint8_t *src)
{
    uint8_t *d = malloc(b->len ? b->len : 1);
    if (!d)
        return -1;
    memcpy(d, src, b->len);
    pthread_mutex_lock(&sp->mu);
    if (!b->busy || b->queued_w)
        free(b->data);          /* (else it is being written: do_write() frees it) */
    b->data = d;
    b->lost = 0;
    queue_write(sp, b);
    pthread_mutex_unlock(&sp->mu);
    return 0;
}

int marvin_spool_failed(marvin_spool_t *sp)
{
    pthread_mutex_lock(&sp->mu);
    int r = sp->failed;
    pthread_mutex_unlock(&sp->mu);
    return r;
}

size_t marvin_spool_waiting(marvin_spool_t *sp)
{
    pthread_mutex_lock(&sp->mu);
    size_t r = sp->waiting;
    pthread_mutex_unlock(&sp->mu);
    return r;
}

uint64_t marvin_spool_bytes(marvin_spool_t *sp)
{
    pthread_mutex_lock(&sp->mu);
    uint64_t r = (uint64_t)sp->end;
    pthread_mutex_unlock(&sp->mu);
    return r;
}
