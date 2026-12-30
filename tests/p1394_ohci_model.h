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

/* A behavioural model of what the tunnel transport talks to: the dv image's PCI layer (tunnel
 * entries, control register, target regions as the transport's config describes them) and an
 * OHCI 1.1 link (FW3226) with its PHY on a two-node bus whose other node is a camera with a
 * config ROM, an oMPR/oPCR and an FCP unit. The FW3226's DMA goes through the target: descriptor
 * fetches read region 1, every write becomes an event record (stream type 2, record types 2 / 3)
 * that p1394_ohci_poll() feeds to p1394_tunnel_record(). The camera answers on the next poll, so
 * a test can make a bus reset happen between a request and its response.
 *
 * Only what the stack uses is modelled; OHCI behaviour that the real chip may do differently is
 * marked GUESS in docs/reference/host-1394.md. */

#ifndef P1394_OHCI_MODEL_H
#define P1394_OHCI_MODEL_H

#include "p1394_transport_tunnel.h"

#include <stdint.h>

#define MODEL_EVENTS 16384

/* what the camera is about to send (pend[].kind) */
#define CAM_FCP_RESP 1
#define CAM_READ     2
#define CAM_LOCK     3

typedef struct {
    p1394_tunnel_config_t map;     /* the addresses the image decodes (the transport's config) */

    /* PCI layer + target */
    uint8_t ctl;
    uint32_t command, bar0;
    uint8_t ram[4096];
    unsigned long entries, cfg_cycles, mem_cycles, ram_writes, master_aborts, dma_aborts;

    /* OHCI */
    uint32_t hc, int_event, int_mask, link_ctl, node_id, selfid_buf, selfid_count;
    unsigned long int_event_reads;               /* IntEvent register reads (080 / 084) */
    uint32_t rom_hdr, bus_opts, guid_hi, guid_lo, rom_map, at_retries, phy_ctl;
    uint32_t areq_filter_hi;
    struct { uint32_t ctl, cmdptr; } ctx[4];      /* AT req, AT rsp, AR req, AR rsp */
    struct { uint32_t desc; int have; uint32_t req, data, branch, res; } ar[2];
    unsigned long ar_overruns, at_flushed, at_packets[2];
    uint8_t phy[16];
    unsigned gen;
    int local_phy, remote_phy;

    /* the camera */
    uint32_t cam_rom[32];
    uint32_t cam_pcr[2];                          /* oMPR, oPCR[0] */
    struct { int kind; unsigned tl, tcode; uint32_t off; uint32_t data; uint8_t frame[64]; unsigned flen; } pend[8];
    int npend;
    unsigned cam_tl;

    /* events not yet polled */
    struct { uint32_t addr, data; uint8_t be; } ev[MODEL_EVENTS];
    unsigned nev;
    unsigned long events_total;

    /* test knobs */
    int reset_instead_of_response;  /* the next camera response is replaced by a bus reset */
    int header_last;                /* self-ID header written after the packets */
    unsigned gnt_timeouts;          /* the next n PCI cycles are answered status 7 (nothing done) */
    unsigned ident_rev;             /* HDL revision in register 22 (init: 2) */
    uint8_t ident_id[2];            /* register 20, 21 (init 'D', 'V') */
    int bar0_in_window;             /* register 41 b7: set by a BAR0 write inside the target window */
    unsigned bar0_writes;
    int drop_event_at;              /* > 0: the n-th event record from now is lost */

    /* round 4 (docs/reference/host-1394.md#hardware-results) */
    uint32_t cycles;                /* the cycle timer in 125 us cycles mod 8 s (64000); + cycles_per_entry each entry */
    unsigned cycles_per_entry;      /* init 20 (~2.5 ms per I2C entry) */
    unsigned long at_timeouts;      /* AT responses dropped: timeStamp already passed (evt_timeout) */
    uint32_t cfg_guid[2];           /* PCI config 70 / 74 (mirrored at 80 / 84): GUIDHi / GUIDLo read them */
    int cfg_guid_set[2];            /* written since power-up: write-once (set it to model an earlier writer) */
    unsigned cfg_not_ready;         /* the next n configuration cycles: nobody claims them (master abort,
                                     * data ffffffff): the chip is still in reset after PRST# */
    unsigned cfg00_zero;            /* the next n reads of config 00 answer 0 (guess: a chip half out of reset) */
    uint32_t cfg00;                 /* config 00 (init 581111c1; another value = another chip) */
    struct { uint32_t addr, data; } stale[4];   /* DMA writes pending from an earlier session: they */
    unsigned nstale;                            /* complete when GNT# is parked again */
    unsigned keepalive_limit_ms;    /* > 0: the layer switches off after this long without an I2C access */
    unsigned long long last_access_ms;
    int keepalive_expired;          /* register 41 b5 */
    unsigned long reg41_reads;
    unsigned latency_timer;         /* PCI config 0x0d (writable bits f8; init 0x40) */

    /* a camera that is busy (docs/reference/deck-control.md#busy-camcorders); times by p1394_now_ms() */
    unsigned busy_after_resp_ms;    /* knob: ack_busy_X to requests for this long after a write response of ours */
    int busy_until_resp;            /* knob: ack_busy_X to requests until a write response of ours comes */
    unsigned busy_resps;            /* knob: the next n write responses get ack_busy_X */
    int mute_fcp;                   /* knob: takes FCP commands (ack_complete) and does not answer them */
    unsigned long long busy_until_ms;
    unsigned long busy_acks, fcp_taken, resp_taken;
    uint32_t last_req_q0, last_fcp_q0;          /* header quadlet 0 of the last request / FCP command seen */
    unsigned long long fcp_first_ms;            /* when an FCP command was first seen (taken or not; 0 none) */
    unsigned fcp_labels;            /* FCP command packets that carried another label than the one before */

    /* phase 2: IR contexts (OHCI 400 + 32 n) and the image's IR parser registers (98-9a) */
    struct { uint32_t ctl, cmdptr, match; } irc[8];
    unsigned long iso_mask_clears, iso_event_clears;
    uint8_t dv98, dv99, dv9a;       /* parser control, status, packets */
    unsigned long dv98_writes;
    int run_with_parser_off;        /* an IR context's run was set while 98 b0 was 0 (wrong order) */
    int parser_reset_while_running; /* 98 was written while an IR context ran (wrong order) */
    int ir_no_isoch_header;         /* knob: the HC ignores isochHeader (reads back 0) */
} p1394_ohci_model_t;

