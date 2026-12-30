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

/* The tunnel transport (p1394_transport_tunnel.c) against the OHCI / dv-image model
 * (p1394_ohci_model.c), no device: link bring-up from cold (PCI set-up, soft reset, LPS, config ROM,
 * AR contexts, link enable, PHY, bus reset, topology), self-ID parsing, a config ROM read and the
 * camera's identity (quadlet read request / response), plug locks, AV/C with the owed write
 * response on the AT response context, async AV/C, a bus reset between a request and its response,
 * AR buffers that wrap and are given back, a lost event record, the self-ID header written last,
 * and the same bring-up over the I2C entry protocol. Also the generic helpers (self-ID parser, AR
 * record lengths).
 *
 * Phase 3 additions for the dvout image (docs/reference/fpga-dv.md#the-dvout-image): the configurable
 * image identity, the I2C event drain (records split across reads, empty-FIFO pads, a record committed
 * during a read, a pop-count gap after a failed read, a bad header), the RAM-write batching, and the IT
 * control: dvout registers 60-63, the exact OHCI register sequence of p1394_tunnel_it_start / _stop
 * (cycleMatch, late start, a dead context) and p1394_tunnel_it_status. The IT and drain tests use a
 * small mock (K): OHCI registers behind the tunnel entries, a 256-byte I2C register file and a drain
 * FIFO with a pop count. Also marvin_hw_1394's AV/C response matching and marvin_hw_cfg's reply matching. */

#include "p1394_ohci_model.h"
#include "p1394_transport_tunnel.h"
#include "marvin_hw_1394.h"
#include "marvin_hw_cfg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond, ...)                                                          \
    do {                                                                          \
        if (!(cond)) {                                                            \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                  \
            fprintf(stderr, __VA_ARGS__);                                         \
            fprintf(stderr, "\n");                                                \
            exit(1);                                                              \
        }                                                                         \
    } while (0)

#define CAMERA 0xffc0u

static p1394_ohci_model_t M;
static p1394_tunnel_t T;
static marvin_hw_device_t DEV;

static void setup(marvin_hw_1394_t *l, const p1394_tunnel_config_t *cfg)
{
    p1394_ohci_model_init(&M, cfg);
    memset(&DEV, 0, sizeof(DEV));
    DEV.have_guid = 1;
    DEV.guid_hi = 0x0e733500u;
    DEV.guid_lo = 0x128d3000u;
    p1394_init(l, &DEV);
    p1394_tunnel_io_t io = { .entry = p1394_ohci_entry, .poll = p1394_ohci_poll, .reg_read = p1394_ohci_reg_read,
                             .user = &M, .reg_write = p1394_ohci_reg_write };
    p1394_tunnel_attach(l, &T, &io, cfg);
}

/* --- helpers --------------------------------------------------------------------------------- */

static uint32_t sid0(unsigned phy, int link, unsigned gap, int c, unsigned p0, unsigned p1, unsigned p2)
{
    return 0x80000000u | (phy << 24) | ((unsigned)link << 22) | (gap << 16) | (2u << 14) |
           ((unsigned)c << 11) | (p0 << 6) | (p1 << 4) | (p2 << 2);
}

static void test_selfid_parse(void)
{
    p1394_selfids_t s;
    uint32_t q[16];
    unsigned n = 0;
    q[n++] = 0x00050000u;                                          /* generation 5 */
    uint32_t p[3] = { sid0(0, 1, 63, 0, 2, 1, 1), sid0(1, 0, 63, 0, 2, 3, 1), sid0(2, 1, 63, 1, 3, 3, 0) };
    for (int i = 0; i < 3; i++) {
        q[n++] = p[i];
        q[n++] = ~p[i];
    }
    CHECK(p1394_selfid_parse(q, n, &s) == 0, "three nodes parse");
    CHECK(s.generation == 5 && s.node_count == 3 && s.root == 2, "count, root");
    CHECK(s.irm == 2 && s.gap_count == 63 && s.consistent_gap, "IRM = highest contender with link on");
    CHECK(s.node[0].ports[0] == 2 && s.node[2].ports[1] == 3 && s.node[1].link_active == 0, "fields");

    /* an extended packet (#1, n = 0) for node 1: ports 3.. */
    uint32_t ext = 0x80000000u | (1u << 24) | 0x00800000u | (0u << 20) | (3u << 16) | (2u << 14);
    uint32_t q2[16];
    unsigned m = 0;
    q2[m++] = 0x00060000u;
    q2[m++] = p[0]; q2[m++] = ~p[0];
    q2[m++] = p[1]; q2[m++] = ~p[1];
    q2[m++] = ext;  q2[m++] = ~ext;
    q2[m++] = p[2]; q2[m++] = ~p[2];
    CHECK(p1394_selfid_parse(q2, m, &s) == 0 && s.node_count == 3, "an extended packet is not a node");
    CHECK(s.node[1].ports[3] == 3 && s.node[1].ports[4] == 2 && s.node[1].nports == 11, "its ports");

    q[4] ^= 1;                                                     /* a broken inverse */
    CHECK(p1394_selfid_parse(q, n, &s) != 0 && s.errors >= 1, "an inverse mismatch is an error");
    q[4] ^= 1;
    q[3] = sid0(2, 1, 63, 0, 2, 1, 1);                             /* phy 2 where 1 should be */
    q[4] = ~q[3];
    CHECK(p1394_selfid_parse(q, n, &s) != 0, "phy_IDs out of order");
    CHECK(p1394_selfid_parse(q, 1, &s) != 0, "no packets");
    printf("ok: self-ID parsing\n");
}

static void test_ar_len(void)
{
    CHECK(p1394_ar_record_len(P1394_TC_READ_QUADLET << 4, 0) == 16, "quadlet read request");
    CHECK(p1394_ar_record_len(P1394_TC_WRITE_RESP << 4, 0) == 16, "write response");
    CHECK(p1394_ar_record_len(P1394_TC_READ_QUADLET_RESP << 4, 0) == 20, "quadlet read response");
    CHECK(p1394_ar_record_len(P1394_TC_WRITE_BLOCK << 4, 5u << 16) == 16 + 8 + 4, "block, padded");
    CHECK(p1394_ar_record_len(P1394_TC_PHY << 4, 0) == 16, "PHY / bus-reset packet");
    CHECK(p1394_ar_record_len(0x8u << 4, 0) == 0, "cycle start never comes");
    CHECK(p1394_tcode_is_response(P1394_TC_WRITE_RESP) && !p1394_tcode_is_response(P1394_TC_LOCK), "kinds");
    printf("ok: AR record lengths\n");
}

/* --- link bring-up ---------------------------------------------------------------------------- */

static void test_link_up(void)
{
    static marvin_hw_1394_t l;
    setup(&l, NULL);
    CHECK(p1394_link_init(&l) == 0, "link init");
    CHECK(M.command == 6 && M.bar0 == T.cfg.bar0, "PCI: memory + bus master, BAR0");
    CHECK(M.latency_timer == 0, "FW3226 latency timer 0");
    CHECK((M.ctl & (MARVIN_PCI_CTL_ENABLE | MARVIN_PCI_CTL_PARK | MARVIN_PCI_CTL_TARGET)) == 7, "layer, GNT# parked, target");
    CHECK(M.int_mask == (T.cfg.int_mask | P1394_INT_MASTER_ENABLE) && T.int_armed,
          "IntMask: the events without a DMA write of their own, masterIntEnable");
    CHECK(!(M.int_mask & (P1394_INT_BUS_RESET | P1394_INT_SELF_ID_COMPLETE)), "bus reset / self-IDs never masked in");
    CHECK(p1394_ohci_inta_n(&M), "INTA# high after the bring-up");
    CHECK((M.hc & (P1394_HC_LPS | P1394_HC_LINK_ENABLE | P1394_HC_BIB_VALID)) ==
          (P1394_HC_LPS | P1394_HC_LINK_ENABLE | P1394_HC_BIB_VALID), "LPS, linkEnable, BIBimageValid");
    CHECK(!(M.hc & P1394_HC_NO_BYTE_SWAP), "payloads in wire order");
    CHECK((M.link_ctl & P1394_LC_RCV_SELF_ID) && (M.ctx[2].ctl & P1394_CTX_RUN) && (M.ctx[3].ctl & P1394_CTX_RUN),
          "self-IDs on, both AR contexts run");
    CHECK(M.selfid_buf == T.cfg.tgt_base + 0x20000u + T.cfg.selfid_off, "self-ID buffer in region 2");
    CHECK(l.local_node == 0xffc1 && l.node_count == 2, "node 1 of 2");
    CHECK(l.bus_resets == 1 && l.bus_generation == (int)M.gen, "the reset was seen");
    CHECK(!(M.int_event & P1394_INT_BUS_RESET), "busReset cleared");
    CHECK(M.phy[4] == 0xc0 && M.phy[7] == 2 && M.phy[8] == 1, "PHY: link active + contender, ports disabled");
    CHECK(M.dma_aborts == 0 && M.master_aborts == 0, "no aborts on either side");

    /* the GUID in the vendor driver's order (halves swapped against IEEE) through PCI config 70/74
     * (the stash 0e733500 128d3000 is the EUI-64 least significant byte first; OUI 00308d) */
    uint32_t gh, gl;
    p1394_tunnel_guid(&DEV, &gh, &gl);
    CHECK(gh == 0x0035730eu && gl == 0x00308d12u, "vendor driver order (IEEE halves swapped)");
    CHECK(M.cfg_guid[0] == gh && M.cfg_guid[1] == gl && !T.guid_locked, "config 70/74 written");
    CHECK(T.guid_hi == gh && T.guid_lo == gl, "the GUID published");

    /* the config ROM as the camera reads it */
    uint32_t rom[P1394_ROM_WORDS];
    p1394_config_rom_build(rom, gh, gl, 0);
    for (unsigned i = 0; i < P1394_ROM_WORDS; i++) {
        uint32_t v = 0;
        CHECK(p1394_ohci_remote_read_rom(&M, i, &v) == 0, "ROM readable");
        CHECK(v == rom[i], "our ROM, word by word");
    }
    CHECK(M.rom_map == T.cfg.tgt_base + 0x10000u + T.cfg.rom_off, "ConfigROMmap in region 1");

    /* the self-IDs themselves */
    const uint32_t *q;
    unsigned n;
    p1394_selfids_t s;
    CHECK(p1394_tunnel_ops.self_ids(&l, &q, &n) == 0 && n == 5, "five self-ID quadlets");
    CHECK(p1394_selfid_parse(q, n, &s) == 0 && s.root == 1 && s.irm == 1, "we are root and IRM");
    printf("ok: link bring-up (%lu entries: %lu config, %lu memory, %lu RAM)\n", M.entries, M.cfg_cycles,
           M.mem_cycles, M.ram_writes);
}

/* --- transactions ------------------------------------------------------------------------------ */

