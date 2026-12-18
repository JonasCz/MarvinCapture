/* Pinnacle Studio 500-USB open driver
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

#include "pin_pci.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------ entries / replies */

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

void pin_pci_entry_encode(const pin_pci_entry_t *e, uint8_t out[12])
{
    out[0] = e->op;
    out[1] = (uint8_t)((e->be & 0xf) << 4 | (e->cmd & 0xf));
    out[2] = e->tag;
    out[3] = e->flags;
    put32(out + 4, e->addr);
    put32(out + 8, e->data);
}

void pin_pci_reply_decode(const uint8_t in[8], pin_pci_reply_t *r)
{
    r->tag = in[0];
    r->status = in[1];
    r->retries = in[2];
    r->lat = in[3];
    r->data = get32(in + 4);
}

const char *pin_pci_status_text(unsigned status)
{
    switch (status) {
    case PIN_PCI_ST_OK: return "ok";
    case PIN_PCI_ST_MABORT: return "master abort (no DEVSEL#)";
    case PIN_PCI_ST_TABORT: return "target abort";
    case PIN_PCI_ST_RETRY: return "retry limit";
    case PIN_PCI_ST_FAULT: return "watchdog / fault / switched off during the cycle";
    case PIN_PCI_ST_REFUSED: return "refused (layer off or faulted)";
    case PIN_PCI_ST_BADOP: return "bad op";
    case PIN_PCI_ST_NOGRANT: return "grant timeout (bus not granted, nothing driven)";
    }
    return "?";
}

void pin_pci_stat_decode(uint32_t w, pin_pci_stat_t *s)
{
    s->fault_code = w & 0xf;
    s->fault = (int)((w >> 4) & 1);
    s->arb_state = (w >> 5) & 3;
    s->target_busy = (int)((w >> 7) & 1);
    s->n_retries = (w >> 8) & 0xff;
    s->n_writes = (w >> 16) & 0xff;
    s->n_reads = (w >> 24) & 0xff;
}

const char *pin_pci_fault_text(unsigned code)
{
    switch (code) {
    case 0: return "none";
    case 1: return "watchdog (a target claimed and never finished)";
    case 2: return "AD readback (another driver on an AD line)";
    case 3: return "C/BE# readback";
    case 4: return "FRAME#/IRDY# readback";
    case 5: return "TRDY#/DEVSEL#/STOP# readback";
    case 6: return "switched off while enabled (PA3, keep-alive, host or GNT# readback)";
    case 7: return "PAR readback (another driver on PAR)";
    }
    return "?";
}

const char *pin_pci_master_state_text(unsigned st)
{
    static const char *n[] = { "idle", "bus?", "step", "addr", "data", "end", "gap", "reply",
                               "delay", "loc", "loc2", "lrel" };
    return st < sizeof(n) / sizeof(n[0]) ? n[st] : "?";
}

/* ------------------------------------------------------------------ pciprobe */

const uint8_t pin_pci_ad_pin[PIN_PCI_NAD] = {
    67, 68, 69, 70, 71, 72, 73, 74, 76, 77, 78, 79, 82, 83, 84, 85,
    103, 104, 105, 106, 107, 108, 109, 110, 112, 113, 114, 119, 120, 121, 122, 123,
};

int pin_pci_is_anchor(unsigned pad)
{
    return pad == 0 || pad == 1 || pad == 15 || pad == 22 || pad == 23 || pad == 24;
}

static int in_list(unsigned v, const uint8_t *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (s[i] == v)
            return 1;
    return 0;
}

int pin_pci_lint_pciprobe_ok(const pin_fpkt_lint_t *l, char *why, size_t cap)
{
    static const uint8_t other[] = { 127, 128, 130, 131, 132, 133, 75, 91, 94, 111, 99, 100, 125, 129 };
    static const uint8_t od_ok[] = { 143 };
    static const uint8_t pu_ok[] = { 96, 97, 98, 99, 100, 125, 129 };
    if (why && cap)
        why[0] = 0;
    if (!l->has_lists) {
        if (why)
            snprintf(why, cap, "the .lint file has no allow= list (lint it again with the current lint_rbf.py)");
        return 0;
    }
    for (unsigned i = 0; i < l->nallow; i++)
        if (!in_list(l->allow[i], pin_pci_ad_pin, PIN_PCI_NAD) && !in_list(l->allow[i], other, sizeof(other))) {
            if (why)
                snprintf(why, cap, "pad %u is in the allow list (pciprobe may drive only the FX2 control pads, "
                         "AD, C/BE#, FRAME#, IRDY#, GNT# and PAR)", l->allow[i]);
            return 0;
        }
    for (unsigned i = 0; i < l->nod; i++)
        if (!in_list(l->od[i], od_ok, sizeof(od_ok))) {
            if (why)
                snprintf(why, cap, "pad %u is in the open-drain list (pciprobe's only one is 143, SDA)", l->od[i]);
            return 0;
        }
    for (unsigned i = 0; i < l->npullup; i++)
        if (!in_list(l->pullup[i], pu_ok, sizeof(pu_ok))) {
            if (why)
                snprintf(why, cap, "pad %u has a pull-up (pciprobe's are 96-100, 125 and 129)", l->pullup[i]);
            return 0;
        }
    return 1;
}

/* The dv image (design 1): fpga/dv/pads.sh DV_ALLOW / DV_OD / DV_PULLUP. Beyond pciprobe's it may
 * drive FD (1-7, 144), TRDY# 98, DEVSEL# 97 and STOP# 96 (target), the AD pads, C/BE#, IRDY#,
 * FRAME#, GNT# and PAR. Keep in step with pads.sh. */
int pin_pci_lint_dv_ok(const pin_fpkt_lint_t *l, char *why, size_t cap)
{
    static const uint8_t other[] = { 1, 2, 3, 4, 5, 6, 7, 144, 127, 128, 130, 131, 132, 133,
                                     75, 91, 94, 111, 96, 97, 98, 99, 100, 125, 129 };
    static const uint8_t od_ok[] = { 143 };
    static const uint8_t pu_ok[] = { 96, 97, 98, 99, 100, 125, 129 };
    if (why && cap)
        why[0] = 0;
    if (!l->has_lists) {
        if (why)
            snprintf(why, cap, "the .lint file has no allow= list (lint it again with the current lint_rbf.py)");
        return 0;
    }
    for (unsigned i = 0; i < l->nallow; i++)
        if (!in_list(l->allow[i], pin_pci_ad_pin, PIN_PCI_NAD) && !in_list(l->allow[i], other, sizeof(other))) {
            if (why)
                snprintf(why, cap, "pad %u is in the allow list (the dv image may drive only FD, the FX2 control "
                         "pads, AD, C/BE#, FRAME#, IRDY#, TRDY#, DEVSEL#, STOP#, GNT# and PAR)", l->allow[i]);
            return 0;
        }
    for (unsigned i = 0; i < l->nod; i++)
        if (!in_list(l->od[i], od_ok, sizeof(od_ok))) {
            if (why)
                snprintf(why, cap, "pad %u is in the open-drain list (the dv image's only one is 143, SDA)", l->od[i]);
            return 0;
        }
    for (unsigned i = 0; i < l->npullup; i++)
        if (!in_list(l->pullup[i], pu_ok, sizeof(pu_ok))) {
            if (why)
                snprintf(why, cap, "pad %u has a pull-up (the dv image's are 96-100, 125 and 129)", l->pullup[i]);
            return 0;
        }
    return 1;
}

