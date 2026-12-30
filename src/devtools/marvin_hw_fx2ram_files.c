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

/* Developer tool only: the vendor's C2 EEPROM images and Intel HEX files (MarvinFpgaTool fw-load
 * --ihx, ee-dump; marvin_hw_fx2ram_files.h). The app loads the firmware embedded
 * in the core (marvin_hw_fx2fw_embedded). */

#include "marvin_hw_fx2ram_files.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static void set_why(char *why, size_t whylen, const char *fmt, ...)
{
    if (!why || !whylen)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, whylen, fmt, ap);
    va_end(ap);
}

marvin_hw_fx2ram_err_t marvin_hw_fx2ram_parse_c2(const uint8_t *buf, size_t len, uint16_t code_end,
                                                 marvin_hw_fx2ram_image_t *img, char *why, size_t whylen)
{
    if (!buf || !img)
        return MARVIN_HW_FX2RAM_ERR_ARG;
    marvin_hw_fx2ram_image_clear(img);
    if (len < 8 || buf[0] != 0xC2) {
        set_why(why, whylen, "not a C2 EEPROM image (first byte %02x)", len ? buf[0] : 0);
        return MARVIN_HW_FX2RAM_ERR_PARSE;
    }
    img->is_c2 = 1;
    img->vid = (uint16_t)(buf[1] | buf[2] << 8);
    img->pid = (uint16_t)(buf[3] | buf[4] << 8);
    img->did = (uint16_t)(buf[5] | buf[6] << 8);
    img->config = buf[7];
    size_t p = 8;
    for (;;) {
        if (p + 4 > len) {
            set_why(why, whylen, "record header at 0x%zx runs past the end (no last record)", p);
            return MARVIN_HW_FX2RAM_ERR_PARSE;
        }
        unsigned lenf = (unsigned)buf[p] << 8 | buf[p + 1];
        unsigned n = lenf & 0x3FF;
        int last = (lenf & 0x8000) != 0;
        uint32_t addr = (uint32_t)buf[p + 2] << 8 | buf[p + 3];
        if (lenf & 0x7C00) {
            set_why(why, whylen, "record at 0x%zx: reserved length bits set (%04x)", p, lenf);
            return MARVIN_HW_FX2RAM_ERR_PARSE;
        }
        if (p + 4 + n > len) {
            set_why(why, whylen, "record at 0x%zx (%u bytes to %04x) runs past the end", p, n, (unsigned)addr);
            return MARVIN_HW_FX2RAM_ERR_PARSE;
        }
        const uint8_t *d = buf + p + 4;
        if (last) {
            if (addr != MARVIN_HW_FX2RAM_CPUCS || n != 1 || (d[0] & 0xFE)) {
                set_why(why, whylen, "last record at 0x%zx is not the CPUCS write (%u bytes to %04x)", p, n,
                        (unsigned)addr);
                return MARVIN_HW_FX2RAM_ERR_PARSE;
            }
            img->has_cpucs = 1;
            img->cpucs_value = d[0];
            break;
        }
        if (n == 0 || marvin_hw_fx2ram_range_ok(code_end, addr, n) != 0) {
            set_why(why, whylen, "record at 0x%zx: %u bytes to %04x, outside the RAM", p, n, (unsigned)addr);
            return MARVIN_HW_FX2RAM_ERR_PARSE;
        }
        for (unsigned k = 0; k < n; k++) {
            if (img->used[addr + k]) {
                set_why(why, whylen, "record at 0x%zx overlaps an earlier one at %04x", p, (unsigned)(addr + k));
                return MARVIN_HW_FX2RAM_ERR_PARSE;
            }
            img->used[addr + k] = 1;
            img->mem[addr + k] = d[k];
        }
        img->nrecords++;
        p += 4 + n;
    }
    if (!img->nrecords) {
        set_why(why, whylen, "no data records");
        return MARVIN_HW_FX2RAM_ERR_PARSE;
    }
    return MARVIN_HW_FX2RAM_OK;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

marvin_hw_fx2ram_err_t marvin_hw_fx2ram_parse_ihx(const char *text, size_t len, uint16_t code_end,
                                                  marvin_hw_fx2ram_image_t *img, char *why, size_t whylen)
{
    if (!text || !img)
        return MARVIN_HW_FX2RAM_ERR_ARG;
    marvin_hw_fx2ram_image_clear(img);
    size_t p = 0;
    unsigned line = 0;
    int eof = 0;
    while (p < len && !eof) {
        /* skip line ends and blanks */
        while (p < len && (text[p] == '\r' || text[p] == '\n' || text[p] == ' ' || text[p] == '\t'))
            p++;
        if (p >= len)
            break;
        line++;
        if (text[p] != ':') {
            set_why(why, whylen, "line %u: not Intel HEX (starts with byte %02x)", line, (unsigned char)text[p]);
            return MARVIN_HW_FX2RAM_ERR_PARSE;
        }
        p++;
        uint8_t rec[5 + 255];
        unsigned nb = 0, need = 5;
        while (nb < need) {
            if (p + 2 > len) {
                set_why(why, whylen, "line %u: truncated", line);
                return MARVIN_HW_FX2RAM_ERR_PARSE;
            }
            int h = hexval(text[p]), l = hexval(text[p + 1]);
            if (h < 0 || l < 0) {
                set_why(why, whylen, "line %u: not a hex digit", line);
                return MARVIN_HW_FX2RAM_ERR_PARSE;
            }
            rec[nb++] = (uint8_t)(h << 4 | l);
            p += 2;
            if (nb == 1)
                need = 5u + rec[0];
        }
        if (p < len && text[p] != '\r' && text[p] != '\n') {
            set_why(why, whylen, "line %u: longer than its byte count says", line);
            return MARVIN_HW_FX2RAM_ERR_PARSE;
        }
        uint8_t sum = 0;
        for (unsigned k = 0; k < nb; k++)
            sum = (uint8_t)(sum + rec[k]);
        if (sum != 0) {
            set_why(why, whylen, "line %u: checksum error", line);
            return MARVIN_HW_FX2RAM_ERR_PARSE;
        }
        unsigned n = rec[0], type = rec[3];
        uint32_t addr = (uint32_t)rec[1] << 8 | rec[2];
        const uint8_t *d = rec + 4;
        switch (type) {
        case 0x00:
            if (n == 0)
                break;
            if (marvin_hw_fx2ram_range_ok(code_end, addr, n) != 0) {
                set_why(why, whylen, "line %u: %u bytes to %04x, outside the RAM (0000-%04x, e000-e1ff)", line, n,
                        (unsigned)addr, code_end - 1u);
                return MARVIN_HW_FX2RAM_ERR_PARSE;
            }
            for (unsigned k = 0; k < n; k++) {
                if (img->used[addr + k] && img->mem[addr + k] != d[k]) {
                    set_why(why, whylen, "line %u: %04x written twice with different values", line,
                            (unsigned)(addr + k));
                    return MARVIN_HW_FX2RAM_ERR_PARSE;
                }
                img->used[addr + k] = 1;
                img->mem[addr + k] = d[k];
            }
            img->nrecords++;
            break;
        case 0x01:
            eof = 1;
            break;
        case 0x02:
        case 0x04:
            if (n != 2 || d[0] || d[1]) {
                set_why(why, whylen, "line %u: extended address record with a non-zero base", line);
                return MARVIN_HW_FX2RAM_ERR_PARSE;
            }
            break;
        case 0x03:
        case 0x05:
            break;
        default:
            set_why(why, whylen, "line %u: unknown record type %02x", line, type);
            return MARVIN_HW_FX2RAM_ERR_PARSE;
        }
    }
    if (!eof) {
        set_why(why, whylen, "no end-of-file record");
        return MARVIN_HW_FX2RAM_ERR_PARSE;
    }
    if (!img->nrecords) {
        set_why(why, whylen, "no data");
        return MARVIN_HW_FX2RAM_ERR_PARSE;
    }
    return MARVIN_HW_FX2RAM_OK;
}

const uint16_t marvin_hw_fx2ram_vendor_volatile[] = { 0x007D, 0x0121 };
const unsigned marvin_hw_fx2ram_vendor_volatile_count = 2;

const char *marvin_hw_fx2ram_eeprom_name(uint16_t pid)
{
    switch (pid) {
    case 0x0212: return "ee700.bin";
    case 0x0213: return "ee500.bin";
    case 0x0223: return "ee510.bin";   /* first dump 2026-12-19 (round 13): code = the 500's; PID, GUID, serial differ */
    case 0x0224: return "ee710.bin";   /* none yet: make it with ee-dump (its op-80 code is checked against
                                        * ee700.bin first); the 710 = a 700 on another board layout (owner) */
    default: return NULL;
    }
}
