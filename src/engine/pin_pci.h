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

/* The PCI layer of our own FPGA images, host side, hardware-free (docs/handoff/phase1-pci.md):
 * tunnel entries and replies, the status word, the pciprobe bring-up image's register map, pad
 * table, lint rule and trace samples (fpga/pciprobe/README.md), and the AD bit-order solver with
 * the discovery procedure of phase1-pci.md section 7 (pin_pcidisc_*): it decides which PCI cycles
 * to run and turns the replies into the pad -> AD bit map. The caller runs the cycles (over I2C
 * with pciprobe, later over USB records). */

#ifndef PIN_PCI_H
#define PIN_PCI_H

#include "pin_fpkt.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ tunnel entries / replies */

enum {   /* entry op (byte 0) */
    PIN_PCI_OP_CYCLE = 1,     /* one PCI cycle */
    PIN_PCI_OP_DELAY = 2,     /* data = IFCLK cycles */
    PIN_PCI_OP_CTL = 3,       /* control register = data */
    PIN_PCI_OP_RAM_WR = 4,
    PIN_PCI_OP_RAM_RD = 5,
    PIN_PCI_OP_STATUS = 6,    /* reply data = status word */
};
enum {   /* PCI commands (C/BE# in the address phase) */
    PIN_PCI_CMD_IO_RD = 0x2,
    PIN_PCI_CMD_IO_WR = 0x3,
    PIN_PCI_CMD_MEM_RD = 0x6,
    PIN_PCI_CMD_MEM_WR = 0x7,
    PIN_PCI_CMD_CFG_RD = 0xA,
    PIN_PCI_CMD_CFG_WR = 0xB,
};
enum {   /* control register bits (op 3) */
    PIN_PCI_CTL_ENABLE = 0x01,
    PIN_PCI_CTL_PARK = 0x02,          /* ignored by pciprobe */
    PIN_PCI_CTL_TARGET = 0x04,        /* ignored by pciprobe */
    PIN_PCI_CTL_CLEAR_FAULT = 0x08,
    PIN_PCI_CTL_NO_READBACK = 0x10,   /* debug only */
};
enum {   /* reply status */
    PIN_PCI_ST_OK = 0,
    PIN_PCI_ST_MABORT = 1,
    PIN_PCI_ST_TABORT = 2,
    PIN_PCI_ST_RETRY = 3,
    PIN_PCI_ST_FAULT = 4,     /* watchdog, or the layer faulted / was switched off during the cycle */
    PIN_PCI_ST_REFUSED = 5,   /* layer off or faulted */
    PIN_PCI_ST_BADOP = 6,
    PIN_PCI_ST_NOGRANT = 7,   /* dv image: bus not granted within GNT_CLKS (~2.2 ms), nothing driven, no fault */
};
#define PIN_PCI_FLAGS_NO_RETRY 0x01
#define PIN_PCI_FLAGS_CFG      0x40   /* 4 address-stepping clocks: configuration cycles (IDSEL resistor) */

typedef struct {
    uint8_t op, cmd, be, tag, flags;  /* be: byte enables, active high (true byte lanes: C/BE# is not scrambled) */
    uint32_t addr, data;              /* as on the AD pads (pad order with pciprobe) */
} pin_pci_entry_t;

typedef struct {
    uint8_t tag, status, retries, lat;
    uint32_t data;
} pin_pci_reply_t;

void pin_pci_entry_encode(const pin_pci_entry_t *e, uint8_t out[12]);
void pin_pci_reply_decode(const uint8_t in[8], pin_pci_reply_t *r);
const char *pin_pci_status_text(unsigned status);

/* status word (op 6, pciprobe registers 3c-3f) */
typedef struct {
    unsigned fault_code;   /* 0 none, 1 watchdog, 2 AD, 3 C/BE#, 4 FRAME#/IRDY#, 5 TRDY#/DEVSEL#/STOP# readback,
                            * 6 switched off while enabled (PA3, keep-alive, host, GNT# readback), 7 PAR readback */
    int fault;
    unsigned arb_state;    /* 0 off, 1 FW3226 granted, 2 revoking, 3 tunnel master */
    int target_busy;
    unsigned n_retries, n_writes, n_reads;   /* target counters (8 bit) */
} pin_pci_stat_t;
void pin_pci_stat_decode(uint32_t w, pin_pci_stat_t *s);
const char *pin_pci_fault_text(unsigned code);

/* ------------------------------------------------------------------ pciprobe image */

