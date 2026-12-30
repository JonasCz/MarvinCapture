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

#include "marvin_hw_1394.h"
#include "p1394_transport.h"
#include "marvin_log.h"

#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
static unsigned long long now_ms(void) { return GetTickCount64(); }
static void sleep_ms(unsigned ms) { Sleep(ms); }
#else
#include <time.h>
static unsigned long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000u + (unsigned long long)ts.tv_nsec / 1000000u;
}
static void sleep_ms(unsigned ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
#endif

unsigned long long p1394_now_ms(void) { return now_ms(); }
void p1394_sleep_ms(unsigned ms) { sleep_ms(ms); }

/* OHCI registers used here */
#define OHCI_NODE_ID        0x0e8
#define OHCI_SELF_ID_COUNT  0x068
#define OHCI_PHY_CONTROL    0x0ec
#define OHCI_BASE           0x10000u    /* reg_addr of a register reply = OHCI_BASE + offset */

#define TC_WRITE_QUADLET 0x0u
#define TC_WRITE_BLOCK   0x1u
#define TC_WRITE_RESP    0x2u
#define TC_READ_QUADLET  0x4u
#define TC_READ_QUADLET_RESP 0x6u
#define TC_LOCK          0x9u
#define TC_LOCK_RESP     0xbu
#define EXT_COMPARE_SWAP 0x2u

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t get32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

void p1394_init(marvin_hw_1394_t *l, marvin_hw_device_t *dev)
{
    memset(l, 0, sizeof(*l));
    l->dev = dev;
    l->local_node = 0xffc0;
    l->next_tl = 2;
    l->at_evt = -1;
    l->tp = &p1394_none_ops;
    l->bus_generation = -1;
}

/* No transport selected (p1394_init() before p1394_set_transport(), or a zero-filled link): every
 * operation fails. The only transport is the tunnel of our dv image (p1394_transport_tunnel.h);
 * the vendor image's EP 0x02 / EP 0x84 transport was removed with the vendor images. */
static int none_reg_write(marvin_hw_1394_t *l, uint16_t off, uint32_t val)
{
    (void)l; (void)off; (void)val;
    return -1;
}
static int none_reg_read_send(marvin_hw_1394_t *l, uint16_t off)
{
    (void)l; (void)off;
    return -1;
}
static int none_pump(marvin_hw_1394_t *l, unsigned timeout_ms)
{
    (void)l; (void)timeout_ms;
    return -1;
}
static int none_at_send(marvin_hw_1394_t *l, const uint32_t hdr[4], unsigned hdr_len, const uint8_t *payload,
                        unsigned plen)
{
    (void)l; (void)hdr; (void)hdr_len; (void)payload; (void)plen;
    return -1;
}
static int none_link_init(marvin_hw_1394_t *l)
{
    (void)l;
    return -1;
}

const p1394_transport_ops_t p1394_none_ops = {
    "none", none_reg_write, none_reg_read_send, none_pump, none_at_send, none_link_init,
    NULL, NULL, NULL, NULL, NULL,
};

static const p1394_transport_ops_t *TP(const marvin_hw_1394_t *l)
{
    return l->tp ? l->tp : &p1394_none_ops;
}

void p1394_set_transport(marvin_hw_1394_t *l, const p1394_transport_ops_t *ops, void *ctx)
{
    l->tp = ops ? ops : &p1394_none_ops;
    l->tp_ctx = ctx;
}

/* --- receiving ----------------------------------------------------------
 *
 * What the transport hands up: AR packets, register read replies, AT xferStatus event codes and
 * bus resets. A received packet is the OHCI AR format: header quadlets (host order), payload (wire
 * order), then a trailer quadlet whose bits 20:16 are the ack our link sent for it. */

void p1394_rx_ar_packet(marvin_hw_1394_t *l, int response, const uint8_t *d, unsigned n)
{
    if (n < 16)
        return;
    uint32_t q0 = get32(d), q1 = get32(d + 4), q2 = get32(d + 8), q3 = get32(d + 12);
    unsigned tcode = (q0 >> 4) & 0xf, tl = (q0 >> 10) & 0x3f;
    unsigned ack = (get32(d + n - 4) >> 16) & 0x1f;
    uint16_t src = (uint16_t)(q1 >> 16);

    if (response) {
        /* a response to one of our requests, kept under its transaction label */
        l->rsp[tl].tcode = tcode;
        l->rsp[tl].rcode = (q1 >> 12) & 0xf;
        l->rsp[tl].src = src;
        memset(l->rsp[tl].data, 0, sizeof(l->rsp[tl].data));
        if (tcode == TC_READ_QUADLET_RESP)
            memcpy(l->rsp[tl].data, d + 12, 4);
        else if (tcode == TC_LOCK_RESP && n >= 20 && (q3 >> 16) >= 4)
            memcpy(l->rsp[tl].data, d + 16, 4);
        l->rsp[tl].valid = 1;
        return;
    }

    /* a request to us: the only one we expect is an FCP response */
    if ((tcode == TC_WRITE_QUADLET || tcode == TC_WRITE_BLOCK) &&
        (q1 & 0xffff) == 0xffff && q2 == P1394_CSR_FCP_RESPONSE) {
        const uint8_t *pay = tcode == TC_WRITE_QUADLET ? d + 12 : d + 16;
        unsigned len = tcode == TC_WRITE_QUADLET ? 4 : (q3 >> 16);
        if (len > 512 || (tcode == TC_WRITE_BLOCK && 16 + len > n))
            len = 0;
        int slot = l->fcp_seq % P1394_FCP_SLOTS;
        memcpy(l->fcp[slot], pay, len);
        l->fcp_len[slot] = (int)len;
        l->fcp_seq++;
    } else if (tcode != 0xe) {   /* 0xe: PHY packets (self-IDs) */
        /* target side (virtual deck): the handler owns the request and answers it */
        if (l->req_fn && l->req_fn(l->req_user, d, n, ack))
            return;
        marvin_logf(MARVIN_LOG_DEBUG, "p1394: unexpected request tcode=%x from %04x to %04x%08x\n",
                tcode, src, q1 & 0xffff, q2);
    }
    /* our link acked it "pending": the sender now waits for a write response */
    if ((tcode == TC_WRITE_QUADLET || tcode == TC_WRITE_BLOCK) && ack == P1394_EVT_ACK_PENDING) {
        size_t cap = sizeof(l->owed) / sizeof(l->owed[0]);
        if ((size_t)l->n_owed < cap) {
            l->owed[l->n_owed].tl = (uint8_t)tl;
            l->owed[l->n_owed].src = src;
            l->owed[l->n_owed].t_ms = now_ms();
            l->n_owed++;
        } else {
            /* The sender retries until it times out; nothing else is lost. */
            if (l->owed_dropped++ == 0)
                marvin_logf(MARVIN_LOG_WARN, "p1394: %zu write responses owed; not answering further "
                            "ones (counted in owed_dropped)\n", cap);
        }
    }
}

void p1394_rx_reg_reply(marvin_hw_1394_t *l, uint16_t off, uint32_t val)
{
    l->reg_addr = OHCI_BASE + off;
    l->reg_val = val;
    l->reg_seq++;
}

void p1394_rx_at_status(marvin_hw_1394_t *l, int evt)
{
    l->at_evt = evt;
}

void p1394_rx_bus_reset(marvin_hw_1394_t *l, int gen)
{
    if (gen >= 0 && gen == l->bus_generation)
        return;
    l->bus_generation = gen;
    l->bus_resets++;
    l->reset_ms = now_ms();
    marvin_logf(MARVIN_LOG_DEBUG, "p1394: bus reset (generation %d)\n", gen);
}

int p1394_pump(marvin_hw_1394_t *l, unsigned timeout_ms)
{
    return TP(l)->pump(l, timeout_ms);
}

void p1394_set_request_handler(marvin_hw_1394_t *l, p1394_request_fn fn, void *user)
{
    l->req_fn = fn;
    l->req_user = user;
}

int p1394_reg_write(marvin_hw_1394_t *l, uint16_t off, uint32_t val)
{
    return TP(l)->reg_write(l, off, val);
}

int p1394_reg_read(marvin_hw_1394_t *l, uint16_t off, uint32_t *val)
{
    int seq0 = l->reg_seq;
    if (TP(l)->reg_read_send(l, off) != 0)
        return -1;
    unsigned long long deadline = now_ms() + 500;
    while (now_ms() < deadline) {
        /* a transport that answers at once (tunnel) has the reply before any pump */
        if (l->reg_seq != seq0 && l->reg_addr == OHCI_BASE + off) {
            *val = l->reg_val;
            return 0;
        }
        if (p1394_pump(l, 50) < 0)
            return -1;
        if (l->reg_seq != seq0 && l->reg_addr == OHCI_BASE + off) {
            *val = l->reg_val;
            return 0;
        }
    }
    return -1;
}

int p1394_reg_read_begin(marvin_hw_1394_t *l, uint16_t off)
{
    l->reg_seq_before = l->reg_seq;
    return TP(l)->reg_read_send(l, off);
}

int p1394_reg_read_poll(marvin_hw_1394_t *l, uint16_t off, uint32_t *val)
{
    if (l->reg_seq == l->reg_seq_before || l->reg_addr != OHCI_BASE + off)
        return 0;
    *val = l->reg_val;
    return 1;
}

int p1394_read_topology(marvin_hw_1394_t *l)
{
    uint32_t id = 0, cnt = 0;
    for (int i = 0; i < 50; i++) {
        /* NodeID bit 31 iDValid, bits 5:0 nodeNumber */
        if (p1394_reg_read(l, OHCI_NODE_ID, &id) == 0 && (id & 0x80000000u))
            break;
        sleep_ms(20);
    }
    if (!(id & 0x80000000u) || p1394_reg_read(l, OHCI_SELF_ID_COUNT, &cnt) != 0) {
        marvin_logf(MARVIN_LOG_ERROR, "p1394: no valid node ID (NodeID 0x%08x)\n", id);
        return -1;
    }
    l->local_node = (uint16_t)(0xffc0u | (id & 0x3f));
    /* SelfIDCount bits 10:2 = quadlets in the self-ID buffer: one header
     * quadlet, then a packet + its inverse per node (nodes with more than
     * three ports send extra packets, which would overcount; fine for the
     * one- or two-node buses this device sees). */
    unsigned q = (cnt >> 2) & 0x1ff;
    l->node_count = q > 1 ? (int)((q - 1) / 2) : 0;
    /* A transport that has the self-ID packets themselves (tunnel) counts the nodes exactly. */
    const uint32_t *sq;
    unsigned sn;
    p1394_selfids_t sid;
    if (TP(l)->self_ids && TP(l)->self_ids(l, &sq, &sn) == 0 && sn >= q && q > 1 &&
        p1394_selfid_parse(sq, q, &sid) == 0 && sid.generation == ((cnt >> 16) & 0xff))
        l->node_count = sid.node_count;
    marvin_logf(MARVIN_LOG_DEBUG, "p1394: NodeID 0x%08x SelfIDCount 0x%08x -> node %u of %d\n",
                id, cnt, id & 0x3f, l->node_count);
    return 0;
}

static int evt_is_busy(int evt)
{
    return evt >= 0x14 && evt <= 0x16;     /* ack_busy_X/A/B */
}

/* One AT packet through the transport, sent once; waits for its xferStatus event code (-1 none). */
static int submit_once(marvin_hw_1394_t *l, const uint32_t hdr[4], unsigned hdr_len, const uint8_t *payload,
                       unsigned plen)
{
    if (plen > 128)
        return -1;
    l->at_evt = -1;
    if (TP(l)->at_send(l, hdr, hdr_len, payload, plen) != 0)
        return -1;
    unsigned long long deadline = now_ms() + 500;
    while (l->at_evt < 0 && now_ms() < deadline)
        if (p1394_pump(l, 20) < 0)
            return -1;
    l->at_status_addr = 0;
    return l->at_evt;
}

/* How long a camera waits for our write response: the IEEE 1394 SPLIT_TIMEOUT default. A response is
 * not sent (again) after it (IEEE 1394-2008 8.3.2.2.6). */
#define P1394_SPLIT_TIMEOUT_MS 100u

int p1394_submit(marvin_hw_1394_t *l, const uint32_t hdr[4], unsigned hdr_len,
                 const uint8_t *payload, unsigned plen)
{
    unsigned window = p1394_tcode_is_response((hdr[0] >> 4) & 0xf) ? P1394_SPLIT_TIMEOUT_MS : P1394_BUSY_WINDOW_MS;
    unsigned long long t0 = now_ms();
    for (;;) {
        int evt = submit_once(l, hdr, hdr_len, payload, plen);
        if (!evt_is_busy(evt) || now_ms() - t0 >= window)
            return evt;
        sleep_ms(P1394_BUSY_PAUSE_MS);
    }
}

/* First header quadlet of a request: rotating tlabel 2..63, rt = retry_X (single-phase retry; OHCI 1.1
 * chapter 7: "Software should set rt to retry_X"). The label's response slot is cleared, so only a
 * response that arrives from now on counts. */
static uint32_t req_q0(marvin_hw_1394_t *l, unsigned tcode)
{
    unsigned tl = l->next_tl;
    l->next_tl = l->next_tl >= 63 ? 2 : l->next_tl + 1;
    l->rsp[tl].valid = 0;
    return (tl << 10) | (1u << 8) | (tcode << 4);
}

/* 0 and the response's data in data[4] (wire order) once the response to the request with
 * label tl has arrived from node with rcode complete; -1 on another rcode, a USB error or
 * timeout. */
static int wait_response(marvin_hw_1394_t *l, unsigned tl, uint16_t node, unsigned tcode,
                         unsigned timeout_ms, unsigned resets0, uint8_t data[4])
{
    unsigned long long deadline = now_ms() + timeout_ms;
    for (;;) {
        /* no response comes after a bus reset (the transport reports one; the vendor's never does) */
        if (l->bus_resets != resets0)
            return -1;
        if (l->rsp[tl].valid && l->rsp[tl].src == node && l->rsp[tl].tcode == tcode) {
            if (l->rsp[tl].rcode != 0)
                return -1;
            memcpy(data, l->rsp[tl].data, 4);
            return 0;
        }
        if (now_ms() >= deadline)
            return -1;
        if (p1394_pump(l, 20) < 0)
            return -1;
    }
}

int p1394_read_quadlet(marvin_hw_1394_t *l, uint16_t node, uint32_t off, uint32_t *val)
{
    uint32_t hdr[4] = { req_q0(l, TC_READ_QUADLET), ((uint32_t)node << 16) | 0xffff, off, 0 };
    unsigned tl = (hdr[0] >> 10) & 0x3f;
    uint8_t data[4];
    unsigned resets0 = l->bus_resets;
    int evt = p1394_submit(l, hdr, 12, NULL, 0);
    l->req_done_ms = now_ms();
    if (evt != P1394_EVT_ACK_PENDING && evt != P1394_EVT_ACK_COMPLETE)
        return -1;
    int rc = wait_response(l, tl, node, TC_READ_QUADLET_RESP, 300, resets0, data);
    l->req_done_ms = now_ms();
    if (rc != 0)
        return -1;
    *val = get32be(data);
    return 0;
}

int p1394_compare_swap(marvin_hw_1394_t *l, uint16_t node, uint32_t off,
                       uint32_t arg, uint32_t data, uint32_t *old)
{
    uint8_t pay[8] = {
        (uint8_t)(arg >> 24), (uint8_t)(arg >> 16), (uint8_t)(arg >> 8), (uint8_t)arg,
        (uint8_t)(data >> 24), (uint8_t)(data >> 16), (uint8_t)(data >> 8), (uint8_t)data,
    };
    uint32_t hdr[4] = { req_q0(l, TC_LOCK), ((uint32_t)node << 16) | 0xffff, off,
                        (8u << 16) | EXT_COMPARE_SWAP };
    unsigned tl = (hdr[0] >> 10) & 0x3f;
    uint8_t rd[4];
    unsigned resets0 = l->bus_resets;
    int evt = p1394_submit(l, hdr, 16, pay, 8);
    l->req_done_ms = now_ms();
    if (evt != P1394_EVT_ACK_PENDING && evt != P1394_EVT_ACK_COMPLETE)
        return -1;
    int rc = wait_response(l, tl, node, TC_LOCK_RESP, 300, resets0, rd);
    l->req_done_ms = now_ms();
    if (rc != 0)
        return -1;
    *old = get32be(rd);
    return 0;
}

/* The header of a write response (tcode 2, rt 1, rcode 0 = complete) to label tl from src.
 * Its header is 12 bytes; sending 16 wedges the AT context. */
static void write_resp_header(uint32_t hdr[4], uint8_t tl, uint16_t src)
{
    hdr[0] = ((uint32_t)tl << 10) | (1u << 8) | (TC_WRITE_RESP << 4);
    hdr[1] = (uint32_t)src << 16;
    hdr[2] = 0;
    hdr[3] = 0;
}

#define AVC_INTERIM_WAIT_MS    10000u  /* from an INTERIM to the final response */

static const char *avc_ctype_name(uint8_t b);

#define AVC_SLOW_MS 500u       /* an answer that took this long gets a line of its own */

void p1394_log_times(marvin_hw_1394_t *l)
{
    char avc[MARVIN_FOLD_LINE], fcp[MARVIN_FOLD_LINE];
    double s = (double)(now_ms() - (l->avc_times.n ? l->avc_times.t0_ms : l->owed_times.t0_ms)) / 1000.0;
    int a = marvin_fold_take(&l->avc_times, avc, sizeof(avc)), o = marvin_fold_take(&l->owed_times, fcp, sizeof(fcp));
    if (a || o)
        marvin_logf(MARVIN_LOG_INFO, "p1394: AV/C in the last %.0f s (count, shortest/mean/longest): responses %s; our write "
                    "responses (limit ~%u ms) %s; slowest so far %u and %u ms\n", s, a ? avc : "none",
                    P1394_SPLIT_TIMEOUT_MS, o ? fcp : "none", l->avc_rtt_max_ms, l->owed_max_ms);
}

/* The AV/C round-trip log (hardware round 13, USB read-size A/B): answers to polls and all the write responses go into
 * one line a minute (p1394_log_times()), what a command was answered and what took long gets its own. */
static void avc_rtt_done(marvin_hw_1394_t *l, const uint8_t *resp, unsigned len)
{
    unsigned long long now = now_ms();
    unsigned ms = now > l->avc_t0_ms ? (unsigned)(now - l->avc_t0_ms) : 0;
    l->avc_rtt_n++;
    l->avc_rtt_last_ms = ms;
    if (ms > l->avc_rtt_max_ms)
        l->avc_rtt_max_ms = ms;
    if ((resp[0] != 0x0b && resp[0] != 0x0c) || ms >= AVC_SLOW_MS) {
        char op[8] = "";
        if (len > 3)
            snprintf(op, sizeof(op), " %02x", resp[3]);
        marvin_logf(MARVIN_LOG_INFO, "p1394: AV/C response %s %02x %02x %02x%s in %u ms\n", avc_ctype_name(resp[0]), resp[0],
                    resp[1], resp[2], op, ms);
    } else {
        /* the transport state says itself in its operand; those of the others are times and the like */
        marvin_fold_time(&l->avc_times, now, resp, len > 3 && resp[2] >= 0xc1 && resp[2] <= 0xc4 ? 4 : 3, ms);
    }
    if (marvin_fold_due(&l->avc_times, now) || marvin_fold_due(&l->owed_times, now))
        p1394_log_times(l);
}

/* The write-response latency log (hardware round 13). */
static void owed_done(marvin_hw_1394_t *l, uint8_t tl, uint16_t src, unsigned long long t_ms, int evt)
{
    unsigned long long now = now_ms();
    unsigned ms = now > t_ms ? (unsigned)(now - t_ms) : 0;
    l->owed_answered++;
    l->owed_last_ms = ms;
    if (ms > l->owed_max_ms)
        l->owed_max_ms = ms;
    if (evt == P1394_EVT_ACK_COMPLETE && ms < P1394_SPLIT_TIMEOUT_MS)
        marvin_fold_time(&l->owed_times, now, NULL, 0, ms);
    else
        marvin_logf(MARVIN_LOG_INFO, "p1394: FCP write response tl=%u to %04x: event 0x%02x, %u ms after the write "
                    "arrived (limit ~%u ms)\n", tl, src, evt & 0xff, ms, P1394_SPLIT_TIMEOUT_MS);
}

void p1394_answer_owed(marvin_hw_1394_t *l)
{
    while (l->n_owed > 0) {
        uint8_t tl = l->owed[0].tl;
        uint16_t src = l->owed[0].src;
        unsigned long long t = l->owed[0].t_ms;
        memmove(l->owed, l->owed + 1, sizeof(l->owed[0]) * (size_t)--l->n_owed);
        uint32_t hdr[4];
        write_resp_header(hdr, tl, src);
        int evt = p1394_submit(l, hdr, 12, NULL, 0);
        owed_done(l, tl, src, t, evt);
    }
}

/* Debug log of the raw AV/C traffic: "-> 00 20 c4 65" for a command frame
 * (the first byte is the ctype), "<- ACCEPTED 09 20 c4 65" for a response
 * (ctype name, then the frame). */
static const char *avc_ctype_name(uint8_t b)
{
    switch (b & 0x0f) {
    case 0x00: return "CONTROL";
    case 0x01: return "STATUS";
    case 0x02: return "SPECIFIC_INQUIRY";
    case 0x03: return "NOTIFY";
    case 0x04: return "GENERAL_INQUIRY";
    case 0x08: return "NOT_IMPLEMENTED";
    case 0x09: return "ACCEPTED";
    case 0x0a: return "REJECTED";
    case 0x0b: return "IN_TRANSITION";
    case 0x0c: return "STABLE";   /* IMPLEMENTED / STABLE */
    case 0x0d: return "CHANGED";
    case 0x0f: return "INTERIM";
    }
    return "?";
}

static void avc_log(const char *dir, const char *name, const uint8_t *f, unsigned len)
{
    char line[16 + 24 + 3 * 128 + 2];
    int off = snprintf(line, sizeof(line), "AV/C %s ", dir);
    if (name)
        off += snprintf(line + off, sizeof(line) - (size_t)off, "%s ", name);
    for (unsigned i = 0; i < len && i < 128 && off + 4 < (int)sizeof(line); i++)
        off += snprintf(line + off, sizeof(line) - (size_t)off, i ? " %02x" : "%02x", f[i]);
    marvin_logf(MARVIN_LOG_DEBUG, "%s\n", line);
}

int p1394_avc_response_matches(const uint8_t *cmd, unsigned len, const uint8_t *f,
                               unsigned flen)
{
    if (len < 3 || flen < 3 || f[1] != cmd[1])
        return 0;
    /* TRANSPORT STATE answers with the transport opcode and its mode in place of the
     * command's own opcode and operand */
    if (cmd[2] == 0xd0)
        return f[2] == 0xd0 || (f[2] >= 0xc1 && f[2] <= 0xc4);
    if (f[2] != cmd[2])
        return 0;
    /* The response repeats the command's operands (a status reply fills in the 0xff ones),
     * so a late answer to an earlier command with the same opcode (PLAY forward against
     * PLAY reverse, say) is not taken for this one. */
    if (len >= 4 && cmd[3] != 0xff && (flen < 4 || f[3] != cmd[3]))
        return 0;
    return 1;
}

/* Builds the AT request that writes an AV/C command frame into node's FCP_COMMAND register. */
static void avc_request_header(marvin_hw_1394_t *l, uint16_t node, const uint8_t *cmd, unsigned len,
                               uint32_t hdr[4])
{
    if (len == 4) {
        hdr[0] = req_q0(l, TC_WRITE_QUADLET);
        hdr[1] = ((uint32_t)node << 16) | 0xffff;
        hdr[2] = P1394_CSR_FCP_COMMAND;
        hdr[3] = get32(cmd);   /* data quadlet: bytes in wire order */
    } else {
        hdr[0] = req_q0(l, TC_WRITE_BLOCK);
        hdr[1] = ((uint32_t)node << 16) | 0xffff;
        hdr[2] = P1394_CSR_FCP_COMMAND;
        hdr[3] = len << 16;
    }
}

/* From when on an AV/C command may go out (P1394_RESET_SETTLE_MS, P1394_REQ_SETTLE_MS). */
static unsigned long long avc_settled_ms(const marvin_hw_1394_t *l)
{
    unsigned long long r = l->reset_ms ? l->reset_ms + P1394_RESET_SETTLE_MS : 0;
    unsigned long long q = l->req_done_ms ? l->req_done_ms + P1394_REQ_SETTLE_MS : 0;
    return r > q ? r : q;
}

/* The outcome of a command's delivery, for the log; sets avc_fail. */
static void avc_not_delivered(marvin_hw_1394_t *l, int evt)
{
    l->avc_fail = evt_is_busy(evt) ? P1394_AVC_FAIL_BUSY : P1394_AVC_FAIL_NOT_SENT;
    marvin_logf(MARVIN_LOG_DEBUG, "p1394: FCP command not delivered (event 0x%02x; %u busy answers in %u ms)\n",
                evt & 0xff, l->avc_busy_n, (unsigned)(now_ms() - l->avc_t0_ms));
}

static void avc_delivered_log(const marvin_hw_1394_t *l)
{
    if (l->avc_busy_n)
        marvin_logf(MARVIN_LOG_DEBUG, "p1394: FCP command taken after %u busy answer%s, %u ms\n", l->avc_busy_n,
                    l->avc_busy_n == 1 ? "" : "s", (unsigned)(now_ms() - l->avc_t0_ms));
}

int p1394_avc(marvin_hw_1394_t *l, uint16_t node, const uint8_t *cmd, unsigned len,
              uint8_t *resp, unsigned resp_max, unsigned timeout_ms)
{
    l->avc_fail = P1394_AVC_FAIL_NOT_SENT;
    if (len < 3 || len > 128)
        return -1;
    avc_log("->", NULL, cmd, len);
    /* A camera waiting for our write response answers new commands with
     * ack_busy, so finish those first. */
    do {
        p1394_answer_owed(l);
        if (now_ms() < avc_settled_ms(l) && p1394_pump(l, 10) < 0)
            return -1;
    } while (l->n_owed || now_ms() < avc_settled_ms(l));
    int seq0, evt;
    l->avc_t0_ms = now_ms();
    l->avc_busy_n = 0;
    uint32_t hdr[4];
    avc_request_header(l, node, cmd, len, hdr);
    for (;;) {
        seq0 = l->fcp_seq;
        evt = submit_once(l, hdr, 16, len == 4 ? NULL : cmd, len == 4 ? 0 : len);
        if (!evt_is_busy(evt))
            break;
        l->avc_busy_n++;
        if (now_ms() - l->avc_t0_ms >= P1394_BUSY_WINDOW_MS)
            break;
        /* it may be busy because it waits for a write response of ours */
        sleep_ms(P1394_BUSY_PAUSE_MS);
        if (p1394_pump(l, 0) < 0)
            return -1;
        p1394_answer_owed(l);
    }
    if (evt != P1394_EVT_ACK_PENDING && evt != P1394_EVT_ACK_COMPLETE) {
        avc_not_delivered(l, evt);
        return -1;
    }
    avc_delivered_log(l);
    l->avc_fail = P1394_AVC_FAIL_NO_RESPONSE;

    l->avc_timeout_ms = timeout_ms;
    unsigned long long deadline = now_ms() + timeout_ms;
    while (now_ms() < deadline) {
        p1394_answer_owed(l);
        if (l->fcp_seq - seq0 > P1394_FCP_SLOTS)
            seq0 = l->fcp_seq - P1394_FCP_SLOTS;
        while (seq0 != l->fcp_seq) {
            const uint8_t *f = l->fcp[seq0 % P1394_FCP_SLOTS];
            int flen = l->fcp_len[seq0 % P1394_FCP_SLOTS];
            seq0++;
            if (!p1394_avc_response_matches(cmd, len, f, flen > 0 ? (unsigned)flen : 0)) {
                if (flen >= 3)
                    marvin_logf(MARVIN_LOG_DEBUG, "p1394: ignoring unrelated FCP response %02x %02x %02x\n",
                                f[0], f[1], f[2]);
                continue;
            }
            if (f[0] == 0x0f) {          /* INTERIM: the final response follows */
                avc_log("<-", avc_ctype_name(f[0]), f, (unsigned)flen);
                l->avc_timeout_ms = AVC_INTERIM_WAIT_MS;
                deadline = now_ms() + AVC_INTERIM_WAIT_MS;
                continue;
            }
            unsigned n = (unsigned)flen < resp_max ? (unsigned)flen : resp_max;
            memcpy(resp, f, n);
            avc_log("<-", avc_ctype_name(f[0]), f, n);
            avc_rtt_done(l, f, n);
            p1394_answer_owed(l);
            l->avc_fail = 0;
            return (int)n;
        }
        if (p1394_pump(l, 20) < 0)
            return -1;
    }
    marvin_logf(MARVIN_LOG_DEBUG, "AV/C <- no response within %u ms\n", timeout_ms);
    p1394_answer_owed(l);
    return -1;
}

/* --- AT packets without waiting (for use while a read loop owns the event stream) ---
 *
 * p1394_submit() blocks in p1394_pump(), which reads the transport's events itself:
 * fine when nothing else is streaming, wrong once a capture's read loop (marvin_fpkt)
 * delivers the event records (a second reader can take a record the loop should
 * have had), and a blocking wait on the USB thread holds up the loop's
 * resubmissions.
 *
 * So while streaming, AT packets are only *written* (p1394_send()), and their
 * xferStatus writeback is picked up from the event records the read loop has
 * already handed to the transport. One
 * packet is in flight at a time (the single AT descriptor slot); the write
 * responses we owe go before a queued AV/C command, because a camera waiting
 * for one answers new commands with ack_busy. */

#define AT_ASYNC_ACK_MS   500   /* xferStatus writeback, as p1394_submit() waits */
#define AVC_ASYNC_WAIT_MS 3000  /* from the ack to the final response */


static int at_async_send(marvin_hw_1394_t *l, int kind, const uint32_t hdr[4], unsigned hdr_len,
                         const uint8_t *payload, unsigned plen)
{
    if (plen > 128)
        return -1;
    l->at_evt = -1;
    if (TP(l)->at_send(l, hdr, hdr_len, payload, plen) != 0) {
        l->at_status_addr = 0;
        return -1;
    }
    l->at_async = kind;
    l->at_async_deadline_ms = now_ms() + AT_ASYNC_ACK_MS;
    return 0;
}

static int send_owed_head(marvin_hw_1394_t *l)
{
    uint32_t hdr[4];
    write_resp_header(hdr, l->owed[0].tl, l->owed[0].src);
    return at_async_send(l, P1394_AT_WRITE_RESP, hdr, 12, NULL, 0);
}

static void pop_owed_head(marvin_hw_1394_t *l)
{
    if (l->n_owed > 0)
        memmove(l->owed, l->owed + 1, sizeof(l->owed[0]) * (size_t)--l->n_owed);
}

static int send_avc_command(marvin_hw_1394_t *l)
{
    if (!l->avc_busy_n) {
        avc_request_header(l, l->avc_node, l->avc_cmd, l->avc_cmd_len, l->avc_hdr);
        l->avc_t0_ms = now_ms();
    }
    /* only responses written after the command count */
    l->avc_fcp_seq0 = l->fcp_seq;
    int rc = l->avc_cmd_len == 4
                 ? at_async_send(l, P1394_AT_AVC, l->avc_hdr, 16, NULL, 0)
                 : at_async_send(l, P1394_AT_AVC, l->avc_hdr, 16, l->avc_cmd, l->avc_cmd_len);
    if (rc == 0)
        l->avc_state = P1394_AVC_SENT;
    return rc;
}

/* The ack (evt, -1 none) of the write response at the head of owed[]. */
static void owed_acked(marvin_hw_1394_t *l, int evt)
{
    if (l->n_owed <= 0)
        return;
    unsigned long long now = now_ms();
    if (evt_is_busy(evt) && now + P1394_BUSY_PAUSE_MS - l->owed[0].t_ms < P1394_SPLIT_TIMEOUT_MS) {
        l->owed_not_before_ms = now + P1394_BUSY_PAUSE_MS;
        return;
    }
    owed_done(l, l->owed[0].tl, l->owed[0].src, l->owed[0].t_ms, evt);
    pop_owed_head(l);
}

/* The ack (evt, -1 none) of the AV/C command. A busied one is queued again: an owed write response
 * that comes up in the pause goes first. */
static void avc_acked(marvin_hw_1394_t *l, int evt)
{
    if (!l->avc_pending || l->avc_state != P1394_AVC_SENT)
        return;   /* cancelled meanwhile */
    unsigned long long now = now_ms();
    if (evt == P1394_EVT_ACK_PENDING || evt == P1394_EVT_ACK_COMPLETE) {
        avc_delivered_log(l);
        l->avc_state = P1394_AVC_DELIVERED;
        l->avc_deadline_ms = now + AVC_ASYNC_WAIT_MS;
        return;
    }
    if (evt_is_busy(evt)) {
        l->avc_busy_n++;
        if (now - l->avc_t0_ms < P1394_BUSY_WINDOW_MS) {
            l->avc_state = P1394_AVC_QUEUED;
            l->avc_not_before_ms = now + P1394_BUSY_PAUSE_MS;
            return;
        }
    }
    avc_not_delivered(l, evt);
    l->avc_state = P1394_AVC_FAILED;
}

void p1394_async_service(marvin_hw_1394_t *l)
{
    /* the ack of the packet in flight */
    if (l->at_async) {
        int evt = l->at_evt;
        if (evt < 0 && now_ms() < l->at_async_deadline_ms)
            return;
        int kind = l->at_async;
        l->at_async = 0;
        l->at_status_addr = 0;
        if (kind == P1394_AT_WRITE_RESP)
            owed_acked(l, evt);
        else
            avc_acked(l, evt);
    }

    /* the next packet: owed write responses first, then a queued command */
    if (l->n_owed > 0) {
        if (now_ms() < l->owed_not_before_ms)
            return;
        if (send_owed_head(l) != 0) {
            marvin_logf(MARVIN_LOG_DEBUG, "p1394: write response tl=%u not sent\n", l->owed[0].tl);
            pop_owed_head(l);
        }
        return;
    }
    if (l->avc_pending && l->avc_state == P1394_AVC_QUEUED && now_ms() >= l->avc_not_before_ms &&
        now_ms() >= avc_settled_ms(l) && send_avc_command(l) != 0) {
        l->avc_fail = P1394_AVC_FAIL_NOT_SENT;
        l->avc_state = P1394_AVC_FAILED;
    }
}

/* One outstanding async command at a time per link, which is all a deck
 * control caller ever needs (see engine/marvin_deck.c). */
int p1394_avc_begin(marvin_hw_1394_t *l, uint16_t node, const uint8_t *cmd, unsigned len)
{
    l->avc_fail = P1394_AVC_FAIL_NOT_SENT;
    if (len < 3 || len > sizeof(l->avc_cmd))
        return -1;
    l->avc_fail = 0;
    l->avc_busy_n = 0;
    l->avc_not_before_ms = 0;
    memcpy(l->avc_cmd, cmd, len);
    l->avc_cmd_len = len;
    l->avc_node = node;
    l->avc_pending = 1;
    l->avc_state = P1394_AVC_QUEUED;
    l->avc_fcp_seq0 = l->fcp_seq;
    l->avc_timeout_ms = AVC_ASYNC_WAIT_MS;
    l->avc_deadline_ms = now_ms() + AVC_ASYNC_WAIT_MS;
    l->avc_t0_ms = now_ms();
    avc_log("->", NULL, cmd, len);
    p1394_async_service(l);
    if (l->avc_state == P1394_AVC_FAILED) {
        l->avc_pending = 0;
        return -1;
    }
    return 0;
}

/* Call every tick (after the read loop has handed the new event records to the transport).
 * Returns >0 = response length in resp (command complete, whether accepted
 * or rejected -- the caller checks resp[0] same as p1394_avc()), 0 = still
 * pending, -1 = not delivered, timed out or no async command in flight.
 * Retrying a NOT_IMPLEMENTED (camera busy) is the caller's job, same rule as
 * marvin_deck's synchronous retry. */
int p1394_avc_poll(marvin_hw_1394_t *l, uint8_t *resp, unsigned resp_max)
{
    if (!l->avc_pending)
        return -1;

    p1394_async_service(l);

    if (l->avc_state == P1394_AVC_FAILED) {
        l->avc_pending = 0;
        return -1;
    }

    /* A response can arrive before the ack's writeback has been seen. */
    if (l->avc_state != P1394_AVC_QUEUED) {
        int seq0 = l->avc_fcp_seq0;
        if (l->fcp_seq - seq0 > P1394_FCP_SLOTS)
            seq0 = l->fcp_seq - P1394_FCP_SLOTS;
        while (seq0 != l->fcp_seq) {
            const uint8_t *f = l->fcp[seq0 % P1394_FCP_SLOTS];
            int flen = l->fcp_len[seq0 % P1394_FCP_SLOTS];
            seq0++;
            if (!p1394_avc_response_matches(l->avc_cmd, l->avc_cmd_len, f,
                                            flen > 0 ? (unsigned)flen : 0))
                continue;
            l->avc_fcp_seq0 = seq0;
            if (f[0] == 0x0f) {                 /* INTERIM: keep waiting, longer */
                avc_log("<-", avc_ctype_name(f[0]), f, (unsigned)flen);
                l->avc_timeout_ms = AVC_INTERIM_WAIT_MS;
                l->avc_deadline_ms = now_ms() + AVC_INTERIM_WAIT_MS;
                continue;
            }
            unsigned n = (unsigned)flen < resp_max ? (unsigned)flen : resp_max;
            memcpy(resp, f, n);
            avc_log("<-", avc_ctype_name(f[0]), f, n);
            avc_rtt_done(l, f, n);
            l->avc_pending = 0;
            return (int)n;
        }
        l->avc_fcp_seq0 = seq0;
    }

    /* Waiting for the AT context (write responses still going out) counts as well. */
    if (now_ms() >= l->avc_deadline_ms && l->avc_state != P1394_AVC_SENT) {
        int sent = l->avc_state == P1394_AVC_DELIVERED;
        l->avc_fail = sent ? P1394_AVC_FAIL_NO_RESPONSE : l->avc_busy_n ? P1394_AVC_FAIL_BUSY
                                                                        : P1394_AVC_FAIL_NOT_SENT;
        marvin_logf(MARVIN_LOG_DEBUG, "AV/C <- %s (timed out)\n", sent ? "no response" : "the command was never delivered");
        l->avc_pending = 0;
        return -1;
    }
    return 0;
}

int p1394_avc_cancel(marvin_hw_1394_t *l)
{
    int was_pending = l->avc_pending;
    /* a command still in flight finishes in p1394_async_service(), which then ignores it */
    l->avc_pending = 0;
    return was_pending;
}

/* --- configuration ROM ---------------------------------------------------- */

/* Our own node's configuration ROM, laid out as MarvinBus64 publishes it:
 * bus info block, root directory, unit directory and two text leaves, as
 * big-endian quadlets. Only the GUID differs between units; it is read from
 * the device (see marvin_hw_init_hardware). Decoded in docs/reference/startup.md.
 *
 * MarvinBus64 computes the IEEE 1212 CRC-16 (CRC-CCITT, polynomial 0x1021)
 * over each quadlet's bytes in little-endian order rather than the
 * big-endian order the standard specifies; we do the same, so the ROM is
 * byte-identical to the vendor driver's. */
#define ROM_GUID_HI 3
#define ROM_GUID_LO 4
#define ROM_WORDS   P1394_ROM_WORDS

static uint16_t crc16_step(uint16_t c, unsigned byte)
{
    c ^= (uint16_t)(byte << 8);
    for (int b = 0; b < 8; b++)
        c = (uint16_t)(c & 0x8000 ? (c << 1) ^ 0x1021 : c << 1);
    return c;
}

/* the vendor's: bytes of each quadlet least significant first */
static uint16_t rom_crc(const uint32_t *q, unsigned n)
{
    uint16_t c = 0;
    for (unsigned i = 0; i < n; i++)
        for (unsigned byte = 0; byte < 4; byte++)
            c = crc16_step(c, (q[i] >> (8 * byte)) & 0xff);
    return c;
}

/* IEEE 1212: most significant byte first */
uint16_t p1394_rom_crc16(const uint32_t *q, unsigned n)
{
    uint16_t c = 0;
    for (unsigned i = 0; i < n; i++)
        for (int byte = 3; byte >= 0; byte--)
            c = crc16_step(c, (q[i] >> (8 * byte)) & 0xff);
    return c;
}

/* avc_unit: the unit directory that controllers look for (1394TA AV/C:
 * Unit_Spec_ID 0x00A02D, Unit_SW_Version 0x010001) instead of Pinnacle's
 * own specifier, so a virtual deck is recognised as an AV/C unit. The
 * layout and offsets stay the same (the unit directory keeps its model ID
 * and the "Marvin Series" text leaf). The CRCs of that variant follow the
 * standard (GUESS: a strict controller would reject the vendor's byte order;
 * a lenient one, like the vendor's ROM, never checks). */
void p1394_config_rom_build(uint32_t rom[ROM_WORDS], uint32_t guid_hi, uint32_t guid_lo,
                            int avc_unit)
{
    uint16_t (*crc)(const uint32_t *, unsigned) = avc_unit ? p1394_rom_crc16 : rom_crc;
    uint32_t vendor = guid_hi >> 8;                   /* node_vendor_ID = GUID bits 63:40 */
    static const uint32_t text_pinnacle[] = {         /* "Pinnacle Systems", UTF-16LE */
        0x80000000, 0x00000409, 0x50006900, 0x6e006e00, 0x61006300, 0x6c006500,
        0x20005300, 0x79007300, 0x74006500, 0x6d007300, 0x00000000,
    };
    static const uint32_t text_marvin[] = {           /* "Marvin Series  ", UTF-16LE */
        0x80000000, 0x00000409, 0x4d006100, 0x72007600, 0x69006e00, 0x20005300,
        0x65007200, 0x69006500, 0x73002000, 0x20000000,
    };
    unsigned i = 0;
    /* bus info block: "1394", irmc|cmc|isc|bmc (0xf), cyc_clk_acc 0, max_rec
     * 0xa (2048 bytes), generation 0, max_rom 0, link speed S400 (2) */
    rom[i++] = 0x04040000;                            /* info_length 4, crc_length 4 */
    rom[i++] = 0x31333934;
    rom[i++] = 0xf000a002;
    rom[i++] = guid_hi;
    rom[i++] = guid_lo;
    rom[0] |= crc(&rom[1], 4);
    /* root directory */
    rom[i++] = 0x00040000;
    rom[i++] = 0x0c0083c0;                            /* node capabilities */
    rom[i++] = 0x03000000 | vendor;                   /* module vendor ID */
    rom[i++] = 0x81000007;                            /* text leaf, +7 quadlets */
    rom[i++] = 0xd1000001;                            /* unit directory, +1 quadlet */
    rom[5] |= crc(&rom[6], 4);
    /* unit directory */
    rom[i++] = 0x00040000;
    rom[i++] = avc_unit ? 0x1200a02du : 0x12000000 | vendor;   /* specifier ID */
    rom[i++] = avc_unit ? 0x13010001u : 0x13000000;            /* version */
    rom[i++] = 0x17000000;                            /* model 0 */
    rom[i++] = 0x8100000d;                            /* text leaf, +13 quadlets */
    rom[10] |= crc(&rom[11], 4);
    /* text leaves */
    rom[i] = 0x000b0000 | crc(text_pinnacle, 11);
    memcpy(&rom[i + 1], text_pinnacle, sizeof(text_pinnacle));
    i += 12;
    rom[i] = 0x000a0000 | crc(text_marvin, 10);
    memcpy(&rom[i + 1], text_marvin, sizeof(text_marvin));
}


/* --- PHY access, bus reset -------------------------------------------------
 *
 * Through PhyControl, unless the transport has its own access (the tunnel waits for wrReg to
 * clear, as OHCI 1.1 5.12 wants). A write is one register write, sent after delay ms, then the
 * transport's events processed. */

/* PHY register access through PhyControl: rdReg (bit 15) + regAddr, and the
 * value comes back in PhyControl bits 23:16 once rdDone (bit 31) is set;
 * wrReg (bit 14) + regAddr + data. */
int p1394_phy_read(marvin_hw_1394_t *l, unsigned reg, uint8_t *val)
{
    if (TP(l)->phy_read)
        return TP(l)->phy_read(l, reg, val);
    uint32_t v = 0;
    if (p1394_reg_write(l, OHCI_PHY_CONTROL, 0x8000u | (reg << 8)) != 0)
        return -1;
    for (int i = 0; i < 10; i++) {
        if (p1394_reg_read(l, OHCI_PHY_CONTROL, &v) == 0 && (v & 0x80000000u)) {
            *val = (uint8_t)(v >> 16);
            return 0;
        }
        sleep_ms(2);
    }
    return -1;
}

int p1394_phy_write(marvin_hw_1394_t *l, unsigned reg, uint8_t val, unsigned delay)
{
    if (TP(l)->phy_write)
        return TP(l)->phy_write(l, reg, val, delay);
    if (delay)
        sleep_ms(delay);
    int rc = p1394_reg_write(l, OHCI_PHY_CONTROL, 0x4000u | (reg << 8) | val);
    /* process whatever the device reports straight away (as every vendor batch does) */
    while (p1394_pump(l, 5) > 0)
        ;
    return rc;
}

int p1394_bus_reset(marvin_hw_1394_t *l)
{
    uint8_t phy = 0;
    if (p1394_phy_read(l, 1, &phy) != 0)
        return -1;
    return p1394_phy_write(l, 1, (uint8_t)(phy | 0x40), 4);
}

int p1394_link_init(marvin_hw_1394_t *l)
{
    return TP(l)->link_init(l);
}

int p1394_ir_start(marvin_hw_1394_t *l, unsigned channel)
{
    return TP(l)->ir_start ? TP(l)->ir_start(l, channel) : -1;
}

int p1394_ir_stop(marvin_hw_1394_t *l)
{
    return TP(l)->ir_stop ? TP(l)->ir_stop(l) : -1;
}

/* --- remote nodes ---------------------------------------------------------- */

/* A textual descriptor leaf (IEEE 1212 7.5.4.1): length, then specifier / type, then
 * width / character set / language, then the text, big-endian bytes, NUL-padded. Minimal ASCII
 * only (character set 0). */
static void rom_text_leaf(marvin_hw_1394_t *l, uint16_t node, uint32_t at, char *out, size_t cap)
{
    if (!out || !cap)
        return;
    out[0] = 0;
    uint32_t q;
    if (p1394_read_quadlet(l, node, at, &q) != 0)
        return;
    unsigned len = q >> 16;
    if (len < 3 || len > 64)
        return;
    uint32_t type, cs;
    if (p1394_read_quadlet(l, node, at + 4, &type) != 0 || type != 0 ||
        p1394_read_quadlet(l, node, at + 8, &cs) != 0 || cs != 0)
        return;
    size_t n = 0;
    for (unsigned i = 2; i < len && n + 1 < cap; i++) {
        if (p1394_read_quadlet(l, node, at + 4 + 4 * i, &q) != 0)
            break;
        for (int b = 3; b >= 0 && n + 1 < cap; b--) {
            unsigned char c = (unsigned char)((q >> (8 * b)) & 0xff);
            if (!c || c == 0xff)
                break;  /* NUL- or 0xFF-padded */
            out[n++] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
        }
    }
    /* padding of another kind (the Canon ZR85 shows five bytes after its name): what is not
     * text at the end is not part of the name */
    while (n && (out[n - 1] == ' ' || out[n - 1] == '?'))
        n--;
    out[n] = 0;
}

int p1394_read_identity(marvin_hw_1394_t *l, uint16_t node, uint32_t *vendor_id, uint32_t *model_id,
                        char *vendor, size_t vendor_cap, char *model, size_t model_cap)
{
    if (vendor_id) *vendor_id = 0;
    if (model_id) *model_id = 0;
    if (vendor && vendor_cap) vendor[0] = 0;
    if (model && model_cap) model[0] = 0;
    uint32_t q;
    if (p1394_read_quadlet(l, node, P1394_CSR_CONFIG_ROM, &q) != 0)
        return -1;
    unsigned info_len = q >> 24;
    if (info_len < 1 || info_len > 16)
        return -1;      /* a minimal ROM (info_length 1 is the vendor id only) or garbage */
    uint32_t root = P1394_CSR_CONFIG_ROM + 4 * (1 + info_len);
    if (p1394_read_quadlet(l, node, root, &q) != 0)
        return -1;
    unsigned n = q >> 16;
    if (n > 32) n = 32;
    int last_key = 0;
    for (unsigned i = 1; i <= n; i++) {
        uint32_t at = root + 4 * i;
        if (p1394_read_quadlet(l, node, at, &q) != 0)
            break;
        unsigned key = q >> 24;
        uint32_t val = q & 0xffffff;
        if (key == 0x03) {
            if (vendor_id) *vendor_id = val;
        } else if (key == 0x17) {
            if (model_id) *model_id = val;
        } else if (key == 0x81) {
            /* the leaf describes the entry before it */
            uint32_t leaf = at + 4 * val;
            if (last_key == 0x03 && vendor && !vendor[0])
                rom_text_leaf(l, node, leaf, vendor, vendor_cap);
            else if (last_key == 0x17 && model && !model[0])
                rom_text_leaf(l, node, leaf, model, model_cap);
        }
        last_key = (int)key;
    }
    return 0;
}

int p1394_find_camera(marvin_hw_1394_t *l, uint16_t *node, uint32_t *ompr)
{
    for (int n = 0; n < l->node_count && n < 63; n++) {
        uint16_t id = (uint16_t)(0xffc0u | (unsigned)n);
        uint32_t v;
        if (id == l->local_node)
            continue;
        if (p1394_read_quadlet(l, id, P1394_CSR_OMPR, &v) == 0) {
            *node = id;
            if (ompr)
                *ompr = v;
            return 0;
        }
    }
    return -1;
}

/* oPCR: bit 31 on-line, bit 30 broadcast connection, bits 29:24
 * point-to-point connection count, 21:16 channel, 15:14 data rate, 9:0
 * payload in quadlets. A connection is added or removed with a
 * compare-swap on the count, retried with the value the lock returns if
 * the register changed in between (IEC 61883-1). */
static int pcr_adjust(marvin_hw_1394_t *l, uint16_t node, unsigned plug, int delta, uint32_t *pcr)
{
    uint32_t off = P1394_CSR_OPCR(plug), cur, old;
    if (p1394_read_quadlet(l, node, off, &cur) != 0)
        return -1;
    *pcr = cur;
    for (int i = 0; i < 4; i++) {
        unsigned p2p = (cur >> 24) & 0x3f;
        if ((delta < 0 && p2p == 0) || (delta > 0 && p2p == 0x3f))
            return -1;
        uint32_t want = (cur & ~(0x3fu << 24)) | ((uint32_t)((int)p2p + delta) << 24);
        if (p1394_compare_swap(l, node, off, cur, want, &old) != 0) {
            /* No lock response: the swap may still have happened on the camera. Read the
             * plug back, so a connection that was made is not left counted there unknown
             * to us (and a disconnect that went through is not repeated). */
            uint32_t now;
            if (p1394_read_quadlet(l, node, off, &now) != 0)
                return -1;
            if (now == want) {
                *pcr = want;
                return 0;
            }
            cur = *pcr = now;   /* not applied (or changed meanwhile): try again from here */
            continue;
        }
        if (old == cur) {
            *pcr = want;
            return 0;
        }
        cur = *pcr = old;
    }
    return -1;
}

int p1394_connect(marvin_hw_1394_t *l, uint16_t node, uint32_t *opcr)
{
    return pcr_adjust(l, node, 0, +1, opcr);
}

int p1394_disconnect(marvin_hw_1394_t *l, uint16_t node, uint32_t *opcr)
{
    return pcr_adjust(l, node, 0, -1, opcr);
}

int p1394_node_guid(marvin_hw_1394_t *l, uint16_t node, uint32_t *hi, uint32_t *lo)
{
    return p1394_read_quadlet(l, node, P1394_CSR_CONFIG_ROM + 12u, hi) == 0 &&
                   p1394_read_quadlet(l, node, P1394_CSR_CONFIG_ROM + 16u, lo) == 0
               ? 0
               : -1;
}

int p1394_restore_connection(marvin_hw_1394_t *l, int have_guid, uint32_t guid_hi, uint32_t guid_lo,
                             uint16_t *node, uint32_t *opcr, int *kept)
{
    uint16_t at = *node;
    if (kept)
        *kept = 0;
    if (have_guid) {
        uint32_t hi, lo;
        int found = p1394_node_guid(l, at, &hi, &lo) == 0 && hi == guid_hi && lo == guid_lo;
        for (int n = 0; !found && n < l->node_count && n < 63; n++) {
            uint16_t id = (uint16_t)(0xffc0u | (unsigned)n);
            if (id == l->local_node || id == *node)
                continue;
            if (p1394_node_guid(l, id, &hi, &lo) == 0 && hi == guid_hi && lo == guid_lo) {
                at = id;
                found = 1;
            }
        }
        if (!found)
            return -1;
    }
    *node = at;
    uint32_t cur = 0;
    if (p1394_read_quadlet(l, at, P1394_CSR_OPCR(0), &cur) != 0)
        return -2;
    if (((cur >> 24) & 0x3f) != 0) {
        if (kept)
            *kept = 1;
    } else if (p1394_connect(l, at, &cur) != 0) {
        return -2;
    }
    if (opcr)
        *opcr = cur;
    return 0;
}

/* --- helpers for the transports ------------------------------------------- */

int p1394_tcode_is_response(unsigned tcode)
{
    return tcode == P1394_TC_WRITE_RESP || tcode == P1394_TC_READ_QUADLET_RESP ||
           tcode == P1394_TC_READ_BLOCK_RESP || tcode == P1394_TC_LOCK_RESP;
}

/* OHCI 1.1 8.4.2 (and Linux firewire-ohci handle_ar_packet): the header is 12 bytes for quadlet
 * read requests, write responses and PHY / bus-reset packets, 16 otherwise; block tcodes carry
 * data_length bytes after it, padded to a quadlet; then the trailer quadlet. */
unsigned p1394_ar_record_len(uint32_t q0, uint32_t q3)
{
    unsigned tcode = (q0 >> 4) & 0xf;
    switch (tcode) {
    case P1394_TC_WRITE_QUADLET:
    case P1394_TC_READ_QUADLET_RESP:
    case P1394_TC_READ_BLOCK:
        return 16 + 4;
    case P1394_TC_WRITE_BLOCK:
    case P1394_TC_READ_BLOCK_RESP:
    case P1394_TC_LOCK:
    case P1394_TC_LOCK_RESP:
        return 16 + (((q3 >> 16) + 3u) & ~3u) + 4;
    case P1394_TC_WRITE_RESP:
    case P1394_TC_READ_QUADLET:
    case P1394_TC_PHY:
        return 12 + 4;
    default:
        return 0;   /* 3, 8 (cycle start, never in AR), a, c, d, f */
    }
}

/* Self-ID packet 0: 10 | phy_ID(29:24) | 0(23) | L(22) | gap_cnt(21:16) | sp(15:14) | del(13:12) |
 * c(11) | pwr(10:8) | p0(7:6) p1(5:4) p2(3:2) | i(1) | m(0). Packets #1..#3 (bit 23 set, n = 0..2 in
 * 22:20) carry eight more ports each (17:16 .. 3:2). */
int p1394_selfid_parse(const uint32_t *q, unsigned n, p1394_selfids_t *out)
{
    memset(out, 0, sizeof(*out));
    out->root = -1;
    out->irm = -1;
    out->gap_count = -1;
    out->consistent_gap = 1;
    if (n < 1)
        return -1;
    out->generation = (q[0] >> 16) & 0xff;
    int last_phy = -1;
    for (unsigned i = 1; i < n; i += 2) {
        if (i + 1 >= n) {           /* a packet without its inverse */
            out->errors++;
            break;
        }
        uint32_t p = q[i];
        if (q[i + 1] != ~p || (p >> 30) != 2u) {
            out->errors++;
            continue;
        }
        int phy = (int)((p >> 24) & 0x3f);
        if (phy >= P1394_MAX_NODES) {
            out->errors++;
            continue;
        }
        if (!(p & 0x00800000u)) {   /* packet 0 */
            if (phy != last_phy + 1)
                out->errors++;      /* phy_IDs come in order 0, 1, 2 ... */
            last_phy = phy;
            out->node_count++;
            out->root = phy;
            unsigned gap = (p >> 16) & 0x3f;
            if (out->gap_count >= 0 && (int)gap != out->gap_count)
                out->consistent_gap = 0;
            out->gap_count = (int)gap;
            out->node[phy].link_active = (uint8_t)((p >> 22) & 1);
            out->node[phy].speed = (uint8_t)((p >> 14) & 3);
            out->node[phy].contender = (uint8_t)((p >> 11) & 1);
            out->node[phy].pwr = (uint8_t)((p >> 8) & 7);
            for (int k = 0; k < 3; k++)
                out->node[phy].ports[k] = (uint8_t)((p >> (6 - 2 * k)) & 3);
            out->node[phy].nports = 3;
            if (out->node[phy].link_active && out->node[phy].contender)
                out->irm = phy;
        } else {                    /* packet #1..#3 (n = 0..2): ports 3 + 8 n .. */
            unsigned seq = (p >> 20) & 7;
            if (phy != last_phy || seq > 2) {
                out->errors++;
                continue;
            }
            for (int k = 0; k < 8; k++) {
                unsigned port = 3 + 8 * seq + (unsigned)k;
                if (port < 16) {
                    out->node[phy].ports[port] = (uint8_t)((p >> (16 - 2 * k)) & 3);
                    if (out->node[phy].nports < port + 1)
                        out->node[phy].nports = (uint8_t)(port + 1);
                }
            }
        }
    }
    return out->errors || out->node_count == 0 ? -1 : 0;
}
