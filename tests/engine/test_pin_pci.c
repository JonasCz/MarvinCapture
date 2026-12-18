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

/* pin_pci: entry / reply / status / trace sample coding, the pciprobe lint rule, the AD map, and
 * the AD bit-order discovery against an emulated FW322 (configuration space as in its data sheets,
 * with random values in every field the model leaves unknown, random pad permutations with the six
 * anchors kept, random IDSEL line, function decoding on or off, 2 or 4 KB BAR): the discovery must
 * never assign a pad wrongly, and with the memory stage it must solve all 32. */

#include "pin_pci.h"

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
#define CHECKEQ(a, b, msg)                                                                   \
    do {                                                                                     \
        unsigned long long _a = (unsigned long long)(a), _b = (unsigned long long)(b);       \
        if (_a != _b) {                                                                      \
            printf("FAIL %s:%d: %s: %llx != %llx\n", __FILE__, __LINE__, msg, _a, _b);       \
            g_failures++;                                                                    \
        }                                                                                    \
    } while (0)

static uint32_t g_rng = 2026;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

/* ------------------------------------------------------------------ emulated FW322 */

typedef struct {
    int bit_of_pad[32], pad_of_bit[32];
    int idsel_bit, fn_decode, size_bits;
    uint32_t cfg[64];          /* static contents */
    uint16_t command;
    uint32_t bar0;
    uint8_t intline;
    uint32_t atr, busopt, fair, irmatch, romhdr, romhdr0, intevent, intmask;
    /* link core: needs SCLK, i.e. HCControl LPS (bit 19); without it these read ffffffff */
    uint32_t hcc, phyctl;
    uint8_t phy[8], phy4_0;
    int phy_page, bad_hc, bad_phy;
    int irq_risk, int_status, stuck_mask;
    int par_check, par;        /* address parity: target abort on a mismatch; PAR keeps the last level */
    unsigned n_ta;
    uint32_t intevent0;
    uint32_t salt;
    int bad_class;             /* the chip differs from the model */
    int two_idsel;             /* a second pad answers the scan */
    int writes;                /* memory writes seen */
} chip_t;

static uint32_t to_true(const chip_t *c, uint32_t pad)
{
    uint32_t t = 0;
    for (int k = 0; k < 32; k++)
        if (pad >> k & 1)
            t |= 1u << c->bit_of_pad[k];
    return t;
}

static uint32_t to_pad(const chip_t *c, uint32_t t)
{
    uint32_t p = 0;
    for (int b = 0; b < 32; b++)
        if (t >> b & 1)
            p |= 1u << c->pad_of_bit[b];
    return p;
}

static void chip_init(chip_t *c, int fn_decode, int size_bits)
{
    memset(c, 0, sizeof(*c));
    for (int i = 0; i < 32; i++)
        c->bit_of_pad[i] = i;
    /* shuffle the non-anchor pads */
    int free_[32], nf = 0;
    for (int i = 0; i < 32; i++)
        if (!pin_pci_is_anchor((unsigned)i))
            free_[nf++] = i;
    for (int i = nf - 1; i > 0; i--) {
        int j = (int)(rnd() % (unsigned)(i + 1));
        int t = c->bit_of_pad[free_[i]];
        c->bit_of_pad[free_[i]] = c->bit_of_pad[free_[j]];
        c->bit_of_pad[free_[j]] = t;
    }
    for (int k = 0; k < 32; k++)
        c->pad_of_bit[c->bit_of_pad[k]] = k;
    c->idsel_bit = (rnd() & 1) ? -1 : 11 + (int)(rnd() % 21);   /* -1: IDSEL strapped (as measured) */
    while (c->idsel_bit == 15 || (c->idsel_bit >= 22 && c->idsel_bit <= 24))   /* not on a parity filler */
        c->idsel_bit = 11 + (int)(rnd() % 21);
    c->par_check = 1;
    c->par = (int)(rnd() & 1);
    c->fn_decode = fn_decode;
    c->size_bits = size_bits;
    c->salt = rnd();
    for (unsigned r = 0; r < 64; r++) {
        uint32_t v, k;
        pin_pcidisc_cfg_model(r * 4, &v, &k);
        c->cfg[r] = v | (rnd() & ~k);
    }
    c->cfg[0x08 / 4] = 0x0c001070 | (rnd() & 0xf);
    c->cfg[0x04 / 4] = 0x02900000 | (rnd() & 0x80000000u);   /* maybe a detected parity error */
    c->busopt = 0x0000a002;
    c->romhdr = c->romhdr0 = rnd();
    static const uint8_t phy[8] = { 0x00, 0x3f, 0xe2, 0x40, 0x80, 0x10, 0x00, 0x00 };
    memcpy(c->phy, phy, 8);
    c->phy[0] = (uint8_t)(rnd() & 0xff);
    c->phy[4] |= (uint8_t)(rnd() & 1);   /* PC2 pin */
    c->phy4_0 = c->phy[4];
    c->hcc = 0;
    c->intmask = rnd();       /* undefined after reset (data sheet) */
    c->int_status = (int)(rnd() & 1);   /* Status bit 3: INTA# pending, live */
    c->intevent = c->intevent0 = rnd() & 0x4ffb033fu;
}

