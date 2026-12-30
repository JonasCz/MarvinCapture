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
 * The transport under the host 1394 stack (marvin_hw_1394.c): how OHCI register cycles, PHY access,
 * AT packets and the link bring-up reach the FW3226, and how what it writes into "host memory"
 * (AR packets, AT xferStatus, self-IDs) comes back. docs/reference/host-1394.md.
 *
 *   tunnel  (p1394_transport_tunnel.h)  our own dv image: register cycles through the PCI tunnel,
 *                                       host memory = the image's PCI target, DMA writes as event
 *                                       records of the image's event FIFO.
 *
 * The stack above (reads, locks, AV/C, topology, bus reset) only calls the ops below and the
 * p1394_* API; a transport reports what arrives with the p1394_rx_* calls.
 */

#ifndef P1394_TRANSPORT_H
#define P1394_TRANSPORT_H

#include "marvin_hw_1394.h"

#ifdef __cplusplus
extern "C" {
#endif

/* reg_addr value of a reply to an OHCI register read of offset off (the vendor's register address
 * form, kept so the vendor parser is unchanged) */
#define P1394_REG_ADDR(off) (0x10000u + (uint32_t)(off))

/* OHCI 1.1 registers (offsets in BAR0) */
#define P1394_OHCI_VERSION          0x000
#define P1394_OHCI_ATRETRIES        0x008
#define P1394_OHCI_CONFIG_ROM_HDR   0x018
#define P1394_OHCI_BUS_ID           0x01c
#define P1394_OHCI_BUS_OPTIONS      0x020
#define P1394_OHCI_GUID_HI          0x024
#define P1394_OHCI_GUID_LO          0x028
#define P1394_OHCI_CONFIG_ROM_MAP   0x034
#define P1394_OHCI_POSTED_WRITE_LO  0x038
#define P1394_OHCI_VENDOR_ID        0x040
#define P1394_OHCI_HC_CONTROL_SET   0x050
#define P1394_OHCI_HC_CONTROL_CLEAR 0x054
#define P1394_OHCI_SELF_ID_BUFFER   0x064
/* P1394_OHCI_SELF_ID_COUNT 0x068 is in marvin_hw_1394.h */
#define P1394_OHCI_INT_EVENT_SET    0x080   /* reads IntEvent */
#define P1394_OHCI_INT_EVENT_CLEAR  0x084
#define P1394_OHCI_INT_MASK_SET     0x088
#define P1394_OHCI_INT_MASK_CLEAR   0x08c
#define P1394_OHCI_LINK_CONTROL_SET   0x0e0
#define P1394_OHCI_LINK_CONTROL_CLEAR 0x0e4
#define P1394_OHCI_NODE_ID          0x0e8
#define P1394_OHCI_PHY_CONTROL      0x0ec
#define P1394_OHCI_CYCLE_TIMER      0x0f0
#define P1394_OHCI_ASYNC_REQ_FILTER_HI_SET   0x100
#define P1394_OHCI_ASYNC_REQ_FILTER_HI_CLEAR 0x104
#define P1394_OHCI_ASYNC_REQ_FILTER_LO_SET   0x108
#define P1394_OHCI_ASYNC_REQ_FILTER_LO_CLEAR 0x10c
#define P1394_OHCI_PHYS_REQ_FILTER_HI_CLEAR  0x114
#define P1394_OHCI_PHYS_REQ_FILTER_LO_CLEAR  0x11c
#define P1394_OHCI_PHYS_UPPER_BOUND 0x120
/* DMA contexts: base + 0 ContextControlSet, + 4 Clear, + 0xc CommandPtr */
#define P1394_OHCI_CTX_ATREQ        0x180
#define P1394_OHCI_CTX_ATRSP        0x1a0
#define P1394_OHCI_CTX_ARREQ        0x1c0
#define P1394_OHCI_CTX_ARRSP        0x1e0
#define P1394_OHCI_CTX_SET          0x0
#define P1394_OHCI_CTX_CLEAR        0x4
#define P1394_OHCI_CTX_CMDPTR       0xc

/* HCControl */
#define P1394_HC_SOFT_RESET     0x00010000u
#define P1394_HC_LINK_ENABLE    0x00020000u
#define P1394_HC_POSTED_WRITE   0x00040000u
#define P1394_HC_LPS            0x00080000u
#define P1394_HC_NO_BYTE_SWAP   0x40000000u
#define P1394_HC_BIB_VALID      0x80000000u
/* LinkControl */
#define P1394_LC_RCV_PHY_PKT    0x00000200u
#define P1394_LC_RCV_SELF_ID    0x00000400u
#define P1394_LC_CYCLE_TIMER    0x00100000u
#define P1394_LC_CYCLE_MASTER   0x00200000u
/* IntEvent / IntMask (OHCI 1.1 6.1) */
#define P1394_INT_POSTED_WRITE_ERR 0x00000100u
#define P1394_INT_SELF_ID_COMPLETE 0x00010000u
#define P1394_INT_BUS_RESET        0x00020000u
#define P1394_INT_REG_ACCESS_FAIL  0x00040000u
#define P1394_INT_CYCLE_INCONSISTENT 0x00800000u   /* while set, cycle-matched IT contexts stay inactive (9.5.1) */
#define P1394_INT_UNRECOVERABLE    0x01000000u
#define P1394_INT_CYCLE_TOO_LONG   0x02000000u
#define P1394_INT_MASTER_ENABLE    0x80000000u   /* IntMask only: masterIntEnable */
/* ContextControl */
#define P1394_CTX_RUN    0x8000u
#define P1394_CTX_WAKE   0x1000u
#define P1394_CTX_DEAD   0x0800u
#define P1394_CTX_ACTIVE 0x0400u
/* PhyControl */
#define P1394_PHY_RD_DONE 0x80000000u
#define P1394_PHY_RD_REG  0x00008000u
#define P1394_PHY_WR_REG  0x00004000u

/* OHCI event codes beyond marvin_hw_1394.h's (xferStatus / AR trailer bits 4:0) */
#define P1394_EVT_BUS_RESET 0x09
#define P1394_EVT_FLUSHED   0x0f

/* 1394 transaction codes */
#define P1394_TC_WRITE_QUADLET   0x0u
#define P1394_TC_WRITE_BLOCK     0x1u
#define P1394_TC_WRITE_RESP      0x2u
#define P1394_TC_READ_QUADLET    0x4u
#define P1394_TC_READ_BLOCK      0x5u
#define P1394_TC_READ_QUADLET_RESP 0x6u
#define P1394_TC_READ_BLOCK_RESP 0x7u
#define P1394_TC_LOCK            0x9u
#define P1394_TC_LOCK_RESP       0xbu
#define P1394_TC_PHY             0xeu   /* PHY packets / self-IDs / OHCI bus-reset packet in AR */

/* 1 for the response tcodes (sent on the AT response context) */
int p1394_tcode_is_response(unsigned tcode);

/* Length in bytes of the OHCI AR record that starts with header quadlet q0 (host order) and, for
 * block tcodes, header quadlet q3 (data_length in 31:16): header + payload padded to a quadlet +
 * the trailer quadlet. 0 for a tcode an AR buffer never holds (the stream is then unusable). */
unsigned p1394_ar_record_len(uint32_t q0, uint32_t q3);

typedef struct p1394_transport_ops {
    const char *name;

    /* OHCI register write (offset in BAR0); 0 or -1. */
    int (*reg_write)(marvin_hw_1394_t *l, uint16_t off, uint32_t val);
    /* Starts an OHCI register read. The value comes back through p1394_rx_reg_reply(): from a
     * later pump (vendor) or before this returns (tunnel). 0 or -1. */
    int (*reg_read_send)(marvin_hw_1394_t *l, uint16_t off);
    /* Waits up to timeout_ms for incoming traffic and processes it (p1394_rx_*). Returns the
     * amount processed (> 0), 0 on timeout, < 0 on an error. */
    int (*pump)(marvin_hw_1394_t *l, unsigned timeout_ms);
    /* Hands one AT packet (OHCI AT format: header quadlets host order, 12 bytes for quadlet reads
     * and write responses, 16 otherwise; payload in wire order, at most 128 bytes) to the link.
     * Sets l->at_status_addr non-zero (vendor: the RAM address of the xferStatus writeback); its
     * event code comes back through p1394_rx_at_status(). 0 or -1. */
    int (*at_send)(marvin_hw_1394_t *l, const uint32_t hdr[4], unsigned hdr_len, const uint8_t *payload,
                   unsigned plen);
    /* Link bring-up through to a valid node ID (p1394_link_init()). */
    int (*link_init)(marvin_hw_1394_t *l);
    /* PHY register access. NULL = the generic PhyControl access in marvin_hw_1394.c (the vendor's). */
    int (*phy_read)(marvin_hw_1394_t *l, unsigned reg, uint8_t *val);
    int (*phy_write)(marvin_hw_1394_t *l, unsigned reg, uint8_t val, unsigned delay_ms);
    /* Isochronous receive (NULL: not supported by this transport, the call fails). */
    int (*ir_start)(marvin_hw_1394_t *l, unsigned channel);
    int (*ir_stop)(marvin_hw_1394_t *l);
    /* The self-ID quadlets of the last bus reset (header quadlet first, then each packet and its
     * inverse, as in the OHCI self-ID buffer), *n in quadlets; NULL = not available (vendor). */
    int (*self_ids)(marvin_hw_1394_t *l, const uint32_t **q, unsigned *n);
} p1394_transport_ops_t;

/* No transport: every operation fails (p1394_init() selects it until p1394_set_transport()). */
extern const p1394_transport_ops_t p1394_none_ops;

/* Selects a transport; ctx is the transport's own state (l->tp_ctx). Call after p1394_init(). */
void p1394_set_transport(marvin_hw_1394_t *l, const p1394_transport_ops_t *ops, void *ctx);

/* --- called by transports for what arrived -------------------------------------------------- */

/* One AR record: header quadlets (host order), payload (wire order), trailer quadlet (ack in
 * 20:16). response: it came through the AR response context. */
void p1394_rx_ar_packet(marvin_hw_1394_t *l, int response, const uint8_t *rec, unsigned len);
/* The value of an OHCI register read. */
void p1394_rx_reg_reply(marvin_hw_1394_t *l, uint16_t off, uint32_t val);
/* The xferStatus event code of the AT packet in flight. */
void p1394_rx_at_status(marvin_hw_1394_t *l, int evt);
/* A bus reset happened (self-ID generation gen, or -1 unknown): requests waiting for a response
 * give up at once (no response comes after a reset), l->bus_resets counts it. Repeated reports
 * of the same generation are counted once. */
void p1394_rx_bus_reset(marvin_hw_1394_t *l, int gen);

/* --- helpers shared by the stack and the transports ------------------------------------------ */

unsigned long long p1394_now_ms(void);
void p1394_sleep_ms(unsigned ms);

/* PHY register access through PhyControl (or the transport's own, if it has one). */
int p1394_phy_read(marvin_hw_1394_t *l, unsigned reg, uint8_t *val);
int p1394_phy_write(marvin_hw_1394_t *l, unsigned reg, uint8_t val, unsigned delay_ms);

/* --- self-IDs (IEEE 1394-2008 16.3.2.1 / 1394a 4.3.4.1) ----------------------------------- */

#define P1394_MAX_NODES 63

typedef struct {
    unsigned generation;        /* from the header quadlet (bits 23:16) */
    int node_count;             /* nodes = number of self-ID packet 0s */
    int root;                   /* highest phy_ID (the root), -1 if none */
    int irm;                    /* highest phy_ID with link active and contender set, -1 if none */
    int gap_count;              /* of the root's packet 0 */
    int consistent_gap;         /* every node has the same gap count */
    int errors;                 /* inverse quadlet mismatches, bad packet ids, phy_IDs out of order */
    struct {
        uint8_t link_active, contender, speed, pwr;
        uint8_t ports[16];      /* 0 none, 1 not active, 2 parent, 3 child (packet 0 has p0..p2) */
        uint8_t nports;
    } node[P1394_MAX_NODES];
} p1394_selfids_t;

/* Parses an OHCI self-ID buffer image: q[0] the header quadlet, then each self-ID quadlet followed
 * by its bitwise inverse; n quadlets in all (SelfIDCount.selfIDSize). 0 if it is consistent, -1
 * if not (errors > 0, or no packet). */
int p1394_selfid_parse(const uint32_t *q, unsigned n, p1394_selfids_t *out);

#ifdef __cplusplus
}
#endif

#endif /* P1394_TRANSPORT_H */
