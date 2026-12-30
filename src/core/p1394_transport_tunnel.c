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
 * The tunnel transport (p1394_transport_tunnel.h, docs/reference/host-1394.md).
 *
 * Host memory as the FW3226 sees it (defaults of p1394_tunnel_config_default, all GUESSES until
 * fpga/dv fixes them):
 *
 *   region 1 (tgt_base + 0x10000, RAM, 512 bytes, op 4 writes it, the FW3226 reads it; its writes are
 *   stored and forwarded):
 *     0x000 config ROM (38 quadlets, big-endian)     0x0a0 AT request block (48)
 *     0x0d0 AT response block (48)                   0x100 AR request descriptors (2 x 16)
 *     0x120 AR response descriptors (2 x 16)         0x140 AT request payload (128)
 *     0x1c0 AT response payload (64)
 *   region 2 (tgt_base + 0x20000, write-through: forwarded as events, reads 0):
 *     0x0000 self-ID buffer (2 KB)  0x1000 AR request buffers (2 x 8 KB)  0x5000 AR response (2 x 8 KB)
 *
 * AT packets go out one at a time, cold-started from one descriptor block per context, as the
 * vendor transport does: ContextControlClear run, descriptors into the RAM, CommandPtr, run|wake.
 * Their xferStatus writeback is an event at the block's last descriptor. AR packets are rebuilt
 * from the write-through quadlets in write order (a packet may cross from one buffer into the
 * other); after a loss the next resCount writeback (which the HC makes after every packet) gives
 * the next packet boundary.
 */

#include "p1394_transport_tunnel.h"
#include "marvin_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static p1394_tunnel_t *T(marvin_hw_1394_t *l)
{
    return (p1394_tunnel_t *)l->tp_ctx;
}

/* OHCI descriptor control words (OHCI 1.1 7.1 / 8.1; the vendor's values) */
#define DESC_OUTPUT_MORE_IMM  0x02000000u   /* cmd 0, key 2 (immediate) */
#define DESC_OUTPUT_LAST_IMM  0x120c0000u   /* cmd 1, key 2, b = 3 */
#define DESC_OUTPUT_LAST      0x100c0000u   /* cmd 1, b = 3 */
#define DESC_INPUT_MORE_AR    0x280c0000u   /* cmd 2, s = 1, b = 3 */

#define FALLBACK_GUID_HI 0xfb82ad03u        /* the vendor transport's, for a device without a GUID */
#define FALLBACK_GUID_LO 0x128d3000u

void p1394_tunnel_config_default(p1394_tunnel_config_t *c)
{
    memset(c, 0, sizeof(*c));
    c->pci_setup = 1;
    c->cfg_base = 0;                 /* IDSEL strapped (docs/board-schematic.md#38-pci-between-the-fpga-and-the-fw3226) */
    c->pci_id = 0x581111c1u;         /* Agere FW322/323 (docs/reference/fpga-dv.md: the FW3226's config 00) */
    c->pci_ready_ms = 1000;          /* PCI 2.2: up to 2^25 clocks (1 s at 33 MHz) after RST# */
    c->bar0 = 0x02000000u;           /* GUESS: any 4 KB aligned address outside the target window */
    c->tgt_base = 0x01000000u;       /* docs/reference/fpga-dv.md#target-host-memory TGT_BASE default */
    c->ram_size = 512;               /* one M4K, 128 quadlets (docs/reference/fpga-dv.md#target-host-memory) */
    c->rom_off = 0x000;
    c->atreq_off = 0x0a0;
    c->atrsp_off = 0x0d0;
    c->arreq_desc_off = 0x100;
    c->arrsp_desc_off = 0x120;
    c->atreq_pay_off = 0x140;
    c->atreq_pay_max = 128;          /* dvout: P1394_DVOUT_ATREQ_PAY_MAX */
    c->atrsp_pay_off = 0x1c0;
    c->atrsp_pay_max = 64;
    c->selfid_off = 0x0000;
    c->arreq_buf_off = 0x1000;
    c->arrsp_buf_off = 0x5000;
    c->ar_buf_size = 0x2000;
    c->cycle_master = 1;
    c->bib_image_valid = 1;          /* GUESS: OHCI 1.1 answers config ROM reads only with it set */
    c->phy_disable_ports = 0x06;     /* the vendor's: ports 1 and 2 (only port 0 has a socket) */
    c->at_retries = 0x40000fffu;     /* the vendor's */
    c->lps_tries = 40;
    c->gnt_retries = 5;              /* status 7 = bus not granted in ~2.2 ms, nothing driven: safe to repeat */
    c->guid_cfg = 1;                 /* FW3226: GUID through PCI config 70/74 (round 4) */
    c->rsp_timeout_cycles = 8000;    /* 1 s: tested on hardware (round 4); Linux uses its split timeout */
    c->keepalive_ms = 500;           /* well below the dv layer's 2.2 s; one 1-byte I2C read */
    c->ir_context = 0;
    c->ir_desc_off = 0x000;          /* dv.v: 16 INPUT_MORE at region-0 offsets 0x000-0x0ff */
    c->ir_fwd_writebacks = 0;
    c->ir_stop_tries = 20;
    c->ir_raw = 0;
    c->ident[0] = 'D';
    c->ident[1] = 'V';
    c->it_context = 0;
    c->it_desc_off = 0x1000;         /* docs/reference/fpga-dv.md#it-descriptors: 16 blocks at region-0 offset 0x1000 + 64 k */
    c->int_mask = P1394_INT_UNRECOVERABLE | P1394_INT_CYCLE_TOO_LONG | P1394_INT_POSTED_WRITE_ERR |
                  P1394_INT_REG_ACCESS_FAIL;
}

/* The one place that owns the order of the 1394 GUID we publish (PCI config 70/74, OHCI GUIDHi/Lo, the
 * bus info block of the config ROM): the VENDOR DRIVER's order, i.e. the two 32-bit halves swapped
 * against IEEE EUI-64 (70 = bswap(guid_hi), 74 = bswap(guid_lo); the 700 gives 03969536 00308d12, IEEE
 * would be 00308d12 03969536). Owner's decision (2026-12-19): vendor compatibility. 70/74 are write-once
 * per power-up, so a box that ran the vendor driver already holds exactly our value: no power cycle,
 * faster open. The "company id" slot then holds chip-id bytes, which is non-standard but unique. */
void p1394_tunnel_guid(const marvin_hw_device_t *dev, uint32_t *hi, uint32_t *lo)
{
    uint32_t h = dev && dev->have_guid ? dev->guid_hi : FALLBACK_GUID_HI;
    uint32_t w = dev && dev->have_guid ? dev->guid_lo : FALLBACK_GUID_LO;
    *hi = bswap32(h);
    *lo = bswap32(w);
}

static uint32_t r1(const p1394_tunnel_t *t) { return t->cfg.tgt_base + 0x10000u; }
static uint32_t r2(const p1394_tunnel_t *t) { return t->cfg.tgt_base + 0x20000u; }

/* --- entries ---------------------------------------------------------------------------------- */

/* the core does not link the engine: names of the reply status codes (marvin_pci_status_text) */
static const char *status_name(unsigned s)
{
    static const char *const n[] = { "ok", "master abort", "target abort", "retry limit", "fault / switched off",
                                     "refused", "bad op", "grant timeout" };
    return s < sizeof(n) / sizeof(n[0]) ? n[s] : "unknown";
}

const char *p1394_tunnel_layer_text(uint8_t off_why, uint8_t code, char *out, size_t cap)
{
    static const char *const codes[] = {
        NULL, "a PCI cycle did not end (watchdog)", "another driver on AD", "another driver on C/BE#",
        "another driver on FRAME# / IRDY#", "another driver on TRDY# / DEVSEL# / STOP#", NULL, "another driver on PAR"
    };
    code &= 0x0f;
    if (code < sizeof(codes) / sizeof(codes[0]) && codes[code])
        snprintf(out, cap, "PCI fault: %s", codes[code]);
    else if (off_why & 0x02)
        snprintf(out, cap, "keep-alive expired: the computer did not talk to the device for 2 s");
    else if (off_why & 0x01)
        snprintf(out, cap, "the device's interlock (PA3) switched it off");
    else if (off_why & 0x08)
        snprintf(out, cap, "PCI fault: another driver on GNT#");
    else if (off_why & 0x04)
        snprintf(out, cap, "switched off by the computer");
    else
        snprintf(out, cap, "reason unknown (fault code %u)", code);
    return out;
}

/* The image's PCI layer is off or faulted: no register, AV/C command or picture gets through until the link
 * comes up again. Says why, once; p1394_tunnel_t.layer_off stops everything after it (run()). */
static void layer_lost(p1394_tunnel_t *t, const char *seen_by)
{
    if (t->layer_off)
        return;
    t->layer_off = 1;
    uint8_t b[8] = { 0 };       /* 3b why, 3c-3f status word, 40, 41, 42 */
    t->last_io_ms = p1394_now_ms();
    if (!t->io.reg_read || t->io.reg_read(t->io.user, P1394_DV_R_OFF_WHY, b, sizeof(b)) != 0) {
        snprintf(t->layer_why, sizeof(t->layer_why), "reason unknown, its registers cannot be read");
        marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: FAULT: the device's FireWire side (PCI layer) is off (%s; seen by: %s)\n",
                    t->layer_why, seen_by);
        return;
    }
    p1394_tunnel_layer_text(b[0], b[1], t->layer_why, sizeof(t->layer_why));
    marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: FAULT: the device's FireWire side (PCI layer) is off: %s (seen by: %s; "
                "registers 3b = %02x, 3c-3f = %02x %02x %02x %02x, 40 = %02x, 41 = %02x, 42 = %02x). Nothing gets "
                "through until the link is brought up again\n", t->layer_why, seen_by, b[0], b[1], b[2], b[3], b[4],
                b[5], b[6], b[7]);
}

static int run(p1394_tunnel_t *t, marvin_pci_entry_t *e, marvin_pci_reply_t *r, const char *what)
{
    if (t->layer_off && e->op == MARVIN_PCI_OP_CYCLE) {
        t->cycle_errors++;              /* it would be refused: reported once (layer_lost()) */
        t->last_status = MARVIN_PCI_ST_REFUSED;
        return -1;
    }
    t->entries++;
    t->last_io_ms = p1394_now_ms();   /* an entry is I2C traffic: it feeds the image's keep-alive */
    if (t->io.entry(t->io.user, e, r) != 0) {
        t->entry_failures++;
        marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: no reply to %s\n", what);
        return -1;
    }
    for (unsigned n = 0; r->status == MARVIN_PCI_ST_NOGRANT && n < t->cfg.gnt_retries; n++) {
        t->gnt_timeouts++;
        p1394_sleep_ms(n < 2 ? 1 : 5);
        t->entries++;
        if (t->io.entry(t->io.user, e, r) != 0) {
            t->entry_failures++;
            marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: no reply to %s (retry after a grant timeout)\n", what);
            return -1;
        }
    }
    if (r->status != MARVIN_PCI_ST_OK) {
        t->cycle_errors++;
        t->last_status = r->status;
        if (r->status == MARVIN_PCI_ST_NOGRANT) {
            t->gnt_timeouts++;
            marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: %s: bus not granted (status 7) after %u retries: PCI bus stuck "
                        "or busy (registers 42, 3c-3f)\n", what, t->cfg.gnt_retries);
        } else {
            marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: %s: status %u (%s)\n", what, r->status,
                        status_name(r->status));
        }
        if (r->status == MARVIN_PCI_ST_FAULT || r->status == MARVIN_PCI_ST_REFUSED)
            layer_lost(t, what);
        return -1;
    }
    return 0;
}

