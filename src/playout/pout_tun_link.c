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

#include "pout_tun_link.h"

#include "p1394_transport.h"
#include "marvin_log.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* OHCI CSR lock registers (the IRM is us) and the IRM registers */
#define OHCI_CSR_DATA    0x00c
#define OHCI_CSR_COMPARE 0x010
#define OHCI_CSR_CONTROL 0x014
#define IRM_BANDWIDTH_AVAILABLE 0xf0000220u
#define IRM_CHANNELS_HI         0xf0000224u   /* channels 0..31, channel 0 is bit 31 */
#define IRM_CHANNELS_LO         0xf0000228u   /* channels 32..63 */

/* what the handler leaves for the service loop */
enum { ITEM_RESP, ITEM_FCP_IN, ITEM_FCP_OUT, ITEM_PLUG };

#define QUEUE_LEN 32u

struct item {
    int kind;
    unsigned gen;                 /* l->bus_resets when it was queued */
    unsigned long long t0;        /* arrival (ms) */
    uint16_t src;                 /* FCP_IN: the sender; FCP_OUT: the destination */
    int fcp_wr;                   /* RESP: the write response to an FCP command */
    int tx_on;                    /* PLUG */
    unsigned channel, speed;      /* PLUG */
    pout_resp_t resp;             /* RESP */
    unsigned len;                 /* FCP_IN / FCP_OUT */
    uint8_t frame[POUT_FCP_MAX];
};

struct pout_tun_link {
    marvin_hw_1394_t *l;
    pout_tun_link_cfg_t cfg;
    pout_csr_t csr;
    unsigned gen;                 /* l->bus_resets the plug state belongs to */
    int in_handler;
    int servicing;
    struct item q[QUEUE_LEN];
    unsigned q_head, q_tail;      /* tail - head = queued */
    pout_tun_link_stats_t st;
    /* local connection resources */
    uint16_t irm;                 /* 0 = not looked up in this generation */
    int have_res;
    unsigned res_channel, res_bw;
};

/* --- queue ------------------------------------------------------------------------------- */

static struct item *q_push(pout_tun_link_t *k, int kind)
{
    if (k->q_tail - k->q_head >= QUEUE_LEN) {
        k->st.queue_dropped++;
        marvin_logf(MARVIN_LOG_WARN, "playout: target queue full, request dropped\n");
        return NULL;
    }
    struct item *it = &k->q[k->q_tail % QUEUE_LEN];
    memset(it, 0, offsetof(struct item, resp));
    it->kind = kind;
    it->gen = k->gen;
    it->t0 = p1394_now_ms();
    k->q_tail++;
    return it;
}

static void q_plug(pout_tun_link_t *k, int on, unsigned channel, unsigned speed)
{
    struct item *it = q_push(k, ITEM_PLUG);
    if (!it)
        return;
    it->tx_on = on;
    it->channel = channel;
    it->speed = speed;
}

/* --- bus resets ---------------------------------------------------------------------------- */

/* A reset the transport reported since the last look: the plugs go back to their initial state
 * (IEC 61883-1: connections do not survive a reset), the IRM forgets our allocations, and what
 * was owed to the old generation is not sent (dropped when its turn comes). */
static void check_reset(pout_tun_link_t *k)
{
    if (k->l->bus_resets == k->gen)
        return;
    k->gen = k->l->bus_resets;
    k->st.bus_resets++;
    int was_on = k->csr.tx_on;
    pout_csr_cfg_t pc = k->csr.cfg;
    pout_csr_init(&k->csr, &pc);
    k->irm = 0;
    /* GUESS: the IRM frees what is not reallocated within a second of the reset; we do not
     * reallocate (the session makes the local connection again) */
    k->have_res = 0;
    marvin_logf(MARVIN_LOG_DEBUG, "playout: bus reset (%u seen): plugs cleared\n", k->gen);
    if (was_on) {
        unsigned sp;
        pout_csr_tx(&k->csr, NULL, &sp);
        q_plug(k, 0, 63, sp);
    }
}

/* --- the request handler (inside p1394_pump) ----------------------------------------------- */

