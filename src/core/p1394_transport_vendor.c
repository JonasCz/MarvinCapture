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
 * The vendor transport of the host 1394 stack (p1394_transport.h): the vendor FPGA image, whose
 * OHCI registers and DMA RAM are reached through messages on EP 0x02 and whose DMA writes come
 * back on EP 0x84 (docs/protocol.md, docs/startup.md). Moved here unchanged from pinnacle_1394.c
 * when the stack got its transport interface (2026-12-18): the same messages in the same order.
 */

#include "p1394_transport.h"
#include "pin_log.h"

#include <stdio.h>
#include <string.h>

static unsigned long long now_ms(void) { return p1394_now_ms(); }
static void sleep_ms(unsigned ms) { p1394_sleep_ms(ms); }

/* EP 0x02 message types (header bits 31:28) */
#define MSG_REG_WRITE 0x2u
#define MSG_REG_READ  0x3u
#define MSG_VENDOR_WRITE 0x4u     /* FPGA USB-side register, see p1394_link_init */
#define MSG_VENDOR_READ  0x5u
#define MSG_EXT_WRITE    0x6u     /* FPGA register bank mirroring OHCI offsets */
#define MSG_RAM_WRITE 0x8u
#define MSG_RAM_DATA  0x9u        /* device -> host: a DMA write into device RAM */
#define MSG_INT_EVENT 0xau
#define MSG_REPLY     (1u << 27)  /* reply wanted; tag in bits 26:20 */
#define OHCI_BASE     0x10000u    /* register address = OHCI_BASE + offset */

/* OHCI registers used here */
#define OHCI_NODE_ID        0x0e8
#define OHCI_SELF_ID_COUNT  0x068
#define OHCI_ATREQ_SET      0x180
#define OHCI_ATREQ_CLEAR    0x184
#define OHCI_ATREQ_CMDPTR   0x18c
#define CTX_RUN    0x8000u
#define CTX_WAKE   0x1000u
#define CTX_ACTIVE 0x0400u

/* Device RAM layout set up by the link init (see docs/startup.md) */
#define RAM_AR_REQ_LO  0x3000u    /* AR request buffer, 8 KiB */
#define RAM_AR_RSP_LO  0x5000u    /* AR response buffer, 8 KiB */
#define RAM_AR_RSP_HI  0x7000u
#define RAM_AT_LO      0x11c0u    /* AT descriptor slots used by the vendor driver */
#define RAM_AT_HI      0x1240u
#define AT_SLOT        0x11c0u    /* the one slot we use */

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t bswap32(uint32_t w)
{
    return (w >> 24) | ((w >> 8) & 0xff00u) | ((w << 8) & 0xff0000u) | (w << 24);
}

/* --- receiving ----------------------------------------------------------
 *
 * Everything the device sends on EP 0x84 is a sequence of messages:
 *   type 9  DMA write into device RAM: AT xferStatus writebacks (0x11c0..),
 *           received packets (AR request buffer 0x3000.., AR response buffer
 *           0x5000..), AR descriptor resCount writebacks (0x110c ...)
 *   type 3  reply to an OHCI register read
 *   type 10 IntEvent report
 * A received packet is the OHCI AR format (p1394_rx_ar_packet). */

int p1394_parse_ep84(pinnacle_1394_t *l, const uint8_t *p, int len)
{
    int o = 0;
    while (o + 4 <= len) {
        uint32_t h = get32(p + o);
        unsigned type = h >> 28;
        if (type == MSG_RAM_DATA) {
            unsigned n = (h >> 16) & 0x7ff;
            uint16_t ram = (uint16_t)(h & 0xffff);
            const uint8_t *d = p + o + 4;
            if (o + 4 + (int)n > len)
                return o;     /* continues in the next transfer */
            if (ram >= RAM_AR_REQ_LO && ram < RAM_AR_RSP_HI)
                p1394_rx_ar_packet(l, ram >= RAM_AR_RSP_LO, d, n);
            else if (ram >= RAM_AT_LO && ram < RAM_AT_HI && n >= 4 && ram == l->at_status_addr)
                l->at_evt = (int)((get32(d) >> 16) & 0x1f);
            o += 4 + (int)n;
        } else if (o + 8 > len) {
            return o;         /* a two-quadlet message, continues in the next transfer */
        } else if (type == MSG_REG_READ) {
            l->reg_addr = h & 0xfffff;
            l->reg_val = get32(p + o + 4);
            l->reg_seq++;
            o += 8;
        } else if (type == MSG_VENDOR_READ) {
            l->vreg_val = get32(p + o + 4);
            l->vreg_seq++;
            o += 8;
        } else if (type == MSG_INT_EVENT) {
#if 0       /* was PINNACLE_DEBUG_1394=2: log every OHCI interrupt event (per-transfer rate) */
            pin_logf(PIN_LOG_DEBUG, "p1394: IntEvent 0x%08x\n", get32(p + o + 4));
#endif
            o += 8;
        } else {
            /* Every device-to-host message without a length field (types 3, 5, 10) is two
             * quadlets; skip an unknown one as such, so the messages after it still count. */
            pin_logf(PIN_LOG_DEBUG, "p1394: unparsed EP 0x84 message type %x\n", type);
            o += 8;
        }
    }
    return o < len ? o : len;
}