void pin_pci_sample_decode(const uint8_t b[PIN_PCI_SAMPLE_BYTES], unsigned rev, pin_pci_sample_t *s)
{
    uint64_t hi = (uint64_t)b[4] | (uint64_t)b[5] << 8 | (uint64_t)b[6] << 16 | (uint64_t)b[7] << 24 |
                  (uint64_t)b[8] << 32;   /* sample bits 32..71 */
#define SB(n) ((uint8_t)((hi >> ((n) - 32)) & 1))
    s->ad = get32(b);
    s->cbe = (uint8_t)(hi & 0xf);
    s->frame = SB(36);
    s->irdy = SB(37);
    s->trdy = SB(38);
    s->devsel = SB(39);
    s->stop = SB(40);
    s->gnt = SB(41);
    s->inta = SB(42);
    s->p126 = SB(43);
    s->ad_oe = SB(44);
    s->cbe_oe = SB(45);
    s->frame_oe = SB(46);
    s->irdy_oe = SB(47);
    s->gnt_oe = SB(48);
    s->fault = SB(49);
    s->enabled = SB(50);
    s->pa3 = SB(51);
    s->arb_state = (uint8_t)((hi >> (52 - 32)) & 3);
    s->m_state = (uint8_t)((hi >> (54 - 32)) & 15);
    if (rev >= 2) {
        s->par = SB(58);
        s->par_oe = SB(59);
        s->ts_mask = 0xfff;
        s->ts = (uint16_t)((hi >> (60 - 32)) & 0xfff);
    } else {
        s->par = s->par_oe = 0;
        s->ts_mask = 0x3fff;
        s->ts = (uint16_t)((hi >> (58 - 32)) & 0x3fff);
    }
#undef SB
}

/* ------------------------------------------------------------------ address parity */

int pin_pci_parity32(uint32_t v)
{
    v ^= v >> 16;
    v ^= v >> 8;
    v ^= v >> 4;
    v ^= v >> 2;
    v ^= v >> 1;
    return (int)(v & 1);
}

/* the PAR level an address phase needs: even parity over AD, C/BE# (= the command) and PAR */
static int par_need(uint32_t addr, uint8_t cmd)
{
    return pin_pci_parity32(addr) ^ pin_pci_parity32(cmd & 0xfu);
}

static const int g_filler_pads[4] = { 15, 22, 23, 24 };

static int run_raw(pin_pci_par_t *p, pin_pci_cycle_fn fn, void *user, uint8_t cmd, uint8_t be, uint8_t flags,
                   uint32_t a, uint32_t data, pin_pci_reply_t *r)
{
    p->cycles++;
    int rc = fn(user, cmd, be, flags, a, data, r);
    if (rc)
        return rc;
    if (r->status == PIN_PCI_ST_OK) {
        if (p->known && p->value != par_need(a, cmd))
            p->mispredicts++;
        if (!(cmd & 1))   /* a read: the target drove PAR for its data phase */
            p->value = pin_pci_parity32(r->data) ^ pin_pci_parity32((uint32_t)(~be & 0xfu));
        else              /* a write: nobody drives PAR; it kept the level the address phase needed */
            p->value = par_need(a, cmd);
        p->known = 1;
    } else if (r->status == PIN_PCI_ST_TABORT) {
        p->value = !par_need(a, cmd);   /* (if parity was the reason) */
        p->known = 1;
    }
    return 0;
}

static int cfg_with_filler(pin_pci_par_t *p, pin_pci_cycle_fn fn, void *user, uint8_t cmd, uint8_t be,
                           uint8_t flags, uint32_t addr, uint32_t data, pin_pci_reply_t *r, uint32_t *sent)
{
    int fpad = -1;
    for (int i = 0; i < 4; i++)
        if (!(addr >> g_filler_pads[i] & 1)) {
            fpad = g_filler_pads[i];
            break;
        }
    uint32_t a = addr;
    if (fpad >= 0 && p->known && par_need(a, cmd) != p->value) {
        a ^= 1u << fpad;
        p->flips++;
    }
    int rc = run_raw(p, fn, user, cmd, be, flags, a, data, r);
    if (!rc && r->status == PIN_PCI_ST_TABORT && fpad >= 0) {
        a ^= 1u << fpad;
        p->retries++;
        rc = run_raw(p, fn, user, cmd, be, flags, a, data, r);
    }
    if (sent)
        *sent = a;
    return rc;
}

int pin_pci_par_cycle(pin_pci_par_t *p, pin_pci_cycle_fn fn, void *user, uint8_t cmd, uint8_t be, uint8_t flags,
                      uint32_t addr, uint32_t data, int filler, pin_pci_reply_t *r, uint32_t *sent)
{
    if (p->off) {   /* the image drives PAR: no filler, no setter, no retry */
        p->cycles++;
        if (sent)
            *sent = addr;
        return fn(user, cmd, be, flags, addr, data, r);
    }
    if (filler)
        return cfg_with_filler(p, fn, user, cmd, be, flags, addr, data, r, sent);
    int rc = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        int want = par_need(addr, cmd);
        /* setter reads until PAR = want: first the address that gave that parity last time, then
         * configuration reads with one or two of the pads 2..31 high (whatever registers they select) */
        for (int t = -1; t < 30 + 30 * 29 / 2 && (!p->known || p->value != want); t++) {
            uint32_t sa;
            if (t < 0) {
                if (!p->setter_ok[want])
                    continue;
                sa = p->setter_addr[want];
            } else if (t < 30) {
                sa = 1u << (t + 2);
            } else {
                int q = t - 30, i = 2;   /* pair number q of the pairs 2 <= i < j <= 31 */
                while (i < 31 && q >= 31 - i) {
                    q -= 31 - i;
                    i++;
                }
                if (i >= 31)
                    break;
                sa = 1u << i | 1u << (i + 1 + q);
            }
            pin_pci_reply_t sr;
            p->setters++;
            if ((rc = cfg_with_filler(p, fn, user, PIN_PCI_CMD_CFG_RD, 0xf, PIN_PCI_FLAGS_CFG, sa | p->cfg_base, 0, &sr,
                                      NULL)))
                return rc;
            if (sr.status == PIN_PCI_ST_OK) {
                p->setter_addr[p->value] = sa;
                p->setter_ok[p->value] = 1;
            }
        }
        if ((rc = run_raw(p, fn, user, cmd, be, flags, addr, data, r)))
            return rc;
        if (r->status != PIN_PCI_ST_TABORT)
            break;
        p->retries++;
        p->value = !want;   /* force the other way: the setter runs again */
    }
    if (sent)
        *sent = addr;
    return rc;
}

/* ------------------------------------------------------------------ map */

static int popcount32(uint32_t v)
{
    int n = 0;
    while (v) {
        v &= v - 1;
        n++;
    }
    return n;
}

static int lowbit(uint32_t v)
{
    for (int i = 0; i < 32; i++)
        if (v >> i & 1)
            return i;
    return -1;
}

void pin_pcimap_init(pin_pcimap_t *m)
{
    for (unsigned k = 0; k < PIN_PCI_NAD; k++)
        m->cand[k] = pin_pci_is_anchor(k) ? 1u << k : 0xffffffffu;
    pin_pcimap_propagate(m);
}

void pin_pcimap_identity(pin_pcimap_t *m)
{
    for (unsigned k = 0; k < PIN_PCI_NAD; k++)
        m->cand[k] = 1u << k;
}

int pin_pcimap_restrict(pin_pcimap_t *m, unsigned pad, uint32_t bits)
{
    m->cand[pad] &= bits;
    return m->cand[pad] ? 0 : -1;
}

int pin_pcimap_value(pin_pcimap_t *m, uint32_t pad_val, uint32_t true_val, uint32_t known)
{
    for (unsigned k = 0; k < PIN_PCI_NAD; k++) {
        uint32_t want = (pad_val >> k & 1) ? true_val : ~true_val;   /* bits b where true[b] == pad[k] */
        m->cand[k] &= want | ~known;
        if (!m->cand[k])
            return -1;
    }
    return 0;
}