static int on_request(void *user, const uint8_t *rec, unsigned len, unsigned ack)
{
    pout_tun_link_t *k = (pout_tun_link_t *)user;
    pout_req_t req;
    pout_resp_t resp;
    pout_csr_event_t ev;

    if (pout_csr_parse(rec, len, &req) != 0) {
        k->st.unparsable++;
        return 0;                       /* the core logs it (and owes a write response, if pending) */
    }
    req.ack = ack;
    k->in_handler = 1;
    check_reset(k);
    k->st.requests++;
    switch (req.tcode) {
    case POUT_TC_READ_QUADLET:
    case POUT_TC_READ_BLOCK: k->st.reads++; break;
    case POUT_TC_LOCK: k->st.locks++; break;
    default: k->st.writes++; break;
    }

    /* the plug state changes at once, so a later request in the same pump sees it */
    int owed = pout_csr_handle(&k->csr, &req, &resp, &ev);
    if (owed) {
        struct item *it = q_push(k, ITEM_RESP);
        if (it) {
            it->resp = resp;
            it->src = req.src;
            it->fcp_wr = ev.fcp != NULL;
        }
    }
    if (ev.plug_changed) {
        unsigned ch, sp;
        int on = pout_csr_tx(&k->csr, &ch, &sp);
        q_plug(k, on, ch, sp);
    }
    if (ev.fcp) {
        k->st.fcp_commands++;
        struct item *it = q_push(k, ITEM_FCP_IN);
        if (it) {
            it->src = ev.fcp_src;
            it->len = ev.fcp_len > POUT_FCP_MAX ? POUT_FCP_MAX : ev.fcp_len;
            memcpy(it->frame, ev.fcp, it->len);
        }
    }
    k->in_handler = 0;
    return 1;
}

/* --- sending -------------------------------------------------------------------------------- */

static unsigned next_tl(marvin_hw_1394_t *l)
{
    unsigned tl = l->next_tl;               /* the rotation req_q0() in marvin_hw_1394.c uses */
    l->next_tl = l->next_tl >= 63 ? 2 : l->next_tl + 1;
    return tl;
}

static int acked(int evt)
{
    return evt == P1394_EVT_ACK_COMPLETE || evt == P1394_EVT_ACK_PENDING;
}

static int submit(pout_tun_link_t *k, const pout_resp_t *r)
{
    return p1394_submit(k->l, r->hdr, r->hdr_len, r->plen ? r->payload : NULL, r->plen);
}

/* One AV/C frame to dest's FCP_RESPONSE, now. 0 if acked. */
static int fcp_send_now(pout_tun_link_t *k, uint16_t dest, const uint8_t *frame, unsigned len)
{
    pout_resp_t r;
    if (pout_csr_fcp_write(&r, next_tl(k->l), dest, frame, len) != 0)
        return -1;
    /* the controller acks a write pending (its write response comes later; the core takes it as a
     * response to our label and nobody waits for it) or complete */
    int evt = submit(k, &r);
    if (!acked(evt)) {
        k->st.submit_failures++;
        marvin_logf(MARVIN_LOG_DEBUG, "playout: AV/C response to %04x not acked (event 0x%02x)\n", dest, evt);
        return -1;
    }
    k->st.fcp_responses++;
    return 0;
}

int pout_tun_link_send_fcp(pout_tun_link_t *k, uint16_t dest, const uint8_t *frame, unsigned len)
{
    if (!k || !frame || len == 0 || len > POUT_RESP_PAYLOAD_MAX)
        return -1;
    if (k->in_handler) {
        struct item *it = q_push(k, ITEM_FCP_OUT);
        if (!it)
            return -1;
        it->src = dest;
        it->len = len;
        memcpy(it->frame, frame, len);
        return 0;
    }
    return fcp_send_now(k, dest, frame, len);
}

