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

/* The PCI tunnel of our own FPGA images, host side, hardware-free (docs/reference/fpga-dv.md): the
 * tunnel entry / reply types and codes (the core's p1394_transport_tunnel uses them; it encodes the
 * entries itself) and the dv image's pad lint rule. The PCI bring-up tooling that lived here (the
 * pciprobe image's register map and trace decoder, the AD bit-order solver and discovery, the
 * parity-matching cycle executor) was removed on 2026-12-20 with the pciprobe image; git history has
 * it, the findings are in docs/reference/fpga-dv.md. */

#ifndef MARVIN_PCI_H
#define MARVIN_PCI_H

#include "marvin_fpkt.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ tunnel entries / replies */

enum {   /* entry op (byte 0) */
    MARVIN_PCI_OP_CYCLE = 1,  /* one PCI cycle */
    MARVIN_PCI_OP_DELAY = 2,  /* data = IFCLK cycles */
    MARVIN_PCI_OP_CTL = 3,    /* control register = data */
    MARVIN_PCI_OP_RAM_WR = 4,
    MARVIN_PCI_OP_RAM_RD = 5,
    MARVIN_PCI_OP_STATUS = 6,  /* reply data = status word */
};
enum {   /* PCI commands (C/BE# in the address phase) */
    MARVIN_PCI_CMD_IO_RD = 0x2,
    MARVIN_PCI_CMD_IO_WR = 0x3,
    MARVIN_PCI_CMD_MEM_RD = 0x6,
    MARVIN_PCI_CMD_MEM_WR = 0x7,
    MARVIN_PCI_CMD_CFG_RD = 0xA,
    MARVIN_PCI_CMD_CFG_WR = 0xB,
};
enum {   /* control register bits (op 3) */
    MARVIN_PCI_CTL_ENABLE = 0x01,
    MARVIN_PCI_CTL_PARK = 0x02,
    MARVIN_PCI_CTL_TARGET = 0x04,
    MARVIN_PCI_CTL_CLEAR_FAULT = 0x08,
    MARVIN_PCI_CTL_NO_READBACK = 0x10,  /* debug only */
};
enum {   /* reply status */
    MARVIN_PCI_ST_OK = 0,
    MARVIN_PCI_ST_MABORT = 1,
    MARVIN_PCI_ST_TABORT = 2,
    MARVIN_PCI_ST_RETRY = 3,
    MARVIN_PCI_ST_FAULT = 4,   /* watchdog, or the layer faulted / was switched off during the cycle */
    MARVIN_PCI_ST_REFUSED = 5, /* layer off or faulted */
    MARVIN_PCI_ST_BADOP = 6,
    MARVIN_PCI_ST_NOGRANT = 7,  /* dv image: bus not granted within GNT_CLKS (~2.2 ms), nothing driven, no fault */
};
#define MARVIN_PCI_FLAGS_NO_RETRY 0x01
#define MARVIN_PCI_FLAGS_CFG   0x40   /* 4 address-stepping clocks: configuration cycles (IDSEL resistor) */

typedef struct {
    uint8_t op, cmd, be, tag, flags;  /* be: byte enables, active high (true byte lanes: C/BE# is not scrambled) */
    uint32_t addr, data;              /* as on the AD pads */
} marvin_pci_entry_t;

typedef struct {
    uint8_t tag, status, retries, lat;
    uint32_t data;
} marvin_pci_reply_t;

const char *marvin_pci_status_text(unsigned status);

/* ------------------------------------------------------------------ dv image pad lint */

/* 1 if the .lint's pad lists are within the dv image's own (design 1, fpga/dv/pads.sh): allow = FD
 * 1-7 and 144, FX2 127, 128, 130-133, the 32 AD pads, C/BE# 75/91/94/111, FRAME# 100, IRDY# 99,
 * TRDY# 98, DEVSEL# 97, STOP# 96, GNT# 125, PAR 129; od 143; pull-ups on 96-100, 125, 129. 0 (and
 * why) otherwise, also without lists. */
int marvin_pci_lint_dv_ok(const marvin_fpkt_lint_t *l, char *why, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_PCI_H */