static void test_transactions(void)
{
    static marvin_hw_1394_t l;
    uint32_t v = 0;
    setup(&l, NULL);
    CHECK(p1394_link_init(&l) == 0, "link init");

    CHECK(p1394_read_quadlet(&l, CAMERA, P1394_CSR_CONFIG_ROM, &v) == 0 && v == 0x04040000u,
          "config ROM quadlet 0 of the camera");
    CHECK(p1394_read_quadlet(&l, CAMERA, P1394_CSR_CONFIG_ROM + 12, &v) == 0 && v == 0x00008500u, "GUID hi");
    uint16_t node = 0;
    uint32_t ompr = 0;
    CHECK(p1394_find_camera(&l, &node, &ompr) == 0 && node == CAMERA && ompr == 0x80ff003fu, "the camera's oMPR");
    uint32_t vid = 0, mid = 0;
    char vn[32], mn[32];
    CHECK(p1394_read_identity(&l, CAMERA, &vid, &mid, vn, sizeof vn, mn, sizeof mn) == 0, "identity");
    CHECK(vid == 0x85 && mid == 0x123 && strcmp(vn, "Canon") == 0, "vendor, model, name");

    /* locks (AT payload path: OUTPUT_MORE-Immediate + OUTPUT_LAST) */
    uint32_t pcr = 0;
    CHECK(p1394_connect(&l, CAMERA, &pcr) == 0 && ((pcr >> 24) & 0x3f) == 1, "connect");
    CHECK(((M.cam_pcr[1] >> 24) & 0x3f) == 1, "the camera's oPCR counts us");
    CHECK(p1394_disconnect(&l, CAMERA, &pcr) == 0 && ((M.cam_pcr[1] >> 24) & 0x3f) == 0, "disconnect");

    /* after a bus reset (review S4): the source found by its GUID, a count the reset cleared
     * re-established, a kept one left alone, a wrong GUID = gone, never a decrement from 0 */
    {
        uint32_t ghi = 0, glo = 0;
        CHECK(p1394_node_guid(&l, CAMERA, &ghi, &glo) == 0 && ghi == 0x00008500u, "the source's GUID");
        CHECK(p1394_connect(&l, CAMERA, &pcr) == 0, "connect again");
        M.cam_pcr[1] &= ~(0x3fu << 24);                 /* the reset cleared the count */
        uint16_t nd = CAMERA;
        int kept = -1;
        CHECK(p1394_restore_connection(&l, 1, ghi, glo, &nd, &pcr, &kept) == 0 && nd == CAMERA && kept == 0 &&
                  ((M.cam_pcr[1] >> 24) & 0x3f) == 1,
              "restore: count 0 -> 1");
        CHECK(p1394_restore_connection(&l, 1, ghi, glo, &nd, &pcr, &kept) == 0 && kept == 1 &&
                  ((M.cam_pcr[1] >> 24) & 0x3f) == 1,
              "restore: a kept count is not counted twice");
        CHECK(p1394_restore_connection(&l, 1, ghi, glo ^ 1u, &nd, &pcr, &kept) == -1, "restore: wrong GUID = gone");
        CHECK(p1394_disconnect(&l, CAMERA, &pcr) == 0 && ((M.cam_pcr[1] >> 24) & 0x3f) == 0, "release");
        CHECK(p1394_disconnect(&l, CAMERA, &pcr) != 0 && ((M.cam_pcr[1] >> 24) & 0x3f) == 0, "no decrement from 0");
    }

    /* AV/C: the response is a block write to us acked pending: a write response is owed and goes
     * out on the AT response context */
    unsigned long rsp0 = M.at_packets[1];
    uint8_t r[64];
    const uint8_t st[4] = { 0x01, 0x20, 0xd0, 0x7f };
    const uint8_t tc[8] = { 0x01, 0x20, 0x51, 0x71, 0xff, 0xff, 0xff, 0xff };
    CHECK(p1394_avc(&l, CAMERA, st, 4, r, sizeof r, 1000) == 4 && r[0] == 0x0c, "AV/C quadlet");
    CHECK(p1394_avc(&l, CAMERA, tc, 8, r, sizeof r, 1000) == 8 && r[0] == 0x0c && r[3] == 0x71, "AV/C block");
    CHECK(l.n_owed == 0 && M.at_packets[1] >= rsp0 + 2, "write responses sent on AT response");
    CHECK(l.owed_answered >= 2 && l.owed_max_ms < 1000, "write-response latency counted (review S5)");

    /* async AV/C (the streaming path) */
    const uint8_t play[4] = { 0x00, 0x20, 0xc3, 0x75 };
    CHECK(p1394_avc_begin(&l, CAMERA, play, 4) == 0, "begin");
    int rl = 0;
    for (int i = 0; i < 100 && rl == 0; i++) {
        p1394_pump(&l, 1);
        rl = p1394_avc_poll(&l, r, sizeof r);
    }
    CHECK(rl == 4 && r[0] == 0x09, "async AV/C accepted");
    for (int i = 0; i < 10 && (l.n_owed || l.at_async); i++) {
        p1394_pump(&l, 1);
        p1394_async_service(&l);
    }
    CHECK(l.n_owed == 0 && l.at_async == 0, "owed write response done");
    CHECK(l.owed_answered >= 3, "the async path counts its write response too");

    /* a node that is not there */
    CHECK(p1394_read_quadlet(&l, 0xffc5, P1394_CSR_CONFIG_ROM, &v) != 0, "no ack from a missing node");
    CHECK(M.dma_aborts == 0 && T.ar[0].errors == 0 && T.ar[1].errors == 0, "clean");
    printf("ok: quadlet reads, identity, locks, AV/C (%lu AR responses)\n", T.ar[1].packets);
}

/* One async AV/C command, driven as the read loop does; its p1394_avc_poll() result. */
static int async_avc(marvin_hw_1394_t *l, const uint8_t *cmd, unsigned len, uint8_t *r, unsigned cap)
{
    if (p1394_avc_begin(l, CAMERA, cmd, len) != 0)
        return -1;
    int rl = 0;
    unsigned long long t0 = p1394_now_ms();
    while (rl == 0 && p1394_now_ms() - t0 < 6000) {
        p1394_pump(l, 1);
        rl = p1394_avc_poll(l, r, cap);
    }
    return rl;
}

/* A camera that is busy after our write responses, as a Samsung camcorder is (docs/reference/deck-control.md
 * "Busy camcorders"): nothing may get lost, and what does fail must say why. */
static void test_busy_camera(void)
{
    static marvin_hw_1394_t l;
    const uint8_t st[4] = { 0x01, 0x20, 0xd0, 0x7f }, play[4] = { 0x00, 0x20, 0xc3, 0x75 };
    uint8_t r[64];
    uint32_t v = 0, old = 0;
    setup(&l, NULL);
    CHECK(p1394_link_init(&l) == 0, "link init");

    /* the first command waits for the bus to settle after the reset */
    CHECK(l.reset_ms != 0, "the reset's time is kept");
    CHECK(async_avc(&l, st, 4, r, sizeof r) == 4, "first command");
    CHECK(M.fcp_first_ms >= l.reset_ms + P1394_RESET_SETTLE_MS, "not before P1394_RESET_SETTLE_MS");

    /* requests say retry_X; a command keeps its distance to a read / lock */
    CHECK(p1394_read_quadlet(&l, CAMERA, P1394_CSR_CONFIG_ROM, &v) == 0 && (M.last_req_q0 >> 8 & 3) == 1, "read: rt 1");
    CHECK(p1394_compare_swap(&l, CAMERA, 0xf0000904u, 0, 0, &old) == 0 && (M.last_req_q0 >> 8 & 3) == 1, "lock: rt 1");
    M.fcp_first_ms = 0;
    CHECK(async_avc(&l, st, 4, r, sizeof r) == 4 && M.fcp_first_ms >= l.req_done_ms + P1394_REQ_SETTLE_MS,
          "async: not right after a lock");
    CHECK((M.last_fcp_q0 >> 8 & 3) == 1, "FCP command: rt 1");
    CHECK(p1394_read_quadlet(&l, CAMERA, P1394_CSR_CONFIG_ROM, &v) == 0, "read");
    M.fcp_first_ms = 0;
    CHECK(p1394_avc(&l, CAMERA, st, 4, r, sizeof r, 1000) == 4 && M.fcp_first_ms >= l.req_done_ms + P1394_REQ_SETTLE_MS,
          "blocking: not right after a read");

    /* busy for 250 ms after each write response: every command arrives, resent as the same packet and paced */
    M.busy_after_resp_ms = 250;
    M.fcp_taken = M.busy_acks = M.fcp_labels = 0;
    for (int i = 0; i < 4; i++)
        CHECK(async_avc(&l, i & 1 ? play : st, 4, r, sizeof r) == 4, "async command %d", i);
    CHECK(M.fcp_taken == 4 && M.fcp_labels <= 4, "4 commands taken once each, a label per command");
    CHECK(M.busy_acks >= 3 && M.busy_acks <= 3 * (250 / P1394_BUSY_PAUSE_MS + 2), "resent with pauses (%lu)", M.busy_acks);
    M.fcp_taken = 0;
    for (int i = 0; i < 3; i++)
        CHECK(p1394_avc(&l, CAMERA, st, 4, r, sizeof r, 1000) == 4 && l.avc_fail == 0, "blocking command %d", i);
    CHECK(M.fcp_taken == 3, "3 more");
    M.busy_after_resp_ms = 0;

    /* busy until we answer an FCP response of its own: the answer goes out between the resends */
    for (int k = 0; k < 2; k++) {
        const uint8_t late[4] = { 0x0c, 0x20, 0xc4, 0x60 };
        while (l.n_owed || l.at_async) {
            p1394_pump(&l, 1);
            p1394_async_service(&l);
        }
        M.busy_until_resp = 1;
        M.pend[M.npend].kind = CAM_FCP_RESP;
        memcpy(M.pend[M.npend].frame, late, 4);
        M.pend[M.npend++].flen = 4;
        CHECK((k ? p1394_avc(&l, CAMERA, play, 4, r, sizeof r, 1000) : async_avc(&l, play, 4, r, sizeof r)) == 4 &&
              r[0] == 0x09, "%s: the write response is not held up", k ? "blocking" : "async");
    }

    /* never free: fails after the window as "busy", and the next command works again */
    M.busy_until_ms = p1394_now_ms() + 3000;
    unsigned long long t0 = p1394_now_ms();
    M.fcp_taken = 0;
    CHECK(async_avc(&l, play, 4, r, sizeof r) == -1 && l.avc_fail == P1394_AVC_FAIL_BUSY && M.fcp_taken == 0,
          "async: not delivered, busy");
    unsigned long long dt = p1394_now_ms() - t0;
    CHECK(dt >= P1394_BUSY_WINDOW_MS && dt < P1394_BUSY_WINDOW_MS + 500, "after the window (%llu ms)", dt);
    CHECK(p1394_avc(&l, CAMERA, play, 4, r, sizeof r, 1000) == -1 && l.avc_fail == P1394_AVC_FAIL_BUSY, "blocking: busy");
    M.busy_until_ms = 0;
    CHECK(async_avc(&l, play, 4, r, sizeof r) == 4 && l.avc_fail == 0, "and works again");

    /* taken but not answered; a node that is not there */
    M.mute_fcp = 1;
    CHECK(p1394_avc(&l, CAMERA, play, 4, r, sizeof r, 100) == -1 && l.avc_fail == P1394_AVC_FAIL_NO_RESPONSE, "no response");
    M.mute_fcp = 0;
    CHECK(p1394_avc(&l, 0xffc5, play, 4, r, sizeof r, 100) == -1 && l.avc_fail == P1394_AVC_FAIL_NOT_SENT, "no such node");

    /* a busied write response is sent again, but not past the split timeout */
    M.busy_resps = 1;
    M.resp_taken = 0;
    CHECK(async_avc(&l, st, 4, r, sizeof r) == 4, "command");
    for (int i = 0; i < 2; i++) {
        t0 = p1394_now_ms();
        while ((l.n_owed || l.at_async) && p1394_now_ms() - t0 < 1000) {
            p1394_pump(&l, 1);
            p1394_async_service(&l);
        }
        CHECK(l.n_owed == 0, "nothing owed any more");
        CHECK(M.resp_taken == (i ? 0u : 1u), "write response %s", i ? "given up" : "resent");
        if (!i) {
            M.busy_resps = 1000;
            M.resp_taken = 0;
            CHECK(async_avc(&l, st, 4, r, sizeof r) == 4, "command");
        }
    }
    M.busy_resps = 0;
    printf("ok: a busy camera (paced resends, settle times, failure reasons)\n");
}

static void test_bus_reset_mid_transaction(void)
{
    static marvin_hw_1394_t l;
    uint32_t v = 0;
    setup(&l, NULL);
    CHECK(p1394_link_init(&l) == 0, "link init");
    unsigned resets = l.bus_resets;

    M.reset_instead_of_response = 1;
    unsigned long long t0 = p1394_now_ms();
    CHECK(p1394_read_quadlet(&l, CAMERA, P1394_CSR_CONFIG_ROM, &v) != 0, "the read fails");
    unsigned long long dt = p1394_now_ms() - t0;
    CHECK(l.bus_resets == resets + 1, "the reset is reported");
    CHECK(dt < 150, "at once, not after the response timeout");
    CHECK(T.reset_pending, "busReset still to be cleared");

    /* the next transaction clears busReset first (else the HC would flush it) */
    CHECK(p1394_read_topology(&l) == 0 && l.node_count == 2, "topology again");
    CHECK(p1394_read_quadlet(&l, CAMERA, P1394_CSR_CONFIG_ROM, &v) == 0 && v == 0x04040000u, "reads again");
    CHECK(M.at_flushed == 0, "nothing was flushed");

    /* without clearing it (the transport's rule broken on purpose) the HC flushes */
    p1394_ohci_bus_reset(&M);
    T.reset_pending = 0;
    while (p1394_pump(&l, 1) > 0)
        ;
    CHECK(l.bus_resets == resets + 2, "a reset from the other side is reported too");
    T.reset_pending = 0;   /* the event set it again: break the rule once more */
    CHECK(p1394_read_quadlet(&l, CAMERA, P1394_CSR_CONFIG_ROM, &v) != 0 && M.at_flushed == 1,
          "an AT packet during busReset is flushed");
    printf("ok: bus reset between request and response (failed after %llu ms)\n", dt);
}

