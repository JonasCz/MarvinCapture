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

/* pout_tun_link: the virtual deck's target side on a pinnacle_1394_t, over a fake transport whose
 * pump injects AR request records and whose at_send captures the AT packets (acked at once). Checks
 * the exact response headers and bytes: write responses to FCP commands, AV/C responses written to
 * the sender's FCP_RESPONSE (quadlet and block), a quadlet read of oMPR, a compare-swap lock on
 * oPCR[0] (old value back, plug callback), a bus reset (plugs cleared, stale responses not sent),
 * a local connection with the channel and bandwidth taken at a remote IRM, and the counters. */

#include "pout_tun_link.h"

#include "p1394_transport.h"
#include "pout_avc.h"
#include "pout_deck.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

#define US 0xffc1u
#define CTRL 0xffc0u

/* --- fake transport ---------------------------------------------------------------------------- */

typedef struct {
    uint32_t hdr[4];
    unsigned hdr_len;
    uint8_t pay[128];
    unsigned plen;
} sent_t;

static sent_t g_sent[64];
static int g_nsent;

#define INJ_MAX 16
static uint8_t g_inj[INJ_MAX][700];
static unsigned g_inj_len[INJ_MAX];
static int g_inj_rsp[INJ_MAX];
static int g_inj_reset[INJ_MAX];     /* this slot is a bus reset (generation in g_inj_len) */
static int g_ninj;

/* a remote IRM at node 0 */
static uint32_t g_irm_chan_hi, g_irm_chan_lo, g_irm_bw;
static int g_irm_locks;

static void put32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void put32be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static uint32_t get32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint8_t *inj_slot(unsigned len, int rsp)
{
    if (g_ninj >= INJ_MAX)
        abort();
    g_inj_len[g_ninj] = len;
    g_inj_rsp[g_ninj] = rsp;
    g_inj_reset[g_ninj] = 0;
    memset(g_inj[g_ninj], 0, sizeof(g_inj[0]));
    return g_inj[g_ninj++];
}

static void inj_reset(unsigned gen)
{
    inj_slot(gen, 0);
    g_inj_reset[g_ninj - 1] = 1;
}

/* AR request records (OHCI AR format: header quadlets host order, payload wire order, trailer with
 * the ack our link sent in 20:16) */
static void inj_write_quadlet(uint16_t src, unsigned tl, uint32_t off, const uint8_t data[4], unsigned ack)
{
    uint8_t *r = inj_slot(20, 0);
    put32le(r, ((uint32_t)US << 16) | (tl << 10) | (1u << 8) | (P1394_TC_WRITE_QUADLET << 4));
    put32le(r + 4, ((uint32_t)src << 16) | 0xffffu);
    put32le(r + 8, off);
    memcpy(r + 12, data, 4);
    put32le(r + 16, ack << 16);
}

static void inj_write_block(uint16_t src, unsigned tl, uint32_t off, const uint8_t *data, unsigned len, unsigned ack)
{
    unsigned padded = (len + 3) & ~3u;
    uint8_t *r = inj_slot(16 + padded + 4, 0);
    put32le(r, ((uint32_t)US << 16) | (tl << 10) | (1u << 8) | (P1394_TC_WRITE_BLOCK << 4));
    put32le(r + 4, ((uint32_t)src << 16) | 0xffffu);
    put32le(r + 8, off);
    put32le(r + 12, len << 16);
    memcpy(r + 16, data, len);
    put32le(r + 16 + padded, ack << 16);
}

static void inj_lock(uint16_t src, unsigned tl, uint32_t off, uint32_t arg, uint32_t data)
{
    uint8_t *r = inj_slot(28, 0);
    put32le(r, ((uint32_t)US << 16) | (tl << 10) | (1u << 8) | (P1394_TC_LOCK << 4));
    put32le(r + 4, ((uint32_t)src << 16) | 0xffffu);
    put32le(r + 8, off);
    put32le(r + 12, (8u << 16) | 2u);
    put32be(r + 16, arg);
    put32be(r + 20, data);
    put32le(r + 24, (unsigned)P1394_EVT_ACK_PENDING << 16);
}

