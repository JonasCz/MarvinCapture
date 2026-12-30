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

/*
 * The DV / HDV link of the session engine: our dv image over our FX2 firmware, the host 1394 stack
 * on the tunnel transport, isochronous receive. What MarvinFpgaTool fw-1394 / fw-dv-capture proved
 * on hardware (docs/reference/fpga-dv.md#hardware-results, #ir-parser-and-resync), as the app's path:
 *
 *   up        alt 3, PA3 low (the image's I2C block running), the dv image's identity, event set-up
 *             (55 = 06, 05 = 0), a USB reader thread on EP 0x82 + 0x86 (marvin_fpkt merge), streams
 *             on, the tunnel attached, OHCI link_init (GUID into the FW3226).
 *   source    the first other node with an oMPR (p1394_find_camera), its name, our point-to-point
 *             connection on its oPCR[0], the receive channel (marvin_dvcap_channel).
 *   ir        IR on that channel; the image's records of stream 1 queue up for the caller's thread
 *             (marvin_dvlink_take_iso); the watchdog (marvin_dvcap_wd) restarts a desynced / dead /
 *             silent context.
 *   service   pump (the event drain over I2C: AR packets, AT status, self-IDs; the keep-alive), owed write
 *             responses, AT queue (async AV/C of marvin_deck), a bus reset: topology again, the source
 *             found again by its GUID and our connection re-established (IEC 61883-1: within 1 s).
 *   down      IR off, connection released, link off, the PCI layer off, streams off, PA3 high.
 *
 * The reader thread only runs marvin_fpkt and puts the IR records into a byte ring the caller drains. Replies and DMA
 * events come over I2C (p1394_tunnel_io_i2c). Everything but the reader runs on the caller's thread.
 */

#ifndef MARVIN_DVLINK_H
#define MARVIN_DVLINK_H

#include "marvin_fpkt.h"
#include "marvin_dvcap.h"

#include "../core/marvin_hw_1394.h"
#include "../core/marvin_hw_bringup.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct marvin_dvlink marvin_dvlink_t;

typedef struct {
    marvin_hw_device_t *dev;       /* NULL: no device (tests feed marvin_dvlink_feed_usb) */
    marvin_hw_bringup_t *bu;       /* our firmware on dev, the dv image loaded */
    marvin_hw_1394_t *link;        /* the session's link (marvin_deck uses it): p1394_init'ed here */
    unsigned transfers;            /* USB reads queued per endpoint (0: the core's policy for the dv mode,
                                    * marvin_hw_mode_usbq: ~500 ms of DV over both endpoints) */
    unsigned transfer_bytes;       /* bytes per read, multiple of 512 (0: the policy's; 4 KiB: the dv image
                                    * ends a read with a zero-length packet once the stream is idle, so
                                    * event records reach the stack within ~2.2 ms; 512: one read per
                                    * packet). With a device, marvin_dvlink_new clamps it to 512 B (more
                                    * transfers, same bytes queued) unless bu's firmware advertises
                                    * FX2FW_FEAT_ZEROLENIN (marvin_hw_mode_usbq_fw) */
    unsigned iso_ring_bytes;       /* IR record ring (default 32 MB: ~9 s of DV) */
} marvin_dvlink_cfg_t;

typedef struct {
    /* USB / stream side */
    uint64_t usb_bytes;
    uint64_t iso_records, iso_bytes, iso_ring_overflows, iso_usb_losses;
    uint64_t event_records, event_losses;     /* the event drain (I2C): records, places where some were lost */
    marvin_fpkt_stats_t fpkt;      /* marvin_fpkt's counters (copied at each take) */
    /* link side */
    unsigned bus_resets;
    unsigned connection_restores, connection_restore_failures;
    unsigned ir_starts;
    unsigned hdl_revision;         /* the running dv image's (register 03) */
    marvin_dvcap_wd_t wd;          /* the watchdog's counters */
    unsigned max_queue_empty_ms[2];
    uint64_t usb_zero_length[2];   /* reads ended by a zero-length packet with no data (EP 0x82 / 0x86) */
    uint64_t usb_short[2];         /* reads ended early with data (by the dv image's ZLP after idle) */
    /* a held USB thread (marvin_hw_fpkt_loop_stats_t): longest between full completions, longest in a
     * completion, longest between event-loop returns; the reader's worker ring dropped (full) */
    unsigned usb_max_gap_ms[2], usb_max_cb_us[2], usb_max_events_gap_ms;
    uint64_t usb_ring_dropped_bytes;
} marvin_dvlink_stats_t;

marvin_dvlink_t *marvin_dvlink_new(const marvin_dvlink_cfg_t *cfg);
void marvin_dvlink_free(marvin_dvlink_t *lk);