static int mem_cycle(p1394_tunnel_t *t, int wr, uint32_t addr, uint32_t *val)
{
    marvin_pci_entry_t e = { .op = MARVIN_PCI_OP_CYCLE, .cmd = wr ? MARVIN_PCI_CMD_MEM_WR : MARVIN_PCI_CMD_MEM_RD,
                          .be = 0xf, .addr = addr, .data = wr ? *val : 0 };
    marvin_pci_reply_t r;
    if (run(t, &e, &r, wr ? "memory write" : "memory read") != 0)
        return -1;
    if (!wr)
        *val = r.data;
    return 0;
}

int p1394_tunnel_cfg_write(p1394_tunnel_t *t, unsigned reg, uint32_t val)
{
    marvin_pci_entry_t e = { .op = MARVIN_PCI_OP_CYCLE, .cmd = MARVIN_PCI_CMD_CFG_WR, .be = 0xf,
                          .flags = MARVIN_PCI_FLAGS_CFG, .addr = t->cfg.cfg_base | reg, .data = val };
    marvin_pci_reply_t r;
    return run(t, &e, &r, "configuration write");
}

int p1394_tunnel_cfg_read(p1394_tunnel_t *t, unsigned reg, uint32_t *val)
{
    marvin_pci_entry_t e = { .op = MARVIN_PCI_OP_CYCLE, .cmd = MARVIN_PCI_CMD_CFG_RD, .be = 0xf,
                          .flags = MARVIN_PCI_FLAGS_CFG, .addr = t->cfg.cfg_base | reg };
    marvin_pci_reply_t r;
    if (run(t, &e, &r, "configuration read") != 0)
        return -1;
    *val = r.data;
    return 0;
}

int p1394_tunnel_ram_write(p1394_tunnel_t *t, uint32_t off, uint32_t val)
{
    if (off + 4 > t->cfg.ram_size)
        return -1;
    marvin_pci_entry_t e = { .op = MARVIN_PCI_OP_RAM_WR, .be = 0xf, .addr = off, .data = val };
    marvin_pci_reply_t r;
    return run(t, &e, &r, "RAM write");
}

/* n quadlets into the target RAM from off on: batched through io.entry_batch when the io has it on
 * (review S2: an AT packet is ~10-20 RAM writes), else one entry each. */
#define P1394_TUNNEL_PAY_MAX_Q 128   /* the target RAM (512 bytes) in quadlets: no payload is larger */

static int ram_write_n(p1394_tunnel_t *t, uint32_t off, const uint32_t *v, unsigned n)
{
    if (off + 4u * n > t->cfg.ram_size)
        return -1;
    if (t->io.entry_batch && n >= 2) {
        marvin_pci_entry_t e[32];
        unsigned done = 0;
        while (done < n) {
            unsigned k = n - done < 32 ? n - done : 32;
            for (unsigned i = 0; i < k; i++)
                e[i] = (marvin_pci_entry_t){ .op = MARVIN_PCI_OP_RAM_WR, .be = 0xf, .addr = off + 4u * (done + i),
                                          .data = v[done + i] };
            int r = t->io.entry_batch(t->io.user, e, k);
            if (r == 0)
                break;                  /* batching off: the rest one by one */
            t->last_io_ms = p1394_now_ms();
            if (r < 0 || (unsigned)r != k) {
                t->entry_failures++;
                marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: batched RAM write failed\n");
                return -1;
            }
            t->entries += k;
            t->batched += k;
            done += k;
        }
        v += done;
        off += 4u * done;
        n -= done;
    }
    for (unsigned i = 0; i < n; i++)
        if (p1394_tunnel_ram_write(t, off + 4u * i, v[i]) != 0)
            return -1;
    return 0;
}

int p1394_tunnel_ctl(p1394_tunnel_t *t, uint8_t ctl)
{
    marvin_pci_entry_t e = { .op = MARVIN_PCI_OP_CTL, .data = ctl };
    marvin_pci_reply_t r;
    return run(t, &e, &r, "control write");
}

/* An image register read (I2C), counted as keep-alive traffic. */
static int img_read(p1394_tunnel_t *t, uint8_t reg, uint8_t *buf, unsigned n)
{
    t->last_io_ms = p1394_now_ms();
    return t->io.reg_read(t->io.user, reg, buf, n);
}

static int keepalive(p1394_tunnel_t *t)
{
    if (!t->cfg.keepalive_ms || !t->io.reg_read)
        return 0;
    if (!t->fault_pending && t->last_io_ms && p1394_now_ms() - t->last_io_ms < t->cfg.keepalive_ms)
        return t->layer_off ? -1 : 0;
    uint8_t st = 0;
    t->fault_pending = 0;
    t->keepalives++;
    if (img_read(t, P1394_DV_R_STATUS, &st, 1) != 0) {
        marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: keep-alive read of register 41 failed\n");
        return -1;
    }
    t->status41 = st;
    if (t->cfg.int_mask && t->int_armed && !(st & P1394_DV_ST_INTA))
        t->inta_pending = 1;      /* INTA# low: a notice may have been missed */
    if (st & (P1394_DV_ST_KEEPALIVE | P1394_DV_ST_FAULT))
        layer_lost(t, "register 41");
    return t->layer_off ? -1 : 1;
}

int p1394_tunnel_keepalive(marvin_hw_1394_t *l)
{
    return keepalive(T(l));
}

static int tun_reg_write(marvin_hw_1394_t *l, uint16_t off, uint32_t val)
{
    p1394_tunnel_t *t = T(l);
    return mem_cycle(t, 1, t->cfg.bar0 + off, &val);
}

static int tun_reg_read_send(marvin_hw_1394_t *l, uint16_t off)
{
    p1394_tunnel_t *t = T(l);
    uint32_t v = 0;
    if (mem_cycle(t, 0, t->cfg.bar0 + off, &v) != 0)
        return -1;
    p1394_rx_reg_reply(l, off, v);
    return 0;
}

static int rd(marvin_hw_1394_t *l, uint16_t off, uint32_t *v)
{
    return p1394_reg_read(l, off, v);
}

/* --- PHY (OHCI 1.1 5.12) ------------------------------------------------------------------------ */

static int tun_phy_read(marvin_hw_1394_t *l, unsigned reg, uint8_t *val)
{
    uint32_t v = 0;
    if (p1394_reg_write(l, P1394_OHCI_PHY_CONTROL, P1394_PHY_RD_REG | (reg << 8)) != 0)
        return -1;
    for (int i = 0; i < 10; i++) {
        if (rd(l, P1394_OHCI_PHY_CONTROL, &v) != 0)
            return -1;
        if ((v & P1394_PHY_RD_DONE) && ((v >> 24) & 0xf) == reg) {
            *val = (uint8_t)(v >> 16);
            return 0;
        }
        p1394_sleep_ms(1);
    }
    marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: PHY register %u read: no rdDone (PhyControl %08x)\n", reg, v);
    return -1;
}

static int tun_phy_write(marvin_hw_1394_t *l, unsigned reg, uint8_t val, unsigned delay_ms)
{
    uint32_t v = 0;
    if (delay_ms)
        p1394_sleep_ms(delay_ms);
    if (p1394_reg_write(l, P1394_OHCI_PHY_CONTROL, P1394_PHY_WR_REG | (reg << 8) | val) != 0)
        return -1;
    for (int i = 0; i < 10; i++) {          /* wrReg clears when the PHY has taken it */
        if (rd(l, P1394_OHCI_PHY_CONTROL, &v) != 0)
            return -1;
        if (!(v & P1394_PHY_WR_REG))
            return 0;
        p1394_sleep_ms(1);
    }
    marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: PHY register %u write: wrReg stays set\n", reg);
    return -1;
}

/* --- receiving: event records -> DMA writes ------------------------------------------------------ */

static void ar_reset(p1394_tunnel_t *t, int c, int resync)
{
    t->ar[c].len = 0;
    t->ar[c].next = 0;
    t->ar[c].resync = resync;
}

static uint32_t ar_buf(const p1394_tunnel_t *t, int c, int k)
{
    return r2(t) + (c ? t->cfg.arrsp_buf_off : t->cfg.arreq_buf_off) + (uint32_t)k * t->cfg.ar_buf_size;
}

/* Hands every complete AR record in the reassembly buffer up. */
static void ar_parse(p1394_tunnel_t *t, int c)
{
    marvin_hw_1394_t *l = t->l;
    while (t->ar[c].len >= 4) {
        uint8_t *b = t->ar[c].buf;
        uint32_t q0 = get32(b);
        unsigned tcode = (q0 >> 4) & 0xf;
        int block = tcode == P1394_TC_WRITE_BLOCK || tcode == P1394_TC_READ_BLOCK_RESP ||
                    tcode == P1394_TC_LOCK || tcode == P1394_TC_LOCK_RESP;
        if (block && t->ar[c].len < 16)
            return;
        unsigned n = p1394_ar_record_len(q0, block ? get32(b + 12) : 0);
        if (n == 0 || n > sizeof(t->ar[c].buf)) {
            t->ar[c].errors++;
            marvin_logf(MARVIN_LOG_WARN, "p1394 tunnel: AR %s stream lost sync (quadlet %08x)\n",
                        c ? "response" : "request", q0);
            ar_reset(t, c, 1);
            return;
        }
        if (t->ar[c].len < n)
            return;
        t->ar[c].packets++;
        if (tcode == P1394_TC_PHY && !c) {
            unsigned evt = (get32(b + n - 4) >> 16) & 0x1f;
            if (evt == P1394_EVT_BUS_RESET) {
                /* OHCI 1.1 8.4.2.3: the synthesized bus-reset packet, generation in quadlet 2 23:16 */
                t->reset_pending = 1;
                p1394_rx_bus_reset(l, (int)((get32(b + 8) >> 16) & 0xff));
            }
        }
        p1394_rx_ar_packet(l, c, b, n);
        t->ar[c].len -= n;
        memmove(b, b + n, t->ar[c].len);
    }
}

static void ar_quadlet(p1394_tunnel_t *t, int c, uint32_t addr, uint32_t data)
{
    if (t->ar[c].resync == 1)
        return;                                   /* waiting for a boundary */
    if (t->ar[c].resync == 2) {
        if (addr != t->ar[c].sync)
            return;
        t->ar[c].resync = 0;
        t->ar[c].len = 0;
    } else if (t->ar[c].next && addr != t->ar[c].next) {
        t->ar[c].errors++;
        marvin_logf(MARVIN_LOG_WARN, "p1394 tunnel: AR %s write at %08x, expected %08x: resynchronising\n",
                    c ? "response" : "request", addr, t->ar[c].next);
        ar_reset(t, c, 1);
        return;
    }
    if (t->ar[c].len + 4 > sizeof(t->ar[c].buf)) {
        t->ar[c].errors++;
        ar_reset(t, c, 1);
        return;
    }
    put32(t->ar[c].buf + t->ar[c].len, data);
    t->ar[c].len += 4;
    uint32_t next = addr + 4;
    for (int k = 0; k < 2; k++)                   /* the end of one buffer: the other one follows */
        if (next == ar_buf(t, c, k) + t->cfg.ar_buf_size)
            next = ar_buf(t, c, k ^ 1);
    t->ar[c].next = next;
    ar_parse(t, c);
}

