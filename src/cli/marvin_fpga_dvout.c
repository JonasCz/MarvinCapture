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

/* MarvinFpgaTool fw-dv-out: DV / HDV playout and the virtual deck over the dvout image
 * (docs/handoff/phase3-dv-playout.md; section 10 is the sequence followed here). Nothing here has
 * run on hardware.
 *
 * Pieces (all existing, none duplicated):
 *   - the tape, deck, AV/C target and packetizer: pout_session (the vendor-path playout's loop,
 *     transport-free) with pout_tape / pout_deck / pout_avc / pout_cip, as pout_hw_session.c wires them;
 *   - the 1394 link: the tunnel transport over our FX2 firmware's I2C ops (p1394_tunnel_i2c_fx2fw) with
 *     the dvout event drain (p1394_tunnel_io_i2c_drain), the AV/C unit directory in the config ROM;
 *   - the virtual deck's 1394 target side: pout_tun_link (plugs, FCP, AV/C answers);
 *   - the OUT records: pin_itrec (packets, the underrun template, chunks alternating EP 0x02 / 0x06);
 *   - the IT engine control: p1394_tunnel_dvout_it_off / _setup, p1394_tunnel_it_start / _stop / _status.
 *
 * Threads (pout_runner.h):
 *   - the main thread serves the link: pout_tun_link_pump every ~1 ms (the I2C event drain, AV/C
 *     answers, plug locks), so a controller's FCP command is read within a few ms whatever the stream
 *     does (the AV/C deadline is 100 ms);
 *   - the producer thread runs the session: deck steps, tape reads, packetizing, the OUT records
 *     (pin_itrec), the IT reset / start / stop and the per-second register polls;
 *   - the writer thread owns the bulk OUT transfers (EP 0x02 / 0x06) and handles libusb events; it
 *     shares only the chunk queue (x->mu + x->cv) with the producer.
 * Back-pressure: the FPGA reads OUT data only as its ring frees (one packet per bus cycle), the FX2
 * then NAKs, the transfers stay pending, the queue fills and the producer waits in the chunk callback:
 * that paces the session at the stream rate. It waits without the link lock.
 * Locks: the LINK lock (pout_runner_link_enter / _leave: fdo_link_enter here) around every use of the
 * tunnel / I2C (pinnacle_1394_t, p1394_*, pout_tun_link_*, the fx2fw register reads and writes, the
 * tunnel's counters) from either thread; the pump holds it per pump. The DECK lock (the session's
 * cfg.deck_lock) around the deck: the AV/C callback (pump thread, inside the link lock) and the
 * producer's hooks that look at the deck. Order: link, then deck. x->fatal / x->discard and the IT
 * state (armed, started, run counters) belong to the producer; the pump thread reports a failure
 * through pout_runner_pump_failed, which the producer's failed hook turns into fdo_fatal. */

#include "marvin_fpga_dvout.h"
#include "pin_images.h"

#include "pin_aplay.h"
#include "pin_fpkt.h"
#include "pin_itrec.h"
#include "pin_log.h"
#include "pin_pci.h"
#include "pin_thread_boost.h"
#include "pinnacle_winusb.h"
#include "pinnacle_1394.h"
#include "pinnacle_fpkt.h"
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#define FDO_EXIT_OK      0
#define FDO_EXIT_USAGE   1
#define FDO_EXIT_DEVICE  2
#define FDO_EXIT_CHECK   4
#define FDO_EXIT_NODATA  5

#define FDO_CHUNK_PACKETS  PIN_ITREC_DEF_CHUNK                    /* 32 x 512 = 16 KB (reg 61 = 1f) */
#define FDO_CHUNK_BYTES    ((size_t)FDO_CHUNK_PACKETS * PIN_ITREC_PACKET)
#define FDO_XFERS          4u      /* bulk OUT transfers in flight per endpoint: 8 x 16 KB = ~33 ms of DV */
#define FDO_XFERS_STALL    1u      /* with --stall-ms: less queued, so a pause reaches the FPGA's ring */
#define FDO_QUEUE          2u      /* chunks waiting per endpoint behind the transfers */
#define FDO_XFER_TIMEOUT   3000u   /* ms; a bulk OUT transfer not accepted by then: fatal */
#define FDO_STUCK_MS       3000u   /* the producer waited this long for queue room: fatal */
#define FDO_LEAD_CYCLES    2000u   /* S = cycle timer + this (250 ms) */
#define FDO_LATE_RETRIES   3       /* late starts tried again, each with a longer lead */
#define FDO_DRAIN_MS       3000u   /* stop: wait this long for the queued OUT data to go out */
#define FDO_RING_MS        500u    /* stop: then this long for the ring to empty */
#define FDO_IT_CTX         0u      /* the OHCI IT context used */
#define FDO_FCP_BATCH      5u      /* --fcp-batch: queue-port entries per I2C write (our firmware: 61 bytes) */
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
static int fdo_rd(pinnacle_fx2fw_t *c, uint8_t reg, uint8_t *v, int n)
{
    return pinnacle_fx2fw_i2c_read(c, PINNACLE_FPKT_I2C, &reg, 1, v, n) == PINNACLE_FX2FW_OK ? 0 : -1;
}

static int fdo_wr(pinnacle_fx2fw_t *c, uint8_t reg, uint8_t v)
{
    uint8_t b[2] = { reg, v };
    int acked = 0;
    return pinnacle_fx2fw_i2c_write(c, PINNACLE_FPKT_I2C, b, 2, &acked) == PINNACLE_FX2FW_OK && acked == 2 ? 0 : -1;
}

/* ------------------------------------------------------------------ arguments */

