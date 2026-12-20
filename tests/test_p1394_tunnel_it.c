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

/* The tunnel transport's phase-3 additions for the dvout image (docs/reference/fpga-dv.md#the-dvout-image),
 * no device: the configurable image identity (against p1394_ohci_model), the I2C event drain
 * (records split across reads, empty-FIFO pads, a record committed during a read, a pop-count gap
 * after a failed read, a bad header) and the IT control: dvout registers 60-63, the exact OHCI
 * register sequence of p1394_tunnel_it_start / _stop (cycleMatch, late start, a dead context) and
 * p1394_tunnel_it_status. The IT and drain tests use a small mock: OHCI registers behind the tunnel
 * entries, a 256-byte I2C register file and a drain FIFO with a pop count. */

#include "p1394_ohci_model.h"
#include "p1394_transport_tunnel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond, msg)                                                          \
    do {                                                                          \
        if (!(cond)) {                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);         \
            exit(1);                                                              \
        }                                                                         \
    } while (0)

/* --- identity (p1394_ohci_model) ---------------------------------------------------------------- */

static p1394_ohci_model_t M;
static pinnacle_device_t DEV;

static int link_up_with(const char *model_id, const uint8_t *cfg_ident)
{
    static pinnacle_1394_t l;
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

static int mock_entry(void *user, pin_pci_entry_t *e, pin_pci_reply_t *r)
{
    (void)user;
    memset(r, 0, sizeof(*r));
    r->tag = e->tag;
    r->status = PIN_PCI_ST_OK;
    if (e->op != PIN_PCI_OP_CYCLE || (e->cmd != PIN_PCI_CMD_MEM_RD && e->cmd != PIN_PCI_CMD_MEM_WR) ||
        e->addr < K.bar0 || e->addr >= K.bar0 + 0x1000u) {
        r->status = PIN_PCI_ST_MABORT;
        return 0;
    }
    unsigned off = e->addr - K.bar0;
    int wr = e->cmd == PIN_PCI_CMD_MEM_WR;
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
    if (reg != P1394_DVOUT_R_DRAIN) {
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

static pinnacle_1394_t L;
static p1394_tunnel_t T;

static void mock_attach(const p1394_tunnel_config_t *cfg)
{
    mock_reset();
    memset(&DEV, 0, sizeof(DEV));
    p1394_init(&L, &DEV);
    p1394_tunnel_io_t io = { .entry = mock_entry, .reg_read = mock_reg_read, .reg_write = mock_reg_write };
    p1394_tunnel_attach(&L, &T, &io, cfg);
    K.bar0 = T.cfg.bar0;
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
    p1394_tunnel_io_i2c_drain(&io, &s, &bus);
    CHECK(io.poll == p1394_tunnel_i2c_drain_poll && io.user == &s && s.drain && s.reg_drain == 0x9d &&
          s.drain_max == P1394_DVOUT_DRAIN_MAX && io.entry && io.reg_read && io.reg_write, "the drain io");
    uint32_t unk = T.cfg.tgt_base + 0x20000u + 0xe000u;   /* region 2, no buffer of ours there */

    /* the first read finds the stream position (empty FIFO: a boundary) */
    CHECK(io.poll(io.user, &L, 0) == 0 && s.drain_sync && s.drain_reads == 1 && s.drain_skipped == 0, "sync");

    /* records split across reads: type 2, type 3, notice, a 100-byte reply, another type 2 */
    uint8_t big[100];
    for (unsigned i = 0; i < sizeof(big); i++)
        big[i] = (uint8_t)(i + 1);
    uint8_t notice[6] = { 1, 1, 0x10, 0x20, 0x30, 0x40 };
    n = ev2(b, unk, 0x11111111u);
    n += ev3(b + n, 0x22222222u);
    n += rec(b + n, 4, notice, 6);
    n += rec(b + n, 1, big, sizeof(big));
    n += ev2(b + n, unk + 0x40, 0x33333333u);
    commit(b, n);
    unsigned long ev0 = T.events, uw0 = T.unknown_writes;
    int h = io.poll(io.user, &L, 50);
    CHECK(h == 5 && s.drain_records == 5, "five records handled");
    CHECK(T.events == ev0 + 3 && T.unknown_writes == uw0 + 3, "type 2, type 3 (address + 4), type 2 reached the transport");
    CHECK(T.notices == 1 && T.inta_changes == 1 && T.inta_level == 1 && T.notice_uptime == 0x40302010u, "the notice");
    CHECK(K.head == K.tail && s.drain_gaps == 0 && s.drain_left == 0, "all popped, no gap");
    CHECK(K.max_read <= 3 + P1394_DVOUT_DRAIN_MAX && s.drain_reads >= 4, "reads of at most 60 bytes");

    /* empty reads are pads; a record committed in the middle of a read follows the pads */
    unsigned long pads0 = s.drain_pads;
    K.npending = ev2(K.pending, unk, 0x44444444u);
    K.commit_at = 4;
    h = io.poll(io.user, &L, 0);                            /* idle read: n = 11, 4 pads, then 7 bytes */
    CHECK(s.drain_pads == pads0 + 4 && h == 0 && s.rec_hdr == 2 && s.drain_left == 0, "pads, then a record part");
    h = io.poll(io.user, &L, 50);
    CHECK(h == 1 && T.events == ev0 + 4 && s.drain_gaps == 0, "the record completes, the pop count continues");

    /* a read that popped bytes and then failed: the next pop count shows the gap */
    s.drain_idle = 5;
    n = ev2(b, unk, 0x55555555u);
    n += ev2(b + n, unk + 0x100, 0x66666666u);
    commit(b, n);                                           /* 22 bytes */
    K.fail_next_read = 1;
    CHECK(io.poll(io.user, &L, 0) < 0 && s.drain_errors == 1, "the failed read");
    unsigned long d30 = T.events_type3_dropped, ev1 = T.events;
    CHECK(io.poll(io.user, &L, 50) == 0, "nothing whole after the gap");
    CHECK(s.drain_gaps == 1 && s.drain_skipped == 17 && s.drain_sync && s.rec_hdr == 0, "gap: resync at pops + waiting");
    CHECK(T.events == ev1 && !T.ev_valid, "stream loss reported, the partial record dropped");
    n = ev3(b, 0x77777777u);
    n += ev2(b + n, unk + 0x200, 0x88888888u);
    commit(b, n);
    CHECK(io.poll(io.user, &L, 50) == 2, "two records after the resync");
    CHECK(T.events_type3_dropped == d30 + 1 && T.events == ev1 + 1 && T.ev_valid, "type 3 after the loss dropped");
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
    unsigned long ev2n = T.events;
    CHECK(io.poll(io.user, &L, 50) == 1 && T.events == ev2n + 1 && s.drain_gaps == 1, "back in step after the bad header");

    p1394_tunnel_i2c_drain_reset(&s);
    CHECK(!s.drain_sync && !s.drain_pops_valid, "reset forgets the position");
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
    CHECK(T.it_running && T.it_starts == 1 && T.it_ctx == 0 && (T.it_ctl_read & P1394_IT_CTX_RUN) &&
          T.it_start_cycle == 47000, "state");

    /* stop: clear run, wait for !active, 60 = 00 */
    K.nops = 0;
    K.nwr = 0;
    CHECK(p1394_tunnel_it_stop(&L) == 0, "stop");
    CHECK(op_is(0, 1, 0x204, P1394_IT_CTX_RUN) && op_is(1, 0, 0x200, 0) && op_is(2, 0, 0x200, 0) && K.nops == 3, "clear run, check active (twice: ctx_halt, then the stop itself)");
    CHECK(K.nwr == 1 && K.wr[0].reg == 0x60 && K.wr[0].buf[0] == 0, "60 = 00");
    CHECK(!T.it_running && !(K.itc[0] & (P1394_IT_CTX_RUN | P1394_IT_CTX_ACTIVE)), "stopped");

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
    CHECK(p1394_tunnel_it_start(&L, 0, 46990) == 1 && T.it_running && T.it_late_starts == 1, "late start");
    /* S exactly now counts as passed; S more than 4 s ahead is refused the same way */
    CHECK(p1394_tunnel_it_start(&L, 0, 47000) == 1 && p1394_tunnel_it_start(&L, 0, 47000 + 40000) == 1 &&
          T.it_late_starts == 3, "now, too far ahead");
    /* wrap: now = 127 s + 7999, S = 2000 cycles later = 1999 of second 0 */
    K.cycle_timer = (127u << 25) | (7999u << 12);
    CHECK(p1394_tunnel_it_start(&L, 0, 1999) == 0, "a start across the 128 s wrap");
    p1394_tunnel_it_stop(&L);
    /* cycleInconsistent again while starting: the match is off (9.5.1), so 1 (start again) though S is ahead */
    K.cycle_timer = (5u << 25) | (7000u << 12);
    K.int_event_on_run = P1394_INT_CYCLE_INCONSISTENT;
    CHECK(p1394_tunnel_it_start(&L, 0, 49000) == 1 && T.it_running && T.it_late_starts == 4,
          "cycleInconsistent during the start: start again");
    p1394_tunnel_it_stop(&L);
    K.int_event_on_run = 0;
    CHECK(p1394_tunnel_it_start(&L, 0, 49000) == 0 && !(K.int_event & P1394_INT_CYCLE_INCONSISTENT),
          "the next start clears it and runs");
    p1394_tunnel_it_stop(&L);

    /* a context that goes dead: -1, and run is cleared again */
    K.it_dead_on_run = 1;
    K.nops = 0;
    CHECK(p1394_tunnel_it_start(&L, 1, -1) < 0 && !T.it_running, "dead context");
    CHECK(op_is(7, 1, 0x214, P1394_IT_CTX_RUN) && !(K.itc[1] & P1394_IT_CTX_DEAD), "stopped again");
    CHECK(p1394_tunnel_it_start(&L, 8, -1) < 0, "bad context");

    /* a context that does not stop: -1, register 60 is NOT written (review S2/nit: 60 only with the
     * context stopped), it_running stays */
    K.it_dead_on_run = 0;
    CHECK(p1394_tunnel_it_start(&L, 0, -1) == 0, "start for the stuck stop");
    K.it_stuck = 1;
    K.nwr = 0;
    CHECK(p1394_tunnel_it_stop(&L) < 0 && K.nwr == 0 && T.it_running, "a stop that fails leaves 60 alone");
    K.it_stuck = 0;
    CHECK(p1394_tunnel_it_stop(&L) == 0 && K.nwr == 1 && !T.it_running, "then a stop that works");

    /* a count >= 8000 is whole seconds */
    K.cycle_timer = (3u << 25) | (8100u << 12);
    CHECK(p1394_tunnel_cycle_timer(&L, NULL, &now) == 0 && now == 24000, "invalid count");
    printf("ok: IT start / stop / status (register sequence, cycleMatch, late start, dead context)\n");
}

/* --- RAM-write batching through the queue port (review S2) ----------------------------------------- */

static struct {
    uint8_t started, done;
    uint8_t reply[8];
    uint32_t ram[128];
    unsigned writes, max_write, reads;
    int drop_one;                  /* knob: the next queue-port write runs one entry less */
} B;

static int bq_write(void *user, uint8_t reg, const uint8_t *buf, unsigned n)
{
    (void)user;
    if (reg != P1394_I2C_R_PORT || n % 12)
        return -1;
    B.writes++;
    if (n > B.max_write)
        B.max_write = n;
    unsigned k = n / 12 - (B.drop_one ? 1u : 0u);
    B.drop_one = 0;
    for (unsigned i = 0; i < k; i++) {
        const uint8_t *e = buf + 12 * i;
        uint32_t addr = (uint32_t)e[4] | (uint32_t)e[5] << 8 | (uint32_t)e[6] << 16 | (uint32_t)e[7] << 24;
        uint32_t data = (uint32_t)e[8] | (uint32_t)e[9] << 8 | (uint32_t)e[10] << 16 | (uint32_t)e[11] << 24;
        if (e[0] == PIN_PCI_OP_RAM_WR && addr / 4 < 128)
            B.ram[addr / 4] = data;
        B.started++;
        B.done++;
        memset(B.reply, 0, 8);
        B.reply[0] = e[2];
    }
    return 0;
}

static int bq_read(void *user, uint8_t reg, uint8_t *buf, unsigned n)
{
    (void)user;
    B.reads++;
    for (unsigned i = 0; i < n; i++) {
        unsigned r = reg + i;
        buf[i] = r == P1394_I2C_R_GO ? B.started : r == P1394_I2C_R_DONE ? B.done :
                 r >= P1394_I2C_R_REPLY && r < P1394_I2C_R_REPLY + 8u ? B.reply[r - P1394_I2C_R_REPLY] : 0;
    }
    return 0;
}

static void test_batch(void)
{
    static p1394_tunnel_i2c_io_t s;
    p1394_tunnel_io_t io;
    p1394_tunnel_i2c_t bus = { .write = bq_write, .read = bq_read, .user = NULL };
    pin_pci_entry_t e[12];
    memset(&B, 0, sizeof(B));
    p1394_tunnel_io_i2c_drain(&io, &s, &bus);
    for (unsigned i = 0; i < 12; i++)
        e[i] = (pin_pci_entry_t){ .op = PIN_PCI_OP_RAM_WR, .be = 0xf, .addr = 4 * i, .data = 0x1000u + i };
    CHECK(io.entry_batch && s.batch_max == 0, "batching present, off by default");
    CHECK(io.entry_batch(io.user, e, 12) == 0 && B.writes == 0, "off: nothing written (the caller goes one by one)");
    s.batch_max = 8;                  /* clamped to 5 (61-byte I2C writes) */
    CHECK(io.entry_batch(io.user, e, 12) == 12, "12 entries");
    CHECK(B.writes == 3 && B.max_write == 60 && s.batch_writes == 3 && s.batch_entries == 12, "5 + 5 + 2 per write");
    int ok = 1;
    for (unsigned i = 0; i < 12; i++)
        ok &= B.ram[i] == 0x1000u + i;
    CHECK(ok && B.started == 12 && B.done == 12, "every entry ran once, in order");
    B.drop_one = 1;
    CHECK(io.entry_batch(io.user, e, 3) < 0, "an entry missing from a write is an error");
    printf("ok: RAM-write batching through the queue port\n");
}

int main(void)
{
    test_identity();
    test_drain();
    test_it_regs();
    test_it_start_stop();
    test_batch();
    printf("all p1394 tunnel IT tests passed\n");
    return 0;
}
