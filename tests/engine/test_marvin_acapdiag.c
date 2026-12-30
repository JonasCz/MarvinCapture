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

/* marvin_acapdiag: trailer parsing (the layout of fpga/acap/acap_diag.v), the statistics, the report and
 * the trace analysis. The HDL side of the same layout is checked by fpga/sim/run_acap.sh diag. */

#include "marvin_acapdiag.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);    \
            failures++;                                                      \
        }                                                                    \
    } while (0)
#define CHECKEQ(a, b, msg)                                                                   \
    do {                                                                                     \
        long long _a = (long long)(a), _b = (long long)(b);                                  \
        if (_a != _b) {                                                                      \
            fprintf(stderr, "FAIL %s:%d: %s: %lld != %lld\n", __FILE__, __LINE__, msg, _a, _b); \
            failures++;                                                                      \
        }                                                                                    \
    } while (0)

/* dN (mod 32) into its spare bits: byte 1 b7, byte 7 b7:6, byte 10 b7:6 */
static void set_dn(uint8_t t[MARVIN_ACAPDIAG_TRAILER], unsigned dn)
{
    t[1] = (uint8_t)((t[1] & 0x7f) | (dn & 1u) << 7);
    t[7] = (uint8_t)((t[7] & 0x3f) | (dn >> 1 & 3u) << 6);
    t[10] = (uint8_t)((t[10] & 0x3f) | (dn >> 3 & 3u) << 6);
}

/* a trailer as acap_diag.v writes it */
static void mk(uint8_t t[MARVIN_ACAPDIAG_TRAILER], unsigned L, unsigned seq, unsigned S, unsigned dp, unsigned dn,
               unsigned pos, int neg, int d, unsigned esl, unsigned efe, unsigned csl, unsigned cfe, unsigned i2c)
{
    unsigned w0 = L | seq << 11, w2 = S | seq << 11 | (i2c ? 0x8000u : 0), w5 = pos | (neg ? 0x800u : 0) | i2c << 13;
    t[0] = (uint8_t)w0;
    t[1] = (uint8_t)(w0 >> 8);
    t[2] = (uint8_t)w2;
    t[3] = (uint8_t)(w2 >> 8);
    t[4] = (uint8_t)(dp | dn << 2 | 2u << 5);
    t[5] = (uint8_t)w5;
    t[6] = (uint8_t)(w5 >> 8);
    t[7] = (uint8_t)esl;
    t[8] = (uint8_t)efe;
    t[9] = (uint8_t)(d & 0xff);
    t[10] = (uint8_t)csl;
    t[11] = (uint8_t)cfe;
    set_dn(t, L & 31u);    /* clean: the detector's count agrees with L */
}

static void test_parse(void)
{
    uint8_t t[MARVIN_ACAPDIAG_TRAILER];
    mk(t, 1729, 9, 284, 1, 0, 700, 0, 12, 30, 140, 3, 20, 5);
    t[4] |= 0x10;
    marvin_acapdiag_rec_t r;
    marvin_acapdiag_parse(t, &r);
    CHECKEQ(r.L, 1729, "parse L");
    CHECKEQ(r.lseq, 9, "parse lseq");
    CHECKEQ(r.iseq, 9, "parse iseq");
    CHECKEQ(r.S, 284, "parse S");
    CHECKEQ(r.det_p, 1, "parse +");
    CHECKEQ(r.det_n, 0, "parse -");
    CHECKEQ(r.inj, 1, "parse injector");
    CHECKEQ(r.ev_sdo, 2, "parse SDO edges");
    CHECKEQ(r.pos, 700, "parse position");
    CHECKEQ(r.neg, 0, "parse sign");
    CHECKEQ(r.d, 12, "parse D");
    CHECKEQ(r.ev_slwr, 30, "parse event SLWR");
    CHECKEQ(r.ev_fd, 140, "parse event FD");
    CHECKEQ(r.ctl_slwr, 3, "parse control SLWR");
    CHECKEQ(r.ctl_fd, 20, "parse control FD");
    CHECKEQ(r.i2c, 5, "parse I2C edges");
    CHECKEQ(r.dn, 1729 & 31, "parse dN");
    CHECKEQ(marvin_acapdiag_dn_diff(&r), 0, "dN - L clean");
    set_dn(t, (1729 + 30) & 31);    /* every dN bit, and a wrap: dN - L = -2 */
    marvin_acapdiag_parse(t, &r);
    CHECKEQ(r.dn, (1729 + 30) & 31, "parse dN (all bits)");
    CHECKEQ(marvin_acapdiag_dn_diff(&r), -2, "dN - L wraps");
    CHECKEQ(r.ev_slwr, 30, "event SLWR beside dN");
    CHECKEQ(r.ctl_slwr, 3, "control SLWR beside dN");
    CHECKEQ(r.L, 1729, "L beside dN");
    mk(t, 1727, 3, 0x7ff, 0, 1, 100, 1, -14, 0, 0, 0, 0, 0);
    marvin_acapdiag_parse(t, &r);
    CHECKEQ(r.d, -14, "parse negative D");
    CHECKEQ(r.neg, 1, "parse minus sign");
    CHECKEQ(r.S, 0x7ff, "parse no SAV");
    CHECKEQ(marvin_acapdiag_inject_reg(1, MARVIN_ACAPDIAG_INJ_FD7), 0x07, "inject register");
    CHECKEQ(marvin_acapdiag_inject_reg(0, MARVIN_ACAPDIAG_INJ_ALL), 0x00, "inject off");
}