int fw_dv_out_parse(int argc, char **argv, fw_dv_out_opts_t *o)
{
    memset(o, 0, sizeof(*o));
    o->channel = -1;
    o->image = FW_DV_OUT_DEF_IMAGE;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        char *e = NULL;
        if (!strcmp(a, "--play")) {
            o->play = 1;
        } else if (!strcmp(a, "--zero-len")) {
            o->zero_len = 1;
        } else if (!strcmp(a, "--no-debt")) {
            o->no_debt = 1;
        } else if (!strcmp(a, "--no-cycle-match")) {
            o->no_cycle_match = 1;
        } else if (!strcmp(a, "--dev-image")) {
            o->dev_image = 1;
        } else if (!strcmp(a, "--fcp-batch")) {
            o->fcp_batch = 1;
        } else if (!strcmp(a, "--secs") || !strcmp(a, "--channel") || !strcmp(a, "--speed") ||
                   !strcmp(a, "--stall-ms") || !strcmp(a, "--image")) {
            if (!v) {
                fprintf(stderr, "error: %s needs a value\n", a);
                return 1;
            }
            i++;
            if (!strcmp(a, "--secs")) {
                o->secs = strtod(v, &e);
                if (*e || o->secs <= 0 || o->secs > 86400) {
                    fprintf(stderr, "error: --secs N (0 < N <= 86400)\n");
                    return 1;
                }
            } else if (!strcmp(a, "--channel")) {
                long ch = strtol(v, &e, 10);
                if (*e || ch < 0 || ch > 63) {
                    fprintf(stderr, "error: --channel 0..63\n");
                    return 1;
                }
                o->channel = (int)ch;
            } else if (!strcmp(a, "--speed")) {
                if (!strcmp(v, "s100")) o->speed = 0;
                else if (!strcmp(v, "s200")) o->speed = 1;
                else if (!strcmp(v, "s400")) o->speed = 2;
                else {
                    fprintf(stderr, "error: --speed s100|s200|s400\n");
                    return 1;
                }
            } else if (!strcmp(a, "--stall-ms")) {
                long ms = strtol(v, &e, 10);
                if (*e || ms < 1 || ms > 900) {
                    fprintf(stderr, "error: --stall-ms 1..900\n");
                    return 1;
                }
                o->stall_ms = (unsigned)ms;
            } else {
                o->image = v;
            }
        } else if (a[0] == '-' && a[1] == '-') {
            fprintf(stderr, "error: unknown option %s for fw-dv-out (--help)\n", a);
            return 1;
        } else {
            if (o->nfiles >= FW_DV_OUT_MAX_FILES) {
                fprintf(stderr, "error: fw-dv-out: at most %d files\n", FW_DV_OUT_MAX_FILES);
                return 1;
            }
            o->files[o->nfiles++] = a;
        }
    }
    if (!o->nfiles) {
        fprintf(stderr, "error: fw-dv-out FILE... [--secs N] [--play] [--channel N] [--speed s100|s200|s400] "
                        "[--stall-ms N] [--zero-len] [--no-debt] [--no-cycle-match] [--fcp-batch] [--image PATH]\n");
        return 1;
    }
    return 0;
}

static int fdo_readable(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    fclose(f);
    return 1;
}

int fw_dv_out_check(const fw_dv_out_opts_t *o)
{
    for (int i = 0; i < o->nfiles; i++)
        if (!fdo_readable(o->files[i])) {
            fprintf(stderr, "error: fw-dv-out: cannot read %s\n", o->files[i]);
            return 1;
        }
    if (!fdo_readable(o->image)) {
        fprintf(stderr, "error: fw-dv-out: the dvout image %s does not exist (build fpga/dvout first, or --image "
                        "PATH)\n", o->image);
        return 1;
    }
    /* dvout drives the dv image's PCI pads and never FD (FD is an input): its pad lists must be within
     * the dv image's own (pin_pci_lint_dv_ok); --force does not apply to PCI images */
    pin_fpkt_lint_t lt;
    char why[200];
    int lr = pin_fpkt_lint_read(o->image, &lt);
    if (lr != PIN_FPKT_LINT_OK) {
        fprintf(stderr, "error: fw-dv-out: not loaded: %s (%s)\n", pin_fpkt_lint_text(lr), o->image);
        return 1;
    }
    if (!pin_pci_lint_dv_ok(&lt, why, sizeof(why))) {
        fprintf(stderr, "error: fw-dv-out: not loaded: the pad lists are not within the dv image's: %s\n", why);
        return 1;
    }
    fprintf(stderr, "Pad lists are within the dv image's own (dvout: FD input only)\n");
    return 0;
}

/* ------------------------------------------------------------------ state */

typedef struct fdo fdo_t;

typedef struct {
    fdo_t *x;
    struct libusb_transfer *t;
    uint8_t *buf;
    int e;                       /* 0 EP 0x02, 1 EP 0x06 */
    int busy;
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
    const fw_dv_out_host_t *h;
    const fw_dv_out_opts_t *o;
    pinnacle_fx2fw_t *c;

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
    pinnacle_1394_t l;
    p1394_tunnel_t t;
    p1394_tunnel_i2c_io_t s;
    int link_up;
    pout_tun_link_t *k;
    unsigned resets_seen;
    int local_ch;                /* -1: none */
    unsigned avc_seen;
    int controller;

    /* OUT records */
    pin_itrec_writer_t w;
    int w_ok;
    int need_template;

    /* the writer thread and the queue */
    pthread_t wt;
    int wt_started;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint8_t *q[2][FDO_QUEUE];
    unsigned qh[2], qn[2];
    fdo_xfer_t xf[2][FDO_XFERS];
    unsigned nx;
    unsigned inflight;
    int wquit, cancelling;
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
    pin_itrec_status_t st;
    int have_st;
    int no_status;               /* the FW3226 writes no IT status (fdo_check_no_status) */

    /* failures */
    int fatal;
    char fatal_msg[200];
};

static void fdo_fatal(fdo_t *x, const char *msg)
{
    if (!x->fatal) {
        x->fatal = 1;
        snprintf(x->fatal_msg, sizeof(x->fatal_msg), "%s", msg);
        printf("fw-dv-out: FATAL: %s\n", msg);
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
    const uint8_t outs[2] = { PIN_ITREC_EP_A, PIN_ITREC_EP_B };
    pinnacle_winusb_pipe_timeout(x->h->dev, outs, 2, 3000);
}

static void LIBUSB_CALL fdo_cb(struct libusb_transfer *t)
{
    fdo_xfer_t *xf = t->user_data;
    fdo_t *x = xf->x;
    pthread_mutex_lock(&x->mu);
    x->inflight--;
    xf->busy = 0;
    if (t->status == LIBUSB_TRANSFER_COMPLETED && t->actual_length == t->length) {
        x->sent[xf->e] += (uint64_t)t->length;
    } else {
        x->sent[xf->e] += (uint64_t)t->actual_length;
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
    pin_thread_boost_t boost;
    pin_thread_boost(&boost);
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
                    x->qh[e] = (x->qh[e] + 1) % FDO_QUEUE;
                    x->qn[e]--;
                    libusb_fill_bulk_transfer(xf->t, x->h->dev->handle, e ? PIN_ITREC_EP_B : PIN_ITREC_EP_A,
                                              xf->buf, (int)FDO_CHUNK_BYTES, fdo_cb, xf, FDO_XFER_TIMEOUT);
                    int rc = libusb_submit_transfer(xf->t);
                    if (rc == 0) {
                        xf->busy = 1;
                        x->inflight++;
                    } else if (!x->werr) {
                        x->werr = 1;
                        snprintf(x->werr_msg, sizeof(x->werr_msg), "bulk OUT submit on EP %02x: %s",
                                 e ? PIN_ITREC_EP_B : PIN_ITREC_EP_A, libusb_error_name(rc));
                    }
                    pthread_cond_broadcast(&x->cv);
                }
        }
        pthread_mutex_unlock(&x->mu);
        struct timeval tv = { 0, 2000 };
        libusb_handle_events_timeout_completed(ctx, &tv, NULL);
    }
    pin_thread_unboost(&boost);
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
    struct libusb_transfer *list[2 * FDO_XFERS];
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
        printf("fw-dv-out: %u bulk OUT transfer(s) did not complete after their cancellation\n", x->inflight);
    x->qn[0] = x->qn[1] = 0;
    x->qh[0] = x->qh[1] = 0;
    x->cancelling = 0;
    x->stall_until = 0;
    x->next_stall = 0;
    pthread_mutex_unlock(&x->mu);
}

