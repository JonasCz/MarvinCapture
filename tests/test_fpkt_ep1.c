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

/* EP 0x81 with two users: the read loop (marvin_hw_fpkt.c) with audio packets on it, and EP1 commands
 * (marvin_hw_fx2fw.c) from another thread and from the loop's own tick, against a unit made of a fake libusb:
 * the functions below stand in for the library's (async and synchronous transfers, event handling on any
 * thread, cancellation), behind them a firmware that answers ECHO / AUDIO and sends video and audio. No
 * reply may be lost or late at the loop's start, stop, failure, unplug or with a transfer that never comes
 * back. */

#include "fx2fw_proto.h"
#include "marvin_log.h"
#include "marvin_hw_ep1.h"
#include "marvin_hw_fpkt.h"
#include "marvin_hw_fx2fw.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void nap_us(long us)
{
    struct timespec ts = { 0, us * 1000 };
    nanosleep(&ts, NULL);
}

/* ------------------------------------------------------------------ the unit */

#define MAXT 2048
typedef struct {
    struct libusb_transfer *q[MAXT];   /* submitted on the endpoint, oldest first */
    unsigned n;
} epq_t;

static pthread_mutex_t U = PTHREAD_MUTEX_INITIALIZER;
static struct {
    epq_t ep[3];                       /* 0x82, 0x86, 0x81 */
    struct libusb_transfer *done[3 * MAXT + 8];    /* completed, their callback not called yet */
    unsigned ndone;
    int gone;                          /* unplugged */
    int fail81;                        /* the next completion on 0x81 is an error */
    int lose_cancel;                   /* this many reads on 0x81 get no packet any more, and do not complete
                                        * when cancelled either ... */
    struct libusb_transfer *lost[8];   /* ... these, until they are put back (revive) */
    unsigned nlost;
    int stream, audio;                 /* sending */
    double t0;
    uint64_t vsent, asent;
    uint8_t reply[64][64];
    int rlen[64];
    unsigned rr, rn;
    unsigned sync81;                   /* synchronous reads that took a packet */
} D;

static int epi(unsigned char a) { return a == 0x82 ? 0 : a == 0x86 ? 1 : 2; }

static void complete(int e, unsigned i, int status, int len)
{
    struct libusb_transfer *t = D.ep[e].q[i];
    memmove(D.ep[e].q + i, D.ep[e].q + i + 1, (D.ep[e].n - i - 1) * sizeof(t));
    D.ep[e].n--;
    t->status = status;
    t->actual_length = len;
    D.done[D.ndone++] = t;
}

/* what has happened by now (U held) */
static void unit_run(void)
{
    if (D.gone) {
        for (int e = 0; e < 3; e++)
            while (D.ep[e].n)
                complete(e, 0, LIBUSB_TRANSFER_NO_DEVICE, 0);
        return;
    }
    if (D.fail81 && D.ep[2].n) {
        D.fail81 = 0;
        complete(2, 0, LIBUSB_TRANSFER_STALL, 0);
    }
    /* replies first, as the firmware does. The reads to be lost stay queued, whatever the commands use up
     * between the stop and the loop's cancel. */
    unsigned keep = (unsigned)D.lose_cancel;
    while (D.rn && D.ep[2].n > keep) {
        struct libusb_transfer *t = D.ep[2].q[0];
        memcpy(t->buffer, D.reply[D.rr], (size_t)D.rlen[D.rr]);
        int l = D.rlen[D.rr];
        D.rr = (D.rr + 1) % 64;
        D.rn--;
        complete(2, 0, LIBUSB_TRANSFER_COMPLETED, l);
    }
    double dt = now_s() - D.t0;
    while (D.audio && D.ep[2].n > keep && D.asent < (uint64_t)(dt * 3200)) {
        uint8_t *b = D.ep[2].q[0]->buffer;
        memset(b, 0, 64);
        b[0] = FX2FW_AUDIO_MARK;
        b[2] = (uint8_t)(D.asent * 15);
        b[3] = (uint8_t)((D.asent * 15) >> 8);
        D.asent++;
        complete(2, 0, LIBUSB_TRANSFER_COMPLETED, 64);
    }
    for (int k = 0; D.stream && k < 64 && D.vsent < (uint64_t)(dt * 2000); k++) {
        int e = (int)(D.vsent & 1);
        if (!D.ep[e].n)
            break;
        D.vsent++;
        memset(D.ep[e].q[0]->buffer, 0x30, (size_t)D.ep[e].q[0]->length);
        complete(e, 0, LIBUSB_TRANSFER_COMPLETED, D.ep[e].q[0]->length);
    }
}