static void inj_read_quadlet(uint16_t src, unsigned tl, uint32_t off)
{
    uint8_t *r = inj_slot(16, 0);
    put32le(r, ((uint32_t)US << 16) | (tl << 10) | (1u << 8) | (P1394_TC_READ_QUADLET << 4));
    put32le(r + 4, ((uint32_t)src << 16) | 0xffffu);
    put32le(r + 8, off);
    put32le(r + 12, (unsigned)P1394_EVT_ACK_PENDING << 16);
}

static int f_reg_write(pinnacle_1394_t *l, uint16_t off, uint32_t val)
{
    (void)l; (void)off; (void)val;
    return 0;
}

static int f_reg_read_send(pinnacle_1394_t *l, uint16_t off)
{
    uint32_t v = 0;
    if (off == P1394_OHCI_NODE_ID)
        v = 0x80000000u | (US & 0x3f);
    else if (off == P1394_OHCI_SELF_ID_COUNT)
        v = 5u << 2;                    /* header + 2 nodes */
    p1394_rx_reg_reply(l, off, v);
    return 0;
}

static int f_pump(pinnacle_1394_t *l, unsigned timeout_ms)
{
    (void)timeout_ms;
    int n = 0;
    for (int i = 0; i < g_ninj; i++) {
        if (g_inj_reset[i])
            p1394_rx_bus_reset(l, (int)g_inj_len[i]);
        else
            p1394_rx_ar_packet(l, g_inj_rsp[i], g_inj[i], g_inj_len[i]);
        n += 1;
    }
    g_ninj = 0;
    return n;
}

/* the remote IRM answers reads and compare-swap locks of its registers */
static uint32_t *irm_reg(uint32_t off)
{
    switch (off) {
    case 0xf0000220u: return &g_irm_bw;
    case 0xf0000224u: return &g_irm_chan_hi;
    case 0xf0000228u: return &g_irm_chan_lo;
    }
    return NULL;
}

static void irm_answer(const uint32_t hdr[4], const uint8_t *payload)
{
    unsigned tcode = (hdr[0] >> 4) & 0xf, tl = (hdr[0] >> 10) & 0x3f;
    uint16_t dest = (uint16_t)(hdr[1] >> 16);
    uint32_t *reg = irm_reg(hdr[2]);
    if (dest != CTRL || !reg)
        return;
    if (tcode == P1394_TC_READ_QUADLET) {
        uint8_t *r = inj_slot(20, 1);
        put32le(r, ((uint32_t)US << 16) | (tl << 10) | (1u << 8) | (P1394_TC_READ_QUADLET_RESP << 4));
        put32le(r + 4, (uint32_t)CTRL << 16);
        put32be(r + 12, *reg);
        put32le(r + 16, (unsigned)P1394_EVT_ACK_COMPLETE << 16);
    } else if (tcode == P1394_TC_LOCK) {
        uint32_t arg = get32be(payload), data = get32be(payload + 4), old = *reg;
        if (old == arg)
            *reg = data;
        g_irm_locks++;
        uint8_t *r = inj_slot(24, 1);
        put32le(r, ((uint32_t)US << 16) | (tl << 10) | (1u << 8) | (P1394_TC_LOCK_RESP << 4));
        put32le(r + 4, (uint32_t)CTRL << 16);
        put32le(r + 12, (4u << 16) | 2u);
        put32be(r + 16, old);
        put32le(r + 20, (unsigned)P1394_EVT_ACK_COMPLETE << 16);
    }
}

static int f_at_send(pinnacle_1394_t *l, const uint32_t hdr[4], unsigned hdr_len, const uint8_t *payload,
                     unsigned plen)
{
    if (g_nsent < 64) {
        sent_t *s = &g_sent[g_nsent++];
        memset(s, 0, sizeof(*s));
        memcpy(s->hdr, hdr, hdr_len);
        s->hdr_len = hdr_len;
        if (payload && plen)
            memcpy(s->pay, payload, plen);
        s->plen = plen;
    }
    l->at_status_addr = 1;
    unsigned tcode = (hdr[0] >> 4) & 0xf;
    if (!p1394_tcode_is_response(tcode))
        irm_answer(hdr, payload);
    p1394_rx_at_status(l, p1394_tcode_is_response(tcode) ? P1394_EVT_ACK_COMPLETE : P1394_EVT_ACK_PENDING);
    return 0;
}

static uint32_t g_selfid[5];

