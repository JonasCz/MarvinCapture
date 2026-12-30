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

#include "marvin_hw_fpkt.h"

#include "marvin_log.h"
#include "marvin_hw_ep1.h"
#include "marvin_hw_analog.h"     /* MARVIN_HW_ALT_SETTING_CAPTURE, MARVIN_HW_EP_VIDEO_IN / AUDIO_IN */
#include "marvin_thread_boost.h"
#include "marvin_usbring.h"
#include "fx2fw_proto.h"          /* FX2FW_AUDIO_MARK */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

#define EP81_BYTES 512u    /* a read on EP 0x81: its descriptor's packet size; the packets have 64 */

uint8_t marvin_hw_fpkt_ep_addr(unsigned ep)
{
    return ep == MARVIN_HW_FPKT_EP_AUDIO ? MARVIN_HW_EP_CONFIG_IN : ep ? MARVIN_HW_EP_AUDIO_IN : MARVIN_HW_EP_VIDEO_IN;
}

/* ------------------------------------------------------------------ read loop */

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static int64_t wall_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

const char *marvin_hw_fpkt_wallclock(int64_t at_ms, char *buf, size_t cap)
{
    if (!buf || !cap)
        return "";
    if (at_ms <= 0) {
        snprintf(buf, cap, "-");
        return buf;
    }
    time_t t = (time_t)(at_ms / 1000);
    struct tm tm;
#if defined(_WIN32)
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    snprintf(buf, cap, "%02d:%02d:%02d.%03d", tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(at_ms % 1000));
    return buf;
}

int marvin_hw_usb_events_failed(int rc, int *gone)
{
    if (gone)
        *gone = rc == LIBUSB_ERROR_NO_DEVICE;
    return rc < 0 && rc != LIBUSB_ERROR_INTERRUPTED && rc != LIBUSB_ERROR_TIMEOUT;
}

const char *marvin_hw_fpkt_status_name(int status)
{
    switch (status) {
    case LIBUSB_TRANSFER_COMPLETED: return "completed";
    case LIBUSB_TRANSFER_ERROR: return "error";
    case LIBUSB_TRANSFER_TIMED_OUT: return "timed out";
    case LIBUSB_TRANSFER_CANCELLED: return "cancelled";
    case LIBUSB_TRANSFER_STALL: return "stall";
    case LIBUSB_TRANSFER_NO_DEVICE: return "no device (unplugged)";
    case LIBUSB_TRANSFER_OVERFLOW: return "overflow (babble)";
    }
    return "unknown";
}

