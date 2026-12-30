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
 * The tunnel transport of the host 1394 stack: our own dv image, where the host is the FW3226's PCI
 * host. OHCI register cycles go through the image's PCI tunnel (tunnel entries, docs/reference/fpga-dv.md#tunnel-entries-and-replies),
 * "host memory" is the image's PCI target (§5: region 1 = a small RAM the host fills with entry op 4,
 * region 2 = write-through), and every DMA write of the FW3226 comes back as an event record of
 * event records (types 2 and 3). The host does the whole OHCI 1.1 bring-up itself: soft
 * reset, LPS, link enable, self-ID buffer, config ROM, AR and AT contexts.
 *
 * Two pluggable layers below it (docs/reference/host-1394.md):
 *   p1394_tunnel_io_t   runs one tunnel entry and delivers event records: the mock OHCI model in
 *                       tests, or the I2C entry protocol below, or later a USB-record path;
 *   p1394_tunnel_i2c_t  register reads/writes on the image's I2C slave (0xf0) over EP1 of our own
 *                       FX2 firmware (p1394_transport_i2c_fx2fw.h).
 *
 * Every address and offset the image decides is in p1394_tunnel_config_t, defaulted by
 * p1394_tunnel_config_default(); the defaults are assumptions (marked GUESS in the doc) until the
 * dv image's map is fixed.
 */

#ifndef P1394_TRANSPORT_TUNNEL_H
#define P1394_TRANSPORT_TUNNEL_H

#include "p1394_transport.h"
#include "marvin_hw_fpkt.h"
#include "../engine/marvin_pci.h"  /* marvin_pci_entry_t / marvin_pci_reply_t and the op / command codes (types only) */

#ifdef __cplusplus
extern "C" {
#endif

/* --- the entry / event I/O ----------------------------------------------------------------- */

typedef struct {
    /* Runs one tunnel entry (op, cmd, be, flags, addr, data; the callee sets the tag) and fills r.
     * 0 = a reply came (r->status says how the cycle went), -1 = no reply (transport failure). */
    int (*entry)(void *user, marvin_pci_entry_t *e, marvin_pci_reply_t *r);
    /* Waits up to timeout_ms for event records and hands each to p1394_tunnel_record(). Returns the number handled, 0 on timeout, < 0 on an
     * error. NULL = no event path (register access only: no self-IDs, AR or AT status). */
    int (*poll)(void *user, marvin_hw_1394_t *l, unsigned timeout_ms);
    /* Reads n image registers from reg on (dv: 20-23 identity, 41 status); 0 or -1. NULL = the
     * identity and BAR0 checks of the bring-up are skipped (tests). */
    int (*reg_read)(void *user, uint8_t reg, uint8_t *buf, unsigned n);
    void *user;
    /* Writes n image registers from reg on (dv: 98, the IR parser); 0 or -1. NULL = ir_start fails.
     * (Last, so an io filled field by field before this existed still compiles.) */
    int (*reg_write)(void *user, uint8_t reg, const uint8_t *buf, unsigned n);
    /* Optional batch of local RAM writes (op 4; they cannot fail on the PCI bus): runs e[0..n-1] in
     * order, several per transport write, and checks every reply.
     * Returns n, 0 when batching is off / unsupported (the caller then runs them one by one), -1 on a
     * failure. NULL = never batch. */
    int (*entry_batch)(void *user, marvin_pci_entry_t *e, unsigned n);
} p1394_tunnel_io_t;

/* dv image registers the transport reads (docs/reference/fpga-dv.md#registers) */
#define P1394_DV_R_IDENT   0x20   /* 'D', 'V', HDL revision, build options */
#define P1394_DV_R_OFF_WHY 0x3b   /* R: why the PCI layer went off (sticky): b0 interlock, b1 keep-alive, b2 host, b3 GNT#;
                                   * 3c-3f the status word (b3:0 of 3c: the fault code) */
#define P1394_DV_R_STATUS  0x41   /* status: b1 fault, b5 keep-alive expired, b7 BAR0 inside the target window */
#define P1394_DV_ST_FAULT          0x02   /* b1: fault */
#define P1394_DV_ST_INTA           0x08   /* b3 (dv rev 7, dvout rev 3): FW3226 INTA# (pad 126) live, 1 = high (not asserted) */
#define P1394_DV_ST_KEEPALIVE      0x20   /* b5: keep-alive expired (no I2C for 2.2 s: the layer switched off). Live: the
                                          * next I2C access clears it, so what stays to be read is b1, and 3b b1 */
#define P1394_DV_ST_BAR0_IN_WINDOW 0x80
/* phase 2 (docs/reference/fpga-dv.md#isochronous-receive): the IR parser (dv_ir.v) */
#define P1394_DV_R_IR_CTL     0x98   /* RW: b0 parser on (0 resets it), b1 forward the descriptor writebacks as events */
#define P1394_DV_R_IR_STATUS  0x99   /* R: b0 desync (rev 3: stuck until a restart: stop the context, 98 = 0, 1; rev 4:
                                      * live, the parser hunts for the next header by itself), b1 in a packet,
                                      * b2 full CIP next */