static int vendor_pump(pinnacle_1394_t *l, unsigned timeout_ms)
{
    uint8_t buf[2048];
    int n = 0;
    int rc = libusb_bulk_transfer(l->dev->handle, PINNACLE_EP_CMD_IN, buf, sizeof(buf), &n,
                                  timeout_ms);
    if (rc == LIBUSB_ERROR_TIMEOUT && n > 0)
        rc = 0;       /* what arrived before the timeout still counts */
    if (rc == LIBUSB_ERROR_TIMEOUT)
        return 0;
    if (rc != 0) {
        l->last_usb_rc = rc;
        return -1;
    }
#if 0   /* was PINNACLE_DEBUG_1394=2: hex dump of every EP 0x84 read (per-transfer
         * rate, so not part of --debug); switch to #if 1 to bring it back */
    {
        /* One line, not a sequence of formats: same reasoning as ep84_cb in
         * pinnacle_stream.c -- interleaved partial writes are unparseable. */
        char line[2 + 2 * sizeof(buf) + 16];
        int off = snprintf(line, sizeof(line), "p1394: ep84 ");
        for (int i = 0; i < n && off + 3 < (int)sizeof(line); i++)
            off += snprintf(line + off, sizeof(line) - off, "%02x", buf[i]);
        snprintf(line + off, sizeof(line) - off, "\n");
        pin_logf(PIN_LOG_DEBUG, "%s", line);
    }
#endif
    p1394_parse_ep84(l, buf, n);
    return n;
}

/* --- sending ------------------------------------------------------------ */

int p1394_send(pinnacle_1394_t *l, const uint8_t *msg, int len)
{
    if (l->send_hook)
        return l->send_hook(l->send_hook_user, msg, len) == 0 ? 0 : -1;
    int n = 0;
    int rc = libusb_bulk_transfer(l->dev->handle, PINNACLE_EP_CMD_OUT, (uint8_t *)msg, len, &n, 2000);
    if (rc != 0 || n != len) {
        l->last_usb_rc = rc ? rc : LIBUSB_ERROR_IO;
        pin_logf(PIN_LOG_ERROR, "p1394: EP 0x02 write failed: %s (%d/%d)\n", libusb_error_name(rc), n, len);
        return -1;
    }
    return 0;
}

int p1394_send_it(pinnacle_1394_t *l, const uint8_t *buf, int len, unsigned timeout_ms)
{
    int n = 0;
    int rc = libusb_bulk_transfer(l->dev->handle, PINNACLE_EP_IT_OUT, (uint8_t *)buf, len, &n,
                                  timeout_ms);
    if (rc != 0) {
        l->last_usb_rc = rc;
        return -1;
    }
    return n;
}

static int put_reg_write(uint8_t *p, uint16_t off, uint32_t val)
{
    put32(p, (MSG_REG_WRITE << 28) | (OHCI_BASE + off));
    put32(p + 4, val);
    return 8;
}

static int vendor_reg_write(pinnacle_1394_t *l, uint16_t off, uint32_t val)
{
    uint8_t pkt[8];
    put_reg_write(pkt, off, val);
    return p1394_send(l, pkt, 8);
}

