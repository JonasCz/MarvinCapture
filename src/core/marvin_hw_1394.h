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
 * IEEE 1394 link layer (host OHCI stack) over a transport (p1394_transport.h). The one transport
 * is the PCI tunnel of our dv FPGA image (p1394_transport_tunnel.h): the host drives the FW3226's
 * OHCI registers through tunnel entries and gets its DMA writes back as event records.
 * docs/reference/host-1394.md. This module turns that into ordinary 1394 operations: OHCI
 * register access, asynchronous transactions (quadlet read, lock, write, write response) and
 * FCP/AV-C commands. docs/reference/deck-control.md describes the AV/C side. (The vendor image's EP 0x02 /
 * EP 0x84 transport was removed with the vendor images, 2026-12-19.)
 *
 * Not thread-safe: one thread drives a link (p1394_pump and every call that waits).
 */

#ifndef MARVIN_HW_1394_H
#define MARVIN_HW_1394_H

#include "marvin_foldlog.h"
#include "marvin_hw_device.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* CSR addresses (IEEE 1212 / IEC 61883-1 / AV/C), offset within 0xFFFF_xxxx_xxxx */
#define P1394_CSR_CONFIG_ROM   0xf0000400u
#define P1394_CSR_OMPR         0xf0000900u   /* output master plug register */
#define P1394_CSR_OPCR(n)      (0xf0000904u + 4u * (n))
#define P1394_CSR_IMPR         0xf0000980u
#define P1394_CSR_FCP_COMMAND  0xf0000b00u
#define P1394_CSR_FCP_RESPONSE 0xf0000d00u

/* OHCI event codes (xferStatus bits 4:0 / AR trailer) */
#define P1394_EVT_MISSING_ACK  0x03
#define P1394_EVT_ACK_COMPLETE 0x11
#define P1394_EVT_ACK_PENDING  0x12

#define P1394_FCP_SLOTS 16

/* marvin_hw_1394_t.at_async */
#define P1394_AT_WRITE_RESP 1
#define P1394_AT_AVC        2

/* marvin_hw_1394_t.avc_state */
#define P1394_AVC_QUEUED    0   /* waiting for the AT context (owed write responses go first) */
#define P1394_AVC_SENT      1   /* written, waiting for its ack (xferStatus) */
#define P1394_AVC_DELIVERED 2   /* acked, waiting for the FCP response */
#define P1394_AVC_FAILED    3

/* Why an AV/C command failed (avc_fail; what p1394_avc() / p1394_avc_poll() returned -1 for). */
#define P1394_AVC_FAIL_NO_RESPONSE 1   /* the node took the command and did not answer it */
#define P1394_AVC_FAIL_BUSY        2   /* never delivered: ack_busy for P1394_BUSY_WINDOW_MS */
#define P1394_AVC_FAIL_NOT_SENT    3   /* never delivered: no or another ack, or an error on our side */

/* Pacing (measured on a Samsung camcorder, docs/reference/deck-control.md "Busy camcorders").
 * A busied request is sent again every P1394_BUSY_PAUSE_MS until P1394_BUSY_WINDOW_MS have passed
 * (that camera is busy for up to 250 ms after our write response to each of its FCP responses). */
#define P1394_BUSY_PAUSE_MS   20u
#define P1394_BUSY_WINDOW_MS  1000u
/* No AV/C command earlier than this after a bus reset (it leaves some of those sent 150-400 ms
 * after one unanswered) and after our last read or lock (same, when the command follows at once). */
#define P1394_RESET_SETTLE_MS 1000u
#define P1394_REQ_SETTLE_MS   50u

/* Incoming asynchronous request hook (target side). rec is the whole OHCI AR
 * record as handle_ar_packet() got it: header quadlets in host order (12
 * bytes for a quadlet read, 16 otherwise), payload in wire order, then the
 * trailer quadlet whose bits 20:16 are the ack our link sent (also passed as
 * ack). Called from inside the transport's event processing (p1394_pump() or a read loop), for every request
 * except FCP responses to us and PHY packets. Return 1 if the request is
 * handled: the core then logs nothing and sends no write response, the
 * handler answers (later, not from inside this call: p1394_submit() would
 * re-enter p1394_pump()). Return 0 to get the old behaviour. rec is only valid
 * during the call, copy it. */
typedef int (*p1394_request_fn)(void *user, const uint8_t *rec, unsigned len, unsigned ack);

struct p1394_transport_ops;