#define P1394_DV_R_IR_PKTS    0x9a   /* R: packets seen (empty ones included), u8 */
#define P1394_DV_R_IR_RESYNCS 0x9b   /* R (rev 4): desync events (bad header / bad trailer: FW3226 IR FIFO overflows), u8 */
#define P1394_DV_R_IR_BACKPRESSURE 0x9c   /* R (rev 8): the longest Retry run since the last read, 34 us ticks, u8 sat., cleared by the read */
#define P1394_DV_IR_ON        0x01
#define P1394_DV_IR_FWD_WB    0x02
#define P1394_DV_IR_RAW       0x04   /* bring-up: the IR data goes to region 2 + P1394_DV_IR_RAW_OFF as events */
#define P1394_DV_IR_RAW_OFF   0xf000u
#define P1394_DV_IR_DESYNC    0x01

/* phase 3: the dvout image (design id 5, identity 'D', 'O'; docs/reference/fpga-dv.md#the-dvout-image). The
 * dv registers above stay; dvout adds the IT engine (60-81) and the stream-0 event drain (9d-ff). */
#define P1394_DVOUT_R_IT_CTL    0x60   /* RW: P1394_DVOUT_IT_* below; 00 = IT reset (ring, parser, blocks, counters) */
#define P1394_DVOUT_R_IT_CHUNK  0x61   /* RW: OUT chunk length in 512-byte packets - 1 */
#define P1394_DVOUT_R_IT_CHAN   0x62   /* RW: b5:0 channel, b7:6 tag */
#define P1394_DVOUT_R_IT_SPEED  0x63   /* RW: b2:0 speed (0 S100, 1 S200, 2 S400), b7:4 sy */
#define P1394_DVOUT_R_IT_STATUS 0x64   /* R: 64-81 status (decoded by src/engine/marvin_itrec) */
#define P1394_DVOUT_ATREQ_PAY_MAX 56    /* the target RAM's 0x178-0x1bf belong to the IT engine: longer AV/C frames are not sent */
#define P1394_DVOUT_IT_REGS     0x22   /* registers 60-81 as p1394_tunnel_it_status returns them */
#define P1394_DVOUT_IT_ON       0x01   /* 60 b0: on (0 = IT reset) */
#define P1394_DVOUT_IT_REPAY    0x02   /* 60 b1: underrun debt repaid by dropping host empty packets */
#define P1394_DVOUT_IT_ZERO_LEN 0x04   /* 60 b2: underruns send zero-length packets (no CIP) */
#define P1394_DVOUT_IT_FREE_K2  0x08   /* 60 b3: free block k when block k + 2 is fetched (no status writebacks) */
#define P1394_DVOUT_IT_FWD_WB   0x10   /* 60 b4: forward the IT status writebacks as events (debug) */
#define P1394_DVOUT_IT_EP2_ONLY 0x20   /* 60 b5: OUT records on EP 0x02 only (no EP2 / EP6 alternation) */

/* OHCI 1.1 isochronous transmit (chapter 9; FW322 data sheet 5.43, 5.44, 5.58, 5.59) */
#define P1394_OHCI_ISO_XMIT_INT_EVENT_CLEAR 0x094
#define P1394_OHCI_ISO_XMIT_INT_MASK_CLEAR  0x09c
#define P1394_OHCI_IT_CTX(n)        (0x200u + 16u * (unsigned)(n))   /* + P1394_OHCI_CTX_SET / _CLEAR / _CMDPTR */
#define P1394_IT_CYCLE_MATCH_EN     0x80000000u   /* cleared by the HC once the context is active */
#define P1394_IT_CYCLE_MATCH_SHIFT  16            /* bits 30:16: seconds bits 1:0 << 13 | cycle count */
#define P1394_IT_CTX_RUN            0x00008000u
#define P1394_IT_CTX_WAKE           0x00001000u
#define P1394_IT_CTX_DEAD           0x00000800u
#define P1394_IT_CTX_ACTIVE         0x00000400u
#define P1394_IT_CTX_EVENT(v)       ((v) & 0x1fu) /* event code after an OUTPUT_LAST (0x11 ack_complete) */
#define P1394_IT_DESC_BLOCKS        16            /* the dvout ring: 16 blocks of 64 bytes, Z = 3 */
#define P1394_IT_DESC_Z             3

