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

#include "pinnacle_fpkt.h"

#include "../engine/pin_fpkt.h"   /* the lint check and the register map (pure, linked by the caller) */
#include "pin_images.h"
#include "pin_log.h"
#include "pinnacle_analog.h"      /* PINNACLE_ALT_SETTING_CAPTURE, PINNACLE_EP_VIDEO_IN / AUDIO_IN */
#include "pinnacle_cfg.h"
#include "pin_thread_boost.h"
#include "pin_usbring.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif

static void sleep_ms(unsigned ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ------------------------------------------------------------------ registers */

/* "02 f0 n 01 reg": one byte written (the pointer), n read; reply "02 01 <n bytes>". The vendor
 * firmware sends no reply while its I2C engine is busy, so a failed exchange is tried again. */
pinnacle_status_t pinnacle_fpkt_read(pinnacle_fpkt_t *f, uint8_t reg, uint8_t *buf, unsigned n)
{
    if (n < 1 || n > PINNACLE_FPKT_MAX_IO)
        return PINNACLE_ERR_USB_TRANSFER;
    uint8_t req[5] = { 0x02, PINNACLE_FPKT_I2C, (uint8_t)n, 1, reg }, reply[64];
    pinnacle_status_t st = PINNACLE_ERR_USB_TRANSFER;
    for (int attempt = 0; attempt < 3; attempt++) {
        int len = 0;
        st = pinnacle_cfg_xfer(f->dev, req, sizeof(req), reply, sizeof(reply), &len);
        if (st != PINNACLE_OK)
            continue;
        if (len < (int)n + 2 || reply[1] != 0x01) {
            st = PINNACLE_ERR_USB_TRANSFER;   /* not acknowledged */
            continue;
        }
        memcpy(buf, reply + 2, n);
        return PINNACLE_OK;
    }
    pin_logf(PIN_LOG_ERROR, "fpkt: register read %02x (%u bytes) failed\n", reg, n);
    return st;
}

/* "01 f0 n+1 reg data..": reply "01 01 08" when acknowledged. */
pinnacle_status_t pinnacle_fpkt_write(pinnacle_fpkt_t *f, uint8_t reg, const uint8_t *buf, unsigned n)
{
    if (n < 1 || n > PINNACLE_FPKT_MAX_IO)
        return PINNACLE_ERR_USB_TRANSFER;
    uint8_t req[64], reply[64];
    req[0] = 0x01;
    req[1] = PINNACLE_FPKT_I2C;
    req[2] = (uint8_t)(n + 1);
    req[3] = reg;
    memcpy(req + 4, buf, n);
    pinnacle_status_t st = PINNACLE_ERR_USB_TRANSFER;
    for (int attempt = 0; attempt < 3; attempt++) {
        int len = 0;
        st = pinnacle_cfg_xfer(f->dev, req, (int)(4 + n), reply, sizeof(reply), &len);
        if (st != PINNACLE_OK)
            continue;
        if (len < 2 || reply[1] != 0x01) {
            st = PINNACLE_ERR_USB_TRANSFER;
            continue;
        }
        return PINNACLE_OK;
    }
    pin_logf(PIN_LOG_ERROR, "fpkt: register write %02x (%u bytes) failed\n", reg, n);
    return st;
}

pinnacle_status_t pinnacle_fpkt_write_reg(pinnacle_fpkt_t *f, uint8_t reg, uint8_t v)
{
    return pinnacle_fpkt_write(f, reg, &v, 1);
}

pinnacle_status_t pinnacle_fpkt_read_u32(pinnacle_fpkt_t *f, uint8_t reg, uint32_t *v)
{
    uint8_t b[4];
    pinnacle_status_t st = pinnacle_fpkt_read(f, reg, b, 4);
    if (st == PINNACLE_OK)
        *v = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    return st;
}

/* ------------------------------------------------------------------ bring-up */

/* the vendor's power-up before a cold device's first bitstream (as pinnacle_rawcap.c) */
static pinnacle_status_t power_up(pinnacle_device_t *dev)
{
    uint8_t v = 0;
    pinnacle_status_t st;
    if (libusb_set_interface_alt_setting(dev->handle, PINNACLE_INTERFACE_NUM, 0) != 0)
        return PINNACLE_ERR_USB_TRANSFER;
    if ((st = pinnacle_cfg_op(dev, 0x07, 0x00, &v)) != PINNACLE_OK)
        return st;
    if (!dev->model || dev->model->cr_config) {
        if ((st = pinnacle_cfg_op(dev, 0x0c, 0x01, &v)) != PINNACLE_OK)
            return st;
        sleep_ms(1250);
    }
    if ((st = pinnacle_cfg_chip_reset(dev, 0x00)) != PINNACLE_OK)
        return st;
    return pinnacle_cfg_chip_reset(dev, PINNACLE_FPKT_I2C);
}

static pinnacle_status_t read_ident(pinnacle_fpkt_t *f, unsigned expect_design, int *why)
{
    uint8_t id[4];
    pinnacle_status_t st = pinnacle_fpkt_read(f, PIN_FPKT_REG_MAGIC, id, 4);
    if (st != PINNACLE_OK) {
        pin_logf(PIN_LOG_ERROR, "fpkt: the image does not answer at I2C 0x%02x\n", PINNACLE_FPKT_I2C);
        if (why)
            *why = PINNACLE_FPKT_OPEN_NOT_OWN;
        return st;
    }
    f->magic = id[0];
    f->design = id[1];
    f->version = id[2];
    f->revision = id[3];
    if (f->magic != PIN_FPKT_MAGIC) {
        pin_logf(PIN_LOG_ERROR, "fpkt: register 00 is %02x, not %02x: not one of our images\n", f->magic,
                 PIN_FPKT_MAGIC);
        if (why)
            *why = PINNACLE_FPKT_OPEN_NOT_OWN;
        return PINNACLE_ERR_NOT_READY;
    }
    if (expect_design && f->design != expect_design) {
        pin_logf(PIN_LOG_ERROR, "fpkt: design id %x, expected %x\n", f->design, expect_design);
        if (why)
            *why = PINNACLE_FPKT_OPEN_DESIGN;
        return PINNACLE_ERR_NOT_READY;
    }
    pin_logf(PIN_LOG_INFO, "fpkt: design %x, format %u, HDL revision %u\n", f->design, f->version, f->revision);
    if (why)
        *why = PINNACLE_FPKT_OPEN_OK;
    return PINNACLE_OK;
}

pinnacle_status_t pinnacle_fpkt_quiesce(pinnacle_device_t *dev, int *was_own)
{
    uint8_t up = 0, magic = 0;
    if (was_own)
        *was_own = 0;
    pinnacle_status_t st = pinnacle_cfg_op(dev, 0x06, 0x00, &up);
    if (st != PINNACLE_OK)
        return st;
    if (up != 0x01)
        return PINNACLE_OK;
    /* a design that does not answer at 0xf0, or answers with another register 00, is not ours */
    if (pinnacle_i2c_read(dev, PINNACLE_FPKT_I2C, PIN_FPKT_REG_MAGIC, &magic) != PINNACLE_OK ||
        magic != PIN_FPKT_MAGIC)
        return PINNACLE_OK;
    if (was_own)
        *was_own = 1;
    if ((st = pinnacle_i2c_write(dev, PINNACLE_FPKT_I2C, PIN_FPKT_REG_CTRL, 0)) != PINNACLE_OK) {
        pin_logf(PIN_LOG_ERROR, "fpkt: cannot switch the running image's streams off\n");
        return st;
    }
    pin_logf(PIN_LOG_DEBUG, "fpkt: an own image was running: streams off (register 04 = 0)\n");
    /* the pciprobe image (design e, registers 20/21 'PC'): its PCI layer off too, through its "off"
     * register 3b (fpga/pciprobe/README.md) */
    uint8_t design = 0, t0 = 0, t1 = 0;
    if (pinnacle_i2c_read(dev, PINNACLE_FPKT_I2C, PIN_FPKT_REG_DESIGN, &design) == PINNACLE_OK &&
        design == PIN_FPKT_DESIGN_TEST && pinnacle_i2c_read(dev, PINNACLE_FPKT_I2C, 0x20, &t0) == PINNACLE_OK &&
        pinnacle_i2c_read(dev, PINNACLE_FPKT_I2C, 0x21, &t1) == PINNACLE_OK && t0 == 'P' && t1 == 'C') {
        if ((st = pinnacle_i2c_write(dev, PINNACLE_FPKT_I2C, 0x3b, 0)) != PINNACLE_OK) {
            pin_logf(PIN_LOG_ERROR, "fpkt: cannot switch the pciprobe image's PCI layer off\n");
            return st;
        }
        pin_logf(PIN_LOG_DEBUG, "fpkt: pciprobe: PCI layer off (register 3b)\n");
    }
    return PINNACLE_OK;
}

pinnacle_status_t pinnacle_fpkt_open(pinnacle_fpkt_t *f, pinnacle_device_t *dev, const char *image,
                                     unsigned expect_design, unsigned flags, int *lint_result, int *why)
{
    memset(f, 0, sizeof(*f));
    f->dev = dev;
    if (why)
        *why = PINNACLE_FPKT_OPEN_FAILED;
    pin_fpkt_lint_t lt;
    int lint = pin_fpkt_lint_read(image, &lt);
    if (lint_result)
        *lint_result = lint;
    if (lint == PIN_FPKT_LINT_NO_IMAGE)
        return PINNACLE_ERR_BITSTREAM_READ;
    /* identity: one of the bitstreams this build ships, for this design (no revisions) */
    int force = (flags & PINNACLE_FPKT_FORCE) != 0;
    const pin_image_entry_t *listed = NULL;
    char idwhy[600];
    int idr = pin_image_verify_file(image, expect_design, &listed, idwhy, sizeof(idwhy));
    if (idr == PIN_IMAGE_OK) {
        if (!expect_design)
            expect_design = listed->design;
    } else if (!(flags & PINNACLE_FPKT_DEV_IMAGE) || idr == PIN_IMAGE_UNREADABLE) {
        pin_logf(PIN_LOG_ERROR, "fpkt: %s\n", idwhy);
        if (why)
            *why = PINNACLE_FPKT_OPEN_IMAGE;
        return PINNACLE_ERR_BITSTREAM_READ;
    } else if (lint != PIN_FPKT_LINT_OK) {
        pin_logf(PIN_LOG_ERROR, "fpkt: %s: not in the image manifest, and a development image needs a passing "
                 ".lint: %s; not loaded\n", image, pin_fpkt_lint_text(lint));
        if (why)
            *why = PINNACLE_FPKT_OPEN_LINT;
        return PINNACLE_ERR_BITSTREAM_READ;
    } else {
        pin_logf(PIN_LOG_WARN, "fpkt: %s: not in the image manifest; loaded as a development image (.lint ok)\n",
                 image);
    }
    if (lint != PIN_FPKT_LINT_OK) {
        if (!force) {
            pin_logf(PIN_LOG_ERROR, "fpkt: %s: %s; not loaded\n", image, pin_fpkt_lint_text(lint));
            if (why)
                *why = PINNACLE_FPKT_OPEN_LINT;
            return PINNACLE_ERR_BITSTREAM_READ;
        }
        pin_logf(PIN_LOG_WARN, "fpkt: %s: %s; loading anyway (forced)\n", image, pin_fpkt_lint_text(lint));
    }
    /* the pin monitor drives only the FX2 write side and SDA: a lint that allows more is refused,
     * forced or not; without lists only when forced */
    if (expect_design == PIN_FPKT_DESIGN_PINMON && lint == PIN_FPKT_LINT_OK && (lt.has_lists || !force)) {
        char whytext[200];
        if (!pin_fpkt_lint_pinmon_ok(&lt, whytext, sizeof(whytext))) {
            pin_logf(PIN_LOG_ERROR, "fpkt: %s: not loaded as the pin monitor: %s\n", image, whytext);
            if (why)
                *why = PINNACLE_FPKT_OPEN_ALLOW;
            return PINNACLE_ERR_BITSTREAM_READ;
        }
    }

    pinnacle_status_t st;
    uint8_t up = 0;
    pinnacle_progress(dev, "Checking the device", -1);
    /* an own image's streams off before any alt setting change (register 04 b0 only in alt 3) */
    if ((st = pinnacle_fpkt_quiesce(dev, NULL)) != PINNACLE_OK)
        return st;
    if ((st = pinnacle_cfg_op(dev, 0x06, 0x00, &up)) != PINNACLE_OK)
        return st;
    if (up != 0x01) {
        pinnacle_progress(dev, "Powering up the device", -1);
        if ((st = power_up(dev)) != PINNACLE_OK)
            return st;
    }
    if ((st = pinnacle_fpga_load(dev, image, 0)) != PINNACLE_OK)
        return st;
    if (libusb_set_interface_alt_setting(dev->handle, PINNACLE_INTERFACE_NUM, PINNACLE_ALT_SETTING_CAPTURE) != 0)
        return PINNACLE_ERR_USB_TRANSFER;
    if ((st = read_ident(f, expect_design, why)) != PINNACLE_OK)
        return st;
    /* streams off until asked */
    return pinnacle_fpkt_write_reg(f, PIN_FPKT_REG_CTRL, 0);
}

pinnacle_status_t pinnacle_fpkt_attach(pinnacle_fpkt_t *f, pinnacle_device_t *dev, unsigned expect_design)
{
    memset(f, 0, sizeof(*f));
    f->dev = dev;
    uint8_t up = 0;
    pinnacle_status_t st = pinnacle_cfg_op(dev, 0x06, 0x00, &up);
    if (st != PINNACLE_OK)
        return st;
    if (up != 0x01) {
        pin_logf(PIN_LOG_ERROR, "fpkt: no FPGA design is running\n");
        return PINNACLE_ERR_NOT_READY;
    }
    if ((st = pinnacle_fpkt_quiesce(dev, NULL)) != PINNACLE_OK)
        return st;
    if (libusb_set_interface_alt_setting(dev->handle, PINNACLE_INTERFACE_NUM, PINNACLE_ALT_SETTING_CAPTURE) != 0)
        return PINNACLE_ERR_USB_TRANSFER;
    return read_ident(f, expect_design, NULL);
}

pinnacle_status_t pinnacle_fpkt_start(pinnacle_fpkt_t *f, uint8_t ctrl)
{
    pinnacle_status_t st;
    if ((st = pinnacle_fpkt_write_reg(f, PIN_FPKT_REG_CTRL, 0)) != PINNACLE_OK ||
        (st = pinnacle_cfg_op(f->dev, 0x08, 0x00, NULL)) != PINNACLE_OK)
        return st;
    return pinnacle_fpkt_write_reg(f, PIN_FPKT_REG_CTRL, ctrl);
}

pinnacle_status_t pinnacle_fpkt_stop(pinnacle_fpkt_t *f)
{
    return pinnacle_fpkt_write_reg(f, PIN_FPKT_REG_CTRL, 0);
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

const char *pinnacle_fpkt_wallclock(int64_t at_ms, char *buf, size_t cap)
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

const char *pinnacle_fpkt_status_name(int status)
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

/* the running max of a window field; read-and-clear by pinnacle_fpkt_loop_window */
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

void pinnacle_fpkt_loop_window(pinnacle_fpkt_loop_stats_t *s, unsigned gap_ms[2], unsigned cb_us[2],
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

const char *pinnacle_fpkt_loop_summary(const pinnacle_fpkt_loop_stats_t *s, char *buf, size_t cap)
{
    char ga[2][16], ca[2][16], ea[16], ring[256] = "";
    if (s->ring_bytes)
        snprintf(ring, sizeof(ring), "; worker ring %zu KiB, most held %zu KiB, thrown away (ring full) %llu "
                 "transfer(s), %llu bytes, longest put %u us (waiting for its lock %u us)", s->ring_bytes >> 10,
                 s->ring_max_used >> 10, (unsigned long long)s->ring_dropped_transfers,
                 (unsigned long long)s->ring_dropped_bytes, s->ring_max_put_us, s->ring_max_put_wait_us);
    snprintf(buf, cap, "USB thread (%s%s): longest between full completions EP 0x82 %u ms at %s, EP 0x86 %u ms at "
             "%s; longest in a completion %u us at %s / %u us at %s; longest between event-loop returns %u ms at "
             "%s; cut by the stop (delivered) %llu / %llu bytes%s", s->boost[0] ? s->boost : "?",
             s->raw_io ? ", RAW_IO" : "",
             s->max_gap_ms[0], pinnacle_fpkt_wallclock(s->max_gap_at[0], ga[0], sizeof(ga[0])),
             s->max_gap_ms[1], pinnacle_fpkt_wallclock(s->max_gap_at[1], ga[1], sizeof(ga[1])),
             s->max_cb_us[0], pinnacle_fpkt_wallclock(s->max_cb_at[0], ca[0], sizeof(ca[0])),
             s->max_cb_us[1], pinnacle_fpkt_wallclock(s->max_cb_at[1], ca[1], sizeof(ca[1])),
             s->max_events_gap_ms, pinnacle_fpkt_wallclock(s->max_events_gap_at, ea, sizeof(ea)),
             (unsigned long long)s->cancelled_bytes[0], (unsigned long long)s->cancelled_bytes[1], ring);
    return buf;
}

/* WinUSB RAW_IO on (or back off) for one IN endpoint (vendor era: pinnacle_analog.c set_raw_io, before
 * the first submit and off at the end; the read size must fit the pipe's maximum raw I/O size). 1 = on.
 * Elsewhere libusb reports it unsupported and nothing changes. */
static int set_raw_io(pinnacle_device_t *dev, uint8_t ep, unsigned bytes, int enable)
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
    pinnacle_fpkt_data_cb cb;
    void *user;
    volatile int *stop;
    volatile int quit;
    int error;
    unsigned queued[2];
    uint64_t empty_since[2];
    uint64_t last_full_ms[2];   /* last completion of a full transfer (0: the one before was not full) */
    uint64_t stall_until, next_stall;
    const pinnacle_fpkt_loop_cfg_t *cfg;
    pinnacle_fpkt_loop_stats_t *stats;
    pinnacle_fpkt_loop_stats_t dead_stats;   /* late completions after a stuck exit count here */
    /* the worker (cfg ring_bytes) */
    pin_usbring_t *ring;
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
    if (libusb_submit_transfer(x->t) != 0)
        return -1;
    x->queued = 1;
    x->parked = 0;
    x->l->queued[x->ep]++;
    return 0;
}

/* hands one transfer's data on: into the ring (worker) or to cb here (no ring); mu held */
static void deliver(loop_t *l, unsigned ep, const uint8_t *data, size_t len, uint64_t now)
{
    if (l->quit)
        return;
    if (l->ring) {
        if (pin_usbring_put(l->ring, ep, data, len, now) != 0) {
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
    /* vendor era (pinnacle_analog.c slot_cb): whichever thread completes the transfers gets the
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
    pinnacle_fpkt_loop_stats_t *s = l->stats;
    x->queued = 0;
    l->queued[x->ep]--;
    if (t->status == LIBUSB_TRANSFER_COMPLETED) {
        s->transfers[x->ep]++;
        s->bytes[x->ep] += (uint64_t)t->actual_length;
        /* a zero-length completion is no error: counted, nothing to deliver, the read resubmitted */
        if (t->actual_length == 0)
            s->zero_length[x->ep]++;
        else if (t->actual_length < t->length)
            s->short_transfers[x->ep]++;
        /* the gap between two full transfers in a row: the stream flowed, so the time between them is
         * the time nobody reaped (a held event thread or completion path) */
        if (t->actual_length == t->length) {
            if (l->last_full_ms[x->ep]) {
                unsigned g = (unsigned)(now - l->last_full_ms[x->ep]);
                if (g > s->max_gap_ms[x->ep]) {
                    s->max_gap_ms[x->ep] = g;
                    s->max_gap_at[x->ep] = wall_ms();
                }
                win_max(&s->win_gap_ms[x->ep], g);
            }
            l->last_full_ms[x->ep] = now;
        } else {
            l->last_full_ms[x->ep] = 0;
        }
        if (t->actual_length > 0)
            deliver(l, x->ep, t->buffer, (size_t)t->actual_length, now);
    } else if (t->status == LIBUSB_TRANSFER_CANCELLED) {
        /* the stop: a partly filled read still holds whole packets (acap-image.md section 17.1) */
        if (t->actual_length > 0 && !l->error) {
            s->transfers[x->ep]++;
            s->bytes[x->ep] += (uint64_t)t->actual_length;
            s->cancelled_bytes[x->ep] += (uint64_t)t->actual_length;
            deliver(l, x->ep, t->buffer, (size_t)t->actual_length, now);
        }
    } else if (!l->error) {
        if (t->status == LIBUSB_TRANSFER_NO_DEVICE) {
            s->no_device = 1;
            pin_logf(PIN_LOG_WARN, "fpkt: EP 0x%02x: the unit is gone (unplugged or powered off)\n",
                     x->ep ? PINNACLE_EP_AUDIO_IN : PINNACLE_EP_VIDEO_IN);
        } else {
            pin_logf(PIN_LOG_ERROR, "fpkt: EP 0x%02x transfer failed: %s (status %d, %d bytes)\n",
                     x->ep ? PINNACLE_EP_AUDIO_IN : PINNACLE_EP_VIDEO_IN, pinnacle_fpkt_status_name(t->status),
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
 * pin_thread_create_normal), so a slow disk or decoder never competes with the USB thread. */
static void *worker_main(void *arg)
{
    loop_t *l = arg;
    uint8_t *tmp = NULL;
    size_t tmp_cap = 0;
    uint64_t last_tick = now_ms();
    int cb_quit = 0;
    for (;;) {
        unsigned ep = 0;
        size_t n = pin_usbring_take(l->ring, &tmp, &tmp_cap, &ep, NULL, 20);
        if (n && !cb_quit && l->cb(l->user, ep, tmp, n)) {
            cb_quit = 1;
            l->quit = 1;   /* the loop sees it at its next pass (volatile) and cancels */
        }
        uint64_t now = now_ms();
        if (l->cfg->tick && now - last_tick >= 100 && (!pin_usbring_used(l->ring) || now - last_tick >= 1100)) {
            l->cfg->tick(l->user);
            last_tick = now;
        }
        if (!n && l->producer_done && !pin_usbring_used(l->ring))
            break;
    }
    free(tmp);
    return NULL;
}

pinnacle_status_t pinnacle_fpkt_read_loop(pinnacle_fpkt_t *f, const pinnacle_fpkt_loop_cfg_t *cfg_in,
                                          pinnacle_fpkt_data_cb cb, void *user, volatile int *stop,
                                          pinnacle_fpkt_loop_stats_t *stats)
{
    pinnacle_fpkt_loop_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (cfg_in)
        cfg = *cfg_in;
    if (!cfg.transfers)
        cfg.transfers = 16;
    cfg.transfer_bytes = cfg.transfer_bytes / 512 * 512;
    if (!cfg.transfer_bytes)
        cfg.transfer_bytes = 64 * 1024;
    pinnacle_fpkt_loop_stats_t local;
    if (!stats)
        stats = &local;
    memset(stats, 0, sizeof(*stats));

    /* on the heap: a transfer that never completes keeps pointing at it (left behind on a stuck exit) */
    loop_t *lp = calloc(1, sizeof(*lp));
    if (!lp)
        return PINNACLE_ERR_USB_TRANSFER;
    pthread_mutex_init(&lp->mu, NULL);
    lp->cb = cb;
    lp->user = user;
    lp->stop = stop;
    lp->cfg = &cfg;
    lp->stats = stats;
    unsigned neps = cfg.ep2_only ? 1 : 2, n = cfg.transfers * neps;
    xfer_t *xs = calloc(n, sizeof(*xs));
    if (cfg.ring_bytes) {
        lp->ring = pin_usbring_new(cfg.ring_bytes, 0);
        stats->ring_bytes = cfg.ring_bytes;
    }
    if (!xs || (cfg.ring_bytes && (!lp->ring || pin_thread_create_normal(&lp->worker, worker_main, lp) != 0))) {
        pin_usbring_free(lp->ring);
        pthread_mutex_destroy(&lp->mu);
        free(xs);
        free(lp);
        return PINNACLE_ERR_USB_TRANSFER;
    }
    lp->worker_running = cfg.ring_bytes != 0;
    pin_thread_boost_t boost;
    memset(&boost, 0, sizeof(boost));
    if (!cfg.no_boost) {
        pin_thread_boost(&boost);
        snprintf(stats->boost, sizeof(stats->boost), "%s", pin_thread_boost_desc(&boost));
#if defined(__linux__)
        pin_logf(PIN_LOG_INFO, "fpkt: USB thread priority %s; CPU idle-state limit %s\n", stats->boost,
                 pin_thread_boost_latency_desc(&boost));
#else
        pin_logf(PIN_LOG_INFO, "fpkt: USB thread priority %s\n", stats->boost);
#endif
    } else {
        snprintf(stats->boost, sizeof(stats->boost), "not boosted");
    }
    for (unsigned e = 0; e < neps; e++)
        stats->raw_io |= set_raw_io(f->dev, e ? PINNACLE_EP_AUDIO_IN : PINNACLE_EP_VIDEO_IN, cfg.transfer_bytes, 1);
    pinnacle_status_t st = PINNACLE_OK;
    uint64_t t0 = now_ms();
    if (cfg.stall_ms && cfg.stall_every_ms)
        lp->next_stall = t0 + cfg.stall_every_ms;
    /* interleaved, so both endpoints get their first transfers at once. A submit that fails (usbfs
     * memory, say) ends the queueing; the loop runs with what was queued (vendor era: queue_init
     * "only N of M") and fails only when nothing could be queued on an endpoint. */
    pthread_mutex_lock(&lp->mu);
    unsigned nalloc = 0;
    for (unsigned i = 0; i < n; i++) {
        xfer_t *x = &xs[i];
        x->l = lp;
        x->ep = i % neps;
        unsigned char *buf = malloc(cfg.transfer_bytes);
        x->t = libusb_alloc_transfer(0);
        if (!buf || !x->t) {
            free(buf);
            break;
        }
        nalloc = i + 1;
        libusb_fill_bulk_transfer(x->t, f->dev->handle, x->ep ? PINNACLE_EP_AUDIO_IN : PINNACLE_EP_VIDEO_IN, buf,
                                  (int)cfg.transfer_bytes, on_xfer, x, 0);
        x->t->flags = LIBUSB_TRANSFER_FREE_BUFFER;
        if (submit(x) != 0)
            break;
        stats->queued_at_start[x->ep]++;
    }
    (void)nalloc;
    for (unsigned e = 0; e < neps; e++)
        if (!stats->queued_at_start[e])
            st = PINNACLE_ERR_USB_TRANSFER;
    if (st == PINNACLE_OK && stats->queued_at_start[0] + stats->queued_at_start[1] < n)
        pin_logf(PIN_LOG_WARN, "fpkt: only %u + %u of %u reads per endpoint could be queued: running with those\n",
                 stats->queued_at_start[0], stats->queued_at_start[1], cfg.transfers);
    uint64_t last_tick = t0, cancel_ms = 0, last_events = t0;
    int cancelled = 0, stuck = 0;
    /* mu is held from here except around libusb_handle_events and the tick */
    for (;;) {
        unsigned queued = lp->queued[0] + lp->queued[1];
        int quitting = lp->quit || (stop && *stop) || st != PINNACLE_OK;
        if (quitting && !cancelled) {
            for (unsigned i = 0; i < n; i++)
                if (xs[i].queued && libusb_cancel_transfer(xs[i].t) != 0)
                    stats->cancel_failed++;
            cancelled = 1;
            cancel_ms = now_ms();
        }
        if (quitting && queued == 0)
            break;
        /* Bounded exit (hardware round 8: after an IR restart the loop never saw its cancelled
         * transfers complete, so it never returned and the caller hung in pthread_join): give the
         * cancellations PINNACLE_FPKT_CANCEL_MS, then cancel again once and leave; transfers that
         * never came back are leaked, not freed (libusb may still own them). */
        if (quitting && now_ms() - cancel_ms >= PINNACLE_FPKT_CANCEL_MS) {
            if (!stuck) {
                for (unsigned i = 0; i < n; i++)
                    if (xs[i].queued)
                        libusb_cancel_transfer(xs[i].t);
                stuck = 1;
                cancel_ms = now_ms();
                continue;
            }
            stats->stuck_transfers = queued;
            pin_logf(PIN_LOG_ERROR, "fpkt: %u transfer(s) did not complete within %u ms of their cancellation: left "
                     "behind\n", queued, 2 * PINNACLE_FPKT_CANCEL_MS);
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
            note_queue(lp, 0, now);
            if (neps > 1)
                note_queue(lp, 1, now);
        }
        if (!quitting && queued == 0 && !lp->stall_until) {
            /* nothing queued and nothing parked to come back: cannot happen unless every submit failed */
            st = PINNACLE_ERR_USB_TRANSFER;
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
        if (rc < 0 && rc != LIBUSB_ERROR_INTERRUPTED && rc != LIBUSB_ERROR_TIMEOUT && !lp->error) {
            pin_logf(PIN_LOG_ERROR, "fpkt: libusb event handling failed: %s\n", libusb_error_name(rc));
            lp->error = 1;
            lp->quit = 1;
        }
    }
    for (unsigned i = 0; i < n; i++)
        if (xs[i].t)
            libusb_free_transfer(xs[i].t);
    if (st == PINNACLE_OK && lp->error)
        st = PINNACLE_ERR_USB_TRANSFER;
    if (stats->raw_io)
        for (unsigned e = 0; e < neps; e++)
            set_raw_io(f->dev, e ? PINNACLE_EP_AUDIO_IN : PINNACLE_EP_VIDEO_IN, 0, 0);
    if (!cfg.no_boost)
        pin_thread_unboost(&boost);
    /* the worker delivers what is left, then ends; the late completions of a stuck exit (if any) go to
     * dead_stats and are not delivered (the ring is gone with the loop's state below) */
    pin_usbring_t *ring = lp->ring;
    if (lp->worker_running) {
        lp->producer_done = 1;
        pthread_mutex_unlock(&lp->mu);
        pin_usbring_wake(ring);
        pthread_join(lp->worker, NULL);
        pthread_mutex_lock(&lp->mu);
        pin_usbring_stats_t rs;
        pin_usbring_stats(ring, &rs);
        stats->ring_max_used = rs.max_used;
        stats->ring_max_put_us = rs.max_put_us;
        stats->ring_max_put_wait_us = rs.max_put_wait_us;
    }
    if (!stats->stuck_transfers) {   /* else leaked: a late completion still finds its xfer_t and loop_t */
        pthread_mutex_unlock(&lp->mu);
        pthread_mutex_destroy(&lp->mu);
        pin_usbring_free(ring);
        free(xs);
        free(lp);
    } else {
        lp->quit = 1;
        lp->ring = NULL;
        lp->stats = &lp->dead_stats;
        pthread_mutex_unlock(&lp->mu);
        pin_usbring_free(ring);
    }
    return st;
}