/* Kuhn's augmenting paths: is there a bijection pads -> bits inside the candidate sets? */
static int match_try(const pin_pcimap_t *m, unsigned k, uint32_t *seen, int *pad_of)
{
    for (unsigned b = 0; b < 32; b++) {
        if (!(m->cand[k] >> b & 1) || (*seen >> b & 1))
            continue;
        *seen |= 1u << b;
        if (pad_of[b] < 0 || match_try(m, (unsigned)pad_of[b], seen, pad_of)) {
            pad_of[b] = (int)k;
            return 1;
        }
    }
    return 0;
}

static int matching_exists(const pin_pcimap_t *m)
{
    int pad_of[32];
    for (int b = 0; b < 32; b++)
        pad_of[b] = -1;
    for (unsigned k = 0; k < PIN_PCI_NAD; k++) {
        uint32_t seen = 0;
        if (!match_try(m, k, &seen, pad_of))
            return 0;
    }
    return 1;
}

int pin_pcimap_propagate(pin_pcimap_t *m)
{
    for (;;) {
        int changed = 0;
        for (unsigned k = 0; k < PIN_PCI_NAD; k++) {
            if (!m->cand[k])
                return -1;
            if (popcount32(m->cand[k]) != 1)
                continue;
            for (unsigned j = 0; j < PIN_PCI_NAD; j++)
                if (j != k && (m->cand[j] & m->cand[k])) {
                    m->cand[j] &= ~m->cand[k];
                    if (!m->cand[j])
                        return -1;
                    changed = 1;
                }
        }
        for (unsigned b = 0; b < 32; b++) {
            int n = 0, last = -1;
            for (unsigned k = 0; k < PIN_PCI_NAD; k++)
                if (m->cand[k] >> b & 1) {
                    n++;
                    last = (int)k;
                }
            if (n == 0)
                return -1;
            if (n == 1 && m->cand[last] != 1u << b) {
                m->cand[last] = 1u << b;
                changed = 1;
            }
        }
        if (!changed)
            break;
    }
    if (!matching_exists(m))
        return -1;   /* e.g. a value with more ones than its true value: no bijection fits */
    int solved = 0;
    for (unsigned k = 0; k < PIN_PCI_NAD; k++)
        solved += popcount32(m->cand[k]) == 1;
    return solved;
}

int pin_pcimap_bit_of(const pin_pcimap_t *m, unsigned pad)
{
    return popcount32(m->cand[pad]) == 1 ? lowbit(m->cand[pad]) : -1;
}

int pin_pcimap_pad_of(const pin_pcimap_t *m, unsigned bit)
{
    for (unsigned k = 0; k < PIN_PCI_NAD; k++)
        if (m->cand[k] == 1u << bit)
            return (int)k;
    return -1;
}

uint32_t pin_pcimap_to_pad(const pin_pcimap_t *m, uint32_t v, int *ok)
{
    uint32_t r = 0;
    int good = 1;
    for (unsigned b = 0; b < 32; b++) {
        if (!(v >> b & 1))
            continue;
        int k = pin_pcimap_pad_of(m, b);
        if (k < 0)
            good = 0;
        else
            r |= 1u << k;
    }
    if (ok)
        *ok = good;
    return r;
}

uint32_t pin_pcimap_from_pad(const pin_pcimap_t *m, uint32_t v, int *ok)
{
    uint32_t r = 0;
    int good = 1;
    for (unsigned k = 0; k < PIN_PCI_NAD; k++) {
        if (!(v >> k & 1))
            continue;
        int b = pin_pcimap_bit_of(m, k);
        if (b < 0)
            good = 0;
        else
            r |= 1u << b;
    }
    if (ok)
        *ok = good;
    return r;
}

/* ------------------------------------------------------------------ discovery */

void pin_pcidisc_cfg_model(unsigned reg, uint32_t *value, uint32_t *known)
{
    uint32_t v = 0, k = 0xffffffffu;   /* reserved registers read 0 */
    switch (reg & 0xfc) {
    case 0x00: v = 0x581111c1; break;                       /* device 5811, vendor 11c1 */
    case 0x04: v = 0x02900000; k = 0x07f7ffff; break;       /* status 0290 (error bits and bit 3 INT_STATUS,
                                                             * live and undefined after reset, unknown), command 0 */
    case 0x08: v = 0x0c001000; k = 0xffffff00; break;       /* class 0c0010, revision unknown (6x / 7x) */
    case 0x0c: v = 0; k = 0xffff0000; break;                /* BIST, header type 0; latency / cache line: EEPROM */
    case 0x10: v = 0; break;                                /* BAR0 after reset */
    case 0x28: k = 0; break;                                /* CardBus CIS: 0 (07) or 0x80 (06) */
    case 0x2c: k = 0; break;                                /* subsystem IDs: EEPROM */
    case 0x34: v = 0x44; break;                             /* capabilities pointer */
    case 0x3c: v = 0x0100; k = 0x0000ffff; break;           /* int pin 1, line 0; Min_Gnt / Max_Lat: EEPROM */
    case 0x44: v = 0x0001; k = 0x0000ffff; break;           /* PM capability: next 0, ID 1; PMC: EEPROM */
    default:
        if ((reg & 0xfc) >= 0x40)
            k = 0;                                          /* device specific (GUID load at 70/80, ...) */
        break;
    }
    *value = v & k;
    *known = k;
}

enum {
    D_SCAN, D_SINGLE, D_COMBO, D_SOLVE_R, D_BAR_WR, D_BAR_RD, D_INT_WR, D_INT_RD, D_INT_RST, D_CMD_ON,
    D_MEM, D_ECHO, D_LPS, D_CMD_OFF, D_VERIFY, D_DONE, D_FAILED,
};

/* the memory stage: OHCI registers (FW322 07 T100 data sheet section 5). Kinds:
 *   0 read
 *   1 read, write all ones, read, write the first value back
 *   2 byte lanes (the C/BE# lines are not scrambled): read, then per byte lane 1..3 write 0, write
 *     all ones with only that lane enabled, read (ones exactly in that byte); write the first value back
 *   3 IntEvent: write all ones to IntEventSet (80), read, write all ones to IntEventClear (84)
 *   4 write all ones (IntMaskClear: masterIntEnable and every mask bit off; IntMask is undefined
 *     after reset, and INTA# shares the net with the FX2's FLAGD in alt 1)
 *   5 read; must be exactly `value` (else the discovery stops: IntMask did not clear) */
typedef struct {
    uint16_t off;
    uint8_t kind;
    uint32_t value, known; /* expected (kind 0: as read; kinds 1 / 3: after the all-ones write) */
    const char *name;
} memprobe_t;
static const memprobe_t g_mem[] = {
    { 0x08c, 4, 0, 0, "IntMaskClear" },
    { 0x088, 5, 0, 0xffffffff, "IntMask read back (must be 0)" },
    { 0x000, 0, 0x00010000, 0xfeffff0f, "Version (major 01, reserved bits)" },
    { 0x004, 0, 0x00000000, 0x7d00ff00, "GUID_ROM (reserved bits)" },
    { 0x01c, 0, 0x31333934, 0xffffffff, "BusID \"1394\"" },
    { 0x008, 1, 0x00000fff, 0xffffffff, "ATRetries (RW 11:0)" },
    { 0x020, 1, 0x0000f002, 0x0000ffff, "BusOptions (max_rec RW, Lnk_spd 010)" },
    { 0x0dc, 1, 0x000000ff, 0xffffffff, "FairnessControl (pri_req RW 7:0)" },
    { 0x018, 2, 0, 0, "ConfigROMhdr byte lanes" },
    /* bits 29, 18, 15 did not set on the 500 (read 4ffb033f): unknown */
    { 0x080, 3, 0x6fff833f, 0xdffb7f3f, "IntEvent (settable bits)" },
};
#define NMEM ((int)(sizeof(g_mem) / sizeof(g_mem[0])))

/* step `sub` of probe p: 0 when there is none; else *off (register offset), *wr, *be, *data (writes),
 * *rd_apply and the expected *v / *k (reads that are checked) */