/* OHCI 1.1 isochronous receive (chapter 10; FW322 data sheet 5.60-5.62) */
#define P1394_OHCI_ISO_RECV_INT_EVENT_CLEAR 0x0a4
#define P1394_OHCI_ISO_RECV_INT_MASK_CLEAR  0x0ac
#define P1394_OHCI_IR_CTX(n)        (0x400u + 32u * (unsigned)(n))   /* + P1394_OHCI_CTX_SET / _CLEAR / _CMDPTR */
#define P1394_OHCI_IR_MATCH         0x10                              /* ContextMatch, relative to the context */
#define P1394_IR_BUFFER_FILL        0x80000000u
#define P1394_IR_ISOCH_HEADER       0x40000000u
#define P1394_IR_MATCH_TAG1         0x20000000u   /* tag 01: packets with a CIP header (IEC 61883) */
#define P1394_IR_CTX_DEAD           0x00000800u
#define P1394_IR_CTX_ACTIVE         0x00000400u
#define P1394_IR_CTX_RUN            0x00008000u

/* --- the memory map and bring-up choices ---------------------------------------------------- */

typedef struct {
    /* PCI side */
    int pci_setup;            /* 1: link_init enables the layer, programs BAR0 and Command, then parks GNT#
                               * and enables the target; 0: the caller did all that */
    uint32_t cfg_base;        /* added to configuration-cycle addresses (IDSEL; 0: strapped) */
    uint32_t pci_id;          /* PCI config 00 (device << 16 | vendor) the chip answers once out of reset:
                               * 581111c1 (Agere FW322/323: the 500/700's FW3226 read it in round 4; the
                               * Deluxe's FW323-06 (guess) the same); 0 = no readiness wait */
    unsigned pci_ready_ms;    /* p1394_tunnel_guid_check: how long config 00 may read 0 / ffffffff or
                               * master-abort after PRST# was released before the chip counts as absent */
    uint32_t bar0;            /* PCI address given to BAR0 (the OHCI registers, 4 KB) */
    uint32_t tgt_base;        /* the image's target window (TGT_BASE, 256 KB aligned); region n at + n << 16 */
    /* region 1 (RAM, byte offsets; the RAM is ram_size bytes, filled with entry op 4) */
    uint32_t ram_size;
    uint32_t rom_off;         /* config ROM image (big-endian quadlets), 1 KB aligned PCI address */
    uint32_t atreq_off;       /* AT request descriptor block (48 bytes) */
    uint32_t atrsp_off;       /* AT response descriptor block (48 bytes) */
    uint32_t arreq_desc_off;  /* AR request: two INPUT_MORE descriptors (32 bytes) */
    uint32_t arrsp_desc_off;  /* AR response: two INPUT_MORE descriptors (32 bytes) */
    uint32_t atreq_pay_off;   /* AT request payload (atreq_pay_max bytes; dvout's IT engine keeps its underrun
                               * template and block table at 0x178-0x1bf) */
    uint32_t atreq_pay_max;
    uint32_t atrsp_pay_off;   /* AT response payload (up to 128 bytes; may be smaller, see the doc) */
    uint32_t atrsp_pay_max;
    /* region 2 (write-through, byte offsets) */
    uint32_t selfid_off;      /* self-ID buffer, 2 KB aligned */
    uint32_t arreq_buf_off;   /* AR request buffers: two of ar_buf_size bytes, back to back */
    uint32_t arrsp_buf_off;   /* AR response buffers: two of ar_buf_size bytes */
    uint32_t ar_buf_size;
    /* OHCI / PHY choices */
    int cycle_master;         /* LinkControl cycleMaster (the vendor sets it always) */
    int root_holdoff;         /* 1: link_init's bus reset also sets PHY RHB, so our node becomes (and stays)
                               * root and, as cycle master, sends the cycle starts isochronous transmit needs
                               * (dvout; round 13: a capturing box was root with its link down). 0: RHB as it was */
    int bib_image_valid;      /* HCControl BIBimageValid with linkEnable (OHCI 1.1 config ROM handling) */
    uint8_t phy_disable_ports;  /* PHY ports to disable (bit n = port n; the vendor: 1 and 2 on the 500) */
    uint32_t at_retries;      /* ATRetries */
    unsigned gnt_retries;     /* repeats of an entry answered status 7 (grant timeout: nothing was driven) */
    unsigned lps_tries;       /* reads of HCControl / BusOptions waiting for SCLK after LPS */
    /* round 4 (docs/reference/host-1394.md#hardware-results) */
    int guid_cfg;             /* 1: the GUID goes into the FW3226's PCI config 70 (hi) / 74 (lo), write-once
                               * per power-up; its OHCI GUIDHi/Lo (024/028) are read-only */
    unsigned rsp_timeout_cycles;  /* AT response expiry: CycleTimer + this many 125 us cycles (8000 = 1 s) */
    unsigned keepalive_ms;    /* image register read (41) when the I2C slave was idle this long; the dv
                               * layer switches itself off after 2^26 IFCLK (2.2 s) without I2C. 0 = off */
    /* phase 2: isochronous receive (docs/reference/fpga-dv.md#isochronous-receive) */
    unsigned ir_context;      /* OHCI IR context used (0-7; the FW3226 has 8) */
    uint32_t ir_desc_off;     /* the image's synthesized INPUT_MORE ring in region 0 (CommandPtr = tgt_base + this | Z 1) */
    int ir_fwd_writebacks;    /* 1: dv register 98 b1, the descriptor status writebacks come as events (debug) */
    unsigned ir_stop_tries;   /* ContextControl reads waiting for !active after run is cleared */
    int ir_raw;               /* 1 (bring-up): parser off, 98 b2: the FW3226's raw buffer-fill writes (header,
                               * payload, trailer) come back as events, handed to p1394_tunnel_t.ir_raw_fn */
    /* phase 3 (docs/reference/fpga-dv.md#the-dvout-image) */
    uint8_t ident[2];         /* image identity at registers 20-21: 'D', 'V' (dv), 'D', 'O' (dvout); 0, 0 = 'D', 'V' */
    unsigned it_context;      /* OHCI IT context used by it_stop / it_status before an it_start (0-7) */
    uint32_t it_desc_off;     /* the image's synthesized IT ring in region 0 (CommandPtr = tgt_base + this | Z 3) */
    /* INTA# (docs/reference/fpga-dv.md#inta-interrupts): IntMask set at the end of link_init (masterIntEnable is added). The
     * events here have no DMA write of their own; bus resets, self-IDs, AR packets and AT status do and are
     * never masked in. The image reports INTA# edges as notices (register 55 b2 must be set by the caller);
     * the transport then reads IntEvent, handles and clears the masked bits until none is left (the line
     * is level-sensitive), and the keep-alive's read of 41 b3 catches a low level a notice missed.
     * 0 = IntMask stays 0 (no interrupts, as before revision 7). */
    uint32_t int_mask;
} p1394_tunnel_config_t;