static int f_self_ids(pinnacle_1394_t *l, const uint32_t **q, unsigned *n)
{
    (void)l;
    /* node 0: link on, contender (the IRM); node 1 (us): link on, not a contender */
    uint32_t p0 = 0x80000000u | (0u << 24) | (1u << 22) | (63u << 16) | (2u << 14) | (1u << 11) | (3u << 6) | (1u << 4) | (1u << 2);
    uint32_t p1 = 0x80000000u | (1u << 24) | (1u << 22) | (63u << 16) | (2u << 14) | (0u << 11) | (2u << 6) | (1u << 4) | (1u << 2);
    g_selfid[0] = 0x00010000u;
    g_selfid[1] = p0; g_selfid[2] = ~p0;
    g_selfid[3] = p1; g_selfid[4] = ~p1;
    *q = g_selfid;
    *n = 5;
    return 0;
}

static const p1394_transport_ops_t FAKE_OPS = {
    .name = "fake",
    .reg_write = f_reg_write,
    .reg_read_send = f_reg_read_send,
    .pump = f_pump,
    .at_send = f_at_send,
    .self_ids = f_self_ids,
};

/* --- the deck behind it ---------------------------------------------------------------------- */

static int fake_tc_of_frame(void *ctx, int64_t f, pin_tc_t *tc)
{
    (void)ctx;
    if (f < 0 || f >= 1500)
        return -1;
    tc->f = (int)(f % 25);
    tc->s = (int)(f / 25 % 60);
    tc->m = (int)(f / 25 / 60 % 60);
    tc->h = 0;
    tc->sep = ':';
    return 0;
}

static int64_t fake_frame_of_tc(void *ctx, const pin_tc_t *tc)
{
    (void)ctx;
    int64_t n = (((int64_t)tc->h * 60 + tc->m) * 60 + tc->s) * 25 + tc->f;
    return n >= 0 && n < 1500 ? n : -1;
}

static pout_avc_t g_avc;
static pout_deck_t g_deck;
static double g_now;

static int on_avc(void *user, uint16_t src, const uint8_t *cmd, unsigned len, uint8_t *resp, unsigned cap)
{
    (void)user; (void)src;
    return pout_avc_handle(&g_avc, &g_deck, g_now, cmd, len, resp, cap);
}

static int g_plug_calls, g_plug_on;
static unsigned g_plug_ch, g_plug_sp;

static void on_plug(void *user, int tx_on, unsigned channel, unsigned speed)
{
    (void)user;
    g_plug_calls++;
    g_plug_on = tx_on;
    g_plug_ch = channel;
    g_plug_sp = speed;
}

/* --- checks ------------------------------------------------------------------------------------ */

static int is_write_resp(const sent_t *s, unsigned tl, uint16_t dest, unsigned rcode)
{
    return s->hdr_len == 12 && s->plen == 0 &&
           s->hdr[0] == ((tl << 10) | (1u << 8) | (P1394_TC_WRITE_RESP << 4)) &&
           s->hdr[1] == (((uint32_t)dest << 16) | (rcode << 12)) && s->hdr[2] == 0;
}

/* an AV/C response written to dest's FCP_RESPONSE */
static int is_fcp_resp(const sent_t *s, uint16_t dest, const uint8_t *frame, unsigned len)
{
    if (s->hdr_len != 16 || s->hdr[1] != (((uint32_t)dest << 16) | 0xffffu) || s->hdr[2] != 0xf0000d00u)
        return 0;
    unsigned tcode = (s->hdr[0] >> 4) & 0xf;
    if (len == 4) {
        uint8_t b[4];
        put32le(b, s->hdr[3]);
        return tcode == P1394_TC_WRITE_QUADLET && s->plen == 0 && memcmp(b, frame, 4) == 0;
    }
    return tcode == P1394_TC_WRITE_BLOCK && s->hdr[3] == (len << 16) && s->plen == len &&
           memcmp(s->pay, frame, len) == 0;
}

static void dump(const char *what)
{
    printf("  %s: %d sent\n", what, g_nsent);
    for (int i = 0; i < g_nsent; i++)
        printf("   [%d] len %u: %08x %08x %08x %08x plen %u\n", i, g_sent[i].hdr_len, g_sent[i].hdr[0],
               g_sent[i].hdr[1], g_sent[i].hdr[2], g_sent[i].hdr[3], g_sent[i].plen);
}

static pinnacle_1394_t g_l;
static pinnacle_device_t g_dev;