static int chip_cycle_raw(chip_t *c, uint8_t cmd, uint8_t be, uint32_t addr_pad, uint32_t data_pad, uint32_t *out)
{
    uint32_t a = to_true(c, addr_pad), d = to_true(c, data_pad);
    uint32_t bem = 0;
    for (int i = 0; i < 4; i++)
        if (be >> i & 1)
            bem |= 0xffu << (8 * i);
    *out = 0xffffffffu;
    if (cmd == PIN_PCI_CMD_CFG_RD || cmd == PIN_PCI_CMD_CFG_WR) {
        int hit = (c->idsel_bit < 0 || (a >> c->idsel_bit & 1)) && (a & 3) == 0;
        if (c->two_idsel && c->idsel_bit >= 0 && (a >> (c->idsel_bit == 31 ? 30 : 31) & 1) && (a & 3) == 0)
            hit = 1;
        if (!hit)
            return PIN_PCI_ST_MABORT;
        if (c->fn_decode && (a >> 8 & 7))
            return PIN_PCI_ST_MABORT;
        unsigned r = (a & 0xfc) / 4;
        if (cmd == PIN_PCI_CMD_CFG_WR) {
            if (r == 1)
                c->command = (uint16_t)((c->command & ~bem) | (d & bem & 0x0146));
            if (r == 4)
                c->bar0 = ((c->bar0 & ~bem) | (d & bem)) & ~((1u << c->size_bits) - 1u);
            if (r == 15 && (be & 1))
                c->intline = (uint8_t)d;
            return PIN_PCI_ST_OK;
        }
        uint32_t v = c->cfg[r];
        if (r == 0 && c->bad_class)
            v ^= 0x00010000;
        if (r == 1)
            v = (v & 0xfff70000u) | c->command | (uint32_t)c->int_status << 19;
        if (r == 4)
            v = c->bar0;
        if (r == 15)
            v = (v & 0xffffff00u) | c->intline;
        *out = to_pad(c, v);
        return PIN_PCI_ST_OK;
    }
    if (cmd == PIN_PCI_CMD_MEM_RD || cmd == PIN_PCI_CMD_MEM_WR) {
        if (!(c->command & 2) || (a & ~((1u << c->size_bits) - 1u)) != c->bar0)
            return PIN_PCI_ST_MABORT;
        uint32_t off = a & ((1u << c->size_bits) - 1u) & ~3u;
        uint32_t *rw = NULL, mask = 0;
        int sclk = (c->hcc >> 19) & 1;
        if (!sclk && (off == 0x018 || off == 0x020 || (off >= 0x0e0 && off <= 0x0f0))) {
            if (cmd == PIN_PCI_CMD_MEM_RD)
                *out = 0xffffffffu;
            return PIN_PCI_ST_OK;   /* no SCLK: the link core does not answer (as on the 500) */
        }
        if (off == 0x050 || off == 0x054) {
            if (cmd == PIN_PCI_CMD_MEM_WR) {
                uint32_t v = d & bem;
                if (off == 0x050) {
                    if (v & (3u << 16))
                        c->bad_hc++;      /* softReset or linkEnable: never */
                    c->hcc |= v & 0xc0cc0000u;
                } else {
                    c->hcc &= ~v;
                }
            } else {
                *out = to_pad(c, c->hcc);
            }
            return PIN_PCI_ST_OK;
        }
        if (off == 0x0ec) {
            if (cmd == PIN_PCI_CMD_MEM_WR) {
                unsigned r = (d >> 8) & 15;
                if (d >> 14 & 1) {        /* wrReg */
                    if (r == 4)
                        c->phy[4] = (uint8_t)d;
                    else if (r == 7)
                        c->phy_page = (d >> 5) & 7;
                    else
                        c->bad_phy++;
                    c->phyctl = (c->phyctl & 0xffff0000u) | (d & 0x0fffu);
                } else if (d >> 15 & 1) { /* rdReg */
                    static const uint8_t p1[8] = { 0x01, 0x00, 0x00, 0x60, 0x1d, 0x03, 0x22, 0x74 };
                    uint8_t v = r < 7 ? c->phy[r] : r == 7 ? (uint8_t)(c->phy_page << 5)
                              : c->phy_page == 1 ? p1[r - 8] : 0xf0;
                    c->phyctl = 1u << 31 | r << 24 | (uint32_t)v << 16 | (d & 0x0fffu);
                }
            } else {
                *out = to_pad(c, c->phyctl);
            }
            return PIN_PCI_ST_OK;
        }
        switch (off) {
        case 0x008: rw = &c->atr; mask = 0xfff; break;
        case 0x020: rw = &c->busopt; mask = 0xf8fff000u; break;   /* reserved 31:27, 23:16 writable too */
        case 0x0dc: rw = &c->fair; mask = 0xff; break;
        case 0x018: rw = &c->romhdr; mask = 0xffffffffu; break;
        case 0x080: case 0x084: case 0x088: case 0x08c: break;
        case 0x410: rw = &c->irmatch; mask = 0xf7fff7dfu; break;
        default: break;
        }
        if (cmd == PIN_PCI_CMD_MEM_WR) {
            c->writes++;
            if (off == 0x080) c->intevent |= d & bem & 0x4ffb033fu;   /* as read on the 500 */
            if (off == 0x084) c->intevent &= ~(d & bem);
            if (off == 0x088) c->intmask |= d & bem;
            if (off == 0x08c && !c->stuck_mask) c->intmask &= ~(d & bem);
            if (off == 0x080 && c->intmask >> 31) c->irq_risk = 1;   /* events set while interrupts were possible */
            if (rw)
                *rw = (*rw & ~(mask & bem)) | (d & mask & bem);
            return PIN_PCI_ST_OK;
        }
        uint32_t v;
        if (rw)
            v = *rw;
        else if (off == 0x000)
            v = 0x00010000 | (rnd() & 1u) << 24;
        else if (off == 0x004)
            v = 0x00ab0000;
        else if (off == 0x01c)
            v = 0x31333934;
        else if (off == 0x080 || off == 0x084)
            v = c->intevent & (off == 0x084 ? c->intmask : 0xffffffffu);
        else if (off == 0x088 || off == 0x08c)
            v = c->intmask;
        else if (off == 0x210)
            v = 0;                    /* IT context 1 ContextControl: event code 0 */
        else
            v = (off * 2654435761u) ^ c->salt;   /* whatever else is there: arbitrary, but stable */
        *out = to_pad(c, v);
        return PIN_PCI_ST_OK;
    }
    return PIN_PCI_ST_BADOP;
}

