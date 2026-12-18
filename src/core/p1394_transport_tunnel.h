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
 * host. OHCI register cycles go through the image's PCI tunnel (tunnel entries, phase1-pci.md §2),
 * "host memory" is the image's PCI target (§5: region 1 = a small RAM the host fills with entry op 4,
 * region 2 = write-through), and every DMA write of the FW3226 comes back as an event record of
 * stream type 2 (record types 2 and 3). The host does the whole OHCI 1.1 bring-up itself: soft
 * reset, LPS, link enable, self-ID buffer, config ROM, AR and AT contexts.
 *
 * Two pluggable layers below it (docs/handoff/host-1394-transport.md):
 *   p1394_tunnel_io_t   runs one tunnel entry and delivers event records: the mock OHCI model in
 *                       tests, or the I2C entry protocol below, or later a USB-record path;
 *   p1394_tunnel_i2c_t  register reads/writes on the image's I2C slave (0xf0): over the vendor
 *                       firmware's config ops today (p1394_tunnel_i2c_fpkt), over EP1 of our own
 *                       FX2 firmware later - only these two callbacks change.
 *
 * Every address and offset the image decides is in p1394_tunnel_config_t, defaulted by
 * p1394_tunnel_config_default(); the defaults are assumptions (marked GUESS in the doc) until the
 * dv image's map is fixed.
 */

#ifndef P1394_TRANSPORT_TUNNEL_H
#define P1394_TRANSPORT_TUNNEL_H

#include "p1394_transport.h"
#include "pinnacle_fpkt.h"
#include "../engine/pin_pci.h"   /* pin_pci_entry_t / pin_pci_reply_t and the op / command codes (types only) */

#ifdef __cplusplus
extern "C" {
#endif

/* --- the entry / event I/O ----------------------------------------------------------------- */

typedef struct {
    /* Runs one tunnel entry (op, cmd, be, flags, addr, data; the callee sets the tag) and fills r.
     * 0 = a reply came (r->status says how the cycle went), -1 = no reply (transport failure). */
    int (*entry)(void *user, pin_pci_entry_t *e, pin_pci_reply_t *r);
    /* Waits up to timeout_ms for event records and hands each to p1394_tunnel_record() (or a whole
     * stream to p1394_tunnel_on_fpkt_record). Returns the number handled, 0 on timeout, < 0 on an
     * error. NULL = no event path (register access only: no self-IDs, AR or AT status). */
    int (*poll)(void *user, pinnacle_1394_t *l, unsigned timeout_ms);
    /* Reads n image registers from reg on (dv: 20-23 identity, 41 status); 0 or -1. NULL = the
     * identity and BAR0 checks of the bring-up are skipped (pciprobe-style images, tests). */
    int (*reg_read)(void *user, uint8_t reg, uint8_t *buf, unsigned n);
    void *user;
    /* Writes n image registers from reg on (dv: 98, the IR parser); 0 or -1. NULL = ir_start fails.
     * (Last, so an io filled field by field before this existed still compiles.) */
    int (*reg_write)(void *user, uint8_t reg, const uint8_t *buf, unsigned n);
} p1394_tunnel_io_t;

/* dv image registers the transport reads (docs/handoff/dv-image.md section 3) */
#define P1394_DV_R_IDENT   0x20   /* 'D', 'V', HDL revision, build options */
#define P1394_DV_R_STATUS  0x41   /* status: b1 fault, b5 keep-alive expired, b7 BAR0 inside the target window */
#define P1394_DV_ST_FAULT          0x02   /* b1: fault */
#define P1394_DV_ST_KEEPALIVE      0x20   /* b5: keep-alive expired (no I2C for 2.2 s: the layer switched off) */
#define P1394_DV_ST_BAR0_IN_WINDOW 0x80
/* phase 2 (docs/handoff/phase2-dv-capture.md): the IR parser (dv_ir.v) */
#define P1394_DV_R_IR_CTL     0x98   /* RW: b0 parser on (0 resets it), b1 forward the descriptor writebacks as events */
#define P1394_DV_R_IR_STATUS  0x99   /* R: b0 desync (rev 3: stuck until a restart: stop the context, 98 = 0, 1; rev 4:
                                      * live, the parser hunts for the next header by itself), b1 in a packet,
                                      * b2 full CIP next */