static pout_tun_link_t *setup(void)
{
    memset(&g_dev, 0, sizeof(g_dev));
    p1394_init(&g_l, &g_dev);
    p1394_set_transport(&g_l, &FAKE_OPS, NULL);
    g_l.local_node = US;
    g_l.node_count = 2;
    g_nsent = 0;
    g_ninj = 0;
    g_plug_calls = 0;
    g_now = 0;

    pout_tape_ops_t ops;
    memset(&ops, 0, sizeof(ops));
    ops.frames = 1500;
    ops.fps = 25.0;
    ops.tc_of_frame = fake_tc_of_frame;
    ops.frame_of_tc = fake_frame_of_tc;
    pout_deck_init(&g_deck, &ops, NULL, 0);
    pout_avc_init(&g_avc, POUT_AVC_DV_625);

    pout_tun_link_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.max_packet = 488;
    cfg.speed = 2;
    cfg.avc = on_avc;
    cfg.plug = on_plug;
    pout_tun_link_t *k = NULL;
    CHECK(pout_tun_link_create(&k, &g_l, &cfg) == 0 && k, "create");
    CHECK(g_l.req_fn != NULL, "request handler installed");
    return k;
}

static void test_avc(void)
{
    pout_tun_link_t *k = setup();

    /* TRANSPORT STATE status as a quadlet write, acked pending */
    static const uint8_t state_cmd[4] = { 0x01, 0x20, 0xd0, 0x7f };
    inj_write_quadlet(CTRL, 5, 0xf0000b00u, state_cmd, P1394_EVT_ACK_PENDING);
    CHECK(pout_tun_link_pump(k, 0) == 2, "two items: write response, FCP frame");
    static const uint8_t stopped[4] = { 0x0c, 0x20, 0xc4, 0x60 };
    CHECK(g_nsent == 2, "write response + AV/C response");
    CHECK(is_write_resp(&g_sent[0], 5, CTRL, 0), "write response: tcode 2, rt 1, tl 5, rcode complete, to the controller");
    CHECK(is_fcp_resp(&g_sent[1], CTRL, stopped, 4), "AV/C response 0c 20 c4 60 (WIND stop, stable) to FCP_RESPONSE");
    unsigned tl_resp = (g_sent[1].hdr[0] >> 10) & 0x3f;
    CHECK(tl_resp >= 2 && tl_resp <= 63 && ((g_sent[1].hdr[0] >> 8) & 3) == 0, "our tlabel from the core's rotation");
    if (g_failures)
        dump("state");

    /* PLAY as a block write of 4 bytes, acked complete: no write response owed */
    g_nsent = 0;
    static const uint8_t play_cmd[4] = { 0x00, 0x20, 0xc3, 0x75 };
    inj_write_block(CTRL, 6, 0xf0000b00u, play_cmd, 4, P1394_EVT_ACK_COMPLETE);
    CHECK(pout_tun_link_pump(k, 0) == 1, "one item: the FCP frame");
    static const uint8_t accepted[4] = { 0x09, 0x20, 0xc3, 0x75 };
    CHECK(g_nsent == 1 && is_fcp_resp(&g_sent[0], CTRL, accepted, 4), "PLAY accepted, echoed");
    CHECK(pout_deck_state(&g_deck, 0.1) == POUT_DECK_PLAY, "the deck plays");

    /* TIME CODE status (8 bytes): the response goes as a block write */
    g_nsent = 0;
    pout_deck_stop(&g_deck, 1.0);
    g_now = 2.0;
    static const uint8_t tc_cmd[8] = { 0x01, 0x20, 0x51, 0x71, 0xff, 0xff, 0xff, 0xff };
    inj_write_block(CTRL, 7, 0xf0000b00u, tc_cmd, 8, P1394_EVT_ACK_PENDING);
    CHECK(pout_tun_link_pump(k, 0) == 2, "two items");
    CHECK(g_nsent == 2 && is_write_resp(&g_sent[0], 7, CTRL, 0), "write response first");
    CHECK(g_nsent == 2 && g_sent[1].plen == 8 && g_sent[1].pay[0] == 0x0c && g_sent[1].pay[2] == 0x51 &&
              g_sent[1].pay[3] == 0x71 && g_sent[1].hdr[3] == (8u << 16) &&
              ((g_sent[1].hdr[0] >> 4) & 0xf) == P1394_TC_WRITE_BLOCK && g_sent[1].hdr[2] == 0xf0000d00u &&
              g_sent[1].hdr[1] == (((uint32_t)CTRL << 16) | 0xffffu),
          "TIME CODE answered stable, as a block write to 0xfffff0000d00 of the controller");

    /* a later response (after INTERIM) from the caller's loop */
    g_nsent = 0;
    static const uint8_t changed[4] = { 0x0d, 0x20, 0xd0, 0x7f };
    CHECK(pout_tun_link_send_fcp(k, CTRL, changed, 4) == 0 && g_nsent == 1 && is_fcp_resp(&g_sent[0], CTRL, changed, 4),
          "send_fcp sends at once outside the handler");
    static const uint8_t long8[8] = { 0x0d, 0x20, 0x51, 0x71, 0, 0, 0, 0 };
    CHECK(pout_tun_link_send_fcp(k, CTRL, long8, 8) == 0 && g_nsent == 2 && is_fcp_resp(&g_sent[1], CTRL, long8, 8),
          "8 bytes: block write");

    /* a write elsewhere: address error */
    g_nsent = 0;
    inj_write_quadlet(CTRL, 9, 0xf0001000u, state_cmd, P1394_EVT_ACK_PENDING);
    pout_tun_link_pump(k, 0);
    CHECK(g_nsent == 1 && is_write_resp(&g_sent[0], 9, CTRL, 7), "write to an unknown address: rcode address_error");

    pout_tun_link_stats_t st;
    pout_tun_link_stats(k, &st);
    CHECK(st.fcp_commands == 3 && st.lat_count == 3, "three AV/C commands, three latencies");
    CHECK(st.fcp_responses == 5, "five FCP responses sent (three answers + two send_fcp)");
    CHECK(st.responses_sent == 3 && st.writes == 4 && st.requests == 4, "write responses / requests");
    CHECK(st.submit_failures == 0 && st.queue_dropped == 0 && st.lat_over_budget == 0, "no failures");
    CHECK(st.lat_max_ms < 100, "latency measured (fake transport: ~0 ms)");
    pout_tun_link_destroy(k);
    CHECK(g_l.req_fn == NULL, "handler removed");
    printf("ok: AV/C over the target link\n");
}