static int chip_cycle(chip_t *c, uint8_t cmd, uint8_t be, uint32_t addr_pad, uint32_t data_pad, uint32_t *out)
{
    chip_t keep = *c;
    int st = chip_cycle_raw(c, cmd, be, addr_pad, data_pad, out);
    if (!c->par_check || st == PIN_PCI_ST_MABORT)
        return st;
    int need = pin_pci_parity32(addr_pad) ^ pin_pci_parity32(cmd & 0xfu);
    if (need != keep.par) {
        unsigned n = keep.n_ta + 1;
        *c = keep;
        c->n_ta = n;
        *out = 0xffffffffu;
        return PIN_PCI_ST_TABORT;
    }
    if (st == PIN_PCI_ST_OK && !(cmd & 1))
        c->par = pin_pci_parity32(*out) ^ pin_pci_parity32((uint32_t)(~be & 0xfu));
    return st;
}

static int cyc_cb(void *user, uint8_t cmd, uint8_t be, uint8_t flags, uint32_t addr, uint32_t data, pin_pci_reply_t *r)
{
    (void)flags;
    memset(r, 0, sizeof(*r));
    r->status = (uint8_t)chip_cycle((chip_t *)user, cmd, be, addr, data, &r->data);
    return 0;
}

/* runs the discovery; returns pin_pcidisc_next's final value, *cycles = number of cycles */
static unsigned g_last_flips;
static int g_par_off;   /* run the discovery as with pciprobe revision 2 (PAR driven: no parity handling) */
static int run_disc(chip_t *c, pin_pcidisc_t *d, int mem, int *cycles)
{
    pin_pcidisc_opts_t o = { .mem = mem >= 1, .lps = mem >= 2 };   /* mem: 0 config, 1 + memory, 2 + LPS */
    pin_pcidisc_init(d, &o);
    pin_pci_req_t r;
    pin_pci_par_t par;
    memset(&par, 0, sizeof(par));
    par.off = g_par_off;
    int rc, n = 0;
    while ((rc = pin_pcidisc_next(d, &r)) == 1) {
        pin_pci_reply_t rep;
        par.cfg_base = pin_pcidisc_cfg_base(d);
        pin_pci_par_cycle(&par, cyc_cb, c, r.cmd, r.be, r.flags, r.addr, r.data, r.filler, &rep, NULL);
        pin_pcidisc_reply(d, rep.status, rep.data);
        if (++n > 10000)
            return -2;
    }
    *cycles = (int)par.cycles;
    g_last_flips = par.flips + par.retries + par.setters;
    return rc;
}