/* An AR descriptor's status/resCount writeback (quadlet 3): the buffer is filled up to
 * reqCount - resCount. That is a packet boundary, except when the buffer is full: a packet may go on in the other
 * buffer, so a resync waits for a writeback with room left. */
static void ar_desc_status(p1394_tunnel_t *t, int c, int k, uint32_t q3)
{
    unsigned res = q3 & 0xffff;
    if (res == 0) {
        t->rearm |= 1u << (2 * c + k);            /* full: give it back to the HC (pump / at_send) */
    } else if (t->ar[c].resync == 1) {
        t->ar[c].resync = 2;
        t->ar[c].sync = ar_buf(t, c, k) + (t->cfg.ar_buf_size - res);
        t->ar[c].len = 0;
    }
}

static void selfid_write(p1394_tunnel_t *t, unsigned i, uint32_t data)
{
    if (i >= 512)
        return;
    if (i == 1) {
        /* the first self-ID quadlet of a new reset: what the previous one left is stale (the
         * header, quadlet 0, may come before or after the packets: GUESS, either works) */
        memset(t->selfid_valid + 1, 0, sizeof(t->selfid_valid) - 1);
    }
    t->selfid[i] = data;
    t->selfid_valid[i] = 1;
    if (i == 0) {
        t->reset_pending = 1;
        p1394_rx_bus_reset(t->l, (int)((data >> 16) & 0xff));
    }
}

void p1394_tunnel_dma_write(p1394_tunnel_t *t, uint32_t addr, unsigned be, uint32_t data)
{
    const p1394_tunnel_config_t *c = &t->cfg;
    if (t->draining) {
        t->stale_events++;    /* left from an earlier session: no context of ours is running yet */
        return;
    }
    t->events++;
    (void)be;   /* the FW3226 writes whole quadlets everywhere we point it (GUESS; partial lanes kept as is) */

    if (addr >= r1(t) && addr < r1(t) + c->ram_size) {
        uint32_t o = addr - r1(t);
        if (t->at_status_pci && addr == t->at_status_pci) {
            t->at_status_pci = 0;
            p1394_rx_at_status(t->l, (int)((data >> 16) & 0x1f));
            return;
        }
        for (int ctx = 0; ctx < 2; ctx++) {
            uint32_t d = ctx ? c->arrsp_desc_off : c->arreq_desc_off;
            for (int k = 0; k < 2; k++)
                if (o == d + 16u * (unsigned)k + 12u) {
                    ar_desc_status(t, ctx, k, data);
                    return;
                }
        }
        return;   /* other RAM writes (e.g. the xferStatus of a packet we gave up on) */
    }
    if (addr >= r2(t) && addr < r2(t) + 0x10000u) {
        uint32_t o = addr - r2(t);
        if (o >= P1394_DV_IR_RAW_OFF) {             /* the IR context in raw mode (98 b2) */
            t->ir_raw_quadlets++;
            if (t->ir_raw_fn)
                t->ir_raw_fn(t->ir_raw_user, o - P1394_DV_IR_RAW_OFF, data);
            return;
        }
        if (o >= c->selfid_off && o < c->selfid_off + 2048u) {
            selfid_write(t, (o - c->selfid_off) / 4, data);
            return;
        }
        for (int ctx = 0; ctx < 2; ctx++) {
            uint32_t b = ctx ? c->arrsp_buf_off : c->arreq_buf_off;
            if (o >= b && o < b + 2 * c->ar_buf_size) {
                ar_quadlet(t, ctx, addr, data);
                return;
            }
        }
    }
    t->unknown_writes++;
}

void p1394_tunnel_record(marvin_hw_1394_t *l, unsigned rtype, const uint8_t *p, unsigned len)
{
    p1394_tunnel_t *t = T(l);
    /* type 1 (replies) never gets here: the entry path takes them (p1394_tunnel_io_i2c) */
    if (rtype == 2 && len >= 9) {
        uint32_t addr = get32(p);
        t->ev_next = addr + 4;
        t->ev_valid = 1;
        p1394_tunnel_dma_write(t, addr, p[4], get32(p + 5));
    } else if (rtype == 3 && len >= 4) {
        /* address = the previous event + 4. After a lost packet, or events the image discarded
         * while streams were off, the record before it is not known: drop type 3 until the next
         * type 2 (stream_loss clears ev_valid) */
        if (!t->ev_valid) {
            t->events_type3_dropped++;
            return;
        }
        uint32_t addr = t->ev_next;
        t->ev_next += 4;
        p1394_tunnel_dma_write(t, addr, 0xf, get32(p));
    } else if (rtype == 4 && len >= 6) {
        /* notice: kind, arg, u32 uptime. kind 1 = INTA# changed (arg = new level), kind 2 = fault
         * (arg = off reasons b7:4, fault code b3:0). Does not touch the event sequence. */
        t->notices++;
        t->notice_uptime = get32(p + 2);
        if (p[0] == 1) {
            t->inta_level = p[1] & 1;
            t->inta_changes++;
            if (!t->inta_level && t->cfg.int_mask && t->int_armed)
                t->inta_pending = 1;     /* handled by the next pump (no register cycle from inside a record) */
        } else if (p[0] == 2) {
            t->fault_notices++;
            t->last_fault = p[1];
            t->fault_pending = 1;        /* the next pump reads register 41 (no register access from inside a record) */
        } else if (p[0] == 3) {
            t->events_lost++;
            marvin_logf(MARVIN_LOG_WARN, "p1394 tunnel: the image dropped event records (not read in time; %lu so far)\n",
                        t->events_lost);
            p1394_tunnel_stream_loss(l);
        }
    }
}

void p1394_tunnel_stream_loss(marvin_hw_1394_t *l)
{
    p1394_tunnel_t *t = T(l);
    t->ev_valid = 0;
    for (int c = 0; c < 2; c++)
        ar_reset(t, c, 1);
    if (t->ar_up)
        t->loss_check = 1;
}

/* --- pump, AT ------------------------------------------------------------------------------------- */

static int ar_desc_write(p1394_tunnel_t *t, int c, int k)
{
    const p1394_tunnel_config_t *cf = &t->cfg;
    uint32_t d = c ? cf->arrsp_desc_off : cf->arreq_desc_off;
    uint32_t q[4] = { DESC_INPUT_MORE_AR | cf->ar_buf_size, ar_buf(t, c, k),
                      (r1(t) + d + 16u * (unsigned)(k ^ 1)) | 1u, cf->ar_buf_size };
    for (int i = 0; i < 4; i++)
        if (p1394_tunnel_ram_write(t, d + 16u * (unsigned)k + 4u * (unsigned)i, q[i]) != 0)
            return -1;
    return 0;
}

/* Events were lost: what they may have said is read back. The image stores the descriptor writebacks in its RAM
 * whether or not the event record came through; IntEvent keeps a bus reset and the masked interrupts. */
static void after_loss(p1394_tunnel_t *t)
{
    marvin_hw_1394_t *l = t->l;
    t->loss_check = 0;
    for (int b = 0; b < 4; b++) {
        uint32_t d = b / 2 ? t->cfg.arrsp_desc_off : t->cfg.arreq_desc_off;
        marvin_pci_entry_t e = { .op = MARVIN_PCI_OP_RAM_RD, .be = 0xf, .addr = d + 16u * (unsigned)(b % 2) + 12u };
        marvin_pci_reply_t r;
        if (run(t, &e, &r, "RAM read") != 0) {
            t->loss_check = 1;                    /* again at the next pump */
            return;
        }
        if ((r.data & 0xffff) == 0)
            t->rearm |= 1u << b;
    }
    uint32_t ev = 0, cnt = 0;
    if (rd(l, P1394_OHCI_INT_EVENT_SET, &ev) != 0) {
        t->loss_check = 1;
        return;
    }
    if ((ev & P1394_INT_BUS_RESET) && !t->reset_pending && rd(l, P1394_OHCI_SELF_ID_COUNT, &cnt) == 0) {
        t->reset_pending = 1;
        p1394_rx_bus_reset(l, (int)((cnt >> 16) & 0xff));
    }
    if (t->cfg.int_mask && t->int_armed)
        t->inta_pending = 1;
}

/* Gives full AR buffers back: resCount = reqCount again. (OHCI 8.4.2: software recycles a buffer
 * by restoring resCount; the HC reads it when it branches there.) */
static void do_rearm(p1394_tunnel_t *t)
{
    if (t->loss_check)
        after_loss(t);
    for (int b = 0; b < 4 && t->rearm; b++) {
        if (!(t->rearm & (1u << b)))
            continue;
        int c = b / 2, k = b % 2;
        uint32_t d = c ? t->cfg.arrsp_desc_off : t->cfg.arreq_desc_off;
        if (p1394_tunnel_ram_write(t, d + 16u * (unsigned)k + 12u, t->cfg.ar_buf_size) == 0)
            t->rearm &= ~(1u << b);               /* else again at the next pump */
    }
}

/* INTA# asserted (a notice with level 0, or 41 b3 low at a keep-alive): read IntEvent, handle and clear the
 * masked bits, again until none is left, then check the live level (41 b3). INTA# is level-sensitive: an
 * event that comes while it is still low makes no new edge, so the loop runs until the line is high again
 * (bounded; the keep-alive's 41 read re-arms it if it is not). OHCI 1.1 6.1; Linux firewire-ohci irq_handler
 * as the cross-check (cycleTooLong: cycleMaster set again). */
static void inta_service(p1394_tunnel_t *t)
{
    marvin_hw_1394_t *l = t->l;
    uint32_t mask = t->cfg.int_mask & ~P1394_INT_MASTER_ENABLE;
    if (!t->inta_pending || !mask || !t->int_armed)
        return;
    t->inta_pending = 0;
    for (int round = 0; round < 4; round++) {
        uint32_t ev = 0;
        t->int_services++;
        if (rd(l, P1394_OHCI_INT_EVENT_SET, &ev) != 0) {
            t->inta_pending = 1;           /* try again at the next pump */
            return;
        }
        ev &= mask;
        if (ev) {
            t->int_last = ev;
            if (p1394_reg_write(l, P1394_OHCI_INT_EVENT_CLEAR, ev) != 0) {
                t->inta_pending = 1;
                return;
            }
            if (ev & P1394_INT_UNRECOVERABLE)
                t->int_unrecoverable++;
            if (ev & P1394_INT_POSTED_WRITE_ERR)
                t->int_posted_write_err++;
            if (ev & P1394_INT_REG_ACCESS_FAIL)
                t->int_reg_access_fail++;
            if (ev & P1394_INT_CYCLE_TOO_LONG) {
                t->int_cycle_too_long++;
                /* the HC cleared cycleMaster: isochronous cycles stop until it is set again */
                if (t->cfg.cycle_master)
                    p1394_reg_write(l, P1394_OHCI_LINK_CONTROL_SET, P1394_LC_CYCLE_MASTER);
            }
            marvin_logf(MARVIN_LOG_WARN, "p1394 tunnel: interrupt (INTA#): IntEvent %08x%s%s%s%s\n", ev,
                        (ev & P1394_INT_UNRECOVERABLE) ? " unrecoverableError (a DMA context is dead)" : "",
                        (ev & P1394_INT_CYCLE_TOO_LONG) ? " cycleTooLong (cycle master set again)" : "",
                        (ev & P1394_INT_POSTED_WRITE_ERR) ? " postedWriteErr" : "",
                        (ev & P1394_INT_REG_ACCESS_FAIL) ? " regAccessFail" : "");
            continue;                      /* read again: another event may have come meanwhile */
        }
        uint8_t st = P1394_DV_ST_INTA;
        if (!t->io.reg_read || img_read(t, P1394_DV_R_STATUS, &st, 1) != 0 || (st & P1394_DV_ST_INTA))
            return;                        /* high again (or not readable: the keep-alive checks later) */
        /* low with no masked event pending: an unmasked bit cannot assert it (masterIntEnable gates all);
         * a new event between the read and now: once more */
    }
    t->inta_pending = 1;                   /* still low after 4 rounds: the next pump tries again */
}