/* The reply (type 3) comes back on EP 0x84 and p1394_parse_ep84() stores it. */
static int vendor_reg_read_send(pinnacle_1394_t *l, uint16_t off)
{
    uint8_t pkt[8] = { 0 };
    put32(pkt, (MSG_REG_READ << 28) | MSG_REPLY | (1u << 20) | (OHCI_BASE + off));
    return p1394_send(l, pkt, 8);
}

/* One AT packet, started cold from a single RAM slot:
 *   ATreq.ContextControlClear = run   (the context is idle; lets us rewrite CommandPtr)
 *   type-8 write of the descriptor block into RAM at AT_SLOT
 *   ATreq.CommandPtr = AT_SLOT | Z
 *   ATreq.ContextControlSet = run|wake
 * then the xferStatus writeback arrives on EP 0x84. The vendor driver chains
 * blocks through three slots instead; since we wait for each status anyway
 * chaining buys nothing.
 *
 * Blocks (Z = number of 16-byte descriptors):
 *   no payload: OUTPUT_LAST-Immediate (key 2, i=0, b=3) carrying the 12- or
 *               16-byte header, Z = 2, xferStatus at base+0x0c
 *   payload:    OUTPUT_MORE-Immediate (16-byte header) + OUTPUT_LAST pointing
 *               at the payload at base+0x30, Z = 3, xferStatus at base+0x2c */
/* Builds the EP 0x02 messages that send one AT packet (see above) into pkt (256 bytes).
 * Returns their length, or -1 if the payload is too long; *status gets the RAM address of
 * the packet's xferStatus writeback. */
static int build_at_packet(uint8_t *pkt, const uint32_t hdr[4], unsigned hdr_len,
                           const uint8_t *payload, unsigned plen, uint16_t *status)
{
    int o = 0;
    uint32_t desc[12];
    unsigned nq;

    if (plen > 128)
        return -1;
    if (!payload) {
        desc[0] = 0x120c0000u | hdr_len; desc[1] = 0; desc[2] = 0; desc[3] = 0;
        memcpy(&desc[4], hdr, 16);
        nq = 8;
        *status = AT_SLOT + 0x0c;
    } else {
        desc[0] = 0x02000000u | 16; desc[1] = 0; desc[2] = 0; desc[3] = 0;
        memcpy(&desc[4], hdr, 16);
        desc[8] = 0x100c0000u | plen; desc[9] = AT_SLOT + 0x30u; desc[10] = 0; desc[11] = 0;
        nq = 12;
        *status = AT_SLOT + 0x2c;
    }

    o += put_reg_write(pkt + o, OHCI_ATREQ_CLEAR, CTX_RUN);
    unsigned padded = payload ? ((plen + 3) & ~3u) : 0;
    put32(pkt + o, (MSG_RAM_WRITE << 28) | ((nq * 4 + padded) << 16) | AT_SLOT); o += 4;
    for (unsigned i = 0; i < nq; i++) { put32(pkt + o, desc[i]); o += 4; }
    if (payload) {
        memset(pkt + o, 0, padded);
        memcpy(pkt + o, payload, plen);
        o += (int)padded;
    }
    o += put_reg_write(pkt + o, OHCI_ATREQ_CMDPTR, AT_SLOT | (payload ? 3u : 2u));
    o += put_reg_write(pkt + o, OHCI_ATREQ_SET, CTX_RUN | CTX_WAKE);
    return o;
}

static int vendor_at_send(pinnacle_1394_t *l, const uint32_t hdr[4], unsigned hdr_len,
                          const uint8_t *payload, unsigned plen)
{
    uint8_t pkt[256];
    uint16_t status;
    int o = build_at_packet(pkt, hdr, hdr_len, payload, plen, &status);
    if (o < 0)
        return -1;
    l->at_status_addr = status;
    return p1394_send(l, pkt, o);
}

/* --- link bring-up --------------------------------------------------------
 *
 * What MarvinBus64.sys does between selecting alt setting 1 and the first
 * 1394 transaction, as named steps. Each group is sent in one USB transfer,
 * as the vendor driver batches it, with the gaps observed in
 * a usbmon capture of the vendor driver's cold boot. Where each value comes
 * from (function addresses, registry defaults) is in docs/startup.md. */