/* ------------------------------------------------------------------ IT status */

static void fdo_fold_errors(fdo_t *x, const pin_itrec_status_t *st)
{
    if (st->framing_error) {
        if (!x->framing)
            printf("fw-dv-out: FRAMING ERROR in the OUT records (code %d: 1 magic, 2 sequence, 3 packet length)\n",
                   st->err_code);
        x->framing = 1;
        x->framing_code = st->err_code;
    }
    if (st->block_overrun) {
        if (!x->overrun)
            printf("fw-dv-out: BLOCK OVERRUN (a descriptor block assigned while still in flight)\n");
        x->overrun = 1;
    }
}

/* Registers 60-81 + ContextControl; widens the 16-bit counters of this run. 0 or -1. */
static int fdo_poll(fdo_t *x)
{
    uint32_t ctl = 0;
    uint8_t regs[P1394_DVOUT_IT_REGS];
    pin_itrec_status_t st;
    fdo_link_enter(x);
    int rc = p1394_tunnel_it_status(&x->l, &ctl, regs);
    fdo_link_leave(x);
    if (rc != 0 || pin_itrec_status_decode(&st, regs, sizeof(regs)) != 0)
        return -1;
    x->ctl = ctl;
    x->st = st;
    x->have_st = 1;
    fdo_run_t *r = &x->run;
    r->data = pin_itrec_extend16(r->data, st.data_packets);
    r->empties = pin_itrec_extend16(r->empties, st.host_empties);
    r->under = pin_itrec_extend16(r->under, st.underruns);
    r->skipped = pin_itrec_extend8(r->skipped, (uint8_t)st.skipped);
    if (st.pending || st.ring_free_quadlets < PIN_ITREC_RING_BYTES / 4)
        r->under_live = r->under;
    if (st.first_wb && !r->first_wb)
        r->first_wb = st.first_wb;
    if (st.wb_errors > r->wb_bad_max)
        r->wb_bad_max = st.wb_errors;
    if (r->wb_bad_max > (unsigned)r->wb_bad_said) {
        /* the HDL frees ring space only on writebacks with event ack_complete (0x11) */
        printf("fw-dv-out: IT status writebacks with event != ack_complete: %u (not freed; reg 71)\n", r->wb_bad_max);
        r->wb_bad_said = (int)r->wb_bad_max;
    }
    fdo_fold_errors(x, &st);
    return 0;
}

/* Open question 3 of the phase 3 doc: the HDL frees ring space only on the FW3226's IT status
 * writebacks. If the chip writes none, the ring fills (66-67 = 0) with blocks assigned (68-69 > 0),
 * every later block is an underrun (6c-6d rising), the free pointer (65 b7:4) never moves and no
 * first data writeback comes (78 b0 = 0). Checked once a second after the context ran FDO_NO_WB_MS;
 * fatal (the run stops, non-zero exit). */
static void fdo_check_no_status(fdo_t *x)
{
    fdo_run_t *r = &x->run;
    const pin_itrec_status_t *st = &x->st;
    int rising = r->under > r->under_seen;
    r->under_seen = r->under;
    if (!x->started || !r->t_start || fdo_ms() - r->t_start < FDO_NO_WB_MS || x->no_status)
        return;
    if (r->first_wb || st->first_wb || st->next_free != 0 || !r->data || !rising ||
        st->ring_free_quadlets >= PIN_ITREC_PACKET / 4)
        return;
    x->no_status = 1;
    printf("fw-dv-out: ring free %u q (66-67), data blocks %llu (68-69), underruns %llu and rising (6c-6d), free "
           "pointer %u (65 b7:4), no first data writeback (78 b0 = 0), blocks in flight %u (81, saturates at 31), %llu ms after the start\n",
           st->ring_free_quadlets, (unsigned long long)r->data, (unsigned long long)r->under, st->next_free,
           st->in_flight, (unsigned long long)(fdo_ms() - r->t_start));
    fdo_fatal(x, "the FW3226 writes no IT status: see phase3 doc open question 3");
}