static int wrong_pads(const chip_t *c, const pin_pcidisc_t *d)
{
    int bad = 0;
    for (unsigned k = 0; k < 32; k++) {
        if (!(d->map.cand[k] >> c->bit_of_pad[k] & 1))
            bad++;   /* the true bit is no longer a candidate */
    }
    return bad;
}

static void test_discovery(void)
{
    int minc = 99, sumc = 0, runs = 0, maxcyc = 0, wrong = 0, notall = 0, fails = 0, mem_min = 99, maxc = 0;
    int mem_max = 0, lps_min = 99;
    for (int it = 0; it < 600; it++) {
        chip_t c;
        int mem = it % 3, fn = (it / 3) & 1, size = (it % 7 == 0) ? 11 : 12;
        chip_init(&c, fn, size);
        pin_pcidisc_t d;
        int cyc = 0;
        int rc = run_disc(&c, &d, mem, &cyc);
        if (rc != 0) {
            if (fails++ < 3)
                printf("FAIL discovery run %d (mem %d, fn %d): %s\n", it, mem, fn, d.msg);
            g_failures++;
            continue;
        }
        int w = wrong_pads(&c, &d), n = pin_pcidisc_solved(&d);
        wrong += w;
        uint32_t open_bits = 0;
        for (unsigned b = 0; b < 32; b++)
            if (pin_pcimap_pad_of(&d.map, b) < 0)
                open_bits |= 1u << b;
        if (mem == 2 && open_bits) {   /* the LPS stage must solve every pad */
            if (notall++ < 3) {
                char q[4096];
                pin_pcidisc_qsf(&d, q, sizeof(q));
                printf("FAIL run %d: LPS stage solved %d of 32 (open %08x)\n%s%s", it, n, open_bits, d.log, q);
            }
            g_failures++;
        }
        if (mem == 2) {
            lps_min = n < lps_min ? n : lps_min;
            CHECKEQ(c.hcc >> 19 & 1, 0, "LPS cleared at the end");
            CHECKEQ(c.hcc & (3u << 16), 0, "softReset / linkEnable never set");
            CHECKEQ(c.bad_hc, 0, "no HCControlSet with softReset / linkEnable");
            CHECKEQ(c.bad_phy, 0, "PHY writes only to registers 4 and 7");
            CHECKEQ(c.phy[4], c.phy4_0, "PHY register 4 restored");
            CHECKEQ(c.phy_page, 0, "PHY page select restored");
        }
        if (mem && c.writes && (c.atr != 0 || c.fair != 0 || c.busopt != 0x0000a002 || c.irmatch != 0 ||
                                c.romhdr != c.romhdr0))
            CHECK(0, "a probed OHCI register was not restored");
        if (d.int_status >= 0 && pin_pcimap_pad_of(&d.map, 19) >= 0)
            CHECKEQ(d.int_status, c.int_status, "INT_STATUS as read");
        if (mem) {
            CHECKEQ(c.command, 0, "Command restored to 0");
            CHECKEQ(c.intmask, 0, "IntMask cleared");
            CHECKEQ(c.intevent & 0x4ffb033fu, 0, "IntEvent cleared after the probe");
            CHECK(!c.irq_risk, "IntEvent set while masterIntEnable was on");
        }
        CHECKEQ(c.intline, 0, "interrupt line restored");
        if (!mem) {
            minc = n < minc ? n : minc;
            maxc = n > maxc ? n : maxc;
            sumc += n;
            runs++;
        } else if (mem == 1) {
            mem_min = n < mem_min ? n : mem_min;
            mem_max = n > mem_max ? n : mem_max;
        }
        maxcyc = cyc > maxcyc ? cyc : maxcyc;
    }
    CHECKEQ(wrong, 0, "pads assigned wrongly");
    printf("discovery: 600 runs; config stage alone solves %d..%d pads (mean %.1f); + memory stage %d..%d "
           "(link core without SCLK); + LPS stage %d..32; at most %d cycles\n", minc, maxc,
           runs ? (double)sumc / runs : 0.0, mem_min, mem_max, lps_min, maxcyc);

    /* the 500's case: identity order, PAR driven, IDSEL strapped: the memory stage leaves groups open
     * (on the board: AD13/17/21/29 and AD14/18/19/31), the LPS stage solves them */
    {
        chip_t c;
        pin_pcidisc_t d;
        int cyc;
        g_par_off = 1;
        chip_init(&c, 1, 12);
        for (int k = 0; k < 32; k++)
            c.bit_of_pad[k] = c.pad_of_bit[k] = k;
        c.idsel_bit = -1;
        c.par_check = 0;
        CHECKEQ(run_disc(&c, &d, 1, &cyc), 0, "500 case, memory stage");
        int n_mem = pin_pcidisc_solved(&d);
        chip_init(&c, 1, 12);
        for (int k = 0; k < 32; k++)
            c.bit_of_pad[k] = c.pad_of_bit[k] = k;
        c.idsel_bit = -1;
        c.par_check = 0;
        CHECKEQ(run_disc(&c, &d, 2, &cyc), 0, "500 case, LPS stage");
        CHECKEQ(pin_pcidisc_solved(&d), 32, "500 case: LPS solves all 32");
        CHECKEQ(wrong_pads(&c, &d), 0, "500 case: no wrong pad");
        printf("500 case (identity): memory stage %d of 32, LPS stage %d of 32 in %d cycles\n", n_mem,
               pin_pcidisc_solved(&d), cyc);
        if (getenv("PCI_LOG"))
            printf("%s", d.log);
        g_par_off = 0;
    }

    /* revision 2 (PAR driven, so no parity errors): the same results with no filler, retry or setter */
    {
        int bad = 0, extra = 0;
        g_par_off = 1;
        for (int it = 0; it < 40; it++) {
            chip_t c;
            pin_pcidisc_t d;
            int cyc;
            chip_init(&c, it & 1, 12);
            c.par_check = 0;
            if (run_disc(&c, &d, (it >> 1) & 1, &cyc) != 0 || wrong_pads(&c, &d))
                bad++;
            extra += (int)g_last_flips;
        }
        g_par_off = 0;
        CHECKEQ(bad, 0, "revision 2 discovery");
        CHECKEQ(extra, 0, "revision 2: no filler flips, retries or setter reads");
    }

    /* the truth is pciprobe's pad order (the bundle-order guess): the guess fills the open bits */
    {
        chip_t c;
        pin_pcidisc_t d;
        int cyc;
        chip_init(&c, 1, 12);
        for (int k = 0; k < 32; k++)
            c.bit_of_pad[k] = c.pad_of_bit[k] = k;
        CHECKEQ(run_disc(&c, &d, 1, &cyc), 0, "identity run");
        CHECK(d.guess_ok, "the guess fits the identity");
        int good = 1;
        for (unsigned k = 0; k < 32; k++)
            good &= pin_pcimap_bit_of(d.guess_ok ? &d.guess : &d.map, k) == (int)k;
        CHECK(good, "guess map = identity");
        CHECKEQ(d.int_status, c.int_status, "INT_STATUS (Status bit 3) reported, AD19 from the guess");
        char q[4096];
        pin_pcidisc_qsf(&d, q, sizeof(q));
        CHECK(strstr(q, "GUESS") != NULL || d.guessed == 0, "qsf marks guessed bits");
        CHECK(strstr(q, "-to pci_ad[31]") != NULL, "qsf has every bit");
    }

    /* a chip that is not what the model says: refused, not guessed */
    chip_t c;
    pin_pcidisc_t d;
    int cyc;
    chip_init(&c, 1, 12);
    c.bad_class = 1;
    CHECKEQ(run_disc(&c, &d, 0, &cyc), -1, "IDs that differ from 5811/11c1 are refused");
    chip_init(&c, 1, 12);
    c.stuck_mask = 1;
    c.intmask |= 0x80000001u;
    CHECKEQ(run_disc(&c, &d, 1, &cyc), -1, "IntMask that does not clear stops the memory stage");
    CHECK(strstr(d.msg, "IntMask") != NULL, "message names IntMask");
    CHECK(!(c.intevent & 0x6fff833fu & ~c.intevent0), "no IntEvent bit set after a failed IntMaskClear");
    chip_init(&c, 1, 12);
    c.idsel_bit = 20;
    c.two_idsel = 1;
    CHECKEQ(run_disc(&c, &d, 0, &cyc), -1, "two pads answering the scan are refused");
    CHECK(strstr(d.msg, "both answer") != NULL, "message names the two pads");
}