/* FPGA USB-side register 0 (message type 4, index 0). MarvinBus64 keeps a
 * shadow copy and always sends the whole word:
 *   bits 25:16  ChangeModeTimeout (registry, default 180, range 20..1000).
 *               The other hardware back-end writes the same value to its
 *               register named "Async rx idle time".
 *   bit 9       adaptive buffer levels enabled (registry DisableLevels; the
 *               default disables them, so 0)
 *   bit 8       isochronous data to USB off: cleared when a listen starts,
 *               set when it stops */
#define USBCFG_IDLE_TIME(t)   ((uint32_t)(t) << 16)
#define USBCFG_ISOCH_OFF      0x100u
#define USBCFG_DEFAULT        USBCFG_IDLE_TIME(180)

/* OHCI */
#define OHCI_ATRETRIES       0x008
#define OHCI_CONFIG_ROM_HDR  0x018
#define OHCI_BUS_ID          0x01c
#define OHCI_BUS_OPTIONS     0x020
#define OHCI_GUID_HI         0x024
#define OHCI_GUID_LO         0x028
#define OHCI_CONFIG_ROM_MAP  0x034
#define OHCI_VENDOR_ID       0x040
#define OHCI_HC_SET          0x050
#define OHCI_HC_CLEAR        0x054
#define OHCI_SELF_ID_BUFFER  0x064
#define OHCI_INT_EVENT_CLEAR 0x084
#define OHCI_INT_MASK_CLEAR  0x08c
#define OHCI_LINK_SET        0x0e0
#define OHCI_LINK_CLEAR      0x0e4
#define OHCI_PHY_CONTROL     0x0ec
#define OHCI_ASYNC_FILTER_HI_SET   0x100
#define OHCI_ASYNC_FILTER_HI_CLEAR 0x104
#define OHCI_ASYNC_FILTER_LO_CLEAR 0x10c
#define OHCI_ATRSP_CLEAR     0x1a4
#define OHCI_ARREQ_SET       0x1c0
#define OHCI_ARREQ_CMDPTR    0x1cc
#define OHCI_ARRSP_SET       0x1e0
#define OHCI_ARRSP_CMDPTR    0x1ec
#define OHCI_IR0_SET         0x400
#define OHCI_IR0_CLEAR       0x404
#define OHCI_IR0_CMDPTR      0x40c
#define OHCI_IR0_MATCH       0x410

#define HC_SOFT_RESET      0x00010000u
#define HC_LINK_ENABLE     0x00020000u
#define HC_LPS             0x00080000u
#define HC_NO_BYTE_SWAP    0x40000000u
#define LINK_RCV_PHY_PKT   0x00000200u
#define LINK_RCV_SELF_ID   0x00000400u
#define LINK_CYCLE_TIMER   0x00100000u
#define LINK_CYCLE_MASTER  0x00200000u
#define INT_BUS_RESET      0x00020000u
#define IR_BUFFER_FILL     0x80000000u
#define IR_ISOCH_HEADER    0x40000000u
#define IR_CYCLE_MATCH     0x20000000u
#define IR_MULTI_CHAN      0x10000000u
#define IR_DUAL_BUFFER     0x08000000u

#define ROM_WORDS P1394_ROM_WORDS

/* GUID of the development unit, used only if it could not be read */
#define FALLBACK_GUID_HI 0xfb82ad03u
#define FALLBACK_GUID_LO 0x128d3000u
#define CONFIG_ROM_RAM 0x1000u

/* A batch of messages sent as one USB transfer. */
struct batch { uint8_t b[512]; int n; };

static void b_reg(struct batch *m, uint16_t off, uint32_t val)
{
    m->n += put_reg_write(m->b + m->n, off, val);
}

static void b_msg(struct batch *m, uint32_t hdr, uint32_t val)
{
    put32(m->b + m->n, hdr); put32(m->b + m->n + 4, val); m->n += 8;
}

/* type-8 block write into device RAM; words are sent as LE u32 */
static void b_ram(struct batch *m, uint16_t addr, const uint32_t *w, unsigned nw)
{
    put32(m->b + m->n, (MSG_RAM_WRITE << 28) | ((nw * 4) << 16) | addr); m->n += 4;
    for (unsigned i = 0; i < nw; i++) { put32(m->b + m->n, w[i]); m->n += 4; }
}

