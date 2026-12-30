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

/* acap_diag LONG-line diagnostics, host side (marvin_acapdiag.h). */

#include "marvin_acapdiag.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

unsigned marvin_acapdiag_inject_reg(int on, unsigned pattern)
{
    return (on ? 1u : 0u) | (pattern & 3u) << 1;
}

void marvin_acapdiag_parse(const uint8_t tr[MARVIN_ACAPDIAG_TRAILER], marvin_acapdiag_rec_t *r)
{
    unsigned w0 = tr[0] | (unsigned)tr[1] << 8, w2 = tr[2] | (unsigned)tr[3] << 8, w5 = tr[5] | (unsigned)tr[6] << 8;
    memset(r, 0, sizeof(*r));
    r->L = w0 & 0x7ff;
    r->lseq = w0 >> 11 & 15;
    r->S = w2 & 0x7ff;
    r->iseq = w2 >> 11 & 15;
    r->det_p = tr[4] & 3;
    r->det_n = tr[4] >> 2 & 3;
    r->inj = tr[4] >> 4 & 1;
    r->ev_sdo = tr[4] >> 5;
    r->pos = w5 & 0x7ff;
    r->neg = w5 >> 11 & 1;
    r->ev_i2c = w5 >> 12 & 1;
    r->i2c = w5 >> 13;
    r->ev_slwr = tr[7] & 63;
    r->ev_fd = tr[8];
    r->d = tr[9] >= 128 ? (int)tr[9] - 256 : (int)tr[9];
    r->ctl_slwr = tr[10] & 63;
    r->ctl_fd = tr[11];
    r->dn = (unsigned)(tr[1] >> 7) | (unsigned)(tr[7] >> 6 & 3) << 1 | (unsigned)(tr[10] >> 6 & 3) << 3;
}

int marvin_acapdiag_dn_diff(const marvin_acapdiag_rec_t *r)
{
    return (int)((r->dn - r->L + 16u) & 31u) - 16;
}

void marvin_acapdiag_config(marvin_acapdiag_config_t *c, int ntsc, unsigned ifclk_mhz)
{
    c->nominal_l = ntsc ? 1716 : 1728;
    c->window = 2 * (ifclk_mhz ? ifclk_mhz : 48) / 3;
}

void marvin_acapdiag_init(marvin_acapdiag_stats_t *s, const marvin_acapdiag_config_t *c)
{
    memset(s, 0, sizeof(*s));
    if (c)
        s->c = *c;
    else
        marvin_acapdiag_config(&s->c, 0, 48);
}

static unsigned eighths(unsigned v, unsigned window)
{
    unsigned b = window ? (v * 8 + window / 2) / window : 0;
    return b > 8 ? 8 : b;
}

void marvin_acapdiag_feed(marvin_acapdiag_stats_t *s, const uint8_t *rec, unsigned len, const uint8_t *tr)
{
    if (!s || !rec || len < 7 || !tr)
        return;
    marvin_acapdiag_rec_t r;
    marvin_acapdiag_parse(tr, &r);
    uint64_t idx = s->records++;
    if (r.lseq != r.iseq)
        s->seq_bad++;
    int synth = (rec[0] & 0x08) != 0;
    unsigned lflags = rec[6];
    unsigned nl = s->c.nominal_l ? s->c.nominal_l : 1728;
    int dets = r.det_p + r.det_n != 0;

    if (synth) {
        s->synth++;
    } else {
        int dl = (int)r.L - (int)nl;
        if (dl == 0)
            s->l_nominal++;
        else if (dl == 1)
            s->l_plus++;
        else if (dl == -1)
            s->l_minus++;
        else
            s->l_other++;

        if (dl == 1 && r.det_p)
            s->l_plus_det++;
        else if (dl == -1 && r.det_n)
            s->l_minus_det++;
        else if ((dl == 1 || dl == -1) && !dets) {
            s->l_off_nodet++;
            if (marvin_acapdiag_dn_diff(&r) != 0)
                s->l_off_nodet_dnx++;
        }
        int dd = marvin_acapdiag_dn_diff(&r);
        s->dn_hist[dd >= -2 && dd <= 2 ? dd + 2 : 5]++;
        if (dets && dl == 0)
            s->det_l_nominal++;
        s->ctl_n++;
        s->ctl_slwr_sum += r.ctl_slwr;
        s->ctl_fd_sum += r.ctl_fd;
        s->ctl_slwr_hist[eighths(r.ctl_slwr, s->c.window)]++;
    }
    if (lflags & 0x02) {
        s->long_lines++;
        if (r.det_p && r.pos != MARVIN_ACAPDIAG_POS_NONE && r.S != 0x7ff && r.pos > r.S)
            s->long_det++;
    }
    if (r.i2c) {
        s->i2c_periods++;
        if (dets)
            s->i2c_periods_det++;
    }
    if (r.inj)
        s->inj_periods++;
    if (!dets)
        return;
    s->det_p += r.det_p;
    s->det_n += r.det_n;
    if (r.pos != MARVIN_ACAPDIAG_POS_NONE) {
        unsigned b = r.pos * MARVIN_ACAPDIAG_POS_BINS / nl;
        s->pos_hist[b < MARVIN_ACAPDIAG_POS_BINS ? b : MARVIN_ACAPDIAG_POS_BINS - 1]++;
        if (r.S != 0x7ff && r.pos > r.S)
            s->det_active++;
        else
            s->det_blank++;
    }
    s->ev_n++;
    s->ev_slwr_sum += r.ev_slwr;
    s->ev_fd_sum += r.ev_fd;
    s->ev_sdo_sum += r.ev_sdo;
    s->ev_i2c += r.ev_i2c;
    s->ev_slwr_hist[eighths(r.ev_slwr, s->c.window)]++;
    if (s->nev < MARVIN_ACAPDIAG_EVENTS) {
        marvin_acapdiag_event_t *e = &s->ev[s->nev++];
        e->record = idx;
        e->line = (rec[1] | (unsigned)rec[2] << 8) & 0x7ff;
        e->f = rec[0] & 1;
        e->lflags = lflags;
        e->r = r;
    }
}