static void test_plugs(void)
{
    pout_tun_link_t *k = setup();
    const pout_csr_t *c = pout_tun_link_csr(k);
    uint32_t opcr0 = c->opcr;
    CHECK(opcr0 == 0x803f807au, "oPCR: online, channel 63, S400, payload 122");

    /* oMPR read */
    inj_read_quadlet(CTRL, 10, 0xf0000900u);
    pout_tun_link_pump(k, 0);
    CHECK(g_nsent == 1 && g_sent[0].hdr_len == 16 &&
              g_sent[0].hdr[0] == ((10u << 10) | (1u << 8) | (P1394_TC_READ_QUADLET_RESP << 4)) &&
              g_sent[0].hdr[1] == ((uint32_t)CTRL << 16) && g_sent[0].hdr[2] == 0,
          "quadlet read response header");
    uint8_t b[4];
    put32le(b, g_sent[0].hdr[3]);
    CHECK(get32be(b) == 0xbf000001u, "oMPR: S400, base 63, one plug (wire order in q3)");

    /* point-to-point connection on channel 5 */
    g_nsent = 0;
    uint32_t want = (opcr0 & ~0x003f0000u) | (5u << 16) | (1u << 24);
    inj_lock(CTRL, 11, 0xf0000904u, opcr0, want);
    pout_tun_link_pump(k, 0);
    CHECK(g_nsent == 1 && g_sent[0].hdr_len == 16 &&
              g_sent[0].hdr[0] == ((11u << 10) | (1u << 8) | (P1394_TC_LOCK_RESP << 4)) &&
              g_sent[0].hdr[1] == ((uint32_t)CTRL << 16) && g_sent[0].hdr[3] == ((4u << 16) | 2u),
          "lock response header: tcode b, tl 11, complete, 4 bytes, compare_swap");
    CHECK(g_sent[0].plen == 4 && get32be(g_sent[0].pay) == opcr0, "lock response carries the old value");
    CHECK(g_plug_calls == 1 && g_plug_on == 1 && g_plug_ch == 5 && g_plug_sp == 2, "plug callback: on, channel 5, S400");
    unsigned ch, sp;
    CHECK(pout_tun_link_tx(k, &ch, &sp) == 1 && ch == 5 && sp == 2, "tx on");

    /* a lock with a stale arg: no change, old value returned, no callback */
    g_nsent = 0;
    inj_lock(CTRL, 12, 0xf0000904u, opcr0, opcr0);
    pout_tun_link_pump(k, 0);
    CHECK(g_nsent == 1 && get32be(g_sent[0].pay) == want && g_plug_calls == 1, "failed compare: current value back");

    /* a request and a bus reset in the same pump: the response belongs to the old generation */
    g_nsent = 0;
    inj_read_quadlet(CTRL, 13, 0xf0000904u);
    inj_reset(7);
    pout_tun_link_pump(k, 0);
    CHECK(pout_tun_link_bus_resets(k) == 1, "reset counted");
    CHECK(g_nsent == 0, "the response owed before the reset is not sent");
    CHECK(g_plug_calls == 2 && g_plug_on == 0, "plug callback: off after the reset");
    CHECK(pout_tun_link_tx(k, NULL, NULL) == 0 && pout_tun_link_csr(k)->opcr == opcr0, "plugs back to initial");

    /* the controller connects again after the reset */
    inj_lock(CTRL, 14, 0xf0000904u, opcr0, want);
    pout_tun_link_pump(k, 0);
    CHECK(g_nsent == 1 && get32be(g_sent[0].pay) == opcr0 && g_plug_calls == 3 && g_plug_on == 1, "reconnected");
    /* disconnect */
    inj_lock(CTRL, 15, 0xf0000904u, want, opcr0);
    pout_tun_link_pump(k, 0);
    CHECK(g_plug_calls == 4 && g_plug_on == 0, "disconnect: plug callback off");

    CHECK(pout_tun_link_rescan(k) == 0 && g_l.local_node == US, "rescan reads the topology");

    pout_tun_link_stats_t st;
    pout_tun_link_stats(k, &st);
    CHECK(st.locks == 4 && st.reads == 2 && st.stale_dropped == 1 && st.bus_resets == 1, "counters");
    pout_tun_link_destroy(k);
    printf("ok: plug registers, locks, bus reset\n");
}

