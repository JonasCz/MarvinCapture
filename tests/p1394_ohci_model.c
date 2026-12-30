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

#include "p1394_ohci_model.h"

#include <string.h>

#include "p1394_transport.h"   /* p1394_now_ms */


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

static uint32_t r1(const p1394_ohci_model_t *m) { return m->map.tgt_base + 0x10000u; }
static uint32_t r2(const p1394_ohci_model_t *m) { return m->map.tgt_base + 0x20000u; }

static int sclk(const p1394_ohci_model_t *m) { return (m->hc & P1394_HC_LPS) != 0; }

/* --- the FW3226 as PCI master, through the image's target -------------------------------------- */

static int may_master(const p1394_ohci_model_t *m)
{
    return (m->command & 4) && (m->ctl & MARVIN_PCI_CTL_PARK) && (m->ctl & MARVIN_PCI_CTL_TARGET) &&
           (m->ctl & MARVIN_PCI_CTL_ENABLE);
}

static void dma_write(p1394_ohci_model_t *m, uint32_t addr, uint32_t data)
{
    if (!may_master(m)) {
        m->dma_aborts++;
        return;
    }
    if (addr >= r1(m) && addr < r1(m) + m->map.ram_size) {
        put32(m->ram + (addr - r1(m)), data);           /* stored and forwarded */
    } else if (!(addr >= r2(m) && addr < r2(m) + 0x10000u)) {
        m->dma_aborts++;                                /* nobody claims it: master abort */
        return;
    }
    if (m->nev < MODEL_EVENTS) {
        m->ev[m->nev].addr = addr;
        m->ev[m->nev].data = data;
        m->ev[m->nev].be = 0xf;
        m->nev++;
    }
}

static uint32_t dma_read(p1394_ohci_model_t *m, uint32_t addr)
{
    if (!may_master(m)) {
        m->dma_aborts++;
        return 0xffffffffu;
    }
    if (addr >= r1(m) && addr + 4 <= r1(m) + m->map.ram_size)
        return get32(m->ram + (addr - r1(m)));
    if (addr >= r2(m) && addr < r2(m) + 0x10000u)
        return 0;
    m->dma_aborts++;
    return 0xffffffffu;
}

/* --- AR: buffer-fill mode, packets may cross into the next descriptor's buffer ----------------- */

static int ar_load(p1394_ohci_model_t *m, int c, uint32_t desc)
{
    m->ar[c].desc = desc;
    m->ar[c].req = dma_read(m, desc) & 0xffff;
    m->ar[c].data = dma_read(m, desc + 4);
    m->ar[c].branch = dma_read(m, desc + 8);
    m->ar[c].res = dma_read(m, desc + 12) & 0xffff;
    m->ar[c].have = 1;
    return 0;
}

static void ar_writeback(p1394_ohci_model_t *m, int c)
{
    dma_write(m, m->ar[c].desc + 12, (0x8000u << 16) | m->ar[c].res);
}

/* Writes one AR record; 0, or -1 when the context is not running or a buffer was not given back. */
static int ar_deliver(p1394_ohci_model_t *m, int c, const uint8_t *rec, unsigned n)
{
    if (!(m->ctx[2 + c].ctl & P1394_CTX_RUN))
        return -1;
    if (!m->ar[c].have)
        ar_load(m, c, m->ctx[2 + c].cmdptr & ~0xfu);
    for (unsigned o = 0; o < n; o += 4) {
        if (m->ar[c].res == 0) {
            ar_writeback(m, c);
            ar_load(m, c, m->ar[c].branch & ~0xfu);
            if (m->ar[c].res == 0) {        /* the host never gave it back */
                m->ar_overruns++;
                return -1;
            }
        }
        dma_write(m, m->ar[c].data + (m->ar[c].req - m->ar[c].res), get32(rec + o));
        m->ar[c].res -= 4;
    }
    ar_writeback(m, c);
    return 0;
}

static uint16_t local_id(const p1394_ohci_model_t *m) { return (uint16_t)(0xffc0u | (unsigned)m->local_phy); }
static uint16_t cam_id(const p1394_ohci_model_t *m) { return (uint16_t)(0xffc0u | (unsigned)m->remote_phy); }

/* --- bus reset and self-IDs -------------------------------------------------------------------- */