static void test_ar_wrap(void)
{
    static marvin_hw_1394_t l;
    p1394_tunnel_config_t cfg;
    p1394_tunnel_config_default(&cfg);
    cfg.ar_buf_size = 64;       /* 3 responses per buffer: packets cross buffers, buffers come back */
    setup(&l, &cfg);
    CHECK(p1394_link_init(&l) == 0, "link init");
    for (int i = 0; i < 40; i++) {
        uint32_t v = 0;
        CHECK(p1394_read_quadlet(&l, CAMERA, P1394_CSR_CONFIG_ROM + 4u * (unsigned)(i % 5), &v) == 0, "read");
        CHECK(v == M.cam_rom[i % 5], "value");
    }
    CHECK(M.ar_overruns == 0 && T.ar[1].errors == 0 && T.ar[1].packets == 40, "every buffer was given back");
    printf("ok: AR buffers wrap and are re-armed\n");
}

static void test_event_loss(void)
{
    static marvin_hw_1394_t l;
    uint32_t v = 0;
    setup(&l, NULL);
    CHECK(p1394_link_init(&l) == 0, "link init");
    /* the response's events: xferStatus of the request first (poll 1), then on the next poll the
     * five AR quadlets and the descriptor writeback; lose the second AR quadlet */
    CHECK(p1394_read_quadlet(&l, CAMERA, P1394_CSR_CONFIG_ROM, &v) == 0, "a read first");
    M.drop_event_at = 3;  /* counted over the records of the polls that follow: status, q0, q1 */
    CHECK(p1394_read_quadlet(&l, CAMERA, P1394_CSR_CONFIG_ROM, &v) != 0, "the damaged response is lost");
    CHECK(T.ar[1].packets == 1, "nothing half-parsed");
    CHECK(p1394_read_quadlet(&l, CAMERA, P1394_CSR_CONFIG_ROM + 4, &v) == 0 && v == 0x31333934u,
          "resynchronised at the next packet boundary");
    CHECK(T.events_type3_dropped > 0, "type 3 records after the loss were dropped until a type 2");

    /* a type 3 straight after a loss (before any type 2) is dropped; a type 2 starts the run again */
    unsigned long d0 = T.events_type3_dropped, ev0 = T.events;
    uint8_t q[9] = { 0x78, 0x56, 0x34, 0x12 };
    p1394_tunnel_stream_loss(&l);
    p1394_tunnel_record(&l, 3, q, 4);
    CHECK(T.events_type3_dropped == d0 + 1 && T.events == ev0, "type 3 right after a loss is dropped");
    /* notices (type 4) do not touch the sequence: INTA# change, then a fault */
    uint8_t n1[6] = { 1, 0, 0x10, 0, 0, 0 }, n2[6] = { 2, 0x35, 0x20, 0, 0, 0 };
    p1394_tunnel_record(&l, 4, n1, 6);
    CHECK(T.notices == 1 && T.inta_changes == 1 && T.inta_level == 0 && T.notice_uptime == 0x10, "INTA# notice");
    p1394_tunnel_record(&l, 4, n2, 6);
    CHECK(T.notices == 2 && T.fault_notices == 1 && T.last_fault == 0x35, "fault notice");
    CHECK(T.events == ev0, "notices are not events");
    printf("ok: a lost event record costs one packet; type 3 skipped until a type 2; notices\n");
}

/* any one event record lost, the writeback of a full AR buffer included: one transaction fails, no buffer
 * stays with the host for good (the resCounts are read back from the target RAM) */
static void test_event_loss_rearm(void)
{
    static marvin_hw_1394_t l;
    p1394_tunnel_config_t cfg;
    p1394_tunnel_config_default(&cfg);
    cfg.ar_buf_size = 64;       /* 3 responses per buffer: a full-buffer writeback every few reads */
    int bad = 0;
    for (int n = 1; n <= 40; n++) {
        setup(&l, &cfg);
        CHECK(p1394_link_init(&l) == 0, "link init");
        M.drop_event_at = n;
        int failed = 0;
        for (int i = 0; i < 20; i++) {
            uint32_t v = 0;
            if (p1394_read_quadlet(&l, CAMERA, P1394_CSR_CONFIG_ROM + 4u * (unsigned)(i % 5), &v) != 0 ||
                v != M.cam_rom[i % 5])
                failed++;
        }
        bad += failed > 1 || M.ar_overruns;
    }
    CHECK(!bad, "at most one read fails for any single lost record");
    /* a bus reset whose records are all lost: IntEvent still has it */
    setup(&l, NULL);
    CHECK(p1394_link_init(&l) == 0, "link init");
    while (p1394_pump(&l, 1) > 0)
        ;
    unsigned resets = l.bus_resets;
    p1394_ohci_bus_reset(&M);
    M.nev = 0;
    p1394_tunnel_stream_loss(&l);
    p1394_pump(&l, 1);
    CHECK(l.bus_resets == resets + 1 && T.reset_pending, "a bus reset among the lost records is found in IntEvent");
    /* the image's own notice (kind 3) does the same as a loss seen by the host */
    uint8_t q[4] = { 0 }, n3[6] = { 3, 0, 0, 0, 0, 0 };
    unsigned long d0 = T.events_type3_dropped;
    p1394_tunnel_record(&l, 4, n3, 6);
    CHECK(T.events_lost == 1 && T.loss_check, "notice kind 3: a loss");
    p1394_tunnel_record(&l, 3, q, 4);
    CHECK(T.events_type3_dropped == d0 + 1, "type 3 after it dropped");
    printf("ok: any single lost record costs at most one transaction\n");
}

static void test_header_last(void)
{
    static marvin_hw_1394_t l;
    setup(&l, NULL);
    M.header_last = 1;
    CHECK(p1394_link_init(&l) == 0 && l.node_count == 2 && l.bus_resets == 1, "self-ID header after the packets");
    p1394_ohci_bus_reset(&M);
    while (p1394_pump(&l, 1) > 0)
        ;
    CHECK(p1394_read_topology(&l) == 0 && l.node_count == 2 && l.bus_resets == 2, "and again");
    printf("ok: self-ID header written last\n");
}

/* --- the I2C entry protocol, over a fake image register file ------------------------------------ */

static struct {
    uint8_t reg[256];
    int double_start;              /* knob: every write runs its entries twice */
    int lose_reply;                /* knob: this many replies never come */
    int fail_read;                 /* knob: the next drain read pops its bytes and fails */
    int pop_twice;                 /* knob: the next drain read is done twice, the first one's bytes are lost */
    int event_first;               /* knob: this many event records before the next reply */
    unsigned long writes, starts;
    uint8_t fifo[65536];
    unsigned head, tail;
} I2C;

static void i2c_commit(unsigned type, const uint8_t *p, unsigned len)
{
    I2C.fifo[I2C.tail++ % 65536] = (uint8_t)(type << 4);
    I2C.fifo[I2C.tail++ % 65536] = (uint8_t)len;
    for (unsigned i = 0; i < len; i++)
        I2C.fifo[I2C.tail++ % 65536] = p[i];
}

static int i2c_write(void *user, uint8_t reg, const uint8_t *buf, unsigned n)
{
    (void)user;
    I2C.writes++;
    if (reg != P1394_I2C_R_PORT) {
        for (unsigned i = 0; i < n; i++)
            I2C.reg[(reg + i) & 0xff] = buf[i];
        return 0;
    }
    if (n % 12)
        return -1;
    for (unsigned k = 0; k < n / 12 * (I2C.double_start ? 2u : 1u); k++) {
        const uint8_t *b = buf + 12 * (k % (n / 12));
        marvin_pci_entry_t e = { .op = b[0], .be = b[1] >> 4, .cmd = b[1] & 0xf, .tag = b[2], .flags = b[3] };
        e.addr = (uint32_t)b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;
        e.data = (uint32_t)b[8] | (uint32_t)b[9] << 8 | (uint32_t)b[10] << 16 | (uint32_t)b[11] << 24;
        marvin_pci_reply_t r;
        p1394_ohci_entry(&M, &e, &r);
        I2C.starts++;
        I2C.reg[P1394_I2C_R_GO]++;
        I2C.reg[P1394_I2C_R_GO + 1]++;
        for (; I2C.event_first; I2C.event_first--) {
            /* region 2, no buffer of ours there: counted as an unknown write */
            uint32_t a = T.cfg.tgt_base + 0x2e000u;
            uint8_t ev[9] = { (uint8_t)a, (uint8_t)(a >> 8), (uint8_t)(a >> 16), (uint8_t)(a >> 24), 0xf, 1, 2, 3, 4 };
            i2c_commit(2, ev, 9);
        }
        if (I2C.lose_reply) {
            I2C.lose_reply--;
            continue;
        }
        uint8_t o[8] = { r.tag, r.status, r.retries, r.lat, (uint8_t)r.data, (uint8_t)(r.data >> 8),
                         (uint8_t)(r.data >> 16), (uint8_t)(r.data >> 24) };
        i2c_commit(1, o, 8);
    }
    return 0;
}

static int i2c_read(void *user, uint8_t reg, uint8_t *buf, unsigned n)
{
    (void)user;
    if (reg != P1394_I2C_R_DRAIN) {
        if ((unsigned)reg + n > 256)
            return -1;
        memcpy(buf, I2C.reg + reg, n);
        return 0;
    }
    if (I2C.pop_twice) {
        I2C.pop_twice = 0;
        for (unsigned i = 3; i < n && I2C.head != I2C.tail; i++)
            I2C.head++;
    }
    unsigned waiting = I2C.tail - I2C.head;
    buf[0] = (uint8_t)(waiting > 255 ? 255 : waiting);
    buf[1] = (uint8_t)I2C.head;
    buf[2] = (uint8_t)(I2C.head >> 8);
    for (unsigned i = 3; i < n; i++)
        buf[i] = I2C.head != I2C.tail ? I2C.fifo[I2C.head++ % 65536] : 0;
    if (I2C.fail_read) {
        I2C.fail_read = 0;
        return -1;
    }
    return 0;
}

