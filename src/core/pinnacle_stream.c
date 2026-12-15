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

#include "pinnacle_stream.h"
#include "pin_fs.h"
#include "pinnacle_1394.h"
#include "pin_log.h"
#include "pin_thread_boost.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* winpthreads gives MinGW/UCRT64 the same pthread calls, nanosleep() and
 * clock_gettime() as any other POSIX target, so this file no longer needs a
 * _WIN32 fork: one code path, built the same everywhere the core supports
 * (Linux, and now Windows via MSYS2 UCRT64). */
#include <pthread.h>
#include <time.h>

static void pinnacle_sleep_ms(unsigned ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

#define CMD_TIMEOUT_MS 2000

/* Reads EP 0x84 until it goes quiet. Many command packets set the
 * "reply wanted" bit, and the device answers on this endpoint; leaving those
 * replies unread lets the FX2's IN buffer fill, at which point the command
 * processor stops accepting writes on EP 0x02 and every later command times
 * out. Draining once per command is not enough — a single command can
 * produce several replies. */
static void drain_replies(pinnacle_device_t *dev, unsigned timeout_ms)
{
    uint8_t reply[512];

    for (int i = 0; i < 64; i++) {
        int len = 0;
        int rc = libusb_bulk_transfer(dev->handle, PINNACLE_EP_CMD_IN, reply, sizeof(reply),
                                       &len, timeout_ms);
        if (rc != 0 || len == 0)
            return;
    }
}

/* --- EP 0x88 back-pressure ------------------------------------------------
 *
 * The command channel (EP 0x02 OUT) stops accepting writes whenever the DV
 * endpoint has a backlog nobody is reading. Observed twice, identically:
 *
 *   - the stop sequence times out on packet 3 of 4 (rc=-7) if we tear the
 *     read loop down first, and completes if we keep reading;
 *   - probe_registers(), which runs straight after the start sequence,
 *     succeeds when the camera is idle (no DV flowing) and every single
 *     write times out when the camera is playing.
 *
 * Same endpoint, same errno, and the only variable is whether DV is piling
 * up. The vendor driver never stops reading EP 0x88 while the isochronous
 * receive context is in "run" — it keeps a deep queue of URBs outstanding
 * throughout, including across its own shutdown sequence.
 *
 * So anything that talks on EP 0x02 while the stream is live must keep EP
 * 0x88 drained. That's what this thread is for: it reads and discards until
 * told to stop.
 */
struct dv_drain {
    pinnacle_device_t *dev;
    volatile int stop;
    unsigned long bytes;
};

static void *dv_drain_thread(void *arg)
{
    struct dv_drain *d = arg;
    uint8_t buf[32768];

    while (!d->stop) {
        int n = 0;
        int rc = libusb_bulk_transfer(d->dev->handle, PINNACLE_EP_DV_IN, buf, sizeof(buf),
                                       &n, 100);
        if (rc == 0 && n > 0)
            d->bytes += (unsigned long)n;
        else if (rc != 0 && rc != LIBUSB_ERROR_TIMEOUT)
            break;
    }
    return NULL;
}

static int dv_drain_start(struct dv_drain *d, pthread_t *tid, pinnacle_device_t *dev)
{
    d->dev = dev;
    d->stop = 0;
    d->bytes = 0;
    return pin_thread_create_masked(tid, dv_drain_thread, d) == 0;
}

static void dv_drain_join(struct dv_drain *d, pthread_t tid, int started)
{
    if (!started)
        return;
    d->stop = 1;
    pthread_join(tid, NULL);
}

#if 0 /* OHCI register probe (was PINNACLE_PROBE=1). Disabled; to bring it back
       * change this to #if 1 and call probe_registers(dev) at the end of
       * pinnacle_stream_start() (see the second #if 0 there). */
/* Reads a handful of OHCI registers and prints the replies, to tell "our
 * receiver is broken" apart from "the camera stopped sending". Command word
 * 0x38.. is an OHCI register read with the reply-wanted bit set and tag 1;
 * the address field is 0x10000 + the register offset. The reply comes back on
 * EP 0x84 as a type-3 message: the echoed command word then the value. */
static void probe_registers(pinnacle_device_t *dev)
{
    static const struct { const char *name; uint16_t off; } regs[] = {
        { "IntEvent",        0x080 },
        { "SelfIDCount",     0x068 },
        { "LinkControlSet",  0x0E0 },
        { "NodeID",          0x0E8 },
        { "CycleTimer",      0x0F0 },
        { "IR0.CtrlSet",     0x400 },
        { "IR0.Match",       0x410 },
    };

    drain_replies(dev, 50);

    /* The probe runs after the start sequence, so DV may already be flowing;
     * without this every register write times out. See the back-pressure
     * comment above. */
    struct dv_drain drain;
    pthread_t drain_thread;
    int drain_started = dv_drain_start(&drain, &drain_thread, dev);

    for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
        uint32_t cmd = 0x38000000u | (1u << 20) | (0x10000u + regs[i].off);
        uint8_t pkt[8] = {
            (uint8_t)(cmd), (uint8_t)(cmd >> 8), (uint8_t)(cmd >> 16), (uint8_t)(cmd >> 24),
            0, 0, 0, 0
        };
        int n = 0;
        int rc = libusb_bulk_transfer(dev->handle, PINNACLE_EP_CMD_OUT, pkt, sizeof(pkt),
                                       &n, CMD_TIMEOUT_MS);
        if (rc != 0) {
            pin_logf(PIN_LOG_DEBUG, "probe %-15s write failed: %s\n", regs[i].name, libusb_error_name(rc));
            continue;
        }

        uint8_t reply[512];
        int len = 0;
        rc = libusb_bulk_transfer(dev->handle, PINNACLE_EP_CMD_IN, reply, sizeof(reply),
                                   &len, 500);
        if (rc != 0 || len < 8) {
            pin_logf(PIN_LOG_DEBUG, "probe %-15s (0x%03x): no reply (%s, len=%d)\n",
                    regs[i].name, regs[i].off, libusb_error_name(rc), len);
            continue;
        }
        uint32_t val = (uint32_t)reply[4] | ((uint32_t)reply[5] << 8) |
                       ((uint32_t)reply[6] << 16) | ((uint32_t)reply[7] << 24);
        pin_logf(PIN_LOG_DEBUG, "probe %-15s (0x%03x) = 0x%08x\n", regs[i].name, regs[i].off, val);
    }

    dv_drain_join(&drain, drain_thread, drain_started);
}
#endif

/* Records, for the user, which bring-up step failed and why. */
static void stream_fail(pinnacle_device_t *dev, const pinnacle_1394_t *l, const char *what)
{
    const char *step = l->step ? l->step : "starting";
    if (l->last_usb_rc)
        snprintf(dev->fail_detail, sizeof(dev->fail_detail),
                 "%s while %s: USB transfer error (%s). Is the deck's FireWire cable seated, "
                 "and the deck on?", what, step, libusb_error_name(l->last_usb_rc));
    else
        snprintf(dev->fail_detail, sizeof(dev->fail_detail),
                 "%s while %s. Check the FireWire cable and that the deck is on; the deck's "
                 "FireWire port may be faulty.", what, step);
    pin_logf(PIN_LOG_ERROR, "pinnacle: %s\n", dev->fail_detail);
}

/* Link up, find the camera, connect to its output plug, and start
 * isochronous receive on the channel the plug reports. Every step is
 * explained in docs/startup.md.
 *
 * This used to be a verbatim replay of 232 packets from a Windows trace.
 * Besides the link setup it contained Windows' camera enumeration (config
 * ROM reads) and ~45 AV/C inquiries with the tlabels of the camera it was
 * recorded against; this camera answered them, and the leftovers confused
 * the first deck commands. None of it was needed for capture. */
pinnacle_status_t pinnacle_stream_start(pinnacle_device_t *dev)
{
    pinnacle_1394_t link;
    uint32_t ompr = 0, opcr = 0;

    p1394_init(&link, dev);
    dev->camera_node = 0;
    dev->pcr_connected = 0;
    dev->iso_channel = 63;

    pinnacle_progress(dev, "Starting the FireWire (1394) link", -1);
    int link_ok = p1394_link_init(&link) == 0;
    if (!link_ok && dev->warm_dv) {
        /* The OHCI design that was already running did not take the link init (a stale
         * state from an earlier session, or not the design we thought): take the cold
         * path once, with a fresh upload. */
        pin_logf(PIN_LOG_WARN, "pinnacle: link init failed on the warm start, doing the full "
                        "cold start\n");
        pinnacle_status_t cst = pinnacle_init_hardware_cold(dev, dev->bitstream_path);
        if (cst != PINNACLE_OK) {
            snprintf(dev->fail_detail, sizeof(dev->fail_detail),
                     "cold restart after a failed warm start failed: %s", pinnacle_strerror(cst));
            return cst;
        }
        p1394_init(&link, dev);
        dev->camera_node = 0;
        dev->pcr_connected = 0;
        dev->iso_channel = 63;
        pinnacle_progress(dev, "Starting the FireWire (1394) link", -1);
        link_ok = p1394_link_init(&link) == 0;
    }
    if (!link_ok) {
        stream_fail(dev, &link, "FireWire link init failed");
        return PINNACLE_ERR_USB_TRANSFER;
    }
    dev->node_count = link.node_count;
    pin_logf(PIN_LOG_INFO, "pinnacle: 1394 bus has %d node(s), we are node %u\n",
            link.node_count, link.local_node & 0x3f);

    pinnacle_progress(dev, "Looking for a camera on the FireWire bus", -1);
    dev->camera_vendor[0] = dev->camera_model[0] = 0;
    dev->camera_vendor_id = dev->camera_model_id = 0;
    if (p1394_find_camera(&link, &dev->camera_node, &ompr) == 0 &&
        p1394_read_identity(&link, dev->camera_node, &dev->camera_vendor_id, &dev->camera_model_id,
                            dev->camera_vendor, sizeof(dev->camera_vendor), dev->camera_model,
                            sizeof(dev->camera_model)) == 0)
        pin_logf(PIN_LOG_INFO, "pinnacle: camera: %s %s (vendor 0x%06x, model 0x%06x)\n",
                 dev->camera_vendor[0] ? dev->camera_vendor : "?",
                 dev->camera_model[0] ? dev->camera_model : "?", (unsigned)dev->camera_vendor_id,
                 (unsigned)dev->camera_model_id);
    if (!dev->camera_node) {
        dev->camera_node = 0;
        pin_logf(PIN_LOG_INFO, "pinnacle: no camera answered on the 1394 bus; listening on "
                        "broadcast channel 63 anyway\n");
    } else if (pinnacle_progress(dev, "Connecting to the camera", -1),
               p1394_connect(&link, dev->camera_node, &opcr) == 0) {
        dev->pcr_connected = 1;
        dev->iso_channel = (int)((opcr >> 16) & 0x3f);
        pin_logf(PIN_LOG_INFO, "pinnacle: camera is node %u (oMPR 0x%08x); connected to oPCR[0] "
                        "0x%08x, channel %d\n", dev->camera_node & 0x3f, ompr, opcr,
                dev->iso_channel);
    } else {
        /* still listen on whatever channel the plug names, if we got it */
        if (opcr & 0x80000000u)
            dev->iso_channel = (int)((opcr >> 16) & 0x3f);
        pin_logf(PIN_LOG_WARN, "pinnacle: camera is node %u but connecting to oPCR[0] failed "
                        "(0x%08x); listening on channel %d\n",
                dev->camera_node & 0x3f, opcr, dev->iso_channel);
    }

    pinnacle_progress(dev, "Starting video reception", -1);
    if (p1394_ir_start(&link, (unsigned)dev->iso_channel) != 0) {
        stream_fail(dev, &link, "FireWire receive start failed");
        /* Undo what did start: receive may be half on, and the camera would keep our
         * point-to-point connection (and its channel) until the next bus reset. */
        pinnacle_stream_stop(dev);
        return PINNACLE_ERR_USB_TRANSFER;
    }

#if 0 /* was PINNACLE_PROBE=1: see probe_registers() above */
    probe_registers(dev);
#endif

    return PINNACLE_OK;
}

pinnacle_status_t pinnacle_stream_stop(pinnacle_device_t *dev)
{
    /* Clear out anything the device queued while we were streaming so the
     * command channel starts the stop unblocked. */
    drain_replies(dev, 50);

    /* Keep EP 0x88 moving throughout — see the comment above. Data keeps
     * arriving until IR0 is out of "run". */
    struct dv_drain drain;
    pthread_t drain_thread;
    int drain_started = dv_drain_start(&drain, &drain_thread, dev);

    pinnacle_status_t status = PINNACLE_OK;
    pinnacle_1394_t link;
    p1394_init(&link, dev);
    int silent = 0;   /* the unit stopped answering: nothing more to ask it */

    /* isochronous-to-USB off, IR0 out of run, wait for it to go idle */
    if (p1394_ir_stop(&link) != 0) {
        status = PINNACLE_ERR_USB_TRANSFER;
    } else {
        /* Each read that gets no answer costs up to 0.5 s (2 s when the write itself times
         * out), so a unit that stopped answering (after a sleep, a USB glitch) is given up on
         * after two of them in a row instead of 50 (up to 100 s that a close waited for). */
        uint32_t ctl = 0;
        int failed = 0;
        for (int i = 0; i < 50; i++) {
            if (p1394_reg_read(&link, 0x400, &ctl) == 0) {
                failed = 0;
                if (!(ctl & 0x400))
                    break;
            } else if (++failed >= 2) {
                pin_logf(PIN_LOG_INFO, "pinnacle: stop: the unit does not answer register reads; "
                         "giving up waiting for IR0 to stop\n");
                silent = 1;
                break;
            }
            pinnacle_sleep_ms(2);
        }
    }
    /* Hand the camera's plug back even when the receive stop failed: the camera keeps a
     * connection we leave counted (and its channel) until the next bus reset. */
    if (silent && dev->pcr_connected) {
        /* would only wait out more timeouts; the camera drops the connection at the next
         * bus reset */
        pin_logf(PIN_LOG_INFO, "pinnacle: not releasing the camera's oPCR[0]: the unit does not answer\n");
        dev->pcr_connected = 0;
    }
    if (dev->pcr_connected && dev->camera_node) {
        uint32_t opcr = 0;
        if (p1394_disconnect(&link, dev->camera_node, &opcr) == 0) {
            pin_logf(PIN_LOG_DEBUG, "pinnacle: released oPCR[0], now 0x%08x\n", opcr);
        } else {
            pin_logf(PIN_LOG_INFO, "pinnacle: releasing the camera's oPCR[0] failed (0x%08x)\n",
                    opcr);
            status = PINNACLE_ERR_USB_TRANSFER;
        }
        /* One try only: a repeated disconnect after one that did go through would take away
         * another controller's connection. */
        dev->pcr_connected = 0;
    }

    dv_drain_join(&drain, drain_thread, drain_started);
    if (drain_started && drain.bytes)
        pin_logf(PIN_LOG_INFO, "pinnacle: discarded %lu bytes of DV during stop\n", drain.bytes);

    return status;
}

/* --- the capture read loop -----------------------------------------------
 *
 * Synchronous libusb_bulk_transfer() leaves the endpoint unserviced between
 * the return of one transfer and the submission of the next. At 3.6 MB/s with
 * 32 KB reads that is a gap every ~9 ms, and DV arriving in it has nowhere to
 * go: the FX2's FIFO backs up and data is lost. Measured over a 20 s capture,
 * that cost one 3-sequence hole -- ~0.05% of data blocks, confirmed
 * independently by the CIP/DBC continuity counter.
 *
 * The vendor driver never does this; it keeps a deep queue of URBs
 * outstanding so the endpoint is always serviced. We do the same: a ring of
 * asynchronous transfers, all submitted up front, each resubmitted from its
 * own completion callback.
 *
 * Completion order is not guaranteed but delivery order matters (the DV
 * reassembler needs a byte-exact stream), so the ring is consumed strictly in
 * submission order: the loop only takes slots[head] once its callback has
 * marked it done.
 *
 * The EP 0x84 status drain rides the same event loop rather than a thread of
 * its own, so exactly one thread ever calls libusb_handle_events().
 */

/* Depth is counted in transfers, not bytes: the device ends each transfer with
 * a short packet after ~4 KB (8 KB at most), so a slot holds far less than its
 * buffer size. 256 slots is ~1 MB of stream, ~290 ms of slack at HDV/DV rates.
 * Measured: 32 slots (~36 ms) overflowed whenever a disk flush stalled the
 * consumer for longer than that, and the FPGA then dropped ~25 bus cycles.
 * Buffers stay small so the total (4 MB) is well inside usbfs_memory_mb (16). */
#define DV_QUEUE_DEPTH 256
#define DV_XFER_BYTES  16384

const char *pinnacle_xfer_status_name(int status)
{
    switch (status) {
    case LIBUSB_TRANSFER_COMPLETED: return "COMPLETED";
    case LIBUSB_TRANSFER_ERROR:     return "ERROR";
    case LIBUSB_TRANSFER_TIMED_OUT: return "TIMED_OUT";
    case LIBUSB_TRANSFER_CANCELLED: return "CANCELLED";
    case LIBUSB_TRANSFER_STALL:     return "STALL";
    case LIBUSB_TRANSFER_NO_DEVICE: return "NO_DEVICE";
    case LIBUSB_TRANSFER_OVERFLOW:  return "OVERFLOW";
    default:                        return "unknown";
    }
}

/* done / failed / submitted are written by the completion callback and read by the loop; on
 * some libusb backends the callback runs on libusb's own thread, so they are atomics and the
 * callback publishes done last (release), after status and failed. */
struct rx_slot {
    struct libusb_transfer *xfer;
    atomic_int submitted;      /* libusb owns the buffer while this is set */
    atomic_int done;           /* set by the callback, cleared on resubmit */
    atomic_int failed;
    int status;                /* libusb transfer status, when it failed */
    struct timespec t_done;    /* when the completion callback ran (debug timing) */
};

static void LIBUSB_CALL dv_xfer_cb(struct libusb_transfer *xfer)
{
    struct rx_slot *slot = xfer->user_data;

    clock_gettime(CLOCK_MONOTONIC, &slot->t_done);
    slot->status = xfer->status;
    atomic_store_explicit(&slot->failed, xfer->status != LIBUSB_TRANSFER_COMPLETED,
                          memory_order_relaxed);
    atomic_store_explicit(&slot->submitted, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->done, 1, memory_order_release);
}

/* EP 0x84 carries unsolicited status/event records while streaming: a real
 * vendor-driver capture of a steady session has them arriving seconds apart
 * with no host request to prompt them, and MarvinBus64 has a worker thread for
 * exactly this. Leaving them unread lets the FX2's IN buffer fill, which is
 * one way to stop the command processor accepting writes. One transfer,
 * resubmitted from its callback while records arrive.
 *
 * A transfer that fails (a stalled endpoint, say) is not resubmitted from the
 * callback, which would spin on the error: the read loop resubmits it after a
 * pause, clearing a stall first, and gives up after EP84_MAX_FAILS failures in
 * a row (the capture goes on; deck control then has no answers). */
#define EP84_XFER_BYTES 512
#define EP84_RETRY_MS   100
#define EP84_MAX_FAILS  20

struct ep84_state {
    unsigned char buf[EP84_XFER_BYTES];
    /* a message cut off at the end of a full transfer, completed by the next one */
    unsigned char carry[2048 + EP84_XFER_BYTES];
    int carry_len;
    atomic_int active;        /* libusb owns the transfer */
    atomic_int stopping;      /* teardown: the callback must not resubmit */
    int failed_status;        /* the transfer ended with this error, waiting for a retry */
    int fails;                /* failures in a row */
    unsigned long packets;
    unsigned long bytes;
    pinnacle_1394_t *link;   /* non-NULL: also feed completions to p1394_parse_ep84() */
};

/* Hands one completed transfer to the 1394 layer, joining a message split over transfers. */
static void ep84_feed(struct ep84_state *st, const unsigned char *d, int n)
{
    if (!st->link)
        return;
    const unsigned char *p = d;
    int len = n;
    if (st->carry_len > 0) {
        if (st->carry_len + n <= (int)sizeof(st->carry)) {
            memcpy(st->carry + st->carry_len, d, (size_t)n);
            p = st->carry;
            len = st->carry_len + n;
        } else {
            st->carry_len = 0;   /* longer than any message: drop the piece */
        }
    }
    int used = p1394_parse_ep84(st->link, p, len);
    int left = len - used;
    /* Only a transfer that filled its buffer can end inside a message; after a short
     * transfer the device has finished what it had, so the rest is not kept. */
    if (left > 0 && n == EP84_XFER_BYTES && left <= (int)sizeof(st->carry)) {
        memmove(st->carry, p + used, (size_t)left);
        st->carry_len = left;
    } else {
        st->carry_len = 0;
    }
}

static void LIBUSB_CALL ep84_cb(struct libusb_transfer *xfer)
{
    struct ep84_state *st = xfer->user_data;

    if (xfer->status == LIBUSB_TRANSFER_COMPLETED && xfer->actual_length > 0) {
        st->packets++;
        st->bytes += (unsigned long)xfer->actual_length;
        ep84_feed(st, xfer->buffer, xfer->actual_length);
#if 0   /* Per-record EP 0x84 logging (was PINNACLE_DEBUG_EP84=1): re-enable by
         * switching this to #if 1, adding `int log; struct timespec t0;` to
         * ep84_state again and setting them where ep84 is initialised in the
         * read loop below. */
        if (st->log) {
            /* One fwrite, not a sequence of fprintfs: stderr is shared with
             * the EP 0x88 logging and interleaved fragments are unparseable. */
            char line[1400];
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            double ms = (now.tv_sec - st->t0.tv_sec) * 1000.0 +
                        (now.tv_nsec - st->t0.tv_nsec) / 1e6;
            int off = snprintf(line, sizeof(line), "ep84 t=%.3fms len=%d ",
                               ms, xfer->actual_length);
            for (int i = 0; i < xfer->actual_length && off + 3 < (int)sizeof(line); i++)
                off += snprintf(line + off, sizeof(line) - off, "%02x", xfer->buffer[i]);
            off += snprintf(line + off, sizeof(line) - off, "\n");
            pin_logf(PIN_LOG_DEBUG, "%s", line);
        }
#endif
    }

    if (atomic_load(&st->stopping) || xfer->status == LIBUSB_TRANSFER_CANCELLED ||
        xfer->status == LIBUSB_TRANSFER_NO_DEVICE) {
        atomic_store(&st->active, 0);
        return;
    }
    if (xfer->status != LIBUSB_TRANSFER_COMPLETED && xfer->status != LIBUSB_TRANSFER_TIMED_OUT) {
        /* left to the read loop (see above); logged there */
        st->failed_status = xfer->status;
        atomic_store(&st->active, 0);
        return;
    }
    st->fails = 0;
    if (libusb_submit_transfer(xfer) != 0) {
        st->failed_status = LIBUSB_TRANSFER_ERROR;
        atomic_store(&st->active, 0);
    }
}

/* Read loop side of the EP 0x84 retry: resubmits a failed transfer after a pause. */
static void ep84_retry(pinnacle_device_t *dev, struct ep84_state *st,
                       struct libusb_transfer *xfer, struct timespec *next_try)
{
    if (!xfer || atomic_load(&st->active) || !st->failed_status || st->fails > EP84_MAX_FAILS)
        return;
    if (st->fails == EP84_MAX_FAILS) {
        pin_logf(PIN_LOG_ERROR, "pinnacle: EP 0x84 keeps failing (status %d); no longer read, "
                 "so deck control gets no answers\n", st->failed_status);
        st->fails++;
        return;
    }
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (now.tv_sec < next_try->tv_sec ||
        (now.tv_sec == next_try->tv_sec && now.tv_nsec < next_try->tv_nsec))
        return;
    st->fails++;
    int hrc = 0;
    if (st->failed_status == LIBUSB_TRANSFER_STALL)
        hrc = libusb_clear_halt(dev->handle, PINNACLE_EP_CMD_IN);
    st->carry_len = 0;
    int src = libusb_submit_transfer(xfer);
    if (st->fails <= 3)
        pin_logf(PIN_LOG_WARN, "pinnacle: EP 0x84 transfer failed (%s), failure %d in a row%s%s; "
                 "resubmit: %s\n", pinnacle_xfer_status_name(st->failed_status), st->fails,
                 st->failed_status == LIBUSB_TRANSFER_STALL ? ", clear halt: " : "",
                 st->failed_status == LIBUSB_TRANSFER_STALL ? libusb_error_name(hrc) : "",
                 libusb_error_name(src));
    if (src == 0) {
        st->failed_status = 0;
        atomic_store(&st->active, 1);
    }
    *next_try = now;
    next_try->tv_nsec += EP84_RETRY_MS * 1000000L;
    if (next_try->tv_nsec >= 1000000000L) {
        next_try->tv_sec++;
        next_try->tv_nsec -= 1000000000L;
    }
}

pinnacle_status_t pinnacle_stream_read_loop_ex(pinnacle_device_t *dev,
                                                pinnacle_data_cb cb, void *user,
                                                volatile int *stop_flag,
                                                pinnacle_1394_t *link,
                                                pinnacle_stream_tick_fn tick, void *tick_user)
{
#if 0 /* Per-completion EP 0x88 logging (was PINNACLE_DEBUG_EP88=1) and raw
       * endpoint dump (was PINNACLE_RAW_DUMP=<file>). To bring them back,
       * switch every #if 0 marked "EP88 debug" in this function to #if 1 and
       * set debug / raw_dump_path as needed (the dump needs <stdio.h>). The
       * log characterises the raw receive pattern independently of usbmon
       * (found unreliable for this process's own high-frequency reads); it is
       * far too chatty for a normal --debug run. */
    int debug = 0;
    struct timespec t0, tnow;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    const char *raw_dump_path = NULL;
    FILE *raw_dump = raw_dump_path ? pin_fs_fopen(raw_dump_path, "wb") : NULL;
#endif

    unsigned depth = DV_QUEUE_DEPTH;

    /* On the heap, not the stack: libusb's completion callbacks write into the slots and
     * ep84. If a cancelled transfer never completes in time (see the teardown below) they
     * must stay valid after this function has returned, so they are leaked then instead. */
    struct rx_slot *slots = calloc(DV_QUEUE_DEPTH, sizeof(*slots));
    struct ep84_state *ep84p = calloc(1, sizeof(*ep84p));
    if (!slots || !ep84p) {
        free(slots);
        free(ep84p);
        return PINNACLE_ERR_USB_TRANSFER;
    }
#define ep84 (*ep84p)

    pinnacle_status_t status = PINNACLE_OK;
    unsigned allocated = 0;

    for (unsigned i = 0; i < depth; i++) {
        struct libusb_transfer *xfer = libusb_alloc_transfer(0);
        unsigned char *buf = xfer ? malloc(DV_XFER_BYTES) : NULL;
        if (!xfer || !buf) {
            if (xfer)
                libusb_free_transfer(xfer);
            free(buf);
            break;
        }
        libusb_fill_bulk_transfer(xfer, dev->handle, PINNACLE_EP_DV_IN,
                                   buf, DV_XFER_BYTES, dv_xfer_cb,
                                   &slots[i], 0 /* no timeout: stop is by cancel */);
        slots[i].xfer = xfer;
        allocated++;
    }
    if (allocated == 0) {
        free(slots);
        free(ep84p);
        return PINNACLE_ERR_USB_TRANSFER;
    }

    /* This thread reaps and resubmits every transfer; keep it ahead of the sinks and the GUI. */
    pin_thread_boost_t boost;
    pin_thread_boost(&boost);

    unsigned submitted = 0;
    for (unsigned i = 0; i < allocated; i++) {
        if (libusb_submit_transfer(slots[i].xfer) != 0) {
            /* Delivery is strictly in order, so a hole here would end the capture when the
             * head reaches it: run with the slots submitted so far instead (usbfs memory
             * running out, for one). */
            pin_logf(PIN_LOG_WARN, "pinnacle: only %u of %u EP 0x88 transfers could be queued\n",
                     i, allocated);
            for (unsigned j = i; j < allocated; j++) {
                free(slots[j].xfer->buffer);
                libusb_free_transfer(slots[j].xfer);
                slots[j].xfer = NULL;
            }
            allocated = i;
            break;
        }
        atomic_store(&slots[i].submitted, 1);
        submitted++;
    }
    if (submitted == 0)
        status = PINNACLE_ERR_USB_TRANSFER;

    /* EP 0x84 drain, on this same event loop (async AV/C, p1394_avc_begin/poll,
     * has nothing to poll without it). */
    memset(&ep84, 0, sizeof(ep84));
    ep84.link = link;
    struct libusb_transfer *ep84_xfer = NULL;
    {
        ep84_xfer = libusb_alloc_transfer(0);
        if (ep84_xfer) {
            libusb_fill_bulk_transfer(ep84_xfer, dev->handle, PINNACLE_EP_CMD_IN,
                                       ep84.buf, sizeof(ep84.buf), ep84_cb,
                                       &ep84, 0);
            if (libusb_submit_transfer(ep84_xfer) == 0)
                atomic_store(&ep84.active, 1);
        }
    }
    struct timespec ep84_next_try = { 0, 0 };

    unsigned long completions = 0;
    unsigned long long total_bytes = 0;
    struct timespec t_start;
    clock_gettime(CLOCK_MONOTONIC, &t_start);
    unsigned head = 0;
    int finished = (status != PINNACLE_OK);

    while (!*stop_flag && !finished) {
        struct timeval tv = { .tv_sec = 0, .tv_usec = 50000 };
        int erc = libusb_handle_events_timeout_completed(dev->usb_ctx, &tv, NULL);
        if (erc == LIBUSB_ERROR_INTERRUPTED)
            continue;     /* a signal reached this thread: nothing is wrong with the device */
        if (erc != 0) {
            pin_logf(PIN_LOG_ERROR, "pinnacle: USB event handling failed (%s)\n",
                     libusb_error_name(erc));
            status = PINNACLE_ERR_USB_TRANSFER;
            break;
        }

        /* Any EP 0x84 bytes from this pass already reached p1394_parse_ep84()
         * via ep84_cb above (libusb_handle_events_timeout_completed() is what
         * runs the completion callbacks), so the owed write responses and
         * queued AV/C command can go out, and the tick can poll
         * p1394_avc_poll() / check transport state now. */
        ep84_retry(dev, &ep84, ep84_xfer, &ep84_next_try);
        if (link)
            p1394_async_service(link);
        if (tick)
            tick(tick_user);

        /* Deliver in submission order, whatever order completions arrived. */
        while (atomic_load_explicit(&slots[head].done, memory_order_acquire)) {
            struct rx_slot *slot = &slots[head];
            struct libusb_transfer *xfer = slot->xfer;

            if (atomic_load_explicit(&slot->failed, memory_order_relaxed)) {
                if (!*stop_flag && slot->status != LIBUSB_TRANSFER_CANCELLED) {
                    struct timespec tn;
                    clock_gettime(CLOCK_MONOTONIC, &tn);
                    double up = (double)(tn.tv_sec - t_start.tv_sec) +
                                (double)(tn.tv_nsec - t_start.tv_nsec) / 1e9;
                    unsigned nsub = 0, ndone = 0, nfail = 0;
                    for (unsigned i = 0; i < allocated; i++) {
                        nsub += atomic_load(&slots[i].submitted) ? 1u : 0u;
                        ndone += atomic_load(&slots[i].done) ? 1u : 0u;
                        nfail += atomic_load(&slots[i].failed) ? 1u : 0u;
                    }
                    pin_logf(PIN_LOG_ERROR, "pinnacle: EP 0x%02x transfer failed: %s (libusb status "
                             "%d), %d byte(s) in that transfer, slot %u of %u; %.2f s into the "
                             "stream, %lu transfers / %llu bytes delivered before it; queue: %u "
                             "submitted, %u completed, %u failed; EP 0x84 failures in a row: %d\n",
                             PINNACLE_EP_DV_IN, pinnacle_xfer_status_name(slot->status),
                             slot->status, xfer->actual_length, head, allocated, up, completions,
                             total_bytes, nsub, ndone, nfail, ep84.fails);
                    status = PINNACLE_ERR_USB_TRANSFER;
                }
                finished = 1;
                break;
            }

            int n = xfer->actual_length;
            if (n > 0) {
                completions++;
                total_bytes += (unsigned long long)n;
#if 0           /* EP88 debug: per-completion size and timing, raw dump */
                if (debug) {
                    clock_gettime(CLOCK_MONOTONIC, &tnow);
                    double ms = (tnow.tv_sec - t0.tv_sec) * 1000.0 +
                                 (tnow.tv_nsec - t0.tv_nsec) / 1e6;
                    double cms = (slot->t_done.tv_sec - t0.tv_sec) * 1000.0 +
                                 (slot->t_done.tv_nsec - t0.tv_nsec) / 1e6;
                    char line[128];
                    snprintf(line, sizeof(line),
                             "ep88 t=%.3fms size=%d n=%lu c=%.3f\n",
                             ms, n, completions, cms);
                    pin_logf(PIN_LOG_DEBUG, "%s", line);
                }
                if (raw_dump)
                    fwrite(xfer->buffer, 1, (size_t)n, raw_dump);
#endif
#if 0           /* EP88 debug: callback timing, start */
                struct timespec tcb0, tcb1;
                if (debug)
                    clock_gettime(CLOCK_MONOTONIC, &tcb0);
#endif
                if (cb(xfer->buffer, (size_t)n, user) != 0)
                    finished = 1;
#if 0           /* EP88 debug: callback timing, end */
                if (debug) {
                    clock_gettime(CLOCK_MONOTONIC, &tcb1);
                    double us = (tcb1.tv_sec - tcb0.tv_sec) * 1e6 +
                                (tcb1.tv_nsec - tcb0.tv_nsec) / 1e3;
                    if (us > 1000.0) {
                        char sl[96];
                        snprintf(sl, sizeof(sl), "cbslow n=%lu us=%.0f\n",
                                 completions, us);
                        pin_logf(PIN_LOG_DEBUG, "%s", sl);
                    }
                }
#endif
            }

            atomic_store(&slot->done, 0);
            if (finished)
                break;
            if (*stop_flag) {
                head = (head + 1) % allocated;
                break;
            }
            int subrc = libusb_submit_transfer(xfer);
            if (subrc != 0) {
                pin_logf(PIN_LOG_ERROR, "pinnacle: EP 0x%02x transfer could not be resubmitted: %s "
                         "(slot %u, %lu transfers / %llu bytes delivered)\n", PINNACLE_EP_DV_IN,
                         libusb_error_name(subrc), head, completions, total_bytes);
                status = PINNACLE_ERR_USB_TRANSFER;
                finished = 1;
                break;
            }
            atomic_store(&slot->submitted, 1);
            head = (head + 1) % allocated;
        }
    }

    /* A stop: what had already arrived (up to the whole queue after a consumer stall) still
     * goes to the capture, in order. Nothing is resubmitted. */
    for (unsigned k = 0; !finished && status == PINNACLE_OK && k < allocated; k++) {
        struct rx_slot *slot = &slots[head];
        if (!atomic_load_explicit(&slot->done, memory_order_acquire) ||
            atomic_load_explicit(&slot->failed, memory_order_relaxed))
            break;
        int n = slot->xfer->actual_length;
        if (n > 0) {
            completions++;
            if (cb(slot->xfer->buffer, (size_t)n, user) != 0)
                finished = 1;
        }
        atomic_store(&slot->done, 0);
        head = (head + 1) % allocated;
    }

    /* Cancel whatever libusb still owns and pump the event loop until every
     * callback has fired, so nothing writes into a buffer we are about to
     * free. Only `submitted` slots are outstanding — a slot we stopped on
     * mid-delivery has already completed and must not be cancelled, or we'd
     * wait out the whole spin for a callback that is never coming. */
    /* The EP 0x84 callback checks this before resubmitting: a record that completes
     * between here and the cancel (cancel then finds nothing to cancel) must not start a
     * new transfer that nobody cancels. */
    atomic_store(&ep84.stopping, 1);
    for (unsigned i = 0; i < allocated; i++) {
        if (atomic_load(&slots[i].submitted))
            libusb_cancel_transfer(slots[i].xfer);
    }
    if (ep84_xfer && atomic_load(&ep84.active)) {
        int crc = libusb_cancel_transfer(ep84_xfer);
        if (crc != 0 && crc != LIBUSB_ERROR_NOT_FOUND)
            pin_logf(PIN_LOG_DEBUG, "pinnacle: EP 0x84 cancel: %s\n", libusb_error_name(crc));
    }

    /* Bounded: 400 passes of at most 20 ms. */
    int pending = 0;
    for (int spin = 0; spin < 400; spin++) {
        pending = atomic_load(&ep84.active) ? 1 : 0;
        for (unsigned i = 0; i < allocated; i++) {
            if (atomic_load(&slots[i].submitted))
                pending = 1;
        }
        if (!pending)
            break;
        struct timeval tv = { .tv_sec = 0, .tv_usec = 20000 };
        int erc = libusb_handle_events_timeout_completed(dev->usb_ctx, &tv, NULL);
        if (erc != 0 && erc != LIBUSB_ERROR_INTERRUPTED)
            break;
    }
    /* recount: the loop may have ended on its last pass or on an error */
    pending = atomic_load(&ep84.active) ? 1 : 0;
    for (unsigned i = 0; i < allocated; i++)
        if (atomic_load(&slots[i].submitted))
            pending = 1;

    pin_logf(PIN_LOG_DEBUG, "pinnacle: read loop ended, %lu EP 0x88 completions, "
                    "%lu EP 0x84 records (%lu bytes)\n",
            completions, ep84.packets, ep84.bytes);

    if (pending) {
        /* libusb still owns some transfer and will call back into slots / ep84 / the buffers:
         * freeing any of it would be a use after free. Leak it (a few MB, once). */
        pin_logf(PIN_LOG_WARN, "pinnacle: a cancelled USB transfer did not complete; "
                        "leaking the read queue instead of freeing it\n");
        pin_thread_unboost(&boost);
        return status;
    }
    pin_thread_unboost(&boost);
    for (unsigned i = 0; i < allocated; i++) {
        if (slots[i].xfer) {
            free(slots[i].xfer->buffer);
            libusb_free_transfer(slots[i].xfer);
        }
    }
    if (ep84_xfer)
        libusb_free_transfer(ep84_xfer);
    free(slots);
    free(ep84p);
#undef ep84
    return status;
}