typedef struct marvin_hw_1394 {
    marvin_hw_device_t *dev;
    uint16_t local_node;       /* 0xffc0 | our node number, from NodeID */
    int node_count;            /* from SelfIDCount */
    unsigned next_tl;
    const char *step;          /* what p1394_link_init()/p1394_ir_start() was doing; for error reports */
    int last_usb_rc;           /* last libusb error seen by p1394_send/p1394_pump (0 = none) */

    /* filled in by p1394_pump() */
    uint16_t at_status_addr;
    int at_evt;                /* -1 until the xferStatus writeback arrives */
    int reg_seq;
    int reg_seq_before;        /* reg_seq when p1394_reg_read_begin() sent its request */
    uint32_t reg_addr, reg_val;
    int vreg_seq;              /* type-5 (vendor register) read replies */
    uint32_t vreg_val;
    /* Responses received into the AR response buffer, one slot per transaction label, so a
     * stray or late response to another request cannot overwrite the one being waited for.
     * valid is cleared when a request with that label is sent. */
    struct {
        int valid;
        unsigned tcode, rcode;
        uint16_t src;
        uint8_t data[8];
    } rsp[64];
    /* FCP responses written to us (ring), and write responses we owe */
    int fcp_seq;
    uint8_t fcp[P1394_FCP_SLOTS][512];
    int fcp_len[P1394_FCP_SLOTS];
    struct { uint8_t tl; uint16_t src; unsigned long long t_ms; } owed[64];  /* t_ms: the write arrived */
    int n_owed;
    unsigned long owed_dropped;  /* write responses not owed-listed because the table was full */
    /* write-response latency (round 13): from the parse of the written FCP response to the ack of
     * our write response (async path) or its xferStatus (blocking path) */
    unsigned long owed_answered;
    unsigned owed_last_ms, owed_max_ms;

    /* AT packets sent without waiting (p1394_async_service): 0 none in flight, else
     * P1394_AT_WRITE_RESP or P1394_AT_AVC. */
    int at_async;
    unsigned long long owed_not_before_ms;   /* a busied write response is sent again from then on */
    unsigned long long at_async_deadline_ms;

    /* async AV/C (p1394_avc_begin/poll), one outstanding command at a time */
    int avc_pending;
    int avc_state;               /* P1394_AVC_QUEUED / _SENT / _DELIVERED / _FAILED */
    uint16_t avc_node;
    uint8_t avc_cmd[128];
    unsigned avc_cmd_len;
    uint32_t avc_hdr[4];         /* its packet header: a resend after ack_busy is the same packet */
    int avc_fcp_seq0;
    unsigned long long avc_deadline_ms;
    unsigned avc_busy_n;         /* ack_busy answers to the current command */
    unsigned long long avc_not_before_ms;    /* the next resend */
    int avc_fail;                /* P1394_AVC_FAIL_* of the last command that failed (0 none) */
    unsigned long long reset_ms, req_done_ms;   /* the last bus reset, our last finished read / lock (0 none) */
    /* AV/C round trip (round 13, the USB read-size A/B): from the command's send to its final response,
     * both paths (p1394_avc, p1394_avc_begin/poll) */
    unsigned long long avc_t0_ms;
    unsigned long avc_rtt_n;
    unsigned avc_rtt_last_ms, avc_rtt_max_ms;
    marvin_fold_times_t avc_times, owed_times;  /* for the log: since the last p1394_log_times() */
    unsigned avc_timeout_ms;     /* the wait that applies to the current command (for the log) */

    /* tests only: replaces the EP 0x02 write of p1394_send() (0 = sent) */
    int (*send_hook)(void *user, const uint8_t *msg, int len);
    void *send_hook_user;

    /* target side (the playout's virtual deck, src/playout); all unused by the capture path */
    p1394_request_fn req_fn;   /* see p1394_set_request_handler(); NULL = log requests as unexpected */
    void *req_user;
    int rom_avc_unit;          /* 1: publish the AV/C unit directory (set after p1394_init, before p1394_link_init) */

    /* How register cycles, AT packets and received traffic reach the link (p1394_transport.h).
     * p1394_init() selects none (every operation fails); p1394_set_transport() the tunnel (p1394_transport_tunnel.h). */
    const struct p1394_transport_ops *tp;
    void *tp_ctx;
    /* Bus resets the transport reported (p1394_rx_bus_reset; the vendor transport reports none):
     * a request still waiting for its response gives up when this changes. */
    unsigned bus_resets;
    int bus_generation;        /* self-ID generation of the last one, -1 unknown */
} marvin_hw_1394_t;

void p1394_init(marvin_hw_1394_t *l, marvin_hw_device_t *dev);

void p1394_set_request_handler(marvin_hw_1394_t *l, p1394_request_fn fn, void *user);