static void test_map(void)
{
    pin_pcimap_t m;
    pin_pcimap_init(&m);
    CHECKEQ(pin_pcimap_propagate(&m), 6, "six anchors solved at the start");
    CHECKEQ(pin_pcimap_bit_of(&m, 15), 15, "anchor AD15");
    CHECKEQ(pin_pcimap_pad_of(&m, 24), 24, "anchor AD24");
    int ok;
    CHECKEQ(pin_pcimap_to_pad(&m, 0x3, &ok), 0x3, "AD0/AD1 to pads");
    CHECK(ok, "anchors known");
    pin_pcimap_to_pad(&m, 0x4, &ok);
    CHECK(!ok, "AD2 not known yet");
    /* a value observation: pad 2 read 1 where only bit 5 is 1 among bits 2..14 */
    pin_pcimap_value(&m, 1u << 2, 1u << 5, 0x7ffc);
    CHECKEQ(m.cand[2] & 0x7ffc, 1u << 5, "value narrows pad 2 to AD5 within the known bits");
    pin_pcimap_identity(&m);
    CHECKEQ(pin_pcimap_from_pad(&m, 0x12345678, NULL), 0x12345678, "identity");
    /* contradiction */
    pin_pcimap_init(&m);
    CHECKEQ(pin_pcimap_value(&m, 0, 1, 1), -1, "pad 0 (AD0) reads 0 where AD0 is 1");
    /* the pad table: 32 distinct pins, anchors at their measured pins */
    int seen[145] = { 0 };
    for (int k = 0; k < 32; k++)
        seen[pin_pci_ad_pin[k]]++;
    for (int p = 0; p < 145; p++)
        CHECK(seen[p] <= 1, "pad table: a pin twice");
    CHECKEQ(pin_pci_ad_pin[0], 67, "AD0 pin");
    CHECKEQ(pin_pci_ad_pin[1], 68, "AD1 pin");
    CHECKEQ(pin_pci_ad_pin[15], 85, "AD15 pin");
    CHECKEQ(pin_pci_ad_pin[22], 109, "AD22 pin");
    CHECKEQ(pin_pci_ad_pin[23], 110, "AD23 pin");
    CHECKEQ(pin_pci_ad_pin[24], 112, "AD24 pin");
}