static int mem_step(const memprobe_t *p, int sub, uint32_t saved, unsigned *off, int *wr, uint8_t *be,
                    uint32_t *data, int *rd_apply, uint32_t *v, uint32_t *k)
{
    *off = p->off;
    *wr = 0;
    *be = 0xf;
    *data = 0;
    *rd_apply = 0;
    *v = p->value;
    *k = p->known;
    switch (p->kind) {
    case 0:
        *rd_apply = 1;
        return sub == 0;
    case 1:
        switch (sub) {
        case 0: return 1;                                       /* read the value to restore */
        case 1: *wr = 1; *data = 0xffffffffu; return 1;
        case 2: *rd_apply = 1; return 1;
        case 3: *wr = 1; *data = saved; return 1;
        }
        return 0;
    case 3:
        switch (sub) {
        case 0: *wr = 1; *data = 0xffffffffu; return 1;
        case 1: *rd_apply = 1; return 1;
        case 2: *off = p->off + 4; *wr = 1; *data = 0xffffffffu; return 1;
        }
        return 0;
    case 4:
        *wr = 1;
        *data = 0xffffffffu;
        return sub == 0;
    case 5:
        return sub == 0;
    default:
        break;
    }
    if (sub == 0)
        return 1;
    if (sub >= 1 && sub <= 9) {
        int lane = 1 + (sub - 1) / 3, st = (sub - 1) % 3;
        if (st == 0) {
            *wr = 1;
        } else if (st == 1) {
            *wr = 1;
            *be = (uint8_t)(1u << lane);
            *data = 0xffffffffu;
        } else {
            *rd_apply = 1;
            *v = 0xffu << (8 * lane);
            *k = 0xffffffffu;
        }
        return 1;
    }
    if (sub == 10) {
        *wr = 1;
        *data = saved;
        return 1;
    }
    return 0;
}

static void dlog(pin_pcidisc_t *d, const char *fmt, ...)
{
    if (d->loglen + 2 >= sizeof(d->log))
        return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(d->log + d->loglen, sizeof(d->log) - d->loglen, fmt, ap);
    va_end(ap);
    if (n > 0)
        d->loglen += (size_t)n < sizeof(d->log) - d->loglen ? (size_t)n : sizeof(d->log) - d->loglen - 1;
}

static int dfail(pin_pcidisc_t *d, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(d->msg, sizeof(d->msg), fmt, ap);
    va_end(ap);
    d->stage = D_FAILED;
    return -1;
}

void pin_pcidisc_init(pin_pcidisc_t *d, const pin_pcidisc_opts_t *o)
{
    memset(d, 0, sizeof(*d));
    if (o)
        d->opt = *o;
    pin_pcimap_init(&d->map);
    d->idsel_pad = -1;
    d->idx = -1;  /* first a read with no AD pad high; the scan (if needed) skips the AD0/AD1 anchors */
}

static void req_cfg(pin_pci_req_t *r, int wr, uint32_t addr, uint32_t data, uint8_t be, const char *what)
{
    r->cmd = wr ? PIN_PCI_CMD_CFG_WR : PIN_PCI_CMD_CFG_RD;
    r->be = be;
    r->flags = PIN_PCI_FLAGS_CFG;
    r->filler = 1;
    r->addr = addr;
    r->data = data;
    snprintf(r->what, sizeof(r->what), "%s", what);
}

static void req_mem(pin_pci_req_t *r, int wr, uint32_t addr, uint32_t data, const char *what)
{
    r->cmd = wr ? PIN_PCI_CMD_MEM_WR : PIN_PCI_CMD_MEM_RD;
    r->be = 0xf;
    r->flags = 0;
    r->addr = addr;
    r->data = data;
    snprintf(r->what, sizeof(r->what), "%s", what);
}

#define IDS(d) ((d)->idsel_pad >= 0 ? 1u << (d)->idsel_pad : 0u)

/* pad-order address of config register `reg` (true order), from the solved pads; -1 if unknown */
static int cfg_addr(const pin_pcidisc_t *d, unsigned reg, uint32_t *addr)
{
    int ok;
    uint32_t a = pin_pcimap_to_pad(&d->map, reg, &ok);
    if (!ok)
        return -1;
    *addr = a | IDS(d);
    return 0;
}

static int mem_addr(const pin_pcidisc_t *d, unsigned off, uint32_t *addr)
{
    int ok;
    uint32_t a = pin_pcimap_to_pad(&d->map, off, &ok);
    if (!ok)
        return -1;
    *addr = d->sizing | a;   /* BAR0 holds the all-ones sizing value: base = its pads that read 1 */
    return 0;
}

static int apply(pin_pcidisc_t *d, uint32_t pad_val, uint32_t true_val, uint32_t known, const char *what)
{
    if (pin_pcimap_value(&d->map, pad_val, true_val, known) < 0 || pin_pcimap_propagate(&d->map) < 0)
        return dfail(d, "%s: the value read (%08x in pad order) contradicts what is known (expected %08x in "
                     "the bits %08x)", what, pad_val, true_val, known);
    return 0;
}

/* tries every assignment of AD2..7 to the six register-number pads against all config reads */
static int solve_r(pin_pcidisc_t *d)
{
    int perm[6] = { 0, 1, 2, 3, 4, 5 };
    pin_pcimap_t keep;
    int found = 0;
    for (;;) {
        pin_pcimap_t m = d->map;
        int bad = 0;
        for (int i = 0; i < 6 && !bad; i++)
            bad = pin_pcimap_restrict(&m, (unsigned)d->r_pad[i], 1u << (2 + perm[i])) < 0;
        for (int o = 0; o < d->nobs && !bad; o++) {
            unsigned reg = 0;
            for (int i = 0; i < 6; i++)
                if (d->obs[o].addr >> d->r_pad[i] & 1)
                    reg |= 1u << (2 + perm[i]);
            uint32_t v, k;
            pin_pcidisc_cfg_model(reg, &v, &k);
            bad = pin_pcimap_value(&m, d->obs[o].data, v, k) < 0;
        }
        if (!bad && pin_pcimap_propagate(&m) >= 0) {
            if (!found)
                keep = m;
            found++;
        }
        /* next permutation (lexicographic) */
        int i = 4;
        while (i >= 0 && perm[i] > perm[i + 1])
            i--;
        if (i < 0)
            break;
        int j = 5;
        while (perm[j] < perm[i])
            j--;
        int t = perm[i];
        perm[i] = perm[j];
        perm[j] = t;
        for (int a = i + 1, b = 5; a < b; a++, b--) {
            t = perm[a];
            perm[a] = perm[b];
            perm[b] = t;
        }
    }
    d->hyp_ok = found;
    if (found != 1)
        return dfail(d, found ? "%d assignments of AD2-7 to the register-number pads fit the configuration "
                     "reads: not unique" : "no assignment of AD2-7 to the register-number pads fits the "
                     "configuration reads (FW322 defaults): check the data sheet model or the pads", found);
    d->map = keep;
    dlog(d, "AD2-7 (register number): pads");
    for (int b = 2; b <= 7; b++)
        dlog(d, " %d=AD%d", pin_pcimap_pad_of(&d->map, (unsigned)b), b);
    dlog(d, "\n");
    return 0;
}

/* the two pads left for AD9/AD10, if that is the only open question about them */
static int pair_9_10(const pin_pcidisc_t *d, int *p, int *q)
{
    int n = 0;
    for (unsigned k = 0; k < PIN_PCI_NAD; k++)
        if (d->map.cand[k] & (3u << 9)) {
            if (d->map.cand[k] != 3u << 9)
                return 0;
            if (n < 2)
                (n ? q : p)[0] = (int)k;
            n++;
        }
    return n == 2;
}