static uint32_t selfid0(unsigned phy, int link, int contender, unsigned p0)
{
    /* 10 | phy | 0 | L | gap 63 | sp S400 (2) | del 0 | c | pwr 4 | p0 p1 p2 | i 0 | m 0 */
    return 0x80000000u | (phy << 24) | ((unsigned)link << 22) | (0x3fu << 16) | (2u << 14) |
           ((unsigned)contender << 11) | (4u << 8) | (p0 << 6) | (1u << 4) | (1u << 2);
}

static void bus_reset(p1394_ohci_model_t *m)
{
    m->gen = (m->gen + 1) & 0xff;
    m->int_event |= P1394_INT_BUS_RESET;
    m->npend = 0;                         /* responses to requests before the reset never come */
    m->ctx[0].ctl &= ~P1394_CTX_ACTIVE;
    m->ctx[1].ctl &= ~P1394_CTX_ACTIVE;
    if (!(m->hc & P1394_HC_LINK_ENABLE) || !(m->link_ctl & P1394_LC_RCV_SELF_ID)) {
        m->node_id = 0;
        return;
    }
    /* the camera is phy 0 (child), we are phy 1 (root, child port 0) */
    uint32_t pk[2] = { selfid0((unsigned)m->remote_phy, 1, 0, 2), selfid0((unsigned)m->local_phy, 1, 1, 3) };
    uint32_t base = m->selfid_buf & ~0x7ffu;
    uint32_t hdr = (m->gen << 16) | 0x1234u;
    if (!m->header_last)
        dma_write(m, base, hdr);
    for (unsigned i = 0; i < 2; i++) {
        dma_write(m, base + 4 + 8 * i, pk[i]);
        dma_write(m, base + 8 + 8 * i, ~pk[i]);
    }
    if (m->header_last)
        dma_write(m, base, hdr);
    m->selfid_count = (m->gen << 16) | (5u << 2);
    m->node_id = 0x80000000u | 0x40000000u | (0x3ffu << 6) | (unsigned)m->local_phy;
    m->int_event |= P1394_INT_SELF_ID_COMPLETE;
    /* OHCI 1.1 8.4.2.3: the bus-reset packet in the AR request context */
    uint8_t rec[16];
    put32(rec, P1394_TC_PHY << 4);
    put32(rec + 4, 0);
    put32(rec + 8, m->gen << 16);
    put32(rec + 12, (uint32_t)P1394_EVT_BUS_RESET << 16);
    ar_deliver(m, 0, rec, 16);
}

void p1394_ohci_bus_reset(p1394_ohci_model_t *m)
{
    bus_reset(m);
}

/* --- the camera ---------------------------------------------------------------------------------- */

static uint32_t cam_read(p1394_ohci_model_t *m, uint32_t off)
{
    if (off >= 0xf0000400u && off < 0xf0000400u + sizeof(m->cam_rom))
        return m->cam_rom[(off - 0xf0000400u) / 4];
    if (off == 0xf0000900u)
        return m->cam_pcr[0];
    if (off == 0xf0000904u)
        return m->cam_pcr[1];
    return 0;
}