/* Our configuration ROM: P1394_ROM_WORDS host-order quadlets for the given
 * GUID. avc_unit 0 is the Pinnacle layout the capture path publishes (CRCs
 * computed the vendor's way, little-endian byte order); 1 replaces its unit
 * directory with the AV/C one (specifier 0x00A02D, version 0x010001) and uses
 * the IEEE 1212 CRC-16 everywhere. */
#define P1394_ROM_WORDS 38
void p1394_config_rom_build(uint32_t rom[P1394_ROM_WORDS], uint32_t guid_hi, uint32_t guid_lo,
                            int avc_unit);
/* IEEE 1212 CRC-16 (CRC-CCITT 0x1021, each quadlet most significant byte first) of n quadlets. */
uint16_t p1394_rom_crc16(const uint32_t *q, unsigned n);

/* Waits up to timeout_ms for the transport's incoming traffic (l->tp->pump) and processes it.
 * Returns the amount handled, 0 on timeout, <0 on a USB error. */
int p1394_pump(marvin_hw_1394_t *l, unsigned timeout_ms);

int p1394_reg_write(marvin_hw_1394_t *l, uint16_t ohci_off, uint32_t val);
int p1394_reg_read(marvin_hw_1394_t *l, uint16_t ohci_off, uint32_t *val);

/* Stops the AT request context and waits for it to go idle. */
/* OHCI SelfIDCount: selfIDGeneration (23:16) changes with every bus reset, so
 * a change of this register means the bus topology may have changed. */
#define P1394_OHCI_SELF_ID_COUNT 0x068

/* Non-blocking OHCI register read for use while a read loop owns the event stream
 * (it hands the reply to the transport): _begin sends the request, _poll
 * returns 1 and fills *val once the reply has arrived, else 0. */
int p1394_reg_read_begin(marvin_hw_1394_t *l, uint16_t off);
int p1394_reg_read_poll(marvin_hw_1394_t *l, uint16_t off, uint32_t *val);

/* Reads NodeID and SelfIDCount into local_node / node_count. Waits (up to
 * ~1 s) for the NodeID to become valid after a bus reset. */
int p1394_read_topology(marvin_hw_1394_t *l);

/* Sends one AT packet and returns its xferStatus event code (-1 on
 * timeout). hdr_len 16 for requests, 12 for write responses and quadlet
 * reads. payload (wire byte order) may be NULL. ack_busy is retried (P1394_BUSY_*; a write
 * response only within the split timeout). */
int p1394_submit(marvin_hw_1394_t *l, const uint32_t hdr[4], unsigned hdr_len,
                 const uint8_t *payload, unsigned plen);

/* Asynchronous transactions to node (0xffc0 | n). Values are the quadlet
 * as the 1394 spec writes it (big-endian on the wire). 0 on success. */
int p1394_read_quadlet(marvin_hw_1394_t *l, uint16_t node, uint32_t off, uint32_t *val);
int p1394_compare_swap(marvin_hw_1394_t *l, uint16_t node, uint32_t off,
                       uint32_t arg, uint32_t data, uint32_t *old);

/* Answers every FCP response the camera wrote to us with a write response
 * (it retries until it gets one). Blocking: reads the transport's events itself, so
 * not for use while a read loop owns them (p1394_async_service() does the same
 * there). */
void p1394_answer_owed(marvin_hw_1394_t *l);
/* One log line with the AV/C response times since the last one (none: no line). Comes by itself about once a minute;
 * call it before the link goes away. */
void p1394_log_times(marvin_hw_1394_t *l);

/* Sends an AV/C command frame to node's FCP_COMMAND register and waits up
 * to timeout_ms for the matching final response (INTERIM is waited past).
 * Returns the response length, or -1 (l->avc_fail says why). */
int p1394_avc(marvin_hw_1394_t *l, uint16_t node, const uint8_t *cmd, unsigned len,
              uint8_t *resp, unsigned resp_max, unsigned timeout_ms);

/* 1 if the FCP frame resp (rlen bytes) answers the AV/C command cmd: same
 * subunit, same opcode (TRANSPORT STATE, 0xd0, answers with the transport
 * opcode 0xc1..0xc4), and the same first operand unless the command left it
 * open (0xff) or asked for the transport state. */
int p1394_avc_response_matches(const uint8_t *cmd, unsigned len, const uint8_t *resp,
                               unsigned rlen);

/* Drives the AT packets sent without waiting while a read loop owns the event stream:
 * collects the ack of the packet in flight (from the records the loop handed to the
 * transport), resends on ack_busy, answers owed write responses one at a time and
 * then sends a queued async AV/C command. Never reads the events itself and never
 * blocks. Call it every tick, after the loop has handed over new records. */