static int b_send(pinnacle_1394_t *l, struct batch *m, unsigned delay_before_ms)
{
    if (delay_before_ms)
        sleep_ms(delay_before_ms);
    int rc = p1394_send(l, m->b, m->n);
    m->n = 0;
    /* process whatever the device reports straight away, so its EP 0x84
     * buffer never fills while we are still sending */
    while (p1394_pump(l, 5) > 0)
        ;
    return rc;
}

static int vendor_write(pinnacle_1394_t *l, unsigned idx, uint32_t val, unsigned delay)
{
    struct batch m = { .n = 0 };
    b_msg(&m, (MSG_VENDOR_WRITE << 28) | idx, val);
    return b_send(l, &m, delay);
}

/* Type 5, index 0: a status read. MarvinBus64 reads it once before init
 * (FUN_0002cd00 and its resume twin only proceed if the low byte is below
 * 0x7a) and then 20 times in a row after writing the config ROM, ignoring
 * the answers (op-table entry 2, FUN_0002b5a0). Meaning unknown. */
static int vendor_read(pinnacle_1394_t *l, unsigned idx, uint32_t *val)
{
    uint8_t pkt[8] = { 0 };
    put32(pkt, (MSG_VENDOR_READ << 28) | MSG_REPLY | (1u << 20) | idx);
    int seq0 = l->vreg_seq;
    if (p1394_send(l, pkt, 8) != 0)
        return -1;
    unsigned long long deadline = now_ms() + 500;
    while (now_ms() < deadline) {
        if (p1394_pump(l, 20) < 0)
            return -1;
        if (l->vreg_seq != seq0) {
            *val = l->vreg_val;
            return 0;
        }
    }
    return -1;
}

/* Type 6: the FPGA's extension register bank. It uses OHCI-style offsets
 * but is a separate register file (MarvinBus64 FUN_0002bd80). */
static void b_ext(struct batch *m, uint16_t off, uint32_t val)
{
    b_msg(m, (MSG_EXT_WRITE << 28) | OHCI_BASE | off, val);
}


/* An AR context: two INPUT_MORE descriptors (s=1, b=3) that both fill the
 * same 8 KiB buffer and branch to each other, so the device DMAs received
 * packets into it forever; each packet is also reported on EP 0x84. */
static int ar_start(pinnacle_1394_t *l, uint16_t desc, uint32_t buf, uint16_t cmdptr_reg,
                    uint16_t set_reg)
{
    struct batch m = { .n = 0 };
    uint32_t d0[4] = { 0x280c2000u, buf, (uint32_t)(desc + 0x10) | 1u, 0x00200000u };
    uint32_t d1[4] = { 0x280c2000u, buf, (uint32_t)desc | 1u, 0x00200000u };
    b_ram(&m, desc, d0, 4);
    if (b_send(l, &m, 16) != 0) return -1;
    b_ram(&m, (uint16_t)(desc + 0x10), d1, 4);
    if (b_send(l, &m, 14) != 0) return -1;
    b_reg(&m, cmdptr_reg, (uint32_t)desc | 1u);
    if (b_send(l, &m, 16) != 0) return -1;
    b_reg(&m, set_reg, CTX_RUN | CTX_WAKE);
    if (b_send(l, &m, 14) != 0) return -1;
    /* bit 31 of AsynchronousRequestFilterHi: accept requests from every
     * node (asynReqResourceAll) */
    b_reg(&m, OHCI_ASYNC_FILTER_HI_SET, 0x80000000u);
    return b_send(l, &m, 16);
}