/* Waits for event records. A long wait is cut into pieces of at most keepalive_ms with the
 * keep-alive read between them, so a host that only pumps keeps the dv layer on. */
static int tun_pump(marvin_hw_1394_t *l, unsigned timeout_ms)
{
    p1394_tunnel_t *t = T(l);
    do_rearm(t);
    keepalive(t);
    inta_service(t);
    if (!t->io.poll) {
        p1394_sleep_ms(timeout_ms < 5 ? timeout_ms : 5);
        keepalive(t);
        inta_service(t);
        return 0;
    }
    unsigned left = timeout_ms;
    int n;
    for (;;) {
        unsigned chunk = left;
        if (t->cfg.keepalive_ms && chunk > t->cfg.keepalive_ms)
            chunk = t->cfg.keepalive_ms;
        n = t->io.poll(t->io.user, l, chunk);
        do_rearm(t);
        keepalive(t);
        inta_service(t);
        if (n != 0 || chunk >= left)
            break;
        left -= chunk;
    }
    return n;
}

/* AT response expiry (OHCI 1.1 7.1.5.3): the HC drops a response whose timeStamp (seconds 15:13,
 * cycle 12:0) has passed (evt_timeout); 0 is "passed" most of the time. Now (CycleTimer) +
 * rsp_timeout_cycles. -1 if the cycle timer cannot be read. */
static int rsp_timestamp(marvin_hw_1394_t *l, uint32_t *ts)
{
    uint32_t ct = 0;
    if (rd(l, P1394_OHCI_CYCLE_TIMER, &ct) != 0)
        return -1;
    uint32_t cyc = ((ct >> 25) & 7u) * 8000u + ((ct >> 12) & 0x1fffu);
    if (((ct >> 12) & 0x1fffu) >= 8000u)
        cyc = ((ct >> 25) & 7u) * 8000u;      /* not a valid count: whole seconds */
    cyc = (cyc + T(l)->cfg.rsp_timeout_cycles) % 64000u;
    *ts = ((cyc / 8000u) << 13) | (cyc % 8000u);
    return 0;
}

static int tun_at_send(marvin_hw_1394_t *l, const uint32_t hdr[4], unsigned hdr_len, const uint8_t *payload,
                       unsigned plen)
{
    p1394_tunnel_t *t = T(l);
    const p1394_tunnel_config_t *c = &t->cfg;
    unsigned tcode = (hdr[0] >> 4) & 0xf;
    int rsp = p1394_tcode_is_response(tcode);
    uint16_t ctx = rsp ? P1394_OHCI_CTX_ATRSP : P1394_OHCI_CTX_ATREQ;
    uint32_t blk = rsp ? c->atrsp_off : c->atreq_off;
    uint32_t pay = rsp ? c->atrsp_pay_off : c->atreq_pay_off;
    unsigned pay_max = rsp ? c->atrsp_pay_max : c->atreq_pay_max;

    if (plen > pay_max) {
        marvin_logf(MARVIN_LOG_WARN, "1394: a %u-byte payload was not sent (at most %u with this image)\n", plen, pay_max);
        return -1;
    }
    uint32_t ts = 0;
    if (rsp && rsp_timestamp(l, &ts) != 0)
        return -1;
    do_rearm(t);
    /* OHCI 1.1 7.2.3: after a bus reset the HC sends nothing until busReset is cleared */
    if (t->reset_pending) {
        if (p1394_reg_write(l, P1394_OHCI_INT_EVENT_CLEAR, P1394_INT_BUS_RESET) != 0)
            return -1;
        t->reset_pending = 0;
    }
    uint32_t d[12];
    unsigned nq, z;
    uint32_t status_off;
    if (!payload) {
        d[0] = DESC_OUTPUT_LAST_IMM | hdr_len; d[1] = 0; d[2] = 0; d[3] = ts;   /* timeStamp: responses */
        memcpy(&d[4], hdr, 16);
        nq = 8; z = 2; status_off = 0x0c;
    } else {
        d[0] = DESC_OUTPUT_MORE_IMM | 16; d[1] = 0; d[2] = 0; d[3] = ts;   /* (Linux: in the first descriptor) */
        memcpy(&d[4], hdr, 16);
        d[8] = DESC_OUTPUT_LAST | plen; d[9] = r1(t) + pay; d[10] = 0; d[11] = 0;
        nq = 12; z = 3; status_off = 0x2c;
    }
    if (p1394_reg_write(l, ctx + P1394_OHCI_CTX_CLEAR, P1394_CTX_RUN) != 0)
        return -1;
    if (ram_write_n(t, blk, d, nq) != 0)
        return -1;
    if (payload) {
        uint32_t pq[P1394_TUNNEL_PAY_MAX_Q];
        unsigned npq = (plen + 3) / 4;
        if (npq > P1394_TUNNEL_PAY_MAX_Q)
            return -1;
        for (unsigned i = 0; i < npq; i++) {
            uint8_t q[4] = { 0, 0, 0, 0 };
            memcpy(q, payload + 4 * i, plen - 4 * i < 4 ? plen - 4 * i : 4);
            pq[i] = get32(q);                                   /* memory bytes = wire order */
        }
        if (ram_write_n(t, pay, pq, npq) != 0)
            return -1;
    }
    t->at_status_pci = r1(t) + blk + status_off;
    l->at_status_addr = 1;   /* "in flight"; the real address is t->at_status_pci */
    if (p1394_reg_write(l, ctx + P1394_OHCI_CTX_CMDPTR, (r1(t) + blk) | z) != 0 ||
        p1394_reg_write(l, ctx + P1394_OHCI_CTX_SET, P1394_CTX_RUN | P1394_CTX_WAKE) != 0) {
        t->at_status_pci = 0;
        return -1;
    }
    return 0;
}

static int tun_self_ids(marvin_hw_1394_t *l, const uint32_t **q, unsigned *n)
{
    p1394_tunnel_t *t = T(l);
    unsigned i = 0;
    while (i < 512 && t->selfid_valid[i])
        i++;
    *q = t->selfid;
    *n = i;
    return i ? 0 : -1;
}

/* --- link bring-up (OHCI 1.1 5.7, 5.9, 11; Linux firewire-ohci ohci_enable as a cross-check) --- */

static int step(marvin_hw_1394_t *l, const char *what)
{
    l->step = what;
    return 0;
}

/* The image's identity (20-21: cfg.ident, 'D', 'V' for dv, 'D', 'O' for dvout): the image running is
 * the one expected at all. No revision is checked (owner, 2026-12-18): app and bitstream ship
 * together, and the bitstream's identity is its hash, checked before it is loaded (marvin_images.h). */
static int check_identity(p1394_tunnel_t *t)
{
    uint8_t id[2];
    uint8_t want0 = t->cfg.ident[0] ? t->cfg.ident[0] : 'D';   /* a config without the field: dv */
    uint8_t want1 = t->cfg.ident[0] ? t->cfg.ident[1] : 'V';
    if (!t->io.reg_read)
        return 0;
    step(t->l, "checking the image identity");
    if (img_read(t, P1394_DV_R_IDENT, id, 2) != 0) {
        marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: cannot read the image identity\n");
        return -1;
    }
    if (id[0] != want0 || id[1] != want1) {
        marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: the loaded image is not the %c%c image (identity %02x %02x)\n",
                    want0, want1, id[0], id[1]);
        return -1;
    }
    return 0;
}

/* Programs BAR0 and checks the image's flag (41 b7: BAR0 inside the target window). The image only
 * flags it; the host moves BAR0 to the next candidate outside the window, or fails. */
static int program_bar0(p1394_tunnel_t *t)
{
    static const uint32_t alt[] = { 0x02000000u, 0x04000000u, 0x08000000u, 0x10000000u };
    for (unsigned i = 0;; i++) {
        uint8_t st = 0;
        if (p1394_tunnel_cfg_write(t, 0x10, t->cfg.bar0) != 0)
            return -1;
        if (!t->io.reg_read)
            return 0;
        if (img_read(t, P1394_DV_R_STATUS, &st, 1) != 0)
            return -1;
        if (!(st & P1394_DV_ST_BAR0_IN_WINDOW))
            return 0;
        marvin_logf(MARVIN_LOG_WARN, "p1394 tunnel: BAR0 %08x is inside the target window at %08x\n", t->cfg.bar0, t->cfg.tgt_base);
        t->bar0_relocations++;
        for (; i < sizeof(alt) / sizeof(alt[0]); i++)
            if ((alt[i] >> 18) != (t->cfg.tgt_base >> 18) && alt[i] != t->cfg.bar0)
                break;
        if (i >= sizeof(alt) / sizeof(alt[0])) {
            marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: no BAR0 address outside the target window found\n");
            return -1;
        }
        t->cfg.bar0 = alt[i];
    }
}

/* The FW3226 takes its GUID from PCI config 70 (hi) / 74 (lo) (mirrored at 80 / 84); OHCI GUIDHi/Lo
 * (024/028) only show it. 70/74 are write-once until the chip loses power: write ours, read back.
 * 0 = ours is held, 1 = another value is held (*held_*), -1 = a cycle failed. */
static int guid_write_verify(p1394_tunnel_t *t, uint32_t hi, uint32_t lo, uint32_t *held_hi, uint32_t *held_lo)
{
    uint32_t rh = 0, rl = 0;
    if (p1394_tunnel_cfg_write(t, 0x70, hi) != 0 || p1394_tunnel_cfg_write(t, 0x74, lo) != 0 ||
        p1394_tunnel_cfg_read(t, 0x70, &rh) != 0 || p1394_tunnel_cfg_read(t, 0x74, &rl) != 0)
        return -1;
    *held_hi = rh;
    *held_lo = rl;
    return rh == hi && rl == lo ? 0 : 1;
}

/* At link init: the GUID into 70/74. If another value is held, go on with that one (the ROM is built
 * from what the chip publishes). The app's open checks this right after the image load
 * (p1394_tunnel_guid_check from marvin_hw_bringup_load) and power-cycles or refuses on a mismatch, so
 * there this path only sees our own GUID; tools (MarvinFpgaTool) can still run with a held one. */
static int program_guid(p1394_tunnel_t *t)
{
    uint32_t hi, lo, rh = 0, rl = 0;
    p1394_tunnel_guid(t->l->dev, &hi, &lo);
    t->guid_hi = hi;
    t->guid_lo = lo;
    t->guid_locked = 0;
    if (!t->cfg.guid_cfg)
        return 0;
    step(t->l, "GUID into PCI configuration 70/74");
    int r = guid_write_verify(t, hi, lo, &rh, &rl);
    if (r < 0)
        return -1;
    if (r > 0) {
        t->guid_locked = 1;
        t->guid_hi = rh;
        t->guid_lo = rl;
        marvin_logf(MARVIN_LOG_WARN, "p1394 tunnel: the FW3226 keeps GUID %08x %08x (PCI config 70/74 are write-once until "
                    "it loses power; written since by something else), not ours %08x %08x. "
                    "Run `MarvinFpgaTool fw-power cycle` (then load the dv image again) to publish ours; going on with "
                    "the held one\n", rh, rl, hi, lo);
    }
    return 0;
}