#define P1394_DV_R_IR_PKTS    0x9a   /* R: packets seen (empty ones included), u8 */
#define P1394_DV_R_IR_RESYNCS 0x9b   /* R (rev 4): desync events (bad header / bad trailer: FW3226 IR FIFO overflows), u8 */
#define P1394_DV_IR_ON        0x01
#define P1394_DV_IR_FWD_WB    0x02
#define P1394_DV_IR_RAW       0x04   /* bring-up: the IR data goes to region 2 + P1394_DV_IR_RAW_OFF as events */
#define P1394_DV_IR_RAW_OFF   0xf000u
#define P1394_DV_IR_DESYNC    0x01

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
    uint32_t bar0;            /* PCI address given to BAR0 (the OHCI registers, 4 KB) */
    uint32_t tgt_base;        /* the image's target window (TGT_BASE, 256 KB aligned); region n at + n << 16 */
    /* region 1 (RAM, byte offsets; the RAM is ram_size bytes, filled with entry op 4) */
    uint32_t ram_size;
    uint32_t rom_off;         /* config ROM image (big-endian quadlets), 1 KB aligned PCI address */
    uint32_t atreq_off;       /* AT request descriptor block (48 bytes) */
    uint32_t atrsp_off;       /* AT response descriptor block (48 bytes) */
    uint32_t arreq_desc_off;  /* AR request: two INPUT_MORE descriptors (32 bytes) */
    uint32_t arrsp_desc_off;  /* AR response: two INPUT_MORE descriptors (32 bytes) */
    uint32_t atreq_pay_off;   /* AT request payload (128 bytes) */
    uint32_t atrsp_pay_off;   /* AT response payload (up to 128 bytes; may be smaller, see the doc) */
    uint32_t atrsp_pay_max;
    /* region 2 (write-through, byte offsets) */
    uint32_t selfid_off;      /* self-ID buffer, 2 KB aligned */
    uint32_t arreq_buf_off;   /* AR request buffers: two of ar_buf_size bytes, back to back */
    uint32_t arrsp_buf_off;   /* AR response buffers: two of ar_buf_size bytes */
    uint32_t ar_buf_size;
    /* OHCI / PHY choices */
    int cycle_master;         /* LinkControl cycleMaster (the vendor sets it always) */
    int bib_image_valid;      /* HCControl BIBimageValid with linkEnable (OHCI 1.1 config ROM handling) */
    uint8_t phy_disable_ports;  /* PHY ports to disable (bit n = port n; the vendor: 1 and 2 on the 500) */
    uint32_t at_retries;      /* ATRetries */
    unsigned gnt_retries;     /* repeats of an entry answered status 7 (grant timeout: nothing was driven) */
    unsigned lps_tries;       /* reads of HCControl / BusOptions waiting for SCLK after LPS */
    /* round 4 (host-1394-transport.md section 10) */
    int guid_cfg;             /* 1: the GUID goes into the FW3226's PCI config 70 (hi) / 74 (lo), write-once
                               * per power-up; its OHCI GUIDHi/Lo (024/028) are read-only */
    unsigned rsp_timeout_cycles;  /* AT response expiry: CycleTimer + this many 125 us cycles (8000 = 1 s) */
    unsigned keepalive_ms;    /* image register read (41) when the I2C slave was idle this long; the dv
                               * layer switches itself off after 2^26 IFCLK (2.2 s) without I2C. 0 = off */
    /* phase 2: isochronous receive (docs/handoff/phase2-dv-capture.md) */
    unsigned ir_context;      /* OHCI IR context used (0-7; the FW3226 has 8) */
    uint32_t ir_desc_off;     /* the image's synthesized INPUT_MORE ring in region 0 (CommandPtr = tgt_base + this | Z 1) */
    int ir_fwd_writebacks;    /* 1: dv register 98 b1, the descriptor status writebacks come as events (debug) */
    unsigned ir_stop_tries;   /* ContextControl reads waiting for !active after run is cleared */
    int ir_raw;               /* 1 (bring-up): parser off, 98 b2: the FW3226's raw buffer-fill writes (header,
                               * payload, trailer) come back as events, handed to p1394_tunnel_t.ir_raw_fn */
} p1394_tunnel_config_t;

void p1394_tunnel_config_default(p1394_tunnel_config_t *c);

/* --- the transport state --------------------------------------------------------------------- */