/* a packet our link sent; returns the ack */
static unsigned cam_receive(p1394_ohci_model_t *m, const uint32_t *hdr, const uint8_t *pay, unsigned plen)
{
    unsigned tcode = (hdr[0] >> 4) & 0xf, tl = (hdr[0] >> 10) & 0x3f;
    if ((uint16_t)(hdr[1] >> 16) != cam_id(m))
        return P1394_EVT_MISSING_ACK;
    unsigned long long now = p1394_now_ms();
    if (tcode == P1394_TC_WRITE_RESP) {
        if (m->busy_resps) {
            m->busy_resps--;
            return 0x14;
        }
        m->resp_taken++;
        m->busy_until_resp = 0;
        m->busy_until_ms = now + m->busy_after_resp_ms;
        return P1394_EVT_ACK_COMPLETE;
    }
    m->last_req_q0 = hdr[0];
    if ((tcode == P1394_TC_WRITE_QUADLET || tcode == P1394_TC_WRITE_BLOCK) && hdr[2] == P1394_CSR_FCP_COMMAND) {
        if (!m->fcp_first_ms)
            m->fcp_first_ms = now;
        m->fcp_labels += ((hdr[0] ^ m->last_fcp_q0) >> 10 & 0x3f) != 0;
        m->last_fcp_q0 = hdr[0];
    }
    if (m->npend >= 8 || m->busy_until_resp || now < m->busy_until_ms) {
        m->busy_acks++;
        return 0x14;   /* ack_busy_X */
    }
    switch (tcode) {
    case P1394_TC_READ_QUADLET:
        m->pend[m->npend].kind = CAM_READ;
        m->pend[m->npend].tl = tl;
        m->pend[m->npend].off = hdr[2];
        m->npend++;
        return P1394_EVT_ACK_PENDING;
    case P1394_TC_LOCK:
        if (plen != 8 || (hdr[3] & 0xffff) != 2)
            return 0x1d;   /* ack_type_error */
        {
            uint32_t arg = bswap32(get32(pay)), data = bswap32(get32(pay + 4));
            uint32_t *reg = hdr[2] == 0xf0000904u ? &m->cam_pcr[1] : hdr[2] == 0xf0000900u ? &m->cam_pcr[0] : NULL;
            uint32_t old = reg ? *reg : 0;
            if (reg && old == arg)
                *reg = data;
            m->pend[m->npend].kind = CAM_LOCK;
            m->pend[m->npend].tl = tl;
            m->pend[m->npend].data = old;
            m->npend++;
        }
        return P1394_EVT_ACK_PENDING;
    case P1394_TC_WRITE_QUADLET:
    case P1394_TC_WRITE_BLOCK:
        if (hdr[2] == P1394_CSR_FCP_COMMAND) {
            uint8_t f[64];
            unsigned n = tcode == P1394_TC_WRITE_QUADLET ? 4 : plen;
            if (n > sizeof(f))
                return 0x1d;
            m->fcp_taken++;
            if (m->mute_fcp)
                return P1394_EVT_ACK_COMPLETE;
            if (tcode == P1394_TC_WRITE_QUADLET)
                put32(f, hdr[3]);
            else
                memcpy(f, pay, n);
            f[0] = f[0] == 0x00 ? 0x09 : 0x0c;    /* CONTROL -> ACCEPTED, STATUS -> STABLE */
            m->pend[m->npend].kind = CAM_FCP_RESP;
            memcpy(m->pend[m->npend].frame, f, n);
            m->pend[m->npend].flen = n;
            m->npend++;
        }
        return P1394_EVT_ACK_COMPLETE;
    }
    return 0x1d;
}

/* The camera's answers, one poll after the request. */
static void cam_answer(p1394_ohci_model_t *m)
{
    if (m->npend && m->reset_instead_of_response) {
        m->reset_instead_of_response = 0;
        bus_reset(m);
        return;
    }
    for (int i = 0; i < m->npend; i++) {
        uint8_t rec[16 + 64 + 4];
        unsigned n;
        uint16_t src = cam_id(m), dst = local_id(m);
        if (m->pend[i].kind == CAM_READ) {
            put32(rec, (m->pend[i].tl << 10) | (1u << 8) | (P1394_TC_READ_QUADLET_RESP << 4));
            put32(rec + 4, ((uint32_t)src << 16));
            put32(rec + 8, 0);
            put32(rec + 12, bswap32(cam_read(m, m->pend[i].off)));   /* payload bytes in wire order */
            put32(rec + 16, (0x8000u | P1394_EVT_ACK_COMPLETE) << 16);
            n = 20;
            ar_deliver(m, 1, rec, n);
        } else if (m->pend[i].kind == CAM_LOCK) {
            put32(rec, (m->pend[i].tl << 10) | (1u << 8) | (P1394_TC_LOCK_RESP << 4));
            put32(rec + 4, ((uint32_t)src << 16));
            put32(rec + 8, 0);
            put32(rec + 12, (4u << 16) | 2u);
            put32(rec + 16, bswap32(m->pend[i].data));
            put32(rec + 20, (0x8000u | P1394_EVT_ACK_COMPLETE) << 16);
            ar_deliver(m, 1, rec, 24);
        } else {
            /* the FCP response: a block write to our FCP_RESPONSE, our link acks it pending */
            unsigned fl = m->pend[i].flen, padded = (fl + 3) & ~3u;
            unsigned tl = m->cam_tl;
            m->cam_tl = (m->cam_tl + 1) & 0x3f;
            put32(rec, (tl << 10) | (1u << 8) | (P1394_TC_WRITE_BLOCK << 4));
            put32(rec + 4, ((uint32_t)src << 16) | 0xffffu);
            put32(rec + 8, P1394_CSR_FCP_RESPONSE);
            put32(rec + 12, fl << 16);
            memset(rec + 16, 0, padded);
            memcpy(rec + 16, m->pend[i].frame, fl);
            put32(rec + 16 + padded, (0x8000u | P1394_EVT_ACK_PENDING) << 16);
            (void)dst;
            ar_deliver(m, 0, rec, 16 + padded + 4);
        }
    }
    m->npend = 0;
}