static void note_latency(pout_tun_link_t *k, const struct item *it, uint8_t ctype)
{
    unsigned ms = (unsigned)(p1394_now_ms() - it->t0);
    unsigned budget = k->cfg.avc_budget_ms ? k->cfg.avc_budget_ms : 100;
    k->st.lat_last_ms = ms;
    if (ms > k->st.lat_max_ms)
        k->st.lat_max_ms = ms;
    k->st.lat_count++;
    k->st.lat_sum_ms += ms;
    if (ms > budget)
        k->st.lat_over_budget++;
    /* per command (cfg.log_each: the hardware A/B of the tunnel batching, review S2): arrival in the
     * handler -> its write response acked (the RESP item queued just before this FCP_IN) -> the FCP
     * response acked */
    marvin_logf(ms > budget ? MARVIN_LOG_WARN : k->cfg.log_each ? MARVIN_LOG_INFO : MARVIN_LOG_DEBUG,
                "playout: FCP #%lu AV/C %02x %02x %02x from %04x: write response %u ms, FCP response 0x%02x %u ms "
                "(max %u ms)%s\n",
                k->st.lat_count, it->frame[0], it->len > 1 ? it->frame[1] : 0, it->len > 2 ? it->frame[2] : 0, it->src,
                k->st.wr_last_ms, ctype, ms, k->st.lat_max_ms, ms > budget ? ", over the AV/C budget" : "");
}

static void dispatch(pout_tun_link_t *k, const struct item *it)
{
    if (it->kind != ITEM_PLUG && it->gen != k->gen) {
        k->st.stale_dropped++;
        return;
    }
    switch (it->kind) {
    case ITEM_RESP: {
        int evt = submit(k, &it->resp);
        if (acked(evt)) {
            k->st.responses_sent++;
        } else {
            k->st.submit_failures++;
        }
        if (it->fcp_wr) {
            unsigned ms = (unsigned)(p1394_now_ms() - it->t0);
            k->st.wr_last_ms = ms;
            if (ms > k->st.wr_max_ms)
                k->st.wr_max_ms = ms;
        }
        marvin_logf(MARVIN_LOG_DEBUG, "playout: response tcode %u rcode %u to %04x -> event 0x%02x\n",
                    (it->resp.hdr[0] >> 4) & 0xf, (it->resp.hdr[1] >> 12) & 0xf, it->src, evt);
        break;
    }
    case ITEM_FCP_IN: {
        if (!k->cfg.avc)
            break;
        uint8_t out[POUT_FCP_MAX];
        int n = k->cfg.avc(k->cfg.avc_user, it->src, it->frame, it->len, out, sizeof(out));
        /* GUESS: as on the vendor path, the response write goes out after the write response, to
         * the node that sent the command */
        if (n > 0 && fcp_send_now(k, it->src, out, (unsigned)n) == 0)
            note_latency(k, it, out[0]);
        break;
    }
    case ITEM_FCP_OUT:
        fcp_send_now(k, it->src, it->frame, it->len);
        break;
    case ITEM_PLUG:
        if (k->cfg.plug)
            k->cfg.plug(k->cfg.plug_user, it->tx_on, it->channel, it->speed);
        break;
    }
}

int pout_tun_link_service(pout_tun_link_t *k)
{
    if (!k || k->servicing)
        return 0;                       /* a callback pumping again: its items wait for the outer loop */
    k->servicing = 1;
    check_reset(k);
    int n = 0;
    for (;;) {
        while (k->q_head != k->q_tail) {
            /* copied out: the submits below pump, and the handler may queue more meanwhile */
            struct item it = k->q[k->q_head % QUEUE_LEN];
            k->q_head++;
            dispatch(k, &it);
            n++;
            check_reset(k);
        }
        /* write responses the core owes for FCP responses written to us (not the deck's case) */
        if (k->l->n_owed == 0)
            break;
        p1394_answer_owed(k->l);
        if (k->q_head == k->q_tail)
            break;
    }
    k->servicing = 0;
    return n;
}

int pout_tun_link_pump(pout_tun_link_t *k, unsigned timeout_ms)
{
    if (!k)
        return -1;
    if (p1394_pump(k->l, timeout_ms) < 0)
        return -1;
    return pout_tun_link_service(k);
}

/* --- create / state ------------------------------------------------------------------------- */

int pout_tun_link_create(pout_tun_link_t **out, marvin_hw_1394_t *l, const pout_tun_link_cfg_t *cfg)
{
    if (!out || !l || !cfg)
        return -1;
    pout_tun_link_t *k = calloc(1, sizeof(*k));
    if (!k)
        return -1;
    k->l = l;
    k->cfg = *cfg;
    if (k->cfg.max_packet < 8)
        k->cfg.max_packet = 488;
    pout_csr_cfg_t pc;
    pout_csr_cfg_default(&pc, k->cfg.max_packet);
    pc.rate = k->cfg.speed > 2 ? 2 : k->cfg.speed;
    pout_csr_init(&k->csr, &pc);
    k->gen = l->bus_resets;
    p1394_set_request_handler(l, on_request, k);
    *out = k;
    return 0;
}