static void test_i2c(void)
{
    static marvin_hw_1394_t l;
    static p1394_tunnel_i2c_io_t s;
    p1394_ohci_model_init(&M, NULL);
    memset(&I2C, 0, sizeof(I2C));
    I2C.reg[0x20] = 'D'; I2C.reg[0x21] = 'V'; I2C.reg[0x22] = 9;
    I2C.reg[P1394_I2C_R_GO] = I2C.reg[P1394_I2C_R_GO + 1] = 250;                   /* entries of an earlier session, wraps below */
    /* a reply of an earlier session still waits: skipped, not taken for ours */
    uint8_t old[8] = { 1, 0, 0, 0, 0xde, 0xad, 0xbe, 0xef };
    i2c_commit(1, old, 8);
    p1394_init(&l, &DEV);
    p1394_tunnel_i2c_t bus = { .write = i2c_write, .read = i2c_read, .user = NULL };
    p1394_tunnel_io_t io;
    p1394_tunnel_io_i2c(&io, &s, &bus);
    p1394_tunnel_attach(&l, &T, &io, NULL);
    uint32_t v = 0;
    CHECK(p1394_tunnel_ctl(&T, MARVIN_PCI_CTL_ENABLE) == 0 && s.drain_skipped == 10, "control over I2C, old records skipped");
    CHECK(p1394_tunnel_cfg_read(&T, 0, &v) == 0 && v == 0x581111c1u, "a configuration read over I2C");
    CHECK(p1394_tunnel_cfg_write(&T, 0x10, T.cfg.bar0) == 0 && p1394_tunnel_cfg_write(&T, 0x04, 2) == 0, "BAR0");
    CHECK(p1394_reg_write(&l, P1394_OHCI_HC_CONTROL_SET, P1394_HC_LPS) == 0, "LPS");
    CHECK(p1394_reg_read(&l, P1394_OHCI_BUS_OPTIONS, &v) == 0 && v == 0, "a link register answers");
    uint8_t phy = 0;
    CHECK(p1394_phy_read(&l, 4, &phy) == 0 && phy == 0x80, "PHY register 4 through PhyControl");
    CHECK(s.entries >= 7 && s.tag == s.entries && I2C.starts == s.entries, "every entry once, tags in order");

    /* events in front of a reply: kept, handed on by the next poll, never from inside the entry */
    io.poll(io.user, &l, 0);                         /* the loss mark of the skipped record */
    unsigned long ev = T.events;
    I2C.event_first = 100;                           /* 1,100 bytes: many reads */
    CHECK(p1394_reg_read(&l, P1394_OHCI_BUS_OPTIONS, &v) == 0, "the reply behind 100 events");
    CHECK(T.events == ev && s.pend_n == 100, "events kept while the entry waited");
    CHECK(io.poll(io.user, &l, 0) == 100 && T.events == ev + 100 && s.pend_n == 0, "the next poll hands them on");

    /* tags and the entry counter wrap */
    int ok = 1;
    for (int i = 0; i < 600; i++)
        ok &= p1394_tunnel_cfg_read(&T, 0, &v) == 0 && v == 0x581111c1u;
    CHECK(ok, "600 entries (8-bit tag and count wrap)");

    /* a reply that never comes; the next entry works */
    I2C.lose_reply = 1;
    CHECK(p1394_tunnel_cfg_read(&T, 0, &v) != 0, "a missing reply is an error");
    CHECK(p1394_tunnel_cfg_read(&T, 0, &v) == 0 && v == 0x581111c1u, "the next entry works");

    /* the read that popped the reply failed on USB: an error, a loss for the transport, then in step again */
    unsigned long gaps = s.drain_gaps;
    T.ev_valid = 1;
    I2C.fail_read = 1;
    CHECK(p1394_tunnel_cfg_read(&T, 0, &v) != 0, "a failed drain read is an error");
    CHECK(p1394_tunnel_cfg_read(&T, 0, &v) == 0 && v == 0x581111c1u, "the very next entry works");
    io.poll(io.user, &l, 0);
    CHECK(s.drain_gaps == gaps + 1 && !T.ev_valid, "the gap seen once, the event sequence restarted");

    /* the same, but the binding repeats the read: a gap shows up while the entry waits, and it gives up at once */
    I2C.pop_twice = 1;
    unsigned long long t0 = p1394_now_ms();
    CHECK(p1394_tunnel_cfg_read(&T, 0, &v) != 0 && p1394_now_ms() - t0 < 300, "a reply lost in a repeated read: failed at once");
    CHECK(p1394_tunnel_cfg_read(&T, 0, &v) == 0 && v == 0x581111c1u, "and the next entry works");

    /* an entry run twice (an I2C write repeated after a lost acknowledge) */
    unsigned long stray = s.stray_replies;
    I2C.double_start = 1;
    CHECK(p1394_reg_read(&l, P1394_OHCI_BUS_OPTIONS, &v) != 0, "an entry started twice is refused");
    I2C.double_start = 0;
    CHECK(p1394_reg_read(&l, P1394_OHCI_BUS_OPTIONS, &v) == 0 && s.stray_replies == stray + 1, "its second reply is nobody's");
    printf("ok: I2C entry protocol (%lu entries, %lu I2C writes, %lu drain reads)\n", s.entries, I2C.writes, s.drain_reads);
}

/* --- round 4 (docs/reference/host-1394.md#hardware-results) ------------------------------------------------ */

/* PCI config 70/74 already written since power-up (the vendor driver ran: it writes the IEEE halves
 * swapped): the write is ignored, the transport reports it and builds the ROM with the held GUID so
 * the bus info block's CRC matches what remote nodes read */
static void test_guid_locked(void)
{
    static marvin_hw_1394_t l;
    setup(&l, NULL);
    uint32_t gh, gl;
    p1394_tunnel_guid(&DEV, &gh, &gl);
    /* the vendor driver wrote 70 = bswap(stash hi), 74 = bswap(stash lo): exactly ours */
    M.cfg_guid[0] = gh;
    M.cfg_guid[1] = gl;
    M.cfg_guid_set[0] = M.cfg_guid_set[1] = 1;
    CHECK(p1394_link_init(&l) == 0 && !T.guid_locked && T.guid_hi == gh && T.guid_lo == gl, "vendor-written value is ours");
    /* a foreign value (e.g. a Deluxe's shared constant GUID written by the vendor firmware) stays */
    setup(&l, NULL);
    M.cfg_guid[0] = 0xffff0101u;
    M.cfg_guid[1] = 0x0909a4a4u;
    M.cfg_guid_set[0] = M.cfg_guid_set[1] = 1;
    CHECK(p1394_link_init(&l) == 0, "link init goes on");
    CHECK(T.guid_locked == 1 && T.guid_hi == 0xffff0101u && T.guid_lo == 0x0909a4a4u, "held GUID reported");
    uint32_t rom[P1394_ROM_WORDS];
    p1394_config_rom_build(rom, 0xffff0101u, 0x0909a4a4u, 0);
    for (unsigned i = 0; i < P1394_ROM_WORDS; i++) {
        uint32_t v = 0;
        CHECK(p1394_ohci_remote_read_rom(&M, i, &v) == 0 && v == rom[i], "ROM consistent with the held GUID");
    }
    /* after a power cycle (70/74 free again) ours goes in */
    setup(&l, NULL);
    CHECK(p1394_link_init(&l) == 0 && !T.guid_locked && M.cfg_guid[0] == gh, "free again: ours");
    printf("ok: GUID through PCI config 70/74, write-once detected\n");
}

/* The open's GUID check (marvin_hw_bringup_load after a FireWire image, owner 2026-12-19): no link, the
 * layer switched on, 70/74 written and read back, the layer off again; a held value is reported */
static void test_guid_check(void)
{
    static marvin_hw_1394_t l;
    setup(&l, NULL);
    p1394_tunnel_io_t io = { .entry = p1394_ohci_entry, .user = &M };
    uint32_t gh, gl, hh = 1, hl = 1;
    p1394_tunnel_guid(&DEV, &gh, &gl);
    M.ctl = 0;
    CHECK(p1394_tunnel_guid_check(&io, NULL, gh, gl, &hh, &hl) == 0 && hh == gh && hl == gl, "fresh chip: ours held");
    CHECK(M.cfg_guid_set[0] && M.cfg_guid[0] == gh && M.cfg_guid[1] == gl, "70/74 written");
    CHECK(!(M.ctl & MARVIN_PCI_CTL_ENABLE), "the layer is off again");
    CHECK(p1394_tunnel_guid_check(&io, NULL, gh, gl, &hh, &hl) == 0, "again (same value, write-once): still ours");
    CHECK(p1394_link_init(&l) == 0 && !T.guid_locked && T.guid_hi == gh, "link init after the check: ours");

    /* the vendor driver ran since power-up: it wrote the same value (its order is ours) */
    setup(&l, NULL);
    M.cfg_guid[0] = gh;
    M.cfg_guid[1] = gl;
    M.cfg_guid_set[0] = M.cfg_guid_set[1] = 1;
    CHECK(p1394_tunnel_guid_check(&io, NULL, gh, gl, &hh, &hl) == 0 && hh == gh && hl == gl, "vendor-written value: ours");
    /* a foreign value (a Deluxe's shared constant GUID from the vendor firmware) is a mismatch */
    setup(&l, NULL);
    M.cfg_guid[0] = 0xffff0101u;
    M.cfg_guid[1] = 0x0909a4a4u;
    M.cfg_guid_set[0] = M.cfg_guid_set[1] = 1;
    CHECK(p1394_tunnel_guid_check(&io, NULL, gh, gl, &hh, &hl) == 1 && hh == 0xffff0101u && hl == 0x0909a4a4u,
          "held foreign value");
    CHECK(!(M.ctl & MARVIN_PCI_CTL_ENABLE), "the layer is off after a mismatch too");
    /* a power cycle frees 70/74 (the model's power-up) */
    setup(&l, NULL);
    CHECK(p1394_tunnel_guid_check(&io, NULL, gh, gl, &hh, &hl) == 0, "after a power cycle: ours");

    /* a cycle that fails */
    setup(&l, NULL);
    M.gnt_timeouts = 100;
    CHECK(p1394_tunnel_guid_check(&io, NULL, gh, gl, NULL, NULL) == -1, "no grant: error");
    M.gnt_timeouts = 0;
    CHECK(p1394_tunnel_guid_check(NULL, NULL, gh, gl, NULL, NULL) == -1, "no io: error");

    /* review S1: the readiness wait (config 00) before 70/74. A chip still in reset after PRST#
     * (nobody claims the cycle: master abort) is waited for, not taken for a foreign value */
    setup(&l, NULL);
    M.cfg_not_ready = 10;
    unsigned long ma0 = M.master_aborts;
    CHECK(p1394_tunnel_guid_check(&io, NULL, gh, gl, &hh, &hl) == 0 && hh == gh && hl == gl,
          "slow to answer (10 master aborts): waited, then ours");
    CHECK(M.master_aborts - ma0 == 10 && M.cfg_guid_set[0] && M.cfg_guid[0] == gh, "70/74 written only once ready");
    /* config 00 reading 0 (half out of reset) is "not yet", not another chip */
    setup(&l, NULL);
    M.cfg00_zero = 5;
    CHECK(p1394_tunnel_guid_check(&io, NULL, gh, gl, &hh, &hl) == 0 && hh == gh, "00 reads 0 five times: waited");
    /* never ready: bounded (cfg.pci_ready_ms), an error, nothing written, the layer off */
    setup(&l, NULL);
    p1394_tunnel_config_t c;
    p1394_tunnel_config_default(&c);
    c.pci_ready_ms = 30;
    M.cfg_not_ready = 1000000;
    hh = hl = 1;
    CHECK(p1394_tunnel_guid_check(&io, &c, gh, gl, &hh, &hl) == -1 && hh == 0 && hl == 0, "never answers: -1");
    CHECK(!M.cfg_guid_set[0] && !M.cfg_guid_set[1], "nothing written into 70/74");
    CHECK(!(M.ctl & MARVIN_PCI_CTL_ENABLE), "the layer is off again");
    /* another chip at config 00: an error at once, nothing written */
    setup(&l, NULL);
    M.cfg00 = 0x8020104cu;
    CHECK(p1394_tunnel_guid_check(&io, NULL, gh, gl, &hh, &hl) == -1 && !M.cfg_guid_set[0], "another device id: -1");
    printf("ok: open GUID check (readiness wait, write, read back, mismatch, layer off)\n");
}

/* Write responses on the AT response context carry an expiry timeStamp (CycleTimer + 1 s); the model
 * drops one whose time has passed (evt_timeout), as the FW3226 did with timeStamp 0 */
static void test_rsp_timestamp(void)
{
    static marvin_hw_1394_t l;
    uint8_t r[64];
    const uint8_t st[4] = { 0x01, 0x20, 0xd0, 0x7f };
    setup(&l, NULL);
    CHECK(p1394_link_init(&l) == 0, "link init");
    unsigned long rsp0 = M.at_packets[1];
    CHECK(p1394_avc(&l, CAMERA, st, 4, r, sizeof r, 1000) == 4, "AV/C");
    CHECK(M.at_packets[1] == rsp0 + 1 && M.at_timeouts == 0, "the write response went out");
    M.cycles = 7 * 8000u + 7990u;                    /* the seconds field wraps 7 -> 0 */
    CHECK(p1394_avc(&l, CAMERA, st, 4, r, sizeof r, 1000) == 4, "AV/C near the wrap");
    CHECK(M.at_packets[1] == rsp0 + 2 && M.at_timeouts == 0, "sent across the wrap");

    /* expiry = now (what timeStamp 0 amounts to): dropped */
    p1394_tunnel_config_t cfg;
    p1394_tunnel_config_default(&cfg);
    cfg.rsp_timeout_cycles = 0;
    setup(&l, &cfg);
    CHECK(p1394_link_init(&l) == 0, "link init");
    p1394_avc(&l, CAMERA, st, 4, r, sizeof r, 300);
    CHECK(M.at_timeouts >= 1, "an expired response is never sent");
    printf("ok: AT response timeStamp = cycle timer + 1 s\n");
}

/* An earlier session's AR DMA write completes when GNT# is parked again (before the soft reset): its
 * quadlet and resCount writeback must not become the new reassembly's sync point */
