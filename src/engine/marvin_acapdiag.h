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

/* The acap_diag image's LONG-line diagnostics, host side, hardware-free (docs/reference/fpga-acap.md#long-line-diagnostics;
 * HDL fpga/acap/acap_diag.v).
 *
 * Every record of acap_diag ends with a 12-byte trailer (record byte 5 b6; marvin_acap strips it and
 * calls on_diag): the LLC side's edge counts of the record's period (L: EAV to EAV, 1728 PAL / 1716
 * NTSC; S: to the SAV), the step detector's verdict (detections of an extra / a missing LLC edge
 * against the FX2's IFCLK, the first one's position in the period and D), and what the IFCLK-domain
 * outputs did in the two-block window (32 IFCLK at 48 MHz) at that detection, plus the same window at
 * a pseudo-random point of the period as a control. marvin_acapdiag_feed accumulates the statistics that
 * tell the causes apart:
 *
 *   - L != nominal WITH a detection of the same sign: a stray (or missing) LLC edge at the FPGA pin.
 *   - L != nominal WITHOUT a detection, dN = L: the SAA7113 made the line longer (no step against
 *     IFCLK, and the detector's own edge counter saw the same edges as the data path), or a step
 *     below the threshold.
 *   - dN != L (dN: the detector's LLC edge count over the period, mod 32): the data path and the
 *     counter saw different edges: a runt pulse that clocked one and not the other. A single +-1 that
 *     the next record undoes (+1 then -1) is the synchronisers sampling the period start a cycle apart.
 *   - the detection's position: in the active part (LONG line) or the blanking (no flag, L still off).
 *   - event windows vs control windows: SLWR busy fraction, FD edges, SDATA_OUT edges, I2C edges. An
 *     aggressor that causes the edges is busier in the event windows than in the controls.
 *
 * The trace (registers 3a-3c, 80-ff) is one frozen 512-cycle window around the first detection after
 * an arm; marvin_acapdiag_trace_analyse finds the step in it and the activity at that moment. */

#ifndef MARVIN_ACAPDIAG_H
#define MARVIN_ACAPDIAG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_ACAPDIAG_TRAILER 12
#define MARVIN_ACAPDIAG_POS_NONE 0x7ff
#define MARVIN_ACAPDIAG_TRACE_N 512   /* entries */
#define MARVIN_ACAPDIAG_TRACE_PAGE 32 /* entries per I2C page (128 bytes at 80-ff) */

/* image registers (docs/reference/fpga-acap.md#long-line-diagnostics) */
enum {
    MARVIN_ACAPDIAG_REG_DETP = 0x36,   /* 36-37 + detections this stream (u16 LE, sat) */
    MARVIN_ACAPDIAG_REG_DETN = 0x38,   /* - detections (sat 255) */
    MARVIN_ACAPDIAG_REG_THRESH = 0x39, /* detection threshold (default 3 B / 4: 12 at 48 MHz, 8 at 30) */
    MARVIN_ACAPDIAG_REG_TRACE = 0x3a,  /* W: b0 arm, b1 manual trigger, b3:2 trigger on + / -; R: b0 triggered, b1 frozen */
    MARVIN_ACAPDIAG_REG_PAGE = 0x3b,   /* W: trace page; R: write address b7:0 */
    MARVIN_ACAPDIAG_REG_INJECT = 0x3c, /* W/R: b0 FD injector on, b2:1 pattern; R b7: write address b8 */
    MARVIN_ACAPDIAG_REG_WINDOW = 0x80, /* 80-ff: the page, 4 bytes per entry */
};
#define MARVIN_ACAPDIAG_3D_DIAG 0x10  /* register 3d b4: the image has the diagnostics */

/* injector patterns (register 3c b2:1) */
enum {
    MARVIN_ACAPDIAG_INJ_ALL = 0,      /* all 8 FD bits toggle in every cycle without SLWR */
    MARVIN_ACAPDIAG_INJ_ALL_HALF = 1, /* all 8, every 2nd cycle */
    MARVIN_ACAPDIAG_INJ_FD0 = 2,      /* only FD0 (pad 7, nearest LLC / IFCLK) */
    MARVIN_ACAPDIAG_INJ_FD7 = 3,      /* only FD7 (pad 144, the farthest) */
};
/* register 3c value: on (0 / 1) and a pattern */
unsigned marvin_acapdiag_inject_reg(int on, unsigned pattern);