static void irm_release(pout_tun_link_t *k, unsigned channel, unsigned bw);

void pout_tun_link_destroy(pout_tun_link_t *k)
{
    if (!k)
        return;
    if (k->l->req_fn == on_request && k->l->req_user == k)
        p1394_set_request_handler(k->l, NULL, NULL);
    if (k->have_res)
        irm_release(k, k->res_channel, k->res_bw);
    free(k);
}

int pout_tun_link_tx(const pout_tun_link_t *k, unsigned *channel, unsigned *speed)
{
    return pout_csr_tx(&k->csr, channel, speed);
}

const pout_csr_t *pout_tun_link_csr(const pout_tun_link_t *k)
{
    return &k->csr;
}

void pout_tun_link_set_packet_size(pout_tun_link_t *k, unsigned max_packet)
{
    pout_csr_set_payload(&k->csr, max_packet);
}

unsigned pout_tun_link_bus_resets(const pout_tun_link_t *k)
{
    return k->l->bus_resets;
}

int pout_tun_link_rescan(pout_tun_link_t *k)
{
    check_reset(k);
    return p1394_read_topology(k->l);
}

void pout_tun_link_stats(const pout_tun_link_t *k, pout_tun_link_stats_t *out)
{
    *out = k->st;
}

/* --- IRM (IEC 61883-1 resource allocation), as pout_hw_link.c ------------------------------- */

/* Compare-swap on an IRM register: through the OHCI CSR lock registers if the IRM is us
 * (selector 1 BANDWIDTH_AVAILABLE, 2 CHANNELS_AVAILABLE_HI, 3 _LO), else a lock transaction. */
static int irm_cas(pout_tun_link_t *k, uint16_t irm, uint32_t off, uint32_t arg, uint32_t data, uint32_t *old)
{
    marvin_hw_1394_t *l = k->l;
    if (irm != l->local_node)
        return p1394_compare_swap(l, irm, off, arg, data, old);
    unsigned sel = off == IRM_BANDWIDTH_AVAILABLE ? 1 : off == IRM_CHANNELS_HI ? 2 : 3;
    uint32_t ctl = 0;
    if (p1394_reg_write(l, OHCI_CSR_DATA, data) != 0 || p1394_reg_write(l, OHCI_CSR_COMPARE, arg) != 0 ||
        p1394_reg_write(l, OHCI_CSR_CONTROL, sel) != 0)
        return -1;
    for (int i = 0; i < 20; i++) {
        if (p1394_reg_read(l, OHCI_CSR_CONTROL, &ctl) == 0 && (ctl & 0x80000000u))
            return p1394_reg_read(l, OHCI_CSR_DATA, old);
        p1394_sleep_ms(2);
    }
    return -1;
}

/* A read of our own IRM register is a compare-swap with 0 that writes 0 back. */
static int irm_read(pout_tun_link_t *k, uint16_t irm, uint32_t off, uint32_t *v)
{
    if (irm != k->l->local_node)
        return p1394_read_quadlet(k->l, irm, off, v);
    return irm_cas(k, irm, off, 0, 0, v);
}

/* The IRM: from the self-IDs if the transport has them (the highest node with link on and the
 * contender bit), else the highest node that answers a read of CHANNELS_AVAILABLE (GUESS, as on
 * the vendor path). */
static int find_irm(pout_tun_link_t *k)
{
    if (k->irm)
        return 0;
    marvin_hw_1394_t *l = k->l;
    const uint32_t *sq;
    unsigned sn;
    p1394_selfids_t sid;
    if (l->tp && l->tp->self_ids && l->tp->self_ids(l, &sq, &sn) == 0 && p1394_selfid_parse(sq, sn, &sid) == 0 &&
        sid.irm >= 0) {
        k->irm = (uint16_t)(0xffc0u | (unsigned)sid.irm);
        return 0;
    }
    for (int n = l->node_count - 1; n >= 0; n--) {
        uint16_t id = (uint16_t)(0xffc0u | (unsigned)n);
        uint32_t v;
        if (irm_read(k, id, IRM_CHANNELS_HI, &v) == 0) {
            k->irm = id;
            return 0;
        }
    }
    return -1;
}