static void test_stale_dma(void)
{
    static marvin_hw_1394_t l;
    setup(&l, NULL);
    uint32_t r1 = T.cfg.tgt_base + 0x10000u, r2 = T.cfg.tgt_base + 0x20000u;
    M.stale[0].addr = r2 + T.cfg.arreq_buf_off + 0x2ec;
    M.stale[0].data = 0x12345678u;
    M.stale[1].addr = r1 + T.cfg.arreq_desc_off + 12;      /* descriptor 0 writeback, resCount */
    M.stale[1].data = (0x8000u << 16) | (T.cfg.ar_buf_size - 0x2f0);
    M.nstale = 2;
    CHECK(p1394_link_init(&l) == 0 && l.node_count == 2, "link init");
    CHECK(T.stale_events == 2 && T.ar[0].errors == 0, "the stale writes were dropped");
    uint8_t r[64];
    const uint8_t st[4] = { 0x01, 0x20, 0xd0, 0x7f };
    CHECK(p1394_avc(&l, CAMERA, st, 4, r, sizeof r, 1000) == 4, "AV/C: the FCP response arrives on AR request");
    CHECK(T.ar[0].errors == 0 && T.ar[0].packets >= 2, "AR request in step");
    printf("ok: stale DMA of an earlier session dropped at link init\n");
}

/* The dv layer switches itself off after 2.2 s without I2C; a host that only pumps keeps it on */
static void test_keepalive(void)
{
    static marvin_hw_1394_t l;
    p1394_tunnel_config_t cfg;
    p1394_tunnel_config_default(&cfg);
    cfg.keepalive_ms = 20;                    /* scaled: the model's limit is 80 ms instead of 2.2 s */
    setup(&l, &cfg);
    M.keepalive_limit_ms = 80;
    CHECK(p1394_link_init(&l) == 0, "link init");
    unsigned long long t0 = p1394_now_ms();
    unsigned long r41 = M.reg41_reads;
    while (p1394_now_ms() - t0 < 300) {
        p1394_pump(&l, 10);                   /* the model's poll returns at once: idle in between */
        p1394_sleep_ms(10);
    }
    unsigned long kreads = M.reg41_reads - r41;
    CHECK(!M.keepalive_expired && T.keepalives >= 5 && kreads >= 5, "kept on by register reads");
    uint32_t v = 0;
    CHECK(p1394_read_quadlet(&l, CAMERA, P1394_CSR_CONFIG_ROM, &v) == 0, "still works");

    /* one long pump: cut into keep-alive pieces */
    p1394_pump(&l, 0);
    CHECK(!M.keepalive_expired, "a zero pump is fine");

    /* without it the layer goes off */
    cfg.keepalive_ms = 0;
    setup(&l, &cfg);
    M.keepalive_limit_ms = 80;
    CHECK(p1394_link_init(&l) == 0, "link init");
    p1394_sleep_ms(150);
    p1394_pump(&l, 10);
    CHECK(p1394_read_quadlet(&l, CAMERA, P1394_CSR_CONFIG_ROM, &v) != 0 && M.keepalive_expired, "switched off");

    /* the keep-alive read notices a layer that went off */
    cfg.keepalive_ms = 20;
    setup(&l, &cfg);
    M.keepalive_limit_ms = 80;
    CHECK(p1394_link_init(&l) == 0, "link init");
    p1394_sleep_ms(150);
    CHECK(p1394_tunnel_keepalive(&l) == -1 && T.layer_off && (T.status41 & P1394_DV_ST_FAULT), "reported");
    CHECK(strstr(T.layer_why, "keep-alive expired") != NULL, "with its reason");

    /* ... and so does the first refused cycle: steady traffic keeps the keep-alive read away (a capture ran on
     * for 5 minutes like that, 2026-12-30) */
    cfg.keepalive_ms = 10000;
    setup(&l, &cfg);
    M.keepalive_limit_ms = 80;
    CHECK(p1394_link_init(&l) == 0 && !T.layer_off && !T.layer_why[0], "link init");
    p1394_sleep_ms(150);
    CHECK(p1394_reg_read(&l, P1394_OHCI_SELF_ID_COUNT, &v) != 0 && T.layer_off &&
          strstr(T.layer_why, "keep-alive expired") != NULL, "a refused cycle: the layer is off");
    unsigned long ent = T.entries;
    CHECK(p1394_reg_write(&l, P1394_OHCI_INT_MASK_CLEAR, 1) != 0 && T.entries == ent, "nothing is tried after it");
    CHECK(p1394_tunnel_keepalive(&l) == -1, "still off");
    CHECK(p1394_link_init(&l) == 0 && !T.layer_off && !T.layer_why[0], "a new link init brings it back");

    /* a fault notice: register 41 is read by the next pump, whatever the traffic */
    static const uint8_t notice[6] = { 2, 0x26, 0, 0, 0, 0 };
    p1394_tunnel_record(&l, 4, notice, sizeof(notice));
    unsigned long before = M.reg41_reads;
    p1394_pump(&l, 0);
    CHECK(M.reg41_reads == before + 1 && !T.layer_off, "looked at; the layer is on");

    char txt[96];
    CHECK(strstr(p1394_tunnel_layer_text(0, 0x12, txt, sizeof(txt)), "AD") != NULL, "text: a readback fault");
    CHECK(strstr(p1394_tunnel_layer_text(0x02, 0x11, txt, sizeof(txt)), "watchdog") != NULL, "text: the fault first");
    CHECK(strstr(p1394_tunnel_layer_text(0x04, 0x16, txt, sizeof(txt)), "by the computer") != NULL, "text: host");
    printf("ok: keep-alive (%lu register reads in 300 ms idle)\n", kreads);
}

/* INTA# (docs/reference/fpga-dv.md#inta-interrupts): a notice with level 0 makes the next pump read IntEvent, handle and clear the
 * masked bits until INTA# is high again; the keep-alive's 41 read catches a missed notice; IntMask 0
 * (int_mask 0) keeps the old behaviour (no IntEvent read at all). */
static void notice_inta(marvin_hw_1394_t *l, unsigned level)
{
    uint8_t n[6] = { 1, (uint8_t)level, 0, 0, 0, 0 };
    p1394_tunnel_record(l, 4, n, 6);
}

static void test_inta(void)
{
    static marvin_hw_1394_t l;
    p1394_tunnel_config_t cfg;
    p1394_tunnel_config_default(&cfg);
    setup(&l, &cfg);
    CHECK(p1394_link_init(&l) == 0, "link init");
    CHECK(p1394_ohci_inta_n(&M) && !T.inta_pending, "INTA# high, nothing pending");

    /* an unmasked event (selfIDComplete, busReset) never asserts it */
    M.int_event |= P1394_INT_SELF_ID_COMPLETE;
    CHECK(p1394_ohci_inta_n(&M), "unmasked bits: INTA# stays high");

    /* cycleTooLong: the HC dropped cycleMaster; the notice makes the pump set it again and clear the bit */
    M.link_ctl &= ~P1394_LC_CYCLE_MASTER;
    M.int_event |= P1394_INT_CYCLE_TOO_LONG;
    CHECK(!p1394_ohci_inta_n(&M), "masked bit: INTA# low");
    unsigned long r0 = M.int_event_reads;
    notice_inta(&l, 0);
    CHECK(T.inta_pending && M.int_event_reads == r0, "pending; no register cycle from inside the record");
    p1394_pump(&l, 0);
    CHECK(p1394_ohci_inta_n(&M) && !T.inta_pending, "serviced: INTA# high again");
    CHECK(T.int_cycle_too_long == 1 && (M.link_ctl & P1394_LC_CYCLE_MASTER), "cycleTooLong: cycleMaster set again");
    CHECK(M.int_event & P1394_INT_SELF_ID_COMPLETE, "unmasked bits are left alone");
    CHECK(T.int_last == P1394_INT_CYCLE_TOO_LONG, "the bit handled");

    /* the level notice going high again changes nothing */
    r0 = M.int_event_reads;
    notice_inta(&l, 1);
    p1394_pump(&l, 0);
    CHECK(M.int_event_reads == r0 && !T.inta_pending, "a high notice: no read");

    /* two events, the second while the line is still low (no new edge): one service clears both */
    M.int_event |= P1394_INT_UNRECOVERABLE;
    notice_inta(&l, 0);
    M.int_event |= P1394_INT_POSTED_WRITE_ERR;
    p1394_pump(&l, 0);
    CHECK(p1394_ohci_inta_n(&M) && T.int_unrecoverable == 1 && T.int_posted_write_err == 1, "both handled, high");

    /* a missed notice (streams off, stream 0 full): the keep-alive's read of 41 b3 finds the low level */
    M.int_event |= P1394_INT_REG_ACCESS_FAIL;
    CHECK(!p1394_ohci_inta_n(&M), "low, and no notice comes");
    T.last_io_ms = 1;                       /* the keep-alive is due */
    CHECK(p1394_tunnel_keepalive(&l) == 1 && T.inta_pending, "41 b3 low: pending");
    p1394_pump(&l, 0);
    CHECK(p1394_ohci_inta_n(&M) && T.int_reg_access_fail == 1, "serviced from the keep-alive");

    /* int_mask 0: IntMask stays 0, notices are only counted */
    cfg.int_mask = 0;
    setup(&l, &cfg);
    CHECK(p1394_link_init(&l) == 0, "link init");
    CHECK(M.int_mask == 0 && !T.int_armed, "IntMask 0");
    M.int_event |= P1394_INT_CYCLE_TOO_LONG;
    r0 = M.int_event_reads;
    notice_inta(&l, 0);
    T.last_io_ms = 1;
    p1394_tunnel_keepalive(&l);
    p1394_pump(&l, 0);
    CHECK(M.int_event_reads == r0 && !T.inta_pending && T.inta_changes == 1, "no IntEvent read with int_mask 0");
    printf("ok: INTA# (notice -> IntEvent read, cleared until high; keep-alive catches a missed edge)\n");
}

static void test_dv_image(void)
{
    static marvin_hw_1394_t l;
    p1394_tunnel_config_t cfg;
    p1394_tunnel_config_default(&cfg);
    uint32_t v = 0;

    /* status 7: retried, then fine */
    setup(&l, &cfg);
    M.ctl = MARVIN_PCI_CTL_ENABLE;
    M.gnt_timeouts = 3;
    CHECK(p1394_tunnel_cfg_read(&T, 0, &v) == 0 && v == 0x581111c1u, "status 7 x3 is retried");
    CHECK(T.gnt_timeouts == 3 && T.cycle_errors == 0 && M.gnt_timeouts == 0, "three grant timeouts counted, no error");

    /* more than the bound: a clear error with status 7 */
    M.gnt_timeouts = 100;
    CHECK(p1394_tunnel_cfg_read(&T, 0, &v) != 0, "unbounded status 7 fails");
    CHECK(T.last_status == MARVIN_PCI_ST_NOGRANT && T.cycle_errors == 1, "last_status 7");
    CHECK(M.gnt_timeouts == 100u - 1u - cfg.gnt_retries, "bounded: exactly gnt_retries repeats");
    
    /* a full bring-up with a few timeouts on the way */
    setup(&l, &cfg);
    M.gnt_timeouts = 2;
    CHECK(p1394_link_init(&l) == 0, "link_init survives grant timeouts");
    CHECK(T.gnt_timeouts == 2, "two grant timeouts counted");

    /* BAR0 inside the window: relocated */
    cfg.bar0 = cfg.tgt_base + 0x1000;
    setup(&l, &cfg);
    CHECK(p1394_link_init(&l) == 0, "link_init with BAR0 inside the window");
    CHECK(T.bar0_relocations == 1 && M.bar0_writes == 2 && !M.bar0_in_window, "BAR0 flagged, then moved");
    CHECK(T.cfg.bar0 != cfg.bar0 && (T.cfg.bar0 >> 18) != (cfg.tgt_base >> 18) && M.bar0 == T.cfg.bar0,
          "BAR0 outside the window now");

    /* identity: only the design is checked ('D', 'V'); the HDL revision byte is not (no revisions
     * are tracked: the bitstream's hash is checked before it is loaded, marvin_images.h) */
    p1394_tunnel_config_default(&cfg);
    setup(&l, &cfg);
    M.ident_rev = 7;
    CHECK(p1394_link_init(&l) == 0, "any HDL revision byte of the dv image is accepted");
    setup(&l, &cfg);
    M.ident_id[0] = 'P';
    M.ident_id[1] = 'C';
    CHECK(p1394_link_init(&l) != 0 && M.cfg_cycles == 0, "the 'PC' identity (the former bring-up image) refused before any PCI cycle");
    setup(&l, &cfg);
    M.ident_id[1] = 'X';
    CHECK(p1394_link_init(&l) != 0 && M.cfg_cycles == 0, "another design refused before any PCI cycle");
    printf("ok: dv image (grant timeout retry, BAR0 flag, design identity)\n");
}