/* ------------------------------------------------------------------ the link-power (LPS) stage
 *
 * Without SCLK (link not powered) the link-core registers read ffffffff and ignore writes, so the
 * memory stage cannot tell some AD lines apart (on the 500: {AD13, 17, 21, 29} and {AD14, 18, 19, 31}).
 * With LPS:
 *   - HCControlSet (050) gets the pads that may be AD19 (LPS). Allowed only when none of them may be
 *     AD16 (softReset) or AD17 (linkEnable); the others it may set are harmless with the link disabled
 *     (postedWriteEnable 18, BIBimageValid 31, a reserved bit). HCControlClear (054) with the same
 *     pads at the end.
 *   - wait for SCLK: BusOptions (020) stops reading ffffffff (at most 40 reads);
 *   - ConfigROMhdr (018) byte lanes, as in the memory stage (now writable), and restored;
 *   - PHY registers 1-5 read through PhyControl (0EC): rdDone (31) = 1, rdAddr (27:24), rdData (23:16)
 *     against the FW322 data sheet values (reg 1 3F, 2 E2, 3 40, 4 80|PC2, 5 Pwr_fail/Timeout open);
 *   - PHY register 7 = 20 (vendor identification page), registers 8-15 read (compliance 01, vendor ID
 *     00 60 1D, product ID 03 22 7x), register 7 = 00 again;
 *   - if AD18/AD19 are still open: PHY register 4 Pwr_class bit 2 toggled, read back, restored.
 * PHY writes never touch registers 1 (RHB, IBR, gap count) or 5 or a port register. Every step is a
 * soft check: a value that does not fit is logged and ignored. */
#define L_SET 0
#define L_HC 1
#define L_POLL 2
#define L_LANES 3
#define L_PHY0 4
#define L_PAGE1 5
#define L_PWR 6
#define L_CLEAR 7
#define L_END 8

static const memprobe_t g_lanes = { 0x018, 2, 0, 0, "ConfigROMhdr byte lanes (SCLK)" };
static const uint8_t g_phy0_reg[5] = { 1, 2, 3, 4, 5 };
static const uint8_t g_phy0_val[5] = { 0x3f, 0xe2, 0x40, 0x80, 0x00 };
static const uint8_t g_phy0_msk[5] = { 0xff, 0xff, 0xff, 0xfe, 0xe3 };
static const uint8_t g_phy1_val[8] = { 0x01, 0x00, 0x00, 0x60, 0x1d, 0x03, 0x22, 0x70 };
static const uint8_t g_phy1_msk[8] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xf0 };

/* pad-order PhyControl word: rdReg (15) or wrReg (14), regAddr (11:8), wrData (7:0); -1 if a pad is unknown */
static int phy_cmd(const pin_pcidisc_t *d, int wr, unsigned reg, unsigned val, uint32_t *out)
{
    int ok;
    *out = pin_pcimap_to_pad(&d->map, (wr ? 1u << 14 : 1u << 15) | (reg & 15u) << 8 | (val & 0xffu), &ok);
    return ok ? 0 : -1;
}

static void soft_apply(pin_pcidisc_t *d, uint32_t pad_val, uint32_t v, uint32_t k, const char *what)
{
    pin_pcimap_t keep = d->map;
    if (pin_pcimap_value(&d->map, pad_val, v, k) < 0 || pin_pcimap_propagate(&d->map) < 0) {
        d->map = keep;
        dlog(d, "lps: %s read %08x (pad order): does not fit, ignored\n", what, pad_val);
    }
}

static int lps_next(pin_pcidisc_t *d, pin_pci_req_t *req)
{
    uint32_t a, w;
    char t[64];
    for (;;) {
        switch (d->sub) {
        case L_SET: {
            uint32_t set = 0;
            int unsafe = 0;
            for (unsigned k = 0; k < PIN_PCI_NAD; k++)
                if (d->map.cand[k] >> 19 & 1) {
                    set |= 1u << k;
                    unsafe |= (d->map.cand[k] & (3u << 16)) != 0;
                }
            if (!set || unsafe || mem_addr(d, 0x050, &a) || mem_addr(d, 0x054, &w)) {
                dlog(d, "lps: skipped (the pads that may be AD19 may also be AD16/AD17, or offsets unknown)\n");
                return 0;
            }
            d->lps_set = set;
            d->phy4 = -1;
            dlog(d, "lps: HCControlSet with pads %08x (AD19 = LPS among them)\n", set);
            req_mem(req, 1, a, set, "lps: HCControlSet (LPS)");
            return 1;
        }
        case L_HC:
            mem_addr(d, 0x050, &a);
            req_mem(req, 0, a, 0, "lps: HCControl read");
            return 1;
        case L_POLL:
            if (mem_addr(d, 0x020, &a)) {
                d->sub = L_CLEAR;
                continue;
            }
            req_mem(req, 0, a, 0, "lps: wait for SCLK (BusOptions)");
            return 1;
        case L_LANES: {
            int wr, rd_apply;
            uint8_t be;
            unsigned off;
            uint32_t data, v, k;
            if (!mem_step(&g_lanes, d->idx, d->saved, &off, &wr, &be, &data, &rd_apply, &v, &k) ||
                mem_addr(d, off, &a)) {
                d->sub = L_PHY0;
                d->idx = 0;
                continue;
            }
            req_mem(req, wr, a, data, wr ? "lps: write ConfigROMhdr" : "lps: read ConfigROMhdr");
            req->be = be;
            return 1;
        }
        case L_PHY0:
            if (d->idx >= 10 || mem_addr(d, 0x0ec, &a)) {
                d->sub = L_PAGE1;
                d->idx = 0;
                continue;
            }
            if (d->idx & 1) {
                snprintf(t, sizeof(t), "lps: PhyControl read (PHY register %u)", g_phy0_reg[d->idx / 2]);
                req_mem(req, 0, a, 0, t);
            } else {
                if (phy_cmd(d, 0, g_phy0_reg[d->idx / 2], 0, &w)) {
                    dlog(d, "lps: PHY reads skipped (PhyControl command pads unknown)\n");
                    d->sub = L_PAGE1;
                    d->idx = 0;
                    continue;
                }
                snprintf(t, sizeof(t), "lps: PHY register %u read command", g_phy0_reg[d->idx / 2]);
                req_mem(req, 1, a, w, t);
            }
            return 1;
        case L_PAGE1:
            /* idx 0: reg 7 = 20; 1..16: read pairs for 8..15; 17: reg 7 = 00 */
            if (d->idx > 17 || mem_addr(d, 0x0ec, &a)) {
                d->sub = L_PWR;
                d->idx = 0;
                continue;
            }
            if (d->idx == 0 || d->idx == 17) {
                if (phy_cmd(d, 1, 7, d->idx ? 0x00 : 0x20, &w)) {
                    dlog(d, "lps: PHY page 1 skipped (wrReg pad unknown)\n");
                    d->sub = L_PWR;
                    d->idx = 0;
                    continue;
                }
                req_mem(req, 1, a, w, d->idx ? "lps: PHY register 7 = 00 (page 0)" : "lps: PHY register 7 = 20 (page 1)");
            } else {
                unsigned r = 8 + (unsigned)(d->idx - 1) / 2;
                if ((d->idx - 1) & 1) {
                    snprintf(t, sizeof(t), "lps: PhyControl read (PHY register %u)", r);
                    req_mem(req, 0, a, 0, t);
                } else {
                    phy_cmd(d, 0, r, 0, &w);
                    snprintf(t, sizeof(t), "lps: PHY register %u read command", r);
                    req_mem(req, 1, a, w, t);
                }
            }
            return 1;
        case L_PWR: {
            int p18 = pin_pcimap_pad_of(&d->map, 18), p19 = pin_pcimap_pad_of(&d->map, 19);
            if ((p18 >= 0 && p19 >= 0) || d->phy4 < 0 || d->idx > 3 || mem_addr(d, 0x0ec, &a)) {
                d->sub = L_CLEAR;
                continue;
            }
            int bad = 0;
            if (d->idx == 0)
                bad = phy_cmd(d, 1, 4, (unsigned)d->phy4 | 0x04, &w);
            else if (d->idx == 1)
                bad = phy_cmd(d, 0, 4, 0, &w);
            else if (d->idx == 3)
                bad = phy_cmd(d, 1, 4, (unsigned)d->phy4, &w);
            if (bad) {
                d->sub = L_CLEAR;
                continue;
            }
            if (d->idx == 2)
                req_mem(req, 0, a, 0, "lps: PhyControl read (PHY register 4, Pwr_class bit 2 set)");
            else
                req_mem(req, 1, a, w, d->idx == 0 ? "lps: PHY register 4 Pwr_class bit 2 on"
                                      : d->idx == 1 ? "lps: PHY register 4 read command"
                                                    : "lps: PHY register 4 restored");
            return 1;
        }
        case L_CLEAR:
            if (!d->lps_set || mem_addr(d, 0x054, &a))
                return 0;
            req_mem(req, 1, a, d->lps_set, "lps: HCControlClear (LPS off)");
            return 1;
        default:
            return 0;
        }
    }
}