/* one pass of event handling: callbacks outside the lock, on the calling thread; one thread at a time (as
 * libusb's events lock), so in the order of completion */
static void events(void)
{
    static pthread_mutex_t handler = PTHREAD_MUTEX_INITIALIZER;
    if (pthread_mutex_trylock(&handler) != 0)
        return;
    pthread_mutex_lock(&U);
    unit_run();
    while (D.ndone) {
        struct libusb_transfer *t = D.done[0];
        memmove(D.done, D.done + 1, --D.ndone * sizeof(t));
        pthread_mutex_unlock(&U);
        t->callback(t);
        pthread_mutex_lock(&U);
    }
    pthread_mutex_unlock(&U);
    pthread_mutex_unlock(&handler);
}

/* ------------------------------------------------------------------ libusb's functions */

struct libusb_transfer *LIBUSB_CALL libusb_alloc_transfer(int iso)
{
    (void)iso;
    return calloc(1, sizeof(struct libusb_transfer));
}
void LIBUSB_CALL libusb_free_transfer(struct libusb_transfer *t)
{
    if (t && (t->flags & LIBUSB_TRANSFER_FREE_BUFFER))
        free(t->buffer);
    free(t);
}
int LIBUSB_CALL libusb_submit_transfer(struct libusb_transfer *t)
{
    pthread_mutex_lock(&U);
    epq_t *q = &D.ep[epi(t->endpoint)];
    int rc = D.gone ? LIBUSB_ERROR_NO_DEVICE : q->n == MAXT ? LIBUSB_ERROR_NO_MEM : 0;
    if (!rc)
        q->q[q->n++] = t;
    pthread_mutex_unlock(&U);
    return rc;
}
int LIBUSB_CALL libusb_cancel_transfer(struct libusb_transfer *t)
{
    pthread_mutex_lock(&U);
    int e = epi(t->endpoint), rc = LIBUSB_ERROR_NOT_FOUND;
    for (unsigned i = 0; i < D.ep[e].n; i++)
        if (D.ep[e].q[i] == t) {
            rc = 0;
            if (D.lose_cancel && e == 2) {
                D.lose_cancel--;
                D.lost[D.nlost++] = t;
                memmove(D.ep[e].q + i, D.ep[e].q + i + 1, (D.ep[e].n - i - 1) * sizeof(t));
                D.ep[e].n--;
                break;
            }
            complete(e, i, LIBUSB_TRANSFER_CANCELLED, 0);
            break;
        }
    pthread_mutex_unlock(&U);
    return rc;
}
int LIBUSB_CALL libusb_handle_events_timeout_completed(libusb_context *ctx, struct timeval *tv, int *completed)
{
    (void)ctx;
    (void)completed;
    events();
    nap_us(tv->tv_usec < 300 ? (long)tv->tv_usec : 300);
    return 0;
}
static void LIBUSB_CALL sync_cb(struct libusb_transfer *t)
{
    __atomic_store_n((int *)t->user_data, 1, __ATOMIC_RELEASE);
}
int LIBUSB_CALL libusb_bulk_transfer(libusb_device_handle *h, unsigned char ep, unsigned char *data, int len, int *n,
                                     unsigned int timeout)
{
    (void)h;
    *n = 0;
    if (ep == 0x01) {
        /* the firmware: ECHO, AUDIO */
        pthread_mutex_lock(&U);
        int gone = D.gone;
        if (!gone && D.rn < 64) {
            unsigned i = (D.rr + D.rn) % 64;
            uint8_t *r = D.reply[i];
            r[0] = data[0];
            r[1] = data[1];
            r[2] = FX2FW_ST_OK;
            D.rlen[i] = 3;
            if (data[0] == FX2FW_OP_ECHO) {
                memcpy(r + 3, data + 2, (size_t)(len - 2));
                D.rlen[i] = len + 1;
            } else if (data[0] == FX2FW_OP_AUDIO) {
                if (data[2] != FX2FW_AUDIO_STATUS)
                    D.audio = data[2] == FX2FW_AUDIO_ON;
                r[3] = (uint8_t)D.audio;
                r[4] = r[5] = 0;
                D.rlen[i] = 6;
            }
            D.rn++;
        }
        pthread_mutex_unlock(&U);
        *n = gone ? 0 : len;
        events();      /* a synchronous transfer handles events too, whoever's they are */
        return gone ? LIBUSB_ERROR_NO_DEVICE : 0;
    }
    int done = 0;
    struct libusb_transfer *t = libusb_alloc_transfer(0);
    libusb_fill_bulk_transfer(t, h, ep, malloc(512), 512, sync_cb, &done, 0);
    t->flags = LIBUSB_TRANSFER_FREE_BUFFER;
    int rc = libusb_submit_transfer(t);
    if (rc) {
        libusb_free_transfer(t);
        return rc;
    }
    double end = now_s() + timeout / 1000.0;
    int cancelled = 0;
    while (!__atomic_load_n(&done, __ATOMIC_ACQUIRE)) {
        if (!cancelled && now_s() > end) {
            cancelled = 1;
            pthread_mutex_lock(&U);
            for (unsigned i = 0; i < D.ep[2].n; i++)
                if (D.ep[2].q[i] == t) {
                    complete(2, i, LIBUSB_TRANSFER_CANCELLED, 0);
                    break;
                }
            pthread_mutex_unlock(&U);
        }
        events();
        nap_us(100);
    }
    rc = t->status == LIBUSB_TRANSFER_COMPLETED ? 0 : t->status == LIBUSB_TRANSFER_NO_DEVICE ? LIBUSB_ERROR_NO_DEVICE
                                                                                            : LIBUSB_ERROR_TIMEOUT;
    if (!rc) {
        *n = t->actual_length < len ? t->actual_length : len;
        memcpy(data, t->buffer, (size_t)*n);
        __atomic_fetch_add(&D.sync81, 1, __ATOMIC_RELAXED);
    }
    libusb_free_transfer(t);
    return rc;
}
#if defined(_WIN32) && defined(LIBUSB_API_VERSION) && LIBUSB_API_VERSION >= 0x0100010C
int LIBUSB_CALL libusb_endpoint_supports_raw_io(libusb_device_handle *h, unsigned char ep) { (void)h; (void)ep; return 0; }
int LIBUSB_CALL libusb_endpoint_set_raw_io(libusb_device_handle *h, unsigned char ep, int on) { (void)h; (void)ep; (void)on; return 0; }
int LIBUSB_CALL libusb_get_max_raw_io_transfer_size(libusb_device_handle *h, unsigned char ep) { (void)h; (void)ep; return 0; }
#endif