static int vendor_link_init(pinnacle_1394_t *l)
{
    struct batch m = { .n = 0 };
    uint32_t v;
    uint8_t phy;

    /* FPGA USB side. MarvinBus64 first writes register 0 with its default
     * and then with 0 (its shadow being initialised); leaving both out made
     * no difference, and register 0 gets its value further down. */
    l->step = "reading the device status";
    if (vendor_read(l, 0, &v) == 0)
        pin_logf(PIN_LOG_DEBUG, "p1394: vendor status 0x%08x\n", v);
    /* index 1 is computed from the registry value LengthOfIsochBuffer
     * (default 0x5000): high byte (0x5000 / 0x1d4a) * 2 + 0xfa, low byte
     * 0x5000 / 0x4096. What the fields do is unknown; leaving it out made no
     * difference to HDV capture, kept for parity. */
    if (vendor_write(l, 1, 0xfe01, 1) != 0) return -1;

    l->step = "setting up the FPGA extension registers";
    /* Extension bank: literal constants in FUN_0002cd00, meaning unknown.
     * Required: without them the link init fails. */
    b_ext(&m, 0x040, 0);           if (b_send(l, &m, 14) != 0) return -1;
    b_ext(&m, 0x010, 0x00010000);  if (b_send(l, &m, 16) != 0) return -1;
    b_ext(&m, 0x004, 6);           if (b_send(l, &m, 16) != 0) return -1;
    b_ext(&m, 0x00c, 0x2008);      if (b_send(l, &m, 16) != 0) return -1;

    l->step = "resetting the OHCI link controller";
    /* OHCI soft reset, then link power status on */
    b_reg(&m, OHCI_HC_SET, HC_SOFT_RESET);  if (b_send(l, &m, 16) != 0) return -1;
    b_ext(&m, 0x040, 0);                    if (b_send(l, &m, 46) != 0) return -1;
    b_reg(&m, OHCI_HC_SET, HC_LPS);         if (b_send(l, &m, 16) != 0) return -1;

    l->step = "programming the link controller";
    /* the 13-entry init table of FUN_0002cd00 */
    b_reg(&m, OHCI_LINK_CLEAR, 0xffffffffu);
    b_reg(&m, OHCI_ASYNC_FILTER_HI_CLEAR, 0xffffffffu);
    b_reg(&m, OHCI_ASYNC_FILTER_LO_CLEAR, 0xffffffffu);
    b_reg(&m, OHCI_LINK_SET, LINK_CYCLE_TIMER);
    b_reg(&m, OHCI_LINK_SET, LINK_CYCLE_MASTER);
    b_reg(&m, OHCI_INT_MASK_CLEAR, 0xffffffffu);
    b_reg(&m, OHCI_INT_EVENT_CLEAR, 0xffffffffu);
    b_reg(&m, OHCI_SELF_ID_BUFFER, 0x2000);      /* self-ID packets go to RAM 0x2000 */
    b_reg(&m, OHCI_LINK_SET, LINK_RCV_SELF_ID | LINK_RCV_PHY_PKT);
    b_reg(&m, OHCI_HC_CLEAR, HC_NO_BYTE_SWAP);   /* payloads in wire byte order */
    /* FPGA registers beyond the OHCI map, meaning unknown. 0x7000 is where
     * the isochronous receive buffer starts (IR0 below uses
     * 0x807000..0x80ffff). Required: without them isochronous data starts
     * and the command channel stalls within a second. */
    b_reg(&m, 0x800, 0x00007000);
    b_reg(&m, 0x808, 0x00107000);
    b_reg(&m, 0x840, 0x10000020);
    if (b_send(l, &m, 16) != 0) return -1;
    p1394_reg_read(l, OHCI_LINK_SET, &v);

    /* maxATReqRetries = maxATRespRetries = maxPhysRespRetries = 15,
     * cycleLimit 0x200 */
    b_reg(&m, OHCI_ATRETRIES, 0x40000fffu);
    if (b_send(l, &m, 14) != 0) return -1;
    p1394_reg_read(l, OHCI_ATRETRIES, &v);

    l->step = "configuring the FireWire PHY";
    /* PHY register 4: set Contender (bit 6). Link-active (bit 7) reads back
     * already set (0x80 -> 0xc0 in every trace). */
    sleep_ms(4);
    if (p1394_phy_read(l, 4, &phy) != 0)
        phy = 0x80;
    if (p1394_phy_write(l, 4, (uint8_t)(phy | 0x40), 4) != 0) return -1;
    /* Port-status page: reg 7 = page 0 | port n, then reg 8 = 0x01
     * (Disabled). FUN_0002cc80 disables PHY ports 1 and 2; only port 0 is
     * wired to the socket (on the 500-USB -- other Marvin models may wire
     * more). */
    if (p1394_phy_write(l, 7, 0x01, 12) != 0) return -1;
    if (p1394_phy_write(l, 8, 0x01, 14) != 0) return -1;
    if (p1394_phy_write(l, 7, 0x02, 16) != 0) return -1;
    if (p1394_phy_write(l, 8, 0x01, 16) != 0) return -1;

    if (vendor_write(l, 0, USBCFG_DEFAULT, 16) != 0) return -1;

    l->step = "starting the async receive contexts";
    /* receive contexts: AR request -> RAM 0x3000, AR response -> 0x5000 */
    if (ar_start(l, 0x1100, RAM_AR_REQ_LO, OHCI_ARREQ_CMDPTR, OHCI_ARREQ_SET) != 0) return -1;
    if (ar_start(l, 0x1140, RAM_AR_RSP_LO, OHCI_ARRSP_CMDPTR, OHCI_ARRSP_SET) != 0) return -1;

    l->step = "writing the configuration ROM";
    /* Our configuration ROM, built around the GUID read from the device.
     * MarvinBus64 (FUN_0002c770) first mirrors the GUID, byte-swapped, into
     * the extension bank. */
    uint32_t guid_hi = l->dev->have_guid ? l->dev->guid_hi : FALLBACK_GUID_HI;
    uint32_t guid_lo = l->dev->have_guid ? l->dev->guid_lo : FALLBACK_GUID_LO;
    if (!l->dev->have_guid)
        pin_logf(PIN_LOG_WARN, "p1394: device GUID not read; publishing the development unit's\n");
    uint32_t rom[ROM_WORDS], be[ROM_WORDS];
    p1394_config_rom_build(rom, guid_hi, guid_lo, l->rom_avc_unit);
    {
        char line[32 + 9 * ROM_WORDS];
        int off = snprintf(line, sizeof(line), "p1394: config ROM");
        for (unsigned i = 0; i < ROM_WORDS; i++)
            off += snprintf(line + off, sizeof(line) - off, " %08x", rom[i]);
        snprintf(line + off, sizeof(line) - off, "\n");
        pin_logf(PIN_LOG_DEBUG, "%s", line);
    }
    b_ext(&m, 0x074, bswap32(guid_lo));
    if (b_send(l, &m, 13) != 0) return -1;
    b_ext(&m, 0x070, bswap32(guid_hi));
    if (b_send(l, &m, 18) != 0) return -1;
    for (unsigned i = 0; i < ROM_WORDS; i++)          /* stored big-endian */
        be[i] = bswap32(rom[i]);
    b_ram(&m, CONFIG_ROM_RAM, be, ROM_WORDS);
    if (b_send(l, &m, 13) != 0) return -1;
    b_reg(&m, OHCI_CONFIG_ROM_HDR, rom[0]);
    b_reg(&m, OHCI_BUS_ID, rom[1]);
    b_reg(&m, OHCI_BUS_OPTIONS, rom[2]);
    b_reg(&m, OHCI_GUID_HI, guid_hi);
    b_reg(&m, OHCI_GUID_LO, guid_lo);
    b_reg(&m, OHCI_VENDOR_ID, guid_hi >> 8);
    b_reg(&m, OHCI_CONFIG_ROM_MAP, CONFIG_ROM_RAM);
    b_reg(&m, OHCI_HC_SET, HC_LINK_ENABLE | HC_LPS);
    if (b_send(l, &m, 15) != 0) return -1;

    /* MarvinBus64 now reads the status register 20 times and ignores the
     * answers (op-table entry 2, FUN_0002b5a0), a ~40 ms settle delay.
     * Leaving it out made no difference. */

    l->step = "resetting the FireWire bus";
    /* PHY register 1: initiate bus reset (IBR, bit 6), gap count 63 */
    sleep_ms(4);
    if (p1394_phy_read(l, 1, &phy) != 0)
        phy = 0x3f;
    if (p1394_phy_write(l, 1, (uint8_t)(phy | 0x7f), 4) != 0) return -1;

    /* a bus reset stops the transmit contexts; make that explicit */
    b_reg(&m, OHCI_ATREQ_CLEAR, CTX_RUN);
    b_reg(&m, OHCI_ATRSP_CLEAR, CTX_RUN);
    if (b_send(l, &m, 2) != 0) return -1;
    sleep_ms(12);
    l->step = "waiting for the FireWire bus to come up (no valid node ID)";
    if (p1394_read_topology(l) != 0)
        return -1;
    b_reg(&m, OHCI_INT_EVENT_CLEAR, INT_BUS_RESET);
    return b_send(l, &m, 13);
}

