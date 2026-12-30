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
 * The virtual deck's 1394 target side over any p1394 transport (our dvout image's PCI tunnel,
 * docs/reference/host-1394.md#isochronous-transmit-host-side). The counterpart of pout_hw_link's request
 * handling, without its device and transport code: the caller owns a marvin_hw_1394_t that is
 * already set up (p1394_init, the tunnel transport attached, rom_avc_unit = 1 before
 * p1394_link_init) and hands it in. No libusb call is made from here.
 *
 * What it does:
 *   - installs a request handler (p1394_set_request_handler) that parses each request, applies it
 *     to the plug registers (pout_csr_handle: oMPR / oPCR reads and compare-swap locks, FCP
 *     command writes) and queues what is owed: the response, the FCP frame, a plug change;
 *   - pout_tun_link_pump() / _service() send the owed responses with p1394_submit() and run the
 *     AV/C and plug callbacks, outside the handler (p1394_submit pumps, so it must not be called
 *     from inside p1394_pump());
 *   - each AV/C response goes to the sender's FCP_RESPONSE (pout_csr_fcp_write);
 *   - bus resets (l->bus_resets, reported by the transport) clear the plugs and drop what was
 *     still owed to the old generation;
 *   - latency of each AV/C answer (FCP write arrival to its response acked) against the 100 ms
 *     budget, and counters.
 *
 * Threads: none of this is thread-safe; the thread that pumps the link calls everything here.
 *
 * Typical loop:
 *   pout_tun_link_create(&k, &l, &cfg);
 *   for (;;) { if (pout_tun_link_pump(k, 10) < 0) break;
 *              if (pout_tun_link_bus_resets(k) != seen) { stop the IT context; pout_tun_link_rescan(k); ... }
 *              pout_tun_link_tx(k, &ch, &sp) -> start / stop the stream }
 *   pout_tun_link_destroy(k);
 */

#ifndef POUT_TUN_LINK_H
#define POUT_TUN_LINK_H

#include "pout_csr.h"
#include "marvin_hw_1394.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pout_tun_link pout_tun_link_t;

/* The same shapes as pout_link_avc_fn / pout_link_plug_fn (pout_hw_link.h), so one callback
 * serves both links. avc: an AV/C command frame from node src; write the response into resp
 * (cap bytes) and return its length, 0 for none. plug: a controller's lock changed whether
 * (tx_on) and where (channel, speed = OHCI spd code) we transmit; also called with tx_on 0 when
 * a bus reset cleared a connection. Both run from pout_tun_link_pump()/_service(), never from
 * inside p1394_pump(), so they may talk to the link. */
typedef int (*pout_tun_avc_fn)(void *user, uint16_t src, const uint8_t *cmd, unsigned len,
                               uint8_t *resp, unsigned cap);
typedef void (*pout_tun_plug_fn)(void *user, int tx_on, unsigned channel, unsigned speed);

typedef struct {
    unsigned max_packet;      /* bytes per isochronous packet: 488 DV, 584 HDV (oPCR payload, bandwidth) */
    unsigned speed;           /* OHCI spd code 0 S100 .. 2 S400: oMPR capability, oPCR's initial rate */
    unsigned avc_budget_ms;   /* AV/C answers slower than this are logged as warnings; 0 = 100 */
    int log_each;             /* nonzero: one MARVIN_LOG_INFO line per FCP command (arrival -> write response
                               * acked, -> FCP response acked); else DEBUG (over budget: WARN either way) */
    pout_tun_avc_fn avc;
    void *avc_user;
    pout_tun_plug_fn plug;
    void *plug_user;
} pout_tun_link_cfg_t;