enum {
    PIN_PCI_R_TAG = 0x20,       /* 'P', 'C', HDL revision */
    PIN_PCI_R_ENTRY = 0x24,     /* 12 entry bytes, then 30 = go */
    PIN_PCI_R_GO = 0x30,        /* W: start the entry (ignored while busy); R: entries started (8 bit) */
    PIN_PCI_R_DONE = 0x31,      /* R: entries completed (8 bit) */
    PIN_PCI_R_STATE = 0x32,     /* b0 busy, b1 a go was ignored (busy) */
    PIN_PCI_R_REPLY = 0x33,     /* 8 bytes: tag, status, retries, lat, data LE */
    PIN_PCI_R_OFF = 0x3b,       /* W any: switch the layer off; R: why it was switched off (sticky since
                                 * the last enable): b0 PA3, b1 keep-alive, b2 host, b3 GNT# readback */
    PIN_PCI_R_STAT = 0x3c,      /* status word LE (latched when 3c is read) */
    PIN_PCI_R_CTL = 0x40,       /* control register now */
    PIN_PCI_R_LIVE = 0x41,      /* b0 PA3, b1 fault, b2 GNT# driven, b3 pad 124 (FX2 FLAGD in alt 1: EP8 full, expect 0), b4 pad 126, b5 keep-alive expired, b6 the image drives PAR (revision 2) */
    PIN_PCI_R_LINES = 0x42,     /* b0 FRAME# b1 IRDY# b2 TRDY# b3 DEVSEL# b4 STOP# b5 GNT#; latches 43-47 */
    PIN_PCI_R_CBE = 0x43,       /* C/BE# pads (b3:0) */
    PIN_PCI_R_AD = 0x44,        /* AD pads LE (pad order) */
    PIN_PCI_R_TCTL = 0x48,      /* W: b0 arm, b1 force trigger / stop, b2 change-only mode;
                                 * R: b0 armed, b1 post-trigger, b2 done, b3 change-only */
    PIN_PCI_R_TMASK = 0x49,     /* trigger: b0 tunnel cycle, b1 FRAME# falls, b2 fault, b3 switched off */
    PIN_PCI_R_TPOST = 0x4a,     /* u16 LE, samples after the trigger (1..512) */
    PIN_PCI_R_TEND = 0x4c,      /* u16 LE: address after the last sample */
    PIN_PCI_R_TCNT = 0x4e,      /* u16 LE: samples written since the arm (saturates at 512) */
    PIN_PCI_R_TBASE = 0x50,     /* u16 LE: first sample of the window */
    PIN_PCI_R_TTRIG = 0x52,     /* u16 LE: address of the trigger sample */
    PIN_PCI_R_PARFLIP = 0x54,   /* revision 3, test only: b0 invert the address-phase PAR, b1 the write data's
                                 * PAR, of the next entry (cleared when its reply is in) */
    PIN_PCI_R_TWIN = 0x58,      /* 6 samples x 9 bytes from TBASE */
};
#define PIN_PCI_PROBE_TAG0 0x50   /* 'P' */
#define PIN_PCI_PROBE_TAG1 0x43   /* 'C' */
#define PIN_PCI_PROBE_REV  3     /* the newest revision this host knows; 1 is still handled (no PAR); 3 adds
                                  * register 54 (PAR inversion for one entry, test only) */
#define PIN_PCI_TRACE_DEPTH 512
#define PIN_PCI_TWIN_SAMPLES 6
#define PIN_PCI_SAMPLE_BYTES 9
#define PIN_PCI_NAD 32

/* pciprobe's pad order: pin_pci_ad_pin[k] = the FPGA pin of AD pad k (pciprobe.qsf). The six
 * measured anchors sit at their bits: pad k = AD k for k = 0, 1, 15, 22, 23, 24. */
extern const uint8_t pin_pci_ad_pin[PIN_PCI_NAD];
int pin_pci_is_anchor(unsigned pad);

/* 1 if the .lint's pad lists are within pciprobe's own (fpga/pciprobe/pads.sh): allow = FX2 127,
 * 128, 130-133, the 32 AD pads, C/BE# 75/91/94/111, IRDY# 99, FRAME# 100, GNT# 125, PAR 129; od 143;
 * pull-ups on 96-100, 125, 129. 0 (and why) otherwise, also without lists. */
int pin_pci_lint_pciprobe_ok(const pin_fpkt_lint_t *l, char *why, size_t cap);
/* The same for the dv image (design 1, fpga/dv/pads.sh): pciprobe's plus FD 1-7 and 144, TRDY# 98,
 * DEVSEL# 97, STOP# 96 (the target). */
int pin_pci_lint_dv_ok(const pin_fpkt_lint_t *l, char *why, size_t cap);

