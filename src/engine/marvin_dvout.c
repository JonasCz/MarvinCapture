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

/* DV / HDV playout and the virtual deck over the dvout image (marvin_dvout.h; docs/reference/fpga-dv.md#the-dvout-image;
 * the start / stop steps 1-6 followed here: docs/reference/host-1394.md#isochronous-transmit-host-side). Hardware-proven in round 13 (500 / 510 / 700 -> 500 / Deluxe).
 *
 * Pieces (all existing, none duplicated):
 *   - the tape, deck, AV/C target and packetizer: pout_session (transport-free) with pout_tape / pout_deck /
 *     pout_avc / pout_cip;
 *   - the 1394 link: the tunnel transport over our FX2 firmware's I2C ops (p1394_tunnel_i2c_fx2fw) with
 *     the dvout event drain (p1394_tunnel_io_i2c), the AV/C unit directory in the config ROM;
 *   - the virtual deck's 1394 target side: pout_tun_link (plugs, FCP, AV/C answers);
 *   - the OUT records: marvin_itrec (packets, the underrun template, chunks alternating EP 0x02 / 0x06);
 *   - the IT engine control: p1394_tunnel_dvout_it_off / _setup, p1394_tunnel_it_start / _stop / _status.
 *
 * Threads (pout_runner.h):
 *   - the pump thread (the caller's) serves the link: pout_tun_link_pump every ~1 ms (the I2C event
 *     drain, AV/C answers, plug locks), so a controller's FCP command is read within a few ms whatever the
 *     stream does (the AV/C deadline is 100 ms). After each pump it publishes what the producer needs of
 *     the link (x->pub: the connection, its channel and speed, the bus resets, the controller), and once a
 *     second it reads the IT status registers and reports (status lines, progress);
 *   - the producer thread runs the session: deck steps, tape reads, packetizing, the OUT records
 *     (marvin_itrec), the IT reset / start / stop. While it streams it never takes the link lock: it reads
 *     x->pub. (Round 13: it took the link lock once a period and blocked behind the FCP answer of an AV/C
 *     STOP for ~60 ms, longer than the ~49 ms of DV queued ahead: ~90 underruns while frames were queued.)
 *     It takes the link lock only for the IT reset / start / stop and a bus reset's re-scan;
 *   - the writer thread owns the bulk OUT transfers (EP 0x02 / 0x06) and handles libusb events; it
 *     shares only the chunk queue (x->mu + x->cv) with the producer.
 * Back-pressure: the FPGA reads OUT data only as its ring frees (one packet per bus cycle), the FX2
 * then NAKs, the transfers stay pending, the queue fills and the producer waits in the chunk callback:
 * that paces the session at the stream rate. It waits without the link lock.
 * Locks: the LINK lock (pout_runner_link_enter / _leave: fdo_link_enter here) around every use of the
 * tunnel / I2C (marvin_hw_1394_t, p1394_*, pout_tun_link_*, the fx2fw register reads and writes, the
 * tunnel's counters) from either thread; the pump holds it per pump. The IT run state the pump's
 * per-second poll updates (x->run, x->st, x->ctl) changes only under the link lock: the producer's IT
 * start sets x->polling inside it, its IT stop takes the last counters and clears x->polling inside it,
 * so the pump polls exactly while a context runs. The PUB lock (x->pmu) around x->pub. The DECK lock (the
 * session's cfg.deck_lock) around the deck: the AV/C callback and the status line (pump thread, inside
 * the link lock) and the producer's hooks that look at the deck. Order: link, then deck, then pub.
 * x->fatal / x->discard and the IT state (armed, started) belong to the producer; the pump thread
 * reports a failure through pout_runner_pump_failed, which the producer's failed hook turns into
 * fdo_fatal. */

#include "marvin_dvout.h"

#include "marvin_itrec.h"
#include "marvin_log.h"
#include "marvin_hw_mode.h"
#include "marvin_thread_boost.h"
#include "marvin_hw_winusb.h"
#include "marvin_hw_1394.h"
#include "marvin_hw_fpkt.h"
#include "fx2fw_proto.h"
#include "p1394_transport.h"
#include "p1394_transport_tunnel.h"
#include "p1394_transport_i2c_fx2fw.h"
#include "pout_avc.h"
#include "pout_cip.h"
#include "pout_deck.h"
#include "pout_out.h"
#include "pout_runner.h"
#include "pout_script.h"
#include "pout_session.h"
#include "pout_tape.h"
#include "pout_tun_link.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#define FDO_CHUNK_PACKETS  MARVIN_ITREC_DEF_CHUNK                 /* 32 x 512 = 16 KB (reg 61 = 1f) */
#define FDO_CHUNK_BYTES    ((size_t)FDO_CHUNK_PACKETS * MARVIN_ITREC_PACKET)
#define FDO_XFERS_MAX      64u     /* bulk OUT transfers in flight per endpoint: marvin_hw_mode_usbq's dvout row (57: ~500 ms
                                    * of DV over both, as the capture queues), at most this many */
#define FDO_PREFILL        12u     /* the context is started with this many chunks in (~50 ms of DV); the rest of the queue
                                    * fills while S comes up and the stream runs: a start does not wait for 500 ms of data */
#define FDO_XFERS_STALL    1u      /* with --stall-ms: less queued, so a pause reaches the FPGA's ring */
#define FDO_QUEUE          2u      /* chunks waiting per endpoint behind the transfers */
#define FDO_XFER_TIMEOUT   3000u   /* ms; a bulk OUT transfer not accepted by then: fatal */
#define FDO_STUCK_MS       3000u   /* the producer waited this long for queue room: fatal */
#define FDO_LEAD_CYCLES    2000u   /* S = cycle timer + this (250 ms) */
#define FDO_LATE_RETRIES   3       /* late starts tried again, each with a longer lead */
#define FDO_DRAIN_MS       3000u   /* stop: wait this long for the queued OUT data to go out */
#define FDO_RING_MS        500u    /* stop: then this long for the ring to empty */
#define FDO_IT_CTX         0u      /* the OHCI IT context used */
#define FDO_FCP_BATCH      5u      /* FCP batching (default on): queue-port entries per I2C write (our firmware: 61 bytes) */
#define FDO_NO_WB_MS       500u    /* no IT status writeback this long after the start: see fdo_check_no_status */
#define FDO_REG_EV_FILL    0x9d    /* event drain: committed bytes waiting (saturated at 255) */
#define FDO_REG_PCI_STATUS 0x3c    /* 3c-3f: 3c fault / arbiter, 3d target retries, 3e writes, 3f reads */

/* ------------------------------------------------------------------ small helpers */

