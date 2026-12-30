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

#include "marvin_dvlink.h"
#include "marvin_images.h"
#include "marvin_ui_text.h"

#include "../core/p1394_transport.h"
#include "../core/p1394_transport_tunnel.h"
#include "../core/p1394_transport_i2c_fx2fw.h"
#include "../core/marvin_hw_fpkt.h"
#include "../core/marvin_thread_boost.h"
#include "../core/marvin_log.h"
#include "fx2fw_proto.h"

#include <libusb-1.0/libusb.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define REG_EVENTS   0x55   /* dv: notices (06: fault and INTA#) */
#define REG_LAYER    0x3b   /* dv: the PCI layer (0 = off) */
#define WD_POLL_MS   100u
#define ISO_BUF      (4096u + 8u)

/* Links whose USB reader thread did not stop (streams_off gave up after 5 s): the thread may still
 * touch the link, so marvin_dvlink_free leaks it (and its marvin_fpkt, mutex, buffers) instead. */
static unsigned abandoned_links;      /* __atomic */

struct marvin_dvlink {
    marvin_dvlink_cfg_t cfg;
    marvin_hw_1394_t *l;
    p1394_tunnel_t t;
    p1394_tunnel_i2c_io_t tio;
    marvin_hw_fpkt_t fp;                /* the core read loop's handle (dev only) */

    /* reader side (mu) */
    pthread_mutex_t mu;
    marvin_fpkt_t *pk;
    pthread_t th;
    int thread_running;
    volatile int stop;
    volatile int reader_done;
    marvin_hw_fpkt_loop_stats_t lstats;
    uint64_t usb_bytes;
    /* stream 1: byte ring of [rtype][len lo][len hi][payload]; rtype 0 = a USB loss marker */
    uint8_t *ring;
    size_t ring_cap, ring_head, ring_used;
    uint64_t iso_records, iso_bytes, iso_over, iso_bad_seen, iso_losses;
    int iso_loss_pending;
    int reader_abandoned;               /* the reader thread was left running: never freed, never up again */

    /* caller-thread buffers (per link: two sessions / boxes run at once) */
    uint8_t iso_buf[ISO_BUF];           /* marvin_dvlink_take_iso */