static void test_coding(void)
{
    pin_pci_entry_t e = { .op = 1, .cmd = 0xA, .be = 0xf, .tag = 7, .flags = 0x40,
                          .addr = 0x00020000, .data = 0xdeadbeef };
    uint8_t b[12];
    pin_pci_entry_encode(&e, b);
    static const uint8_t want[12] = { 1, 0xfa, 7, 0x40, 0, 0, 2, 0, 0xef, 0xbe, 0xad, 0xde };
    CHECK(!memcmp(b, want, 12), "entry bytes");
    static const uint8_t rep[8] = { 7, 1, 3, 0x0a, 0xff, 0xff, 0xff, 0xff };
    pin_pci_reply_t r;
    pin_pci_reply_decode(rep, &r);
    CHECK(r.tag == 7 && r.status == 1 && r.retries == 3 && r.lat == 0x0a && r.data == 0xffffffffu, "reply");
    pin_pci_stat_t s;
    pin_pci_stat_decode(0x03020156, &s);   /* reads 3, writes 2, retries 1, b7 0, arb 2, fault 1, code 6 */
    CHECK(s.fault_code == 6 && s.fault && s.arb_state == 2 && !s.target_busy && s.n_retries == 1 &&
          s.n_writes == 2 && s.n_reads == 3, "status word");
    /* a trace sample: AD 0x89abcdef, C/BE# 0xa, FRAME# 0, IRDY# 1, ..., frame_oe 1, m_state 3, ts 0x1234 */
    uint64_t hi = 0xa | 0ull << (36 - 32) | 1ull << (37 - 32) | 1ull << (46 - 32) | 1ull << (50 - 32) |
                  3ull << (54 - 32) | 0x1234ull << (58 - 32);
    uint8_t smp[9] = { 0xef, 0xcd, 0xab, 0x89 };
    for (int i = 0; i < 5; i++)
        smp[4 + i] = (uint8_t)(hi >> (8 * i));
    pin_pci_sample_t t;
    pin_pci_sample_decode(smp, 1, &t);
    CHECK(t.ad == 0x89abcdef && t.cbe == 0xa && t.frame == 0 && t.irdy == 1 && t.frame_oe == 1 &&
          t.enabled == 1 && t.m_state == 3 && t.ts == 0x1234 && t.ad_oe == 0 && t.pa3 == 0, "trace sample");
    /* revision 2: PAR level 58, PAR driven 59, time stamp 71:60 */
    hi = 0xa | 1ull << (37 - 32) | 1ull << (46 - 32) | 1ull << (50 - 32) | 3ull << (54 - 32) | 1ull << (58 - 32) |
         0ull << (59 - 32) | 0xabcull << (60 - 32);
    for (int i = 0; i < 5; i++)
        smp[4 + i] = (uint8_t)(hi >> (8 * i));
    pin_pci_sample_decode(smp, 2, &t);
    CHECK(t.par == 1 && t.par_oe == 0 && t.ts == 0xabc && t.ts_mask == 0xfff && t.m_state == 3, "trace sample rev 2");
}