/* The readiness wait of the GUID check: PCI config 00 until it reads cfg.pci_id. Before the chip is out
 * of reset nobody claims the cycle (master abort, data ffffffff), or (guess) it reads 0 / ffffffff. That
 * is "not yet", polled for at most cfg.pci_ready_ms. A grant timeout is repeated as in run() (up to
 * cfg.gnt_retries). Any other status, or another id, is an error at once. 0 ready, -1 not. */
static int wait_pci_ready(p1394_tunnel_t *t)
{
    unsigned long long t0 = p1394_now_ms();
    unsigned long waits = 0;
    uint32_t last = 0;
    unsigned last_st = MARVIN_PCI_ST_OK, nogrant = 0;
    if (!t->cfg.pci_id)
        return 0;                       /* a config without the field: no wait */
    for (;;) {
        marvin_pci_entry_t e = { .op = MARVIN_PCI_OP_CYCLE, .cmd = MARVIN_PCI_CMD_CFG_RD, .be = 0xf,
                              .flags = MARVIN_PCI_FLAGS_CFG, .addr = t->cfg.cfg_base | 0x00 };
        marvin_pci_reply_t r;
        memset(&r, 0, sizeof(r));
        t->entries++;
        t->last_io_ms = p1394_now_ms();
        if (t->io.entry(t->io.user, &e, &r) != 0) {
            t->entry_failures++;
            marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: no reply to the configuration read of 00\n");
            return -1;
        }
        if (r.status == MARVIN_PCI_ST_NOGRANT && nogrant < t->cfg.gnt_retries) {
            /* as run(): nothing was driven, safe to repeat; not a sign of the chip's reset */
            nogrant++;
            t->gnt_timeouts++;
            p1394_sleep_ms(nogrant < 3 ? 1 : 5);
            continue;
        }
        nogrant = 0;
        last_st = r.status;
        last = r.data;
        if (r.status == MARVIN_PCI_ST_OK && r.data == t->cfg.pci_id) {
            if (waits)
                marvin_logf(MARVIN_LOG_INFO, "p1394 tunnel: the FireWire chip answered after %llu ms (%lu reads not ready)\n",
                            p1394_now_ms() - t0, waits);
            return 0;
        }
        int not_yet = r.status == MARVIN_PCI_ST_MABORT ||
                      (r.status == MARVIN_PCI_ST_OK && (r.data == 0 || r.data == 0xffffffffu));
        if (!not_yet) {
            if (r.status == MARVIN_PCI_ST_OK)
                marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: PCI config 00 reads %08x, not the FireWire chip (%08x)\n",
                            r.data, t->cfg.pci_id);
            else
                marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: configuration read of 00: status %u (%s)\n", r.status,
                            status_name(r.status));
            t->cycle_errors++;
            t->last_status = r.status;
            return -1;
        }
        if (p1394_now_ms() - t0 >= t->cfg.pci_ready_ms)
            break;
        waits++;
        p1394_sleep_ms(2);
    }
    t->last_status = last_st;
    marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: the FireWire chip did not answer within %u ms of its reset "
                "(PCI config 00: %s, %08x; %lu reads)\n", t->cfg.pci_ready_ms, status_name(last_st), last, waits + 1);
    return -1;
}

int p1394_tunnel_guid_check(const p1394_tunnel_io_t *io, const p1394_tunnel_config_t *cfg, uint32_t want_hi,
                            uint32_t want_lo, uint32_t *held_hi, uint32_t *held_lo)
{
    uint32_t hh = 0, hl = 0;
    if (!io || !io->entry)
        return -1;
    p1394_tunnel_t *t = calloc(1, sizeof(*t));
    if (!t)
        return -1;
    t->io = *io;
    if (cfg)
        t->cfg = *cfg;
    else
        p1394_tunnel_config_default(&t->cfg);
    int r = -1;
    /* the layer on (the image's PCI master: configuration cycles only, no bus master, no target) */
    if (p1394_tunnel_ctl(t, MARVIN_PCI_CTL_CLEAR_FAULT) == 0 && p1394_tunnel_ctl(t, MARVIN_PCI_CTL_ENABLE) == 0 &&
        wait_pci_ready(t) == 0)
        r = guid_write_verify(t, want_hi, want_lo, &hh, &hl);
    /* and off again: link init enables it with its own set-up */
    if (p1394_tunnel_ctl(t, 0) != 0 && r >= 0)
        r = -1;
    free(t);
    if (held_hi)
        *held_hi = hh;
    if (held_lo)
        *held_lo = hl;
    return r;
}

static int pci_setup(p1394_tunnel_t *t)
{
    if (check_identity(t) != 0)
        return -1;
    marvin_hw_1394_t *l = t->l;
    step(l, "enabling the PCI layer");
    if (p1394_tunnel_ctl(t, MARVIN_PCI_CTL_CLEAR_FAULT) != 0 || p1394_tunnel_ctl(t, MARVIN_PCI_CTL_ENABLE) != 0)
        return -1;
    step(l, "PCI configuration (latency timer, BAR0, Command)");
    if (p1394_tunnel_cfg_write(t, 0x04, 0) != 0 ||                       /* Command: all off */
        /* latency timer 0 (0x0d; the dword's other bytes: cache line 0, header type read-only, BIST
         * not started): once GNT# goes away the FW3226 ends a burst at once (PCI 2.2 3.5.4), so our
         * tunnel gets the bus back quickly (docs/reference/fpga-dv.md#pci-pins-and-the-fw3226; round 4 ran with it) */
        p1394_tunnel_cfg_write(t, 0x0c, 0) != 0 ||
        program_bar0(t) != 0 ||
        p1394_tunnel_cfg_write(t, 0x04, 0x0002) != 0)                     /* memory space */
        return -1;
    /* IntMask = 0 at once (undefined after reset); link_init sets cfg.int_mask at its end */
    if (p1394_reg_write(l, P1394_OHCI_INT_MASK_CLEAR, 0xffffffffu) != 0)
        return -1;
    step(l, "PCI bus master on, GNT# parked, target on");
    if (p1394_tunnel_cfg_write(t, 0x04, 0x0006) != 0 ||                   /* + bus master */
        p1394_tunnel_ctl(t, MARVIN_PCI_CTL_ENABLE | MARVIN_PCI_CTL_PARK | MARVIN_PCI_CTL_TARGET) != 0)
        return -1;
    return 0;
}

static int tun_link_init(marvin_hw_1394_t *l)
{
    p1394_tunnel_t *t = T(l);
    const p1394_tunnel_config_t *c = &t->cfg;
    uint32_t v = 0;
    uint8_t phy = 0;

    memset(t->selfid_valid, 0, sizeof(t->selfid_valid));
    for (int k = 0; k < 2; k++)
        ar_reset(t, k, 0);
    t->rearm = 0;
    t->ar_up = t->loss_check = 0;
    t->reset_pending = 0;
    t->at_status_pci = 0;
    t->ev_valid = 0;

    t->layer_off = 0;
    t->fault_pending = 0;
    t->layer_why[0] = 0;
    t->int_armed = 0;
    t->inta_pending = 0;
    if (c->pci_setup && pci_setup(t) != 0)
        return -1;
    if (program_guid(t) != 0)
        return -1;

    step(l, "resetting the OHCI link controller");
    if (p1394_reg_write(l, P1394_OHCI_HC_CONTROL_SET, P1394_HC_SOFT_RESET) != 0)
        return -1;
    for (int i = 0;; i++) {
        if (rd(l, P1394_OHCI_HC_CONTROL_SET, &v) != 0)
            return -1;
        if (!(v & P1394_HC_SOFT_RESET))
            break;
        if (i >= 20)
            return -1;
        p1394_sleep_ms(1);
    }
    if (p1394_reg_write(l, P1394_OHCI_INT_MASK_CLEAR, 0xffffffffu) != 0 ||
        p1394_reg_write(l, P1394_OHCI_INT_EVENT_CLEAR, 0xffffffffu) != 0)
        return -1;

    step(l, "link power on (LPS), waiting for SCLK");
    if (p1394_reg_write(l, P1394_OHCI_HC_CONTROL_SET, P1394_HC_LPS) != 0)
        return -1;
    for (unsigned i = 0;; i++) {
        uint32_t bo = 0xffffffffu;
        if (rd(l, P1394_OHCI_HC_CONTROL_SET, &v) != 0 || rd(l, P1394_OHCI_BUS_OPTIONS, &bo) != 0)
            return -1;
        if ((v & P1394_HC_LPS) && bo != 0xffffffffu)   /* link registers answer: SCLK runs (12.z3) */
            break;
        if (i + 1 >= c->lps_tries)
            return -1;
        p1394_sleep_ms(2);
    }

    step(l, "programming the link controller");
    /* payloads in wire byte order (as the vendor), no posted writes, no physical requests */
    if (p1394_reg_write(l, P1394_OHCI_HC_CONTROL_CLEAR, P1394_HC_NO_BYTE_SWAP | P1394_HC_POSTED_WRITE) != 0 ||
        p1394_reg_write(l, P1394_OHCI_LINK_CONTROL_CLEAR, 0xffffffffu) != 0 ||
        p1394_reg_write(l, P1394_OHCI_LINK_CONTROL_SET, P1394_LC_RCV_SELF_ID | P1394_LC_RCV_PHY_PKT |
                        P1394_LC_CYCLE_TIMER | (c->cycle_master ? P1394_LC_CYCLE_MASTER : 0)) != 0 ||
        p1394_reg_write(l, P1394_OHCI_ASYNC_REQ_FILTER_HI_CLEAR, 0xffffffffu) != 0 ||
        p1394_reg_write(l, P1394_OHCI_ASYNC_REQ_FILTER_LO_CLEAR, 0xffffffffu) != 0 ||
        p1394_reg_write(l, P1394_OHCI_ASYNC_REQ_FILTER_HI_SET, 0x80000000u) != 0 ||   /* all nodes */
        p1394_reg_write(l, P1394_OHCI_PHYS_REQ_FILTER_HI_CLEAR, 0xffffffffu) != 0 ||
        p1394_reg_write(l, P1394_OHCI_PHYS_REQ_FILTER_LO_CLEAR, 0xffffffffu) != 0 ||
        p1394_reg_write(l, P1394_OHCI_ATRETRIES, c->at_retries) != 0 ||
        p1394_reg_write(l, P1394_OHCI_SELF_ID_BUFFER, r2(t) + c->selfid_off) != 0)
        return -1;

    step(l, "writing the configuration ROM");
    /* the GUID the chip publishes in the bus info block (program_guid): the bus info CRC covers it */
    uint32_t guid_hi = t->guid_hi, guid_lo = t->guid_lo;
    uint32_t rom[P1394_ROM_WORDS];
    p1394_config_rom_build(rom, guid_hi, guid_lo, l->rom_avc_unit);
    for (unsigned i = 0; i < P1394_ROM_WORDS; i++)
        if (p1394_tunnel_ram_write(t, c->rom_off + 4 * i, bswap32(rom[i])) != 0)   /* stored big-endian */
            return -1;
    if (p1394_reg_write(l, P1394_OHCI_CONFIG_ROM_HDR, rom[0]) != 0 ||
        p1394_reg_write(l, P1394_OHCI_BUS_OPTIONS, rom[2]) != 0 ||
        p1394_reg_write(l, P1394_OHCI_GUID_HI, guid_hi) != 0 ||      /* read-only on the FW3226 (config 70/74 */
        p1394_reg_write(l, P1394_OHCI_GUID_LO, guid_lo) != 0 ||      /* set them); other HCs: write-once */
        p1394_reg_write(l, P1394_OHCI_CONFIG_ROM_MAP, r1(t) + c->rom_off) != 0)
        return -1;

    /* A DMA write of an earlier session's AR context can still be pending and completes once GNT# is
     * parked (round 4): its quadlet and resCount writeback would make the reassembly resync on a stale
     * boundary and miss every packet of the new contexts. Nothing of ours runs yet: drop all events
     * that came so far, then start the reassembly clean. */
    step(l, "discarding DMA writes of an earlier session");
    t->draining = 1;
    while (p1394_pump(l, 5) > 0)
        ;
    t->draining = 0;
    for (int k = 0; k < 2; k++)
        ar_reset(t, k, 0);
    t->rearm = 0;
    t->at_status_pci = 0;

    step(l, "starting the async receive contexts");
    for (int ctx = 0; ctx < 2; ctx++) {
        uint16_t base = ctx ? P1394_OHCI_CTX_ARRSP : P1394_OHCI_CTX_ARREQ;
        uint32_t d = ctx ? c->arrsp_desc_off : c->arreq_desc_off;
        if (ar_desc_write(t, ctx, 0) != 0 || ar_desc_write(t, ctx, 1) != 0 ||
            p1394_reg_write(l, base + P1394_OHCI_CTX_CLEAR, P1394_CTX_RUN) != 0 ||
            p1394_reg_write(l, base + P1394_OHCI_CTX_CMDPTR, (r1(t) + d) | 1u) != 0 ||
            p1394_reg_write(l, base + P1394_OHCI_CTX_SET, P1394_CTX_RUN) != 0)
            return -1;
        t->ar[ctx].next = ar_buf(t, ctx, 0);
    }
    t->ar_up = 1;

    step(l, "enabling the link");
    if (p1394_reg_write(l, P1394_OHCI_INT_EVENT_CLEAR, 0xffffffffu) != 0 ||
        p1394_reg_write(l, P1394_OHCI_HC_CONTROL_SET, P1394_HC_LINK_ENABLE | P1394_HC_LPS |
                        (c->bib_image_valid ? P1394_HC_BIB_VALID : 0)) != 0)
        return -1;

    step(l, "configuring the FireWire PHY");
    /* register 4: link active (7) + contender (6), as Linux and the vendor */
    if (p1394_phy_read(l, 4, &phy) != 0 || p1394_phy_write(l, 4, (uint8_t)(phy | 0xc0), 0) != 0)
        return -1;
    for (unsigned port = 0; port < 8; port++) {
        if (!(c->phy_disable_ports & (1u << port)))
            continue;
        /* page 0 (port status) of port n, register 8 bit 0 = disabled (1394a 4.3.6.3) */
        if (p1394_phy_write(l, 7, (uint8_t)port, 0) != 0 || p1394_phy_write(l, 8, 0x01, 0) != 0)
            return -1;
    }

    step(l, "resetting the FireWire bus");
    if (p1394_phy_read(l, 1, &phy) != 0)
        phy = 0x3f;
    /* IBR + gap count 63; RHB as it was, or set (root_holdoff) */
    if (p1394_phy_write(l, 1, (uint8_t)(phy | 0x7f | (c->root_holdoff ? 0x80 : 0)), 0) != 0)
        return -1;
    p1394_sleep_ms(12);
    step(l, "waiting for the FireWire bus to come up (no valid node ID)");
    while (p1394_pump(l, 5) > 0)
        ;
    if (p1394_read_topology(l) != 0)
        return -1;
    if (p1394_reg_write(l, P1394_OHCI_INT_EVENT_CLEAR, P1394_INT_BUS_RESET) != 0)
        return -1;
    t->reset_pending = 0;
    if (c->int_mask) {
        /* INTA# (docs/reference/fpga-dv.md#inta-interrupts): what the bring-up left (regAccessFail of the SCLK wait) cleared first */
        uint32_t m = c->int_mask & ~P1394_INT_MASTER_ENABLE;
        step(l, "enabling the interrupts (INTA#)");
        if (p1394_reg_write(l, P1394_OHCI_INT_EVENT_CLEAR, m) != 0 ||
            p1394_reg_write(l, P1394_OHCI_INT_MASK_SET, m | P1394_INT_MASTER_ENABLE) != 0)
            return -1;
        t->int_armed = 1;
    }
    return 0;
}

