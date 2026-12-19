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

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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
    int quit, error;
    unsigned queued[2];
    uint64_t empty_since[2];
    uint64_t stall_until, next_stall;
    const pinnacle_fpkt_loop_cfg_t *cfg;
    pinnacle_fpkt_loop_stats_t *stats;
    pinnacle_fpkt_loop_stats_t dead_stats;   /* late completions after a stuck exit count here */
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

static void LIBUSB_CALL on_xfer(struct libusb_transfer *t)
{
    xfer_t *x = t->user_data;
    loop_t *l = x->l;
    pthread_mutex_lock(&l->mu);
    uint64_t now = now_ms();
    x->queued = 0;
    l->queued[x->ep]--;
    if (t->status == LIBUSB_TRANSFER_COMPLETED) {
        l->stats->transfers[x->ep]++;
        l->stats->bytes[x->ep] += (uint64_t)t->actual_length;
        /* a zero-length completion is no error: counted, nothing to deliver, the read resubmitted */
        if (t->actual_length == 0)
            l->stats->zero_length[x->ep]++;
        else if (t->actual_length < t->length)
            l->stats->short_transfers[x->ep]++;
        if (t->actual_length > 0 && !l->quit && l->cb(l->user, x->ep, t->buffer, (size_t)t->actual_length))
            l->quit = 1;
    } else if (t->status != LIBUSB_TRANSFER_CANCELLED && !l->error) {
        pin_logf(PIN_LOG_ERROR, "fpkt: EP 0x%02x transfer failed (status %d)\n",
                 x->ep ? PINNACLE_EP_AUDIO_IN : PINNACLE_EP_VIDEO_IN, (int)t->status);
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
    pthread_mutex_unlock(&l->mu);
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
    if (!xs) {
        pthread_mutex_destroy(&lp->mu);
        free(lp);
        return PINNACLE_ERR_USB_TRANSFER;
    }
    pinnacle_status_t st = PINNACLE_OK;
    uint64_t t0 = now_ms();
    if (cfg.stall_ms && cfg.stall_every_ms)
        lp->next_stall = t0 + cfg.stall_every_ms;
    /* interleaved, so both endpoints get their first transfers at once */
    pthread_mutex_lock(&lp->mu);
    for (unsigned i = 0; i < n && st == PINNACLE_OK; i++) {
        xfer_t *x = &xs[i];
        x->l = lp;
        x->ep = i % neps;
        unsigned char *buf = malloc(cfg.transfer_bytes);
        x->t = libusb_alloc_transfer(0);
        if (!buf || !x->t) {
            free(buf);
            st = PINNACLE_ERR_USB_TRANSFER;
            break;
        }
        libusb_fill_bulk_transfer(x->t, f->dev->handle, x->ep ? PINNACLE_EP_AUDIO_IN : PINNACLE_EP_VIDEO_IN, buf,
                                  (int)cfg.transfer_bytes, on_xfer, x, 0);
        x->t->flags = LIBUSB_TRANSFER_FREE_BUFFER;
        if (submit(x) != 0)
            st = PINNACLE_ERR_USB_TRANSFER;
    }
    uint64_t last_tick = t0, cancel_ms = 0;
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
        libusb_handle_events_timeout_completed(f->dev->usb_ctx, &tv, NULL);
        now = now_ms();
        if (cfg.tick && now - last_tick >= 100) {
            cfg.tick(user);
            last_tick = now;
        }
        pthread_mutex_lock(&lp->mu);
    }
    for (unsigned i = 0; i < n; i++)
        if (xs[i].t)
            libusb_free_transfer(xs[i].t);
    if (st == PINNACLE_OK && lp->error)
        st = PINNACLE_ERR_USB_TRANSFER;
    if (!stats->stuck_transfers) {   /* else leaked: a late completion still finds its xfer_t and loop_t */
        pthread_mutex_unlock(&lp->mu);
        pthread_mutex_destroy(&lp->mu);
        free(xs);
        free(lp);
    } else {
        lp->quit = 1;
        lp->stats = &lp->dead_stats;
        pthread_mutex_unlock(&lp->mu);
    }
    return st;
}