static void lps_reply(pin_pcidisc_t *d, uint32_t data)
{
    switch (d->sub) {
    case L_SET:
        d->sub = L_HC;
        return;
    case L_HC:
        dlog(d, "lps: HCControl reads %08x (pad order)\n", data);
        d->sub = L_POLL;
        d->lps_poll = 0;
        return;
    case L_POLL:
        if (data != 0xffffffffu) {
            dlog(d, "lps: SCLK after %d reads (BusOptions %08x)\n", d->lps_poll + 1, data);
            d->sub = L_LANES;
            d->idx = 0;
        } else if (++d->lps_poll >= 40) {
            dlog(d, "lps: no SCLK (BusOptions still ffffffff): LPS off again\n");
            d->sub = L_CLEAR;
        }
        return;
    case L_LANES: {
        int wr, rd_apply;
        uint8_t be;
        unsigned off;
        uint32_t wd, v, k;
        mem_step(&g_lanes, d->idx, d->saved, &off, &wr, &be, &wd, &rd_apply, &v, &k);
        if (!wr && d->idx == 0)
            d->saved = data;
        if (!wr && rd_apply)
            soft_apply(d, data, v, k, "ConfigROMhdr byte lane");
        d->idx++;
        return;
    }
    case L_PHY0:
        if (d->idx & 1) {
            int i = d->idx / 2;
            uint32_t v = 1u << 31 | (uint32_t)g_phy0_reg[i] << 24 | (uint32_t)g_phy0_val[i] << 16;
            uint32_t k = 0xff000000u | (uint32_t)g_phy0_msk[i] << 16;
            char t[48];
            snprintf(t, sizeof(t), "PHY register %u", g_phy0_reg[i]);
            soft_apply(d, data, v, k, t);
            if (g_phy0_reg[i] == 4) {
                int p16 = pin_pcimap_pad_of(&d->map, 16);
                d->phy4 = p16 < 0 ? -1 : (int)(0x80u | (data >> p16 & 1u));
            }
        }
        d->idx++;
        return;
    case L_PAGE1:
        if (d->idx >= 1 && d->idx <= 16 && ((d->idx - 1) & 1)) {
            int i = (d->idx - 1) / 2;
            uint32_t v = 1u << 31 | (uint32_t)(8 + i) << 24 | (uint32_t)g_phy1_val[i] << 16;
            uint32_t k = 0xff000000u | (uint32_t)g_phy1_msk[i] << 16;
            char t[48];
            snprintf(t, sizeof(t), "PHY register %d (page 1)", 8 + i);
            soft_apply(d, data, v, k, t);
        }
        d->idx++;
        return;
    case L_PWR:
        if (d->idx == 2) {
            uint32_t v = 1u << 31 | 4u << 24 | (uint32_t)(d->phy4 | 0x04) << 16;
            soft_apply(d, data, v, 0xffff0000u, "PHY register 4 with Pwr_class bit 2");
        }
        d->idx++;
        return;
    case L_CLEAR:
        dlog(d, "lps: LPS off; solved %d of 32\n", pin_pcimap_propagate(&d->map));
        d->sub = L_END;
        return;
    default:
        return;
    }
}

