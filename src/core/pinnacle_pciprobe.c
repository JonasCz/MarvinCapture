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

#include "pinnacle_pciprobe.h"

#include "pin_log.h"
#include "pinnacle_analog.h"   /* PINNACLE_ALT_SETTING_CAPTURE */

#include <stdio.h>
#include <string.h>
#include <time.h>

static void sleep_ms(unsigned ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

unsigned pinnacle_pciprobe_rev(pinnacle_fpkt_t *f)
{
    uint8_t r = 0;
    if (pinnacle_fpkt_read(f, PIN_PCI_R_TAG + 2, &r, 1) != PINNACLE_OK)
        return 0;
    return r;
}

int pinnacle_pciprobe_check(pinnacle_fpkt_t *f, char *why, size_t cap)
{
    uint8_t t[3] = { 0 }, ctrl = 0xff;
    if (why && cap)
        why[0] = 0;
    if (f->design != PIN_FPKT_DESIGN_TEST) {
        if (why)
            snprintf(why, cap, "the running image is design %x, not pciprobe (e)", f->design);
        return -1;
    }
    if (pinnacle_fpkt_read(f, PIN_PCI_R_TAG, t, 3) != PINNACLE_OK ||
        pinnacle_fpkt_read(f, PIN_FPKT_REG_CTRL, &ctrl, 1) != PINNACLE_OK) {
        if (why)
            snprintf(why, cap, "register read failed");
        return -1;
    }
    if (t[0] != PIN_PCI_PROBE_TAG0 || t[1] != PIN_PCI_PROBE_TAG1) {
        if (why)
            snprintf(why, cap, "design e, but registers 20/21 are %02x %02x, not 'PC': another test image", t[0], t[1]);
        return -1;
    }
    if (t[2] < 1 || t[2] > PIN_PCI_PROBE_REV) {
        if (why)
            snprintf(why, cap, "pciprobe HDL revision %u, this tool knows 1..%u", t[2], PIN_PCI_PROBE_REV);
        return -1;
    }
    if (ctrl & 1) {
        if (why)
            snprintf(why, cap, "register 04 = %02x: streams on", ctrl);
        return -1;
    }
    return 0;
}

pinnacle_status_t pinnacle_pciprobe_entry(pinnacle_pciprobe_t *p, pin_pci_entry_t *e, pin_pci_reply_t *r)
{
    uint8_t cnt[2], buf[13], rep[10];
    pinnacle_status_t st;
    if ((st = pinnacle_fpkt_read(p->f, PIN_PCI_R_GO, cnt, 2)) != PINNACLE_OK)
        return st;
    if (cnt[0] != cnt[1]) {
        pin_logf(PIN_LOG_ERROR, "pciprobe: an entry is still running (started %u, done %u)\n", cnt[0], cnt[1]);
        return PINNACLE_ERR_NOT_READY;
    }
    e->tag = ++p->tag;
    pin_pci_entry_encode(e, buf);
    buf[12] = 0x01;   /* register 30: go */
    if ((st = pinnacle_fpkt_write(p->f, PIN_PCI_R_ENTRY, buf, 13)) != PINNACLE_OK)
        return st;
    uint8_t want = (uint8_t)(cnt[1] + 1);
    for (int tries = 0; tries < 100; tries++) {
        /* 30 started, 31 done, 32 state, 33.. reply */
        if ((st = pinnacle_fpkt_read(p->f, PIN_PCI_R_GO, rep, 3)) != PINNACLE_OK)
            return st;
        if (rep[1] == want)
            break;
        sleep_ms(tries < 10 ? 1 : 10);
    }
    if (rep[1] != want) {
        pin_logf(PIN_LOG_ERROR, "pciprobe: no reply to entry %u (op %u)\n", e->tag, e->op);
        return PINNACLE_ERR_USB_TRANSFER;
    }
    if (rep[0] != want) {
        /* the I2C write was repeated after a lost acknowledge: the entry ran more than once */
        pin_logf(PIN_LOG_ERROR, "pciprobe: entry %u was started %u times\n", e->tag, (uint8_t)(rep[0] - cnt[0]));
        return PINNACLE_ERR_USB_TRANSFER;
    }
    uint8_t rb[8];
    if ((st = pinnacle_fpkt_read(p->f, PIN_PCI_R_REPLY, rb, 8)) != PINNACLE_OK)
        return st;
    pin_pci_reply_decode(rb, r);
    if (r->tag != e->tag) {
        pin_logf(PIN_LOG_ERROR, "pciprobe: reply tag %u, expected %u\n", r->tag, e->tag);
        return PINNACLE_ERR_USB_TRANSFER;
    }
    p->entries++;
    return PINNACLE_OK;
}

pinnacle_status_t pinnacle_pciprobe_cycle(pinnacle_pciprobe_t *p, uint8_t cmd, uint8_t be, uint8_t flags,
                                          uint32_t addr, uint32_t data, pin_pci_reply_t *r)
{
    pin_pci_entry_t e = { .op = PIN_PCI_OP_CYCLE, .cmd = cmd, .be = be, .flags = flags, .addr = addr, .data = data };
    return pinnacle_pciprobe_entry(p, &e, r);
}

pinnacle_status_t pinnacle_pciprobe_ctl(pinnacle_pciprobe_t *p, uint8_t ctl)
{
    pin_pci_entry_t e = { .op = PIN_PCI_OP_CTL, .data = ctl };
    pin_pci_reply_t r;
    return pinnacle_pciprobe_entry(p, &e, &r);
}

pinnacle_status_t pinnacle_pciprobe_read_state(pinnacle_pciprobe_t *p, pinnacle_pciprobe_state_t *s)
{
    uint8_t a[3], b[12], t = 0;
    pinnacle_status_t st;
    memset(s, 0, sizeof(*s));
    if ((st = pinnacle_fpkt_read(p->f, PIN_PCI_R_GO, a, 3)) != PINNACLE_OK ||
        (st = pinnacle_fpkt_read(p->f, PIN_PCI_R_OFF, b, 12)) != PINNACLE_OK ||   /* 3b..46 */
        (st = pinnacle_fpkt_read(p->f, PIN_PCI_R_TCTL, &t, 1)) != PINNACLE_OK)
        return st;
    uint8_t c[6];
    /* 42 first: it latches 43-47 */
    if ((st = pinnacle_fpkt_read(p->f, PIN_PCI_R_LINES, c, 6)) != PINNACLE_OK)
        return st;
    s->gocnt = a[0];
    s->donecnt = a[1];
    s->state = a[2];
    s->off_why = b[0];
    s->stat = (uint32_t)b[1] | (uint32_t)b[2] << 8 | (uint32_t)b[3] << 16 | (uint32_t)b[4] << 24;
    s->ctl = b[5];
    s->live = b[6];
    s->lines = c[0];
    s->cbe = c[1];
    s->ad = (uint32_t)c[2] | (uint32_t)c[3] << 8 | (uint32_t)c[4] << 16 | (uint32_t)c[5] << 24;
    s->tctl = t;
    return PINNACLE_OK;
}

pinnacle_status_t pinnacle_pciprobe_off(pinnacle_fpkt_t *f)
{
    pinnacle_status_t st = pinnacle_fpkt_write_reg(f, PIN_PCI_R_OFF, 0);
    pinnacle_pciprobe_t p = { .f = f, .tag = 0x80 };
    pinnacle_status_t st2 = pinnacle_pciprobe_ctl(&p, 0);
    return st != PINNACLE_OK ? st : st2;
}

pinnacle_status_t pinnacle_pciprobe_begin(pinnacle_pciprobe_t *p, pinnacle_fpkt_t *f, unsigned trhfa_ms,
                                          char *why, size_t cap)
{
    memset(p, 0, sizeof(*p));
    p->f = f;
    if (why && cap)
        why[0] = 0;
    if (pinnacle_pciprobe_check(f, why, cap))
        return PINNACLE_ERR_NOT_READY;
    p->rev = pinnacle_pciprobe_rev(f);
    /* the layer off and the fault cleared before anything changes */
    pinnacle_status_t st = pinnacle_pciprobe_ctl(p, PIN_PCI_CTL_CLEAR_FAULT);
    pinnacle_pciprobe_state_t s;
    if (st == PINNACLE_OK)
        st = pinnacle_pciprobe_read_state(p, &s);
    if (st != PINNACLE_OK) {
        if (why)
            snprintf(why, cap, "register access failed");
        return st;
    }
    pin_pci_stat_t ps;
    pin_pci_stat_decode(s.stat, &ps);
    if (s.ctl != 0 || ps.fault || (s.live & 0x04)) {
        if (why)
            snprintf(why, cap, "the layer is not off after control = 0 (control %02x, status %08x, live %02x)",
                     s.ctl, s.stat, s.live);
        return PINNACLE_ERR_NOT_READY;
    }
    pin_logf(PIN_LOG_INFO, "pciprobe: alt setting 1 (PRST# released), then %u ms (Trhfa)\n",
             trhfa_ms ? trhfa_ms : PINNACLE_PCIPROBE_TRHFA_MS);
    /* alt 3 first, then alt 1: PRST# is low in alt 3, so the FW3226 always gets a fresh reset pulse
     * (also when an earlier run left the interface in alt 1) */
    if (libusb_set_interface_alt_setting(f->dev->handle, PINNACLE_INTERFACE_NUM, PINNACLE_ALT_SETTING_CAPTURE) != 0) {
        if (why)
            snprintf(why, cap, "cannot select alt setting 3");
        return PINNACLE_ERR_USB_TRANSFER;
    }
    sleep_ms(10);
    if (libusb_set_interface_alt_setting(f->dev->handle, PINNACLE_INTERFACE_NUM, PINNACLE_ALT_SETTING_OPERATIONAL) != 0) {
        if (why)
            snprintf(why, cap, "cannot select alt setting 1");
        return PINNACLE_ERR_USB_TRANSFER;
    }
    p->in_alt1 = 1;
    sleep_ms(trhfa_ms ? trhfa_ms : PINNACLE_PCIPROBE_TRHFA_MS);
    if ((st = pinnacle_pciprobe_read_state(p, &s)) != PINNACLE_OK) {
        if (why)
            snprintf(why, cap, "register access failed in alt 1");
        pinnacle_pciprobe_end(p);
        return st;
    }
    if (s.live & 0x01) {
        if (why)
            snprintf(why, cap, "FX2 PA3 is high in alt 1 (live %02x): the layer could not be enabled", s.live);
        pinnacle_pciprobe_end(p);
        return PINNACLE_ERR_NOT_READY;
    }
    if ((s.lines & 0x3f) != 0x3f) {
        if (why)
            snprintf(why, cap, "the bus is not idle (lines %02x: b0 FRAME# b1 IRDY# b2 TRDY# b3 DEVSEL# b4 STOP# "
                     "b5 GNT#, all must be 1): something is on the bus", s.lines);
        pinnacle_pciprobe_end(p);
        return PINNACLE_ERR_NOT_READY;
    }
    p->enabled = 1;
    if ((st = pinnacle_pciprobe_ctl(p, PIN_PCI_CTL_ENABLE)) != PINNACLE_OK ||
        (st = pinnacle_pciprobe_read_state(p, &s)) != PINNACLE_OK || s.ctl != PIN_PCI_CTL_ENABLE) {
        if (why)
            snprintf(why, cap, "the layer did not enable (control %02x, live %02x, off reasons %02x)", s.ctl, s.live,
                     s.off_why);
        pinnacle_pciprobe_end(p);
        return st != PINNACLE_OK ? st : PINNACLE_ERR_NOT_READY;
    }
    pin_logf(PIN_LOG_INFO, "pciprobe: layer enabled (GNT# never parked, no target)\n");
    return PINNACLE_OK;
}

pinnacle_status_t pinnacle_pciprobe_end(pinnacle_pciprobe_t *p)
{
    pinnacle_status_t first = PINNACLE_OK, st;
    if (!p->f)
        return PINNACLE_OK;
    if (p->enabled || p->in_alt1) {
        /* control 0 through the tunnel, and the image's "off" register in case the tunnel is stuck */
        if ((st = pinnacle_pciprobe_ctl(p, 0)) != PINNACLE_OK && first == PINNACLE_OK)
            first = st;
        if ((st = pinnacle_fpkt_write_reg(p->f, PIN_PCI_R_OFF, 0)) != PINNACLE_OK && first == PINNACLE_OK)
            first = st;
        p->enabled = 0;
    }
    if (p->in_alt1) {
        if (libusb_set_interface_alt_setting(p->f->dev->handle, PINNACLE_INTERFACE_NUM,
                                             PINNACLE_ALT_SETTING_CAPTURE) != 0) {
            pin_logf(PIN_LOG_ERROR, "pciprobe: cannot select alt setting 3 again\n");
            if (first == PINNACLE_OK)
                first = PINNACLE_ERR_USB_TRANSFER;
        } else {
            p->in_alt1 = 0;
            pin_logf(PIN_LOG_INFO, "pciprobe: layer off, alt setting 3 (PRST# asserted)\n");
        }
    }
    uint8_t ctl = 0xff;
    if (pinnacle_fpkt_read(p->f, PIN_PCI_R_CTL, &ctl, 1) != PINNACLE_OK || ctl != 0) {
        pin_logf(PIN_LOG_ERROR, "pciprobe: control register reads %02x after the session\n", ctl);
        if (first == PINNACLE_OK)
            first = PINNACLE_ERR_NOT_READY;
    }
    return first;
}

pinnacle_status_t pinnacle_pciprobe_trace_arm(pinnacle_pciprobe_t *p, uint8_t mask, unsigned post, int change)
{
    if (post < 1)
        post = 1;
    if (post > PIN_PCI_TRACE_DEPTH)
        post = PIN_PCI_TRACE_DEPTH;
    uint8_t pb[2] = { (uint8_t)post, (uint8_t)(post >> 8) };
    pinnacle_status_t st;
    if ((st = pinnacle_fpkt_write_reg(p->f, PIN_PCI_R_TMASK, mask & 0xf)) != PINNACLE_OK ||
        (st = pinnacle_fpkt_write(p->f, PIN_PCI_R_TPOST, pb, 2)) != PINNACLE_OK)
        return st;
    return pinnacle_fpkt_write_reg(p->f, PIN_PCI_R_TCTL, (uint8_t)(0x01 | (change ? 0x04 : 0)));
}

pinnacle_status_t pinnacle_pciprobe_trace_read(pinnacle_pciprobe_t *p, pin_pci_sample_t *s, unsigned max,
                                               unsigned *n, int *trig)
{
    uint8_t r[12];
    pinnacle_status_t st;
    *n = 0;
    *trig = -1;
    if ((st = pinnacle_fpkt_read(p->f, PIN_PCI_R_TCTL, r, 1)) != PINNACLE_OK)
        return st;
    /* armed or post-trigger: force (armed -> post-trigger -> done), keeping the mode bit */
    for (int k = 0; k < 2 && (r[0] & 0x03); k++) {
        if ((st = pinnacle_fpkt_write_reg(p->f, PIN_PCI_R_TCTL, (uint8_t)(0x02 | (r[0] & 0x08 ? 0x04 : 0)))) !=
            PINNACLE_OK)
            return st;
        if ((st = pinnacle_fpkt_read(p->f, PIN_PCI_R_TCTL, r, 1)) != PINNACLE_OK)
            return st;
    }
    if ((st = pinnacle_fpkt_read(p->f, PIN_PCI_R_TCTL, r, 12)) != PINNACLE_OK)   /* 48..53 */
        return st;
    unsigned end = ((unsigned)r[5] << 8 | r[4]) & 0x1ff, cnt = ((unsigned)r[7] << 8 | r[6]) & 0x3ff;
    unsigned tr = ((unsigned)r[11] << 8 | r[10]) & 0x1ff;
    int triggered = (r[0] & 0x04) != 0;
    if (cnt > PIN_PCI_TRACE_DEPTH)
        cnt = PIN_PCI_TRACE_DEPTH;
    if (cnt > max)
        cnt = max;
    unsigned first = (end + PIN_PCI_TRACE_DEPTH - cnt) % PIN_PCI_TRACE_DEPTH;
    for (unsigned i = 0; i < cnt; i += PIN_PCI_TWIN_SAMPLES) {
        unsigned base = (first + i) % PIN_PCI_TRACE_DEPTH;
        uint8_t bb[2] = { (uint8_t)base, (uint8_t)(base >> 8) }, w[PIN_PCI_TWIN_SAMPLES * PIN_PCI_SAMPLE_BYTES];
        if ((st = pinnacle_fpkt_write(p->f, PIN_PCI_R_TBASE, bb, 2)) != PINNACLE_OK ||
            (st = pinnacle_fpkt_read(p->f, PIN_PCI_R_TWIN, w, sizeof(w))) != PINNACLE_OK)
            return st;
        for (unsigned j = 0; j < PIN_PCI_TWIN_SAMPLES && i + j < cnt; j++) {
            pin_pci_sample_decode(w + j * PIN_PCI_SAMPLE_BYTES, p->rev ? p->rev : pinnacle_pciprobe_rev(p->f), &s[i + j]);
            if (triggered && (base + j) % PIN_PCI_TRACE_DEPTH == tr)
                *trig = (int)(i + j);
        }
    }
    *n = cnt;
    return PINNACLE_OK;
}