/* --- isochronous receive (phase 2) --------------------------------------------------------------- */

static int img_write(p1394_tunnel_t *t, uint8_t reg, uint8_t v)
{
    if (!t->io.reg_write)
        return -1;
    t->last_io_ms = p1394_now_ms();
    return t->io.reg_write(t->io.user, reg, &v, 1);
}

/* Writes ContextControlClear and waits (bounded) for active to drop (bit 10 in IR and IT alike). */
static int ctx_halt(p1394_tunnel_t *t, uint32_t ctx, uint32_t clear, const char *kind, unsigned n)
{
    uint32_t v = 0;
    if (p1394_reg_write(t->l, (uint16_t)(ctx + P1394_OHCI_CTX_CLEAR), clear) != 0)
        return -1;
    for (unsigned i = 0; i < t->cfg.ir_stop_tries; i++) {
        if (p1394_reg_read(t->l, (uint16_t)(ctx + P1394_OHCI_CTX_SET), &v) != 0)
            return -1;
        if (!(v & P1394_IR_CTX_ACTIVE))
            return 0;
        p1394_sleep_ms(1);
    }
    marvin_logf(MARVIN_LOG_WARN, "p1394 tunnel: %s context %u still active after run was cleared (%08x)\n", kind, n, v);
    return 0;
}

static int ir_ctx_halt(p1394_tunnel_t *t, uint32_t clear)
{
    return ctx_halt(t, P1394_OHCI_IR_CTX(t->cfg.ir_context), clear, "IR", t->cfg.ir_context);
}

/* Buffer-fill + isochHeader into the image's synthesized descriptor ring (docs/reference/fpga-dv.md#isochronous-receive,
 * 5). Order: the context is stopped before the parser is reset, and the parser runs before the
 * context, so the parser never starts inside a packet. Needs streams on (alt 3): the parser's
 * records go to stream 1. */
static int tun_ir_start(marvin_hw_1394_t *l, unsigned channel)
{
    p1394_tunnel_t *t = T(l);
    const p1394_tunnel_config_t *c = &t->cfg;
    uint32_t ctx = P1394_OHCI_IR_CTX(c->ir_context), bit = 1u << c->ir_context, v = 0;
    if (!t->io.reg_write || c->ir_context > 7 || channel > 63) {
        marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: IR start: %s\n", !t->io.reg_write ? "no image register write path" :
                    "bad context or channel");
        return -1;
    }
    step(l, "stopping the IR context");
    if (ir_ctx_halt(t, 0xffffffffu) != 0)
        return -1;
    step(l, "resetting the image's IR parser (register 98)");
    uint8_t on = c->ir_raw ? P1394_DV_IR_RAW
                           : (uint8_t)(P1394_DV_IR_ON | (c->ir_fwd_writebacks ? P1394_DV_IR_FWD_WB : 0));
    if (img_write(t, P1394_DV_R_IR_CTL, 0) != 0 || img_write(t, P1394_DV_R_IR_CTL, on) != 0)
        return -1;
    step(l, "programming the IR context (buffer-fill, isochHeader)");
    if (p1394_reg_write(l, P1394_OHCI_ISO_RECV_INT_MASK_CLEAR, bit) != 0 ||
        p1394_reg_write(l, P1394_OHCI_ISO_RECV_INT_EVENT_CLEAR, bit) != 0 ||
        p1394_reg_write(l, ctx + P1394_OHCI_IR_MATCH, P1394_IR_MATCH_TAG1 | channel) != 0 ||
        p1394_reg_write(l, ctx + P1394_OHCI_CTX_CMDPTR, (c->tgt_base + c->ir_desc_off) | 1u) != 0 ||
        p1394_reg_write(l, ctx + P1394_OHCI_CTX_SET, P1394_IR_BUFFER_FILL | P1394_IR_ISOCH_HEADER) != 0)
        return -1;
    step(l, "starting the IR context");
    if (p1394_reg_write(l, ctx + P1394_OHCI_CTX_SET, P1394_IR_CTX_RUN) != 0 ||
        p1394_reg_read(l, ctx + P1394_OHCI_CTX_SET, &v) != 0)
        return -1;
    t->ir_ctl_read = v;
    if (!(v & P1394_IR_CTX_RUN) || (v & P1394_IR_CTX_DEAD) ||
        (v & (P1394_IR_BUFFER_FILL | P1394_IR_ISOCH_HEADER)) != (P1394_IR_BUFFER_FILL | P1394_IR_ISOCH_HEADER)) {
        marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: IR context %u did not start: ContextControl %08x\n", c->ir_context, v);
        ir_ctx_halt(t, P1394_IR_CTX_RUN);
        img_write(t, P1394_DV_R_IR_CTL, 0);
        return -1;
    }
    t->ir_running = 1;
    t->ir_channel = channel;
    t->ir_starts++;
    step(l, "IR running");
    return 0;
}

static int tun_ir_stop(marvin_hw_1394_t *l)
{
    p1394_tunnel_t *t = T(l);
    step(l, "stopping the IR context");
    int rc = ir_ctx_halt(t, P1394_IR_CTX_RUN);
    if (img_write(t, P1394_DV_R_IR_CTL, 0) != 0)
        rc = -1;
    t->ir_running = 0;
    return rc;
}

int p1394_tunnel_ir_status(marvin_hw_1394_t *l, uint8_t *status, uint8_t *packets)
{
    p1394_tunnel_t *t = T(l);
    uint8_t b[2];
    if (!t->io.reg_read || img_read(t, P1394_DV_R_IR_STATUS, b, 2) != 0)
        return -1;
    if (status)
        *status = b[0];
    if (packets)
        *packets = b[1];
    return 0;
}

int p1394_tunnel_ir_status3(marvin_hw_1394_t *l, uint8_t *status, uint8_t *packets, uint8_t *resyncs)
{
    p1394_tunnel_t *t = T(l);
    uint8_t b[3];
    if (!t->io.reg_read || img_read(t, P1394_DV_R_IR_STATUS, b, 3) != 0)
        return -1;
    if (status)
        *status = b[0];
    if (packets)
        *packets = b[1];
    if (resyncs)
        *resyncs = b[2];
    return 0;
}

int p1394_tunnel_ir_backpressure(marvin_hw_1394_t *l, uint8_t *ticks)
{
    p1394_tunnel_t *t = T(l);
    if (!t->io.reg_read || img_read(t, P1394_DV_R_IR_BACKPRESSURE, ticks, 1) != 0)
        return -1;
    return 0;
}

/* --- isochronous transmit (phase 3, the dvout image) ------------------------------------------- */

#define CYCLES_128S 1024000u   /* the cycle timer's range: 128 seconds of 8000 cycles */

int p1394_tunnel_cycle_timer(marvin_hw_1394_t *l, uint32_t *raw, uint32_t *cycle)
{
    uint32_t ct = 0;
    if (rd(l, P1394_OHCI_CYCLE_TIMER, &ct) != 0)
        return -1;
    uint32_t count = (ct >> 12) & 0x1fffu;
    if (raw)
        *raw = ct;
    if (cycle)
        *cycle = (ct >> 25) * 8000u + (count < 8000u ? count : 0);
    return 0;
}