static void fdo_status_line(fdo_t *x)
{
    /* the link side (whether IT runs or not), under the link lock: the AV/C latency, the event drain's
     * fill (9d) and the PCI target retries (3d: the 512-byte event FIFO full with event hold on,
     * 55 = 03, which may stall IT) */
    pout_tun_link_stats_t ls;
    uint8_t ev = 0, pst[4] = { 0 };
    fdo_link_enter(x);
    pout_tun_link_stats(x->k, &ls);
    int tx = pout_tun_link_tx(x->k, NULL, NULL);
    int ev_ok = fdo_rd(x->c, FDO_REG_EV_FILL, &ev, 1) == 0;
    int pst_ok = fdo_rd(x->c, FDO_REG_PCI_STATUS, pst, 4) == 0;
    unsigned long d_bytes = x->s.drain_bytes, d_rec = x->s.drain_records, d_gaps = x->s.drain_gaps;
    fdo_link_leave(x);
    char evs[16] = "??", trs[16] = "??", lat[160];
    if (ev_ok)
        snprintf(evs, sizeof(evs), "%u", ev);
    if (pst_ok)
        snprintf(trs, sizeof(trs), "%u", pst[1]);
    snprintf(lat, sizeof(lat), "AV/C %lu (last %u, max %u, avg %llu ms; wr max %u ms; over budget %lu)",
             ls.fcp_commands, ls.lat_last_ms, ls.lat_max_ms,
             ls.lat_count ? (unsigned long long)(ls.lat_sum_ms / ls.lat_count) : 0ull, ls.wr_max_ms,
             ls.lat_over_budget);
    if (!x->armed) {
        printf("fw-dv-out: IT off (%s) | drain %lu B %lu rec %lu gaps, ev %s, target retries %s | %s\n",
               tx ? "connecting" : "no connection on oPCR[0]", d_bytes, d_rec, d_gaps, evs, trs, lat);
        return;
    }
    if (fdo_poll(x) != 0) {
        printf("fw-dv-out: IT status read FAILED | ev %s, target retries %s | %s\n", evs, trs, lat);
        return;
    }
    fdo_check_no_status(x);
    const pin_itrec_status_t *st = &x->st;
    const fdo_run_t *r = &x->run;
    char first[64] = "none yet";
    if (r->first_wb)
        snprintf(first, sizeof(first), "cycle %u.%04u%s", pin_itrec_wb_sec3(r->first_wb),
                 pin_itrec_wb_cycle(r->first_wb),
                 !r->cycle_match ? "" : pin_itrec_wb_is_cycle(r->first_wb, r->s) ? " = S" : " != S");
    pthread_mutex_lock(&x->mu);
    uint64_t sent = x->sent[0] + x->sent[1];
    unsigned long stalls = x->stalls;
    pthread_mutex_unlock(&x->mu);
    printf("fw-dv-out: IT data %llu, host empties %llu, underruns %llu, debt %u, skipped %llu, blocks asg %u free %u "
           "(bad wb %u, odd %u), first %s (S %u.%04u), ring free %u q, in flight %u | host %llu data pk, %llu empty pk, %llu KB, stalls %lu | "
           "drain %lu B %lu rec %lu gaps, ev %s, target retries %s | %s | ctx %08x%s%s%s evcode %02x%s%s\n",
           (unsigned long long)r->data, (unsigned long long)r->empties, (unsigned long long)r->under, st->debt,
           (unsigned long long)r->skipped, st->next_assign, st->next_free, st->wb_errors, st->odd_fetches, first,
           (r->s / 8000u) & 7u, r->s % 8000u, st->ring_free_quadlets, st->in_flight, (unsigned long long)x->w.data_packets,
           (unsigned long long)x->w.empty_packets, (unsigned long long)(sent / 1024u), stalls, d_bytes, d_rec, d_gaps,
           evs, trs, lat, x->ctl,
           (x->ctl & P1394_IT_CTX_RUN) ? " run" : "", (x->ctl & P1394_IT_CTX_ACTIVE) ? " active" : "",
           (x->ctl & P1394_IT_CTX_DEAD) ? " DEAD" : "", P1394_IT_CTX_EVENT(x->ctl),
           st->framing_error ? " FRAMING" : "", st->block_overrun ? " OVERRUN" : "");
    if ((x->ctl & P1394_IT_CTX_DEAD) && x->started)
        fdo_fatal(x, "the IT context is dead (ContextControl dead bit)");
}

/* ------------------------------------------------------------------ IT reset / start / stop */

/* Section 10 step 2: 60 = 00, alt 2 again (FIFORESET: stale OUT packets gone), 61-63, 60 = on.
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
        int rc = libusb_set_interface_alt_setting(x->h->dev->handle, PINNACLE_INTERFACE_NUM, 2);
        if (!rc)
            fdo_pipe_timeout(x);
        if (rc) {
            snprintf(m, sizeof(m), "SET_INTERFACE 2 after the IT reset: %s", libusb_error_name(rc));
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
    pin_itrec_reset(&x->w);
    pthread_mutex_lock(&x->mu);
    x->qn[0] = x->qn[1] = 0;
    x->qh[0] = x->qh[1] = 0;
    x->writer_live = 1;
    x->stall_until = 0;
    x->next_stall = 0;
    pthread_mutex_unlock(&x->mu);
    memset(&x->run, 0, sizeof(x->run));
    x->ch = ch;
    x->sp = sp;
    x->armed = 1;
    x->start_tried = x->started = 0;
    x->discard = 0;
    x->need_template = 1;
    printf("fw-dv-out: step 3: IT reset: 60 = 00, alt 2 again (FIFO reset), 61 = %02x, 62 = %02x (tag 1, channel %u), "
           "63 = %02x (%s), 60 = %02x (on%s%s)\n", FDO_CHUNK_PACKETS - 1, 0x40 | ch, ch, sp, fdo_speed_name(sp),
           c.control, x->o->no_debt ? "" : ", debt repay", x->o->zero_len ? ", zero-length underruns" : "");
    return 0;
}

/* Section 10 step 4: called once the prefill is in (the producer would wait for room). */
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
    fdo_link_leave(x);
    x->it_starts++;
    pthread_mutex_lock(&x->mu);
    unsigned qd = x->qn[0] + x->qn[1], inf = x->inflight;
    pthread_mutex_unlock(&x->mu);
    printf("fw-dv-out: step 4: prefill in (%u transfers in flight, %u chunks queued, %llu packets written); IT context "
           "%u start %s: ContextControl %08x, cycle timer %u.%04u -> %u.%04u, S %s%u.%04u\n", inf, qd,
           (unsigned long long)x->w.packets, FDO_IT_CTX, r == 0 ? "ok" : r == 1 ? "LATE" : "FAILED", ctl_read,
           before / 8000u, before % 8000u, after / 8000u, after % 8000u, cm < 0 ? "(no cycle match) " : "",
           x->s_cycle / 8000u, x->s_cycle % 8000u);
    if (r == 0) {
        x->started = 1;
        x->run.t_start = fdo_ms();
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
        printf("fw-dv-out: late start %d of %d: stop, IT reset, again with a later S\n", x->late, FDO_LATE_RETRIES);
        x->restart_pending = 1;
        x->discard = 1;
        return;
    }
    char m[120];
    snprintf(m, sizeof(m), "IT start failed (%s, ContextControl %08x)", stepm, ctl_read);
    fdo_fatal(x, m);
}