/* one trace sample (9 bytes as read from the window) */
typedef struct {
    uint32_t ad;              /* pads, pad order */
    uint8_t cbe;              /* C/BE# pads */
    uint8_t frame, irdy, trdy, devsel, stop, gnt, inta, p126;   /* pin levels (1 = high); inta = pad 124, FX2 FLAGD in alt 1 */
    uint8_t ad_oe, cbe_oe, frame_oe, irdy_oe, gnt_oe;           /* we drive */
    uint8_t fault, enabled, pa3, arb_state, m_state;
    uint8_t par, par_oe;      /* revision 2: PAR (129) level, we drive it; 0 for revision 1 */
    uint16_t ts;              /* IFCLK counter: 14 bits (revision 1), 12 bits (revision 2) */
    uint16_t ts_mask;         /* 0x3fff / 0xfff */
} pin_pci_sample_t;
/* rev: the image's HDL revision (register 22): 2 moved the time stamp to bits 71:60 and put PAR in 58/59 */
void pin_pci_sample_decode(const uint8_t b[PIN_PCI_SAMPLE_BYTES], unsigned rev, pin_pci_sample_t *s);
const char *pin_pci_master_state_text(unsigned st);

/* ------------------------------------------------------------------ AD bit-order map */

/* Candidate sets: cand[k] = the AD bits pad k may be. */
typedef struct {
    uint32_t cand[PIN_PCI_NAD];
} pin_pcimap_t;

/* All bits possible, the six anchors fixed. */
void pin_pcimap_init(pin_pcimap_t *m);
/* The identity (the pads are in true order: an image built with the solved map). */
void pin_pcimap_identity(pin_pcimap_t *m);
/* Pad k is one of `bits`. Returns 0, or -1 when no candidate is left. */
int pin_pcimap_restrict(pin_pcimap_t *m, unsigned pad, uint32_t bits);
/* A value read through the pads (pad order) whose true value is known in `known` bits: removes every
 * candidate that disagrees. Returns 0, or -1 on a contradiction. */
int pin_pcimap_value(pin_pcimap_t *m, uint32_t pad_val, uint32_t true_val, uint32_t known);
/* Exclusion (a bit taken by a solved pad is no one else's; a bit with one candidate pad is that
 * pad's) until nothing changes. Returns the number of solved pads (32 = done), -1 on a contradiction. */
int pin_pcimap_propagate(pin_pcimap_t *m);
int pin_pcimap_bit_of(const pin_pcimap_t *m, unsigned pad);    /* -1 if not solved */
int pin_pcimap_pad_of(const pin_pcimap_t *m, unsigned bit);    /* -1 if not solved */
/* true value -> pad order; *ok = 0 when a set bit's pad is not known (may be NULL) */
uint32_t pin_pcimap_to_pad(const pin_pcimap_t *m, uint32_t v, int *ok);
/* pad order -> true value; *ok = 0 when a set pad's bit is not known (may be NULL) */
uint32_t pin_pcimap_from_pad(const pin_pcimap_t *m, uint32_t v, int *ok);

/* ------------------------------------------------------------------ address parity

Measured on the 500 (2026-12-17): PAR is not driven (pciprobe has no PAR pad), and the FW3226
target-aborts a cycle whose address phase has wrong parity (DEVSEL# at edge 2, then STOP# without
TRDY#), Command bit 6 off or not. The undriven PAR line keeps the level last driven on it, which is the
FW3226's PAR after its last read data phase: parity(data) ^ parity(C/BE# of that data phase). So the
host predicts PAR and makes each address phase match it:
  - configuration cycles: a filler pad, one of the measured anchors AD15 / AD22 / AD23 / AD24 (above
    AD10, so a type 0 configuration decode ignores it; IDSEL is not on them), set or cleared;
  - other cycles (fixed addresses): first a "setter" configuration read whose data has the parity
    wanted (reads of registers 00, 04, 08, ... until one fits).
A target abort is retried once with the other parity. pin_pci_par_cycle does all this around a
callback that runs one raw cycle. */

int pin_pci_parity32(uint32_t v);

typedef struct {
    int off;                   /* the image drives PAR (pciprobe revision 2): run every cycle as asked */
    int known, value;          /* the PAR level predicted for the next address phase */
    unsigned cycles, flips, retries, setters, mispredicts;
    uint32_t cfg_base;         /* set by the caller: added to setter reads (the IDSEL pad, if IDSEL is on an
                                * AD line: pin_pcidisc_cfg_base) */
    uint32_t setter_addr[2];   /* a configuration read that left PAR = 0 / 1 */
    int setter_ok[2];
} pin_pci_par_t;

/* runs one raw cycle; returns 0, or nonzero on a transport error (the PCI result is in *r) */
typedef int (*pin_pci_cycle_fn)(void *user, uint8_t cmd, uint8_t be, uint8_t flags, uint32_t addr,
                                uint32_t data, pin_pci_reply_t *r);

