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

/* The lines the SAA7113 marks V = 0, for the synthetic BT.656 streams: from the chip's register 0x10
 * (OFTS, VRLN), not from the host's row geometry, so that a geometry that does not fit the chip fails the
 * tests. test_saa7113_regs checks that the core writes the values assumed here. Data sheet tables 9 and 10; PAL OFTS = 00 and NTSC OFTS = 01 with both VRLN measured
 * (docs/reference/fpga-acap.md, "Line numbering"). The acap image sends video on these lines only. */

#ifndef SAA7113_VWIN_H
#define SAA7113_VWIN_H

/* register 0x10 as the core sets it */
#define SAA_VWIN_REG10_PAL 0x00    /* OFTS = 00: ITU-R BT.656 */
#define SAA_VWIN_REG10_NTSC 0x48   /* OFTS = 01: V from VREF; VRLN = 1: the long one, 242 lines */

typedef struct {
    unsigned first[2], last[2];   /* per F: line in field (0 = the line whose EAV changes F) */
} saa_vwin_t;

static inline saa_vwin_t saa_vwin(int ntsc)
{
    /* PAL: lines 23-310, 336-623; F changes on lines 1 and 313 */
    static const saa_vwin_t pal = { { 23 - 1, 336 - 313 }, { 310 - 1, 623 - 313 } };
    /* NTSC, VRLN = 1: lines 21-262, 284-525; F changes on lines 4 and 266 */
    static const saa_vwin_t n1 = { { 21 - 4, 284 - 266 }, { 262 - 4, 525 - 266 } };
    /* NTSC, VRLN = 0: lines 22-261, 285-524: line 262, a row of the picture, comes without video */
    static const saa_vwin_t n0 = { { 22 - 4, 285 - 266 }, { 261 - 4, 524 - 266 } };
    return !ntsc ? pal : (SAA_VWIN_REG10_NTSC & 0x08) ? n1 : n0;
}

static inline int saa_vwin_active(const saa_vwin_t *w, unsigned F, unsigned li)
{
    return li >= w->first[F] && li <= w->last[F];
}

#endif