/* Section 10 step 6. drain: let what is queued go out first (end of files, --secs, disconnect). */
static void fdo_it_stop(fdo_t *x, int drain)
{
    if (!x->armed)
        return;
    if (drain && !x->discard && !x->fatal && !fdo_stopped(x)) {
        pin_itrec_flush(&x->w);              /* pads the last chunk; may wait for room (and start) */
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
                printf("fw-dv-out: stop: queued OUT data did not go out within %u ms\n", FDO_DRAIN_MS);
            t0 = fdo_ms();
            while (fdo_ms() - t0 < FDO_RING_MS && fdo_poll(x) == 0 &&
                   (x->st.pending || x->st.ring_free_quadlets < PIN_ITREC_RING_BYTES / 4))
                fdo_sleep_ms(5);
        }
    }
    /* the last counters before 60 = 00 clears them */
    int have = fdo_poll(x) == 0;
    fdo_link_enter(x);
    int sr = p1394_tunnel_it_stop(&x->l);   /* run cleared, !active, then 60 = 00 */
    fdo_link_leave(x);
    fdo_cancel_out(x);
    fdo_run_t *r = &x->run;
    printf("fw-dv-out: step 6: IT stop %s (context stopped, 60 = 00)%s; run: data %llu, host empties %llu, underruns "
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
                printf("fw-dv-out: run: no data writeback came (first-packet cycle unknown)\n");
            } else if (pin_itrec_wb_is_cycle(r->first_wb, r->s)) {
                x->runs_first_ok++;
                printf("fw-dv-out: run: first data writeback at cycle %u.%04u = S (cycle match exact)\n",
                       pin_itrec_wb_sec3(r->first_wb), pin_itrec_wb_cycle(r->first_wb));
            } else {
                x->runs_first_bad++;
                printf("fw-dv-out: run: first data writeback at cycle %u.%04u, S was %u.%04u (seconds mod 8): NOT S\n",
                       pin_itrec_wb_sec3(r->first_wb), pin_itrec_wb_cycle(r->first_wb), (r->s / 8000u) & 7u,
                       r->s % 8000u);
            }
        }
        x->tot.data += r->data;
        x->tot.empties += r->empties;
        x->tot.under += r->under;
        x->tot.under_live += r->under_live;
        x->tot.skipped += r->skipped;
        if (r->wb_bad_max > x->tot.wb_bad_max)
            x->tot.wb_bad_max = r->wb_bad_max;
    }
    x->armed = 0;
    x->started = 0;
    x->start_tried = 0;
    if (sr && !x->fatal)
        fdo_fatal(x, "IT stop failed");
}

/* ------------------------------------------------------------------ the output (pout_out_t) */

/* pin_itrec's chunk callback (main thread): into the queue; waits for room (back-pressure). The first
 * wait of a run is the end of the prefill: the context is started there. */