/* --- AT contexts ------------------------------------------------------------------------------ */

static void at_run(p1394_ohci_model_t *m, int c)
{
    uint32_t cmd = m->ctx[c].cmdptr;
    uint32_t d = cmd & ~0xfu;
    unsigned z = cmd & 0xf;
    if (z != 2 && z != 3)
        return;
    uint32_t c0 = dma_read(m, d);
    uint32_t hdr[4];
    for (int i = 0; i < 4; i++)
        hdr[i] = dma_read(m, d + 16 + 4u * (unsigned)i);
    unsigned hdr_len = c0 & 0xffff;
    uint8_t pay[256];
    unsigned plen = 0;
    uint32_t status_at = d + 12;
    if (z == 3) {
        uint32_t c2 = dma_read(m, d + 32), a = dma_read(m, d + 36);
        plen = c2 & 0xffff;
        if (plen > sizeof(pay))
            plen = sizeof(pay);
        for (unsigned o = 0; o < plen; o += 4)
            put32(pay + o, dma_read(m, a + o));
        status_at = d + 32 + 12;
    }
    unsigned tcode = (hdr[0] >> 4) & 0xf;
    (void)hdr_len;
    unsigned evt;
    if (m->int_event & P1394_INT_BUS_RESET) {
        evt = P1394_EVT_FLUSHED;           /* nothing goes out until software clears busReset */
        m->at_flushed++;
    } else {
        /* the request / response context must carry the right kind of packet */
        int is_rsp = p1394_tcode_is_response(tcode);
        /* AT response: the immediate descriptor's timeStamp (seconds 15:13, cycle 12:0) is when it
         * expires (OHCI 7.1.5.3); one already passed (or more than 4 s ahead) is dropped */
        uint32_t ts = dma_read(m, d + 12) & 0xffffu;
        uint32_t when = ((ts >> 13) & 7u) * 8000u + (ts & 0x1fffu);
        uint32_t ahead = (when + 64000u - m->cycles % 64000u) % 64000u;
        if (c == 1 && (ahead == 0 || ahead > 32000u)) {
            evt = 0x0a;   /* evt_timeout: never sent */
            m->at_timeouts++;
        } else {
            evt = is_rsp != (c == 1) ? 0x0e /* evt_unknown */ : cam_receive(m, hdr, pay, plen);
            m->at_packets[c]++;
        }
    }
    dma_write(m, status_at, (0x8000u | evt) << 16);
    m->ctx[c].ctl &= ~P1394_CTX_ACTIVE;
}

/* --- OHCI registers ---------------------------------------------------------------------------- */

static uint32_t reg_read(p1394_ohci_model_t *m, unsigned off)
{
    int link_reg = off >= 0x018 && off != 0x050 && off != 0x054 && off != 0x080 && off != 0x084 &&
                   off != 0x088 && off != 0x08c;
    if (link_reg && !sclk(m))
        return 0xffffffffu;       /* no SCLK: link-core registers read all ones (12.z2) */
    switch (off) {
    case 0x000: return 0x00010010u;
    case 0x018: return m->rom_hdr;
    case 0x01c: return 0x31333934u;
    case 0x020: return m->bus_opts;
    case 0x024: return m->cfg_guid[0];     /* FW3226: read-only, from PCI config 70 / 74 */
    case 0x028: return m->cfg_guid[1];
    case 0x0f0: return ((m->cycles / 8000u) << 25) | ((m->cycles % 8000u) << 12);
    case 0x034: return m->rom_map;
    case 0x050: case 0x054: return m->hc;
    case 0x064: return m->selfid_buf;
    case 0x068: return m->selfid_count;
    case 0x080: case 0x084: m->int_event_reads++; return m->int_event;
    case 0x088: case 0x08c: return m->int_mask;
    case 0x0e0: case 0x0e4: return m->link_ctl;
    case 0x0e8: return m->node_id;
    case 0x0ec: return m->phy_ctl;
    case 0x008: return m->at_retries;
    }
    if (off >= 0x180 && off < 0x200) {
        int c = (int)((off - 0x180) / 0x20);
        return (off & 0xc) == 0xc ? m->ctx[c].cmdptr : m->ctx[c].ctl;
    }
    if (off >= 0x400 && off < 0x500) {
        int c = (int)((off - 0x400) / 0x20);
        switch (off & 0x1f) {
        case 0x0: case 0x4: return m->irc[c].ctl;
        case 0xc: return m->irc[c].cmdptr;
        case 0x10: return m->irc[c].match;
        }
    }
    return 0;
}