static void test_stats(void)
{
    marvin_acapdiag_config_t c;
    marvin_acapdiag_config(&c, 0, 48);
    CHECKEQ(c.window, 32, "window at 48 MHz");
    marvin_acapdiag_stats_t s;
    marvin_acapdiag_init(&s, &c);
    uint8_t rec[7] = { 0x40, 100, 0, 0, 0, 0x40, 0 }, t[MARVIN_ACAPDIAG_TRAILER];
    /* 1000 clean lines: controls SLWR busy 25 % */
    for (unsigned i = 0; i < 1000; i++) {
        mk(t, 1728, i & 15, 284, 0, 0, 0x7ff, 0, 0, 0, 0, 8, 30, 0);
        marvin_acapdiag_feed(&s, rec, 7, t);
    }
    /* 20 stray edges, all in SLWR bursts; 10 of them in the active part make LONG lines */
    for (unsigned i = 0; i < 20; i++) {
        rec[6] = i < 10 ? 0x02 : 0;
        mk(t, 1729, i & 15, i < 10 ? 284 : 285, 1, 0, i < 10 ? 900 : 100, 0, 13, 32, 200, 8, 30, 0);
        marvin_acapdiag_feed(&s, rec, 7, t);
    }
    rec[6] = 0;
    /* a line made longer by the SAA7113 (no step), a counter mismatch, a synthetic line */
    mk(t, 1729, 1, 284, 0, 0, 0x7ff, 0, 0, 0, 0, 8, 30, 0);
    marvin_acapdiag_feed(&s, rec, 7, t);
    /* a line longer by a runt pulse the detector's counter did not see: dN = L - 1 */
    mk(t, 1729, 1, 284, 0, 0, 0x7ff, 0, 0, 0, 0, 8, 30, 0);
    set_dn(t, 1728 & 31);
    marvin_acapdiag_feed(&s, rec, 7, t);
    mk(t, 1728, 1, 284, 0, 0, 0x7ff, 0, 0, 0, 0, 8, 30, 0);
    t[3] = (uint8_t)((t[3] & 0x87) | 2 << 3);
    marvin_acapdiag_feed(&s, rec, 7, t);
    rec[0] |= 0x08;
    mk(t, 1792, 3, 0x7ff, 0, 0, 0x7ff, 0, 0, 0, 0, 8, 30, 2);
    marvin_acapdiag_feed(&s, rec, 7, t);
    CHECKEQ(s.records, 1024, "records");
    CHECKEQ(s.seq_bad, 1, "counter mismatch");
    CHECKEQ(s.synth, 1, "synthetic");
    CHECKEQ(s.l_nominal, 1001, "L nominal");
    CHECKEQ(s.l_plus, 22, "L + 1");
    CHECKEQ(s.l_plus_det, 20, "L + 1 with a detection");
    CHECKEQ(s.l_off_nodet, 2, "L off without a detection");
    CHECKEQ(s.l_off_nodet_dnx, 1, "... with dN != L (a runt)");
    CHECKEQ(s.dn_hist[1], 1, "dN - L = -1");
    CHECKEQ(s.dn_hist[2], 1022, "dN - L = 0");
    CHECKEQ(s.det_p, 20, "+ detections");
    CHECKEQ(s.det_active, 10, "in the active part");
    CHECKEQ(s.det_blank, 10, "in the blanking");
    CHECKEQ(s.long_lines, 10, "LONG lines");
    CHECKEQ(s.long_det, 10, "LONG lines explained");
    CHECKEQ(s.pos_hist[900 * 16 / 1728], 10, "position bin");
    CHECKEQ(s.ev_slwr_hist[8], 20, "events in full SLWR windows");
    CHECKEQ(s.ctl_slwr_hist[2], 1023, "controls at a quarter");
    CHECKEQ(s.i2c_periods, 1, "I2C periods");
    CHECKEQ(s.nev, 20, "events kept");
    char buf[8192];
    size_t n = marvin_acapdiag_report(&s, 0.5, buf, sizeof buf);
    CHECK(n > 200 && n < sizeof buf, "report length");
    CHECK(strstr(buf, "+ 20, - 0 (40.0 / 0.0 per hour)") != NULL, "report rates");
    CHECK(strstr(buf, "FD bus suspect") != NULL, "report hint");
    char small[40];
    n = marvin_acapdiag_report(&s, 1, small, sizeof small);
    CHECK(n == strlen(small) && n < sizeof small, "report truncated safely");
}