typedef struct {
    p1394_tunnel_config_t cfg;
    p1394_tunnel_io_t io;
    pinnacle_1394_t *l;

    uint32_t at_status_pci;      /* PCI address of the xferStatus quadlet of the AT packet in flight, 0 none */
    int reset_pending;           /* a bus reset was seen; IntEvent busReset is cleared before the next AT packet */
    unsigned rearm;              /* AR descriptors to re-arm (bit 2 c + k), done in pump / at_send */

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
    unsigned inta_level, last_fault;   /* last INTA# level; last fault arg (off reasons b7:4, code b3:0) */
    uint32_t notice_uptime;

    /* self-ID buffer shadow; valid[i]: quadlet i written since the current reset's first packet */
    uint32_t selfid[512];
    uint8_t selfid_valid[512];

    /* statistics */
    unsigned long entries, entry_failures, cycle_errors, events, events_type3_dropped, unknown_writes;
    unsigned last_status;        /* status of the last failed cycle (pin_pci reply status) */
    unsigned long gnt_timeouts;  /* replies with status 7 (retried; counted per reply) */
    unsigned bar0_relocations;   /* BAR0 moved because 41 b7 said it was inside the target window */

    /* link_init: DMA writes still in flight from an earlier session (an AR context of the last run
     * completes its write once GNT# is parked again) are discarded before the AR contexts start */
    int draining;
    unsigned long stale_events;

    /* the GUID the FW3226 publishes (IEEE order: hi = node_vendor_ID << 8 | chip_id_hi), read back
     * from PCI config 70/74. guid_locked: 70/74 already held another value (written since the
     * FW3226's power-up, e.g. by the vendor driver): only a power cycle (fw-power cycle) frees them;
     * the link runs with the held GUID (our ROM is built with it, so its CRC stays right). */
    uint32_t guid_hi, guid_lo;
    int guid_locked;

    /* keep-alive (cfg.keepalive_ms): time of the last I2C access, reads done, last register 41 */
    unsigned long long last_io_ms;
    unsigned long keepalives;
    uint8_t status41;
    int layer_off;               /* 41 b5 (keep-alive expired) or b1 (fault) seen: link_init again */

    /* isochronous receive (ir_start / ir_stop): the records arrive on stream type 1, which is not the
     * transport's business (src/engine/pin_dvrec.h rebuilds the DV / HDV stream from them) */
    int ir_running;
    unsigned ir_channel;
    unsigned long ir_starts;
    uint32_t ir_ctl_read;        /* ContextControl read back after the start (or the failed check) */
    /* cfg.ir_raw: each raw IR write quadlet (data as written: AD[7:0] = the lowest byte), in order;
     * off = offset in the 4 KB raw buffer. Set by the caller after p1394_tunnel_attach. */
    void (*ir_raw_fn)(void *user, uint32_t off, uint32_t data);
    void *ir_raw_user;
    unsigned long ir_raw_quadlets;
} p1394_tunnel_t;

extern const p1394_transport_ops_t p1394_tunnel_ops;

/* Initialises t (config NULL = defaults) and makes it l's transport. Call after p1394_init(). */
void p1394_tunnel_attach(pinnacle_1394_t *l, p1394_tunnel_t *t, const p1394_tunnel_io_t *io,
                         const p1394_tunnel_config_t *cfg);

/* One record of stream type 2 (stream-format.md / phase1-pci.md §2): rtype 2 event (9 bytes:
 * addr u32 LE, byte enables, data u32 LE), 3 event+ (4 bytes: data, at the previous address + 4).
 * Record type 1 (entry replies) is the io's business and ignored here; type 4 (notices) is counted
 * (notices, inta_level, last_fault). */
void p1394_tunnel_record(pinnacle_1394_t *l, unsigned rtype, const uint8_t *payload, unsigned len);
/* The same with pin_fpkt_record_fn's signature (user = the pinnacle_1394_t); other streams ignored. */
void p1394_tunnel_on_fpkt_record(void *user, unsigned stream, unsigned rtype, const uint8_t *payload,
                                 unsigned len);
/* Records of stream type 2 were lost (or streams were just (re)started, events may have been
 * discarded before): type-3 records are dropped until the next type 2, and the
 * AR reassembly waits for the next packet boundary. */
void p1394_tunnel_stream_loss(pinnacle_1394_t *l);
/* One DMA write quadlet of the FW3226 (what an event record carries). */
void p1394_tunnel_dma_write(p1394_tunnel_t *t, uint32_t addr, unsigned be, uint32_t data);