static void test_lint(void)
{
    pin_fpkt_lint_t l;
    memset(&l, 0, sizeof(l));
    char why[200];
    CHECK(!pin_pci_lint_pciprobe_ok(&l, why, sizeof(why)), "no lists: refused");
    l.has_lists = 1;
    static const uint8_t allow[] = { 127, 128, 129, 130, 131, 132, 133, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77,
                                     78, 79, 82, 83, 84, 85, 91, 94, 99, 100, 103, 104, 105, 106, 107, 108, 109,
                                     110, 111, 112, 113, 114, 119, 120, 121, 122, 123, 125 };
    memcpy(l.allow, allow, sizeof(allow));
    l.nallow = sizeof(allow);
    l.od[0] = 143;
    l.nod = 1;
    static const uint8_t pu[] = { 96, 97, 98, 99, 100, 125, 129 };
    memcpy(l.pullup, pu, sizeof(pu));
    l.npullup = sizeof(pu);
    CHECK(pin_pci_lint_pciprobe_ok(&l, why, sizeof(why)), "pciprobe's own lists pass");
    l.allow[l.nallow++] = 98;   /* TRDY#: no target in pciprobe */
    CHECK(!pin_pci_lint_pciprobe_ok(&l, why, sizeof(why)), "TRDY# in the allow list is refused");
    CHECK(strstr(why, "98") != NULL, "names the pad");
    l.nallow--;
    l.allow[l.nallow++] = 124;  /* INTA# / FLAGD */
    CHECK(!pin_pci_lint_pciprobe_ok(&l, why, sizeof(why)), "124 refused");
    l.nallow--;
    l.allow[l.nallow++] = 1;    /* FD */
    CHECK(!pin_pci_lint_pciprobe_ok(&l, why, sizeof(why)), "FD refused");
    l.nallow--;
    l.pullup[l.npullup++] = 67;
    CHECK(!pin_pci_lint_pciprobe_ok(&l, why, sizeof(why)), "a pull-up on AD refused");
}

static void test_lint_dv(void)
{
    pin_fpkt_lint_t l;
    memset(&l, 0, sizeof(l));
    char why[200];
    CHECK(!pin_pci_lint_dv_ok(&l, why, sizeof(why)), "dv: no lists refused");
    l.has_lists = 1;
    /* fpga/dv/pads.sh DV_ALLOW / DV_OD / DV_PULLUP */
    static const uint8_t allow[] = { 1, 2, 3, 4, 5, 6, 7, 144, 127, 128, 130, 131, 132, 133,
        67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 82, 83, 84, 85, 91, 94, 96, 97, 98, 99, 100,
        103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114, 119, 120, 121, 122, 123, 125, 129 };
    memcpy(l.allow, allow, sizeof(allow));
    l.nallow = sizeof(allow);
    l.od[0] = 143;
    l.nod = 1;
    static const uint8_t pu[] = { 96, 97, 98, 99, 100, 125, 129 };
    memcpy(l.pullup, pu, sizeof(pu));
    l.npullup = sizeof(pu);
    CHECK(pin_pci_lint_dv_ok(&l, why, sizeof(why)), "dv's own lists pass");
    CHECK(!pin_pci_lint_pciprobe_ok(&l, why, sizeof(why)), "...and are more than pciprobe's");
    l.allow[l.nallow++] = 124;
    CHECK(!pin_pci_lint_dv_ok(&l, why, sizeof(why)) && strstr(why, "124"), "dv: 124 (INTA#) refused");
    l.nallow--;
    l.allow[l.nallow++] = 126;
    CHECK(!pin_pci_lint_dv_ok(&l, why, sizeof(why)), "dv: 126 refused");
    l.nallow--;
    l.pullup[l.npullup++] = 67;
    CHECK(!pin_pci_lint_dv_ok(&l, why, sizeof(why)), "dv: a pull-up on AD refused");
}

/* the 500's first PCI reads (2026-12-17, pciprobe crc 6cdaf023), replayed against the parity model:
 * identity pad order, IDSEL strapped, PAR undriven and keeping its level */