/* ------------------------------------------------------------------ the host side */

typedef struct {
    marvin_hw_device_t dev;
    marvin_hw_fx2fw_t c;
    marvin_hw_fpkt_t f;
    marvin_hw_fpkt_loop_cfg_t lc;
    marvin_hw_fpkt_loop_stats_t ls;
    marvin_hw_status_t st;
    pthread_t th;
    volatile int stop, returned;
    uint64_t audio, video;
    unsigned bad_audio;
    unsigned next;                     /* sample index of the next audio packet */
    int have;
    /* commands from the loop's own thread */
    int tick_cmds;
    unsigned ticks, tick_fail;
    /* commands from another thread */
    volatile int cmd_stop;
    unsigned cmds, cmd_fail;
    double worst;
} host_t;

static int echo(host_t *h, unsigned k)
{
    uint8_t in[20], out[20];
    for (unsigned i = 0; i < sizeof(in); i++)
        in[i] = (uint8_t)(k * 7 + i);
    return marvin_hw_fx2fw_echo(&h->c, in, sizeof(in), out) == MARVIN_HW_FX2FW_OK && !memcmp(in, out, sizeof(in)) ? 0 : -1;
}

static int on_data(void *user, unsigned ep, const uint8_t *d, size_t len)
{
    host_t *h = user;
    if (ep != MARVIN_HW_FPKT_EP_AUDIO) {
        h->video++;
        return 0;
    }
    unsigned i = d[2] | d[3] << 8;
    if (len != 64 || d[0] != FX2FW_AUDIO_MARK || (h->have && i != h->next))
        h->bad_audio++;
    h->next = (i + 15) & 0xffff;
    h->have = 1;
    h->audio++;
    return 0;
}

