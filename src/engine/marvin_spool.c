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

#define BATCH_BYTES ((size_t)4 << 20)   /* one read or write at most (28 DV frames) */
#define BATCH_BLOCKS 256
#define WRITE_GATHER_MS 1500            /* less than that waits so long for more */
#define READ_GATHER_MS 4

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
    size_t r_bytes;             /* in the read queue */
    int64_t w_since, r_since;   /* ms: the queue has had something since */
    int getting;                /* the owner waits for a block */
    uint8_t *buf;               /* the thread's: BATCH_BYTES, and the batch it is at */
    marvin_spool_block_t *batch[BATCH_BLOCKS];
    uint8_t *got[BATCH_BLOCKS];
    unsigned delay_ms;          /* tests: MARVIN_TEST_SPOOL_DELAY_MS, a slow drive */
};

static int64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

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
    if (!sp->w_head)
        sp->w_since = mono_ms();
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
    if (!sp->r_head)
        sp->r_since = mono_ms();
    sp->r_bytes += b->len;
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

/* One block, or none of a batch that could not be read as a whole. The lock is not held. */
static uint8_t *read_one(marvin_spool_t *sp, const marvin_spool_block_t *b)
{
    uint8_t *d = malloc(b->len ? b->len : 1);
    if (d && (!sp->f || SEEK64(sp->f, b->off) != 0 || fread(d, 1, b->len, sp->f) != b->len)) {
        free(d);
        d = NULL;
    }
    return d;
}

/* Takes the first blocks of a queue that follow each other in the file, BATCH_BYTES at most; they are busy then. */
static int batch_take(marvin_spool_t *sp, int reads, size_t *bytes)
{
    marvin_spool_block_t **head = reads ? &sp->r_head : &sp->w_head, **tail = reads ? &sp->r_tail : &sp->w_tail, *b;
    int n = 0;
    *bytes = 0;
    while (n < BATCH_BLOCKS && (b = *head) != NULL) {
        const int wanted = !b->dropped && (reads ? !b->data : b->dirty);
        if (wanted && n && (b->off != sp->batch[n - 1]->off + (int64_t)sp->batch[n - 1]->len || *bytes + b->len > BATCH_BYTES || !sp->buf))
            break;
        *head = reads ? b->next_r : b->next_w;
        if (!*head)
            *tail = NULL;
        if (reads) {
            b->queued_r = 0;
            sp->r_bytes -= b->len;
        } else {
            b->queued_w = 0;
        }
        if (!wanted) {
            reap(b);
            continue;
        }
        b->busy = 1;
        sp->batch[n++] = b;
        *bytes += b->len;
    }
    return n;
}

static void do_read(marvin_spool_t *sp)
{
    size_t bytes;
    const int n = batch_take(sp, 1, &bytes);
    if (!n)
        return;
    pthread_mutex_unlock(&sp->mu);
    test_delay(sp);
    const int whole = n > 1 && sp->f && SEEK64(sp->f, sp->batch[0]->off) == 0 && fread(sp->buf, 1, bytes, sp->f) == bytes;
    size_t at = 0;
    for (int i = 0; i < n; i++) {
        const marvin_spool_block_t *b = sp->batch[i];
        if (whole && (sp->got[i] = malloc(b->len ? b->len : 1)) != NULL)
            memcpy(sp->got[i], sp->buf + at, b->len);
        else if (!whole)
            sp->got[i] = read_one(sp, b);
        at += b->len;
    }
    pthread_mutex_lock(&sp->mu);
    for (int i = 0; i < n; i++) {
        marvin_spool_block_t *b = sp->batch[i];
        b->busy = 0;
        if (b->dropped || b->data) {        /* (set() gave it new contents meanwhile) */
            free(sp->got[i]);
        } else if (sp->got[i]) {
            b->data = sp->got[i];
            let_go(b);                      /* others were asked for since */
        } else {
            b->lost = 1;
        }
        reap(b);
    }
    pthread_cond_broadcast(&sp->done);
}