static uint64_t fdo_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void fdo_sleep_ms(unsigned ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static const char *fdo_speed_name(unsigned sp)
{
    return sp == 0 ? "S100" : sp == 1 ? "S200" : sp == 2 ? "S400" : "S?";
}

/* image register access through our firmware's I2C op (slave 0xf0) */
static int fdo_rd(marvin_hw_fx2fw_t *c, uint8_t reg, uint8_t *v, int n)
{
    return marvin_hw_fx2fw_i2c_read(c, MARVIN_HW_FPKT_I2C, &reg, 1, v, n) == MARVIN_HW_FX2FW_OK ? 0 : -1;
}

static int fdo_wr(marvin_hw_fx2fw_t *c, uint8_t reg, uint8_t v)
{
    uint8_t b[2] = { reg, v };
    int acked = 0;
    return marvin_hw_fx2fw_i2c_write(c, MARVIN_HW_FPKT_I2C, b, 2, &acked) == MARVIN_HW_FX2FW_OK && acked == 2 ? 0 : -1;
}

/* ------------------------------------------------------------------ state */

typedef struct fdo fdo_t;

typedef struct {
    fdo_t *x;
    struct libusb_transfer *t;
    uint8_t *buf;
    int e;                       /* 0 EP 0x02, 1 EP 0x06 */
    int busy;
    unsigned cyc;                /* bus cycles (packets) in it */
} fdo_xfer_t;

/* one IT run (reset .. stop): the FPGA's counters are cleared by each IT reset */
typedef struct {
    uint64_t data, empties, under, skipped;
    uint64_t under_live;         /* underruns while host data was still in the ring (the end's tail excluded) */
    uint32_t first_wb;
    unsigned wb_bad_max;
    int cycle_match;
    uint32_t s;
    uint64_t t_start;            /* ms, the context started (0: not yet) */
    uint64_t under_seen;         /* underruns at the previous per-second check */
    int wb_bad_said;             /* bad writebacks reported so far */
} fdo_run_t;

struct fdo {
    const marvin_dvout_host_t *h;
    const marvin_dvout_opts_t *o;
    marvin_hw_fx2fw_t *c;

    /* tape, deck, session */
    pout_tape_t *tape;
    pout_script_t sc;
    pout_session_t *sess;
    pout_runner_t *rn;           /* the producer thread + the link pump; its locks */
    pout_avc_t avc;
    pout_out_t out;
    int mixed;
    int played;                  /* the deck was seen in PLAY */
    int deck_play_sent;          /* --play done */
    const char *end_reason;

    /* 1394 */
    marvin_hw_1394_t l;
    p1394_tunnel_t t;
    p1394_tunnel_i2c_io_t s;
    int link_up;
    pout_tun_link_t *k;
    unsigned resets_seen;
    int local_ch;                /* -1: none */
    unsigned avc_seen;
    int controller;

    /* OUT records */
    marvin_itrec_writer_t w;
    int w_ok;
    int need_template;

    /* the writer thread and the queue */
    pthread_t wt;
    int wt_started;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint8_t *q[2][FDO_QUEUE];
    unsigned qcyc[2][FDO_QUEUE];  /* bus cycles (packets) in the chunk */
    unsigned cyc_out, cyc_max;    /* cycles queued and in flight; the producer waits above cyc_max: bytes alone do not
                                   * bound the time (a chunk of blank tape is 157 ms, one of DV 4.4 ms) */
    uint64_t cyc_seen;            /* the writer's packet count at the last chunk (producer) */
    unsigned qh[2], qn[2];
    fdo_xfer_t xf[2][FDO_XFERS_MAX];
    unsigned nx;
    unsigned prefill;            /* chunks of this run handed to the queue (producer) */
    unsigned inflight;
    int wquit, cancelling;
    int wdead;                   /* the writer thread ended on an event-handling error */
    int gone;                    /* ... LIBUSB_ERROR_NO_DEVICE: the unit was unplugged */
    int stuck;                   /* OUT transfers that never completed: x is not freed (their callback) */
    int werr;
    char werr_msg[160];
    uint64_t sent[2];
    uint64_t next_stall, stall_until;
    unsigned long stalls;
    int writer_live;             /* the writer may submit (armed and started, or prefill) */

    /* IT */
    int armed;                   /* IT reset and set up; chunks accepted */
    int start_tried, started;
    int discard;                 /* chunks dropped: a restart or a failure is under way */
    int restart_pending;
    int late;
    uint32_t s_cycle;            /* S of the current run */
    unsigned ch, sp;
    unsigned long it_starts;
    uint64_t t_first_play;       /* first successful start (for --secs) */
    uint64_t t_serve;            /* the first serve-loop check (--secs when no PLAY ever came) */
    fdo_run_t run, tot;
    unsigned runs, runs_cm, runs_first_ok, runs_first_bad, runs_no_wb;
    int framing, framing_code, overrun;
    uint32_t ctl;
    marvin_itrec_status_t st;
    int have_st;
    int no_status;               /* the FW3226 writes no IT status (fdo_check_no_status) */
    int polling;                 /* the pump's per-second poll may read the IT status (changes under the link lock) */

    /* published by the pump thread after each pump (x->pmu): what the producer needs of the link */
    pthread_mutex_t pmu;
    struct {
        int tx;                  /* oPCR[0] connected (or the local connection) */
        unsigned ch, sp;
        unsigned resets;         /* bus resets seen by the link */
        int controller;          /* AV/C controller node, -1 none */
        char deck[160];          /* the session's last status line (hk_status) */
    } pub;
    uint64_t t_status;           /* the pump's last per-second status (ms) */
    char pump_fail[200];         /* a fatal finding of the pump's poll: the pump returns it */
    /* the deck kept running through a bus reset (owner: like a real deck): what it played meanwhile */
    int64_t reset_pos;           /* deck position when the reset was seen, -1 none pending */
    uint64_t frames_skipped;
    unsigned bus_resets_start;
    pout_tun_link_stats_t last_ls;   /* the link's counters at the last report (the final one comes after link down) */
    int have_ls;   /* the link's bus resets when the deck went on the bus */
    marvin_dvout_state_t state;

    /* failures */
    int fatal;
    char fatal_msg[200];
};

static void say_v(fdo_t *x, int status, const char *fmt, va_list ap)
{
    if (!x->h->print)
        return;
    char b[1400];
    vsnprintf(b, sizeof(b), fmt, ap);
    x->h->print(x->h->user, status, b);
}

/* a line of the report */
static void say(fdo_t *x, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    say_v(x, 0, fmt, ap);
    va_end(ap);
}

/* a line of the per-second status */
static void say_st(fdo_t *x, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    say_v(x, 1, fmt, ap);
    va_end(ap);
}

void marvin_dvout_opts_default(marvin_dvout_opts_t *o)
{
    memset(o, 0, sizeof(*o));
    o->channel = -1;
}

static void fdo_fatal(fdo_t *x, const char *msg)
{
    if (!x->fatal) {
        x->fatal = 1;
        snprintf(x->fatal_msg, sizeof(x->fatal_msg), "%s", msg);
        say(x, "fw-dv-out: FATAL: %s\n", msg);
    }
    x->discard = 1;
}

static int fdo_stopped(const fdo_t *x)
{
    return x->h->stop && *x->h->stop;
}

/* The link lock (see Threads above): every tunnel / I2C use from either thread. Not recursive. Before
 * the runner exists (set-up) and after it is gone there is only one thread: no-ops. */
static void fdo_link_enter(fdo_t *x)
{
    if (x->rn)
        pout_runner_link_enter(x->rn);
}

static void fdo_link_leave(fdo_t *x)
{
    if (x->rn)
        pout_runner_link_leave(x->rn);
}

static void fdo_deck_enter(fdo_t *x)
{
    if (x->rn)
        pout_runner_deck_enter(x->rn);
}

static void fdo_deck_leave(fdo_t *x)
{
    if (x->rn)
        pout_runner_deck_leave(x->rn);
}

/* ------------------------------------------------------------------ the writer thread */

/* Windows: the WinUSB driver's own timeout on the OUT pipes, so a killed process does not leave the
 * unit "in use" until a replug (vendor era: pinnacle_render.c, 3000 ms). libusb resets the pipe
 * policies at every alt setting change: called after each. No-op elsewhere. */
static void fdo_pipe_timeout(fdo_t *x)
{
    const uint8_t outs[2] = { MARVIN_ITREC_EP_A, MARVIN_ITREC_EP_B };
    marvin_hw_winusb_pipe_timeout(x->h->dev, outs, 2, 3000);
}

static void LIBUSB_CALL fdo_cb(struct libusb_transfer *t)
{
    fdo_xfer_t *xf = t->user_data;
    fdo_t *x = xf->x;
    pthread_mutex_lock(&x->mu);
    x->inflight--;
    xf->busy = 0;
    x->cyc_out -= xf->cyc < x->cyc_out ? xf->cyc : x->cyc_out;
    if (t->status == LIBUSB_TRANSFER_COMPLETED && t->actual_length == t->length) {
        x->sent[xf->e] += (uint64_t)t->length;
    } else {
        x->sent[xf->e] += (uint64_t)t->actual_length;
        if (t->status == LIBUSB_TRANSFER_NO_DEVICE)
            x->gone = 1;
        if (!x->cancelling && !x->werr) {
            x->werr = 1;
            snprintf(x->werr_msg, sizeof(x->werr_msg), "bulk OUT on EP %02x %s (%d of %d bytes)", t->endpoint,
                     t->status == LIBUSB_TRANSFER_TIMED_OUT ? "timed out" : t->status == LIBUSB_TRANSFER_CANCELLED
                     ? "cancelled" : "failed", t->actual_length, t->length);
        }
    }
    pthread_cond_broadcast(&x->cv);
    pthread_mutex_unlock(&x->mu);
}

static void *fdo_writer_main(void *arg)
{
    fdo_t *x = arg;
    libusb_context *ctx = x->h->dev->usb_ctx;
    /* the USB thread: boosted (vendor era: pout_hw_link.c it_sender); it only copies queued chunks */
    marvin_thread_boost_t boost;
    marvin_thread_boost(&boost);
    for (;;) {
        pthread_mutex_lock(&x->mu);
        if (x->wquit && !x->inflight) {
            pthread_mutex_unlock(&x->mu);
            break;
        }
        uint64_t now = fdo_ms();
        if (x->o->stall_ms && x->started && !x->cancelling) {
            if (!x->next_stall)
                x->next_stall = now + 1000;
            if (now >= x->next_stall) {
                x->stall_until = now + x->o->stall_ms;
                x->next_stall = now + 1000;
                x->stalls++;
            }
        }
        if (x->writer_live && !x->wquit && !x->cancelling && !x->werr && now >= x->stall_until) {
            for (unsigned k = 0; k < x->nx; k++)
                for (int e = 0; e < 2; e++) {
                    fdo_xfer_t *xf = &x->xf[e][k];
                    if (xf->busy || !x->qn[e])
                        continue;
                    memcpy(xf->buf, x->q[e][x->qh[e]], FDO_CHUNK_BYTES);
                    xf->cyc = x->qcyc[e][x->qh[e]];
                    x->qh[e] = (x->qh[e] + 1) % FDO_QUEUE;
                    x->qn[e]--;
                    libusb_fill_bulk_transfer(xf->t, x->h->dev->handle, e ? MARVIN_ITREC_EP_B : MARVIN_ITREC_EP_A,
                                              xf->buf, (int)FDO_CHUNK_BYTES, fdo_cb, xf, FDO_XFER_TIMEOUT);
                    int rc = libusb_submit_transfer(xf->t);
                    if (rc == 0) {
                        xf->busy = 1;
                        x->inflight++;
                    } else if (!x->werr) {
                        if (rc == LIBUSB_ERROR_NO_DEVICE)
                            x->gone = 1;
                        x->werr = 1;
                        snprintf(x->werr_msg, sizeof(x->werr_msg), "bulk OUT submit on EP %02x: %s",
                                 e ? MARVIN_ITREC_EP_B : MARVIN_ITREC_EP_A, libusb_error_name(rc));
                    }
                    pthread_cond_broadcast(&x->cv);
                }
        }
        pthread_mutex_unlock(&x->mu);
        struct timeval tv = { 0, 2000 };
        int rc = libusb_handle_events_timeout_completed(ctx, &tv, NULL);
        int gone = 0;
        if (marvin_hw_usb_events_failed(rc, &gone)) {
            /* nothing completes any more: the output has failed (the producer stops on werr); the
             * transfers still in flight are left to libusb at the end (fdo_writer_end) */
            pthread_mutex_lock(&x->mu);
            if (!x->werr) {
                x->werr = 1;
                snprintf(x->werr_msg, sizeof(x->werr_msg), "%s: USB event handling failed (%s)",
                         gone ? "the unit was unplugged" : "the OUT stream stopped", libusb_error_name(rc));
            }
            x->wdead = 1;
            if (gone)
                x->gone = 1;
            pthread_cond_broadcast(&x->cv);
            pthread_mutex_unlock(&x->mu);
            break;
        }
    }
    marvin_thread_unboost(&boost);
    return NULL;
}

static void fdo_abs_time(struct timespec *ts, unsigned ms)
{
    struct timeval now;
    gettimeofday(&now, NULL);
    long ns = (long)now.tv_usec * 1000L + (long)(ms % 1000) * 1000000L;
    ts->tv_sec = now.tv_sec + (time_t)(ms / 1000) + (time_t)(ns / 1000000000L);
    ts->tv_nsec = ns % 1000000000L;
}

/* Cancels whatever is in flight and empties the queue (main thread). Bounded. */
static void fdo_cancel_out(fdo_t *x)
{
    pthread_mutex_lock(&x->mu);
    x->cancelling = 1;
    x->writer_live = 0;
    struct libusb_transfer *list[2 * FDO_XFERS_MAX];
    unsigned n = 0;
    for (int e = 0; e < 2; e++)
        for (unsigned k = 0; k < x->nx; k++)
            if (x->xf[e][k].busy)
                list[n++] = x->xf[e][k].t;
    pthread_mutex_unlock(&x->mu);
    for (unsigned i = 0; i < n; i++)
        libusb_cancel_transfer(list[i]);
    uint64_t t0 = fdo_ms();
    pthread_mutex_lock(&x->mu);
    while (x->inflight && fdo_ms() - t0 < 2000) {
        struct timespec ts;
        fdo_abs_time(&ts, 10);
        pthread_cond_timedwait(&x->cv, &x->mu, &ts);
    }
    if (x->inflight)
        say(x, "fw-dv-out: %u bulk OUT transfer(s) did not complete after their cancellation\n", x->inflight);
    x->qn[0] = x->qn[1] = 0;
    x->qh[0] = x->qh[1] = 0;
    x->cyc_out = 0;
    x->cancelling = 0;
    x->stall_until = 0;
    x->next_stall = 0;
    pthread_mutex_unlock(&x->mu);
}

/* ------------------------------------------------------------------ IT status */

static void fdo_fold_errors(fdo_t *x, const marvin_itrec_status_t *st)
{
    if (st->framing_error) {
        if (!x->framing)
            say(x, "fw-dv-out: FRAMING ERROR in the OUT records (code %d: 1 magic, 2 sequence, 3 packet length)\n",
                   st->err_code);
        x->framing = 1;
        x->framing_code = st->err_code;
    }
    if (st->block_overrun) {
        if (!x->overrun)
            say(x, "fw-dv-out: BLOCK OVERRUN (a descriptor block assigned while still in flight)\n");
        x->overrun = 1;
    }
}

/* Registers 60-81 + ContextControl; widens the 16-bit counters of this run. The caller holds the link
 * lock (x->run / x->st / x->ctl change only under it). 0 or -1. */
static int fdo_poll_locked(fdo_t *x)
{
    uint32_t ctl = 0;
    uint8_t regs[P1394_DVOUT_IT_REGS];
    marvin_itrec_status_t st;
    int rc = p1394_tunnel_it_status(&x->l, &ctl, regs);
    if (rc != 0 || marvin_itrec_status_decode(&st, regs, sizeof(regs)) != 0)
        return -1;
    x->ctl = ctl;
    x->st = st;
    x->have_st = 1;
    fdo_run_t *r = &x->run;
    r->data = marvin_itrec_extend16(r->data, st.data_packets);
    r->empties = marvin_itrec_extend16(r->empties, st.host_empties);
    r->under = marvin_itrec_extend16(r->under, st.underruns);
    r->skipped = marvin_itrec_extend8(r->skipped, (uint8_t)st.skipped);
    if (st.pending || st.ring_free_quadlets < MARVIN_ITREC_RING_BYTES / 4)
        r->under_live = r->under;
    if (st.first_wb && !r->first_wb)
        r->first_wb = st.first_wb;
    if (st.wb_errors > r->wb_bad_max)
        r->wb_bad_max = st.wb_errors;
    if (r->wb_bad_max > (unsigned)r->wb_bad_said) {
        /* the HDL frees ring space only on writebacks with event ack_complete (0x11) */
        say(x, "fw-dv-out: IT status writebacks with event != ack_complete: %u (not freed; reg 71)\n", r->wb_bad_max);
        r->wb_bad_said = (int)r->wb_bad_max;
    }
    fdo_fold_errors(x, &st);
    return 0;
}

/* Open question 3 of the phase 3 doc: the HDL frees ring space only on the FW3226's IT status
 * writebacks. If the chip writes none, the ring fills (66-67 = 0) with blocks assigned (68-69 > 0),
 * every later block is an underrun (6c-6d rising), the free pointer (65 b7:4) never moves and no
 * first data writeback comes (78 b0 = 0). Checked once a second (the pump's poll) after the context ran
 * FDO_NO_WB_MS; fatal: 1 with the reason in x->pump_fail (the pump fails, the run stops, non-zero exit). */
static int fdo_check_no_status(fdo_t *x)
{
    fdo_run_t *r = &x->run;
    const marvin_itrec_status_t *st = &x->st;
    int rising = r->under > r->under_seen;
    r->under_seen = r->under;
    if (!r->t_start || fdo_ms() - r->t_start < FDO_NO_WB_MS || x->no_status)
        return 0;
    if (r->first_wb || st->first_wb || st->next_free != 0 || !r->data || !rising ||
        st->ring_free_quadlets >= MARVIN_ITREC_PACKET / 4)
        return 0;
    x->no_status = 1;
    say(x, "fw-dv-out: ring free %u q (66-67), data blocks %llu (68-69), underruns %llu and rising (6c-6d), free "
           "pointer %u (65 b7:4), no first data writeback (78 b0 = 0), blocks in flight %u (81, saturates at 31), %llu ms after the start\n",
           st->ring_free_quadlets, (unsigned long long)r->data, (unsigned long long)r->under, st->next_free,
           st->in_flight, (unsigned long long)(fdo_ms() - r->t_start));
    snprintf(x->pump_fail, sizeof(x->pump_fail), "the FW3226 writes no IT status: see phase3 doc open question 3");
    return 1;
}

static void fdo_progress(fdo_t *x, const pout_tun_link_stats_t *ls)
{
    if (ls)
        x->last_ls = *ls, x->have_ls = 1;
    else if (x->have_ls)
        ls = &x->last_ls;
    if (!x->h->progress)
        return;
    marvin_dvout_progress_t p;
    memset(&p, 0, sizeof(p));
    p.state = x->state;
    pthread_mutex_lock(&x->pmu);
    snprintf(p.deck, sizeof(p.deck), "%s", x->pub.deck);
    p.controller = x->pub.controller;
    p.channel = x->pub.ch;
    p.bus_resets = x->pub.resets;
    p.underruns = x->tot.under;
    p.underruns_frames = x->tot.under_live;
    pthread_mutex_unlock(&x->pmu);
    p.frames_sent = x->sess ? pout_session_frames_sent(x->sess) : 0;
    pthread_mutex_lock(&x->mu);
    p.unplugged = x->gone;
    pthread_mutex_unlock(&x->mu);
    p.frames_skipped_resets = x->frames_skipped;
    if (ls) {
        p.fcp_commands = ls->fcp_commands;
        p.fcp_over_budget = ls->lat_over_budget;
        p.fcp_max_ms = ls->lat_max_ms;
        p.fcp_avg_ms = ls->lat_count ? (unsigned)(ls->lat_sum_ms / ls->lat_count) : 0;
    }
    if (x->polling) {                     /* the run's own counters: the link lock is held */
        p.underruns += x->run.under;
        p.underruns_frames += x->run.under_live;
    }
    x->h->progress(x->h->user, &p);
}

/* Once a second on the pump thread, link lock held: the deck line, the link side (the AV/C latency, the
 * event drain's fill (9d) and the PCI target retries (3d: they count up while the event FIFO is full, which
 * may stall IT)) and, while a context runs, the IT status. -1: fatal (x->pump_fail). */
static int fdo_status_locked(fdo_t *x)
{
    char deck[160];
    pthread_mutex_lock(&x->pmu);
    snprintf(deck, sizeof(deck), "%s", x->pub.deck);
    pthread_mutex_unlock(&x->pmu);
    if (deck[0])
        say_st(x, "fw-dv-out: deck %s\n", deck);
    pout_tun_link_stats_t ls;
    uint8_t ev = 0, pst[4] = { 0 };
    pout_tun_link_stats(x->k, &ls);
    int tx = pout_tun_link_tx(x->k, NULL, NULL);
    int ev_ok = fdo_rd(x->c, FDO_REG_EV_FILL, &ev, 1) == 0;
    int pst_ok = fdo_rd(x->c, FDO_REG_PCI_STATUS, pst, 4) == 0;
    unsigned long d_bytes = x->s.drain_bytes, d_rec = x->s.drain_records, d_gaps = x->s.drain_gaps;
    char evs[16] = "??", trs[16] = "??", lat[160];
    if (ev_ok)
        snprintf(evs, sizeof(evs), "%u", ev);
    if (pst_ok)
        snprintf(trs, sizeof(trs), "%u", pst[1]);
    snprintf(lat, sizeof(lat), "AV/C %lu (last %u, max %u, avg %llu ms; wr max %u ms; over budget %lu)",
             ls.fcp_commands, ls.lat_last_ms, ls.lat_max_ms,
             ls.lat_count ? (unsigned long long)(ls.lat_sum_ms / ls.lat_count) : 0ull, ls.wr_max_ms,
             ls.lat_over_budget);
    int fatal = 0;
    if (!x->polling) {
        say_st(x, "fw-dv-out: IT off (%s) | drain %lu B %lu rec %lu gaps, ev %s, target retries %s | %s\n",
            tx ? "connecting" : "no connection on oPCR[0]", d_bytes, d_rec, d_gaps, evs, trs, lat);
    } else if (fdo_poll_locked(x) != 0) {
        say_st(x, "fw-dv-out: IT status read FAILED | ev %s, target retries %s | %s\n", evs, trs, lat);
    } else {
        fatal = fdo_check_no_status(x);
        const marvin_itrec_status_t *st = &x->st;
        const fdo_run_t *r = &x->run;
        char first[64] = "none yet";
        if (r->first_wb)
            snprintf(first, sizeof(first), "cycle %u.%04u%s", marvin_itrec_wb_sec3(r->first_wb),
                     marvin_itrec_wb_cycle(r->first_wb),
                     !r->cycle_match ? "" : marvin_itrec_wb_is_cycle(r->first_wb, r->s) ? " = S" : " != S");
        pthread_mutex_lock(&x->mu);
        uint64_t sent = x->sent[0] + x->sent[1];
        unsigned long stalls = x->stalls;
        pthread_mutex_unlock(&x->mu);
        say_st(x, "fw-dv-out: IT data %llu, host empties %llu, underruns %llu (%llu while data was queued), debt %u, "
               "skipped %llu, blocks asg %u free %u (bad wb %u, odd %u), first %s (S %u.%04u), ring free %u q, in flight %u | "
               "host %llu data pk, %llu empty pk, %llu KB, stalls %lu | drain %lu B %lu rec %lu gaps, ev %s, target "
               "retries %s | %s | ctx %08x%s%s%s evcode %02x%s%s\n",
            (unsigned long long)r->data, (unsigned long long)r->empties, (unsigned long long)r->under,
            (unsigned long long)r->under_live, st->debt, (unsigned long long)r->skipped, st->next_assign, st->next_free,
            st->wb_errors, st->odd_fetches, first, (r->s / 8000u) & 7u, r->s % 8000u, st->ring_free_quadlets,
            st->in_flight, (unsigned long long)x->w.data_packets, (unsigned long long)x->w.empty_packets,
            (unsigned long long)(sent / 1024u), stalls, d_bytes, d_rec, d_gaps, evs, trs, lat, x->ctl,
            (x->ctl & P1394_IT_CTX_RUN) ? " run" : "", (x->ctl & P1394_IT_CTX_ACTIVE) ? " active" : "",
            (x->ctl & P1394_IT_CTX_DEAD) ? " DEAD" : "", P1394_IT_CTX_EVENT(x->ctl),
            st->framing_error ? " FRAMING" : "", st->block_overrun ? " OVERRUN" : "");
        if (!fatal && (x->ctl & P1394_IT_CTX_DEAD)) {
            snprintf(x->pump_fail, sizeof(x->pump_fail), "the IT context is dead (ContextControl dead bit)");
            fatal = 1;
        }
    }
    fdo_progress(x, &ls);
    return fatal ? -1 : 0;
}

/* ------------------------------------------------------------------ IT reset / start / stop */

/* Step 2: 60 = 00, alt 2 again through alt 3 (FIFORESET: the OUT packets the FX2 still holds from the previous
 * run are gone; see marvin_hw_reselect_alt), 61-63, 60 = on.
 * Register 60 (and its b4, IT writebacks forwarded as events) must only change with the IT context
 * stopped: this is the only place the tool writes it apart from the stop sequence
 * (p1394_tunnel_it_stop: ContextControlClear run, wait !active, then 60 = 00) and the tear-down
 * (fdo_link_down, also only with the context stopped). Refused while the context runs. */
static int fdo_it_reset(fdo_t *x, unsigned ch, unsigned sp)
{
    p1394_tunnel_dvout_it_cfg_t c;
    p1394_tunnel_dvout_it_cfg_default(&c);
    c.control = (uint8_t)(P1394_DVOUT_IT_ON | (x->o->no_debt ? 0 : P1394_DVOUT_IT_REPAY) |
                          (x->o->zero_len ? P1394_DVOUT_IT_ZERO_LEN : 0));
    c.chunk_packets = FDO_CHUNK_PACKETS;
    c.channel = ch;
    c.tag = 1;
    c.speed = sp;
    const char *fail = NULL;
    char m[96];
    fdo_link_enter(x);
    if (x->t.it_running) {
        fail = "internal: IT reset (register 60) refused: the IT context still runs";
    } else if (p1394_tunnel_dvout_it_off(&x->l) != 0) {
        fail = "IT reset (60 = 00) failed";
    } else {
        int rc = marvin_hw_reselect_alt(x->h->dev->handle, 2);
        if (!rc)
            fdo_pipe_timeout(x);
        if (rc) {
            snprintf(m, sizeof(m), "SET_INTERFACE 3 / 2 after the IT reset: %s", libusb_error_name(rc));
            fail = m;
        } else if (p1394_tunnel_dvout_it_setup(&x->l, &c) != 0) {
            fail = "IT set-up (registers 60-63) failed";
        }
    }
    fdo_link_leave(x);
    if (fail) {
        fdo_fatal(x, fail);
        return -1;
    }
    marvin_itrec_reset(&x->w);
    pthread_mutex_lock(&x->mu);
    x->qn[0] = x->qn[1] = 0;
    x->qh[0] = x->qh[1] = 0;
    x->cyc_out = 0;
    x->cyc_seen = 0;
    x->writer_live = 1;
    x->stall_until = 0;
    x->next_stall = 0;
    pthread_mutex_unlock(&x->mu);
    memset(&x->run, 0, sizeof(x->run));
    x->ch = ch;
    x->sp = sp;
    x->armed = 1;
    x->start_tried = x->started = 0;
    x->prefill = 0;
    x->discard = 0;
    x->need_template = 1;
    say(x, "fw-dv-out: step 3: IT reset: 60 = 00, alt 3 and 2 (FIFO reset), 61 = %02x, 62 = %02x (tag 1, channel %u), "
           "63 = %02x (%s), 60 = %02x (on%s%s)\n", FDO_CHUNK_PACKETS - 1, 0x40 | ch, ch, sp, fdo_speed_name(sp),
           c.control, x->o->no_debt ? "" : ", debt repay", x->o->zero_len ? ", zero-length underruns" : "");
    return 0;
}

/* Step 4: called once the prefill is in (the producer would wait for room). */
static void fdo_try_start(fdo_t *x)
{
    x->start_tried = 1;
    int32_t cm = x->o->no_cycle_match ? -1 : (int32_t)x->s_cycle;
    uint32_t before = 0, after = 0;
    fdo_link_enter(x);
    p1394_tunnel_cycle_timer(&x->l, NULL, &before);
    int r = p1394_tunnel_it_start(&x->l, FDO_IT_CTX, cm);
    p1394_tunnel_cycle_timer(&x->l, NULL, &after);
    uint32_t ctl_read = x->t.it_ctl_read;
    char stepm[80];
    snprintf(stepm, sizeof(stepm), "%s", x->l.step ? x->l.step : "");
    if (r == 0) {
        x->run.t_start = fdo_ms();
        x->polling = 1;                     /* the pump's per-second poll from now (link lock held) */
    }
    fdo_link_leave(x);
    x->it_starts++;
    pthread_mutex_lock(&x->mu);
    unsigned qd = x->qn[0] + x->qn[1], inf = x->inflight;
    pthread_mutex_unlock(&x->mu);
    say(x, "fw-dv-out: step 4: prefill in (%u transfers in flight, %u chunks queued, %llu packets written); IT context "
           "%u start %s: ContextControl %08x, cycle timer %u.%04u -> %u.%04u, S %s%u.%04u\n", inf, qd,
           (unsigned long long)x->w.packets, FDO_IT_CTX, r == 0 ? "ok" : r == 1 ? "LATE" : "FAILED", ctl_read,
           before / 8000u, before % 8000u, after / 8000u, after % 8000u, cm < 0 ? "(no cycle match) " : "",
           x->s_cycle / 8000u, x->s_cycle % 8000u);
    if (r == 0) {
        x->started = 1;
        x->state = MARVIN_DVOUT_ST_TRANSMITTING;
        if (!x->t_first_play)
            x->t_first_play = fdo_ms();
        return;
    }
    if (r == 1) {
        x->late++;
        if (x->late > FDO_LATE_RETRIES) {
            fdo_fatal(x, "the IT start was late again and again (cycle timer past S)");
            return;
        }
        say(x, "fw-dv-out: late start %d of %d: stop, IT reset, again with a later S\n", x->late, FDO_LATE_RETRIES);
        x->restart_pending = 1;
        x->discard = 1;
        return;
    }
    char m[128];
    snprintf(m, sizeof(m), "IT start failed (%s, ContextControl %08x)", stepm, ctl_read);
    fdo_fatal(x, m);
}

/* Step 6. drain: let what is queued go out first (end of files, --secs, disconnect). */
static void fdo_it_stop(fdo_t *x, int drain)
{
    if (!x->armed)
        return;
    if (drain && !x->discard && !x->fatal && !fdo_stopped(x)) {
        marvin_itrec_flush(&x->w);           /* pads the last chunk; may wait for room (and start) */
        if (!x->started && !x->start_tried && !x->discard)
            fdo_try_start(x);
        if (x->started) {
            uint64_t t0 = fdo_ms();
            pthread_mutex_lock(&x->mu);
            while ((x->qn[0] || x->qn[1] || x->inflight) && !x->werr && fdo_ms() - t0 < FDO_DRAIN_MS) {
                struct timespec ts;
                fdo_abs_time(&ts, 10);
                pthread_cond_timedwait(&x->cv, &x->mu, &ts);
            }
            int left = x->qn[0] || x->qn[1] || x->inflight;
            pthread_mutex_unlock(&x->mu);
            if (left)
                say(x, "fw-dv-out: stop: queued OUT data did not go out within %u ms\n", FDO_DRAIN_MS);
            t0 = fdo_ms();
            while (fdo_ms() - t0 < FDO_RING_MS) {
                fdo_link_enter(x);
                int busy = fdo_poll_locked(x) == 0 &&
                           (x->st.pending || x->st.ring_free_quadlets < MARVIN_ITREC_RING_BYTES / 4);
                fdo_link_leave(x);
                if (!busy)
                    break;
                fdo_sleep_ms(5);
            }
        }
    }
    /* the last counters before 60 = 00 clears them; the pump's poll ends in the same hold of the link lock */
    fdo_link_enter(x);
    int have = fdo_poll_locked(x) == 0;
    x->polling = 0;
    int sr = p1394_tunnel_it_stop(&x->l);   /* run cleared, !active, then 60 = 00 */
    fdo_link_leave(x);
    if (x->state == MARVIN_DVOUT_ST_TRANSMITTING)
        x->state = MARVIN_DVOUT_ST_SERVING;
    fdo_cancel_out(x);
    fdo_run_t *r = &x->run;
    say(x, "fw-dv-out: step 6: IT stop %s (context stopped, 60 = 00)%s; run: data %llu, host empties %llu, underruns "
           "%llu (%llu while data was queued), skipped %llu, writebacks bad %u\n", sr ? "FAILED" : "ok",
           have ? "" : ", last status read FAILED", (unsigned long long)r->data, (unsigned long long)r->empties,
           (unsigned long long)r->under, (unsigned long long)r->under_live, (unsigned long long)r->skipped,
           r->wb_bad_max);
    if (x->started) {
        x->runs++;
        if (r->cycle_match) {
            x->runs_cm++;
            if (!r->first_wb) {
                x->runs_no_wb++;
                say(x, "fw-dv-out: run: no data writeback came (first-packet cycle unknown)\n");
            } else if (marvin_itrec_wb_is_cycle(r->first_wb, r->s)) {
                x->runs_first_ok++;
                say(x, "fw-dv-out: run: first data writeback at cycle %u.%04u = S (cycle match exact)\n",
                       marvin_itrec_wb_sec3(r->first_wb), marvin_itrec_wb_cycle(r->first_wb));
            } else {
                x->runs_first_bad++;
                say(x, "fw-dv-out: run: first data writeback at cycle %u.%04u, S was %u.%04u (seconds mod 8): NOT S\n",
                       marvin_itrec_wb_sec3(r->first_wb), marvin_itrec_wb_cycle(r->first_wb), (r->s / 8000u) & 7u,
                       r->s % 8000u);
            }
        }
        pthread_mutex_lock(&x->pmu);      /* x->tot: the pump's progress reads it */
        x->tot.data += r->data;
        x->tot.empties += r->empties;
        x->tot.under += r->under;
        x->tot.under_live += r->under_live;
        x->tot.skipped += r->skipped;
        if (r->wb_bad_max > x->tot.wb_bad_max)
            x->tot.wb_bad_max = r->wb_bad_max;
        pthread_mutex_unlock(&x->pmu);
    }
    x->armed = 0;
    x->started = 0;
    x->start_tried = 0;
    if (sr && !x->fatal)
        fdo_fatal(x, "IT stop failed");
}

/* ------------------------------------------------------------------ the output (pout_out_t) */

/* marvin_itrec's chunk callback (main thread): into the queue; waits for room (back-pressure). The
 * context is started after FDO_PREFILL chunks, or at the first wait (--stall-ms: a short queue). */
static void fdo_on_chunk(void *user, int ep, const uint8_t *data, size_t len)
{
    fdo_t *x = user;
    int e = ep == MARVIN_ITREC_EP_B;
    if (x->discard || !x->armed)
        return;
    if (len != FDO_CHUNK_BYTES) {
        fdo_fatal(x, "internal: OUT chunk of an unexpected size");
        return;
    }
    if (++x->prefill > FDO_PREFILL && !x->started && !x->start_tried) {
        fdo_try_start(x);
        if (x->discard || x->fatal)
            return;
    }
    uint64_t t0 = fdo_ms();
    pthread_mutex_lock(&x->mu);
    while ((x->qn[e] >= FDO_QUEUE || x->cyc_out > x->cyc_max) && !x->werr && !x->discard && !fdo_stopped(x)) {
        if (!x->started && !x->start_tried) {
            pthread_mutex_unlock(&x->mu);
            fdo_try_start(x);
            pthread_mutex_lock(&x->mu);
            t0 = fdo_ms();
            continue;
        }
        if (fdo_ms() - t0 > FDO_STUCK_MS) {
            x->werr = 1;
            snprintf(x->werr_msg, sizeof(x->werr_msg), "the OUT data was not taken for %u ms (does the FPGA read? "
                     "is the context running?)", FDO_STUCK_MS);
            break;
        }
        struct timespec ts;
        fdo_abs_time(&ts, 5);
        pthread_cond_timedwait(&x->cv, &x->mu, &ts);
    }
    if (!x->werr && !x->discard && x->qn[e] < FDO_QUEUE) {
        unsigned at = (x->qh[e] + x->qn[e]) % FDO_QUEUE;
        memcpy(x->q[e][at], data, len);
        x->qcyc[e][at] = (unsigned)(x->w.packets - x->cyc_seen);
        x->cyc_seen = x->w.packets;
        x->cyc_out += x->qcyc[e][at];
        x->qn[e]++;
        pthread_cond_broadcast(&x->cv);
    }
    int werr = x->werr;
    char msg[160];
    snprintf(msg, sizeof(msg), "%s", x->werr_msg);
    pthread_mutex_unlock(&x->mu);
    if (werr)
        fdo_fatal(x, msg);
}

static int out_start(pout_out_t *o)
{
    fdo_t *x = o->priv;
    return x->fatal ? -1 : 0;
}

static int out_packet(pout_out_t *o, const uint8_t *pkt, unsigned len)
{
    fdo_t *x = o->priv;
    if (x->fatal)
        return -1;
    if (x->discard || !x->armed)
        return 0;
    if (x->need_template && len >= MARVIN_ITREC_CIP) {
        uint8_t tpl[MARVIN_ITREC_CIP];
        if (marvin_itrec_cip_template(pkt, len, tpl) != 0 || marvin_itrec_add_template(&x->w, tpl) != 0) {
            fdo_fatal(x, "the underrun template could not be made from the first packet");
            return -1;
        }
        say(x, "fw-dv-out: template (tag 2) %02x %02x %02x %02x %02x %02x %02x %02x, then the packets\n", tpl[0],
               tpl[1], tpl[2], tpl[3], tpl[4], tpl[5], tpl[6], tpl[7]);
        x->need_template = 0;
    }
    if (marvin_itrec_add_packet(&x->w, pkt, len) != 0) {
        fdo_fatal(x, "a packet could not be written as an OUT record");
        return -1;
    }
    return x->fatal ? -1 : 0;
}

static void out_stop(pout_out_t *o)
{
    fdo_t *x = o->priv;
    fdo_it_stop(x, !x->restart_pending);
}

static void out_destroy(pout_out_t *o) { (void)o; }

/* a format switch of a mixed tape: the new format's template before its first packet */
static int out_format(pout_out_t *o, const pout_frame_fmt_t *fmt)
{
    fdo_t *x = o->priv;
    (void)fmt;
    x->need_template = 1;
    return 0;
}

/* ------------------------------------------------------------------ session hooks */

/* pout_tun_link's AV/C callback: on the pump thread, inside the link lock (x->avc and x->controller are
 * link-lock state); the deck under the deck lock. Before the session has set its deck up nothing is
 * answered (the controller retries). */
static int fdo_avc(void *user, uint16_t src, const uint8_t *cmd, unsigned len, uint8_t *resp, unsigned cap)
{
    fdo_t *x = user;
    x->controller = src & 0x3f;
    if (!x->sess)
        return 0;
    x->avc_seen++;
    int n = 0;
    fdo_deck_enter(x);
    if (pout_session_deck_ready(x->sess))
        n = pout_avc_handle(&x->avc, pout_session_deck(x->sess), pout_session_time(x->sess), cmd, len, resp, cap);
    fdo_deck_leave(x);
    return n;
}

static void fdo_plug(void *user, int tx_on, unsigned channel, unsigned speed)
{
    fdo_t *x = user;
    if (tx_on)
        say(x, "fw-dv-out: oPCR[0] connected: channel %u, %s\n", channel, fdo_speed_name(speed));
    else
        say(x, "fw-dv-out: oPCR[0] disconnected\n");
}

static int hk_interrupted(void *u)
{
    fdo_t *x = u;
    if (fdo_stopped(x)) {
        x->end_reason = "signal";
        return 1;
    }
    if (!x->t_serve)
        x->t_serve = fdo_ms();
    /* --secs: from the first PLAY; a deck that is only served (no PLAY ever) ends --secs after the
     * serve loop began (round 13: step 2 ran forever) */
    uint64_t t_base = x->t_first_play ? x->t_first_play : x->t_serve;
    if (x->o->secs > 0 && fdo_ms() - t_base >= (uint64_t)(x->o->secs * 1000.0)) {
        x->end_reason = "--secs";
        return 1;
    }
    if (x->sess) {
        fdo_deck_enter(x);
        double now = pout_session_time(x->sess);
        pout_deck_t *d = pout_session_deck(x->sess);
        pout_deck_mode_t m = pout_deck_state(d, now);
        int ended = m == POUT_DECK_STOP && pout_deck_position(d, now) >= pout_tape_frames(x->tape) - 1;
        fdo_deck_leave(x);
        if (m == POUT_DECK_PLAY)
            x->played = 1;
        else if (x->played && ended) {
            x->end_reason = "the files ended";
            return 1;
        }
    }
    return 0;
}

static int hk_failed(void *u, char *msg, size_t cap)
{
    fdo_t *x = u;
    char why[200];
    if (!x->fatal && x->rn && pout_runner_pump_failed(x->rn, why, sizeof(why)))
        fdo_fatal(x, why);
    if (!x->fatal)
        return 0;
    snprintf(msg, cap, "%s", x->fatal_msg);
    return 1;
}

static int hk_tx_wanted(void *u)
{
    fdo_t *x = u;
    if (x->fatal)
        return 0;
    /* the link state as the pump last saw it (x->pub): no link lock here while streaming */
    pthread_mutex_lock(&x->pmu);
    unsigned br = x->pub.resets;
    int tx = x->pub.tx;
    pthread_mutex_unlock(&x->pmu);
    if (br != x->resets_seen) {
        x->resets_seen = br;
        say(x, "fw-dv-out: bus reset (%u so far): the IT context stopped, the plugs are cleared; the virtual deck "
               "keeps running (like a real deck) until the stream is connected again\n", br);
        if (x->sess && x->reset_pos < 0) {
            fdo_deck_enter(x);
            double now = pout_session_time(x->sess);
            pout_deck_t *d = pout_session_deck(x->sess);
            if (pout_deck_state(d, now) == POUT_DECK_PLAY)
                x->reset_pos = pout_deck_position(d, now);
            fdo_deck_leave(x);
        }
        if (x->armed) {
            x->discard = 1;
            fdo_it_stop(x, 0);            /* takes the link lock itself; waits for the transfers without it */
        }
        fdo_link_enter(x);
        int scan = pout_tun_link_rescan(x->k);
        int r = x->local_ch >= 0 ? pout_tun_link_local_connect(x->k, (unsigned)x->local_ch, 1) : 0;
        fdo_link_leave(x);
        if (scan != 0)
            say(x, "fw-dv-out: topology read after the reset FAILED\n");
        if (x->local_ch >= 0) {
            say(x, "fw-dv-out: local broadcast connection on channel %d again: %s\n", x->local_ch,
                r < 0 ? "FAILED" : "ok");
            if (r < 0)
                fdo_fatal(x, "cannot make the local connection again after a bus reset");
        }
        return 0;
    }
    if (x->restart_pending) {
        x->restart_pending = 0;
        return 0;   /* the session stops the output now and starts it again on the next round */
    }
    return tx;
}

static void hk_tx_changed(void *u, int on, pout_cip_t *cip)
{
    fdo_t *x = u;
    if (!on) {
        say(x, "fw-dv-out: transmission off\n");
        return;
    }
    unsigned ch = 63, sp = x->o->speed;
    fdo_link_enter(x);
    pout_tun_link_tx(x->k, &ch, &sp);
    fdo_link_leave(x);
    if (x->reset_pos >= 0 && x->sess) {
        /* owner 2026-12-19: the deck kept running through the bus reset; what it played meanwhile is not sent */
        fdo_deck_enter(x);
        double now = pout_session_time(x->sess);
        pout_deck_t *d = pout_session_deck(x->sess);
        int64_t pos = pout_deck_position(d, now);
        fdo_deck_leave(x);
        int64_t skipped = pos > x->reset_pos ? pos - x->reset_pos : 0;
        x->frames_skipped += (uint64_t)skipped;
        say(x, "fw-dv-out: connected again after the bus reset: the deck ran on from frame %lld to %lld, %lld frame(s) "
               "not sent (the deck keeps running, like a real one)\n", (long long)x->reset_pos, (long long)pos,
            (long long)skipped);
        x->reset_pos = -1;
    }
    if (fdo_it_reset(x, ch, sp) != 0)
        return;
    uint32_t now = 0;
    fdo_link_enter(x);
    int ct = p1394_tunnel_cycle_timer(&x->l, NULL, &now);
    unsigned node = x->l.local_node & 0x3fu;
    fdo_link_leave(x);
    if (ct != 0) {
        fdo_fatal(x, "cycle timer read failed");
        return;
    }
    unsigned lead = FDO_LEAD_CYCLES * (unsigned)(1 + x->late);
    if (lead > 3u * 8000u)
        lead = 3u * 8000u;     /* the HC compares 2 bits of seconds: S must stay within 4 s */
    x->s_cycle = (now + lead) % POUT_CIP_CYCLES_WRAP;
    x->run.cycle_match = !x->o->no_cycle_match;
    x->run.s = x->s_cycle;
    pout_cip_set_sid(cip, node);
    pout_cip_set_cycle(cip, x->s_cycle);
    say(x, "fw-dv-out: transmitting on channel %u at %s, SID %u; cycle timer %u.%04u, S = %u.%04u (+%u cycles)\n", ch,
        fdo_speed_name(sp), node, now / 8000u, now % 8000u, x->s_cycle / 8000u, x->s_cycle % 8000u, lead);
    if (x->o->play && !x->deck_play_sent && x->sess) {
        x->deck_play_sent = 1;
        fdo_deck_enter(x);
        int r = pout_deck_play(pout_session_deck(x->sess), pout_session_time(x->sess));
        fdo_deck_leave(x);
        say(x, "fw-dv-out: --play: the virtual deck's PLAY %s\n", r ? "REFUSED" : "issued");
    }
}

/* The producer between periods: while transmitting the OUT back-pressure paces it (return at once);
 * otherwise wait for the period's deadline. The link is served by the pump thread meanwhile. */
static void hk_between(void *u, double deadline, int tx)
{
    fdo_t *x = u;
    if (tx || !x->sess)
        return;
    double left = deadline - pout_session_time(x->sess);
    if (left > 0.1)
        left = 0.1;
    pout_sleep_seconds(left);
}

/* What the producer needs of the link, from the pump (link lock held). */
static void fdo_publish(fdo_t *x)
{
    unsigned ch = 63, sp = x->o->speed;
    int tx = pout_tun_link_tx(x->k, &ch, &sp);
    unsigned br = pout_tun_link_bus_resets(x->k);
    pthread_mutex_lock(&x->pmu);
    x->pub.tx = tx;
    x->pub.ch = ch;
    x->pub.sp = sp;
    x->pub.resets = br;
    x->pub.controller = x->controller;
    pthread_mutex_unlock(&x->pmu);
}

/* The pump thread (pout_runner), link lock held: the drain, the AV/C answers, plug locks, bus resets; then
 * the link state for the producer, and once a second the status (IT registers included). */
static int fdo_pump(void *u, unsigned timeout_ms, char *why, size_t cap)
{
    fdo_t *x = u;
    if (pout_tun_link_pump(x->k, timeout_ms) < 0) {
        snprintf(why, cap, "the 1394 transport failed (tunnel / I2C)");
        return -1;
    }
    if (x->t.layer_off) {
        snprintf(why, cap, "the image's PCI layer went off (register 41: keep-alive or fault)");
        return -1;
    }
    fdo_publish(x);
    uint64_t now = fdo_ms();
    if (now - x->t_status >= 1000) {
        x->t_status = now;
        if (fdo_status_locked(x) != 0) {
            snprintf(why, cap, "%s", x->pump_fail);
            return -1;
        }
    }
    return 0;
}

static pout_avc_media_t fdo_media(const pout_frame_fmt_t *f)
{
    return f->media == POUT_MEDIA_HDV ? POUT_AVC_HDV : f->is_625 ? POUT_AVC_DV_625 : POUT_AVC_DV_525;
}

static void hk_format_switch(void *u, int phase, const pout_frame_fmt_t *to, const pout_switch_policy_t *pol,
                             int streaming, pout_cip_t *cip)
{
    fdo_t *x = u;
    (void)pol;
    (void)streaming;
    (void)cip;
    if (phase != 1)
        return;   /* the context keeps running through the gap: the FPGA sends underrun packets meanwhile */
    fdo_link_enter(x);   /* x->avc is used by the AV/C callback on the pump thread */
    pout_avc_set_media(&x->avc, fdo_media(to));
    pout_tun_link_set_packet_size(x->k, to->max_packet);
    fdo_link_leave(x);
    say(x, "fw-dv-out: format switch: %s, packets up to %u bytes (new template next)\n",
        to->media == POUT_MEDIA_HDV ? "HDV" : "DV", to->max_packet);
}

/* The session's status line, once a second: kept for the pump's per-second report (no link use here). */
static void hk_status(void *u, const char *line)
{
    fdo_t *x = u;
    pthread_mutex_lock(&x->pmu);
    snprintf(x->pub.deck, sizeof(x->pub.deck), "%s", line);
    pthread_mutex_unlock(&x->pmu);
}

static void hk_status_extra(void *u, char *buf, size_t cap)
{
    fdo_t *x = u;
    pthread_mutex_lock(&x->pmu);
    int controller = x->pub.controller;
    pthread_mutex_unlock(&x->pmu);
    if (controller >= 0)
        snprintf(buf, cap, "controller node %d", controller);
    else
        snprintf(buf, cap, "%s", x->local_ch >= 0 ? "local connection" : "no controller yet");
}

/* Step 1 after the load: PRST# released, alt 2, PA3 low, identity, 55 = 06, 04 = 01. */
static int fdo_image_up(fdo_t *x)
{
    marvin_hw_fx2fw_t *c = x->c;
    /* dvout runs at 30 MHz with the FW3226 released (manifest entry ("dvout", 5, .., 30, 1)); an
     * unlisted development image gets its design's row, which may hold PRST#: release it here (the
     * client refuses it unless IFCLK is 30 MHz) */
    marvin_hw_fx2fw_err_t e = marvin_hw_fx2fw_line(c, FX2FW_LINE_PRST, FX2FW_LEVEL_HIGH, NULL);
    say(x, "fw-dv-out: step 1: PRST# released: %s\n", e ? marvin_hw_fx2fw_strerror(e) : "ok");
    if (e)
        return -1;
    int rc = libusb_set_interface_alt_setting(x->h->dev->handle, MARVIN_HW_INTERFACE_NUM, 2);
    say(x, "fw-dv-out: step 1: alt 2 (EP 0x02 + 0x06 quad OUT, no IN): %s\n", rc ? libusb_error_name(rc) : "ok");
    if (rc)
        return -1;
    fdo_pipe_timeout(x);
    e = marvin_hw_fx2fw_line(c, FX2FW_LINE_FPGA_BLK, FX2FW_LEVEL_LOW, NULL);
    say(x, "fw-dv-out: step 1: LINE fpga-blk low (PA3): %s\n", e ? marvin_hw_fx2fw_strerror(e) : "ok");
    if (e)
        return -1;
    uint8_t id[4] = { 0 }, ident[4] = { 0 };
    if (fdo_rd(c, 0x00, id, 4) != 0 || fdo_rd(c, MARVIN_ITREC_REG_IDENT, ident, 4) != 0) {
        say(x, "fw-dv-out: step 1: the image does not answer at 0xf0\n");
        return -1;
    }
    say(x, "fw-dv-out: step 1: registers 00-03 %02x %02x %02x %02x, 20-23 %02x %02x %02x %02x ('%c%c', HDL "
           "revision %u)\n", id[0], id[1], id[2], id[3], ident[0], ident[1], ident[2], ident[3],
           ident[0] >= 0x20 && ident[0] < 0x7f ? ident[0] : '?', ident[1] >= 0x20 && ident[1] < 0x7f ? ident[1] : '?',
           ident[2]);
    char why[240];
    if (marvin_image_running_check(1, 1, id, MARVIN_ITREC_DESIGN_DVOUT, why, sizeof(why)) != MARVIN_RUNNING_OK) {
        say(x, "fw-dv-out: step 1: the loaded image fails its identity check: %s (--image PATH: a dvout image)\n",
               why);
        return -1;
    }
    if (ident[0] != MARVIN_ITREC_IDENT0 || ident[1] != MARVIN_ITREC_IDENT1) {
        say(x, "fw-dv-out: step 1: not the dvout image: design %x answers, but registers 20-21 are %02x %02x, not "
               "'DO'\n", id[1], ident[0], ident[1]);
        return -1;
    }
    if (fdo_wr(c, 0x55, 0x06) != 0 || fdo_wr(c, MARVIN_FPKT_REG_CTRL, MARVIN_FPKT_CTRL_STREAMS) != 0) {
        say(x, "fw-dv-out: step 1: register writes 55 / 04 FAILED\n");
        return -1;
    }
    say(x, "fw-dv-out: step 1: 55 = 06 (fault and INTA# notices), 04 = 01\n");
    return 0;
}

/* Step 1, the link: tunnel attach ('D','O', I2C fx2fw binding, event drain), AV/C ROM,
 * p1394_link_init. */
static int fdo_link_up(fdo_t *x)
{
    uint32_t sh = 0, sl = 0;
    if (marvin_hw_read_guid(x->h->dev, &sh, &sl) != MARVIN_HW_OK)
        say(x, "fw-dv-out: step 2: no GUID from the firmware's info block: the fallback GUID is used\n");
    p1394_init(&x->l, x->h->dev);
    p1394_tunnel_i2c_t bus;
    p1394_tunnel_io_t io;
    p1394_tunnel_i2c_fx2fw(&bus, x->c);
    p1394_tunnel_io_i2c(&io, &x->s, &bus);
    /* FCP batching: up to 5 queue-port entries per I2C write (our firmware takes at most 61 bytes per
     * write). On by default (round 13 step 2ab: AV/C answers ~63 ms instead of ~92 ms, none over the
     * 100 ms budget); fcp_unbatched (--no-fcp-batch) for the developer A/B */
    x->s.batch_max = x->o->fcp_unbatched ? 0 : FDO_FCP_BATCH;
    p1394_tunnel_config_t cfg;
    p1394_tunnel_config_default(&cfg);
    cfg.phy_disable_ports = 0;        /* as fw-1394 (round 4): no port disabled */
    cfg.ident[0] = MARVIN_ITREC_IDENT0;
    cfg.ident[1] = MARVIN_ITREC_IDENT1;
    cfg.it_context = FDO_IT_CTX;
    cfg.atreq_pay_max = P1394_DVOUT_ATREQ_PAY_MAX;
    /* Isochronous transmit needs cycle starts, which only the root sends (as cycle master). Round 13
     * step 4: the capturing 500 was root with its link not yet up, so the IT context never fetched. */
    cfg.root_holdoff = 1;
    p1394_tunnel_attach(&x->l, &x->t, &io, &cfg);
    x->l.rom_avc_unit = 1;
    uint64_t t0 = fdo_ms();
    int rc = p1394_link_init(&x->l);
    say(x, "fw-dv-out: step 2: link_init over the tunnel (ident 'DO', I2C event drain, AV/C unit directory, FCP batch "
           "%s) %s in %llu ms (%s)\n", x->s.batch_max ? "5 entries per I2C write" : "off", rc ? "FAILED" : "ok", (unsigned long long)(fdo_ms() - t0), x->l.step ? x->l.step : "");
    if (rc)
        return -1;
    x->link_up = 1;
    say(x, "fw-dv-out: step 2: %s\n", (x->l.local_node & 0x3fu) == (unsigned)(x->l.node_count - 1)
           ? "our node is root (cycle master)" : "WARNING: our node is not root: cycle starts depend on the root's link");
    say(x, "fw-dv-out: step 2: node %u of %d, generation %d, GUID %08x %08x%s\n", x->l.local_node & 0x3fu,
           x->l.node_count, x->l.bus_generation, x->t.guid_hi, x->t.guid_lo,
           x->t.guid_locked ? " (held from an earlier writer)" : "");
    return 0;
}

static void fdo_link_down(fdo_t *x)
{
    p1394_tunnel_t *t = &x->t;
    if (x->link_up) {
        say(x, "fw-dv-out: tunnel: entries %lu (failed %lu, cycle errors %lu, grant timeouts %lu), events %lu, AR req "
               "%lu / %lu errors, AR rsp %lu / %lu errors, notices %lu (faults %lu, last %02x), keep-alive reads %lu, "
               "bus resets %u\n", t->entries, t->entry_failures, t->cycle_errors, t->gnt_timeouts, t->events,
               t->ar[0].packets, t->ar[0].errors, t->ar[1].packets, t->ar[1].errors, t->notices, t->fault_notices,
               t->last_fault, t->keepalives, x->l.bus_resets);
        p1394_reg_write(&x->l, P1394_OHCI_INT_MASK_CLEAR, 0xffffffffu);   /* INTA# released (docs/reference/fpga-dv.md#inta-interrupts) */
        p1394_reg_write(&x->l, P1394_OHCI_HC_CONTROL_CLEAR, P1394_HC_LINK_ENABLE);
        p1394_reg_write(&x->l, P1394_OHCI_HC_CONTROL_CLEAR, P1394_HC_LPS);
        p1394_tunnel_ctl(t, 0);
        x->link_up = 0;
    }
    fdo_wr(x->c, 0x3b, 0);                                     /* the layer off (also after a failed link_init) */
    /* 60 only changes with the IT context stopped (fdo_it_reset): it was stopped by fdo_it_stop before */
    int it_was_running = x->t.it_running;
    if (!it_was_running)
        fdo_wr(x->c, MARVIN_ITREC_REG_CTRL, 0);                /* IT off */
    fdo_wr(x->c, MARVIN_FPKT_REG_CTRL, 0);
    say(x, "fw-dv-out: link off (linkEnable, LPS), PCI layer off (3b = 00), %s, 04 = 00\n",
           it_was_running ? "60 NOT written (the IT context was not stopped)" : "60 = 00");
}

/* how long the full queue lasts: bounded by its bytes (DV: ~3.7 MB/s with the records' headers) and by its cycles */
static unsigned fdo_queue_ms(const fdo_t *x)
{
    unsigned ms = (unsigned)((uint64_t)(x->nx + FDO_QUEUE) * 2 * FDO_CHUNK_BYTES / 3700u);
    return ms < x->cyc_max / 8u ? ms : x->cyc_max / 8u;
}

static int fdo_writer_start(fdo_t *x)
{
    marvin_hw_usbq_t uq;
    marvin_hw_mode_usbq(MARVIN_HW_MODE_DVOUT, marvin_hw_platform_build(), (unsigned)FDO_CHUNK_BYTES, x->o->queue_ms, &uq);
    x->nx = x->o->stall_ms && !x->o->queue_ms ? FDO_XFERS_STALL
          : uq.transfers > FDO_XFERS_MAX ? FDO_XFERS_MAX : uq.transfers;
    x->cyc_max = uq.target_ms * 8u;
    say(x, "fw-dv-out: OUT queue: %u x 16 KB in flight + %u waiting per endpoint, at most %u ms\n", x->nx, FDO_QUEUE,
        fdo_queue_ms(x));
    for (int e = 0; e < 2; e++) {
        for (unsigned k = 0; k < FDO_QUEUE; k++)
            if (!(x->q[e][k] = malloc(FDO_CHUNK_BYTES)))
                return -1;
        for (unsigned k = 0; k < x->nx; k++) {
            fdo_xfer_t *xf = &x->xf[e][k];
            xf->x = x;
            xf->e = e;
            if (!(xf->buf = malloc(FDO_CHUNK_BYTES)) || !(xf->t = libusb_alloc_transfer(0)))
                return -1;
        }
    }
    if (pthread_create(&x->wt, NULL, fdo_writer_main, x) != 0)
        return -1;
    x->wt_started = 1;
    return 0;
}

static void fdo_writer_end(fdo_t *x)
{
    if (x->wt_started) {
        fdo_cancel_out(x);
        pthread_mutex_lock(&x->mu);
        x->wquit = 1;
        pthread_mutex_unlock(&x->mu);
        pthread_join(x->wt, NULL);
        x->wt_started = 0;
    }
    for (int e = 0; e < 2; e++) {
        for (unsigned k = 0; k < FDO_QUEUE; k++)
            free(x->q[e][k]);
        for (unsigned k = 0; k < FDO_XFERS_MAX; k++) {
            fdo_xfer_t *xf = &x->xf[e][k];
            if (xf->t && !xf->busy)
                libusb_free_transfer(xf->t);
            xf->t = NULL;
            if (!xf->busy)
                free(xf->buf);
            else
                x->stuck = 1;      /* never completed: left to libusb (its callback still points at x) */
        }
    }
}

/* ------------------------------------------------------------------ the command */

/* appends ", text" (or "text") to why when cond is set */
static void fdo_why(char *why, size_t cap, unsigned long cond, const char *text)
{
    if (!cond)
        return;
    size_t n = strlen(why);
    if (n + 1 < cap)
        snprintf(why + n, cap - n, "%s%s", n ? ", " : "", text);
}

int marvin_dvout_run(const marvin_dvout_host_t *h, const marvin_dvout_opts_t *o, char *why_out, size_t why_cap)
{
    fdo_t *x = calloc(1, sizeof(*x));
    if (!x)
        return MARVIN_DVOUT_EXIT_DEVICE;
    x->h = h;
    x->o = o;
    x->c = h->c;
    x->local_ch = -1;
    x->controller = -1;
    x->pub.controller = -1;
    x->reset_pos = -1;
    x->state = MARVIN_DVOUT_ST_PREPARING;
    if (why_out && why_cap)
        why_out[0] = 0;
    pthread_mutex_init(&x->mu, NULL);
    pthread_mutex_init(&x->pmu, NULL);
    pthread_cond_init(&x->cv, NULL);
    int code = MARVIN_DVOUT_EXIT_OK;
    char err[400] = "";

    /* the tape (pout_tape: DV / HDV files, indexed) */
    if (pout_tape_open(&x->tape, o->files, o->nfiles, err, sizeof(err)) != 0) {
        say(x, "fw-dv-out: %s\n", err);
        code = MARVIN_DVOUT_EXIT_USAGE;
        goto done;
    }
    pout_frame_fmt_t first;
    pout_tape_frame_fmt(x->tape, 0, &first);
    x->mixed = pout_tape_mixed(x->tape);
    pout_tape_describe(x->tape, err, sizeof(err));
    say(x, "fw-dv-out: tape: %s\n", err);

    /* step 1: the image, PRST#, alt 2, PA3, identity, 55 / 04 */
    say(x, "fw-dv-out: step 1: loading dvout (design %x, IFCLK 30 MHz)\n", MARVIN_DVOUT_DESIGN);
    if ((code = h->load_image(h->load_user)) != MARVIN_DVOUT_EXIT_OK)
        goto done;
    if (fdo_image_up(x) != 0) {
        code = MARVIN_DVOUT_EXIT_DEVICE;
        goto down;
    }

    /* step 2: the link and the virtual deck */
    if (fdo_link_up(x) != 0) {
        code = MARVIN_DVOUT_EXIT_DEVICE;
        goto down;
    }
    pout_tun_link_cfg_t lc;
    memset(&lc, 0, sizeof(lc));
    lc.max_packet = x->mixed ? POUT_HDV_MAX_PACKET : first.max_packet;
    lc.speed = o->speed;
    lc.avc = fdo_avc;
    lc.avc_user = x;
    lc.plug = fdo_plug;
    lc.plug_user = x;
    lc.log_each = 1;    /* one INFO line per FCP command: arrival -> write response, -> FCP response */
    if (pout_tun_link_create(&x->k, &x->l, &lc) != 0) {
        code = MARVIN_DVOUT_EXIT_DEVICE;
        goto down;
    }
    pout_tun_link_set_packet_size(x->k, first.max_packet);
    x->resets_seen = pout_tun_link_bus_resets(x->k);
    x->pub.resets = x->resets_seen;   /* the producer's view starts here (link_init's own reset is no news) */
    x->bus_resets_start = x->resets_seen;
    pout_avc_init(&x->avc, fdo_media(&first));
    say(x, "fw-dv-out: step 2: virtual deck on our node (oMPR / oPCR[0], FCP, AV/C %s), oPCR payload for %u-byte "
           "packets, %s\n", first.media == POUT_MEDIA_HDV ? "HDV" : first.is_625 ? "DV 625" : "DV 525", lc.max_packet,
           fdo_speed_name(o->speed));
    if (o->channel >= 0) {
        int r = pout_tun_link_local_connect(x->k, (unsigned)o->channel, 1);
        say(x, "fw-dv-out: step 2: local broadcast connection on channel %d (%s): %s\n", o->channel,
               o->channel == 63 ? "no IRM needed" : "channel and bandwidth from the IRM", r < 0 ? "FAILED" : "ok");
        if (r < 0) {
            code = MARVIN_DVOUT_EXIT_DEVICE;
            goto down;
        }
        x->local_ch = o->channel;
    } else {
        say(x, "fw-dv-out: step 2: waiting for a controller to connect oPCR[0] (Ctrl-C to stop)\n");
    }
    x->state = MARVIN_DVOUT_ST_SERVING;

    /* the OUT writer and the marvin_itrec writer */
    marvin_itrec_config_t wc;
    marvin_itrec_config_default(&wc);
    wc.chunk_packets = FDO_CHUNK_PACKETS;
    wc.on_chunk = fdo_on_chunk;
    wc.user = x;
    if (marvin_itrec_init(&x->w, &wc) != 0 || fdo_writer_start(x) != 0) {
        say(x, "fw-dv-out: out of memory / thread\n");
        code = MARVIN_DVOUT_EXIT_DEVICE;
        goto down;
    }
    x->w_ok = 1;
    if (o->stall_ms)
        say(x, "fw-dv-out: --stall-ms %u: the writer pauses once a second; %u x 16 KB in flight per endpoint (~%u ms "
               "of DV) + the FX2 and ring (~2 ms) absorb that much of each pause\n", o->stall_ms, x->nx, x->nx * 2 * 4);

    /* steps 3-6 run inside the session: tx on -> IT reset, S, template, prefill, start; tx off -> stop */
    x->sc.channel = o->channel >= 0 ? o->channel : 63;
    x->sc.speed = o->speed == 2 ? 400 : o->speed == 1 ? 200 : 100;
    x->sc.virtual_deck = 1;
    pout_deck_timing_defaults(&x->sc.timing);
    /* what the deck gives now goes out after the queue: its timecode allows for that, and the queue is part of
     * the time a deck takes to start or stop the picture */
    double lag = fdo_queue_ms(x) / 1000.0;
    x->sc.timing.output_lag = lag;
    x->sc.timing.play_delay = x->sc.timing.play_delay > lag ? x->sc.timing.play_delay - lag : 0;
    x->sc.timing.pause_delay = x->sc.timing.pause_delay > lag ? x->sc.timing.pause_delay - lag : 0;
    x->out.start = out_start;
    x->out.packet = out_packet;
    x->out.stop = out_stop;
    x->out.destroy = out_destroy;
    x->out.format = out_format;
    x->out.priv = x;
    pout_session_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.tape = x->tape;
    cfg.sc = &x->sc;
    cfg.out = &x->out;
    cfg.realtime = 1;
    cfg.serve = 1;
    cfg.user = x;
    cfg.hooks.interrupted = hk_interrupted;
    cfg.hooks.failed = hk_failed;
    cfg.hooks.tx_wanted = hk_tx_wanted;
    cfg.hooks.tx_changed = hk_tx_changed;
    cfg.hooks.between = hk_between;
    cfg.hooks.format_switch = hk_format_switch;
    cfg.hooks.status = hk_status;
    cfg.hooks.status_extra = hk_status_extra;
    /* two threads from here (see Threads at the top): the session on the producer, the pump here */
    pout_runner_cfg_t rc;
    memset(&rc, 0, sizeof(rc));
    rc.pump = fdo_pump;
    rc.user = x;
    rc.pump_timeout_ms = 0;      /* one drain read per pump ... */
    rc.pump_gap_us = 1000;       /* ... about every 1 ms plus the read, the link lock free in between */
    if (pout_runner_create(&x->rn, &rc) != 0) {
        say(x, "fw-dv-out: out of memory\n");
        code = MARVIN_DVOUT_EXIT_DEVICE;
        goto down;
    }
    cfg.deck_lock = pout_runner_deck_lock(x->rn);
    if (!(x->sess = pout_session_create(&cfg, err, sizeof(err)))) {
        say(x, "fw-dv-out: %s\n", err);
        code = MARVIN_DVOUT_EXIT_DEVICE;
        goto down;
    }
    if (o->play)
        say(x, "fw-dv-out: --play: PLAY as soon as the stream runs\n");
    err[0] = 0;
    int sr = pout_runner_run(x->rn, x->sess, err, sizeof(err));
    /* the producer has ended: one thread again */
    if (x->armed)
        fdo_it_stop(x, 0);
    pout_runner_stats_t rs;
    pout_runner_stats(x->rn, &rs);
    say(x, "fw-dv-out: link pump: %lu pumps, longest interval %.1f ms, longest wait for the link lock %.1f ms\n",
           rs.pumps, rs.max_interval_ms, rs.max_link_wait_ms);
    say(x, "fw-dv-out: session ended (%s)%s%s, %lu frames sent\n", x->end_reason ? x->end_reason
           : sr == POUT_EXIT_OK ? "done" : sr == POUT_EXIT_CANCELLED ? "signal" : "error", err[0] ? ": " : "", err,
           pout_session_frames_sent(x->sess));
    if (sr != POUT_EXIT_OK && sr != POUT_EXIT_CANCELLED && !x->fatal)
        fdo_fatal(x, err[0] ? err : "the session failed");

down:
    if (x->k) {
        pout_tun_link_stats_t ls;
        pout_tun_link_stats(x->k, &ls);
        x->last_ls = ls;                  /* the runner is gone: one thread */
        x->have_ls = 1;
        say(x, "fw-dv-out: virtual deck: requests %lu (reads %lu, locks %lu, writes %lu), FCP commands %lu, AV/C "
               "responses %lu, submit failures %lu, dropped %lu\n", ls.requests, ls.reads, ls.locks, ls.writes,
               ls.fcp_commands, ls.fcp_responses, ls.submit_failures, ls.queue_dropped);
        say(x, "fw-dv-out: AV/C latency (FCP command arrival -> its response acked): %lu answered, max %u ms, avg %llu "
               "ms, last %u ms; write response max %u ms; over the budget %lu\n", ls.lat_count, ls.lat_max_ms,
               ls.lat_count ? (unsigned long long)(ls.lat_sum_ms / ls.lat_count) : 0ull, ls.lat_last_ms, ls.wr_max_ms,
               ls.lat_over_budget);
        if (x->local_ch >= 0)
            pout_tun_link_local_connect(x->k, (unsigned)x->local_ch, 0);
        pout_tun_link_destroy(x->k);
        x->k = NULL;
    }
    fdo_writer_end(x);
    say(x, "fw-dv-out: event drain: %lu reads, %lu bytes, %lu records, %lu pads, %lu gaps, %lu errors\n",
           x->s.drain_reads, x->s.drain_bytes, x->s.drain_records, x->s.drain_pads, x->s.drain_gaps, x->s.drain_errors);
    say(x, "fw-dv-out: FCP batch: %s, %lu batched I2C writes, %lu entries in them\n",
           x->s.batch_max ? "on (5 entries per I2C write)" : "off", x->s.batch_writes, x->s.batch_entries);
    fdo_link_down(x);

    /* summary and RESULT */
    if (code == MARVIN_DVOUT_EXIT_OK) {
        say(x, "fw-dv-out: summary: %u run(s), %lu IT start(s) (%d late), host: %llu packets (%llu data, %llu empty), "
               "%llu templates, %llu chunks, %llu KB on 0x02 + %llu KB on 0x06, stalls %lu\n", x->runs, x->it_starts,
               x->late, (unsigned long long)x->w.packets, (unsigned long long)x->w.data_packets,
               (unsigned long long)x->w.empty_packets, (unsigned long long)x->w.templates,
               (unsigned long long)x->w.chunks, (unsigned long long)(x->sent[0] / 1024u),
               (unsigned long long)(x->sent[1] / 1024u), x->stalls);
        say(x, "fw-dv-out: summary: FPGA: data %llu, host empties %llu, underruns %llu (%llu while data was queued), "
               "debt repaid by skipping %llu, writebacks bad %u, framing %s, block overrun %s, first writeback = S in "
               "%u of %u cycle-matched run(s)\n", (unsigned long long)x->tot.data, (unsigned long long)x->tot.empties,
               (unsigned long long)x->tot.under, (unsigned long long)x->tot.under_live,
               (unsigned long long)x->tot.skipped, x->tot.wb_bad_max, x->framing ? "ERROR" : "clean",
               x->overrun ? "YES" : "no", x->runs_first_ok, x->runs_cm);
        {
            pthread_mutex_lock(&x->pmu);
            unsigned br = x->pub.resets;
            pthread_mutex_unlock(&x->pmu);
            if (x->bus_resets_start != br || x->frames_skipped)
                say(x, "fw-dv-out: summary: bus resets %u; the virtual deck kept running through them: %llu frame(s) "
                       "played while the stream was off were not sent (intended, not a loss)\n",
                    br - x->bus_resets_start, (unsigned long long)x->frames_skipped);
        }
        int under_bad = x->tot.under_live && !o->stall_ms && !x->mixed;
        int ok = !x->fatal && !x->framing && !x->overrun && !x->runs_first_bad && !x->runs_no_wb && !under_bad &&
                 !x->tot.wb_bad_max;
        if (!x->runs && !x->fatal) {
            say(x, "RESULT: NO DATA (nothing was transmitted: no controller connected oPCR[0]; --channel N for a local "
                   "connection)\n");
            code = MARVIN_DVOUT_EXIT_NODATA;
        } else {
            char why[300] = "";
            fdo_why(why, sizeof(why), x->fatal, x->fatal_msg);
            fdo_why(why, sizeof(why), x->framing, "framing error");
            fdo_why(why, sizeof(why), x->overrun, "block overrun");
            fdo_why(why, sizeof(why), x->runs_first_bad, "first data writeback not at S");
            fdo_why(why, sizeof(why), x->runs_no_wb, "no data writeback");
            fdo_why(why, sizeof(why), under_bad, "underruns without --stall-ms");
            fdo_why(why, sizeof(why), x->tot.wb_bad_max, "writebacks with an event code other than ack_complete");
            fdo_why(why, sizeof(why), x->no_status, "no IT status writebacks (phase3 doc open question 3)");
            if (o->stall_ms && !x->tot.under_live)
                say(x, "fw-dv-out: note: --stall-ms %u caused no underrun (the queued transfers absorbed the pauses)\n",
                       o->stall_ms);
            say(x, "RESULT: %s (%s)\n", ok ? "OK" : "FAIL", ok ? "no framing error, no block overrun, first data "
                   "writeback = S, writebacks clean" : why);
            if (!ok && why_out)
                snprintf(why_out, why_cap, "%s", why);
            code = ok ? MARVIN_DVOUT_EXIT_OK : x->fatal ? MARVIN_DVOUT_EXIT_DEVICE : MARVIN_DVOUT_EXIT_CHECK;
        }
    } else {
        say(x, "RESULT: FAILED (set-up, see above)\n");
    }

done:
    x->state = MARVIN_DVOUT_ST_ENDED;
    fdo_progress(x, NULL);
    if (x->sess)
        pout_session_destroy(x->sess);
    if (x->rn)
        pout_runner_destroy(x->rn);
    if (x->w_ok)
        marvin_itrec_free(&x->w);
    if (x->tape)
        pout_tape_close(x->tape);
    if (x->stuck) {
        /* as marvin_aplayout's od_free: a transfer libusb never completed keeps its callback's x alive */
        say(x, "fw-dv-out: OUT transfers that never completed are left to libusb\n");
        return code;
    }
    pthread_cond_destroy(&x->cv);
    pthread_mutex_destroy(&x->mu);
    pthread_mutex_destroy(&x->pmu);
    free(x);
    return code;
}