typedef struct {
    unsigned L;            /* LLC edges EAV to EAV of the record's period */
    unsigned lseq, iseq;   /* LLC / IFCLK period counters (mod 16): equal = the trailer is consistent */
    unsigned S;            /* LLC edges from the period start to its SAV (0x7ff none) */
    unsigned det_p, det_n; /* detections (sat 3) */
    int inj;               /* the FD injector was on */
    unsigned pos;          /* first detection: LLC edges after the period start (0x7ff none) */
    int neg;               /* first detection: a missing edge */
    int d;                 /* D at it (+-B = one whole edge) */
    unsigned ev_slwr, ev_fd, ev_sdo, ev_i2c;   /* event window: SLWR cycles, FD bit edges, SDATA_OUT edges, an I2C edge */
    unsigned ctl_slwr, ctl_fd;                 /* control window */
    unsigned i2c;          /* I2C edges (SCL + SDA) in the period (sat 7) */
    unsigned dn;           /* the detector's LLC edge count over the period, mod 32 (= L mod 32 when clean) */
} marvin_acapdiag_rec_t;
/* dN - L of a record, -16..15 */
int marvin_acapdiag_dn_diff(const marvin_acapdiag_rec_t *r);

void marvin_acapdiag_parse(const uint8_t tr[MARVIN_ACAPDIAG_TRAILER], marvin_acapdiag_rec_t *r);

#define MARVIN_ACAPDIAG_POS_BINS 16
#define MARVIN_ACAPDIAG_SLWR_BINS 9   /* window SLWR cycles / (window / 8): 0..8 */
#define MARVIN_ACAPDIAG_EVENTS 64     /* events kept for the report */

typedef struct {
    uint64_t record;       /* record index (records fed so far) */
    unsigned line;         /* BT.656 line number (0x7ff unknown), F */
    unsigned f;
    unsigned lflags;       /* the record's line flags (LONG = 0x02) */
    marvin_acapdiag_rec_t r;
} marvin_acapdiag_event_t;

typedef struct {
    unsigned nominal_l;    /* 1728 PAL, 1716 NTSC */
    unsigned window;       /* IFCLK cycles in a window: 32 at 48 MHz, 20 at 30 */
} marvin_acapdiag_config_t;

typedef struct {
    marvin_acapdiag_config_t c;
    uint64_t records;          /* with a trailer */
    uint64_t seq_bad;          /* LLC / IFCLK counters differ (a record lost, or the IFCLK side lagged) */
    uint64_t synth;            /* synthetic lines (L is the timer's, not compared) */
    uint64_t l_nominal, l_plus, l_minus, l_other;   /* L = nominal, +1, -1, else (real lines) */
    uint64_t l_plus_det;       /* L + 1 with a + detection: a stray LLC edge at the FPGA */
    uint64_t l_minus_det;      /* L - 1 with a - detection: a missing LLC edge */
    uint64_t l_off_nodet;      /* L off by 1 without a detection: the SAA7113's line (or a missed step) */
    uint64_t l_off_nodet_dnx;  /* ... of them with dN != L: a runt pulse seen by the data path only (or the counter only) */
    uint64_t dn_hist[6];       /* dN - L: -2, -1, 0, +1, +2, other (real lines) */
    uint64_t det_p, det_n;     /* detections (records' counts) */
    uint64_t det_l_nominal;    /* detection in a record with nominal L (a + and a - cancelled, or false) */
    uint64_t det_active, det_blank;  /* first detection after / before the SAV */
    uint64_t long_lines;       /* records with LONG (line flag b1) */
    uint64_t long_det;         /* ... with a + detection in the active part */
    uint64_t pos_hist[MARVIN_ACAPDIAG_POS_BINS];   /* first detection position, 16 bins over nominal L */
    uint64_t ev_slwr_hist[MARVIN_ACAPDIAG_SLWR_BINS];  /* SLWR busy eighths of the window: events */
    uint64_t ctl_slwr_hist[MARVIN_ACAPDIAG_SLWR_BINS]; /* ... controls (one per real line) */
    uint64_t ev_slwr_sum, ev_fd_sum, ev_sdo_sum, ev_i2c, ev_n;
    uint64_t ctl_slwr_sum, ctl_fd_sum, ctl_n;
    uint64_t i2c_periods;      /* periods with I2C edges */
    uint64_t i2c_periods_det;  /* ... with a detection */
    uint64_t inj_periods;      /* periods with the FD injector on */
    unsigned nev;              /* events kept (the first MARVIN_ACAPDIAG_EVENTS) */
    marvin_acapdiag_event_t ev[MARVIN_ACAPDIAG_EVENTS];
} marvin_acapdiag_stats_t;