static void on_tick(void *user)
{
    host_t *h = user;
    h->ticks++;
    if (h->tick_cmds && echo(h, h->ticks) != 0)
        h->tick_fail++;
}

static void *loop_main(void *u)
{
    host_t *h = u;
    h->st = marvin_hw_fpkt_read_loop(&h->f, &h->lc, on_data, h, &h->stop, &h->ls);
    h->returned = 1;
    return NULL;
}

static void *cmd_main(void *u)
{
    host_t *h = u;
    while (!h->cmd_stop) {
        double t = now_s();
        if (echo(h, h->cmds++) != 0) {
            h->cmd_fail++;
            nap_us(1000);
        }
        t = now_s() - t;
        if (t > h->worst)
            h->worst = t;
    }
    return NULL;
}

static host_t *host_new(size_t ring)
{
    pthread_mutex_lock(&U);
    memset(&D, 0, sizeof(D));
    D.t0 = now_s();
    pthread_mutex_unlock(&U);
    host_t *h = calloc(1, sizeof(*h));
    h->dev.handle = (libusb_device_handle *)(uintptr_t)0x10;
    h->f.dev = &h->dev;
    marvin_hw_fx2fw_attach(&h->c, &h->dev);
    h->lc.transfers = 16;
    h->lc.transfer_bytes = 4096;
    h->lc.audio_transfers = 640;
    h->lc.ring_bytes = ring;
    h->lc.no_boost = 1;
    h->lc.tick = on_tick;
    return h;
}

static void host_free(host_t *h)
{
    marvin_hw_ep1_unref(h->dev.ep1);
    free(h);
}

static void loop_start(host_t *h)
{
    h->stop = h->returned = 0;
    pthread_create(&h->th, NULL, loop_main, h);
}

static void unit_stream(int on)
{
    pthread_mutex_lock(&U);
    D.stream = on;
    D.t0 = now_s() - (double)D.vsent / 2000.0;
    pthread_mutex_unlock(&U);
}

/* streaming with audio, commands all the time (from another thread; or from the loop's own tick) */
static void test_stream(int on_loop, size_t ring)
{
    host_t *h = host_new(ring);
    h->tick_cmds = on_loop;
    pthread_t ct;
    CHECK(echo(h, 1) == 0, "a command before the loop: synchronous");
    CHECK(D.sync81 == 1, "... it read for itself");
    CHECK(marvin_hw_fx2fw_audio(&h->c, FX2FW_AUDIO_ON, NULL) == MARVIN_HW_FX2FW_OK, "AUDIO on");
    /* the unit's packet count starts over before the loop does: once its reads are queued packets come, and
     * a restart after the first ones would look like packets out of order */
    pthread_mutex_lock(&U);
    D.t0 = now_s();
    D.asent = 0;
    pthread_mutex_unlock(&U);
    loop_start(h);
    unit_stream(1);
    nap_us(50000);                     /* the loop is up */
    unsigned s81 = D.sync81;
    if (!on_loop)
        pthread_create(&ct, NULL, cmd_main, h);
    nap_us(650000);
    s81 = D.sync81 - s81;
    if (!on_loop) {
        h->cmd_stop = 1;
        pthread_join(ct, NULL);
    }
    /* the stop as the analog source does it: AUDIO off while the reads are there */
    marvin_hw_fx2fw_audio_t a = { 1, 0, 0 };
    if (!on_loop)
        CHECK(marvin_hw_fx2fw_audio(&h->c, FX2FW_AUDIO_OFF, &a) == MARVIN_HW_FX2FW_OK && !a.on, "AUDIO off");
    unit_stream(0);
    h->stop = 1;
    pthread_join(h->th, NULL);
    printf("  %s%s: %llu audio packets, %llu video reads, %u commands, longest %.1f ms\n",
           on_loop ? "commands on the loop's thread" : "commands beside the loop", ring ? ", worker" : "",
           (unsigned long long)h->audio, (unsigned long long)h->video, on_loop ? h->ticks : h->cmds, h->worst * 1e3);
    CHECK(h->st == MARVIN_HW_OK, "the loop ended well");
    CHECK(h->ls.ring_dropped_transfers == 0, "the worker's ring was never full");
    CHECK(h->audio > 1000 && h->video > 500 && h->bad_audio == 0, "every audio packet, in order, none a reply");
    CHECK(h->cmd_fail == 0 && h->tick_fail == 0, "no reply lost");
    CHECK(on_loop ? h->ticks >= 4 : h->cmds > 100, "commands went through");
    CHECK(h->worst < 0.5, "no command waited long");
    CHECK(s81 == 0, "no synchronous read while the loop has the endpoint");
    CHECK(h->ls.ep1_replies >= (on_loop ? h->ticks : h->cmds), "the replies came through the loop");
    CHECK(h->c.stale_seen == 0, "no stale reply");
    CHECK(h->ls.queued_at_start[2] == 640 && h->ls.stuck_transfers == 0, "reads on EP 0x81 queued, all back");
    CHECK(D.ep[0].n + D.ep[1].n + D.ep[2].n == 0, "nothing left queued");
    CHECK(echo(h, 2) == 0 && h->c.stale_seen == 0, "a command after the loop: synchronous again");
    host_free(h);
}