/* One cycle with the parity handling above (none when p->off). filler: 1 = a configuration cycle that may get a filler
 * pad, 0 = none (a setter read first if needed). *sent (may be NULL) = the address actually used on
 * the last attempt. Returns the callback's error, else 0 (r->status: the result after any retry). */
int pin_pci_par_cycle(pin_pci_par_t *p, pin_pci_cycle_fn fn, void *user, uint8_t cmd, uint8_t be, uint8_t flags,
                      uint32_t addr, uint32_t data, int filler, pin_pci_reply_t *r, uint32_t *sent);

/* ------------------------------------------------------------------ AD order discovery */

/* What the FW3226 is expected to contain: configuration space defaults from the FW322 data sheets
 * (07 T100 and 06; fields that an EEPROM may load, or that differ between them, are unknown) and a
 * few OHCI registers. Exposed for the tests and for printing. */
void pin_pcidisc_cfg_model(unsigned reg, uint32_t *value, uint32_t *known);

typedef struct {
    int mem;                  /* also the memory stage (writes: interrupt line, Command = memory
                               * enable, OHCI scratch registers, restored after) */
    int lps;                  /* also the link-power stage (needs mem): HCControl LPS on, wait for SCLK,
                               * ConfigROMhdr byte lanes, PHY register reads through PhyControl, PHY
                               * writes only to register 7 (page select, 1 then 0) and register 4
                               * (Pwr_class bit 2, toggled and restored), LPS off */
} pin_pcidisc_opts_t;

typedef struct {
    uint8_t cmd, be, flags;
    uint32_t addr, data;      /* pad order */
    int filler;               /* configuration cycle: pin_pci_par_cycle may set a filler pad (see there) */
    char what[64];            /* for the log */
} pin_pci_req_t;

typedef struct {
    pin_pcidisc_opts_t opt;
    pin_pcimap_t map;
    int stage, idx, sub;
    int idsel_pad;             /* -1: none found */
    int idsel_strapped;        /* a type 0 cycle with no AD pad high is claimed: IDSEL is not on an AD line */
    uint32_t id_data;
    uint8_t cls[PIN_PCI_NAD];  /* 0 -, 1 register number (AD2-7), 2 function (AD8-10), 3 ignored (high) */
    int r_pad[6], nr, nf;
    struct { uint32_t addr; uint8_t status; uint32_t data; } obs[96];
    int nobs;
    uint32_t sizing, saved;    /* BAR0 read after all ones; a register's value before a probe write */
    int size_bits;
    int echo_pad[2];
    uint32_t lps_set;          /* pads written to HCControlSet / HCControlClear (the candidates of AD19) */
    int lps_poll;
    int phy4;                  /* PHY register 4 as read (true byte), -1 unknown */
    int hyp_ok;                /* consistent assignments of the register-number pads */
    pin_pcimap_t guess;        /* the map completed with the pad-order guess (pciprobe.qsf), if that fits */
    uint32_t guessed;          /* AD bits taken from the guess (0: none, or no guess fits) */
    int guess_ok;
    int int_status;            /* config Status bit 3 (INTA# pending) as read; -1 when AD2/AD19 are not known (AD19 may come from the guess) */
    pin_pci_req_t last;
    char msg[512];             /* why it failed, or notes */
    char log[4096];            /* findings, one per line */
    size_t loglen;
} pin_pcidisc_t;

void pin_pcidisc_init(pin_pcidisc_t *d, const pin_pcidisc_opts_t *o);
/* 1: run *req and pass its reply to pin_pcidisc_reply(); 0: finished (see pin_pcidisc_solved);
 * -1: failed (d->msg). */
int pin_pcidisc_next(pin_pcidisc_t *d, pin_pci_req_t *req);
void pin_pcidisc_reply(pin_pcidisc_t *d, unsigned status, uint32_t data);
/* the address bits every configuration cycle needs (the IDSEL pad, or 0 when IDSEL is strapped) */
uint32_t pin_pcidisc_cfg_base(const pin_pcidisc_t *d);
/* number of pads solved (32 = the whole map) */
int pin_pcidisc_solved(const pin_pcidisc_t *d);
/* qsf lines for marvin700_pins.qsf ("set_location_assignment PIN_n -to pci_ad[b]"). Solved bits as
 * plain lines; bits left open as a comment with their candidate pins, followed by the assignment from
 * the guess when one fits (d->guess_ok) and a "GUESS" comment. The guess is pciprobe's pad order
 * (the bundle order of the board photos): bits that only the link-powered steps can tell apart
 * (AD17/21 and AD18/19 have the same value in every register readable before LPS) take it. */
size_t pin_pcidisc_qsf(const pin_pcidisc_t *d, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* PIN_PCI_H */