void p1394_tunnel_config_default(p1394_tunnel_config_t *c);

/* --- the transport state --------------------------------------------------------------------- */

typedef struct {
    p1394_tunnel_config_t cfg;
    p1394_tunnel_io_t io;
    marvin_hw_1394_t *l;

    uint32_t at_status_pci;      /* PCI address of the xferStatus quadlet of the AT packet in flight, 0 none */
    int reset_pending;           /* a bus reset was seen; IntEvent busReset is cleared before the next AT packet */
    unsigned rearm;              /* AR descriptors to re-arm (bit 2 c + k), done in pump / at_send */
    int ar_up, loss_check;       /* AR contexts set up; 1: events were lost. A full buffer's writeback, a bus reset or
                                  * an INTA# notice may be among them: the resCounts (target RAM) and IntEvent are read
                                  * back (pump / at_send) */

    /* AR packets, reassembled from the write-through quadlets in write order (0 req, 1 rsp) */
    struct {
        uint8_t buf[4096 + 64];
        unsigned len;
        uint32_t next;           /* PCI address the next quadlet should be written at, 0 = any */
        int resync;              /* 1: dropping until a resCount writeback gives a packet boundary,
                                  * 2: waiting for the write at sync */
        uint32_t sync;
        unsigned long packets, errors;
    } ar[2];

    /* event records: the address after the last type-2 record (type 3 continues there) */
    uint32_t ev_next;
    int ev_valid;

    /* notice records (type 4) */
    unsigned long notices, inta_changes, fault_notices;
    unsigned long events_lost;   /* notices kind 3: the image dropped events (its event FIFO was full while iso ran) */
    unsigned inta_level, last_fault;   /* last INTA# level; last fault arg (off reasons b7:4, code b3:0) */
    uint32_t notice_uptime;

    /* INTA# (cfg.int_mask): int_armed once link_init has set IntMask; inta_pending: a low level was
     * reported (notice or 41 b3) and IntEvent is to be read */
    int int_armed, inta_pending;
    unsigned long int_services;        /* IntEvent reads done for INTA# */
    unsigned long int_unrecoverable, int_cycle_too_long, int_posted_write_err, int_reg_access_fail;
    uint32_t int_last;                 /* the last masked IntEvent bits handled */

    /* self-ID buffer shadow; valid[i]: quadlet i written since the current reset's first packet */
    uint32_t selfid[512];
    uint8_t selfid_valid[512];

    /* statistics */
    unsigned long entries, entry_failures, cycle_errors, events, events_type3_dropped, unknown_writes;
    unsigned long batched;       /* RAM writes that went through io.entry_batch */
    unsigned last_status;        /* status of the last failed cycle (marvin_pci reply status) */
    unsigned long gnt_timeouts;  /* replies with status 7 (retried; counted per reply) */
    unsigned bar0_relocations;   /* BAR0 moved because 41 b7 said it was inside the target window */

    /* link_init: DMA writes still in flight from an earlier session (an AR context of the last run
     * completes its write once GNT# is parked again) are discarded before the AR contexts start */
    int draining;
    unsigned long stale_events;

    /* the GUID the FW3226 publishes (the vendor driver's order, p1394_tunnel_guid), read back
     * from PCI config 70/74. guid_locked: 70/74 already held another value (written since the
     * FW3226's power-up, e.g. by the vendor driver): only a power cycle (fw-power cycle) frees them;
     * the link runs with the held GUID (our ROM is built with it, so its CRC stays right). */
    uint32_t guid_hi, guid_lo;
    int guid_locked;

    /* keep-alive (cfg.keepalive_ms): time of the last I2C access, reads done, last register 41 */
    unsigned long long last_io_ms;
    unsigned long keepalives;
    uint8_t status41;
    int layer_off;               /* the layer is off: 41 b5 (keep-alive expired) or b1 (fault) seen, or a cycle refused.
                                  * Logged once; PCI cycles fail at once from then on; link_init again */
    char layer_why[96];          /* ... why (p1394_tunnel_layer_text), "" while it is on */
    int fault_pending;           /* a fault notice came: the next pump reads 41 whatever the traffic */

    /* isochronous receive (ir_start / ir_stop): the records arrive on stream type 1, which is not the
     * transport's business (src/engine/marvin_dvrec.h rebuilds the DV / HDV stream from them) */
    int ir_running;
    unsigned ir_channel;
    unsigned long ir_starts;
    uint32_t ir_ctl_read;        /* ContextControl read back after the start (or the failed check) */
    /* cfg.ir_raw: each raw IR write quadlet (data as written: AD[7:0] = the lowest byte), in order;
     * off = offset in the 4 KB raw buffer. Set by the caller after p1394_tunnel_attach. */
    void (*ir_raw_fn)(void *user, uint32_t off, uint32_t data);
    void *ir_raw_user;
    unsigned long ir_raw_quadlets;

    /* isochronous transmit (dvout, p1394_tunnel_it_start / _stop) */
    int it_running;
    unsigned it_ctx;             /* the context of the last start (cfg.it_context until then) */
    unsigned long it_starts, it_late_starts;
    uint32_t it_ctl_read;        /* ContextControl read back after the start */
    uint32_t it_start_cycle;     /* cycle timer (seconds * 8000 + count) read after the start, if cycle-matched */
} p1394_tunnel_t;