static void fdo_on_chunk(void *user, int ep, const uint8_t *data, size_t len)
{
    fdo_t *x = user;
    int e = ep == PIN_ITREC_EP_B;
    if (x->discard || !x->armed)
        return;
    if (len != FDO_CHUNK_BYTES) {
        fdo_fatal(x, "internal: OUT chunk of an unexpected size");
        return;
    }
    uint64_t t0 = fdo_ms();
    pthread_mutex_lock(&x->mu);
    while (x->qn[e] >= FDO_QUEUE && !x->werr && !x->discard && !fdo_stopped(x)) {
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
        memcpy(x->q[e][(x->qh[e] + x->qn[e]) % FDO_QUEUE], data, len);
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
    if (x->need_template && len >= PIN_ITREC_CIP) {
        uint8_t tpl[PIN_ITREC_CIP];
        if (pin_itrec_cip_template(pkt, len, tpl) != 0 || pin_itrec_add_template(&x->w, tpl) != 0) {
            fdo_fatal(x, "the underrun template could not be made from the first packet");
            return -1;
        }
        printf("fw-dv-out: template (tag 2) %02x %02x %02x %02x %02x %02x %02x %02x, then the packets\n", tpl[0],
               tpl[1], tpl[2], tpl[3], tpl[4], tpl[5], tpl[6], tpl[7]);
        x->need_template = 0;
    }
    if (pin_itrec_add_packet(&x->w, pkt, len) != 0) {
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
    (void)user;
    if (tx_on)
        printf("fw-dv-out: oPCR[0] connected: channel %u, %s\n", channel, fdo_speed_name(speed));
    else
        printf("fw-dv-out: oPCR[0] disconnected\n");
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
    fdo_link_enter(x);
    unsigned br = pout_tun_link_bus_resets(x->k);
    fdo_link_leave(x);
    if (br != x->resets_seen) {
        x->resets_seen = br;
        printf("fw-dv-out: bus reset (%u so far): the IT context stopped, the plugs are cleared\n", br);
        if (x->armed) {
            x->discard = 1;
            fdo_it_stop(x, 0);            /* takes the link lock itself; waits for the transfers without it */
        }
        fdo_link_enter(x);
        int scan = pout_tun_link_rescan(x->k);
        int r = x->local_ch >= 0 ? pout_tun_link_local_connect(x->k, (unsigned)x->local_ch, 1) : 0;
        fdo_link_leave(x);
        if (scan != 0)
            printf("fw-dv-out: topology read after the reset FAILED\n");
        if (x->local_ch >= 0) {
            printf("fw-dv-out: local broadcast connection on channel %d again: %s\n", x->local_ch,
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
    fdo_link_enter(x);
    int tx = pout_tun_link_tx(x->k, NULL, NULL);
    fdo_link_leave(x);
    return tx;
}

static void hk_tx_changed(void *u, int on, pout_cip_t *cip)
{
    fdo_t *x = u;
    if (!on) {
        printf("fw-dv-out: transmission off\n");
        return;
    }
    unsigned ch = 63, sp = x->o->speed;
    fdo_link_enter(x);
    pout_tun_link_tx(x->k, &ch, &sp);
    fdo_link_leave(x);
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
    printf("fw-dv-out: transmitting on channel %u at %s, SID %u; cycle timer %u.%04u, S = %u.%04u (+%u cycles)\n", ch,
           fdo_speed_name(sp), node, now / 8000u, now % 8000u, x->s_cycle / 8000u,
           x->s_cycle % 8000u, lead);
    if (x->o->play && !x->deck_play_sent && x->sess) {
        x->deck_play_sent = 1;
        fdo_deck_enter(x);
        int r = pout_deck_play(pout_session_deck(x->sess), pout_session_time(x->sess));
        fdo_deck_leave(x);
        printf("fw-dv-out: --play: the virtual deck's PLAY %s\n", r ? "REFUSED" : "issued");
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

/* The pump thread (pout_runner), link lock held: the drain, the AV/C answers, plug locks, bus resets. */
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
    printf("fw-dv-out: format switch: %s, packets up to %u bytes (new template next)\n",
           to->media == POUT_MEDIA_HDV ? "HDV" : "DV", to->max_packet);
}

static void hk_status(void *u, const char *line)
{
    fdo_t *x = u;
    printf("fw-dv-out: deck %s\n", line);
    fdo_status_line(x);
    fflush(stdout);
}

static void hk_status_extra(void *u, char *buf, size_t cap)
{
    fdo_t *x = u;
    fdo_link_enter(x);
    int controller = x->controller;
    fdo_link_leave(x);
    if (controller >= 0)
        snprintf(buf, cap, "controller node %d", controller);
    else
        snprintf(buf, cap, "%s", x->local_ch >= 0 ? "local connection" : "no controller yet");
}

/* ------------------------------------------------------------------ set-up / tear-down */

/* Section 10 step 1 after the load: PRST# released, alt 2, PA3 low, identity, 55 = 03, 04 = 01. */
static int fdo_image_up(fdo_t *x)
{
    pinnacle_fx2fw_t *c = x->c;
    /* dvout runs at 30 MHz with the FW3226 released (manifest entry ("dvout", 5, .., 30, 1)); an
     * unlisted development image gets its design's row, which may hold PRST#: release it here (the
     * client refuses it unless IFCLK is 30 MHz) */
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_line(c, FX2FW_LINE_PRST, FX2FW_LEVEL_HIGH, NULL);
    printf("fw-dv-out: step 1: PRST# released: %s\n", e ? pinnacle_fx2fw_strerror(e) : "ok");
    if (e)
        return -1;
    int rc = libusb_set_interface_alt_setting(x->h->dev->handle, PINNACLE_INTERFACE_NUM, 2);
    printf("fw-dv-out: step 1: alt 2 (EP 0x02 + 0x06 quad OUT, no IN): %s\n", rc ? libusb_error_name(rc) : "ok");
    if (rc)
        return -1;
    fdo_pipe_timeout(x);
    e = pinnacle_fx2fw_line(c, FX2FW_LINE_FPGA_BLK, FX2FW_LEVEL_LOW, NULL);
    printf("fw-dv-out: step 1: LINE fpga-blk low (PA3): %s\n", e ? pinnacle_fx2fw_strerror(e) : "ok");
    if (e)
        return -1;
    uint8_t id[4] = { 0 }, ident[4] = { 0 };
    if (fdo_rd(c, 0x00, id, 4) != 0 || fdo_rd(c, PIN_ITREC_REG_IDENT, ident, 4) != 0) {
        printf("fw-dv-out: step 1: the image does not answer at 0xf0\n");
        return -1;
    }
    printf("fw-dv-out: step 1: registers 00-03 %02x %02x %02x %02x, 20-23 %02x %02x %02x %02x ('%c%c', HDL "
           "revision %u)\n", id[0], id[1], id[2], id[3], ident[0], ident[1], ident[2], ident[3],
           ident[0] >= 0x20 && ident[0] < 0x7f ? ident[0] : '?', ident[1] >= 0x20 && ident[1] < 0x7f ? ident[1] : '?',
           ident[2]);
    char why[240];
    if (pin_image_running_check(1, 1, id, PIN_ITREC_DESIGN_DVOUT, why, sizeof(why)) != PIN_RUNNING_OK) {
        printf("fw-dv-out: step 1: the loaded image fails its identity check: %s (--image PATH: a dvout image)\n",
               why);
        return -1;
    }
    if (ident[0] != PIN_ITREC_IDENT0 || ident[1] != PIN_ITREC_IDENT1) {
        printf("fw-dv-out: step 1: not the dvout image: design %x answers, but registers 20-21 are %02x %02x, not "
               "'DO'\n", id[1], ident[0], ident[1]);
        return -1;
    }
    if (fdo_wr(c, 0x55, 0x03) != 0 || fdo_wr(c, PIN_FPKT_REG_CTRL, PIN_FPKT_CTRL_STREAMS) != 0) {
        printf("fw-dv-out: step 1: register writes 55 / 04 FAILED\n");
        return -1;
    }
    printf("fw-dv-out: step 1: 55 = 03 (hold events, fault notices), 04 = 01 (streams / drain on)\n");
    return 0;
}

/* Section 10 step 1, the link: tunnel attach ('D','O', I2C fx2fw binding, event drain), AV/C ROM,
 * p1394_link_init. */
static int fdo_link_up(fdo_t *x)
{
    uint32_t sh = 0, sl = 0;
    if (pinnacle_read_guid(x->h->dev, &sh, &sl) != PINNACLE_OK)
        printf("fw-dv-out: step 2: no GUID from the firmware's info block: the fallback GUID is used\n");
    p1394_init(&x->l, x->h->dev);
    p1394_tunnel_i2c_t bus;
    p1394_tunnel_io_t io;
    p1394_tunnel_i2c_fx2fw(&bus, x->c);
    p1394_tunnel_io_i2c_drain(&io, &x->s, &bus);
    /* GUESS / open point: the drain reads 3 + drain_max bytes, but the fx2fw binding refuses reads over
     * P1394_FX2FW_I2C_MAX_IO (60): keep a read within it */
    if (3u + x->s.drain_max > P1394_FX2FW_I2C_MAX_IO)
        x->s.drain_max = P1394_FX2FW_I2C_MAX_IO - 3u;
    /* --fcp-batch (experiment for the hardware A/B): up to 5 queue-port entries per I2C write (our firmware
     * takes at most 61 bytes per write); off by default */
    x->s.batch_max = x->o->fcp_batch ? FDO_FCP_BATCH : 0;
    p1394_tunnel_config_t cfg;
    p1394_tunnel_config_default(&cfg);
    cfg.phy_disable_ports = 0;        /* as fw-1394 (round 4): no port disabled */
    cfg.ident[0] = PIN_ITREC_IDENT0;
    cfg.ident[1] = PIN_ITREC_IDENT1;
    cfg.it_context = FDO_IT_CTX;
    /* Isochronous transmit needs cycle starts, which only the root sends (as cycle master). Round 13
     * step 4: the capturing 500 was root with its link not yet up, so the IT context never fetched. */
    cfg.root_holdoff = 1;
    p1394_tunnel_attach(&x->l, &x->t, &io, &cfg);
    x->l.rom_avc_unit = 1;
    p1394_tunnel_i2c_drain_reset(&x->s);
    uint64_t t0 = fdo_ms();
    int rc = p1394_link_init(&x->l);
    printf("fw-dv-out: step 2: link_init over the tunnel (ident 'DO', I2C event drain, AV/C unit directory, FCP batch "
           "%s) %s in %llu ms (%s)\n", x->s.batch_max ? "5 entries per I2C write" : "off", rc ? "FAILED" : "ok", (unsigned long long)(fdo_ms() - t0), x->l.step ? x->l.step : "");
    if (rc)
        return -1;
    x->link_up = 1;
    printf("fw-dv-out: step 2: %s\n", (x->l.local_node & 0x3fu) == (unsigned)(x->l.node_count - 1)
           ? "our node is root (cycle master)" : "WARNING: our node is not root: cycle starts depend on the root's link");
    printf("fw-dv-out: step 2: node %u of %d, generation %d, GUID %08x %08x%s\n", x->l.local_node & 0x3fu,
           x->l.node_count, x->l.bus_generation, x->t.guid_hi, x->t.guid_lo,
           x->t.guid_locked ? " (held from an earlier writer)" : "");
    return 0;
}

static void fdo_link_down(fdo_t *x)
{
    p1394_tunnel_t *t = &x->t;
    if (x->link_up) {
        printf("fw-dv-out: tunnel: entries %lu (failed %lu, cycle errors %lu, grant timeouts %lu), events %lu, AR req "
               "%lu / %lu errors, AR rsp %lu / %lu errors, notices %lu (faults %lu, last %02x), keep-alive reads %lu, "
               "bus resets %u\n", t->entries, t->entry_failures, t->cycle_errors, t->gnt_timeouts, t->events,
               t->ar[0].packets, t->ar[0].errors, t->ar[1].packets, t->ar[1].errors, t->notices, t->fault_notices,
               t->last_fault, t->keepalives, x->l.bus_resets);
        p1394_reg_write(&x->l, P1394_OHCI_HC_CONTROL_CLEAR, P1394_HC_LINK_ENABLE);
        p1394_reg_write(&x->l, P1394_OHCI_HC_CONTROL_CLEAR, P1394_HC_LPS);
        p1394_tunnel_ctl(t, 0);
        x->link_up = 0;
    }
    fdo_wr(x->c, 0x3b, 0);                                     /* the layer off (also after a failed link_init) */
    /* 60 only changes with the IT context stopped (fdo_it_reset): it was stopped by fdo_it_stop before */
    int it_was_running = x->t.it_running;
    if (!it_was_running)
        fdo_wr(x->c, PIN_ITREC_REG_CTRL, 0);                   /* IT off */
    fdo_wr(x->c, PIN_FPKT_REG_CTRL, 0);                        /* streams / drain off */
    printf("fw-dv-out: link off (linkEnable, LPS), PCI layer off (3b = 00), %s, 04 = 00\n",
           it_was_running ? "60 NOT written (the IT context was not stopped)" : "60 = 00");
}

static int fdo_writer_start(fdo_t *x)
{
    x->nx = x->o->stall_ms ? FDO_XFERS_STALL : FDO_XFERS;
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
        for (unsigned k = 0; k < FDO_XFERS; k++) {
            fdo_xfer_t *xf = &x->xf[e][k];
            if (xf->t && !xf->busy)
                libusb_free_transfer(xf->t);
            xf->t = NULL;
            if (!xf->busy)
                free(xf->buf);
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

int cmd_fw_dv_out(const fw_dv_out_host_t *h, const fw_dv_out_opts_t *o)
{
    fdo_t *x = calloc(1, sizeof(*x));
    if (!x)
        return FDO_EXIT_DEVICE;
    x->h = h;
    x->o = o;
    x->c = h->c;
    x->local_ch = -1;
    x->controller = -1;
    pthread_mutex_init(&x->mu, NULL);
    pthread_cond_init(&x->cv, NULL);
    int code = FDO_EXIT_OK;
    char err[400] = "";

    /* the tape (pout_tape: DV / HDV files, indexed) */
    if (pout_tape_open(&x->tape, o->files, o->nfiles, err, sizeof(err)) != 0) {
        printf("fw-dv-out: %s\n", err);
        code = FDO_EXIT_USAGE;
        goto done;
    }
    pout_frame_fmt_t first;
    pout_tape_frame_fmt(x->tape, 0, &first);
    x->mixed = pout_tape_mixed(x->tape);
    pout_tape_describe(x->tape, err, sizeof(err));
    printf("fw-dv-out: tape: %s\n", err);

    /* step 1: the image, PRST#, alt 2, PA3, identity, 55 / 04 */
    printf("fw-dv-out: step 1: loading %s (dvout, design %x, IFCLK 30 MHz)\n", o->image, FW_DV_OUT_DESIGN);
    if ((code = h->load_image(h->load_user, o)) != FDO_EXIT_OK)
        goto done;
    if (fdo_image_up(x) != 0) {
        code = FDO_EXIT_DEVICE;
        goto down;
    }

    /* step 2: the link and the virtual deck */
    if (fdo_link_up(x) != 0) {
        code = FDO_EXIT_DEVICE;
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
        code = FDO_EXIT_DEVICE;
        goto down;
    }
    pout_tun_link_set_packet_size(x->k, first.max_packet);
    x->resets_seen = pout_tun_link_bus_resets(x->k);
    pout_avc_init(&x->avc, fdo_media(&first));
    printf("fw-dv-out: step 2: virtual deck on our node (oMPR / oPCR[0], FCP, AV/C %s), oPCR payload for %u-byte "
           "packets, %s\n", first.media == POUT_MEDIA_HDV ? "HDV" : first.is_625 ? "DV 625" : "DV 525", lc.max_packet,
           fdo_speed_name(o->speed));
    if (o->channel >= 0) {
        int r = pout_tun_link_local_connect(x->k, (unsigned)o->channel, 1);
        printf("fw-dv-out: step 2: local broadcast connection on channel %d (%s): %s\n", o->channel,
               o->channel == 63 ? "no IRM needed" : "channel and bandwidth from the IRM", r < 0 ? "FAILED" : "ok");
        if (r < 0) {
            code = FDO_EXIT_DEVICE;
            goto down;
        }
        x->local_ch = o->channel;
    } else {
        printf("fw-dv-out: step 2: waiting for a controller to connect oPCR[0] (Ctrl-C to stop)\n");
    }

    /* the OUT writer and the pin_itrec writer */
    pin_itrec_config_t wc;
    pin_itrec_config_default(&wc);
    wc.chunk_packets = FDO_CHUNK_PACKETS;
    wc.on_chunk = fdo_on_chunk;
    wc.user = x;
    if (pin_itrec_init(&x->w, &wc) != 0 || fdo_writer_start(x) != 0) {
        printf("fw-dv-out: out of memory / thread\n");
        code = FDO_EXIT_DEVICE;
        goto down;
    }
    x->w_ok = 1;
    if (o->stall_ms)
        printf("fw-dv-out: --stall-ms %u: the writer pauses once a second; %u x 16 KB in flight per endpoint (~%u ms "
               "of DV) + the FX2 and ring (~2 ms) absorb that much of each pause\n", o->stall_ms, x->nx, x->nx * 2 * 4);

    /* steps 3-6 run inside the session: tx on -> IT reset, S, template, prefill, start; tx off -> stop */
    x->sc.channel = o->channel >= 0 ? o->channel : 63;
    x->sc.speed = o->speed == 2 ? 400 : o->speed == 1 ? 200 : 100;
    x->sc.virtual_deck = 1;
    pout_deck_timing_defaults(&x->sc.timing);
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
        printf("fw-dv-out: out of memory\n");
        code = FDO_EXIT_DEVICE;
        goto down;
    }
    cfg.deck_lock = pout_runner_deck_lock(x->rn);
    if (!(x->sess = pout_session_create(&cfg, err, sizeof(err)))) {
        printf("fw-dv-out: %s\n", err);
        code = FDO_EXIT_DEVICE;
        goto down;
    }
    if (o->play)
        printf("fw-dv-out: --play: PLAY as soon as the stream runs\n");
    err[0] = 0;
    int sr = pout_runner_run(x->rn, x->sess, err, sizeof(err));
    /* the producer has ended: one thread again */
    if (x->armed)
        fdo_it_stop(x, 0);
    pout_runner_stats_t rs;
    pout_runner_stats(x->rn, &rs);
    printf("fw-dv-out: link pump: %lu pumps, longest interval %.1f ms, longest wait for the link lock %.1f ms\n",
           rs.pumps, rs.max_interval_ms, rs.max_link_wait_ms);
    printf("fw-dv-out: session ended (%s)%s%s, %lu frames sent\n", x->end_reason ? x->end_reason
           : sr == POUT_EXIT_OK ? "done" : sr == POUT_EXIT_CANCELLED ? "signal" : "error", err[0] ? ": " : "", err,
           pout_session_frames_sent(x->sess));
    if (sr != POUT_EXIT_OK && sr != POUT_EXIT_CANCELLED && !x->fatal)
        fdo_fatal(x, err[0] ? err : "the session failed");

down:
    if (x->k) {
        pout_tun_link_stats_t ls;
        pout_tun_link_stats(x->k, &ls);
        printf("fw-dv-out: virtual deck: requests %lu (reads %lu, locks %lu, writes %lu), FCP commands %lu, AV/C "
               "responses %lu, submit failures %lu, dropped %lu\n", ls.requests, ls.reads, ls.locks, ls.writes,
               ls.fcp_commands, ls.fcp_responses, ls.submit_failures, ls.queue_dropped);
        printf("fw-dv-out: AV/C latency (FCP command arrival -> its response acked): %lu answered, max %u ms, avg %llu "
               "ms, last %u ms; write response max %u ms; over the budget %lu\n", ls.lat_count, ls.lat_max_ms,
               ls.lat_count ? (unsigned long long)(ls.lat_sum_ms / ls.lat_count) : 0ull, ls.lat_last_ms, ls.wr_max_ms,
               ls.lat_over_budget);
        if (x->local_ch >= 0)
            pout_tun_link_local_connect(x->k, (unsigned)x->local_ch, 0);
        pout_tun_link_destroy(x->k);
        x->k = NULL;
    }
    fdo_writer_end(x);
    printf("fw-dv-out: event drain: %lu reads, %lu bytes, %lu records, %lu pads, %lu gaps, %lu errors\n",
           x->s.drain_reads, x->s.drain_bytes, x->s.drain_records, x->s.drain_pads, x->s.drain_gaps, x->s.drain_errors);
    printf("fw-dv-out: FCP batch (--fcp-batch): %s, %lu batched I2C writes, %lu entries in them\n",
           x->s.batch_max ? "on (5 entries per I2C write)" : "off", x->s.batch_writes, x->s.batch_entries);
    fdo_link_down(x);

    /* summary and RESULT */
    if (code == FDO_EXIT_OK) {
        printf("fw-dv-out: summary: %u run(s), %lu IT start(s) (%d late), host: %llu packets (%llu data, %llu empty), "
               "%llu templates, %llu chunks, %llu KB on 0x02 + %llu KB on 0x06, stalls %lu\n", x->runs, x->it_starts,
               x->late, (unsigned long long)x->w.packets, (unsigned long long)x->w.data_packets,
               (unsigned long long)x->w.empty_packets, (unsigned long long)x->w.templates,
               (unsigned long long)x->w.chunks, (unsigned long long)(x->sent[0] / 1024u),
               (unsigned long long)(x->sent[1] / 1024u), x->stalls);
        printf("fw-dv-out: summary: FPGA: data %llu, host empties %llu, underruns %llu (%llu while data was queued), "
               "debt repaid by skipping %llu, writebacks bad %u, framing %s, block overrun %s, first writeback = S in "
               "%u of %u cycle-matched run(s)\n", (unsigned long long)x->tot.data, (unsigned long long)x->tot.empties,
               (unsigned long long)x->tot.under, (unsigned long long)x->tot.under_live,
               (unsigned long long)x->tot.skipped, x->tot.wb_bad_max, x->framing ? "ERROR" : "clean",
               x->overrun ? "YES" : "no", x->runs_first_ok, x->runs_cm);
        int under_bad = x->tot.under_live && !o->stall_ms && !x->mixed;
        int ok = !x->fatal && !x->framing && !x->overrun && !x->runs_first_bad && !x->runs_no_wb && !under_bad &&
                 !x->tot.wb_bad_max;
        if (!x->runs && !x->fatal) {
            printf("RESULT: NO DATA (nothing was transmitted: no controller connected oPCR[0]; --channel N for a local "
                   "connection)\n");
            code = FDO_EXIT_NODATA;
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
                printf("fw-dv-out: note: --stall-ms %u caused no underrun (the queued transfers absorbed the pauses)\n",
                       o->stall_ms);
            printf("RESULT: %s (%s)\n", ok ? "OK" : "FAIL", ok ? "no framing error, no block overrun, first data "
                   "writeback = S, writebacks clean" : why);
            code = ok ? FDO_EXIT_OK : x->fatal ? FDO_EXIT_DEVICE : FDO_EXIT_CHECK;
        }
    } else {
        printf("RESULT: FAILED (set-up, see above)\n");
    }

done:
    if (x->sess)
        pout_session_destroy(x->sess);
    if (x->rn)
        pout_runner_destroy(x->rn);
    if (x->w_ok)
        pin_itrec_free(&x->w);
    if (x->tape)
        pout_tape_close(x->tape);
    pthread_cond_destroy(&x->cv);
    pthread_mutex_destroy(&x->mu);
    free(x);
    return code;
}