static unsigned *nraw_p;
static void raw_cb(void *u, uint32_t o, uint32_t d)
{
    uint32_t *raw = u;
    if (*nraw_p < 4 && o == 4 * *nraw_p)
        raw[*nraw_p] = d;
    (*nraw_p)++;
}

/* Phase 2: IR context programming (docs/reference/host-1394.md#isochronous-receive-host-side): buffer-fill + isochHeader, tag 1 +
 * channel, CommandPtr = the image's synthesized ring | Z, the parser (98) reset and enabled while the
 * context is stopped and before run; stop clears run and the parser; failures reported. */
static void test_ir(void)
{
    static marvin_hw_1394_t l;
    setup(&l, NULL);
    CHECK(p1394_link_init(&l) == 0, "link init");
    CHECK(p1394_ir_start(&l, 63) == 0, "IR start");
    CHECK((M.irc[0].ctl & (P1394_IR_BUFFER_FILL | P1394_IR_ISOCH_HEADER | P1394_IR_CTX_RUN)) ==
          (P1394_IR_BUFFER_FILL | P1394_IR_ISOCH_HEADER | P1394_IR_CTX_RUN), "IR: buffer-fill, isochHeader, run");
    CHECK(M.irc[0].match == (P1394_IR_MATCH_TAG1 | 63u), "IR: ContextMatch tag 1 + channel 63");
    CHECK(M.irc[0].cmdptr == (T.cfg.tgt_base | 1u), "IR: CommandPtr = the synthesized ring in region 0, Z = 1");
    CHECK(M.dv98 == P1394_DV_IR_ON && M.dv98_writes == 2, "IR: parser reset, then on");
    CHECK(!M.run_with_parser_off && !M.parser_reset_while_running, "IR: parser on before run, reset while stopped");
    CHECK(M.iso_mask_clears == 1, "IR: IsoRecvIntMask cleared (no interrupts)");
    CHECK(T.ir_running && T.ir_channel == 63, "IR state");
    uint8_t st = 0xff, pk = 0xff;
    M.dv99 = P1394_DV_IR_DESYNC; M.dv9a = 42;
    CHECK(p1394_tunnel_ir_status(&l, &st, &pk) == 0 && st == P1394_DV_IR_DESYNC && pk == 42, "IR status 99 / 9a");
    /* a restart (as after a desync): stop, start again */
    CHECK(p1394_ir_stop(&l) == 0, "IR stop");
    CHECK(!(M.irc[0].ctl & (P1394_IR_CTX_RUN | P1394_IR_CTX_ACTIVE)) && M.dv98 == 0 && M.dv99 == 0, "IR stopped, parser off");
    CHECK(p1394_ir_start(&l, 5) == 0 && M.irc[0].match == (P1394_IR_MATCH_TAG1 | 5u), "IR restart, channel 5");
    CHECK(!M.parser_reset_while_running, "IR restart: parser reset only while stopped");
    CHECK(p1394_ir_stop(&l) == 0, "IR stop");
    /* another context; an HC that does not take isochHeader: the start fails and leaves nothing running */
    T.cfg.ir_context = 3;
    M.ir_no_isoch_header = 1;
    CHECK(p1394_ir_start(&l, 5) != 0, "IR start fails without isochHeader");
    CHECK(!(M.irc[3].ctl & P1394_IR_CTX_RUN) && M.dv98 == 0 && !T.ir_running, "failed start: context and parser off");
    M.ir_no_isoch_header = 0;
    CHECK(p1394_ir_start(&l, 5) == 0 && (M.irc[3].ctl & P1394_IR_CTX_RUN) && !(M.irc[0].ctl & P1394_IR_CTX_RUN),
          "IR context 3");
    CHECK(p1394_ir_stop(&l) == 0, "IR stop");
    /* raw mode (bring-up): parser off, 98 b2; raw writes at region 2 + f000 go to ir_raw_fn in order */
    static uint32_t raw[4];
    static unsigned nraw;
    T.cfg.ir_raw = 1;
    T.cfg.ir_context = 0;
    CHECK(p1394_ir_start(&l, 5) == 0 && M.dv98 == P1394_DV_IR_RAW, "IR raw start: 98 = 04");
    T.ir_raw_user = raw;
    T.ir_raw_fn = raw_cb;
    nraw_p = &nraw;
    p1394_tunnel_dma_write(&T, T.cfg.tgt_base + 0x2f000u, 0xf, 0x01e8a000u);
    p1394_tunnel_dma_write(&T, T.cfg.tgt_base + 0x2f004u, 0xf, 0x11223344u);
    CHECK(nraw == 2 && raw[0] == 0x01e8a000u && raw[1] == 0x11223344u && T.ir_raw_quadlets == 2, "raw IR quadlets");
    CHECK(p1394_ir_stop(&l) == 0, "IR stop");
    T.cfg.ir_raw = 0;
    /* no register write path: refused */
    T.io.reg_write = NULL;
    CHECK(p1394_ir_start(&l, 5) != 0, "IR start without reg_write refused");
    CHECK(p1394_ir_start(&l, 64) != 0, "channel 64 refused");
    printf("ok IR context programming\n");
}

/* --- identity (p1394_ohci_model) ---------------------------------------------------------------- */

static int link_up_with(const char *model_id, const uint8_t *cfg_ident)
{
    static marvin_hw_1394_t l;
    static p1394_tunnel_t t;
    p1394_tunnel_config_t cfg;
    p1394_tunnel_config_default(&cfg);
    if (cfg_ident) {
        cfg.ident[0] = cfg_ident[0];
        cfg.ident[1] = cfg_ident[1];
    }
    p1394_ohci_model_init(&M, &cfg);
    M.ident_id[0] = (uint8_t)model_id[0];
    M.ident_id[1] = (uint8_t)model_id[1];
    memset(&DEV, 0, sizeof(DEV));
    DEV.have_guid = 1;
    DEV.guid_hi = 0x0e733500u;
    DEV.guid_lo = 0x128d3000u;
    p1394_init(&l, &DEV);
    p1394_tunnel_io_t io = { .entry = p1394_ohci_entry, .poll = p1394_ohci_poll, .reg_read = p1394_ohci_reg_read,
                             .user = &M, .reg_write = p1394_ohci_reg_write };
    p1394_tunnel_attach(&l, &t, &io, &cfg);
    return p1394_link_init(&l);
}

static void test_identity(void)
{
    static const uint8_t dvo[2] = { 'D', 'O' }, none[2] = { 0, 0 };
    p1394_tunnel_config_t c;
    p1394_tunnel_config_default(&c);
    CHECK(c.ident[0] == 'D' && c.ident[1] == 'V' && c.it_context == 0 && c.it_desc_off == 0x1000, "defaults");
    CHECK(link_up_with("DV", NULL) == 0, "default: the dv image is accepted");
    CHECK(link_up_with("DO", NULL) != 0, "default: the dvout image is refused");
    CHECK(link_up_with("DO", dvo) == 0, "ident DO: the dvout image is accepted");
    CHECK(link_up_with("DV", dvo) != 0, "ident DO: the dv image is refused");
    CHECK(link_up_with("DV", none) == 0 && link_up_with("DO", none) != 0, "ident 0, 0 = DV");
    printf("ok: image identity (default DV, DO by config)\n");
}

/* --- the mock: OHCI registers over entries, I2C register file, drain FIFO ------------------------ */

typedef struct { int wr; unsigned off; uint32_t val; } op_t;

static struct {
    uint32_t bar0;
    uint32_t ohci[0x400];          /* plain registers (by offset / 4) */
    uint32_t itc[8];               /* IT ContextControl */
    uint32_t cycle_timer;
    uint32_t int_event;            /* IntEvent (read at 0x080, cleared by writes to 0x084) */
    uint32_t int_event_on_run;     /* knob: set in IntEvent when an IT context's run is set */
    int it_dead_on_run;            /* knob: the context goes dead when run is set */
    int it_stuck;                  /* knob: clearing run does not clear active */
    op_t ops[256];
    unsigned nops;

    uint8_t reg[256];              /* the I2C register file (60-81 etc.) */
    struct { uint8_t reg; uint8_t buf[8]; unsigned n; } wr[32];
    unsigned nwr;

    uint8_t fifo[8192];            /* committed record bytes */
    unsigned head, tail;           /* popped up to head, committed up to tail */
    uint16_t pops;
    uint8_t pending[512];          /* committed when a drain read reaches byte commit_at (-1 = never) */
    unsigned npending;
    int commit_at;
    int fail_next_read;            /* knob: the next drain read pops its bytes and fails (USB error) */
    unsigned drain_reads, max_read;
} K;

static void mock_reset(void)
{
    memset(&K, 0, sizeof(K));
    K.commit_at = -1;
}

static void commit(const uint8_t *b, unsigned n)
{
    memcpy(K.fifo + K.tail, b, n);
    K.tail += n;
}

static void log_op(int wr, unsigned off, uint32_t val)
{
    if (K.nops < sizeof(K.ops) / sizeof(K.ops[0]))
        K.ops[K.nops++] = (op_t){ wr, off, val };
}

static int mock_entry(void *user, marvin_pci_entry_t *e, marvin_pci_reply_t *r)
{
    (void)user;
    memset(r, 0, sizeof(*r));
    r->tag = e->tag;
    r->status = MARVIN_PCI_ST_OK;
    if (e->op != MARVIN_PCI_OP_CYCLE || (e->cmd != MARVIN_PCI_CMD_MEM_RD && e->cmd != MARVIN_PCI_CMD_MEM_WR) ||
        e->addr < K.bar0 || e->addr >= K.bar0 + 0x1000u) {
        r->status = MARVIN_PCI_ST_MABORT;
        return 0;
    }
    unsigned off = e->addr - K.bar0;
    int wr = e->cmd == MARVIN_PCI_CMD_MEM_WR;
    log_op(wr, off, wr ? e->data : 0);
    if (off >= 0x200 && off < 0x280 && (off & 0xc) != 0xc) {
        unsigned n = (off - 0x200) / 16;
        if (!wr) {
            r->data = K.itc[n];
        } else if ((off & 0xf) == 0) {
            K.itc[n] |= e->data & 0xffff9000u;   /* settable: cycleMatch, run, wake */
            if (e->data & P1394_IT_CTX_RUN) {
                K.itc[n] |= K.it_dead_on_run ? P1394_IT_CTX_DEAD : P1394_IT_CTX_ACTIVE;
                K.int_event |= K.int_event_on_run;
            }
        } else if ((off & 0xf) == 4) {
            K.itc[n] &= ~(e->data & 0xffff9000u);
            if ((e->data & P1394_IT_CTX_RUN) && !K.it_stuck)
                K.itc[n] &= ~(P1394_IT_CTX_ACTIVE | P1394_IT_CTX_DEAD);
        }
        return 0;
    }
    if (off == P1394_OHCI_INT_EVENT_SET || off == P1394_OHCI_INT_EVENT_CLEAR) {
        if (wr && off == P1394_OHCI_INT_EVENT_CLEAR)
            K.int_event &= ~e->data;
        r->data = K.int_event;
        return 0;
    }
    if (off == P1394_OHCI_CYCLE_TIMER) {
        if (wr)
            K.cycle_timer = e->data;
        r->data = K.cycle_timer;
        return 0;
    }
    if (wr)
        K.ohci[off / 4] = e->data;
    else
        r->data = K.ohci[off / 4];
    return 0;
}

static int mock_reg_read(void *user, uint8_t reg, uint8_t *buf, unsigned n)
{
    (void)user;
    if (reg != P1394_I2C_R_DRAIN) {
        for (unsigned i = 0; i < n; i++)
            buf[i] = K.reg[(reg + i) & 0xff];
        return 0;
    }
    /* the drain: 9d waiting, 9e-9f pops before this read, then each byte pops one (0x00 when empty) */
    K.drain_reads++;
    if (n > K.max_read)
        K.max_read = n;
    unsigned waiting = K.tail - K.head;
    buf[0] = (uint8_t)(waiting > 255 ? 255 : waiting);
    buf[1] = (uint8_t)K.pops;
    buf[2] = (uint8_t)(K.pops >> 8);
    for (unsigned i = 3; i < n; i++) {
        if (K.commit_at >= 0 && (unsigned)K.commit_at == i - 3) {
            commit(K.pending, K.npending);
            K.npending = 0;
            K.commit_at = -1;
        }
        if (K.head < K.tail) {
            buf[i] = K.fifo[K.head++];
            K.pops++;
        } else {
            buf[i] = 0;
        }
    }
    if (K.fail_next_read) {
        K.fail_next_read = 0;
        return -1;
    }
    return 0;
}