static void do_write(marvin_spool_t *sp)
{
    size_t bytes, at = 0;
    const int n = batch_take(sp, 0, &bytes);
    if (!n)
        return;
    for (int i = 0; i < n; i++) {
        sp->got[i] = sp->batch[i]->data;    /* the thread's while it is busy (set(), free()) */
        sp->batch[i]->dirty = 0;
    }
    pthread_mutex_unlock(&sp->mu);
    test_delay(sp);
    const uint8_t *from = sp->got[0];
    if (n > 1) {
        for (int i = 0; i < n; i++) {
            memcpy(sp->buf + at, sp->got[i], sp->batch[i]->len);
            at += sp->batch[i]->len;
        }
        from = sp->buf;
    }
    const int ok = sp->f && SEEK64(sp->f, sp->batch[0]->off) == 0 && fwrite(from, 1, bytes, sp->f) == bytes;
    pthread_mutex_lock(&sp->mu);
    if (!ok)
        sp->failed = 1;
    for (int i = 0; i < n; i++) {
        marvin_spool_block_t *b = sp->batch[i];
        b->busy = 0;
        if (b->data != sp->got[i]) {        /* set() or free() meanwhile: this copy is nobody's (a new one counts by itself) */
            free(sp->got[i]);
            sp->waiting -= b->len;
        } else if (ok) {
            sp->waiting -= b->len;
            let_go(b);
        } else {
            b->dirty = 1;                   /* stays in memory */
        }
        reap(b);
    }
}

/* Waits for work, ms at most (0: until there is some). */
static void nap(marvin_spool_t *sp, unsigned ms)
{
    if (!ms) {
        pthread_cond_wait(&sp->work, &sp->mu);
        return;
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    ts.tv_sec += ms / 1000 + ts.tv_nsec / 1000000000L;
    ts.tv_nsec %= 1000000000L;
    pthread_cond_timedwait(&sp->work, &sp->mu, &ts);
}

static void *spool_main(void *arg)
{
    marvin_spool_t *sp = arg;
    int opened = file_open(sp) == 0, wrote = 1;
    uint8_t *buf = malloc(BATCH_BYTES);     /* (without it: block by block) */
    pthread_mutex_lock(&sp->mu);
    sp->buf = buf;
    if (!opened)
        sp->failed = 1;
    while (!sp->quit) {
        const int64_t now = mono_ms();
        const int writes = sp->w_head && !sp->failed;
        /* A drive takes a few big pieces far better than many small ones, above all while the output goes to the same one:
         * what is to be written gathers in memory for a moment, and so does what is asked for one after the other. */
        const int64_t w_wait = writes && sp->waiting < BATCH_BYTES ? sp->w_since + WRITE_GATHER_MS - now : 0;
        const int64_t r_wait = sp->r_head && !sp->getting && sp->r_bytes < BATCH_BYTES / 4 ? sp->r_since + READ_GATHER_MS - now : 0;
        const int w_due = writes && w_wait <= 0, r_due = sp->r_head && r_wait <= 0;
        /* in turns: a long section going to the output is read for a minute and more, and what the tape brings meanwhile
         * has to be written all the same */
        if (r_due && (wrote || !w_due)) {
            do_read(sp);
            wrote = 0;
        } else if (w_due) {
            do_write(sp);
            wrote = 1;
            sp->w_since = mono_ms();
        } else {
            int64_t ms = writes ? w_wait : 0;
            if (sp->r_head && (!ms || r_wait < ms))
                ms = r_wait;
            nap(sp, (unsigned)ms);
        }
    }
    pthread_mutex_unlock(&sp->mu);
    if (sp->f) {
        fclose(sp->f);
        marvin_fs_remove(sp->path);
    }
    free(buf);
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
        sp->getting = 1;
        pthread_cond_signal(&sp->work);
        pthread_cond_wait(&sp->done, &sp->mu);
    }
    sp->getting = 0;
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