static int ir_any_running(const p1394_ohci_model_t *m)
{
    for (int c = 0; c < 8; c++)
        if (m->irc[c].ctl & P1394_IR_CTX_RUN)
            return 1;
    return 0;
}

static void reg_write(p1394_ohci_model_t *m, unsigned off, uint32_t v)
{
    if (off == 0x050) {
        if (v & P1394_HC_SOFT_RESET) {
            uint32_t keep = m->hc & P1394_HC_LPS;   /* GUESS: soft reset leaves LPS (the PHY stays powered) */
            m->hc = keep;
            m->int_mask = 0;
            m->int_event = 0;
            m->link_ctl = 0;
            m->node_id = 0;
            memset(m->ctx, 0, sizeof(m->ctx));
            memset(m->ar, 0, sizeof(m->ar));
            v &= ~P1394_HC_SOFT_RESET;
        }
        m->hc |= v;
        return;
    }
    if (off == 0x054) {
        m->hc &= ~v;
        return;
    }
    if (off == 0x080) { m->int_event |= v; return; }
    if (off == 0x084) { m->int_event &= ~v; return; }
    if (off == 0x088) { m->int_mask |= v; return; }
    if (off == 0x08c) { m->int_mask &= ~v; return; }
    if (!sclk(m))
        return;                   /* link-core registers ignore writes without SCLK */
    switch (off) {
    case 0x008: m->at_retries = v; return;
    case 0x018: m->rom_hdr = v; return;
    case 0x020: m->bus_opts = v; return;
    case 0x024: m->guid_hi = v; return;   /* ignored: GUIDHi / GUIDLo read config 70 / 74 */
    case 0x028: m->guid_lo = v; return;
    case 0x034: m->rom_map = v & ~0x3ffu; return;
    case 0x064: m->selfid_buf = v & ~0x7ffu; return;
    case 0x0e0: m->link_ctl |= v; return;
    case 0x0e4: m->link_ctl &= ~v; return;
    case 0x100: m->areq_filter_hi |= v; return;
    case 0x104: m->areq_filter_hi &= ~v; return;
    case 0x0ec: {
        unsigned reg = (v >> 8) & 0xf;
        if (v & P1394_PHY_RD_REG) {
            m->phy_ctl = P1394_PHY_RD_DONE | (reg << 24) | ((uint32_t)m->phy[reg] << 16);
        } else if (v & P1394_PHY_WR_REG) {
            m->phy[reg] = (uint8_t)v;
            m->phy_ctl = 0;           /* wrReg cleared: taken */
            if (reg == 1 && (v & 0x40)) {
                m->phy[1] &= (uint8_t)~0x40;   /* IBR is self-clearing */
                bus_reset(m);
            }
        }
        return;
    }
    }
    if (off == P1394_OHCI_ISO_RECV_INT_MASK_CLEAR) { m->iso_mask_clears++; return; }
    if (off == P1394_OHCI_ISO_RECV_INT_EVENT_CLEAR) { m->iso_event_clears++; return; }
    if (off >= 0x400 && off < 0x500) {
        int c = (int)((off - 0x400) / 0x20);
        const uint32_t modes = P1394_IR_BUFFER_FILL | P1394_IR_ISOCH_HEADER | 0x38000000u;
        switch (off & 0x1f) {
        case 0x0:
            if (!(m->irc[c].ctl & (P1394_IR_CTX_RUN | P1394_IR_CTX_ACTIVE)))   /* modes only while stopped */
                m->irc[c].ctl |= v & modes & (m->ir_no_isoch_header ? ~P1394_IR_ISOCH_HEADER : ~0u);
            if (v & P1394_IR_CTX_RUN) {
                if (!(m->dv98 & (P1394_DV_IR_ON | P1394_DV_IR_RAW)))
                    m->run_with_parser_off = 1;
                m->irc[c].ctl |= P1394_IR_CTX_RUN | P1394_IR_CTX_ACTIVE;
                if (!(m->irc[c].cmdptr & 0xf))
                    m->irc[c].ctl |= P1394_IR_CTX_DEAD;       /* Z = 0: nothing to run */
            }
            return;
        case 0x4:
            m->irc[c].ctl &= ~(v & (modes | P1394_IR_CTX_RUN));
            if (v & P1394_IR_CTX_RUN)
                m->irc[c].ctl &= ~(P1394_IR_CTX_ACTIVE | P1394_IR_CTX_DEAD);
            return;
        case 0xc:
            if (!(m->irc[c].ctl & P1394_IR_CTX_RUN))
                m->irc[c].cmdptr = v;
            return;
        case 0x10:
            m->irc[c].match = v;
            return;
        }
        return;
    }
    if (off >= 0x180 && off < 0x200) {
        int c = (int)((off - 0x180) / 0x20);
        switch (off & 0x1f) {
        case 0x0:
            m->ctx[c].ctl |= v & (P1394_CTX_RUN | P1394_CTX_WAKE);
            if (c < 2 && (m->ctx[c].ctl & P1394_CTX_RUN)) {
                m->ctx[c].ctl |= P1394_CTX_ACTIVE;
                at_run(m, c);
            }
            m->ctx[c].ctl &= ~P1394_CTX_WAKE;
            return;
        case 0x4:
            m->ctx[c].ctl &= ~v;
            if (v & P1394_CTX_RUN)
                m->ctx[c].ctl &= ~P1394_CTX_ACTIVE;
            if (c >= 2 && (v & P1394_CTX_RUN))
                m->ar[c - 2].have = 0;
            return;
        case 0xc:
            if (!(m->ctx[c].ctl & P1394_CTX_RUN))
                m->ctx[c].cmdptr = v;
            if (c >= 2)
                m->ar[c - 2].have = 0;
            return;
        }
    }
}