extern const p1394_transport_ops_t p1394_tunnel_ops;

/* Initialises t (config NULL = defaults) and makes it l's transport. Call after p1394_init(). */
void p1394_tunnel_attach(marvin_hw_1394_t *l, p1394_tunnel_t *t, const p1394_tunnel_io_t *io,
                         const p1394_tunnel_config_t *cfg);

/* One record of the event FIFO (docs/reference/fpga-dv.md#tunnel-entries-and-replies): rtype 2 event (9 bytes:
 * addr u32 LE, byte enables, data u32 LE), 3 event+ (4 bytes: data, at the previous address + 4).
 * Record type 1 (entry replies) is the io's business and ignored here; type 4 (notices) is counted
 * (notices, inta_level, last_fault); an INTA# notice with level 0 makes the next pump read IntEvent
 * (cfg.int_mask). */
void p1394_tunnel_record(marvin_hw_1394_t *l, unsigned rtype, const uint8_t *payload, unsigned len);
/* Event records were lost (or may have been
 * discarded before): type-3 records are dropped until the next type 2, and the
 * AR reassembly waits for the next packet boundary. */
void p1394_tunnel_stream_loss(marvin_hw_1394_t *l);
/* One DMA write quadlet of the FW3226 (what an event record carries). */
void p1394_tunnel_dma_write(p1394_tunnel_t *t, uint32_t addr, unsigned be, uint32_t data);