static int mock_reg_write(void *user, uint8_t reg, const uint8_t *buf, unsigned n)
{
    (void)user;
    if (K.nwr < sizeof(K.wr) / sizeof(K.wr[0]) && n <= 8) {
        K.wr[K.nwr].reg = reg;
        memcpy(K.wr[K.nwr].buf, buf, n);
        K.wr[K.nwr].n = n;
        K.nwr++;
    }
    for (unsigned i = 0; i < n; i++)
        K.reg[(reg + i) & 0xff] = buf[i];
    return 0;
}

/* the I2C bus of the drain io: the same register file */
static int bus_read(void *user, uint8_t reg, uint8_t *buf, unsigned n) { return mock_reg_read(user, reg, buf, n); }
static int bus_write(void *user, uint8_t reg, const uint8_t *buf, unsigned n) { return mock_reg_write(user, reg, buf, n); }

static marvin_hw_1394_t L;
static p1394_tunnel_t TI;

static void mock_attach(const p1394_tunnel_config_t *cfg)
{
    mock_reset();
    memset(&DEV, 0, sizeof(DEV));
    p1394_init(&L, &DEV);
    p1394_tunnel_io_t io = { .entry = mock_entry, .reg_read = mock_reg_read, .reg_write = mock_reg_write };
    p1394_tunnel_attach(&L, &TI, &io, cfg);
    K.bar0 = TI.cfg.bar0;
}

/* --- the event drain ------------------------------------------------------------------------------ */

static unsigned rec(uint8_t *out, unsigned type, const uint8_t *p, unsigned len)
{
    out[0] = (uint8_t)(type << 4 | (len >> 8));
    out[1] = (uint8_t)len;
    memcpy(out + 2, p, len);
    return 2 + len;
}

static unsigned ev2(uint8_t *out, uint32_t addr, uint32_t data)
{
    uint8_t p[9] = { (uint8_t)addr, (uint8_t)(addr >> 8), (uint8_t)(addr >> 16), (uint8_t)(addr >> 24), 0xf,
                     (uint8_t)data, (uint8_t)(data >> 8), (uint8_t)(data >> 16), (uint8_t)(data >> 24) };
    return rec(out, 2, p, 9);
}

static unsigned ev3(uint8_t *out, uint32_t data)
{
    uint8_t p[4] = { (uint8_t)data, (uint8_t)(data >> 8), (uint8_t)(data >> 16), (uint8_t)(data >> 24) };
    return rec(out, 3, p, 4);
}

static void test_drain(void)
{
    static p1394_tunnel_i2c_io_t s;
    p1394_tunnel_io_t io;
    p1394_tunnel_i2c_t bus = { .write = bus_write, .read = bus_read, .user = NULL };
    uint8_t b[512];
    unsigned n;

    mock_attach(NULL);
    p1394_tunnel_io_i2c(&io, &s, &bus);
    CHECK(io.poll == p1394_tunnel_i2c_drain_poll && io.user == &s && P1394_I2C_R_DRAIN == 0x9d && io.entry && io.reg_read && io.reg_write, "the drain io");
    uint32_t unk = TI.cfg.tgt_base + 0x20000u + 0xe000u;   /* region 2, no buffer of ours there */

    /* the first read finds the stream position (empty FIFO: a boundary) */
    CHECK(io.poll(io.user, &L, 0) == 0 && s.drain_sync && s.drain_reads == 1 && s.drain_skipped == 0, "sync");

    /* records split across reads: type 2, type 3, notice, a stray reply, another type 2 */
    uint8_t big[8] = { 77, 0, 0, 0, 1, 2, 3, 4 };       /* a reply nobody waits for */
    uint8_t notice[6] = { 1, 1, 0x10, 0x20, 0x30, 0x40 };
    n = ev2(b, unk, 0x11111111u);
    n += ev3(b + n, 0x22222222u);
    n += rec(b + n, 4, notice, 6);
    n += rec(b + n, 1, big, sizeof(big));
    n += ev2(b + n, unk + 0x40, 0x33333333u);
    commit(b, n);
    unsigned long ev0 = TI.events, uw0 = TI.unknown_writes;
    int h = io.poll(io.user, &L, 50);
    CHECK(h == 4 && s.drain_records == 5 && s.stray_replies == 1, "four records handled, the reply dropped");
    CHECK(TI.events == ev0 + 3 && TI.unknown_writes == uw0 + 3, "type 2, type 3 (address + 4), type 2 reached the transport");
    CHECK(TI.notices == 1 && TI.inta_changes == 1 && TI.inta_level == 1 && TI.notice_uptime == 0x40302010u, "the notice");
    CHECK(K.head == K.tail && s.drain_gaps == 0 && s.drain_left == 0, "all popped, no gap");
    CHECK(K.max_read <= 3 + P1394_I2C_DRAIN_MAX && s.drain_reads >= 3, "reads of at most 60 bytes");

    /* empty reads are pads; a record committed in the middle of a read follows the pads */
    unsigned long pads0 = s.drain_pads;
    K.npending = ev2(K.pending, unk, 0x44444444u);
    K.commit_at = 4;
    h = io.poll(io.user, &L, 0);                            /* idle read: n = 11, 4 pads, then 7 bytes */
    CHECK(s.drain_pads == pads0 + 4 && h == 0 && s.rec_hdr == 2 && s.drain_left == 0, "pads, then a record part");
    h = io.poll(io.user, &L, 50);
    CHECK(h == 1 && TI.events == ev0 + 4 && s.drain_gaps == 0, "the record completes, the pop count continues");

    /* a read that popped bytes and then failed: the next pop count shows the gap */
    s.drain_idle = 5;
    n = ev2(b, unk, 0x55555555u);
    n += ev2(b + n, unk + 0x100, 0x66666666u);
    commit(b, n);                                           /* 22 bytes */
    K.fail_next_read = 1;
    CHECK(io.poll(io.user, &L, 0) < 0 && s.drain_errors == 1, "the failed read");
    unsigned long d30 = TI.events_type3_dropped, ev1 = TI.events;
    CHECK(io.poll(io.user, &L, 50) == 0, "nothing whole after the gap");
    CHECK(s.drain_gaps == 1 && s.drain_skipped == 17 && s.drain_sync && s.rec_hdr == 0, "gap: resync at pops + waiting");
    CHECK(TI.events == ev1 && !TI.ev_valid, "stream loss reported, the partial record dropped");
    n = ev3(b, 0x77777777u);
    n += ev2(b + n, unk + 0x200, 0x88888888u);
    commit(b, n);
    CHECK(io.poll(io.user, &L, 50) == 2, "two records after the resync");
    CHECK(TI.events_type3_dropped == d30 + 1 && TI.events == ev1 + 1 && TI.ev_valid, "type 3 after the loss dropped");
    CHECK(s.drain_gaps == 1, "no further gap");

    /* a bad header (type 0 with length bits) loses the framing: resync */
    s.drain_idle = 11;
    b[0] = 0x05;
    n = 1 + ev2(b + 1, unk, 1);
    commit(b, n);
    io.poll(io.user, &L, 0);
    CHECK(s.drain_errors == 2 && !s.drain_sync && s.drain_left == 1, "bad header");
    io.poll(io.user, &L, 0);                                /* skips what was waiting: the boundary */
    CHECK(s.drain_sync && K.head == K.tail, "resynchronised");
    n = ev2(b, unk + 0x300, 0x99999999u);
    commit(b, n);
    unsigned long ev2n = TI.events;
    CHECK(io.poll(io.user, &L, 50) == 1 && TI.events == ev2n + 1 && s.drain_gaps == 1, "back in step after the bad header");

    printf("ok: event drain (split records, pads, commit during a read, pop-count gap, bad header)\n");
}

/* --- IT control ------------------------------------------------------------------------------------ */

static int op_is(unsigned i, int wr, unsigned off, uint32_t val)
{
    return i < K.nops && K.ops[i].wr == wr && K.ops[i].off == off && (!wr || K.ops[i].val == val);
}

static void test_it_regs(void)
{
    mock_attach(NULL);
    p1394_tunnel_dvout_it_cfg_t c;
    p1394_tunnel_dvout_it_cfg_default(&c);
    CHECK(c.control == (P1394_DVOUT_IT_ON | P1394_DVOUT_IT_REPAY) && c.chunk_packets == 32 && c.tag == 1 &&
          c.speed == 0, "IT cfg defaults");
    c.channel = 5;
    c.speed = 2;
    c.sy = 3;
    CHECK(p1394_tunnel_dvout_it_off(&L) == 0 && p1394_tunnel_dvout_it_setup(&L, &c) == 0, "off, setup");
    CHECK(K.nwr == 3, "three register writes");
    CHECK(K.wr[0].reg == 0x60 && K.wr[0].n == 1 && K.wr[0].buf[0] == 0x00, "60 = 00");
    CHECK(K.wr[1].reg == 0x61 && K.wr[1].n == 3 && K.wr[1].buf[0] == 31 && K.wr[1].buf[1] == (0x40 | 5) &&
          K.wr[1].buf[2] == 0x32, "61 chunk - 1, 62 tag << 6 | channel, 63 sy << 4 | speed");
    CHECK(K.wr[2].reg == 0x60 && K.wr[2].buf[0] == 0x03, "60 = on | repay last");
    c.channel = 64;
    CHECK(p1394_tunnel_dvout_it_setup(&L, &c) != 0 && K.nwr == 3, "a bad channel writes nothing");
    printf("ok: dvout IT registers 60-63\n");
}