/* --- the tunnel ------------------------------------------------------------------------------ */

/* Any I2C access to the image: the keep-alive switches the layer off if the last one is too old. */
static void i2c_access(p1394_ohci_model_t *m)
{
    unsigned long long now = p1394_now_ms();
    if (m->keepalive_limit_ms && m->last_access_ms && (m->ctl & MARVIN_PCI_CTL_ENABLE) &&
        now - m->last_access_ms > m->keepalive_limit_ms) {
        m->ctl = 0;                    /* switched off (soft): cycles refused until enabled again */
        m->keepalive_expired = 1;
    }
    m->last_access_ms = now;
}

int p1394_ohci_entry(void *user, marvin_pci_entry_t *e, marvin_pci_reply_t *r)
{
    p1394_ohci_model_t *m = user;
    memset(r, 0, sizeof(*r));
    r->tag = e->tag;
    m->entries++;
    i2c_access(m);
    m->cycles = (m->cycles + m->cycles_per_entry) % 64000u;
    switch (e->op) {
    case MARVIN_PCI_OP_CTL: {
        int parked = (m->ctl & MARVIN_PCI_CTL_PARK) != 0;
        m->ctl = (uint8_t)(e->data & ~MARVIN_PCI_CTL_CLEAR_FAULT);
        if (e->data & MARVIN_PCI_CTL_CLEAR_FAULT)
            m->keepalive_expired = 0;
        if (!parked && (m->ctl & MARVIN_PCI_CTL_PARK) && m->nstale) {
            /* the earlier session's pending writes go through as soon as the bus is granted */
            uint32_t cmd = m->command;
            m->command |= 4;
            for (unsigned i = 0; i < m->nstale; i++)
                dma_write(m, m->stale[i].addr, m->stale[i].data);
            m->command = cmd;
            m->nstale = 0;
        }
        return 0;
    }
    case MARVIN_PCI_OP_RAM_WR:
        if (e->addr + 4 > m->map.ram_size) {
            r->status = MARVIN_PCI_ST_BADOP;
            return 0;
        }
        put32(m->ram + e->addr, e->data);
        m->ram_writes++;
        return 0;
    case MARVIN_PCI_OP_RAM_RD:
        if (e->addr + 4 > m->map.ram_size) {
            r->status = MARVIN_PCI_ST_BADOP;
            return 0;
        }
        r->data = get32(m->ram + e->addr);
        return 0;
    case MARVIN_PCI_OP_CYCLE:
        break;
    default:
        r->status = MARVIN_PCI_ST_BADOP;
        return 0;
    }
    if (!(m->ctl & MARVIN_PCI_CTL_ENABLE)) {
        r->status = MARVIN_PCI_ST_REFUSED;
        return 0;
    }
    if (m->gnt_timeouts) {
        m->gnt_timeouts--;
        r->status = MARVIN_PCI_ST_NOGRANT;
        return 0;
    }
    if (e->cmd == MARVIN_PCI_CMD_CFG_RD || e->cmd == MARVIN_PCI_CMD_CFG_WR) {
        m->cfg_cycles++;
        unsigned reg = e->addr & 0xfc;
        int wr = e->cmd == MARVIN_PCI_CMD_CFG_WR;
        if (m->cfg_not_ready) {          /* still in reset: no DEVSEL#, writes are lost */
            m->cfg_not_ready--;
            m->master_aborts++;
            r->status = MARVIN_PCI_ST_MABORT;
            r->data = 0xffffffffu;
            return 0;
        }
        if (reg == 0x00 && !wr && m->cfg00_zero) {
            m->cfg00_zero--;
            r->data = 0;
        } else if (reg == 0x00)
            r->data = m->cfg00;
        else if (reg == 0x04) {
            if (wr) m->command = e->data & 0xffff;
            r->data = m->command;
        } else if (reg == 0x0c) {
            if (wr) m->latency_timer = (e->data >> 8) & 0xf8;
            r->data = m->latency_timer << 8;
        } else if (reg == 0x70 || reg == 0x74 || reg == 0x80 || reg == 0x84) {
            int k = (reg & 4) ? 1 : 0;
            if (wr && !m->cfg_guid_set[k]) {   /* write-once per power-up */
                m->cfg_guid[k] = e->data;
                m->cfg_guid_set[k] = 1;
            }
            r->data = m->cfg_guid[k];
        } else if (reg == 0x10) {
            if (wr) {
                m->bar0 = e->data & 0xfffff000u;
                m->bar0_writes++;
                m->bar0_in_window = (m->bar0 >> 18) == (m->map.tgt_base >> 18);
            }
            r->data = m->bar0;
        }
        return 0;
    }
    if (e->cmd == MARVIN_PCI_CMD_MEM_RD || e->cmd == MARVIN_PCI_CMD_MEM_WR) {
        m->mem_cycles++;
        if (!(m->command & 2) || e->addr < m->bar0 || e->addr >= m->bar0 + 0x1000u) {
            m->master_aborts++;
            r->status = MARVIN_PCI_ST_MABORT;
            r->data = 0xffffffffu;
            return 0;
        }
        unsigned off = e->addr - m->bar0;
        if (e->cmd == MARVIN_PCI_CMD_MEM_WR)
            reg_write(m, off, e->data);
        else
            r->data = reg_read(m, off);
        return 0;
    }
    r->status = MARVIN_PCI_ST_BADOP;
    return 0;
}