    /* caller side */
    int up, streaming, ir_running;
    marvin_thread_serve_t serve;        /* the caller's priority while the link is up */
    unsigned resets_seen;
    int connected;
    uint16_t node;
    int have_src_guid;                  /* the source's GUID (bus info block) for finding it after a reset */
    uint32_t src_guid_hi, src_guid_lo;
    unsigned restores, restore_fails, ir_starts;
    marvin_dvcap_wd_t wd;
    int wd_init;
    uint64_t wd_last;
    /* register 9c (HDL rev 8): the longest Retry run, read once a second by the watchdog; the most
     * since marvin_dvlink_take_backpressure (mu) */
    uint64_t bp_last;
    int bp_peak;
    uint64_t last_records;
};

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void sleep_ms(unsigned ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* --- reader side (mu held) ------------------------------------------------------------------------ */

static void ring_write(marvin_dvlink_t *lk, unsigned rtype, const uint8_t *p, unsigned len)
{
    uint8_t h[3] = { (uint8_t)rtype, (uint8_t)len, (uint8_t)(len >> 8) };
    for (size_t i = 0; i < 3u + len; i++) {
        uint8_t b = i < 3 ? h[i] : p[i - 3];
        lk->ring[(lk->ring_head + lk->ring_used) % lk->ring_cap] = b;
        lk->ring_used++;
    }
}

/* One record of stream 1 (rtype != 0) into the ring, preceded by the 3-byte loss marker (rtype 0)
 * when a loss is pending. The marker and the record go in together or not at all: the space check
 * covers both. */
static void ring_put(marvin_dvlink_t *lk, unsigned rtype, const uint8_t *p, unsigned len)
{
    size_t need = 3u + len + (lk->iso_loss_pending ? 3u : 0u);
    if (need > lk->ring_cap - lk->ring_used) {
        /* the caller's thread fell behind by the whole ring: this record is lost; the parser must
         * hear of it as a loss before the next record it gets */
        lk->iso_over++;
        lk->iso_loss_pending = 1;
        return;
    }
    if (lk->iso_loss_pending) {
        lk->iso_loss_pending = 0;
        ring_write(lk, 0, NULL, 0);
    }
    ring_write(lk, rtype, p, len);
}

static void on_record(void *user, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len)
{
    marvin_dvlink_t *lk = user;
    if (stream != MARVIN_FPKT_ST_ISO)
        return;
    const marvin_fpkt_stream_stats_t *s = &marvin_fpkt_stats(lk->pk)->stream[MARVIN_FPKT_ST_ISO];
    uint64_t bad = s->lost + s->dropped + s->framing_errors;
    if (bad != lk->iso_bad_seen) {
        lk->iso_bad_seen = bad;
        lk->iso_loss_pending = 1;
    }
    if (rtype == 0)
        return;                         /* 0 is the ring's loss marker; the image never sends it */
    lk->iso_records++;
    lk->iso_bytes += len;
    ring_put(lk, rtype, p, len);
}

void marvin_dvlink_feed_usb(marvin_dvlink_t *lk, unsigned ep, const uint8_t *data, size_t len, uint64_t now_ms)
{
    pthread_mutex_lock(&lk->mu);
    lk->usb_bytes += len;
    marvin_fpkt_feed(lk->pk, ep, data, len, now_ms);
    pthread_mutex_unlock(&lk->mu);
}

static int reader_data(void *user, unsigned ep, const uint8_t *data, size_t len)
{
    marvin_dvlink_feed_usb(user, ep, data, len, mono_ms());
    return 0;
}

static void reader_tick(void *user)
{
    marvin_dvlink_t *lk = user;
    pthread_mutex_lock(&lk->mu);
    marvin_fpkt_poll(lk->pk, mono_ms());
    pthread_mutex_unlock(&lk->mu);
}

static void *reader_main(void *arg)
{
    marvin_dvlink_t *lk = arg;
    marvin_hw_fpkt_loop_cfg_t c;
    memset(&c, 0, sizeof(c));
    c.transfers = lk->cfg.transfers;
    c.transfer_bytes = lk->cfg.transfer_bytes;   /* the policy: 4 KiB with the ZLP firmware (ended early by
                                                  * the image's zero-length packet after idle), else 512 B */
    c.tick = reader_tick;
    /* the parsing (CRC, merge, records) on the loop's worker, not on the USB thread (owner 2026-12-19);
     * 8 MB = ~2 s of DV the worker may fall behind by before data is thrown away (counted) */
    c.ring_bytes = 8u << 20;
    marvin_hw_status_t st = marvin_hw_fpkt_read_loop(&lk->fp, &c, reader_data, lk, &lk->stop, &lk->lstats);
    if (st != MARVIN_HW_OK && !lk->stop)
        marvin_logf(MARVIN_LOG_WARN, "dvlink: the USB reader stopped (%s)\n", marvin_hw_strerror(st));
    lk->reader_done = 1;
    return NULL;
}

const char *marvin_dvlink_failure(const marvin_dvlink_t *lk)
{
    return lk && lk->t.layer_off ? lk->t.layer_why : NULL;
}

/* --- setup ---------------------------------------------------------------------------------------- */

marvin_dvlink_t *marvin_dvlink_new(const marvin_dvlink_cfg_t *cfg)
{
    marvin_dvlink_t *lk = calloc(1, sizeof(*lk));
    if (!lk)
        return NULL;
    lk->cfg = *cfg;
    if (!lk->cfg.transfers || !lk->cfg.transfer_bytes) {
        marvin_hw_usbq_t q;
        marvin_hw_mode_usbq(MARVIN_HW_MODE_DV, marvin_hw_platform_build(), lk->cfg.transfer_bytes, 0, &q);
        if (!lk->cfg.transfers)
            lk->cfg.transfers = q.transfers;
        if (!lk->cfg.transfer_bytes)
            lk->cfg.transfer_bytes = q.transfer_bytes;
    }
    lk->cfg.transfer_bytes = (lk->cfg.transfer_bytes + 511u) / 512u * 512u;
    if (lk->cfg.dev) {
        /* review S2: reads above 512 B only with the firmware's ZEROLENIN (else they lose data at idle) */
        int zl = lk->cfg.bu && marvin_hw_fx2fw_has_zerolenin(&lk->cfg.bu->fw);
        unsigned was = lk->cfg.transfer_bytes;
        if (marvin_hw_mode_usbq_fw(MARVIN_HW_MODE_DV, zl, &lk->cfg.transfer_bytes, &lk->cfg.transfers))
            marvin_logf(MARVIN_LOG_WARN, "dvlink: DV reads %u B -> 512 B (x %u per endpoint): the FX2 firmware does not "
                        "send zero-length packets (no ZEROLENIN in its PROBE reply)\n", was, lk->cfg.transfers);
        marvin_logf(MARVIN_LOG_INFO, "dvlink: FX2 firmware ZEROLENIN: %s\n", zl ? "yes" : "no");
    }
    if (!lk->cfg.iso_ring_bytes)
        lk->cfg.iso_ring_bytes = 32u << 20;
    lk->l = cfg->link;
    lk->ring_cap = lk->cfg.iso_ring_bytes;
    lk->ring = malloc(lk->ring_cap);
    marvin_fpkt_config_t pc;
    memset(&pc, 0, sizeof(pc));
    pc.expect_design = MARVIN_FPKT_DESIGN_DV;
    pc.endpoints = 2;
    pc.timeout_ms = 1000;
    pc.on_record = on_record;
    pc.user = lk;
    lk->pk = marvin_fpkt_new(&pc);
    pthread_mutex_init(&lk->mu, NULL);
    if (!lk->ring || !lk->pk) {
        marvin_dvlink_free(lk);
        return NULL;
    }
    return lk;
}

void marvin_dvlink_free(marvin_dvlink_t *lk)
{
    if (!lk)
        return;
    marvin_dvlink_down(lk);
    if (lk->reader_abandoned) {
        /* its reader thread may still run on lk, lk->pk and the mutex: leak them all */
        marvin_logf(MARVIN_LOG_WARN, "dvlink: the link's USB reader never stopped: the link is left allocated (%u so "
                    "far)\n", __atomic_load_n(&abandoned_links, __ATOMIC_RELAXED));
        return;
    }
    marvin_fpkt_free(lk->pk);
    free(lk->ring);
    pthread_mutex_destroy(&lk->mu);
    free(lk);
}

static int reg_wr(marvin_dvlink_t *lk, uint8_t reg, uint8_t v)
{
    return marvin_hw_bringup_reg_write(lk->cfg.bu, reg, &v, 1);
}

static void say(char *why, size_t cap, const char *s)
{
    if (why && cap)
        snprintf(why, cap, "%s", s);
    marvin_logf(MARVIN_LOG_WARN, "dvlink: %s\n", s);
}

static int streams_on(marvin_dvlink_t *lk, char *why, size_t cap)
{
    marvin_hw_device_t *dev = lk->cfg.dev;
    marvin_hw_bringup_t *bu = lk->cfg.bu;
    int rc = libusb_set_interface_alt_setting(dev->handle, MARVIN_HW_INTERFACE_NUM, MARVIN_HW_ALT_SETTING_CAPTURE);
    if (rc) {
        say(why, cap, "the unit refused its capture setting (SET_INTERFACE 3)");
        return -1;
    }
    if (marvin_hw_fx2fw_line(&bu->fw, FX2FW_LINE_FPGA_BLK, FX2FW_LEVEL_LOW, NULL) != MARVIN_HW_FX2FW_OK) {
        say(why, cap, "the FPGA could not be started (PA3)");
        return -1;
    }
    uint8_t id[4] = { 0 };
    int id_ok = marvin_hw_bringup_reg_read(bu, 0x00, id, 4) == 0;
    char idwhy[200];
    if (marvin_image_running_check(-1, id_ok, id, MARVIN_FPKT_DESIGN_DV, idwhy, sizeof(idwhy)) != MARVIN_RUNNING_OK) {
        char m[240];
        snprintf(m, sizeof(m), "the DV capture cannot start: %s", idwhy);
        say(why, cap, m);
        return -1;
    }
    if (reg_wr(lk, REG_EVENTS, 0x06) != 0 || reg_wr(lk, MARVIN_FPKT_REG_FX2, 0) != 0) {
        say(why, cap, "the DV image's set-up failed");
        return -1;
    }
    lk->fp.dev = dev;
    lk->fp.magic = id[0];
    lk->fp.design = id[1];
    lk->fp.version = id[2];
    lk->fp.revision = id[3];
    lk->stop = 0;
    lk->reader_done = 0;
    if (pthread_create(&lk->th, NULL, reader_main, lk) != 0) {
        say(why, cap, "no thread for the USB reader");
        return -1;
    }
    lk->thread_running = 1;
    lk->streaming = 1;
    sleep_ms(100);                     /* the reads queued before the first packets come */
    if (reg_wr(lk, MARVIN_FPKT_REG_CTRL, 0) != 0 || marvin_hw_fx2fw_fifo_reset(&bu->fw) != MARVIN_HW_FX2FW_OK ||
        reg_wr(lk, MARVIN_FPKT_REG_CTRL, MARVIN_FPKT_CTRL_STREAMS) != 0) {
        say(why, cap, "the DV image's streams did not start");
        return -1;
    }
    return 0;
}

static void streams_off(marvin_dvlink_t *lk)
{
    if (!lk->streaming)
        return;
    if (lk->cfg.bu)
        reg_wr(lk, MARVIN_FPKT_REG_CTRL, 0);
    sleep_ms(30);
    lk->stop = 1;
    if (lk->thread_running) {
        /* bounded: the read loop returns within ~2 s of the stop even with stuck transfers */
        uint64_t t0 = mono_ms();
        while (!lk->reader_done && mono_ms() - t0 < 5000)
            sleep_ms(10);
        if (lk->reader_done) {
            pthread_join(lk->th, NULL);
        } else {
            /* abandoned: the thread may still use lk; marvin_dvlink_free leaks the link, and it never
             * comes up again (a new reader would share lk->stop with the old one) */
            pthread_detach(lk->th);
            lk->reader_abandoned = 1;
            unsigned na = __atomic_add_fetch(&abandoned_links, 1u, __ATOMIC_RELAXED);
            marvin_logf(MARVIN_LOG_ERROR, "dvlink: the USB reader did not stop within 5 s: abandoned (%u link(s) so "
                        "far); replug the unit\n", na);
        }
        lk->thread_running = 0;
    }
    lk->streaming = 0;
    /* the summary: the queue and how close the host came to letting it run dry */
    marvin_logf(MARVIN_LOG_INFO, "dvlink: USB reads %u x %u B per endpoint (~%u ms of DV over both); longest with none "
                "queued: EP 0x82 %u ms, EP 0x86 %u ms; transfers %llu / %llu, bytes %llu / %llu, ended early by a "
                "zero-length packet %llu / %llu (with no data %llu / %llu)\n", lk->cfg.transfers,
                lk->cfg.transfer_bytes,
                (unsigned)((uint64_t)lk->cfg.transfers * lk->cfg.transfer_bytes * 2 / 3700u),
                lk->lstats.max_queue_empty_ms[0], lk->lstats.max_queue_empty_ms[1],
                (unsigned long long)lk->lstats.transfers[0], (unsigned long long)lk->lstats.transfers[1],
                (unsigned long long)lk->lstats.bytes[0], (unsigned long long)lk->lstats.bytes[1],
                (unsigned long long)lk->lstats.short_transfers[0], (unsigned long long)lk->lstats.short_transfers[1],
                (unsigned long long)lk->lstats.zero_length[0], (unsigned long long)lk->lstats.zero_length[1]);
    char th[512];
    marvin_logf(lk->lstats.ring_dropped_transfers ? MARVIN_LOG_WARN : MARVIN_LOG_INFO, "dvlink: %s\n",
                marvin_hw_fpkt_loop_summary(&lk->lstats, th, sizeof(th)));
}

int marvin_dvlink_up(marvin_dvlink_t *lk, char *why, size_t cap)
{
    if (lk->up)
        return 0;
    if (!lk->cfg.dev || !lk->cfg.bu || !lk->l) {
        say(why, cap, "no device");
        return -1;
    }
    if (lk->reader_abandoned) {
        say(why, cap, "an earlier USB reader of this link never stopped; replug the unit");
        return -1;
    }
    pthread_mutex_lock(&lk->mu);
    lk->ring_head = lk->ring_used = 0;
    lk->iso_loss_pending = 0;
    pthread_mutex_unlock(&lk->mu);
    if (streams_on(lk, why, cap) != 0) {
        marvin_dvlink_down(lk);
        return -1;
    }
    p1394_init(lk->l, lk->cfg.dev);
    p1394_tunnel_i2c_t bus;
    p1394_tunnel_io_t io;
    p1394_tunnel_i2c_fx2fw(&bus, &lk->cfg.bu->fw);
    p1394_tunnel_io_i2c(&io, &lk->tio, &bus);
    lk->tio.batch_max = P1394_I2C_BATCH_MAX;   /* AT packets: up to 5 RAM writes per I2C write, as dvout */
    p1394_tunnel_config_t tc;
    p1394_tunnel_config_default(&tc);
    tc.phy_disable_ports = 0;          /* hardware round 4: no port disabled (the socket is on port 0) */
    p1394_tunnel_attach(lk->l, &lk->t, &io, &tc);
    marvin_hw_progress(lk->cfg.dev, "Starting FireWire", -1);
    if (p1394_link_init(lk->l) != 0) {
        char m[160];
        snprintf(m, sizeof(m), "the FireWire link did not come up (%s)", lk->l->step ? lk->l->step : "?");
        say(why, cap, m);
        marvin_dvlink_down(lk);
        return -1;
    }
    lk->up = 1;
    marvin_thread_serve_begin(&lk->serve);  /* this thread owes the camera its write responses within 100 ms */
    lk->resets_seen = lk->l->bus_resets;
    if (lk->t.guid_locked)
        marvin_logf(MARVIN_LOG_WARN, "dvlink: the FW3226 keeps a GUID an earlier writer set (%08x %08x): our node "
                    "publishes it until the unit loses power\n", lk->t.guid_hi, lk->t.guid_lo);
    marvin_logf(MARVIN_LOG_INFO, "dvlink: link up, node %u of %d (dv HDL revision %u)\n", lk->l->local_node & 0x3f,
                lk->l->node_count, lk->fp.revision);
    return 0;
}

int marvin_dvlink_find_source(marvin_dvlink_t *lk)
{
    marvin_hw_device_t *dev = lk->cfg.dev;
    if (!lk->up)
        return -1;
    marvin_dvlink_release_source(lk);
    dev->camera_node = 0;
    dev->camera_vendor[0] = dev->camera_model[0] = 0;
    dev->camera_vendor_id = dev->camera_model_id = 0;
    dev->camera_guid_hi = dev->camera_guid_lo = 0;
    dev->node_count = lk->l->node_count;
    uint16_t node = 0;
    uint32_t ompr = 0, opcr = 0;
    int have_opcr = 0;
    int found = p1394_find_camera(lk->l, &node, &ompr) == 0 && node;
    if (found) {
        dev->camera_node = node;
        p1394_read_identity(lk->l, node, &dev->camera_vendor_id, &dev->camera_model_id, dev->camera_vendor,
                            sizeof(dev->camera_vendor), dev->camera_model, sizeof(dev->camera_model));
        lk->have_src_guid = p1394_node_guid(lk->l, node, &lk->src_guid_hi, &lk->src_guid_lo) == 0;
        if (lk->have_src_guid) {
            dev->camera_guid_hi = lk->src_guid_hi;
            dev->camera_guid_lo = lk->src_guid_lo;
        }
        if (!lk->have_src_guid)
            marvin_logf(MARVIN_LOG_WARN, "dvlink: the source's GUID could not be read (after a bus reset it is "
                        "looked for under its old node ID)\n");
        if (p1394_connect(lk->l, node, &opcr) == 0) {
            lk->connected = 1;
            lk->node = node;
            have_opcr = 1;
        } else if (p1394_read_quadlet(lk->l, node, P1394_CSR_OPCR(0), &opcr) == 0) {
            have_opcr = 1;
        }
    }
    dev->pcr_connected = lk->connected;
    dev->iso_channel = (int)marvin_dvcap_channel(-1, have_opcr, opcr, NULL);
    char src[200] = "no source on the bus";
    if (found) {
        char who[160];
        marvin_dvlink_source_text(node, dev->camera_vendor, dev->camera_model, dev->camera_vendor_id,
                                  dev->camera_model_id, who, sizeof(who));
        snprintf(src, sizeof(src), "source %s", who);
    }
    marvin_logf(MARVIN_LOG_INFO, "dvlink: %s; channel %d%s\n", src, dev->iso_channel,
                lk->connected ? " (connected on its oPCR[0])" : "");
    return found ? 0 : 1;
}

int marvin_dvlink_bus_watch(marvin_dvlink_bus_watch_t *w, uint32_t selfid_count, double since_start_s)
{
    uint32_t old = w->sig;
    int first = !w->valid;
    w->sig = selfid_count;
    w->valid = 1;
    if (first || selfid_count == old)
        return 0;
    /* bits 10:2: the self-ID size, so the node count */
    int same_topology = ((selfid_count ^ old) & 0x7fcu) == 0;
    return !(same_topology && since_start_s < 3.0);
}

void marvin_dvlink_source_text(uint16_t node, const char *vendor, const char *model, uint32_t vendor_id,
                               uint32_t model_id, char *out, size_t cap)
{
    if (!out || !cap)
        return;
    vendor = vendor ? vendor : "";
    model = model ? model : "";
    unsigned n = node & 0x3fu;
    if (vendor[0] || model[0]) {
        snprintf(out, cap, "node %u, %s%s%s", n, vendor, vendor[0] && model[0] ? " " : "", model);
        return;
    }
    const char *brand = marvin_ui_camera_vendor_name(vendor_id);
    snprintf(out, cap, "node %u%s%s (vendor %06x, model %06x; no name in its ROM)", n, brand ? ", " : "",
             brand ? brand : "", (unsigned)(vendor_id & 0xffffffu), (unsigned)(model_id & 0xffffffu));
}

void marvin_dvlink_release_source(marvin_dvlink_t *lk)
{
    if (lk->connected && lk->up && !lk->t.layer_off) {
        uint32_t v = 0;
        if (p1394_disconnect(lk->l, lk->node, &v) != 0)
            marvin_logf(MARVIN_LOG_WARN, "dvlink: releasing the source's oPCR[0] failed\n");
    }
    lk->connected = 0;
    if (lk->cfg.dev)
        lk->cfg.dev->pcr_connected = 0;
}

int marvin_dvlink_ir_start(marvin_dvlink_t *lk)
{
    if (!lk->up)
        return -1;
    if (p1394_ir_start(lk->l, (unsigned)lk->cfg.dev->iso_channel) != 0) {
        marvin_logf(MARVIN_LOG_WARN, "dvlink: IR start failed (%s), ContextControl %08x\n", lk->l->step ? lk->l->step : "",
                    lk->t.ir_ctl_read);
        return -1;
    }
    lk->ir_running = 1;
    lk->ir_starts++;
    uint64_t now = mono_ms();
    marvin_dvcap_wd_init(&lk->wd, 1, now);
    lk->wd_init = 1;
    lk->wd_last = now;
    marvin_dvcap_wd_in_t w0;
    memset(&w0, 0, sizeof(w0));
    w0.now_ms = now;
    w0.regs_ok = p1394_tunnel_ir_status3(lk->l, &w0.s99, &w0.p9a, &w0.r9b) == 0;
    marvin_dvcap_wd_poll(&lk->wd, &w0, NULL);
    return 0;
}

int marvin_dvlink_ir_stop(marvin_dvlink_t *lk)
{
    if (!lk->ir_running)
        return 0;
    lk->ir_running = 0;
    return p1394_ir_stop(lk->l);
}

unsigned marvin_dvlink_take_iso(marvin_dvlink_t *lk, marvin_fpkt_record_fn fn, void (*usb_loss)(void *user), void *user,
                                unsigned max)
{
    uint8_t *buf = lk->iso_buf;        /* only the link's caller thread takes */
    const unsigned bufcap = (unsigned)sizeof(lk->iso_buf);
    unsigned n = 0;
    for (;;) {
        if (max && n >= max)
            break;
        pthread_mutex_lock(&lk->mu);
        if (lk->ring_used < 3) {
            pthread_mutex_unlock(&lk->mu);
            break;
        }
        uint8_t h[3];
        for (int i = 0; i < 3; i++)
            h[i] = lk->ring[(lk->ring_head + (size_t)i) % lk->ring_cap];
        unsigned len = h[1] | (unsigned)h[2] << 8;
        for (unsigned i = 0; i < len && i < bufcap; i++)
            buf[i] = lk->ring[(lk->ring_head + 3u + i) % lk->ring_cap];
        lk->ring_head = (lk->ring_head + 3u + len) % lk->ring_cap;
        lk->ring_used -= 3u + len;
        pthread_mutex_unlock(&lk->mu);
        if (h[0] == 0) {
            lk->iso_losses++;
            if (usb_loss)
                usb_loss(user);
            continue;
        }
        if (fn)
            fn(user, MARVIN_FPKT_ST_ISO, h[0], buf, len > bufcap ? bufcap : len);
        n++;
    }
    return n;
}

/* A bus reset: the topology again, then our point-to-point connection re-established on the
 * source, found again by its GUID (p1394_restore_connection: IEC 61883-1, within 1 s; a count the
 * reset cleared is incremented again, a kept one left alone). A source that is gone, or a failed
 * restore, clears connected, so the release never touches a plug we no longer own. */
static void bus_reset(marvin_dvlink_t *lk)
{
    lk->resets_seen = lk->l->bus_resets;
    if (p1394_read_topology(lk->l) == 0 && lk->cfg.dev)
        lk->cfg.dev->node_count = lk->l->node_count;
    if (!lk->connected)
        return;
    uint16_t node = lk->node;
    uint32_t cur = 0;
    int kept = 0;
    int r = p1394_restore_connection(lk->l, lk->have_src_guid, lk->src_guid_hi, lk->src_guid_lo, &node, &cur, &kept);
    if (r != 0) {
        lk->restore_fails++;
        lk->connected = 0;
        if (lk->cfg.dev) {
            lk->cfg.dev->pcr_connected = 0;
            if (r == -1)
                lk->cfg.dev->camera_node = 0;
        }
        if (r == -1)
            marvin_logf(MARVIN_LOG_WARN, "dvlink: after a bus reset the source (GUID %08x %08x) is no longer on the bus\n",
                        lk->src_guid_hi, lk->src_guid_lo);
        else
            marvin_logf(MARVIN_LOG_WARN, "dvlink: re-establishing the connection on the source's oPCR[0] after a bus "
                        "reset failed\n");
        return;
    }
    if (node != lk->node)
        marvin_logf(MARVIN_LOG_INFO, "dvlink: after a bus reset the source moved from node %u to %u\n", lk->node & 0x3f,
                    node & 0x3f);
    lk->node = node;
    if (lk->cfg.dev)
        lk->cfg.dev->camera_node = node;
    lk->restores++;
    unsigned ch = (cur >> 16) & 0x3f;
    if (lk->cfg.dev && lk->cfg.dev->iso_channel >= 0 && ch != (unsigned)lk->cfg.dev->iso_channel)
        marvin_logf(MARVIN_LOG_WARN, "dvlink: after a bus reset the source's oPCR[0] names channel %u, IR listens on %d\n",
                    ch, lk->cfg.dev->iso_channel);
    marvin_logf(MARVIN_LOG_INFO, "dvlink: connection re-established after a bus reset (oPCR[0] %08x%s)\n", cur,
                kept ? ", count kept by the device" : "");
}

int marvin_dvlink_service(marvin_dvlink_t *lk, unsigned ms)
{
    if (!lk->up)
        return -1;
    int reset = 0;
    if (p1394_pump(lk->l, ms) < 0) {
        if (lk->reader_done)
            return -1;
        if (lk->tio.drain_fails >= 20) {
            marvin_logf(MARVIN_LOG_WARN, "dvlink: the image's event drain cannot be read any more\n");
            return -1;
        }
    }
    p1394_async_service(lk->l);
    if (lk->l->bus_resets != lk->resets_seen) {
        bus_reset(lk);
        reset = 1;
    }
    if (lk->t.layer_off) {
        marvin_logf(MARVIN_LOG_ERROR, "dvlink: the FireWire link is lost: %s\n", lk->t.layer_why);
        return -1;
    }
    if (lk->thread_running && lk->reader_done)
        return -1;
    return reset;
}

int marvin_dvlink_watchdog(marvin_dvlink_t *lk, int quiet)
{
    if (!lk->ir_running || !lk->wd_init)
        return 0;
    uint64_t now = mono_ms();
    if (now - lk->wd_last < WD_POLL_MS)
        return 0;
    lk->wd_last = now;
    marvin_dvcap_wd_in_t wi;
    memset(&wi, 0, sizeof(wi));
    wi.now_ms = now;
    wi.quiet = quiet;
    wi.regs_ok = p1394_tunnel_ir_status3(lk->l, &wi.s99, &wi.p9a, &wi.r9b) == 0;
    uint8_t bp = 0;
    int bp_ok = now - lk->bp_last >= 1000 && p1394_tunnel_ir_backpressure(lk->l, &bp) == 0;
    if (bp_ok)
        lk->bp_last = now;
    pthread_mutex_lock(&lk->mu);
    wi.records = lk->iso_records;
    if (bp_ok && (int)bp > lk->bp_peak)
        lk->bp_peak = bp;
    pthread_mutex_unlock(&lk->mu);
    wi.had_data = wi.records > lk->last_records || wi.records > 0;
    if (marvin_dvcap_wd_wants_ctl(&lk->wd, &wi))
        wi.ctl_ok = p1394_reg_read(lk->l, P1394_OHCI_IR_CTX(lk->t.cfg.ir_context) + P1394_OHCI_CTX_SET, &wi.ctl) == 0;
    int why = marvin_dvcap_wd_poll(&lk->wd, &wi, NULL);
    if (why == MARVIN_DVCAP_WD_NONE)
        return 0;
    marvin_logf(MARVIN_LOG_INFO, "dvlink: %s: IR restarted\n", marvin_dvcap_wd_reason(why));
    p1394_ir_stop(lk->l);
    int rr = p1394_ir_start(lk->l, (unsigned)lk->cfg.dev->iso_channel);
    uint8_t p9a = 0, r9b = 0;
    int ok = p1394_tunnel_ir_status3(lk->l, NULL, &p9a, &r9b) == 0;
    marvin_dvcap_wd_restarted(&lk->wd, why, mono_ms(), ok, p9a, r9b);
    if (rr != 0) {
        lk->ir_running = 0;
        return -1;
    }
    lk->ir_starts++;
    return 1;
}

void marvin_dvlink_down(marvin_dvlink_t *lk)
{
    if (lk->up) {
        marvin_dvlink_ir_stop(lk);
        marvin_dvlink_release_source(lk);
        p1394_reg_write(lk->l, P1394_OHCI_INT_MASK_CLEAR, 0xffffffffu);   /* INTA# released (docs/reference/fpga-dv.md#inta-interrupts) */
        p1394_reg_write(lk->l, P1394_OHCI_HC_CONTROL_CLEAR, P1394_HC_LINK_ENABLE);
        p1394_reg_write(lk->l, P1394_OHCI_HC_CONTROL_CLEAR, P1394_HC_LPS);
        p1394_tunnel_ctl(&lk->t, 0);
        lk->up = 0;
        marvin_thread_serve_end(&lk->serve);
    }
    if (lk->streaming) {
        if (lk->cfg.bu)
            reg_wr(lk, REG_LAYER, 0);  /* the layer off (also if link_init stopped half-way) */
        streams_off(lk);
    }
    if (lk->cfg.bu && lk->cfg.bu->open)
        marvin_hw_bringup_quiesce(lk->cfg.bu);
    if (lk->l) {
        p1394_log_times(lk->l);
        p1394_set_transport(lk->l, NULL, NULL);
    }
}

unsigned marvin_dvlink_abandoned(void)
{
    return __atomic_load_n(&abandoned_links, __ATOMIC_RELAXED);
}

int marvin_dvlink_is_up(const marvin_dvlink_t *lk)
{
    return lk && lk->up;
}

int marvin_dvlink_take_backpressure(marvin_dvlink_t *lk, int *ticks)
{
    *ticks = 0;
    pthread_mutex_lock(&lk->mu);
    *ticks = lk->bp_peak;
    lk->bp_peak = 0;
    pthread_mutex_unlock(&lk->mu);
    return 0;
}

void marvin_dvlink_get_stats(marvin_dvlink_t *lk, marvin_dvlink_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&lk->mu);
    out->usb_bytes = lk->usb_bytes;
    out->iso_records = lk->iso_records;
    out->iso_bytes = lk->iso_bytes;
    out->iso_ring_overflows = lk->iso_over;
    out->fpkt = *marvin_fpkt_stats(lk->pk);
    pthread_mutex_unlock(&lk->mu);
    out->iso_usb_losses = lk->iso_losses;
    out->event_records = lk->tio.drain_records;
    out->event_losses = lk->tio.drain_gaps + lk->tio.pend_over + lk->t.events_lost;
    out->bus_resets = lk->l ? lk->l->bus_resets : 0;
    out->connection_restores = lk->restores;
    out->connection_restore_failures = lk->restore_fails;
    out->ir_starts = lk->ir_starts;
    out->hdl_revision = lk->fp.revision;
    out->wd = lk->wd;
    out->max_queue_empty_ms[0] = lk->lstats.max_queue_empty_ms[0];
    out->max_queue_empty_ms[1] = lk->lstats.max_queue_empty_ms[1];
    for (int i = 0; i < 2; i++) {
        out->usb_zero_length[i] = lk->lstats.zero_length[i];
        out->usb_short[i] = lk->lstats.short_transfers[i];
        out->usb_max_gap_ms[i] = lk->lstats.max_gap_ms[i];
        out->usb_max_cb_us[i] = lk->lstats.max_cb_us[i];
    }
    out->usb_max_events_gap_ms = lk->lstats.max_events_gap_ms;
    out->usb_ring_dropped_bytes = lk->lstats.ring_dropped_bytes;
}