/* Keep-alive: reads image register 41 if no I2C access happened for cfg.keepalive_ms (p1394_pump
 * does this by itself, also while it waits). A caller that idles without pumping calls this at
 * least every ~1 s. 1 = a read was done, 0 = not needed, -1 = the read failed or the layer is off
 * (t->layer_off; 41 in t->status41). */
int p1394_tunnel_keepalive(pinnacle_1394_t *l);

/* The device's GUID (pinnacle_read_guid: the vendor config op 80 03, or our firmware's INFO) in
 * IEEE 1394 order. The 8 stored bytes are the EUI-64 least significant byte first (fb 82 ad 03 12 8d
 * 30 00 on the 500: OUI 00308d, Pinnacle); dev->guid_hi / _lo hold them as read (fb82ad03 128d3000),
 * which is what the vendor's ROM image and the vendor transport use. The FW3226 gets hi = 00308d12,
 * lo = 03ad82fb. (The vendor driver writes 70 = bswap(guid_hi), 74 = bswap(guid_lo), i.e. the IEEE
 * halves swapped: a remote node reads 03ad82fb 00308d12 from a vendor-driven box.) No GUID: the
 * vendor transport's fallback. */
void p1394_tunnel_guid_ieee(const pinnacle_device_t *dev, uint32_t *hi, uint32_t *lo);

/* The IR parser's status (dv registers 99, 9a; either pointer may be NULL). 0 or -1. Revision 3:
 * a desync (99 b0) needs p1394_ir_stop() + p1394_ir_start() again; revision 4 resyncs by itself
 * (99 b0 only while it hunts; a desync that lasts is the host's cue for a restart). */
int p1394_tunnel_ir_status(pinnacle_1394_t *l, uint8_t *status, uint8_t *packets);

/* As p1394_tunnel_ir_status, plus register 9b (revision 4: desync / resync events, u8; reads 0 on
 * revision 3). Any pointer may be NULL. 0 or -1. */
int p1394_tunnel_ir_status3(pinnacle_1394_t *l, uint8_t *status, uint8_t *packets, uint8_t *resyncs);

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

/* Tunnel registers on that slave: pciprobe's (fpga/pciprobe/README.md); the dv image draft
 * (fpga/dv/dv_core.v) keeps them and adds a queue port at 0xa0. */
#define P1394_I2C_R_ENTRY 0x24    /* 12 entry bytes, then 0x30 */
#define P1394_I2C_R_GO    0x30    /* W: start (dv: ignored); R: entries started (dv: handed to the core), 8 bit */
#define P1394_I2C_R_DONE  0x31    /* R: entries completed (8 bit) */
#define P1394_I2C_R_REPLY 0x33    /* 8 bytes: the last reply */
#define P1394_I2C_R_PORT  0xa0    /* dv: queue port, whole 12-byte entries, no go */

typedef struct {
    p1394_tunnel_i2c_t bus;
    uint8_t tag;
    uint8_t reg_entry, reg_go, reg_reply;   /* the registers above, changeable (done = go + 1) */
    uint8_t reg_port;
    int split_go;            /* 1: write the 12 entry bytes, then go separately (dv: same single entry) */
    int use_port;            /* 1: write the entry to reg_port (dv queue port) instead of entry + go */
    unsigned long entries;
} p1394_tunnel_i2c_io_t;

/* Fills io with the I2C entry protocol over bus (s keeps its state; no event path: io->poll is
 * NULL, set it when the image has one). */
void p1394_tunnel_io_i2c(p1394_tunnel_io_t *io, p1394_tunnel_i2c_io_t *s, const p1394_tunnel_i2c_t *bus);

/* The I2C access over the core's image register functions (pinnacle_fpkt_read / _write: the vendor
 * firmware's config ops today). For our own FX2 firmware replace only this binding (EP1 commands
 * forwarded to the same I2C slave; docs/handoff/fx2-own-firmware.md). */
void p1394_tunnel_i2c_fpkt(p1394_tunnel_i2c_t *bus, pinnacle_fpkt_t *f);

/* The 12-byte entry and 8-byte reply encodings (phase1-pci.md §2; the same as pin_pci.c's, here
 * so the core needs nothing from the engine library). */
void p1394_tunnel_entry_encode(const pin_pci_entry_t *e, uint8_t out[12]);
void p1394_tunnel_reply_decode(const uint8_t in[8], pin_pci_reply_t *r);

#ifdef __cplusplus
}
#endif

#endif /* P1394_TRANSPORT_TUNNEL_H */