int pin_pcidisc_next(pin_pcidisc_t *d, pin_pci_req_t *req)
{
    memset(req, 0, sizeof(*req));
    for (;;) {
        switch (d->stage) {
        case D_SCAN:
            if (d->idx < 0) {
                req_cfg(req, 0, 0, 0, 0xf, "register 0 with no AD pad high (IDSEL strapped?)");
                break;
            }
            if (d->idx < PIN_PCI_NAD) {
                char w[64];
                snprintf(w, sizeof(w), "IDSEL scan: pad %d (FPGA %u)", d->idx, pin_pci_ad_pin[d->idx]);
                req_cfg(req, 0, 1u << d->idx, 0, 0xf, w);
                break;
            }
            if (d->idsel_strapped) {
                dlog(d, "IDSEL: not on an AD line (a cycle with no AD pad high is claimed); IDs read %08x "
                     "(pad order)\n", d->id_data);
            } else {
                if (d->idsel_pad < 0)
                    return dfail(d, "IDSEL scan: no pad answered (PRST# released? alt 1, Trhfa waited?)");
                if (pin_pcimap_restrict(&d->map, (unsigned)d->idsel_pad, 0xfffff800u) < 0)
                    return dfail(d, "IDSEL pad %d is an anchor below AD11", d->idsel_pad);
                dlog(d, "IDSEL: pad %d (FPGA %u); IDs read %08x (pad order)\n", d->idsel_pad,
                     pin_pci_ad_pin[d->idsel_pad], d->id_data);
            }
            if (apply(d, d->id_data, 0x581111c1, 0xffffffffu, "IDs (register 0)"))
                return -1;
            d->stage = D_SINGLE;
            d->idx = 0;
            continue;
        case D_SINGLE:
            while (d->idx < PIN_PCI_NAD && (d->idx < 2 || d->idx == d->idsel_pad))
                d->idx++;
            if (d->idx < PIN_PCI_NAD) {
                char w[64];
                snprintf(w, sizeof(w), "register-number pads: pad %d", d->idx);
                req_cfg(req, 0, IDS(d) | 1u << d->idx, 0, 0xf, w);
                break;
            }
            {
                int nh = 0;
                d->nr = d->nf = 0;
                for (int k = 2; k < PIN_PCI_NAD; k++) {
                    if (k == d->idsel_pad)
                        continue;
                    if (d->cls[k] == 1 && d->nr < 6)
                        d->r_pad[d->nr] = k;
                    d->nr += d->cls[k] == 1;
                    d->nf += d->cls[k] == 2;
                    nh += d->cls[k] == 3;
                }
                dlog(d, "single probes: %d register-number pads, %d function pads, %d ignored\n", d->nr, d->nf, nh);
                if (d->nr != 6)
                    return dfail(d, "expected 6 pads that select another configuration register (AD2-7), found %d",
                                 d->nr);
                if (d->nf != 0 && d->nf != 3)
                    return dfail(d, "expected 3 pads (AD8-10, function number) to master-abort, or none; found %d",
                                 d->nf);
                int bad = 0;
                for (int k = 2; k < PIN_PCI_NAD; k++) {
                    if (k == d->idsel_pad)
                        continue;
                    uint32_t set = d->cls[k] == 1 ? 0xfcu : d->cls[k] == 2 ? 0x700u
                                   : d->nf ? 0xfffff800u : 0xffffff00u;
                    bad |= pin_pcimap_restrict(&d->map, (unsigned)k, set) < 0;
                }
                if (bad || pin_pcimap_propagate(&d->map) < 0)
                    return dfail(d, "the pad classes contradict the anchors (AD0/1/15/22/23/24)");
            }
            d->stage = D_COMBO;
            d->idx = 0;
            continue;
        case D_COMBO:
            while (d->idx < 64 && popcount32((uint32_t)d->idx) < 2)
                d->idx++;
            if (d->idx < 64) {
                uint32_t a = IDS(d);
                for (int i = 0; i < 6; i++)
                    if (d->idx >> i & 1)
                        a |= 1u << d->r_pad[i];
                char w[64];
                snprintf(w, sizeof(w), "configuration register combination %d of 57", d->sub + 1);
                req_cfg(req, 0, a, 0, 0xf, w);
                break;
            }
            d->stage = D_SOLVE_R;
            continue;
        case D_SOLVE_R:
            if (solve_r(d))
                return -1;
            d->stage = D_BAR_WR;
            continue;
        case D_BAR_WR: {
            uint32_t a;
            if (cfg_addr(d, 0x10, &a))
                return dfail(d, "internal: AD4 not known");
            req_cfg(req, 1, a, 0xffffffffu, 0xf, "BAR0 = all ones (sizing)");
            break;
        }
        case D_BAR_RD: {
            uint32_t a;
            cfg_addr(d, 0x10, &a);
            req_cfg(req, 0, a, 0, 0xf, "BAR0 read back");
            break;
        }
        case D_INT_WR:
        case D_INT_RD:
        case D_INT_RST: {
            if (!d->opt.mem) {
                d->stage = D_VERIFY;
                d->sub = 0;
                continue;
            }
            uint32_t a;
            if (cfg_addr(d, 0x3c, &a))
                return dfail(d, "internal: AD2-5 not known");
            if (d->stage == D_INT_WR)
                req_cfg(req, 1, a, 0xffffffffu, 0x1, "interrupt line = ff");
            else if (d->stage == D_INT_RD)
                req_cfg(req, 0, a, 0, 0xf, "interrupt line / pin read");
            else
                req_cfg(req, 1, a, 0, 0x1, "interrupt line = 0 (restore)");
            break;
        }
        case D_CMD_ON:
        case D_CMD_OFF: {
            uint32_t a;
            cfg_addr(d, 0x04, &a);
            if (d->stage == D_CMD_ON)
                req_cfg(req, 1, a, 1u << 1, 0x3, "Command = memory enable");   /* AD1: anchor pad 1 */
            else
                req_cfg(req, 1, a, 0, 0x3, "Command = 0");
            break;
        }
        case D_MEM: {
            if (d->idx >= NMEM) {
                d->stage = D_ECHO;
                d->sub = 0;
                continue;
            }
            const memprobe_t *p = &g_mem[d->idx];
            uint32_t a;
            int wr, rd_apply;
            uint8_t be;
            unsigned off;
            uint32_t data, v, k;
            if (!mem_step(p, d->sub, d->saved, &off, &wr, &be, &data, &rd_apply, &v, &k)) {
                d->idx++;
                d->sub = 0;
                continue;
            }
            if (mem_addr(d, off, &a)) {
                if (p->kind == 4)
                    return dfail(d, "memory: %s: offset bits not solved", p->name);
                dlog(d, "memory: %s skipped (offset bits not solved)\n", p->name);
                d->idx++;
                d->sub = 0;
                continue;
            }
            char w[64];
            snprintf(w, sizeof(w), "%s %s", wr ? "write" : "read", p->name);
            req_mem(req, wr, a, data, w);
            req->be = be;
            break;
        }
        case D_ECHO: {
            int p, q;
            if (d->sub == 0) {
                if (!pair_9_10(d, &p, &q)) {
                    d->stage = d->opt.lps ? D_LPS : D_CMD_OFF;
                    d->sub = d->idx = 0;
                    continue;
                }
                d->echo_pad[0] = p;
                d->echo_pad[1] = q;
            }
            uint32_t a;
            if (mem_addr(d, 0x10, &a))
                return dfail(d, "internal: AD4 not known");
            a |= 1u << d->echo_pad[0];
            /* 0x410 = IR context 0 ContextMatch (RW), 0x210 = IT context 1 ContextControlSet (the low bits
             * are read-only event code): 3 (the AD0/AD1 anchors) comes back only from the first */
            if (d->sub == 0)
                req_mem(req, 1, a, 0x3, "AD9/AD10: write 3 to offset 0x010 | pad");
            else if (d->sub == 1)
                req_mem(req, 0, a, 0, "AD9/AD10: read it back");
            else
                req_mem(req, 1, a, 0, "AD9/AD10: write 0 (restore)");
            break;
        }
        case D_LPS: {
            int r = lps_next(d, req);
            if (r < 0)
                return -1;
            if (r == 0) {
                d->stage = D_CMD_OFF;
                continue;
            }
            break;
        }
        case D_VERIFY: {
            if (d->sub >= 3) {
                d->stage = D_DONE;
                continue;
            }
            static const unsigned vr[3] = { 0x00, 0x08, 0x34 };
            uint32_t a;
            if (pin_pcimap_propagate(&d->map) != 32 || cfg_addr(d, vr[d->sub], &a)) {
                d->stage = D_DONE;
                continue;
            }
            char w[64];
            snprintf(w, sizeof(w), "verify: configuration register %02x in true order", vr[d->sub]);
            req_cfg(req, 0, a, 0, 0xf, w);
            break;
        }
        case D_DONE: {
            int n = pin_pcimap_propagate(&d->map);
            dlog(d, "solved %d of 32 pads\n", n);
            d->guess_ok = 0;
            d->guessed = 0;
            if (n >= 0 && n < 32) {
                pin_pcimap_t g = d->map;
                int bad = 0;
                for (unsigned k = 0; k < PIN_PCI_NAD; k++)
                    if (popcount32(g.cand[k]) != 1) {
                        d->guessed |= 1u << k;   /* pad k = AD k in the guess */
                        bad |= pin_pcimap_restrict(&g, k, 1u << k) < 0;
                    }
                if (!bad && pin_pcimap_propagate(&g) == 32) {
                    d->guess = g;
                    d->guess_ok = 1;
                    dlog(d, "the pad-order guess fits the %d open pads\n", 32 - n);
                } else {
                    dlog(d, "the pad-order guess does not fit the open pads\n");
                }
            }
            /* Status bit 3 (INT_STATUS, dword bit 19) from the reading of register 04: the only view of
             * the FW3226's INTA# (the pad carries the FX2's FLAGD in alt 1) */
            d->int_status = -1;
            const pin_pcimap_t *im = pin_pcimap_pad_of(&d->map, 19) < 0 && d->guess_ok ? &d->guess : &d->map;
            int p19 = pin_pcimap_pad_of(im, 19), p2 = pin_pcimap_pad_of(im, 2);
            if (p19 >= 0 && p2 >= 0)
                for (int o = 0; o < d->nobs; o++)
                    if (d->obs[o].addr == (IDS(d) | 1u << p2)) {
                        d->int_status = (int)(d->obs[o].data >> p19 & 1);
                        dlog(d, "Status INT_STATUS (INTA# pending) at the register-number probe: %d%s\n", d->int_status,
                             im == &d->guess ? " (AD19 from the guess)" : "");
                        break;
                    }
            return 0;
        }
        default:
            return -1;
        }
        d->last = *req;
        return 1;
    }
}