int p1394_ohci_inta_n(const p1394_ohci_model_t *m)
{
    /* OHCI 1.1 6.1: INTA# asserted while masterIntEnable and any IntEvent bit with its IntMask bit set */
    return !((m->int_mask & 0x80000000u) && (m->int_event & m->int_mask & 0x7fffffffu));
}

int p1394_ohci_reg_read(void *user, uint8_t reg, uint8_t *buf, unsigned n)
{
    p1394_ohci_model_t *m = user;
    i2c_access(m);
    if (reg <= 0x41 && reg + n > 0x41)
        m->reg41_reads++;
    for (unsigned i = 0; i < n; i++) {
        unsigned a = reg + i;
        uint8_t v = 0;
        if (a == 0x20) v = m->ident_id[0];
        else if (a == 0x21) v = m->ident_id[1];
        else if (a == 0x22) v = (uint8_t)m->ident_rev;
        else if (a == 0x41) v = (uint8_t)((m->bar0_in_window ? 0x80 : 0) | (m->keepalive_expired ? 0x02 : 0) |
                                          (p1394_ohci_inta_n(m) ? 0x08 : 0));
        /* as the image: the read itself clears 41 b5; the fault (code 6) and its reason stay */
        else if (a == 0x3b) v = m->keepalive_expired ? 0x02 : 0;
        else if (a == 0x3c) v = m->keepalive_expired ? 0x16 : 0;
        else if (a == 0x98) v = m->dv98;
        else if (a == 0x99) v = m->dv99;
        else if (a == 0x9a) v = m->dv9a;
        buf[i] = v;
    }
    return 0;
}

