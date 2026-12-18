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

/* A minimal stand-in for the vendor FPGA image as the vendor transport sees it: it takes the
 * EP 0x02 messages (emu_write) and answers on EP 0x84 (emu_read): register and vendor-register read
 * replies, AT xferStatus writebacks, a camera node 0xffc0 that answers quadlet reads / locks and
 * FCP commands. Not a model of the hardware, just enough to drive every vendor code path; it also
 * hashes everything written to EP 0x02, so a test can check the vendor transport sends exactly
 * the bytes it sent before the transport split. */

#ifndef P1394_VENDOR_EMU_H
#define P1394_VENDOR_EMU_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t in[65536];        /* EP 0x84 bytes not yet read */
    size_t in_len;
    uint32_t regs[0x1000 / 4];
    uint8_t ram[0x2000];      /* device RAM 0x0000..0x1fff (descriptors, config ROM) */
    uint8_t phy[16];
    int root;                 /* NodeID root bit; set by a PHY register 1 write with RHB */
    int int_bus_reset;        /* IntEvent busReset */
    unsigned gen;
    uint64_t hash;            /* FNV-1a 64 of every byte written to EP 0x02 */
    unsigned long writes, bytes;
    unsigned long reg_reads, at_packets;
} p1394_vendor_emu_t;

void emu_init(p1394_vendor_emu_t *e);
void emu_write(p1394_vendor_emu_t *e, const uint8_t *msg, size_t len);
size_t emu_read(p1394_vendor_emu_t *e, uint8_t *buf, size_t cap);

#endif