/* the running max of a window field; read-and-clear by marvin_hw_fpkt_loop_window */
static void win_max(unsigned *w, unsigned v)
{
#if defined(__GNUC__)
    unsigned cur = __atomic_load_n(w, __ATOMIC_RELAXED);
    while (v > cur && !__atomic_compare_exchange_n(w, &cur, v, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
#else
    if (v > *w)
        *w = v;
#endif
}

static unsigned win_take(unsigned *w)
{
#if defined(__GNUC__)
    return __atomic_exchange_n(w, 0u, __ATOMIC_RELAXED);
#else
    unsigned v = *w;
    *w = 0;
    return v;
#endif
}

void marvin_hw_fpkt_loop_window(marvin_hw_fpkt_loop_stats_t *s, unsigned gap_ms[2], unsigned cb_us[2],
                                unsigned *events_gap_ms)
{
    for (int e = 0; e < 2; e++) {
        unsigned g = win_take(&s->win_gap_ms[e]), c = win_take(&s->win_cb_us[e]);
        if (gap_ms)
            gap_ms[e] = g;
        if (cb_us)
            cb_us[e] = c;
    }
    unsigned eg = win_take(&s->win_events_gap_ms);
    if (events_gap_ms)
        *events_gap_ms = eg;
}

const char *marvin_hw_fpkt_loop_summary(const marvin_hw_fpkt_loop_stats_t *s, char *buf, size_t cap)
{
    char ga[3][16], ca[2][16], ea[16], ring[256] = "", aud[128] = "";
    if (s->queued_at_start[2])
        snprintf(aud, sizeof(aud), "; audio packets (EP 0x81) %llu, longest between two %u ms at %s, EP1 replies %llu",
                 (unsigned long long)(s->transfers[2] - s->ep1_replies), s->max_gap_ms[2],
                 marvin_hw_fpkt_wallclock(s->max_gap_at[2], ga[2], sizeof(ga[2])), (unsigned long long)s->ep1_replies);
    if (s->ring_bytes)
        snprintf(ring, sizeof(ring), "; worker ring %zu KiB, most held %zu KiB, thrown away (ring full) %llu "
                 "transfer(s), %llu bytes, longest put %u us (waiting for its lock %u us)", s->ring_bytes >> 10,
                 s->ring_max_used >> 10, (unsigned long long)s->ring_dropped_transfers,
                 (unsigned long long)s->ring_dropped_bytes, s->ring_max_put_us, s->ring_max_put_wait_us);
    snprintf(buf, cap, "USB thread (%s%s): longest between full completions EP 0x82 %u ms at %s, EP 0x86 %u ms at "
             "%s; longest in a completion %u us at %s / %u us at %s; longest between event-loop returns %u ms at "
             "%s; cut by the stop (delivered) %llu / %llu bytes%s%s", s->boost[0] ? s->boost : "?",
             s->raw_io ? ", RAW_IO" : "",
             s->max_gap_ms[0], marvin_hw_fpkt_wallclock(s->max_gap_at[0], ga[0], sizeof(ga[0])),
             s->max_gap_ms[1], marvin_hw_fpkt_wallclock(s->max_gap_at[1], ga[1], sizeof(ga[1])),
             s->max_cb_us[0], marvin_hw_fpkt_wallclock(s->max_cb_at[0], ca[0], sizeof(ca[0])),
             s->max_cb_us[1], marvin_hw_fpkt_wallclock(s->max_cb_at[1], ca[1], sizeof(ca[1])),
             s->max_events_gap_ms, marvin_hw_fpkt_wallclock(s->max_events_gap_at, ea, sizeof(ea)),
             (unsigned long long)s->cancelled_bytes[0], (unsigned long long)s->cancelled_bytes[1], aud, ring);
    return buf;
}

/* WinUSB RAW_IO on (or back off) for one IN endpoint (vendor era: marvin_hw_analog.c set_raw_io, before
 * the first submit and off at the end; the read size must fit the pipe's maximum raw I/O size). 1 = on.
 * Elsewhere libusb reports it unsupported and nothing changes. */
static int set_raw_io(marvin_hw_device_t *dev, uint8_t ep, unsigned bytes, int enable)
{
#if defined(_WIN32) && defined(LIBUSB_API_VERSION) && LIBUSB_API_VERSION >= 0x0100010C
    if (enable) {
        if (libusb_endpoint_supports_raw_io(dev->handle, ep) != 1)
            return 0;
        int max = libusb_get_max_raw_io_transfer_size(dev->handle, ep);
        if (max > 0 && bytes > (unsigned)max)
            return 0;
    }
    return libusb_endpoint_set_raw_io(dev->handle, ep, enable) == 0 && enable;
#else
    (void)dev; (void)ep; (void)bytes; (void)enable;
    return 0;
#endif
}

typedef struct loop loop_t;

typedef struct {
    loop_t *l;
    unsigned ep;
    struct libusb_transfer *t;
    int queued;   /* submitted, not completed */
    int parked;   /* completed during a forced stall, waiting to be resubmitted */
} xfer_t;

/* The completions (on_xfer) run in whichever thread handles libusb events: the loop's own
 * libusb_handle_events, but also a synchronous transfer on another thread of the same context (EP1
 * requests of our firmware while the loop streams). mu serialises the loop's state between them. */
struct loop {
    pthread_mutex_t mu;
    marvin_hw_fpkt_data_cb cb;
    void *user;
    volatile int *stop;
    volatile int quit;
    int error;
    unsigned queued[MARVIN_HW_FPKT_EPS];
    uint64_t empty_since[MARVIN_HW_FPKT_EPS];
    uint64_t last_full_ms[MARVIN_HW_FPKT_EPS];  /* last completion of a full transfer (0: the one before was not full) */
    uint64_t stall_until, next_stall;
    const marvin_hw_fpkt_loop_cfg_t *cfg;
    marvin_hw_ep1_t *ep1;       /* cfg audio_transfers: the replies' way to the EP1 client (a reference) */
    marvin_hw_fpkt_loop_stats_t *stats;
    marvin_hw_fpkt_loop_stats_t dead_stats;  /* late completions after a stuck exit count here */
    /* the worker (cfg ring_bytes) */
    marvin_usbring_t *ring;
    pthread_t worker;
    int worker_running;
    volatile int producer_done;   /* the loop is past its last completion: the worker drains and ends */
};

static void note_queue(loop_t *l, unsigned ep, uint64_t now)
{
    if (l->queued[ep] == 0) {
        if (!l->empty_since[ep])
            l->empty_since[ep] = now;
    } else if (l->empty_since[ep]) {
        unsigned ms = (unsigned)(now - l->empty_since[ep]);
        if (ms > l->stats->max_queue_empty_ms[ep])
            l->stats->max_queue_empty_ms[ep] = ms;
        l->empty_since[ep] = 0;
    }
}

static int submit(xfer_t *x)
{
    int rc = libusb_submit_transfer(x->t);
    if (rc != 0) {
        if (rc == LIBUSB_ERROR_NO_DEVICE)
            x->l->stats->no_device = 1;   /* seen here first, before a completion says so */
        return -1;
    }
    x->queued = 1;
    x->parked = 0;
    x->l->queued[x->ep]++;
    return 0;
}

/* hands one transfer's data on: into the ring (worker) or to cb here (no ring); mu held. EP 0x81: a reply
 * goes to the command that waits for it (also at the stop: the command may still be waiting). */
static void deliver(loop_t *l, unsigned ep, const uint8_t *data, size_t len, uint64_t now)
{
    if (ep == MARVIN_HW_FPKT_EP_AUDIO && data[0] != FX2FW_AUDIO_MARK) {
        l->stats->ep1_replies++;
        marvin_hw_ep1_put(l->ep1, data, (int)len);
        return;
    }
    if (l->quit)
        return;
    if (l->ring) {
        if (marvin_usbring_put(l->ring, ep, data, len, now) != 0) {
            l->stats->ring_dropped_transfers++;
            l->stats->ring_dropped_bytes += len;
        }
    } else if (l->cb(l->user, ep, data, len)) {
        l->quit = 1;
    }
}

static void LIBUSB_CALL on_xfer(struct libusb_transfer *t)
{
#ifdef __APPLE__
    /* vendor era (marvin_hw_analog.c slot_cb): whichever thread completes the transfers gets the
     * read loop's QoS, once per thread */
    static __thread int qos_done;
    if (!qos_done) {
        qos_done = 1;
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    }
#endif
    xfer_t *x = t->user_data;
    loop_t *l = x->l;
    pthread_mutex_lock(&l->mu);
    uint64_t t_in = now_us(), now = t_in / 1000u;
    marvin_hw_fpkt_loop_stats_t *s = l->stats;
    x->queued = 0;
    l->queued[x->ep]--;
    if (t->status == LIBUSB_TRANSFER_COMPLETED) {
        s->transfers[x->ep]++;
        s->bytes[x->ep] += (uint64_t)t->actual_length;
        /* a zero-length completion is no error: counted, nothing to deliver, the read resubmitted */
        if (t->actual_length == 0)
            s->zero_length[x->ep]++;
        else if (t->actual_length < t->length && x->ep != MARVIN_HW_FPKT_EP_AUDIO)
            s->short_transfers[x->ep]++;
        /* the gap between two full transfers in a row: the stream flowed, so the time between them is
         * the time nobody reaped (a held event thread or completion path) */
        if (x->ep == MARVIN_HW_FPKT_EP_AUDIO ? t->actual_length > 0 && t->buffer[0] == FX2FW_AUDIO_MARK
                                            : t->actual_length == t->length) {
            if (l->last_full_ms[x->ep]) {
                unsigned g = (unsigned)(now - l->last_full_ms[x->ep]);
                if (g > s->max_gap_ms[x->ep]) {
                    s->max_gap_ms[x->ep] = g;
                    s->max_gap_at[x->ep] = wall_ms();
                }
                win_max(&s->win_gap_ms[x->ep], g);
            }
            l->last_full_ms[x->ep] = now;
        } else if (x->ep != MARVIN_HW_FPKT_EP_AUDIO) {
            l->last_full_ms[x->ep] = 0;
        }
        if (t->actual_length > 0)
            deliver(l, x->ep, t->buffer, (size_t)t->actual_length, now);
    } else if (t->status == LIBUSB_TRANSFER_CANCELLED) {
        /* the stop: a partly filled read still holds whole packets (docs/reference/fpga-acap.md#usb-loss-findings) */
        if (t->actual_length > 0 && (!l->error || x->ep == MARVIN_HW_FPKT_EP_AUDIO)) {
            s->transfers[x->ep]++;
            s->bytes[x->ep] += (uint64_t)t->actual_length;
            s->cancelled_bytes[x->ep] += (uint64_t)t->actual_length;
            deliver(l, x->ep, t->buffer, (size_t)t->actual_length, now);
        }
    } else if (!l->error) {
        if (t->status == LIBUSB_TRANSFER_NO_DEVICE) {
            s->no_device = 1;
            marvin_logf(MARVIN_LOG_WARN, "fpkt: EP 0x%02x: the unit is gone (unplugged or powered off)\n",
                        marvin_hw_fpkt_ep_addr(x->ep));
        } else {
            marvin_logf(MARVIN_LOG_ERROR, "fpkt: EP 0x%02x transfer failed: %s (status %d, %d bytes)\n",
                        marvin_hw_fpkt_ep_addr(x->ep), marvin_hw_fpkt_status_name(t->status),
                        (int)t->status, t->actual_length);
        }
        l->error = 1;
        l->quit = 1;
    }
    if (!l->quit && !(l->stop && *l->stop)) {
        if (l->stall_until > now)
            x->parked = 1;
        else if (submit(x) != 0) {
            l->error = 1;
            l->quit = 1;
        }
    }
    note_queue(l, x->ep, now);
    unsigned us = (unsigned)(now_us() - t_in);
    if (us > s->max_cb_us[x->ep]) {
        s->max_cb_us[x->ep] = us;
        s->max_cb_at[x->ep] = wall_ms();
    }
    win_max(&s->win_cb_us[x->ep], us);
    pthread_mutex_unlock(&l->mu);
}

/* The worker: the ring's records to cb in order, and the tick. Normal priority (created with
 * marvin_thread_create_normal), so a slow disk or decoder never competes with the USB thread. */
static void *worker_main(void *arg)
{
    loop_t *l = arg;
    uint8_t *tmp = NULL;
    size_t tmp_cap = 0;
    uint64_t last_tick = now_ms();
    int cb_quit = 0;
    for (;;) {
        unsigned ep = 0;
        size_t n = marvin_usbring_take(l->ring, &tmp, &tmp_cap, &ep, NULL, 20);
        if (n && !cb_quit && l->cb(l->user, ep, tmp, n)) {
            cb_quit = 1;
            l->quit = 1;   /* the loop sees it at its next pass (volatile) and cancels */
        }
        uint64_t now = now_ms();
        if (l->cfg->tick && now - last_tick >= 100 && (!marvin_usbring_used(l->ring) || now - last_tick >= 1100)) {
            l->cfg->tick(l->user);
            last_tick = now;
        }
        if (!n && l->producer_done && !marvin_usbring_used(l->ring))
            break;
    }
    free(tmp);
    return NULL;
}

marvin_hw_status_t marvin_hw_fpkt_read_loop(marvin_hw_fpkt_t *f, const marvin_hw_fpkt_loop_cfg_t *cfg_in,
                                            marvin_hw_fpkt_data_cb cb, void *user, volatile int *stop,
                                            marvin_hw_fpkt_loop_stats_t *stats)
{
    marvin_hw_fpkt_loop_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (cfg_in)
        cfg = *cfg_in;
    if (!cfg.transfers)
        cfg.transfers = 16;
    cfg.transfer_bytes = cfg.transfer_bytes / 512 * 512;
    if (!cfg.transfer_bytes)
        cfg.transfer_bytes = 64 * 1024;
    marvin_hw_fpkt_loop_stats_t local;
    if (!stats)
        stats = &local;
    memset(stats, 0, sizeof(*stats));

    /* on the heap: a transfer that never completes keeps pointing at it (left behind on a stuck exit) */
    loop_t *lp = calloc(1, sizeof(*lp));
    if (!lp)
        return MARVIN_HW_ERR_USB_TRANSFER;
    pthread_mutex_init(&lp->mu, NULL);
    lp->cb = cb;
    lp->user = user;
    lp->stop = stop;
    lp->cfg = &cfg;
    lp->stats = stats;
    /* per endpoint: reads and their size */
    unsigned want[MARVIN_HW_FPKT_EPS] = { cfg.transfers, cfg.ep2_only ? 0 : cfg.transfers, cfg.audio_transfers };
    unsigned size[MARVIN_HW_FPKT_EPS] = { cfg.transfer_bytes, cfg.transfer_bytes, EP81_BYTES };
    if (want[1] && cfg.ep6_transfers)
        want[1] = cfg.ep6_transfers;
    if (cfg.ep6_transfer_bytes >= 512)
        size[1] = cfg.ep6_transfer_bytes / 512 * 512;
    if (want[2]) {
        lp->ep1 = marvin_hw_ep1_ref(f->dev->ep1);
        if (!lp->ep1) {
            marvin_logf(MARVIN_LOG_ERROR, "fpkt: reads on EP 0x81 need the EP1 client attached to the device\n");
            pthread_mutex_destroy(&lp->mu);
            free(lp);
            return MARVIN_HW_ERR_NOT_READY;
        }
    }
    unsigned n = want[0] + want[1] + want[2];
    xfer_t *xs = calloc(n, sizeof(*xs));
    if (cfg.ring_bytes) {
        lp->ring = marvin_usbring_new(cfg.ring_bytes, 0);
        stats->ring_bytes = cfg.ring_bytes;
    }
    if (!xs || (cfg.ring_bytes && (!lp->ring || marvin_thread_create_normal(&lp->worker, worker_main, lp) != 0))) {
        marvin_usbring_free(lp->ring);
        marvin_hw_ep1_unref(lp->ep1);
        pthread_mutex_destroy(&lp->mu);
        free(xs);
        free(lp);
        return MARVIN_HW_ERR_USB_TRANSFER;
    }
    lp->worker_running = cfg.ring_bytes != 0;
    marvin_thread_boost_t boost;
    memset(&boost, 0, sizeof(boost));
    if (!cfg.no_boost) {
        marvin_thread_boost(&boost);
        snprintf(stats->boost, sizeof(stats->boost), "%s", marvin_thread_boost_desc(&boost));
#if defined(__linux__)
        marvin_logf(MARVIN_LOG_INFO, "fpkt: USB thread priority %s; CPU idle-state limit %s\n", stats->boost,
                    marvin_thread_boost_latency_desc(&boost));
#else
        marvin_logf(MARVIN_LOG_INFO, "fpkt: USB thread priority %s\n", stats->boost);
#endif
    } else {
        snprintf(stats->boost, sizeof(stats->boost), "not boosted");
    }
    /* not EP 0x81: the EP1 client's own 64-byte reads would break the RAW_IO rules (whole packets) */
    for (unsigned e = 0; e < 2; e++)
        if (want[e])
            stats->raw_io |= set_raw_io(f->dev, marvin_hw_fpkt_ep_addr(e), size[e], 1);
    marvin_hw_status_t st = MARVIN_HW_OK;
    uint64_t t0 = now_ms();
    if (cfg.stall_ms && cfg.stall_every_ms)
        lp->next_stall = t0 + cfg.stall_every_ms;
    /* EP 0x81 is the loop's from here to marvin_hw_ep1_end below; waits for a command's read under way.
     * Before mu: that read may complete the loop's transfers on its own thread. */
    if (lp->ep1)
        marvin_hw_ep1_begin(lp->ep1);
    /* interleaved, so all endpoints get their first transfers at once. A submit that fails (usbfs
     * memory, say) ends the queueing; the loop runs with what was queued (vendor era: queue_init
     * "only N of M") and fails only when nothing could be queued on an endpoint. */
    pthread_mutex_lock(&lp->mu);
    unsigned given[MARVIN_HW_FPKT_EPS] = { 0, 0, 0 };
    for (unsigned i = 0, e = 0; i < n; i++, e = (e + 1) % MARVIN_HW_FPKT_EPS) {
        xfer_t *x = &xs[i];
        while (given[e] == want[e])
            e = (e + 1) % MARVIN_HW_FPKT_EPS;
        given[e]++;
        x->l = lp;
        x->ep = e;
        unsigned char *buf = malloc(size[e]);
        x->t = libusb_alloc_transfer(0);
        if (!buf || !x->t) {
            free(buf);
            break;
        }
        libusb_fill_bulk_transfer(x->t, f->dev->handle, marvin_hw_fpkt_ep_addr(e), buf, (int)size[e], on_xfer, x, 0);
        x->t->flags = LIBUSB_TRANSFER_FREE_BUFFER;
        if (submit(x) != 0)
            break;
        stats->queued_at_start[x->ep]++;
    }
    for (unsigned e = 0; e < MARVIN_HW_FPKT_EPS; e++)
        if (want[e] && !stats->queued_at_start[e])
            st = MARVIN_HW_ERR_USB_TRANSFER;
    if (st == MARVIN_HW_OK && stats->queued_at_start[0] + stats->queued_at_start[1] + stats->queued_at_start[2] < n)
        marvin_logf(MARVIN_LOG_WARN, "fpkt: only %u + %u + %u of %u + %u + %u reads (EP 0x82, 0x86, 0x81) could be queued: "
                    "running with those\n", stats->queued_at_start[0], stats->queued_at_start[1],
                    stats->queued_at_start[2], want[0], want[1], want[2]);
    uint64_t last_tick = t0, cancel_ms = 0, last_events = t0;
    int cancelled = 0, stuck = 0;
    int ep1_ours = lp->ep1 != NULL;
    /* mu is held from here except around libusb_handle_events and the tick */
    for (;;) {
        unsigned queued = lp->queued[0] + lp->queued[1] + lp->queued[2];
        int quitting = lp->quit || (stop && *stop) || st != MARVIN_HW_OK;
        if (quitting && !cancelled) {
            for (unsigned i = 0; i < n; i++)
                if (xs[i].queued && libusb_cancel_transfer(xs[i].t) != 0)
                    stats->cancel_failed++;
            cancelled = 1;
            cancel_ms = now_ms();
        }
        /* EP 0x81 back to the commands as soon as its reads are back (what they brought is handed over), or
         * after 0.1 s without those that do not come: a command that waits must not wait for them too. One
         * that takes a packet later still hands it over. */
        if (quitting && ep1_ours && (!lp->queued[2] || now_ms() - cancel_ms >= 100)) {
            marvin_hw_ep1_end(lp->ep1, lp->queued[2]);
            ep1_ours = 0;
        }
        if (quitting && queued == 0)
            break;
        /* Bounded exit (hardware round 8: after an IR restart the loop never saw its cancelled
         * transfers complete, so it never returned and the caller hung in pthread_join): give the
         * cancellations MARVIN_HW_FPKT_CANCEL_MS, then cancel again once and leave; transfers that
         * never came back are leaked, not freed (libusb may still own them). */
        if (quitting && now_ms() - cancel_ms >= MARVIN_HW_FPKT_CANCEL_MS) {
            if (!stuck) {
                for (unsigned i = 0; i < n; i++)
                    if (xs[i].queued)
                        libusb_cancel_transfer(xs[i].t);
                stuck = 1;
                cancel_ms = now_ms();
                continue;
            }
            stats->stuck_transfers = queued;
            marvin_logf(MARVIN_LOG_ERROR, "fpkt: %u transfer(s) did not complete within %u ms of their cancellation: left "
                        "behind\n", queued, 2 * MARVIN_HW_FPKT_CANCEL_MS);
            for (unsigned i = 0; i < n; i++)
                if (xs[i].queued) {
                    xs[i].queued = 0;
                    xs[i].t = NULL;   /* leaked on purpose */
                }
            break;
        }
        uint64_t now = now_ms();
        /* forced stalls: start one when due; at its end, resubmit what was parked */
        if (!quitting && lp->next_stall && now >= lp->next_stall && lp->stall_until <= now) {
            lp->stall_until = now + cfg.stall_ms;
            lp->next_stall = now + cfg.stall_every_ms;
            stats->stalls++;
        }
        if (!quitting && lp->stall_until && now >= lp->stall_until) {
            lp->stall_until = 0;
            for (unsigned i = 0; i < n; i++)
                if (xs[i].parked && submit(&xs[i]) != 0) {
                    lp->error = 1;
                    lp->quit = 1;
                }
            for (unsigned e = 0; e < MARVIN_HW_FPKT_EPS; e++)
                if (want[e])
                    note_queue(lp, e, now);
            queued = lp->queued[0] + lp->queued[1] + lp->queued[2];   /* what was just resubmitted counts */
        }
        if (!quitting && queued == 0 && !lp->stall_until) {
            /* nothing queued and nothing parked to come back: cannot happen unless every submit failed */
            st = MARVIN_HW_ERR_USB_TRANSFER;
            continue;
        }
        struct timeval tv = { 0, (cfg.stall_ms || quitting ? 2 : 50) * 1000 };
        pthread_mutex_unlock(&lp->mu);
        int rc = libusb_handle_events_timeout_completed(f->dev->usb_ctx, &tv, NULL);
        now = now_ms();
        /* the loop thread itself held (beyond its 50 ms timeout): descheduled, or a long callback */
        unsigned eg = (unsigned)(now - last_events);
        last_events = now;
        if (!quitting) {
            if (eg > stats->max_events_gap_ms) {
                stats->max_events_gap_ms = eg;
                stats->max_events_gap_at = wall_ms();
            }
            win_max(&stats->win_events_gap_ms, eg);
        }
        if (cfg.tick && !lp->ring && now - last_tick >= 100) {
            cfg.tick(user);
            last_tick = now;
        }
        pthread_mutex_lock(&lp->mu);
        /* vendor era (pinnacle_analog.c / pinnacle_stream.c): INTERRUPTED is no error, anything else is */
        if (marvin_hw_usb_events_failed(rc, NULL) && !lp->error) {
            marvin_logf(MARVIN_LOG_ERROR, "fpkt: libusb event handling failed: %s\n", libusb_error_name(rc));
            lp->error = 1;
            lp->quit = 1;
        }
    }
    for (unsigned i = 0; i < n; i++)
        if (xs[i].t)
            libusb_free_transfer(xs[i].t);
    if (st == MARVIN_HW_OK && lp->error)
        st = MARVIN_HW_ERR_USB_TRANSFER;
    if (stats->raw_io)
        for (unsigned e = 0; e < 2; e++)
            if (want[e])
                set_raw_io(f->dev, marvin_hw_fpkt_ep_addr(e), 0, 0);
    if (!cfg.no_boost)
        marvin_thread_unboost(&boost);
    /* the worker delivers what is left, then ends; the late completions of a stuck exit (if any) go to
     * dead_stats and are not delivered (the ring is gone with the loop's state below) */
    marvin_usbring_t *ring = lp->ring;
    if (lp->worker_running) {
        lp->producer_done = 1;
        pthread_mutex_unlock(&lp->mu);
        marvin_usbring_wake(ring);
        pthread_join(lp->worker, NULL);
        pthread_mutex_lock(&lp->mu);
        marvin_usbring_stats_t rs;
        marvin_usbring_stats(ring, &rs);
        stats->ring_max_used = rs.max_used;
        stats->ring_max_put_us = rs.max_put_us;
        stats->ring_max_put_wait_us = rs.max_put_wait_us;
    }
    if (!stats->stuck_transfers) {   /* else leaked: a late completion still finds its xfer_t and loop_t */
        pthread_mutex_unlock(&lp->mu);
        pthread_mutex_destroy(&lp->mu);
        marvin_hw_ep1_unref(lp->ep1);
        marvin_usbring_free(ring);
        free(xs);
        free(lp);
    } else {
        lp->quit = 1;
        lp->ring = NULL;
        lp->stats = &lp->dead_stats;
        pthread_mutex_unlock(&lp->mu);
        marvin_usbring_free(ring);
    }
    return st;
}