static void test_it_start_stop(void)
{
    mock_attach(NULL);
    /* cycle timer: seconds 5, count 7000 -> now = 47000 */
    K.cycle_timer = (5u << 25) | (7000u << 12) | 0x123;
    uint32_t raw = 0, now = 0;
    CHECK(p1394_tunnel_cycle_timer(&L, &raw, &now) == 0 && raw == K.cycle_timer && now == 47000, "cycle timer");

    /* a start 2000 cycles (250 ms) ahead: S = 49000 = 6 s + 1000 -> match = (6 & 3) << 13 | 1000 */
    K.nops = 0;
    int32_t S = 49000;
    uint32_t match = (2u << 13) | 1000u;
    K.int_event = P1394_INT_CYCLE_INCONSISTENT | P1394_INT_BUS_RESET;   /* stale, from the link-up */
    CHECK(p1394_tunnel_it_start(&L, 0, S) == 0, "start");
    CHECK(op_is(0, 1, 0x204, 0xffffffffu), "ContextControlClear all");
    CHECK(op_is(1, 0, 0x200, 0), "ContextControl read: not active");
    CHECK(op_is(2, 1, 0x084, P1394_INT_CYCLE_INCONSISTENT) && K.int_event == P1394_INT_BUS_RESET,
          "IntEventClear cycleInconsistent (only it), with the context stopped (OHCI 9.5.1)");
    CHECK(op_is(3, 1, 0x20c, 0x01001003u), "CommandPtr = TGT_BASE + 0x1000 | 3");
    CHECK(op_is(4, 1, 0x09c, 1) && op_is(5, 1, 0x094, 1), "IsoXmitIntMaskClear, IsoXmitIntEventClear bit 0");
    CHECK(op_is(6, 1, 0x200, 0x80008000u | match << 16), "ContextControlSet run | cycleMatchEnable | match");
    CHECK(op_is(7, 0, 0x200, 0) && op_is(8, 0, 0x0f0, 0) && op_is(9, 0, 0x080, 0) && K.nops == 10,
          "read back, cycle timer, IntEvent");
    CHECK(TI.it_running && TI.it_starts == 1 && TI.it_ctx == 0 && (TI.it_ctl_read & P1394_IT_CTX_RUN) &&
          TI.it_start_cycle == 47000, "state");

    /* stop: clear run, wait for !active, 60 = 00 */
    K.nops = 0;
    K.nwr = 0;
    CHECK(p1394_tunnel_it_stop(&L) == 0, "stop");
    CHECK(op_is(0, 1, 0x204, P1394_IT_CTX_RUN) && op_is(1, 0, 0x200, 0) && op_is(2, 0, 0x200, 0) && K.nops == 3, "clear run, check active (twice: ctx_halt, then the stop itself)");
    CHECK(K.nwr == 1 && K.wr[0].reg == 0x60 && K.wr[0].buf[0] == 0, "60 = 00");
    CHECK(!TI.it_running && !(K.itc[0] & (P1394_IT_CTX_RUN | P1394_IT_CTX_ACTIVE)), "stopped");

    /* context 2, start at once: offsets 0x220 + bit 2, Set = run only, no cycle timer read */
    K.nops = 0;
    CHECK(p1394_tunnel_it_start(&L, 2, -1) == 0, "start at once");
    CHECK(op_is(2, 1, 0x22c, 0x01001003u) && op_is(3, 1, 0x09c, 4) && op_is(4, 1, 0x094, 4) &&
          op_is(5, 1, 0x220, P1394_IT_CTX_RUN) && K.nops == 7, "context 2 registers (no cycle match: no IntEvent)");
    uint32_t ctl = 0;
    uint8_t regs[P1394_DVOUT_IT_REGS];
    for (unsigned i = 0; i < P1394_DVOUT_IT_REGS; i++)
        K.reg[0x60 + i] = (uint8_t)(0xa0 + i);
    CHECK(p1394_tunnel_it_status(&L, &ctl, regs) == 0, "status");
    CHECK(ctl == K.itc[2] && (ctl & P1394_IT_CTX_ACTIVE), "ContextControl of the started context");
    CHECK(regs[0] == 0xa0 && regs[4] == 0xa4 && regs[P1394_DVOUT_IT_REGS - 1] == 0xa0 + 0x21, "regs 60-81");
    CHECK(p1394_tunnel_it_status(&L, NULL, NULL) == 0, "NULL pointers");
    CHECK(p1394_tunnel_it_stop(&L) == 0 && !(K.itc[2] & P1394_IT_CTX_RUN), "stop context 2");

    /* S already passed: running, return 1 */
    CHECK(p1394_tunnel_it_start(&L, 0, 46990) == 1 && TI.it_running && TI.it_late_starts == 1, "late start");
    /* S exactly now counts as passed; S more than 4 s ahead is refused the same way */
    CHECK(p1394_tunnel_it_start(&L, 0, 47000) == 1 && p1394_tunnel_it_start(&L, 0, 47000 + 40000) == 1 &&
          TI.it_late_starts == 3, "now, too far ahead");
    /* wrap: now = 127 s + 7999, S = 2000 cycles later = 1999 of second 0 */
    K.cycle_timer = (127u << 25) | (7999u << 12);
    CHECK(p1394_tunnel_it_start(&L, 0, 1999) == 0, "a start across the 128 s wrap");
    p1394_tunnel_it_stop(&L);
    /* cycleInconsistent again while starting: the match is off (9.5.1), so 1 (start again) though S is ahead */
    K.cycle_timer = (5u << 25) | (7000u << 12);
    K.int_event_on_run = P1394_INT_CYCLE_INCONSISTENT;
    CHECK(p1394_tunnel_it_start(&L, 0, 49000) == 1 && TI.it_running && TI.it_late_starts == 4,
          "cycleInconsistent during the start: start again");
    p1394_tunnel_it_stop(&L);
    K.int_event_on_run = 0;
    CHECK(p1394_tunnel_it_start(&L, 0, 49000) == 0 && !(K.int_event & P1394_INT_CYCLE_INCONSISTENT),
          "the next start clears it and runs");
    p1394_tunnel_it_stop(&L);

    /* a context that goes dead: -1, and run is cleared again */
    K.it_dead_on_run = 1;
    K.nops = 0;
    CHECK(p1394_tunnel_it_start(&L, 1, -1) < 0 && !TI.it_running, "dead context");
    CHECK(op_is(7, 1, 0x214, P1394_IT_CTX_RUN) && !(K.itc[1] & P1394_IT_CTX_DEAD), "stopped again");
    CHECK(p1394_tunnel_it_start(&L, 8, -1) < 0, "bad context");

    /* a context that does not stop: -1, register 60 is NOT written (review S2/nit: 60 only with the
     * context stopped), it_running stays */
    K.it_dead_on_run = 0;
    CHECK(p1394_tunnel_it_start(&L, 0, -1) == 0, "start for the stuck stop");
    K.it_stuck = 1;
    K.nwr = 0;
    CHECK(p1394_tunnel_it_stop(&L) < 0 && K.nwr == 0 && TI.it_running, "a stop that fails leaves 60 alone");
    K.it_stuck = 0;
    CHECK(p1394_tunnel_it_stop(&L) == 0 && K.nwr == 1 && !TI.it_running, "then a stop that works");

    /* a count >= 8000 is whole seconds */
    K.cycle_timer = (3u << 25) | (8100u << 12);
    CHECK(p1394_tunnel_cycle_timer(&L, NULL, &now) == 0 && now == 24000, "invalid count");
    printf("ok: IT start / stop / status (register sequence, cycleMatch, late start, dead context)\n");
}

/* --- RAM-write batching through the queue port (review S2) ----------------------------------------- */

static void test_batch(void)
{
    static marvin_hw_1394_t l;
    static p1394_tunnel_i2c_io_t s;
    p1394_tunnel_io_t io;
    p1394_tunnel_i2c_t bus = { .write = i2c_write, .read = i2c_read, .user = NULL };
    marvin_pci_entry_t e[12];
    p1394_ohci_model_init(&M, NULL);
    memset(&I2C, 0, sizeof(I2C));
    p1394_init(&l, &DEV);
    p1394_tunnel_io_i2c(&io, &s, &bus);
    p1394_tunnel_attach(&l, &T, &io, NULL);
    for (unsigned i = 0; i < 12; i++)
        e[i] = (marvin_pci_entry_t){ .op = MARVIN_PCI_OP_RAM_WR, .be = 0xf, .addr = 4 * i, .data = 0x1000u + i };
    CHECK(io.entry_batch && s.batch_max == 0, "batching present, off by default");
    CHECK(io.entry_batch(io.user, e, 12) == 0 && I2C.writes == 0, "off: nothing written (the caller goes one by one)");
    s.batch_max = 8;                  /* clamped to 5 (61-byte I2C writes) */
    CHECK(io.entry_batch(io.user, e, 12) == 12, "12 entries");
    CHECK(I2C.writes == 3 && s.batch_writes == 3 && s.batch_entries == 12 && I2C.starts == 12, "5 + 5 + 2 per write, each once");
    marvin_pci_entry_t rd[5];
    marvin_pci_reply_t r[5];
    for (unsigned i = 0; i < 5; i++)
        rd[i] = (marvin_pci_entry_t){ .op = MARVIN_PCI_OP_RAM_RD, .be = 0xf, .addr = 4 * (i + 7) };
    CHECK(p1394_tunnel_i2c_run(&s, rd, 5, r) == 0, "five reads in one write");
    int ok = 1;
    for (unsigned i = 0; i < 5; i++)
        ok &= r[i].status == MARVIN_PCI_ST_OK && r[i].data == 0x1007u + i && r[i].tag == rd[i].tag;
    CHECK(ok, "each entry's own reply, in order");
    CHECK(p1394_tunnel_i2c_run(&s, rd, 6, r) < 0 && p1394_tunnel_i2c_run(&s, rd, 0, r) < 0, "1 to 5 entries");
    I2C.lose_reply = 1;
    CHECK(io.entry_batch(io.user, e, 3) < 0, "a reply missing from a write is an error");
    CHECK(io.entry_batch(io.user, e, 3) == 3, "and the next write works");
    printf("ok: RAM-write batching through the queue port\n");
}

/* --- AV/C response matching --------------------------------------------------------------------- */

static void test_matches(void)
{
    const uint8_t play_fwd[4] = { 0x00, 0x20, 0xc3, 0x75 };
    const uint8_t r_fwd[4] = { 0x09, 0x20, 0xc3, 0x75 };
    const uint8_t r_rev[4] = { 0x09, 0x20, 0xc3, 0x65 };
    const uint8_t r_other_sub[4] = { 0x09, 0x21, 0xc3, 0x75 };
    CHECK(p1394_avc_response_matches(play_fwd, 4, r_fwd, 4), "same opcode and operand");
    CHECK(!p1394_avc_response_matches(play_fwd, 4, r_rev, 4), "another operand is another command");
    CHECK(!p1394_avc_response_matches(play_fwd, 4, r_other_sub, 4), "another subunit");
    CHECK(!p1394_avc_response_matches(play_fwd, 4, r_fwd, 3), "a response too short for the operand");

    const uint8_t state[4] = { 0x01, 0x20, 0xd0, 0x7f };
    const uint8_t r_state[4] = { 0x0c, 0x20, 0xc3, 0x75 };
    CHECK(p1394_avc_response_matches(state, 4, r_state, 4), "TRANSPORT STATE answers with the mode");

    const uint8_t tc[8] = { 0x01, 0x20, 0x51, 0x71, 0xff, 0xff, 0xff, 0xff };
    const uint8_t r_tc[8] = { 0x0c, 0x20, 0x51, 0x71, 0x00, 0x12, 0x34, 0x05 };
    const uint8_t r_tc_other[8] = { 0x0c, 0x20, 0x51, 0x70, 0x00, 0x12, 0x34, 0x05 };
    CHECK(p1394_avc_response_matches(tc, 8, r_tc, 8), "timecode status");
    CHECK(!p1394_avc_response_matches(tc, 8, r_tc_other, 8), "timecode with another subfunction");

    const uint8_t open_op[4] = { 0x01, 0xff, 0x30, 0xff };
    const uint8_t r_open[4] = { 0x0c, 0xff, 0x30, 0x07 };
    CHECK(p1394_avc_response_matches(open_op, 4, r_open, 4), "an open (0xff) operand is filled in");
    printf("ok: AV/C response matching\n");
}

static void test_cfg_matches(void)
{
    const uint8_t op05[2] = { 0x05, 0x00 };
    const uint8_t r05[2] = { 0x05, 0x01 };
    const uint8_t r06[2] = { 0x06, 0x01 };
    CHECK(marvin_hw_cfg_reply_matches(op05, 2, r05, 2), "05 answers 05");
    CHECK(!marvin_hw_cfg_reply_matches(op05, 2, r06, 2), "a late 06 reply does not answer 05");
    CHECK(!marvin_hw_cfg_reply_matches(op05, 2, r05, 0), "an empty reply answers nothing");
    const uint8_t op08[2] = { 0x08, 0x00 };
    const uint8_t r08[1] = { 0x08 };
    CHECK(marvin_hw_cfg_reply_matches(op08, 2, r08, 1), "08's one-byte reply");

    const uint8_t guid[10] = { 0x80, 0x03, 0x08 };
    uint8_t r[20] = { 0x80, 0x03, 0x08, 0x00 };
    CHECK(marvin_hw_cfg_reply_matches(guid, 10, r, 20), "80 03 08 answered");
    /* what the 500-USB and 510-USB really send (2026-11-19): 80 03 01 00, then the GUID */
    const uint8_t real[20] = { 0x80, 0x03, 0x01, 0x00, 0x0e, 0x73, 0x35, 0x00, 0x12, 0x8d, 0x30, 0x00 };
    CHECK(marvin_hw_cfg_reply_matches(guid, 10, real, 20), "the real GUID reply answers 80 03 08");
    CHECK(!marvin_hw_cfg_reply_matches(guid, 10, r, 8), "too short for the 8 bytes");
    r[1] = 0x00;
    CHECK(!marvin_hw_cfg_reply_matches(guid, 10, r, 20), "the reply for index 0 is not index 3's");
    printf("ok: config reply matching\n");
}

int main(void)
{
    test_selfid_parse();
    test_ar_len();
    test_link_up();
    test_transactions();
    test_busy_camera();
    test_bus_reset_mid_transaction();
    test_ar_wrap();
    test_event_loss();
    test_event_loss_rearm();
    test_header_last();
    test_i2c();
    test_dv_image();
    test_guid_locked();
    test_guid_check();
    test_rsp_timestamp();
    test_stale_dma();
    test_keepalive();
    test_inta();
    test_ir();
    test_identity();
    test_drain();
    test_it_regs();
    test_it_start_stop();
    test_batch();
    test_matches();
    test_cfg_matches();
    printf("all p1394 tunnel tests passed\n");
    return 0;
}