int p1394_ohci_reg_write(void *user, uint8_t reg, const uint8_t *buf, unsigned n)
{
    p1394_ohci_model_t *m = user;
    i2c_access(m);
    for (unsigned i = 0; i < n; i++) {
        if (reg + i == 0x98) {
            if (ir_any_running(m))
                m->parser_reset_while_running = 1;
            m->dv98 = buf[i] & 7;
            m->dv98_writes++;
            if (!(m->dv98 & P1394_DV_IR_ON))
                m->dv99 = 0;            /* the parser's reset clears the desync */
        }
    }
    return 0;
}

/* Encodes the queued DMA writes as stream type 2 records (type 2, then type 3 while addresses
 * continue) and feeds them to the transport. */
int p1394_ohci_poll(void *user, marvin_hw_1394_t *l, unsigned timeout_ms)
{
    p1394_ohci_model_t *m = user;
    (void)timeout_ms;
    cam_answer(m);
    unsigned n = m->nev;
    uint32_t next = 0;
    int have_next = 0;
    for (unsigned i = 0; i < n; i++) {
        uint8_t rec[9];
        unsigned rtype, len;
        if (have_next && m->ev[i].addr == next && m->ev[i].be == 0xf) {
            put32(rec, m->ev[i].data);
            rtype = 3;
            len = 4;
        } else {
            put32(rec, m->ev[i].addr);
            rec[4] = m->ev[i].be;
            put32(rec + 5, m->ev[i].data);
            rtype = 2;
            len = 9;
        }
        next = m->ev[i].addr + 4;
        have_next = 1;
        m->events_total++;
        if (m->drop_event_at > 0 && --m->drop_event_at == 0) {
            p1394_tunnel_stream_loss(l);              /* what the stream parser reports */
            /* the FPGA's serializer may go on with a type 3 (address = previous + 4): the host must
             * drop type 3 until the next type 2 (docs/reference/fpga-dv.md#host-interface); have_next stays */
            continue;
        }
        p1394_tunnel_record(l, rtype, rec, len);
    }
    /* events made while feeding (none today) stay for the next poll */
    memmove(m->ev, m->ev + n, (m->nev - n) * sizeof(m->ev[0]));
    m->nev -= n;
    return (int)n;
}

int p1394_ohci_remote_read_rom(p1394_ohci_model_t *m, unsigned i, uint32_t *val)
{
    if (!(m->hc & P1394_HC_LINK_ENABLE) || !(m->hc & P1394_HC_BIB_VALID))
        return -1;
    switch (i) {
    case 0: *val = m->rom_hdr; return 0;
    case 1: *val = 0x31333934u; return 0;
    case 2: *val = m->bus_opts; return 0;
    case 3: *val = m->guid_hi; return 0;
    case 4: *val = m->guid_lo; return 0;
    }
    if (i >= 256)
        return -1;
    *val = bswap32(dma_read(m, m->rom_map + 4 * i));   /* host memory holds it big-endian */
    return 0;
}

void p1394_ohci_model_init(p1394_ohci_model_t *m, const p1394_tunnel_config_t *map)
{
    memset(m, 0, sizeof(*m));
    if (map)
        m->map = *map;
    else
        p1394_tunnel_config_default(&m->map);
    m->ident_id[0] = 'D';
    m->ident_id[1] = 'V';
    m->ident_rev = 2;
    m->cfg00 = 0x581111c1u;
    m->phy[1] = 0x3f;
    m->phy[4] = 0x80;
    m->local_phy = 1;
    m->remote_phy = 0;
    m->cam_tl = 20;
    m->cycles = 3 * 8000u + 100u;      /* any time; 0 would hide a missing response timeStamp */
    m->cycles_per_entry = 20;
    m->latency_timer = 0x40;
    static const uint32_t rom[] = {
        0x04040000, 0x31333934, 0xf000a002, 0x00008500, 0x12345678,  /* bus info block */
        0x00030000, 0x03000085, 0x81000003, 0x17000123,              /* root dir: vendor, leaf, model */
        0x00000000,
        0x00040000, 0x00000000, 0x00000000, 0x43616e6f, 0x6e000000,  /* leaf "Canon" */
    };
    memcpy(m->cam_rom, rom, sizeof(rom));
    m->cam_pcr[0] = 0x80ff003fu;
    m->cam_pcr[1] = 0x80000000u | (63u << 16);
}