/* Keep-alive: reads image register 41 if no I2C access happened for cfg.keepalive_ms (p1394_pump
 * does this by itself, also while it waits). A caller that idles without pumping calls this at
 * least every ~1 s. 1 = a read was done, 0 = not needed, -1 = the read failed or the layer is off
 * (t->layer_off; 41 in t->status41). */
int p1394_tunnel_keepalive(marvin_hw_1394_t *l);

/* Why the PCI layer is off, for people: registers 3b and 3c. Returns out. */
const char *p1394_tunnel_layer_text(uint8_t off_why, uint8_t code, char *out, size_t cap);

/* The GUID we publish (marvin_hw_read_guid: the vendor config op 80 03, or our firmware's INFO), in the
 * VENDOR DRIVER's order (owner 2026-12-19): the 8 stored bytes are the EUI-64 least significant byte
 * first (fb 82 ad 03 12 8d 30 00 on the 500); dev->guid_hi / _lo hold them as read (fb82ad03
 * 128d3000). PCI config 70 = bswap(guid_hi) = 03ad82fb, 74 = bswap(guid_lo) = 00308d12: the IEEE
 * halves swapped, exactly what the vendor driver writes, so a box that ran it already holds our
 * value. No GUID: the vendor transport's fallback. */
void p1394_tunnel_guid(const marvin_hw_device_t *dev, uint32_t *hi, uint32_t *lo);

/* The GUID check of the open (owner 2026-12-19; marvin_hw_bringup_load after a FireWire image is loaded
 * and PRST# released, in the mode's streaming alt): without a link (no marvin_hw_1394_t), the PCI layer
 * switched on (control: clear fault, enable), then a bounded readiness wait: PCI config 00 is read
 * until it answers cfg.pci_id, for at most cfg.pci_ready_ms (a master abort, 0 or ffffffff mean the
 * chip is not out of reset yet: PCI 2.2 allows 2^25 clocks after RST#; any other value is the wrong
 * chip: -1 at once). Then want_hi / want_lo (p1394_tunnel_guid) written into PCI config 70 / 74 and
 * read back, the layer switched off again (control 0). 70/74 are write-once until the FW3226 / FW323
 * loses power, so a value written since its power-up by someone else stays. 0 = ours is held, 1 =
 * another value is held (*held_*, may be NULL), -1 = a cycle failed or the chip never answered.
 * cfg NULL = defaults (cfg_base, gnt_retries, pci_id, pci_ready_ms). */
int p1394_tunnel_guid_check(const p1394_tunnel_io_t *io, const p1394_tunnel_config_t *cfg, uint32_t want_hi,
                            uint32_t want_lo, uint32_t *held_hi, uint32_t *held_lo);

/* The IR parser's status (dv registers 99, 9a; either pointer may be NULL). 0 or -1. Revision 3:
 * a desync (99 b0) needs p1394_ir_stop() + p1394_ir_start() again; revision 4 resyncs by itself
 * (99 b0 only while it hunts; a desync that lasts is the host's cue for a restart). */
int p1394_tunnel_ir_status(marvin_hw_1394_t *l, uint8_t *status, uint8_t *packets);

/* As p1394_tunnel_ir_status, plus register 9b (revision 4: desync / resync events, u8; reads 0 on
 * revision 3). Any pointer may be NULL. 0 or -1. */
int p1394_tunnel_ir_status3(marvin_hw_1394_t *l, uint8_t *status, uint8_t *packets, uint8_t *resyncs);

/* Register 9c (revision 8; docs/reference/device-buffers.md): the longest run of region-3 writes
 * answered Retry since the last read, in ticks of 1024 IFCLK (34 us), u8 saturating; the read clears
 * it. 0 or -1. */
int p1394_tunnel_ir_backpressure(marvin_hw_1394_t *l, uint8_t *ticks);

/* --- isochronous transmit (dvout; docs/reference/fpga-dv.md#it-descriptors, #underruns-and-debt) ----------------------- */

/* What the IT engine is set up with (registers 60-63). */
typedef struct {
    uint8_t control;          /* register 60: P1394_DVOUT_IT_ON | _REPAY | ... (spec: ON | REPAY) */
    unsigned chunk_packets;   /* OUT chunk in 512-byte packets (1-256; default 32 = 16 KB) -> 61 = this - 1 */
    unsigned channel;         /* 0-63 */
    unsigned tag;             /* 0-3 (1: CIP, IEC 61883) */
    unsigned speed;           /* 0 S100, 1 S200, 2 S400 */
    unsigned sy;              /* 0-15 */
} p1394_tunnel_dvout_it_cfg_t;

void p1394_tunnel_dvout_it_cfg_default(p1394_tunnel_dvout_it_cfg_t *c);   /* ON | REPAY, 32, ch 63, tag 1, S100, sy 0 */