typedef struct {
    char *b;
    size_t cap, n;
} out_t;

static void put(out_t *o, const char *fmt, ...)
{
    if (o->n + 1 >= o->cap)
        return;
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(o->b + o->n, o->cap - o->n, fmt, ap);
    va_end(ap);
    if (k > 0)
        o->n += (size_t)k < o->cap - o->n ? (size_t)k : o->cap - o->n - 1;
}

static double ph(uint64_t v, double hours)
{
    return hours > 0 ? (double)v / hours : 0.0;
}

size_t marvin_acapdiag_report(const marvin_acapdiag_stats_t *s, double hours, char *buf, size_t cap)
{
    out_t o = { buf, cap, 0 };
    if (!buf || !cap)
        return 0;
    buf[0] = 0;
    unsigned w = s->c.window ? s->c.window : 32;
    put(&o, "Diag: %llu records with a trailer (counter mismatches %llu), synthetic %llu\n",
        (unsigned long long)s->records, (unsigned long long)s->seq_bad, (unsigned long long)s->synth);
    put(&o, "  L (LLC edges EAV to EAV, nominal %u): nominal %llu, +1 %llu (with a + detection %llu), -1 %llu "
            "(with a - detection %llu), +-1 without a detection %llu (of them dN != L %llu), other %llu\n", s->c.nominal_l,
        (unsigned long long)s->l_nominal, (unsigned long long)s->l_plus, (unsigned long long)s->l_plus_det,
        (unsigned long long)s->l_minus, (unsigned long long)s->l_minus_det, (unsigned long long)s->l_off_nodet,
        (unsigned long long)s->l_off_nodet_dnx, (unsigned long long)s->l_other);
    put(&o, "  dN - L (the detector's edge count vs the data path's; 0 = agree): -2 %llu, -1 %llu, 0 %llu, +1 %llu, "
            "+2 %llu, other %llu\n", (unsigned long long)s->dn_hist[0], (unsigned long long)s->dn_hist[1],
        (unsigned long long)s->dn_hist[2], (unsigned long long)s->dn_hist[3], (unsigned long long)s->dn_hist[4],
        (unsigned long long)s->dn_hist[5]);
    put(&o, "  detections: + %llu, - %llu (%.1f / %.1f per hour); first in a period: active part %llu, blanking %llu; "
            "in periods with nominal L %llu\n", (unsigned long long)s->det_p, (unsigned long long)s->det_n,
        ph(s->det_p, hours), ph(s->det_n, hours), (unsigned long long)s->det_active, (unsigned long long)s->det_blank,
        (unsigned long long)s->det_l_nominal);
    put(&o, "  LONG lines %llu (%.1f per hour), with a + detection in the active part %llu\n",
        (unsigned long long)s->long_lines, ph(s->long_lines, hours), (unsigned long long)s->long_det);
    put(&o, "  position of the first detection (16ths of the line from the EAV):");
    for (int i = 0; i < MARVIN_ACAPDIAG_POS_BINS; i++)
        put(&o, " %llu", (unsigned long long)s->pos_hist[i]);
    put(&o, "\n");
    double evs = s->ev_n ? (double)s->ev_slwr_sum / ((double)s->ev_n * w) : 0;
    double cts = s->ctl_n ? (double)s->ctl_slwr_sum / ((double)s->ctl_n * w) : 0;
    put(&o, "  windows (%u IFCLK): SLWR busy events %.1f %% vs controls %.1f %%; FD edges events %.1f vs controls "
            "%.1f; SDATA_OUT edges per event window %.2f; I2C edge in the event window %llu of %llu; periods with I2C "
            "edges %llu (with a detection %llu); injector on in %llu periods\n", w, 100 * evs, 100 * cts,
        s->ev_n ? (double)s->ev_fd_sum / (double)s->ev_n : 0.0, s->ctl_n ? (double)s->ctl_fd_sum / (double)s->ctl_n : 0.0,
        s->ev_n ? (double)s->ev_sdo_sum / (double)s->ev_n : 0.0, (unsigned long long)s->ev_i2c,
        (unsigned long long)s->ev_n, (unsigned long long)s->i2c_periods, (unsigned long long)s->i2c_periods_det,
        (unsigned long long)s->inj_periods);
    put(&o, "  SLWR busy eighths 0..8, events:");
    for (int i = 0; i < MARVIN_ACAPDIAG_SLWR_BINS; i++)
        put(&o, " %llu", (unsigned long long)s->ev_slwr_hist[i]);
    put(&o, " | controls:");
    for (int i = 0; i < MARVIN_ACAPDIAG_SLWR_BINS; i++)
        put(&o, " %llu", (unsigned long long)s->ctl_slwr_hist[i]);
    put(&o, "\n");
    for (unsigned i = 0; i < s->nev && i < 16; i++) {
        const marvin_acapdiag_event_t *e = &s->ev[i];
        put(&o, "  event: record %llu line %u F%u flags %02x: L %u S %u, %u+ %u-, first %s at %u (D %d), window SLWR %u FD "
                "%u SDO %u I2C %u\n", (unsigned long long)e->record, e->line, e->f, e->lflags, e->r.L, e->r.S,
            e->r.det_p, e->r.det_n, e->r.neg ? "-" : "+", e->r.pos, e->r.d, e->r.ev_slwr, e->r.ev_fd, e->r.ev_sdo,
            e->r.ev_i2c);
    }
    if (s->ev_n >= 10) {
        if (evs > 1.5 * cts + 0.05)
            put(&o, "  hint: the detections fall into SLWR / FD activity more often than the controls (FD bus suspect)\n");
        else if (evs < 0.67 * cts - 0.05)
            put(&o, "  hint: the detections avoid SLWR / FD activity (FD bus unlikely)\n");
        else
            put(&o, "  hint: SLWR / FD activity at the detections as in the controls (FD bus not indicated)\n");
    }
    if (s->l_off_nodet && !s->l_plus_det && !s->l_minus_det)
        put(&o, "  hint: L off without a detection: lines made longer / shorter by the SAA7113, not stray edges\n");
    return o.n;
}