void p1394_tunnel_dvout_it_cfg_default(p1394_tunnel_dvout_it_cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    c->control = P1394_DVOUT_IT_ON | P1394_DVOUT_IT_REPAY;
    c->chunk_packets = 32;     /* 16 KB, as aplay */
    c->channel = 63;           /* broadcast channel; the caller sets the connection's */
    c->tag = 1;                /* CIP (IEC 61883) */
    c->speed = 0;              /* S100, as the vendor playout */
    c->sy = 0;
}

int p1394_tunnel_dvout_it_off(marvin_hw_1394_t *l)
{
    p1394_tunnel_t *t = T(l);
    step(l, "dvout IT reset (register 60 = 00)");
    return img_write(t, P1394_DVOUT_R_IT_CTL, 0);
}

int p1394_tunnel_dvout_it_setup(marvin_hw_1394_t *l, const p1394_tunnel_dvout_it_cfg_t *c)
{
    p1394_tunnel_t *t = T(l);
    if (!t->io.reg_write || !c || c->chunk_packets < 1 || c->chunk_packets > 256 || c->channel > 63 ||
        c->tag > 3 || c->speed > 7 || c->sy > 15) {
        marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: dvout IT setup: %s\n", !t->io.reg_write ? "no image register write path" :
                    "bad chunk, channel, tag, speed or sy");
        return -1;
    }
    uint8_t b[3] = { (uint8_t)(c->chunk_packets - 1), (uint8_t)(c->tag << 6 | c->channel), (uint8_t)(c->sy << 4 | c->speed) };
    step(l, "dvout IT setup (registers 61-63, 60)");
    t->last_io_ms = p1394_now_ms();
    if (t->io.reg_write(t->io.user, P1394_DVOUT_R_IT_CHUNK, b, 3) != 0)
        return -1;
    return img_write(t, P1394_DVOUT_R_IT_CTL, c->control);
}

int p1394_tunnel_it_start(marvin_hw_1394_t *l, unsigned ctx, int32_t cycle_match)
{
    p1394_tunnel_t *t = T(l);
    if (ctx > 7) {
        marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: IT start: bad context %u\n", ctx);
        return -1;
    }
    uint32_t base = P1394_OHCI_IT_CTX(ctx), bit = 1u << ctx, v = 0;
    uint32_t set = P1394_IT_CTX_RUN, s = 0;
    if (cycle_match >= 0) {
        s = (uint32_t)cycle_match % CYCLES_128S;
        uint32_t match = ((s / 8000u) & 3u) << 13 | (s % 8000u);
        set |= P1394_IT_CYCLE_MATCH_EN | match << P1394_IT_CYCLE_MATCH_SHIFT;
    }
    t->it_ctx = ctx;
    step(l, "stopping the IT context");
    if (ctx_halt(t, base, 0xffffffffu, "IT", ctx) != 0)
        return -1;
    if (cycle_match >= 0) {
        /* OHCI 1.1 9.5.1: while IntEvent.cycleInconsistent is set, an IT context with cycleMatchEnable stays
         * inactive for good; it is cleared with the context stopped. The link sets it when its cycle timer
         * first takes over another node's cycle starts (a unit whose link ran before ours: its timer is
         * seconds apart), so a stale one is usual here; without this the context never fetched and the OUT
         * endpoint stalled with the FIFO full ("bulk OUT on EP 02 timed out ... no data writeback"). */
        step(l, "clearing cycleInconsistent");
        if (p1394_reg_write(l, P1394_OHCI_INT_EVENT_CLEAR, P1394_INT_CYCLE_INCONSISTENT) != 0)
            return -1;
    }
    step(l, "starting the IT context on the dvout descriptor ring");
    if (p1394_reg_write(l, (uint16_t)(base + P1394_OHCI_CTX_CMDPTR),
                        (t->cfg.tgt_base + t->cfg.it_desc_off) | P1394_IT_DESC_Z) != 0 ||
        p1394_reg_write(l, P1394_OHCI_ISO_XMIT_INT_MASK_CLEAR, bit) != 0 ||
        p1394_reg_write(l, P1394_OHCI_ISO_XMIT_INT_EVENT_CLEAR, bit) != 0 ||
        p1394_reg_write(l, (uint16_t)(base + P1394_OHCI_CTX_SET), set) != 0 ||
        p1394_reg_read(l, (uint16_t)(base + P1394_OHCI_CTX_SET), &v) != 0)
        return -1;
    t->it_ctl_read = v;
    if (!(v & P1394_IT_CTX_RUN) || (v & P1394_IT_CTX_DEAD)) {
        marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: IT context %u did not start: ContextControl %08x\n", ctx, v);
        ctx_halt(t, base, P1394_IT_CTX_RUN, "IT", ctx);
        return -1;
    }
    t->it_running = 1;
    t->it_starts++;
    step(l, "IT running");
    if (cycle_match < 0)
        return 0;
    uint32_t now = 0;
    if (p1394_tunnel_cycle_timer(l, NULL, &now) != 0)
        return -1;
    t->it_start_cycle = now;
    uint32_t ev = 0;
    if (p1394_reg_read(l, P1394_OHCI_INT_EVENT_SET, &ev) != 0)
        return -1;
    if (ev & P1394_INT_CYCLE_INCONSISTENT) {
        /* came again while starting: the match is off until a stop and a clear (9.5.1): start again */
        t->it_late_starts++;
        marvin_logf(MARVIN_LOG_WARN, "p1394 tunnel: cycleInconsistent while the IT context %u was starting "
                    "(cycle timer at %u): its cycle match is off, again\n", ctx, now);
        return 1;
    }
    uint32_t ahead = (s + CYCLES_128S - now) % CYCLES_128S;
    if (ahead == 0 || ahead >= CYCLES_128S / 2 || ahead >= 32000u) {
        /* passed (or now): the 2-bit seconds come round only in up to 4 s; more than 4 s ahead: the
         * first match is earlier than S. Either way the stream's time stamps are off: restart. */
        t->it_late_starts++;
        marvin_logf(MARVIN_LOG_WARN, "p1394 tunnel: IT start cycle %u is %s (cycle timer at %u after the start)\n", s,
                    ahead >= 32000u && ahead < CYCLES_128S / 2 ? "more than 4 s ahead" : "already past", now);
        return 1;
    }
    return 0;
}

int p1394_tunnel_it_stop(marvin_hw_1394_t *l)
{
    p1394_tunnel_t *t = T(l);
    step(l, "stopping the IT context");
    int rc = ctx_halt(t, P1394_OHCI_IT_CTX(t->it_ctx), P1394_IT_CTX_RUN, "IT", t->it_ctx);
    uint32_t v = 0;
    if (rc == 0 && (p1394_reg_read(l, (uint16_t)(P1394_OHCI_IT_CTX(t->it_ctx) + P1394_OHCI_CTX_SET), &v) != 0 ||
                    (v & P1394_IT_CTX_ACTIVE)))
        rc = -1;                        /* ctx_halt only warns when active stays */
    if (rc != 0) {
        /* the context may still be fetching: reg 60 changes only with it stopped (an IT reset would
         * pull the ring and the block table from under the FW3226); it_running stays set */
        marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: the IT context did not stop: dvout register 60 left as it is\n");
        return rc;
    }
    if (t->io.reg_write && img_write(t, P1394_DVOUT_R_IT_CTL, 0) != 0)
        rc = -1;
    t->it_running = 0;
    return rc;
}

int p1394_tunnel_it_status(marvin_hw_1394_t *l, uint32_t *ctx_control, uint8_t regs[P1394_DVOUT_IT_REGS])
{
    p1394_tunnel_t *t = T(l);
    if (ctx_control && p1394_reg_read(l, (uint16_t)(P1394_OHCI_IT_CTX(t->it_ctx) + P1394_OHCI_CTX_SET),
                                      ctx_control) != 0)
        return -1;
    if (regs && (!t->io.reg_read || img_read(t, P1394_DVOUT_R_IT_CTL, regs, P1394_DVOUT_IT_REGS) != 0))
        return -1;
    return 0;
}

const p1394_transport_ops_t p1394_tunnel_ops = {
    .name = "tunnel",
    .reg_write = tun_reg_write,
    .reg_read_send = tun_reg_read_send,
    .pump = tun_pump,
    .at_send = tun_at_send,
    .link_init = tun_link_init,
    .phy_read = tun_phy_read,
    .phy_write = tun_phy_write,
    .ir_start = tun_ir_start,  /* phase 2: buffer-fill + isochHeader into the image (stream type 1) */
    .ir_stop = tun_ir_stop,
    .self_ids = tun_self_ids,
};

void p1394_tunnel_attach(marvin_hw_1394_t *l, p1394_tunnel_t *t, const p1394_tunnel_io_t *io,
                         const p1394_tunnel_config_t *cfg)
{
    memset(t, 0, sizeof(*t));
    if (cfg)
        t->cfg = *cfg;
    else
        p1394_tunnel_config_default(&t->cfg);
    if (io)
        t->io = *io;
    t->l = l;
    t->it_ctx = t->cfg.it_context;
    p1394_set_transport(l, &p1394_tunnel_ops, t);
}

/* --- the I2C entry protocol ------------------------------------------------------------------ */

void p1394_tunnel_entry_encode(const marvin_pci_entry_t *e, uint8_t out[12])
{
    out[0] = e->op;
    out[1] = (uint8_t)((e->be & 0xf) << 4 | (e->cmd & 0xf));
    out[2] = e->tag;
    out[3] = e->flags;
    put32(out + 4, e->addr);
    put32(out + 8, e->data);
}

void p1394_tunnel_reply_decode(const uint8_t in[8], marvin_pci_reply_t *r)
{
    r->tag = in[0];
    r->status = in[1];
    r->retries = in[2];
    r->lat = in[3];
    r->data = get32(in + 4);
}

/* --- the event drain (docs/reference/fpga-dv.md#event-drain-over-i2c) ---------------------------------------- */

static void pend_put(p1394_tunnel_i2c_io_t *s, uint8_t type, const uint8_t *d, unsigned len)
{
    if (s->pend_n == P1394_I2C_PEND) {
        /* nobody polled for a long time: the newest record becomes a loss marker */
        s->pend_over++;
        s->pend[(s->pend_head + s->pend_n - 1) % P1394_I2C_PEND].type = 0;
        return;
    }
    unsigned i = (s->pend_head + s->pend_n++) % P1394_I2C_PEND;
    s->pend[i].type = type;
    s->pend[i].len = (uint8_t)len;
    if (len)
        memcpy(s->pend[i].d, d, len);
}

static void drain_lost(p1394_tunnel_i2c_io_t *s)
{
    s->drain_sync = 0;
    s->rec_hdr = 0;
    s->rec_have = 0;
    pend_put(s, 0, NULL, 0);
}

static void drain_record(p1394_tunnel_i2c_io_t *s)
{
    s->drain_records++;
    if (s->rec_type != 1) {
        pend_put(s, s->rec_type, s->rec, s->rec_len);
        return;
    }
    if (s->rec_len == 8 && s->got < s->want && s->rec[0] == s->want_tag) {
        p1394_tunnel_reply_decode(s->rec, &s->rep[s->got++]);
        s->want_tag++;
        return;
    }
    s->stray_replies++;
    marvin_logf(MARVIN_LOG_WARN, "p1394 tunnel: a reply nobody waits for (tag %u status %u; %u of %u in)\n", s->rec[0],
                s->rec[1], s->got, s->want);
}