/* The dvout IT reset in two halves (host-1394.md "Isochronous transmit host side" step 2), so the caller re-selects alt 2
 * (marvin_hw_reselect_alt, FIFORESET: stale OUT packets gone) between them:
 *   p1394_tunnel_dvout_it_off    60 = 00: IT reset (ring, record parser, block state, counters);
 *   p1394_tunnel_dvout_it_setup  61, 62, 63 in one write (auto-increment), then 60 = c->control.
 * 0 or -1 (no register write path, a bad field, an I2C failure). */
int p1394_tunnel_dvout_it_off(marvin_hw_1394_t *l);
int p1394_tunnel_dvout_it_setup(marvin_hw_1394_t *l, const p1394_tunnel_dvout_it_cfg_t *c);

/* Starts OHCI IT context ctx (0-7) on the dvout descriptor ring (host-1394.md "Isochronous transmit host side" step 4): ContextControlClear
 * all, CommandPtr = tgt_base + it_desc_off | 3, IsoXmitIntMaskClear and IsoXmitIntEventClear bit ctx,
 * ContextControlSet run (| cycleMatchEnable | match << 16), ContextControl read back.
 * cycle_match: -1 = start at once; else S = seconds * 8000 + cycle count (as p1394_tunnel_cycle_timer
 * returns; any seconds, the HC compares the low 2 bits, so S must be less than 4 s ahead).
 * Returns 0 = running; 1 = running, but the cycle timer read after the start was already at or past S
 * (the context waits until the 2-bit seconds come round, up to 4 s: stop and start again with a later
 * S); -1 = failed (run not set or dead read back: the context is stopped again; or an I/O error). */
int p1394_tunnel_it_start(marvin_hw_1394_t *l, unsigned ctx, int32_t cycle_match);

/* ContextControlClear run, waits (bounded, cfg.ir_stop_tries reads) for active to drop, then 60 = 00
 * (skipped without a register write path). 0 or -1. */
int p1394_tunnel_it_stop(marvin_hw_1394_t *l);

/* The IT context's ContextControl and dvout registers 60-81 (regs[i] = register 0x60 + i); either
 * pointer may be NULL. 0 or -1. */
int p1394_tunnel_it_status(marvin_hw_1394_t *l, uint32_t *ctx_control, uint8_t regs[P1394_DVOUT_IT_REGS]);

/* The OHCI CycleTimer: raw register, and cycle = seconds (7 bits) * 8000 + cycle count (a count
 * >= 8000, never valid, reads as whole seconds). Either pointer may be NULL. 0 or -1. */
int p1394_tunnel_cycle_timer(marvin_hw_1394_t *l, uint32_t *raw, uint32_t *cycle);

/* Raw access for tools and tests (0 or -1): one PCI configuration cycle, local RAM write, control. */
int p1394_tunnel_cfg_write(p1394_tunnel_t *t, unsigned reg, uint32_t val);
int p1394_tunnel_cfg_read(p1394_tunnel_t *t, unsigned reg, uint32_t *val);
int p1394_tunnel_ram_write(p1394_tunnel_t *t, uint32_t off, uint32_t val);
int p1394_tunnel_ctl(p1394_tunnel_t *t, uint8_t ctl);

/* --- the I2C entry protocol ----------------------------------------------------------------- */

/* Register access on the image's I2C slave (0xf0, 7-bit 0x78): n bytes from register reg on,
 * auto-increment. 0 or -1. */
typedef struct {
    int (*write)(void *user, uint8_t reg, const uint8_t *buf, unsigned n);
    int (*read)(void *user, uint8_t reg, uint8_t *buf, unsigned n);
    void *user;
} p1394_tunnel_i2c_t;

/* Tunnel registers on that slave (docs/reference/fpga-dv.md#registers; dv and dvout alike). */
#define P1394_I2C_R_GO    0x30    /* R: entries handed to the core, u8, then 31: replies written, u8 */
#define P1394_I2C_R_DRAIN 0x9d    /* R: 9d record bytes waiting (sat. 255), 9e-9f bytes popped u16 LE, a0-ff pop the record stream */
#define P1394_I2C_R_PORT  0xa0    /* W: the queue port, whole 12-byte entries */
#define P1394_I2C_BATCH_MAX 5     /* entries per queue-port write (61-byte I2C writes of our FX2 firmware) */
#define P1394_I2C_DRAIN_MAX 57    /* record bytes per drain read: 3 + 57 = 60 = P1394_FX2FW_I2C_MAX_IO */
#define P1394_I2C_PEND    4096u   /* event records read while waiting for a reply, kept for the next poll */