/* Isochronous receive on IR context 0: a closed ring of two INPUT_MORE
 * descriptors that both fill the same 36 KiB buffer at 0x807000..0x80ffff,
 * in buffer-fill mode with the isochronous headers kept. The descriptors
 * live at RAM 0x1180/0x1190 but are addressed as 0x80118x: bit 23 is set on
 * every address of the isochronous path, apparently selecting the memory
 * that is forwarded to EP 0x88. */
static int vendor_ir_start(pinnacle_1394_t *l, unsigned channel)
{
    struct batch m = { .n = 0 };
    l->step = "starting isochronous receive";
    if (vendor_write(l, 0, USBCFG_DEFAULT, 0) != 0)    /* isochronous-to-USB on */
        return -1;
    b_reg(&m, OHCI_IR0_MATCH, 0x20000000u);            /* tag1 = CIP */
    b_reg(&m, OHCI_IR0_SET, IR_BUFFER_FILL | IR_ISOCH_HEADER);
    b_reg(&m, OHCI_IR0_CLEAR, IR_CYCLE_MATCH | IR_MULTI_CHAN | IR_DUAL_BUFFER);
    if (b_send(l, &m, 2) != 0) return -1;
    b_reg(&m, OHCI_IR0_MATCH, 0x20000000u | (channel & 0x3f));
    if (b_send(l, &m, 2) != 0) return -1;
    uint32_t d0[4] = { 0x280c9000u, 0x00807000u, 0x00801191u, 0x9000u };
    uint32_t d1[4] = { 0x280c9000u, 0x00807000u, 0x00801181u, 0x9000u };
    b_ram(&m, 0x1180, d0, 4);
    if (b_send(l, &m, 0) != 0) return -1;
    b_ram(&m, 0x1190, d1, 4);
    if (b_send(l, &m, 2) != 0) return -1;
    b_reg(&m, OHCI_IR0_CMDPTR, 0x00801181u);
    if (b_send(l, &m, 0) != 0) return -1;
    b_reg(&m, OHCI_IR0_SET, CTX_RUN | CTX_WAKE);
    return b_send(l, &m, 1);
}