/* One drain read: buf = waiting, pop count u16 LE, n stream bytes. As the HDL does it (dv_core.v, checked in the
 * benches): the FIFO holds whole records and no pad bytes, so a 0x00 at a record boundary is an empty-FIFO read,
 * which pops nothing; 9d and 9e-9f are sampled together at the start of the read, so pop count + waiting is a
 * record boundary (commits are whole records). Returns the record bytes taken. */
static unsigned drain_take(p1394_tunnel_i2c_io_t *s, const uint8_t *buf, unsigned n)
{
    unsigned waiting = buf[0], popped = 0, i = 0;
    uint16_t pops = (uint16_t)(buf[1] | buf[2] << 8);
    s->drain_reads++;
    s->drain_bytes += n;
    if (s->drain_pops_valid && pops != s->drain_pops) {
        s->drain_gaps++;
        marvin_logf(MARVIN_LOG_WARN, "p1394 tunnel: event drain: pop count %u, expected %u (%u bytes lost)\n", pops,
                    s->drain_pops, (unsigned)(uint16_t)(pops - s->drain_pops));
        drain_lost(s);
    }
    if (!s->drain_sync) {
        /* the next record boundary is at pop count + waiting (unless 9d is saturated) */
        unsigned skip = waiting < 255 && waiting <= n ? waiting : n;
        if (waiting < 255 && waiting <= n)
            s->drain_sync = 1;
        i = skip;
        popped = skip;
        s->drain_skipped += skip;
        if (skip)
            pend_put(s, 0, NULL, 0);       /* a type 3 next would continue a record we skipped */
    }
    for (; i < n; i++) {
        uint8_t b = buf[3 + i];
        if (s->rec_hdr == 0) {
            if (b == 0) {
                s->drain_pads++;
                continue;
            }
            popped++;
            s->rec_type = (uint8_t)(b >> 4);
            s->rec_len = (unsigned)(b & 0xf) << 8;
            s->rec_hdr = 1;
            if (s->rec_type && !s->rec_len)
                continue;
        } else {
            popped++;
            if (s->rec_hdr == 1) {
                s->rec_len |= b;
                s->rec_hdr = 2;
                s->rec_have = 0;
            } else {
                s->rec[s->rec_have++] = b;
            }
        }
        if (!s->rec_type || s->rec_len > sizeof(s->rec)) {   /* no record is like that: lost the framing */
            s->drain_errors++;
            marvin_logf(MARVIN_LOG_WARN, "p1394 tunnel: event drain: bad record header (type %u, %u bytes)\n", s->rec_type,
                        s->rec_len);
            drain_lost(s);
            popped += n - i - 1;           /* unknown how many of the rest were pads: the next read's */
            break;                         /* pop count may show a gap; harmless */
        }
        if (s->rec_hdr == 2 && s->rec_have == s->rec_len) {
            s->rec_hdr = 0;
            drain_record(s);
        }
    }
    s->drain_pops = (uint16_t)(pops + popped);
    s->drain_pops_valid = 1;
    if (waiting >= 255)
        s->drain_left = 255;
    else
        s->drain_left = waiting > popped ? waiting - popped : 0;
    return popped;
}

/* Reads what is known to be waiting, at least min_n bytes. Returns the record bytes taken, -1 on a failed read (what
 * it popped is lost: the next read's pop count shows the gap). */
static int drain_read(p1394_tunnel_i2c_io_t *s, unsigned min_n)
{
    uint8_t buf[3 + P1394_I2C_DRAIN_MAX];
    unsigned n = !s->drain_sync ? P1394_I2C_DRAIN_MAX : s->drain_left > min_n ? s->drain_left : min_n;
    if (n > P1394_I2C_DRAIN_MAX)
        n = P1394_I2C_DRAIN_MAX;
    if (s->bus.read(s->bus.user, P1394_I2C_R_DRAIN, buf, 3 + n) != 0) {
        s->drain_errors++;
        s->drain_fails++;
        s->drain_left = 0;
        drain_lost(s);                 /* the position is unknown now: found again before the next entry */
        return -1;
    }
    s->drain_fails = 0;
    int got = (int)drain_take(s, buf, n);
    if (got)
        s->drain_busy_ms = p1394_now_ms();
    else
        s->drain_empty_ms = p1394_now_ms();
    return got;
}

/* Hands the kept records to the transport, in order. A callback may run entries, which may add records. */
static int pend_dispatch(p1394_tunnel_i2c_io_t *s, marvin_hw_1394_t *l)
{
    int handled = 0;
    while (s->pend_n) {
        unsigned i = s->pend_head;
        uint8_t type = s->pend[i].type, len = s->pend[i].len, d[16];
        memcpy(d, s->pend[i].d, sizeof(d));
        s->pend_head = (i + 1) % P1394_I2C_PEND;
        s->pend_n--;
        if (!type) {
            p1394_tunnel_stream_loss(l);
            continue;
        }
        p1394_tunnel_record(l, type, d, len);
        handled++;
    }
    return handled;
}

/* A bus that has been quiet for a while is read every IDLE_GAP_MS instead of every millisecond: each read is an EP1
 * round trip and an I2C transfer. */
#define DRAIN_QUIET_MS 250u
#define DRAIN_IDLE_GAP_MS 4u

int p1394_tunnel_i2c_drain_poll(void *user, marvin_hw_1394_t *l, unsigned timeout_ms)
{
    p1394_tunnel_i2c_io_t *s = user;
    unsigned long long now = p1394_now_ms(), deadline = now + timeout_ms;
    int handled = pend_dispatch(s, l);
    for (;;) {
        int quiet = s->drain_sync && !s->drain_left && now - s->drain_busy_ms >= DRAIN_QUIET_MS;
        if (!quiet || now - s->drain_empty_ms >= DRAIN_IDLE_GAP_MS) {
            if (drain_read(s, s->drain_idle) < 0) {
                p1394_sleep_ms(10);
                return -1;
            }
            handled += pend_dispatch(s, l);
        }
        now = p1394_now_ms();
        if (now >= deadline)
            break;
        if (!s->drain_left) {
            if (handled)
                break;
            p1394_sleep_ms(1);
            now = p1394_now_ms();
        }
    }
    return handled;
}

/* --- entries over I2C --------------------------------------------------------------------------- */

/* k entries (at most P1394_I2C_BATCH_MAX) in one write to the queue port, their replies into r. */
int p1394_tunnel_i2c_run(p1394_tunnel_i2c_io_t *s, marvin_pci_entry_t *e, unsigned k, marvin_pci_reply_t *r)
{
    uint8_t buf[12 * P1394_I2C_BATCH_MAX], cnt;
    if (k < 1 || k > P1394_I2C_BATCH_MAX)
        return -1;
    if (!s->acc_known) {
        if (s->bus.read(s->bus.user, P1394_I2C_R_GO, &s->acc, 1) != 0)
            return -1;
        s->acc_known = 1;
    }
    /* find the stream position first: the bytes skipped for that must not hold our replies */
    for (int tries = 0; !s->drain_sync; tries++)
        if (tries >= 100 || drain_read(s, P1394_I2C_DRAIN_MAX) < 0) {
            marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: no record boundary found in the event drain\n");
            return -1;
        }
    s->want = k;
    s->got = 0;
    s->want_tag = (uint8_t)(s->tag + 1);
    for (unsigned i = 0; i < k; i++) {
        e[i].tag = ++s->tag;
        p1394_tunnel_entry_encode(&e[i], buf + 12 * i);
    }
    int ok = s->bus.write(s->bus.user, P1394_I2C_R_PORT, buf, 12 * k) == 0;
    /* only reads that bring nothing count as tries: events in front of a reply may be many */
    unsigned long gaps = s->drain_gaps;
    for (int tries = 0; ok && s->got < k;) {
        int r = drain_read(s, 10u * (k - s->got));
        if (r < 0)
            ok = 0;
        else if (r == 0) {
            if (++tries >= 100)
                break;
            /* a gap while waiting (a read repeated below us after it had popped bytes): if every entry is answered
             * (30 = 31) and still nothing comes, the reply was in it */
            uint8_t c2[2];
            if (s->drain_gaps != gaps && s->bus.read(s->bus.user, P1394_I2C_R_GO, c2, 2) == 0 && c2[0] == c2[1] &&
                drain_read(s, 10u * (k - s->got)) == 0)
                break;
            p1394_sleep_ms(tries < 10 ? 1 : 10);
        }
    }
    unsigned got = s->got;
    s->want = s->got = 0;
    if (!ok || got < k) {
        s->acc_known = 0;
        if (ok)
            marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: %u of %u replies (tags %u-%u, op %u)\n", got, k, e[0].tag,
                        e[k - 1].tag, e[0].op);
        return -1;
    }
    if (s->bus.read(s->bus.user, P1394_I2C_R_GO, &cnt, 1) != 0) {
        s->acc_known = 0;
        return -1;
    }
    unsigned ran = (uint8_t)(cnt - s->acc);
    s->acc = cnt;
    if (ran != k) {
        marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: %u entries written (tags %u-%u), %u run\n", k, e[0].tag, e[k - 1].tag, ran);
        return -1;
    }
    s->entries += k;
    memcpy(r, s->rep, k * sizeof(*r));
    return 0;
}

static int i2c_entry(void *user, marvin_pci_entry_t *e, marvin_pci_reply_t *r)
{
    return p1394_tunnel_i2c_run(user, e, 1, r);
}

/* io.entry_batch: only for RAM writes (op 4), which cannot fail on the PCI bus. */
static int i2c_entry_batch(void *user, marvin_pci_entry_t *e, unsigned n)
{
    p1394_tunnel_i2c_io_t *s = user;
    unsigned max = s->batch_max > P1394_I2C_BATCH_MAX ? P1394_I2C_BATCH_MAX : s->batch_max;
    if (max < 2 || n == 0)
        return 0;
    for (unsigned done = 0; done < n;) {
        unsigned k = n - done < max ? n - done : max;
        marvin_pci_reply_t r[P1394_I2C_BATCH_MAX];
        if (p1394_tunnel_i2c_run(s, e + done, k, r) != 0)
            return -1;
        for (unsigned i = 0; i < k; i++)
            if (r[i].status != MARVIN_PCI_ST_OK) {
                marvin_logf(MARVIN_LOG_ERROR, "p1394 tunnel: batch: tag %u status %u\n", r[i].tag, r[i].status);
                return -1;
            }
        s->batch_writes++;
        s->batch_entries += k;
        done += k;
    }
    return (int)n;
}

static int i2c_reg_read(void *user, uint8_t reg, uint8_t *buf, unsigned n)
{
    p1394_tunnel_i2c_io_t *s = user;
    return s->bus.read(s->bus.user, reg, buf, n);
}

static int i2c_reg_write(void *user, uint8_t reg, const uint8_t *buf, unsigned n)
{
    p1394_tunnel_i2c_io_t *s = user;
    return s->bus.write(s->bus.user, reg, buf, n);
}

void p1394_tunnel_io_i2c(p1394_tunnel_io_t *io, p1394_tunnel_i2c_io_t *s, const p1394_tunnel_i2c_t *bus)
{
    memset(s, 0, sizeof(*s));
    s->bus = *bus;
    s->drain_idle = 11;
    memset(io, 0, sizeof(*io));
    io->entry = i2c_entry;
    io->poll = p1394_tunnel_i2c_drain_poll;
    io->reg_read = i2c_reg_read;
    io->reg_write = i2c_reg_write;
    io->entry_batch = i2c_entry_batch;   /* inert until s->batch_max is set */
    io->user = s;
}