void marvin_acapdiag_init(marvin_acapdiag_stats_t *s, const marvin_acapdiag_config_t *c);
/* PAL (ntsc 0) / NTSC, IFCLK 48 or 30 MHz */
void marvin_acapdiag_config(marvin_acapdiag_config_t *c, int ntsc, unsigned ifclk_mhz);
/* One record (as marvin_acap's on_diag gives it: rec without the trailer, its 7-byte header first). */
void marvin_acapdiag_feed(marvin_acapdiag_stats_t *s, const uint8_t *rec, unsigned len, const uint8_t *tr);

/* The summary as text (lines ending in '\n'), hours = the capture's duration for the rates. Returns
 * the length written (truncated to cap - 1, always terminated). */
size_t marvin_acapdiag_report(const marvin_acapdiag_stats_t *s, double hours, char *buf, size_t cap);

/* ---- trace ---- one entry per IFCLK cycle (acap_diag.v): */
enum {
    MARVIN_ACAPDIAG_T_SLWR = 1u << 10, MARVIN_ACAPDIAG_T_FA1 = 1u << 11, MARVIN_ACAPDIAG_T_SDO = 1u << 12,
    MARVIN_ACAPDIAG_T_SCL = 1u << 13, MARVIN_ACAPDIAG_T_SDA = 1u << 14, MARVIN_ACAPDIAG_T_PST = 1u << 15,
    MARVIN_ACAPDIAG_T_DET = 1u << 16, MARVIN_ACAPDIAG_T_INJ = 1u << 17,
};
#define MARVIN_ACAPDIAG_T_N(e)  ((e) & 63u)         /* LLC edges counted, mod 64 */
#define MARVIN_ACAPDIAG_T_FDE(e) (((e) >> 6) & 15u) /* FD bit edges in the cycle */

/* Entries from the I2C pages: bytes = 16 pages x 128 bytes in page order (4 per entry). */
void marvin_acapdiag_trace_entries(const uint8_t *bytes, uint32_t out[MARVIN_ACAPDIAG_TRACE_N]);

typedef struct {
    int found;           /* a detection entry is in the trace */
    unsigned det;        /* its index (oldest first) */
    int step_at;         /* the cycle where N steps against IFCLK (oldest first), -1 none */
    double step;         /* the step size in LLC edges (+1 an extra edge, -1 a missing one) */
    unsigned slwr8, fde8, sdo8, scl8, sda8;   /* activity at the step (cycles / edges within +-8 cycles) */
    unsigned slwr_all, fde_all;               /* over the whole trace */
} marvin_acapdiag_trace_t;

/* raw: the ring as read (entry i at index i), wa: the write address (register 3b / 3c b7): the oldest
 * entry; ifclk_mhz 48 or 30. ordered (may be NULL): the entries oldest first. */
void marvin_acapdiag_trace_analyse(const uint32_t raw[MARVIN_ACAPDIAG_TRACE_N], unsigned wa, unsigned ifclk_mhz,
                                   marvin_acapdiag_trace_t *t, uint32_t *ordered);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_ACAPDIAG_H */