/* Only sends the stop messages; the caller must keep EP 0x88 drained. */
static int vendor_ir_stop(pinnacle_1394_t *l)
{
    struct batch m = { .n = 0 };
    b_msg(&m, (MSG_VENDOR_WRITE << 28) | 0, USBCFG_DEFAULT | USBCFG_ISOCH_OFF);
    b_reg(&m, OHCI_IR0_CLEAR, CTX_RUN);
    return b_send(l, &m, 0);
}

/* Warm-start check for a design that may already be running (pinnacle_probe_fpga).
 * Only the OHCI design answers a type-5 vendor read (index 0, the status read of
 * p1394_link_init); the Capture design does not (checked: no reply in 500 ms). The
 * caller has selected alt 1, the setting that has EP 0x02. Before asking, whatever a
 * previous session left unread on EP 0x84 / EP 0x88 is thrown away: a backlog on
 * either stalls the command channel (see the dv_drain comment in pinnacle_stream.c). */
int p1394_vendor_alive(pinnacle_device_t *dev, uint32_t *status)
{
    pinnacle_1394_t l;
    static uint8_t junk[32768];   /* only ever written; one probe at a time per process */
    uint32_t v = 0;

    for (int i = 0; i < 64; i++) {
        int n = 0;
        if (libusb_bulk_transfer(dev->handle, PINNACLE_EP_DV_IN, junk, sizeof(junk), &n, 10) != 0 ||
            n == 0)
            break;
    }
    p1394_init(&l, dev);
    for (int i = 0; i < 16; i++) {
        if (vendor_pump(&l, 10) <= 0)
            break;
    }
    if (vendor_read(&l, 0, &v) != 0)
        return 0;
    if (status)
        *status = v;
    return 1;
}

const p1394_transport_ops_t p1394_vendor_ops = {
    .name = "vendor",
    .reg_write = vendor_reg_write,
    .reg_read_send = vendor_reg_read_send,
    .pump = vendor_pump,
    .at_send = vendor_at_send,
    .link_init = vendor_link_init,
    .phy_read = NULL,       /* the generic PhyControl access: the same messages as before */
    .phy_write = NULL,
    .ir_start = vendor_ir_start,
    .ir_stop = vendor_ir_stop,
    .self_ids = NULL,
};