/* the loop started and stopped again and again under a stream of commands: none lost or delayed by a
 * time-out (1 s) at any hand-over */
static void test_handover(void)
{
    host_t *h = host_new(0);
    h->lc.audio_transfers = 8;
    h->lc.transfers = 4;
    pthread_t ct;
    pthread_create(&ct, NULL, cmd_main, h);
    unsigned loops = 0;
    /* 2.5 s make some 150 hand-overs on Windows (its sleeps are 16 ms long), fewer on a busy machine: it goes
     * on until there are enough */
    for (double t = now_s(); now_s() - t < 2.5 || (loops <= 100 && now_s() - t < 20); loops++) {
        loop_start(h);
        nap_us((long)(loops * 37 % 23) * 100);
        h->stop = 1;
        pthread_join(h->th, NULL);
        CHECK(h->st == MARVIN_HW_OK, "short loop");
        nap_us((long)(loops * 53 % 17) * 100);
    }
    h->cmd_stop = 1;
    pthread_join(ct, NULL);
    printf("  hand-over: %u loops, %u commands, %u failed, longest %.1f ms, %u synchronous\n", loops, h->cmds, h->cmd_fail,
           h->worst * 1e3, D.sync81);
    CHECK(loops > 100 && h->cmds > 300, "many hand-overs");
    CHECK(h->cmd_fail == 0, "hand-over: no reply lost");
    CHECK(h->worst < 0.5, "hand-over: no command ran into its time-out");
    CHECK(D.sync81 > 10 && D.sync81 < h->cmds, "both ways were used");
    host_free(h);
}

/* the ways a loop ends by itself, with a command waiting */
static void test_failures(void)
{
    for (int v = 0; v < 3; v++) {
        host_t *h = host_new(1u << 20);
        pthread_t ct;
        marvin_hw_fx2fw_audio(&h->c, FX2FW_AUDIO_ON, NULL);
        loop_start(h);
        unit_stream(1);
        pthread_create(&ct, NULL, cmd_main, h);
        nap_us(100000);
        double t = now_s();
        pthread_mutex_lock(&U);
        if (v == 0)
            D.gone = 1;
        else if (v == 1)
            D.fail81 = 1;
        else
            D.lose_cancel = 3;
        /* the reads to be lost must be queued before the stop: afterwards none is queued again */
        while (v == 2 && D.ep[2].n < 3) {
            pthread_mutex_unlock(&U);
            nap_us(1000);
            pthread_mutex_lock(&U);
        }
        pthread_mutex_unlock(&U);
        if (v == 2)
            h->stop = 1;
        pthread_join(h->th, NULL);
        double dt = now_s() - t;
        /* the reads left behind come back to life, in front of the commands' own: their packets arrive all
         * the same */
        pthread_mutex_lock(&U);
        unsigned revived = D.nlost;
        while (D.nlost) {
            memmove(D.ep[2].q + 1, D.ep[2].q, D.ep[2].n++ * sizeof(D.ep[2].q[0]));
            D.ep[2].q[0] = D.lost[--D.nlost];
        }
        pthread_mutex_unlock(&U);
        unsigned at = h->cmds;
        nap_us(v == 2 ? 100000 : 20000);
        h->cmd_stop = 1;
        pthread_join(ct, NULL);
        static const char *name[] = { "unplugged", "error on EP 0x81", "cancelled reads that never complete" };
        printf("  %s: the loop returned after %.0f ms, %u commands failed of %u, longest %.1f ms\n", name[v], dt * 1e3,
               h->cmd_fail, h->cmds, h->worst * 1e3);
        CHECK(v == 2 ? h->st == MARVIN_HW_OK : h->st == MARVIN_HW_ERR_USB_TRANSFER, "the loop's result");
        CHECK(dt < (v == 2 ? 3.0 : 0.5), "the loop returned in time");
        CHECK(h->worst < 0.5, "no command hung");
        if (v == 0) {
            CHECK(h->ls.no_device && h->cmd_fail > 0, "unplugged: commands fail, at once");
        } else {
            CHECK(h->cmd_fail == 0, "the commands go on");
            CHECK(h->cmds > at, "... after the loop too");
        }
        if (v == 2) {
            if (h->ls.stuck_transfers != 3 || revived != 3)
                printf("  stuck %u, revived %u\n", h->ls.stuck_transfers, revived);
            CHECK(h->ls.stuck_transfers == 3 && revived == 3, "left behind: counted");
        }
        pthread_mutex_lock(&U);
        D.stream = D.audio = 0;
        pthread_mutex_unlock(&U);
        host_free(h);
    }
}