/* The link up (see above). 0, or -1 with the reason in why. */
int marvin_dvlink_up(marvin_dvlink_t *lk, char *why, size_t cap);

/* The DV source: fills dev->camera_node (0: none on the bus), camera_vendor / model, node_count,
 * connects to its oPCR[0] and chooses the channel (dev->iso_channel, dev->pcr_connected). 0 when a
 * source was found, 1 when none (the link stays up, listening on the broadcast channel), -1 on an
 * error. */
int marvin_dvlink_find_source(marvin_dvlink_t *lk);
/* Releases our connection (if any). */
void marvin_dvlink_release_source(marvin_dvlink_t *lk);
/* The source for the log: "node 1, Sony DCR-TRV900" from its ROM's texts; without them the brand
 * of its company id and the ids ("node 1, Sony (vendor 080046, model 000001; no name in its ROM)"),
 * "node 1 (vendor 123456, model 000001; no name in its ROM)" for an unknown company. node is the
 * 16-bit node ID (the low 6 bits are printed). */
void marvin_dvlink_source_text(uint16_t node, const char *vendor, const char *model, uint32_t vendor_id,
                               uint32_t model_id, char *out, size_t cap);

/* The bus watch: the SelfIDCount value the running pass was set up for. All zero before the first
 * reading. */
typedef struct {
    uint32_t sig;
    int valid;
} marvin_dvlink_bus_watch_t;
/* A SelfIDCount reading, since_start_s after the current pass began. 1: the bus changed, look for
 * the source again. The reading becomes the new baseline, so one change is one re-scan. A reset
 * with the same node count in the first 3 s is the camera's answer to our own and no change. */
int marvin_dvlink_bus_watch(marvin_dvlink_bus_watch_t *w, uint32_t selfid_count, double since_start_s);

/* IR on dev->iso_channel / off. 0 or -1. */
int marvin_dvlink_ir_start(marvin_dvlink_t *lk);
int marvin_dvlink_ir_stop(marvin_dvlink_t *lk);

/* Hands the queued IR records to fn (marvin_fpkt_record_fn, stream 1) on the caller's thread, at most
 * max records (0 = all queued). A USB-side loss of stream 1 before a record is reported first with
 * usb_loss(user). Returns the records handed over. */
unsigned marvin_dvlink_take_iso(marvin_dvlink_t *lk, marvin_fpkt_record_fn fn, void (*usb_loss)(void *user), void *user,
                                unsigned max);

/* Serves the bus for up to ms (pump, owed responses, async AT queue, bus resets with the connection
 * restored). Returns 0, 1 when a bus reset was seen in this call, -1 when the image's layer went
 * off or the USB reader stopped (the link is gone: down + up again). */
int marvin_dvlink_service(marvin_dvlink_t *lk, unsigned ms);

/* Why the device's FireWire side went off (marvin_dvlink_service returned -1 for it), NULL when it did not. */
const char *marvin_dvlink_failure(const marvin_dvlink_t *lk);

/* The IR watchdog, about every 100 ms while IR runs (cheap otherwise: it returns at once). 1 when it
 * restarted IR (the caller then restarts its record parser: marvin_dvunits_ir_restart), 0 when not,
 * -1 when a restart failed. quiet: the deck sends nothing now and is not expected to (it winds, or was just told to play):
 * silence is no reason then. */
int marvin_dvlink_watchdog(marvin_dvlink_t *lk, int quiet);

/* Everything off (see above); safe at any stage and more than once. */
void marvin_dvlink_down(marvin_dvlink_t *lk);

int marvin_dvlink_is_up(const marvin_dvlink_t *lk);
/* Links (process-wide) whose USB reader thread did not stop within 5 s at streams off: such a link
 * is never brought up again and marvin_dvlink_free leaks it rather than free memory the thread may
 * still use (logged). */
unsigned marvin_dvlink_abandoned(void);
void marvin_dvlink_get_stats(marvin_dvlink_t *lk, marvin_dvlink_stats_t *out);
/* The longest PCI Retry run (register 9c, 34 us ticks) the watchdog read since the last call, and starts
 * over. 0. */
int marvin_dvlink_take_backpressure(marvin_dvlink_t *lk, int *ticks);

/* The reader thread's entry (also for tests without a device): one completed bulk transfer of
 * endpoint ep (0 = EP 0x82, 1 = EP 0x86). Thread-safe. */
void marvin_dvlink_feed_usb(marvin_dvlink_t *lk, unsigned ep, const uint8_t *data, size_t len, uint64_t now_ms);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_DVLINK_H */