static void test_measured_parity(void)
{
    chip_t c;
    chip_init(&c, 1, 12);
    for (int k = 0; k < 32; k++)
        c.bit_of_pad[k] = c.pad_of_bit[k] = k;
    c.idsel_bit = -1;
    c.cfg[2] = 0x0c001061;
    c.cfg[1] = 0x02900000;
    c.int_status = 0;
    struct { uint32_t a; int st; uint32_t d; } e[] = {   /* session E, PAR 0 at the start */
        { 0x80000004, PIN_PCI_ST_OK, 0x02900000 }, { 0x80000000, PIN_PCI_ST_OK, 0x581111c1 },
        { 0x00000000, PIN_PCI_ST_OK, 0x581111c1 }, { 0x80000008, PIN_PCI_ST_OK, 0x0c001061 },
        { 0x80000010, PIN_PCI_ST_OK, 0x00000000 }, { 0x00000004, PIN_PCI_ST_TABORT, 0 },
    };
    c.par = 0;
    for (unsigned i = 0; i < sizeof(e) / sizeof(e[0]); i++) {
        uint32_t d = 0;
        int st = chip_cycle(&c, PIN_PCI_CMD_CFG_RD, 0xf, e[i].a, 0, &d);
        CHECKEQ(st, e[i].st, "session E status");
        if (st == PIN_PCI_ST_OK)
            CHECKEQ(d, e[i].d, "session E data");
    }
    /* sessions C/D: PAR 0 at the start: 4 TA, 4 TA, 0 ok */
    c.par = 0;
    uint32_t d;
    CHECKEQ(chip_cycle(&c, PIN_PCI_CMD_CFG_RD, 0xf, 4, 0, &d), PIN_PCI_ST_TABORT, "C: 4 TA");
    CHECKEQ(chip_cycle(&c, PIN_PCI_CMD_CFG_RD, 0xf, 4, 0, &d), PIN_PCI_ST_TABORT, "C: 4 TA again");
    CHECKEQ(chip_cycle(&c, PIN_PCI_CMD_CFG_RD, 0xf, 0, 0, &d), PIN_PCI_ST_OK, "C: 0 ok");
    /* the executor: every register read works, with at most one retry each, whatever PAR was */
    for (int start = 0; start < 2; start++) {
        pin_pci_par_t par;
        memset(&par, 0, sizeof(par));
        c.par = start;
        int bad = 0;
        for (unsigned reg = 0; reg < 0x40; reg += 4) {
            pin_pci_reply_t r;
            pin_pci_par_cycle(&par, cyc_cb, &c, PIN_PCI_CMD_CFG_RD, 0xf, PIN_PCI_FLAGS_CFG, reg, 0, 1, &r, NULL);
            bad += r.status != PIN_PCI_ST_OK;
        }
        CHECKEQ(bad, 0, "executor: all configuration reads ok");
        CHECK(par.retries <= 1, "executor: at most the first read retried");
        /* memory reads through the setter */
        pin_pci_reply_t r;
        pin_pci_par_cycle(&par, cyc_cb, &c, PIN_PCI_CMD_CFG_WR, 0xf, PIN_PCI_FLAGS_CFG, 0x10, 0x80000000u, 1, &r, NULL);
        pin_pci_par_cycle(&par, cyc_cb, &c, PIN_PCI_CMD_CFG_WR, 0x3, PIN_PCI_FLAGS_CFG, 0x04, 0x2, 1, &r, NULL);
        int mbad = 0;
        for (unsigned off = 0; off < 0x40; off += 4) {
            pin_pci_par_cycle(&par, cyc_cb, &c, PIN_PCI_CMD_MEM_RD, 0xf, 0, 0x80000000u | off, 0, 0, &r, NULL);
            mbad += r.status != PIN_PCI_ST_OK;
        }
        CHECKEQ(mbad, 0, "executor: memory reads ok through setter reads");
        /* with PAR driven by the image (revision 2) the executor runs every cycle as asked */
        {
            pin_pci_par_t po;
            memset(&po, 0, sizeof(po));
            po.off = 1;
            chip_t c2 = c;
            c2.par_check = 0;   /* a driven PAR is always right */
            uint32_t sent = 0;
            pin_pci_par_cycle(&po, cyc_cb, &c2, PIN_PCI_CMD_CFG_RD, 0xf, PIN_PCI_FLAGS_CFG, 4, 0, 1, &r, &sent);
            CHECK(r.status == PIN_PCI_ST_OK && sent == 4 && po.cycles == 1 && po.flips == 0 && po.setters == 0,
                  "executor off: no filler, no setter");
        }
        printf("parity executor (PAR %d at start): %u cycles, %u filler flips, %u retries, %u setter reads\n",
               start, par.cycles, par.flips, par.retries, par.setters);
    }
}

int main(void)
{
    test_measured_parity();
    test_coding();
    test_lint();
    test_lint_dv();
    test_map();
    test_discovery();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_pin_pci: all passed\n");
    return 0;
}