unsigned pout_tun_link_bandwidth_units(unsigned max_packet, unsigned speed)
{
    /* GUESS (IEC 61883-1 / libiec61883): (payload quadlets + 3) at 16 >> speed units a quadlet,
     * plus 512 units of gap overhead for overhead ID 0 */
    return (max_packet / 4 + 3) * (16u >> (speed > 2 ? 2 : speed)) + 512u;
}

static void irm_release(pout_tun_link_t *k, unsigned channel, unsigned bw)
{
    if (!k->irm)
        return;
    uint32_t bit = 0x80000000u >> (channel & 31), off = channel < 32 ? IRM_CHANNELS_HI : IRM_CHANNELS_LO;
    for (int attempt = 0; attempt < 4; attempt++) {
        uint32_t cur, old = 0;
        if (irm_read(k, k->irm, off, &cur) != 0)
            break;
        if (irm_cas(k, k->irm, off, cur, cur | bit, &old) == 0 && old == cur)
            break;
    }
    for (int attempt = 0; bw && attempt < 4; attempt++) {
        uint32_t cur, old = 0;
        if (irm_read(k, k->irm, IRM_BANDWIDTH_AVAILABLE, &cur) != 0)
            break;
        if (irm_cas(k, k->irm, IRM_BANDWIDTH_AVAILABLE, cur, cur + bw, &old) == 0 && old == cur)
            break;
    }
}

/* Takes channel ch and bw bandwidth units; nothing is held on failure. 0 or -1. */
static int irm_alloc(pout_tun_link_t *k, unsigned ch, unsigned bw)
{
    if (find_irm(k) != 0)
        return -1;
    uint32_t bit = 0x80000000u >> (ch & 31), off = ch < 32 ? IRM_CHANNELS_HI : IRM_CHANNELS_LO;
    int got_ch = 0;
    for (int attempt = 0; attempt < 4 && !got_ch; attempt++) {
        uint32_t cur, old = 0;
        if (irm_read(k, k->irm, off, &cur) != 0 || !(cur & bit))
            return -1;                  /* taken (a bit set = free) */
        if (irm_cas(k, k->irm, off, cur, cur & ~bit, &old) != 0)
            return -1;
        got_ch = old == cur;            /* else the register changed meanwhile: look again */
    }
    if (!got_ch)
        return -1;
    int got_bw = 0;
    for (int attempt = 0; attempt < 4 && !got_bw; attempt++) {
        uint32_t cur, old = 0;
        if (irm_read(k, k->irm, IRM_BANDWIDTH_AVAILABLE, &cur) != 0 || cur < bw)
            break;
        if (irm_cas(k, k->irm, IRM_BANDWIDTH_AVAILABLE, cur, cur - bw, &old) != 0)
            break;
        got_bw = old == cur;
    }
    if (!got_bw) {
        irm_release(k, ch, 0);
        return -1;
    }
    marvin_logf(MARVIN_LOG_DEBUG, "playout: IRM %04x: channel %u, %u bandwidth units\n", k->irm, ch, bw);
    return 0;
}

int pout_tun_link_local_connect(pout_tun_link_t *k, unsigned channel, int on)
{
    check_reset(k);
    if (on) {
        unsigned ch = channel > 63 ? 63 : channel;
        unsigned sp;
        pout_csr_tx(&k->csr, NULL, &sp);
        if (k->have_res && k->res_channel != ch) {
            irm_release(k, k->res_channel, k->res_bw);
            k->have_res = 0;
        }
        if (ch != 63 && !k->have_res) {
            unsigned bw = pout_tun_link_bandwidth_units(k->cfg.max_packet, sp);
            if (irm_alloc(k, ch, bw) != 0)
                return -1;
            k->have_res = 1;
            k->res_channel = ch;
            k->res_bw = bw;
        }
        /* GUESS: the broadcast channel needs no allocation; a receiver listens on 63 by default */
        pout_csr_local_connect(&k->csr, ch, 1);
        return (int)ch;
    }
    pout_csr_local_connect(&k->csr, 0, 0);
    if (k->have_res)
        irm_release(k, k->res_channel, k->res_bw);
    k->have_res = 0;
    return 0;
}