typedef struct {
    unsigned long requests;         /* requests the handler took */
    unsigned long reads, locks, writes;
    unsigned long fcp_commands;     /* FCP command frames received */
    unsigned long fcp_responses;    /* AV/C response frames sent and acked */
    unsigned long responses_sent;   /* read / lock / write responses sent and acked */
    unsigned long submit_failures;  /* p1394_submit gave an error or a refused / missing ack */
    unsigned long unparsable;       /* left to the core (it logs them) */
    unsigned long queue_dropped;    /* the queue was full: dropped, the sender times out */
    unsigned long stale_dropped;    /* owed to the bus generation before a reset: not sent */
    unsigned long bus_resets;       /* resets seen */
    /* AV/C latency: FCP command arrival (handler) to its first response frame acked */
    unsigned lat_last_ms, lat_max_ms;
    unsigned long lat_count, lat_over_budget;
    unsigned long long lat_sum_ms;
    /* write response latency for FCP commands acked pending (arrival to the write response acked) */
    unsigned wr_last_ms, wr_max_ms;
} pout_tun_link_stats_t;

/* Creates the target side on link l and installs its request handler (replacing any other).
 * 0, or -1 (out of memory, bad arguments). */
int pout_tun_link_create(pout_tun_link_t **out, marvin_hw_1394_t *l, const pout_tun_link_cfg_t *cfg);
/* Removes the request handler, releases a local connection's IRM resources, frees k. */
void pout_tun_link_destroy(pout_tun_link_t *k);

/* p1394_pump(l, timeout_ms), then pout_tun_link_service(). Returns the number of queued items
 * handled (responses, FCP frames, plug changes), or -1 if the transport failed. */
int pout_tun_link_pump(pout_tun_link_t *k, unsigned timeout_ms);
/* Sends everything owed and runs the callbacks, without waiting for new traffic (the transport
 * is still pumped by each p1394_submit, and what arrives then is handled too). Also answers write
 * responses the core owes for FCP responses written to us. Returns items handled, or -1. */
int pout_tun_link_service(pout_tun_link_t *k);

/* Sends an AV/C frame to dest's FCP_RESPONSE: the final response after an INTERIM, or a NOTIFY's
 * CHANGED. From the AV/C callback or the caller's loop it is sent at once; from anywhere inside
 * p1394_pump() it is queued for the next service. 0 if sent and acked (or queued), -1 if not. */
int pout_tun_link_send_fcp(pout_tun_link_t *k, uint16_t dest, const uint8_t *frame, unsigned len);

/* The plug state: 1 if we should transmit, on *channel at *speed (either may be NULL). */
int pout_tun_link_tx(const pout_tun_link_t *k, unsigned *channel, unsigned *speed);
/* The plug registers (read-only use: oPCR, tx state). */
const pout_csr_t *pout_tun_link_csr(const pout_tun_link_t *k);
/* The output format changed (a mixed tape): the oPCR payload field follows. */
void pout_tun_link_set_packet_size(pout_tun_link_t *k, unsigned max_packet);

/* Bus resets seen so far. When it changes the IT context has stopped and the plugs were cleared
 * (a controller reconnects by itself, a local connection must be made again). */
unsigned pout_tun_link_bus_resets(const pout_tun_link_t *k);
/* After a reset: re-reads our node ID and the node count (p1394_read_topology). 0 or -1. */
int pout_tun_link_rescan(pout_tun_link_t *k);

/* A play without a controller: on = 1 sets the broadcast connection in oPCR0 on `channel`; a
 * channel other than 63 is first allocated with its bandwidth at the IRM (compare-swap locks on
 * CHANNELS_AVAILABLE / BANDWIDTH_AVAILABLE; through the OHCI CSR registers if the IRM is us).
 * on = 0 clears it and gives the resources back. Does not call the plug callback (poll
 * pout_tun_link_tx). Returns the channel, 0 when switched off, or -1. */
int pout_tun_link_local_connect(pout_tun_link_t *k, unsigned channel, int on);
/* Bandwidth units of a stream of packets up to max_packet bytes at spd code speed (the same
 * formula as pout_link_bandwidth_units: DV at S400 = 1012). */
unsigned pout_tun_link_bandwidth_units(unsigned max_packet, unsigned speed);

void pout_tun_link_stats(const pout_tun_link_t *k, pout_tun_link_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* POUT_TUN_LINK_H */