typedef struct {
    p1394_tunnel_i2c_t bus;
    uint8_t tag;             /* of the last entry written */
    unsigned long entries;
    /* RAM-write batching (io.entry_batch; docs/reference/host-1394.md#isochronous-transmit-host-side): 0 = off
     * (default), else entries per I2C write (at most P1394_I2C_BATCH_MAX). Every entry's reply is checked. */
    unsigned batch_max;
    unsigned long batch_writes, batch_entries;

    /* replies: the entries of the last write, answered in order */
    int acc_known;           /* acc is register 30 as of the last entry (each entry must count exactly once) */
    uint8_t acc;
    uint8_t want_tag;        /* the tag the next reply must carry */
    unsigned want, got;      /* replies expected / in rep[] */
    marvin_pci_reply_t rep[P1394_I2C_BATCH_MAX];
    unsigned long stray_replies;   /* replies nobody waited for (an entry given up on, or run twice) */

    /* the event drain: every read is 3 + n bytes from 9d on */
    unsigned drain_idle;     /* n when nothing is known to be waiting (11: one type-2 record) */
    unsigned drain_left;     /* committed bytes known to be waiting after the last read (255: maybe more) */
    int drain_sync;          /* 0: the next byte position is unknown (first read, a gap, a bad header) */
    uint16_t drain_pops;     /* expected pop count (9e-9f) of the next read */
    int drain_pops_valid;    /* 0: no read yet (nothing to compare the pop count with) */
    unsigned rec_hdr;        /* reassembly: header bytes seen (0-2) */
    uint8_t rec_type;
    unsigned rec_len, rec_have;
    uint8_t rec[16];
    unsigned long long drain_empty_ms, drain_busy_ms;   /* time of the last empty read / of the last record */
    unsigned drain_fails;    /* failed reads in a row */
    unsigned long drain_reads, drain_bytes, drain_pads, drain_records, drain_gaps, drain_skipped, drain_errors;

    /* records other than replies, in order, for the next poll (type 0 = a loss at this place) */
    struct { uint8_t type, len; uint8_t d[16]; } pend[P1394_I2C_PEND];
    unsigned pend_head, pend_n;
    unsigned long pend_over;
} p1394_tunnel_i2c_io_t;

/* Fills io with the I2C protocol of the dv and dvout images over bus (s keeps its state).
 * io->entry / entry_batch: the entries go to the queue port, the replies come back through the event drain (every
 * reply's tag and status is checked, and register 30 must have advanced by exactly the entries written: an I2C
 * write repeated after a lost acknowledge would run them twice). Other records met while waiting are kept for the
 * next poll, so the transport's record callbacks never run inside an entry.
 * io->poll = p1394_tunnel_i2c_drain_poll: hands the records (types 2 / 3 event, 4 notice) to p1394_tunnel_record().
 * Drain (docs/reference/fpga-dv.md#event-drain-over-i2c): records split across reads are reassembled; 0x00 at a
 * record boundary is an empty-FIFO pad. A pop count that does not continue (a read whose USB transfer failed
 * popped bytes we never saw) is a gap: p1394_tunnel_stream_loss(), the partial record is dropped, and the parser
 * resynchronises at the next record boundary the waiting count gives. */
void p1394_tunnel_io_i2c(p1394_tunnel_io_t *io, p1394_tunnel_i2c_io_t *s, const p1394_tunnel_i2c_t *bus);
/* k entries (1 .. P1394_I2C_BATCH_MAX; their tags are set here) in one queue-port write, their replies into r[0..k-1]
 * whatever their status. 0, or -1: a failed transfer, a reply missing, an entry run twice (tools; the transport uses
 * io->entry / entry_batch). */
int p1394_tunnel_i2c_run(p1394_tunnel_i2c_io_t *s, marvin_pci_entry_t *e, unsigned k, marvin_pci_reply_t *r);
/* The drain's poll (user = the p1394_tunnel_i2c_io_t): reads while records are waiting, up to timeout_ms; the
 * number of records handled, 0 on timeout, -1 when an I2C read failed. An idle bus is read less often. */
int p1394_tunnel_i2c_drain_poll(void *user, marvin_hw_1394_t *l, unsigned timeout_ms);

/* The 12-byte entry and 8-byte reply encodings (docs/reference/fpga-dv.md#tunnel-entries-and-replies; the same as marvin_pci.c's, here
 * so the core needs nothing from the engine library). */
void p1394_tunnel_entry_encode(const marvin_pci_entry_t *e, uint8_t out[12]);
void p1394_tunnel_reply_decode(const uint8_t in[8], marvin_pci_reply_t *r);

#ifdef __cplusplus
}
#endif

#endif /* P1394_TRANSPORT_TUNNEL_H */
