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

/* The pciprobe bring-up image (fpga/pciprobe/README.md), USB side: the PCI tunnel over the I2C
 * registers at 0xf0, and the session rules of docs/handoff/phase1-pci.md section 9:
 *   begin: image check (design e, tag 'PC'), streams off, layer off and unfaulted, then alt 1
 *          (the FX2 releases PRST# only there), wait Trhfa, enable the layer (control b0);
 *   end:   layer off (control 0, and the image's "off" register), alt 3, check.
 * Leaving alt 1 resets the FW3226 (PRST#), so a session's PCI state lasts only until end. The
 * image also switches the layer off by itself on FX2 PA3 high and after 2.2 s without I2C access. */

#ifndef PINNACLE_PCIPROBE_H
#define PINNACLE_PCIPROBE_H

#include "../engine/pin_pci.h"
#include "pinnacle_fpkt.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PINNACLE_PCIPROBE_TRHFA_MS 1200   /* PCI 2.2 Trhfa = 2^25 clocks (1.1 s at 30 MHz) after PRST# */

typedef struct {
    pinnacle_fpkt_t *f;
    uint8_t tag;            /* entry tags, echoed in replies */
    int in_alt1;            /* begin selected alt 1 */
    int enabled;            /* begin enabled the layer */
    unsigned entries;       /* entries run */
    unsigned rev;           /* the image's HDL revision (register 22), set by begin; 2+ drives PAR */
} pinnacle_pciprobe_t;

/* register 22: pciprobe's HDL revision (0 if the read fails). Revision 2 drives PAR (pad 129). */
unsigned pinnacle_pciprobe_rev(pinnacle_fpkt_t *f);

/* 0 if the running image (f, attached) is pciprobe with the revision this host knows; else why. */
int pinnacle_pciprobe_check(pinnacle_fpkt_t *f, char *why, size_t cap);

/* One tunnel entry over I2C (e->tag is set here). Fails (PINNACLE_ERR_USB_TRANSFER) when the reply
 * does not come, the tag does not match, or the image counted more than one start (a retried I2C
 * write). */
pinnacle_status_t pinnacle_pciprobe_entry(pinnacle_pciprobe_t *p, pin_pci_entry_t *e, pin_pci_reply_t *r);
pinnacle_status_t pinnacle_pciprobe_cycle(pinnacle_pciprobe_t *p, uint8_t cmd, uint8_t be, uint8_t flags,
                                          uint32_t addr, uint32_t data, pin_pci_reply_t *r);
/* control register (op 3) */
pinnacle_status_t pinnacle_pciprobe_ctl(pinnacle_pciprobe_t *p, uint8_t ctl);

typedef struct {
    uint32_t stat;          /* status word */
    uint8_t ctl, live, off_why, lines, cbe;
    uint32_t ad;            /* AD pads now (pad order) */
    uint8_t state, gocnt, donecnt;
    uint8_t tctl;
} pinnacle_pciprobe_state_t;
pinnacle_status_t pinnacle_pciprobe_read_state(pinnacle_pciprobe_t *p, pinnacle_pciprobe_state_t *s);

/* The session (header comment). begin fails without touching the alt setting when a check fails;
 * when it fails after selecting alt 1 it ends the session itself. trhfa_ms 0 = the default. */
pinnacle_status_t pinnacle_pciprobe_begin(pinnacle_pciprobe_t *p, pinnacle_fpkt_t *f, unsigned trhfa_ms,
                                          char *why, size_t cap);
/* Always safe to call (also after a failed begin); returns the first error. */
pinnacle_status_t pinnacle_pciprobe_end(pinnacle_pciprobe_t *p);

/* Switches the layer off through the image's "off" register (no tunnel needed), then control 0. */
pinnacle_status_t pinnacle_pciprobe_off(pinnacle_fpkt_t *f);

/* Trace: arm (mask: trigger sources, post: samples after the trigger, change: change-only mode) */
pinnacle_status_t pinnacle_pciprobe_trace_arm(pinnacle_pciprobe_t *p, uint8_t mask, unsigned post, int change);
/* Stops a capture that is still running, reads the valid samples (oldest first) into s (up to max),
 * *n = count, *trig = index of the trigger sample in s (-1 if none). */
pinnacle_status_t pinnacle_pciprobe_trace_read(pinnacle_pciprobe_t *p, pin_pci_sample_t *s, unsigned max,
                                               unsigned *n, int *trig);

#ifdef __cplusplus
}
#endif

#endif /* PINNACLE_PCIPROBE_H */