void pin_pcidisc_reply(pin_pcidisc_t *d, unsigned status, uint32_t data)
{
    switch (d->stage) {
    case D_SCAN:
        if (d->idx < 0) {
            if (status == PIN_PCI_ST_OK) {
                d->idsel_strapped = 1;
                d->id_data = data;
                d->idx = PIN_PCI_NAD;   /* no scan */
            } else if (status == PIN_PCI_ST_MABORT) {
                d->idx = 2;
            } else {
                dfail(d, "register 0 with no AD pad high: %s (with both address parities)", pin_pci_status_text(status));
            }
            return;
        }
        if (status == PIN_PCI_ST_OK) {
            if (d->idsel_pad >= 0) {
                dfail(d, "IDSEL scan: pads %d and %d both answer", d->idsel_pad, d->idx);
                return;
            }
            d->idsel_pad = d->idx;
            d->id_data = data;
        } else if (status != PIN_PCI_ST_MABORT) {
            dfail(d, "IDSEL scan, pad %d: %s", d->idx, pin_pci_status_text(status));
            return;
        }
        d->idx++;
        return;
    case D_SINGLE:
        if (status == PIN_PCI_ST_MABORT)
            d->cls[d->idx] = 2;
        else if (status != PIN_PCI_ST_OK) {
            dfail(d, "pad %d: %s", d->idx, pin_pci_status_text(status));
            return;
        } else {
            d->cls[d->idx] = data == d->id_data ? 3 : 1;
            if (d->nobs < (int)(sizeof(d->obs) / sizeof(d->obs[0]))) {
                d->obs[d->nobs].addr = d->last.addr;
                d->obs[d->nobs].status = (uint8_t)status;
                d->obs[d->nobs].data = data;
                d->nobs++;
            }
        }
        d->idx++;
        return;
    case D_COMBO:
        if (status != PIN_PCI_ST_OK) {
            dfail(d, "configuration read %08x: %s", d->last.addr, pin_pci_status_text(status));
            return;
        }
        if (d->nobs < (int)(sizeof(d->obs) / sizeof(d->obs[0]))) {
            d->obs[d->nobs].addr = d->last.addr;
            d->obs[d->nobs].status = (uint8_t)status;
            d->obs[d->nobs].data = data;
            d->nobs++;
        }
        d->idx++;
        d->sub++;
        return;
    default:
        break;
    }
    if (status != PIN_PCI_ST_OK) {
        dfail(d, "%s: %s", d->last.what, pin_pci_status_text(status));
        return;
    }
    switch (d->stage) {
    case D_BAR_WR:
        d->stage = D_BAR_RD;
        return;
    case D_BAR_RD: {
        int zeros = 32 - popcount32(data);
        d->sizing = data;
        d->size_bits = zeros;
        if (zeros < 4 || zeros > 24) {
            dfail(d, "BAR0 sizing read %08x (pad order): %d zero bits", data, zeros);
            return;
        }
        uint32_t want = ~((1u << zeros) - 1u);
        dlog(d, "BAR0 sizing: %d KB register space\n", (1 << zeros) / 1024);
        if (apply(d, data, want, 0xffffffffu, "BAR0 sizing"))
            return;
        d->stage = D_INT_WR;
        return;
    }
    case D_INT_WR:
        d->stage = D_INT_RD;
        return;
    case D_INT_RD:
        if (apply(d, data, 0x01ff, 0xffff, "interrupt line ff / pin 01"))
            return;
        d->stage = D_INT_RST;
        return;
    case D_INT_RST:
        d->stage = D_CMD_ON;
        return;
    case D_CMD_ON:
        d->stage = D_MEM;
        d->idx = 0;
        d->sub = 0;
        return;
    case D_MEM: {
        const memprobe_t *p = &g_mem[d->idx];
        int wr, rd_apply;
        uint8_t be;
        unsigned off;
        uint32_t wdata, v, k;
        mem_step(p, d->sub, d->saved, &off, &wr, &be, &wdata, &rd_apply, &v, &k);
        if (!wr && d->sub == 0 && (p->kind == 1 || p->kind == 2))
            d->saved = data;
        if (p->kind == 5 && data != p->value) {
            dfail(d, "%s: reads %08x (pad order) after IntMaskClear: the IntEvent probe is not run", p->name, data);
            return;
        }
        if (!wr && rd_apply) {
            /* a soft check: OHCI registers in the link core may not answer before the link is
             * powered (no SCLK); a contradiction drops this probe instead of the whole map */
            pin_pcimap_t keep = d->map;
            if (pin_pcimap_value(&d->map, data, v, k) < 0 || pin_pcimap_propagate(&d->map) < 0) {
                d->map = keep;
                dlog(d, "memory: %s read %08x (pad order): does not fit, ignored\n", p->name, data);
            }
        }
        d->sub++;
        return;
    }
    case D_ECHO:
        if (d->sub == 1) {
            int p = d->echo_pad[0], q = d->echo_pad[1];
            if ((data & 3u) == 3u) {          /* IR ContextMatch: pad p is AD10 */
                d->map.cand[p] = 1u << 10;
                d->map.cand[q] = 1u << 9;
            } else if ((data & 3u) == 0) {
                d->map.cand[p] = 1u << 9;
                d->map.cand[q] = 1u << 10;
            } else {
                dlog(d, "AD9/AD10 echo test inconclusive (read %08x)\n", data);
            }
            if (pin_pcimap_propagate(&d->map) < 0) {
                dfail(d, "AD9/AD10 echo test contradicts the map");
                return;
            }
            dlog(d, "AD9/AD10: echo %08x: pad %d = AD%d\n", data, p, pin_pcimap_bit_of(&d->map, (unsigned)p));
        }
        if (++d->sub == 3) {
            d->stage = d->opt.lps ? D_LPS : D_CMD_OFF;
            d->sub = d->idx = 0;
        }
        return;
    case D_LPS:
        lps_reply(d, data);
        return;
    case D_CMD_OFF:
        d->stage = D_VERIFY;
        d->sub = 0;
        return;
    case D_VERIFY: {
        static const unsigned vr[3] = { 0x00, 0x08, 0x34 };
        uint32_t v, k, t = pin_pcimap_from_pad(&d->map, data, NULL);
        pin_pcidisc_cfg_model(vr[d->sub], &v, &k);
        if ((t & k) != v) {
            dfail(d, "verify: register %02x reads %08x in true order, expected %08x (bits %08x)", vr[d->sub], t, v, k);
            return;
        }
        dlog(d, "verify: register %02x = %08x\n", vr[d->sub], t);
        d->sub++;
        return;
    }
    default:
        return;
    }
}

uint32_t pin_pcidisc_cfg_base(const pin_pcidisc_t *d)
{
    return IDS(d);
}

int pin_pcidisc_solved(const pin_pcidisc_t *d)
{
    pin_pcimap_t m = d->map;
    int n = pin_pcimap_propagate(&m);
    return n < 0 ? 0 : n;
}

size_t pin_pcidisc_qsf(const pin_pcidisc_t *d, char *out, size_t cap)
{
    size_t n = 0;
    if (cap)
        out[0] = 0;
    for (unsigned b = 0; b < 32; b++) {
        int k = pin_pcimap_pad_of(&d->map, b);
        int w;
        if (k >= 0) {
            w = snprintf(out + n, cap > n ? cap - n : 0, "set_location_assignment PIN_%-3u -to pci_ad[%u]\n",
                         pin_pci_ad_pin[k], b);
        } else {
            w = snprintf(out + n, cap > n ? cap - n : 0, "# pci_ad[%u]: not solved; pads", b);
            n += w > 0 ? (size_t)w : 0;
            for (unsigned j = 0; j < PIN_PCI_NAD; j++)
                if (d->map.cand[j] >> b & 1) {
                    w = snprintf(out + n, cap > n ? cap - n : 0, " %u", pin_pci_ad_pin[j]);
                    n += w > 0 ? (size_t)w : 0;
                }
            w = snprintf(out + n, cap > n ? cap - n : 0, "\n");
            if (d->guess_ok && (d->guessed >> b & 1)) {
                n += w > 0 ? (size_t)w : 0;
                w = snprintf(out + n, cap > n ? cap - n : 0,
                             "# GUESS (pad order, unverified):\nset_location_assignment PIN_%-3u -to pci_ad[%u]\n",
                             pin_pci_ad_pin[pin_pcimap_pad_of(&d->guess, b)], b);
            }
        }
        n += w > 0 ? (size_t)w : 0;
        if (n >= cap)
            break;
    }
    return n;
}