/* map: the transport's config (NULL = defaults). */
void p1394_ohci_model_init(p1394_ohci_model_t *m, const p1394_tunnel_config_t *map);

/* p1394_tunnel_io_t callbacks: user = the model */
int p1394_ohci_entry(void *user, marvin_pci_entry_t *e, marvin_pci_reply_t *r);
/* the image registers (20-23, 41) */
int p1394_ohci_reg_read(void *user, uint8_t reg, uint8_t *buf, unsigned n);
/* The FW3226's INTA# as the image sees it on pad 126 (register 41 b3): 1 = high (not asserted). */
int p1394_ohci_inta_n(const p1394_ohci_model_t *m);
int p1394_ohci_reg_write(void *user, uint8_t reg, const uint8_t *buf, unsigned n);
int p1394_ohci_poll(void *user, marvin_hw_1394_t *l, unsigned timeout_ms);

/* The camera reads quadlet off of our config ROM (0xf0000400 + 4 i) the way the HC answers it:
 * the bus info block from registers, the rest from host memory at ConfigROMmap. -1 when the HC
 * would refuse (link off, BIBimageValid clear). */
int p1394_ohci_remote_read_rom(p1394_ohci_model_t *m, unsigned i, uint32_t *val);

/* A bus reset started on the camera's side (cable plugged, say). */
void p1394_ohci_bus_reset(p1394_ohci_model_t *m);

#endif