void marvin_acapdiag_trace_entries(const uint8_t *bytes, uint32_t out[MARVIN_ACAPDIAG_TRACE_N])
{
    for (unsigned i = 0; i < MARVIN_ACAPDIAG_TRACE_N; i++)
        out[i] = bytes[4 * i] | (uint32_t)bytes[4 * i + 1] << 8 | (uint32_t)(bytes[4 * i + 2] & 3) << 16;
}

void marvin_acapdiag_trace_analyse(const uint32_t raw[MARVIN_ACAPDIAG_TRACE_N], unsigned wa, unsigned ifclk_mhz,
                                   marvin_acapdiag_trace_t *t, uint32_t *ordered)
{
    enum { N = MARVIN_ACAPDIAG_TRACE_N, W = 64 };
    uint32_t e[N];
    double res[N];
    memset(t, 0, sizeof(*t));
    t->step_at = -1;
    double per = 27.0 / (ifclk_mhz ? ifclk_mhz : 48);     /* LLC edges per IFCLK cycle */
    long acc = 0;
    for (unsigned i = 0; i < N; i++) {
        e[i] = raw[(wa + i) % N];
        if (i)
            acc += (long)((MARVIN_ACAPDIAG_T_N(e[i]) - MARVIN_ACAPDIAG_T_N(e[i - 1])) & 63u);
        res[i] = (double)acc - i * per;
        if (ordered)
            ordered[i] = e[i];
        if ((e[i] & MARVIN_ACAPDIAG_T_DET) && !t->found) {
            t->found = 1;
            t->det = i;
        }
        t->slwr_all += (e[i] & MARVIN_ACAPDIAG_T_SLWR) != 0;
        t->fde_all += MARVIN_ACAPDIAG_T_FDE(e[i]);
    }
    /* the step: the largest difference between the mean residual of the W cycles after and before */
    double best = 0;
    for (unsigned i = W; i + W <= N; i++) {
        double a = 0, b = 0;
        for (unsigned k = 0; k < W; k++) {
            a += res[i - W + k];
            b += res[i + k];
        }
        double d = (b - a) / W;
        if (d * d > best * best) {
            best = d;
            t->step_at = (int)i;
        }
    }
    if (best > -0.5 && best < 0.5) {
        t->step_at = -1;
        t->step = best;
        return;
    }
    t->step = best;
    for (int i = t->step_at - 8; i <= t->step_at + 8; i++) {
        if (i < 1 || i >= N)
            continue;
        t->slwr8 += (e[i] & MARVIN_ACAPDIAG_T_SLWR) != 0;
        t->fde8 += MARVIN_ACAPDIAG_T_FDE(e[i]);
        t->sdo8 += ((e[i] ^ e[i - 1]) & MARVIN_ACAPDIAG_T_SDO) != 0;
        t->scl8 += ((e[i] ^ e[i - 1]) & MARVIN_ACAPDIAG_T_SCL) != 0;
        t->sda8 += ((e[i] ^ e[i - 1]) & MARVIN_ACAPDIAG_T_SDA) != 0;
    }
}