/* a trace of 512 IFCLK cycles at 48 MHz with LLC edges every 16/9 cycles and one extra edge at `at` */
static void test_trace(int at, int sign)
{
    uint32_t raw[MARVIN_ACAPDIAG_TRACE_N], ord[MARVIN_ACAPDIAG_TRACE_N];
    uint8_t bytes[MARVIN_ACAPDIAG_TRACE_N * 4];
    unsigned wa = 137;
    for (unsigned i = 0; i < MARVIN_ACAPDIAG_TRACE_N; i++) {
        long n = (long)(i * 9 + 5) / 16 + (at >= 0 && (int)i >= at ? sign : 0);
        uint32_t e = (uint32_t)(n & 63);
        if (i >= 200 && i < 260)
            e |= MARVIN_ACAPDIAG_T_SLWR | 3u << 6;
        if (at >= 0 && (int)i == at + 20)
            e |= MARVIN_ACAPDIAG_T_DET;
        unsigned slot = (wa + i) % MARVIN_ACAPDIAG_TRACE_N;
        bytes[4 * slot] = (uint8_t)e;
        bytes[4 * slot + 1] = (uint8_t)(e >> 8);
        bytes[4 * slot + 2] = (uint8_t)(e >> 16);
        bytes[4 * slot + 3] = 0;
    }
    marvin_acapdiag_trace_entries(bytes, raw);
    marvin_acapdiag_trace_t t;
    marvin_acapdiag_trace_analyse(raw, wa, 48, &t, ord);
    if (at < 0) {
        CHECKEQ(t.step_at, -1, "trace: no step");
        CHECKEQ(t.found, 0, "trace: no detection");
        return;
    }
    CHECKEQ(t.found, 1, "trace: detection found");
    CHECKEQ(t.det, at + 20, "trace: detection index");
    CHECK(t.step_at >= at - 2 && t.step_at <= at + 2, "trace: step position");
    CHECK(t.step * sign > 0.8 && t.step * sign < 1.2, "trace: step size");
    CHECKEQ(t.slwr_all, 60, "trace: SLWR cycles");
    if (at >= 210 && at <= 250)
        CHECKEQ(t.slwr8, 17, "trace: SLWR at the step");
    CHECKEQ(MARVIN_ACAPDIAG_T_N(ord[0]), 5 / 16, "trace: ordered from the oldest");
}

int main(void)
{
    test_parse();
    test_stats();
    test_trace(230, 1);
    test_trace(400, -1);
    test_trace(-1, 0);
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("test_marvin_acapdiag: all passed\n");
    return 0;
}