/* marvin_hw_ep1 alone: what the loop's last reads bring stays for the command */
static int never(void *u, unsigned char *b, int cap, int *got, unsigned ms)
{
    (void)b;
    (void)cap;
    (void)ms;
    *got = 0;
    ++*(int *)u;
    return 1;
}

static void test_ep1(void)
{
    int reads = 0, got;
    unsigned char b[64], p[100];
    marvin_hw_ep1_io_t io = { never, NULL, &reads };
    marvin_hw_ep1_t *e = marvin_hw_ep1_new();
    CHECK(marvin_hw_ep1_in(e, &io, b, 64, &got, 5) == 1 && reads == 1, "no loop: the synchronous read");
    CHECK(marvin_hw_ep1_in(NULL, &io, b, 64, &got, 5) == 1 && reads == 2, "no sharing at all");
    marvin_hw_ep1_begin(e);
    double t = now_s();
    CHECK(marvin_hw_ep1_in(e, &io, b, 64, &got, 30) == 1 && reads == 2, "loop: no synchronous read, a time-out");
    CHECK(now_s() - t >= 0.029, "... after the time asked for");
    memset(p, 1, sizeof(p));
    marvin_hw_ep1_put(e, p, 100);
    p[0] = 2;
    marvin_hw_ep1_put(e, p, 7);
    marvin_hw_ep1_end(e, 0);
    CHECK(marvin_hw_ep1_in(e, &io, b, 64, &got, 5) == 0 && got == 64 && b[0] == 1, "kept after the end, cut to 64");
    CHECK(marvin_hw_ep1_in(e, &io, b, 64, &got, 5) == 0 && got == 7 && b[0] == 2 && reads == 2, "in order");
    for (int i = 0; i < 40; i++) {
        p[0] = (unsigned char)i;
        marvin_hw_ep1_put(e, p, 3);
    }
    CHECK(marvin_hw_ep1_in(e, &io, b, 64, &got, 5) == 0 && b[0] == 8, "the oldest go when nobody reads");
    marvin_hw_ep1_ref(e);
    marvin_hw_ep1_unref(e);
    marvin_hw_ep1_unref(e);
}

static void quiet(marvin_log_level_t level, const char *msg, void *user)
{
    (void)level;
    (void)msg;
    (void)user;
}

int main(void)
{
    marvin_log_set_sink(quiet, NULL);
    test_ep1();
    test_stream(0, 0);
    /* 8 MB/s of video: 1 MiB held 0.12 s, less than a busy machine can keep the worker waiting, and packets
     * were thrown away; 4 MiB hold 0.5 s and still wrap */
    test_stream(0, 4u << 20);
    test_stream(1, 0);
    test_handover();
    test_failures();
    if (g_failures) {
        printf("test_fpkt_ep1: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_fpkt_ep1: all passed\n");
    return 0;
}