void p1394_async_service(marvin_hw_1394_t *l);

/* Non-blocking AV/C: begin() queues the command and sends it at once when no
 * write response is owed and the AT context is free (else at a later
 * p1394_async_service()); poll() (call it every tick, after the read loop has handed
 * over new event records) reports 0 while still waiting, the
 * response length once one arrives (matching p1394_avc()'s ctype-byte
 * convention, including NOT_IMPLEMENTED == busy, the caller's job to
 * retry), or -1 on send failure, a refused or lost ack, or timeout. One
 * outstanding command per link; begin() while another is still pending
 * replaces it (the caller in engine/marvin_deck.c never does this). */
int p1394_avc_begin(marvin_hw_1394_t *l, uint16_t node, const uint8_t *cmd, unsigned len);
int p1394_avc_poll(marvin_hw_1394_t *l, uint8_t *resp, unsigned resp_max);
/* Gives up on the outstanding async command, if any (e.g. the session is
 * closing). Returns 1 if one was in fact pending. */
int p1394_avc_cancel(marvin_hw_1394_t *l);

/* Brings the link up the way MarvinBus64.sys does, ending with a bus reset
 * and a topology read. docs/reference/startup.md explains every step. */
int p1394_link_init(marvin_hw_1394_t *l);

/* Initiates a bus reset (PHY register 1, IBR bit 6; the gap count is left as it is). The reset
 * stops the transmit contexts, renumbers the nodes and clears connections; the caller sees it as
 * a change of the self-ID generation and has to read the topology again (p1394_read_topology).
 * Does not wait for the bus to settle. 0, or -1 on a USB error. */
int p1394_bus_reset(marvin_hw_1394_t *l);

/* Finds the first other node that has an output master plug register. */
int p1394_find_camera(marvin_hw_1394_t *l, uint16_t *node, uint32_t *ompr);

/* The node's identity from its configuration ROM (IEEE 1212): the root directory's vendor id
 * (key 0x03) and model id (key 0x17), and the textual descriptor leaves that follow them (key
 * 0x81), e.g. "Canon" / "HV20". Every output is optional; strings are "" where the ROM has none
 * (a minimal ROM, or a leaf in another character set). Reads quadlets one by one, so not while a
 * read loop owns the event stream (call it at bring-up, like p1394_find_camera()). 0 if the root
 * directory could be read, -1 if not. */
int p1394_read_identity(marvin_hw_1394_t *l, uint16_t node, uint32_t *vendor_id, uint32_t *model_id,
                        char *vendor, size_t vendor_cap, char *model, size_t model_cap);

/* Adds / removes our point-to-point connection on the node's oPCR[0].
 * *opcr receives the register value (channel in bits 21:16). */
int p1394_connect(marvin_hw_1394_t *l, uint16_t node, uint32_t *opcr);
int p1394_disconnect(marvin_hw_1394_t *l, uint16_t node, uint32_t *opcr);

/* The node's EUI-64 from its bus info block (config ROM quadlets 3 and 4). 0 or -1. */
int p1394_node_guid(marvin_hw_1394_t *l, uint16_t node, uint32_t *hi, uint32_t *lo);

/* Our point-to-point connection on a source's oPCR[0] after a bus reset (topology already read).
 * Node IDs may change in a reset, so the source is found again by its GUID (have_guid; its old node
 * *node first, then every other node); without a GUID the old node ID is taken as it is (a guess).
 * IEC 61883-1: the owner re-establishes its connections within 1 s of a reset; a reset clears the
 * plug's point-to-point count (from memory of the standard and of Linux cmp_connection_update(); the
 * standards are not at hand), so a count of 0 is incremented again (p1394_connect), and a count the
 * device kept is left alone (*kept = 1; guess), so the connection is never counted twice.
 * 0: restored, *node = the source's node now, *opcr = its oPCR[0]; -1: the source is gone (no node
 * with that GUID); -2: the plug could not be read or the lock failed. On -1 / -2 the caller no
 * longer owns a connection there and must not release one (p1394_disconnect never decrements 0). */
int p1394_restore_connection(marvin_hw_1394_t *l, int have_guid, uint32_t guid_hi, uint32_t guid_lo,
                             uint16_t *node, uint32_t *opcr, int *kept);

/* Starts / stops isochronous receive of a channel on IR context 0 (the
 * data arrives as the image's stream-1 records). */
int p1394_ir_start(marvin_hw_1394_t *l, unsigned channel);
int p1394_ir_stop(marvin_hw_1394_t *l);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_HW_1394_H */