static void test_local_connect(void)
{
    pout_tun_link_t *k = setup();
    unsigned ch;
    CHECK(pout_tun_link_local_connect(k, 63, 1) == 63 && g_nsent == 0, "broadcast channel: no IRM traffic");
    CHECK(pout_tun_link_tx(k, &ch, NULL) == 1 && ch == 63, "tx on 63");
    CHECK(pout_tun_link_local_connect(k, 0, 0) == 0 && pout_tun_link_tx(k, NULL, NULL) == 0, "off");

    g_irm_chan_hi = 0xffffffffu;
    g_irm_chan_lo = 0xfffffffeu;
    g_irm_bw = 4915;
    g_irm_locks = 0;
    CHECK(pout_tun_link_bandwidth_units(488, 2) == 1012, "DV at S400: 1012 units");
    CHECK(pout_tun_link_local_connect(k, 5, 1) == 5, "channel 5 allocated");
    CHECK(g_irm_chan_hi == (0xffffffffu & ~(0x80000000u >> 5)) && g_irm_bw == 4915 - 1012, "IRM: channel 5 and 1012 units taken");
    CHECK(((g_sent[0].hdr[1] >> 16) & 0xffff) == CTRL, "the IRM (from the self-IDs) is node 0");
    CHECK(pout_tun_link_tx(k, &ch, NULL) == 1 && ch == 5, "tx on 5");
    CHECK(pout_tun_link_local_connect(k, 5, 0) == 0, "off");
    CHECK(g_irm_chan_hi == 0xffffffffu && g_irm_bw == 4915, "IRM: given back");

    g_irm_chan_hi = 0xffffffffu & ~(0x80000000u >> 5);
    CHECK(pout_tun_link_local_connect(k, 5, 1) == -1 && pout_tun_link_tx(k, NULL, NULL) == 0, "channel taken: fails");
    pout_tun_link_destroy(k);
    printf("ok: local connection, IRM\n");
}

int main(void)
{
    test_avc();
    test_plugs();
    test_local_connect();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("all ok\n");
    return 0;
}
