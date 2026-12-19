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

#include "pinnacle_fx2ram.h"

#include "pin_log.h"
#include "pinnacle_cfg.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

const char *pinnacle_fx2ram_strerror(pinnacle_fx2ram_err_t e)
{
    switch (e) {
    case PINNACLE_FX2RAM_OK: return "ok";
    case PINNACLE_FX2RAM_ERR_ARG: return "bad argument";
    case PINNACLE_FX2RAM_ERR_RANGE: return "address outside the FX2's host-reachable RAM";
    case PINNACLE_FX2RAM_ERR_ALIGN: return "RAM read from an odd address";
    case PINNACLE_FX2RAM_ERR_NOT_HELD: return "the 8051 is not held in reset (CPUCS = 1 first)";
    case PINNACLE_FX2RAM_ERR_IO: return "a 0xA0 control transfer failed";
    case PINNACLE_FX2RAM_ERR_PARSE: return "malformed image file";
    case PINNACLE_FX2RAM_ERR_MISMATCH: return "RAM differs from the image";
    case PINNACLE_FX2RAM_ERR_NO_ANSWER: return "the firmware does not answer the f8 version op";
    case PINNACLE_FX2RAM_ERR_BUSY: return "another FX2 RAM operation is running in this process";
    }
    return "unknown error";
}

static void set_why(char *why, size_t whylen, const char *fmt, ...)
{
    if (!why || !whylen)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, whylen, fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------ images */

pinnacle_fx2ram_image_t *pinnacle_fx2ram_image_new(void)
{
    return calloc(1, sizeof(pinnacle_fx2ram_image_t));
}

void pinnacle_fx2ram_image_clear(pinnacle_fx2ram_image_t *img)
{
    if (img)
        memset(img, 0, sizeof(*img));
}

int pinnacle_fx2ram_range_ok(uint16_t code_end, uint32_t addr, uint32_t len)
{
    if (len == 0 || code_end == 0 || code_end > PINNACLE_FX2RAM_CODE_END_LP)
        return -1;
    uint32_t end = addr + len;
    if (end <= code_end)
        return 0;
    if (addr >= PINNACLE_FX2RAM_SCRATCH_LO && end <= PINNACLE_FX2RAM_SCRATCH_END)
        return 0;
    return -1;
}

pinnacle_fx2ram_err_t pinnacle_fx2ram_parse_c2(const uint8_t *buf, size_t len, uint16_t code_end,
                                               pinnacle_fx2ram_image_t *img, char *why, size_t whylen)
{
    if (!buf || !img)
        return PINNACLE_FX2RAM_ERR_ARG;
    pinnacle_fx2ram_image_clear(img);
    if (len < 8 || buf[0] != 0xC2) {
        set_why(why, whylen, "not a C2 EEPROM image (first byte %02x)", len ? buf[0] : 0);
        return PINNACLE_FX2RAM_ERR_PARSE;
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
            return PINNACLE_FX2RAM_ERR_PARSE;
        }
        unsigned lenf = (unsigned)buf[p] << 8 | buf[p + 1];
        unsigned n = lenf & 0x3FF;
        int last = (lenf & 0x8000) != 0;
        uint32_t addr = (uint32_t)buf[p + 2] << 8 | buf[p + 3];
        if (lenf & 0x7C00) {
            set_why(why, whylen, "record at 0x%zx: reserved length bits set (%04x)", p, lenf);
            return PINNACLE_FX2RAM_ERR_PARSE;
        }
        if (p + 4 + n > len) {
            set_why(why, whylen, "record at 0x%zx (%u bytes to %04x) runs past the end", p, n, (unsigned)addr);
            return PINNACLE_FX2RAM_ERR_PARSE;
        }
        const uint8_t *d = buf + p + 4;
        if (last) {
            if (addr != PINNACLE_FX2RAM_CPUCS || n != 1 || (d[0] & 0xFE)) {
                set_why(why, whylen, "last record at 0x%zx is not the CPUCS write (%u bytes to %04x)", p, n,
                        (unsigned)addr);
                return PINNACLE_FX2RAM_ERR_PARSE;
            }
            img->has_cpucs = 1;
            img->cpucs_value = d[0];
            break;
        }
        if (n == 0 || pinnacle_fx2ram_range_ok(code_end, addr, n) != 0) {
            set_why(why, whylen, "record at 0x%zx: %u bytes to %04x, outside the RAM", p, n, (unsigned)addr);
            return PINNACLE_FX2RAM_ERR_PARSE;
        }
        for (unsigned k = 0; k < n; k++) {
            if (img->used[addr + k]) {
                set_why(why, whylen, "record at 0x%zx overlaps an earlier one at %04x", p, (unsigned)(addr + k));
                return PINNACLE_FX2RAM_ERR_PARSE;
            }
            img->used[addr + k] = 1;
            img->mem[addr + k] = d[k];
        }
        img->nrecords++;
        p += 4 + n;
    }
    if (!img->nrecords) {
        set_why(why, whylen, "no data records");
        return PINNACLE_FX2RAM_ERR_PARSE;
    }
    return PINNACLE_FX2RAM_OK;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

pinnacle_fx2ram_err_t pinnacle_fx2ram_parse_ihx(const char *text, size_t len, uint16_t code_end,
                                                pinnacle_fx2ram_image_t *img, char *why, size_t whylen)
{
    if (!text || !img)
        return PINNACLE_FX2RAM_ERR_ARG;
    pinnacle_fx2ram_image_clear(img);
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
            return PINNACLE_FX2RAM_ERR_PARSE;
        }
        p++;
        uint8_t rec[5 + 255];
        unsigned nb = 0, need = 5;
        while (nb < need) {
            if (p + 2 > len) {
                set_why(why, whylen, "line %u: truncated", line);
                return PINNACLE_FX2RAM_ERR_PARSE;
            }
            int h = hexval(text[p]), l = hexval(text[p + 1]);
            if (h < 0 || l < 0) {
                set_why(why, whylen, "line %u: not a hex digit", line);
                return PINNACLE_FX2RAM_ERR_PARSE;
            }
            rec[nb++] = (uint8_t)(h << 4 | l);
            p += 2;
            if (nb == 1)
                need = 5u + rec[0];
        }
        if (p < len && text[p] != '\r' && text[p] != '\n') {
            set_why(why, whylen, "line %u: longer than its byte count says", line);
            return PINNACLE_FX2RAM_ERR_PARSE;
        }
        uint8_t sum = 0;
        for (unsigned k = 0; k < nb; k++)
            sum = (uint8_t)(sum + rec[k]);
        if (sum != 0) {
            set_why(why, whylen, "line %u: checksum error", line);
            return PINNACLE_FX2RAM_ERR_PARSE;
        }
        unsigned n = rec[0], type = rec[3];
        uint32_t addr = (uint32_t)rec[1] << 8 | rec[2];
        const uint8_t *d = rec + 4;
        switch (type) {
        case 0x00:
            if (n == 0)
                break;
            if (pinnacle_fx2ram_range_ok(code_end, addr, n) != 0) {
                set_why(why, whylen, "line %u: %u bytes to %04x, outside the RAM (0000-%04x, e000-e1ff)", line, n,
                        (unsigned)addr, code_end - 1u);
                return PINNACLE_FX2RAM_ERR_PARSE;
            }
            for (unsigned k = 0; k < n; k++) {
                if (img->used[addr + k] && img->mem[addr + k] != d[k]) {
                    set_why(why, whylen, "line %u: %04x written twice with different values", line,
                            (unsigned)(addr + k));
                    return PINNACLE_FX2RAM_ERR_PARSE;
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
                return PINNACLE_FX2RAM_ERR_PARSE;
            }
            break;
        case 0x03:
        case 0x05:
            break;
        default:
            set_why(why, whylen, "line %u: unknown record type %02x", line, type);
            return PINNACLE_FX2RAM_ERR_PARSE;
        }
    }
    if (!eof) {
        set_why(why, whylen, "no end-of-file record");
        return PINNACLE_FX2RAM_ERR_PARSE;
    }
    if (!img->nrecords) {
        set_why(why, whylen, "no data");
        return PINNACLE_FX2RAM_ERR_PARSE;
    }
    return PINNACLE_FX2RAM_OK;
}

void pinnacle_fx2ram_extent(const pinnacle_fx2ram_image_t *img, uint32_t lo, uint32_t hi,
                            uint32_t *first, uint32_t *end)
{
    *first = *end = 0;
    if (hi > 0x10000)
        hi = 0x10000;
    int any = 0;
    for (uint32_t a = lo; a < hi; a++) {
        if (img->used[a]) {
            if (!any)
                *first = a;
            any = 1;
            *end = a + 1;
        }
    }
}

static int is_split(uint32_t a)
{
    return a == PINNACLE_FX2RAM_CODE_END_FX2 || a == PINNACLE_FX2RAM_CODE_END_LP ||
           a == PINNACLE_FX2RAM_SCRATCH_LO || a == PINNACLE_FX2RAM_SCRATCH_END;
}

int pinnacle_fx2ram_next_segment(const pinnacle_fx2ram_image_t *img, uint32_t *pos,
                                 uint16_t *addr, uint32_t *len)
{
    uint32_t a = *pos;
    while (a < 0x10000 && !img->used[a])
        a++;
    if (a >= 0x10000) {
        *pos = 0x10000;
        return 0;
    }
    uint32_t e = a + 1;
    while (e < 0x10000 && img->used[e] && !is_split(e))
        e++;
    *addr = (uint16_t)a;
    *len = e - a;
    *pos = e;
    return 1;
}

int pinnacle_fx2ram_chunk(uint32_t addr, uint32_t len, unsigned chunk, unsigned i,
                          uint16_t *caddr, uint16_t *clen)
{
    if (chunk < 2 || chunk > PINNACLE_FX2RAM_CHUNK_MAX || (chunk & 1))
        return -1;
    uint32_t off = (uint32_t)i * chunk;
    if (off >= len)
        return -1;
    uint32_t left = len - off;
    *caddr = (uint16_t)(addr + off);
    *clen = (uint16_t)(left < chunk ? left : chunk);
    return 0;
}

const uint16_t pinnacle_fx2ram_vendor_volatile[] = { 0x007D, 0x0121 };
const unsigned pinnacle_fx2ram_vendor_volatile_count = 2;

const char *pinnacle_fx2ram_eeprom_name(uint16_t pid)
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

pinnacle_fx2ram_err_t pinnacle_fx2ram_compare(const pinnacle_fx2ram_image_t *img, uint16_t base,
                                              const uint8_t *dump, uint32_t dump_len,
                                              const uint16_t *ignore, unsigned n_ignore,
                                              pinnacle_fx2ram_diff_t *diffs, unsigned max_diffs,
                                              pinnacle_fx2ram_cmp_t *out)
{
    pinnacle_fx2ram_cmp_t c;
    memset(&c, 0, sizeof(c));
    if (!img || (!dump && dump_len)) {
        if (out)
            *out = c;
        return PINNACLE_FX2RAM_ERR_ARG;
    }
    uint32_t end = (uint32_t)base + dump_len;
    for (uint32_t a = 0; a < 0x10000; a++) {
        if (!img->used[a])
            continue;
        if (a < base || a >= end) {
            c.missing++;
            continue;
        }
        c.compared++;
        uint8_t got = dump[a - base];
        if (got == img->mem[a])
            continue;
        int exp = 0;
        for (unsigned k = 0; k < n_ignore; k++)
            if (ignore[k] == a)
                exp = 1;
        c.mismatches++;
        if (!exp)
            c.unexpected++;
        if (diffs && c.ndiffs < max_diffs) {
            diffs[c.ndiffs].addr = (uint16_t)a;
            diffs[c.ndiffs].want = img->mem[a];
            diffs[c.ndiffs].got = got;
            diffs[c.ndiffs].expected = exp;
            c.ndiffs++;
        }
    }
    if (out)
        *out = c;
    return (c.compared && !c.unexpected) ? PINNACLE_FX2RAM_OK : PINNACLE_FX2RAM_ERR_MISMATCH;
}

/* ------------------------------------------------------------------ session */

/* Process-wide: at most one session holds an 8051 at a time (two would mean two pieces of
 * code driving 0xA0 at once; the device glue also has only one USB handle per unit). */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_busy;

static void do_sleep(pinnacle_fx2ram_t *s, unsigned ms)
{
    if (!ms)
        return;
    if (s->io.sleep_ms) {
        s->io.sleep_ms(s->io.user, ms);
        return;
    }
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

void pinnacle_fx2ram_init(pinnacle_fx2ram_t *s, const pinnacle_fx2ram_io_t *io, uint16_t code_end)
{
    memset(s, 0, sizeof(*s));
    if (io)
        s->io = *io;
    s->code_end = code_end;
    s->chunk = PINNACLE_FX2RAM_CHUNK;
    s->settle_ms = PINNACLE_FX2RAM_SETTLE_MS;
    s->version_tries = 5;
}

static pinnacle_fx2ram_err_t cpucs_write(pinnacle_fx2ram_t *s, uint8_t v)
{
    /* the one place a transfer to 0xE600 is made: one byte, value 0 or 1 */
    if (v > 1)
        return PINNACLE_FX2RAM_ERR_ARG;
    int rc = s->io.ctrl_out(s->io.user, PINNACLE_FX2RAM_CPUCS, &v, 1);
    do_sleep(s, s->settle_ms);
    return rc ? PINNACLE_FX2RAM_ERR_IO : PINNACLE_FX2RAM_OK;
}

pinnacle_fx2ram_err_t pinnacle_fx2ram_hold(pinnacle_fx2ram_t *s)
{
    if (!s || !s->io.ctrl_out || !s->io.ctrl_in)
        return PINNACLE_FX2RAM_ERR_ARG;
    if (!s->in_use) {
        pthread_mutex_lock(&g_mu);
        int busy = g_busy;
        if (!busy)
            g_busy = 1;
        pthread_mutex_unlock(&g_mu);
        if (busy)
            return PINNACLE_FX2RAM_ERR_BUSY;
        s->in_use = 1;
    }
    s->held = 1; /* even if the write fails: it may have landed; only release clears it */
    pinnacle_fx2ram_err_t e = cpucs_write(s, 1);
    if (e)
        pin_logf(PIN_LOG_ERROR, "fx2ram: CPUCS = 1 failed\n");
    else
        pin_logf(PIN_LOG_DEBUG, "fx2ram: 8051 held in reset\n");
    return e;
}

pinnacle_fx2ram_err_t pinnacle_fx2ram_release(pinnacle_fx2ram_t *s)
{
    if (!s || !s->io.ctrl_out)
        return PINNACLE_FX2RAM_ERR_ARG;
    if (!s->held)
        return PINNACLE_FX2RAM_ERR_NOT_HELD;
    pinnacle_fx2ram_err_t e = cpucs_write(s, 0);
    if (e) {
        /* the 8051 may still be held: keep `held`, so the caller can retry the release (and RAM
         * access stays allowed). The process lock is dropped all the same: a unit that no
         * longer answers must not block every later session in this process. */
        if (s->in_use) {
            pthread_mutex_lock(&g_mu);
            g_busy = 0;
            pthread_mutex_unlock(&g_mu);
            s->in_use = 0;
        }
        pin_logf(PIN_LOG_ERROR, "fx2ram: CPUCS = 0 failed (8051 may still be held)\n");
        return e;
    }
    s->held = 0;
    if (s->in_use) {
        pthread_mutex_lock(&g_mu);
        g_busy = 0;
        pthread_mutex_unlock(&g_mu);
        s->in_use = 0;
    }
    if (e)
        pin_logf(PIN_LOG_ERROR, "fx2ram: CPUCS = 0 failed\n");
    else
        pin_logf(PIN_LOG_DEBUG, "fx2ram: 8051 released\n");
    return e;
}

static pinnacle_fx2ram_err_t check_access(pinnacle_fx2ram_t *s, uint32_t addr, uint32_t len)
{
    if (!s->held)
        return PINNACLE_FX2RAM_ERR_NOT_HELD;
    if (s->chunk < 2 || s->chunk > PINNACLE_FX2RAM_CHUNK_MAX || (s->chunk & 1))
        return PINNACLE_FX2RAM_ERR_ARG;
    if (pinnacle_fx2ram_range_ok(s->code_end, addr, len) != 0)
        return PINNACLE_FX2RAM_ERR_RANGE;
    return PINNACLE_FX2RAM_OK;
}

pinnacle_fx2ram_err_t pinnacle_fx2ram_read(pinnacle_fx2ram_t *s, uint16_t addr, uint8_t *buf, uint32_t len)
{
    if (!s || !buf || !len)
        return PINNACLE_FX2RAM_ERR_ARG;
    pinnacle_fx2ram_err_t e = check_access(s, addr, len);
    if (e)
        return e;
    if (addr & 1)
        return PINNACLE_FX2RAM_ERR_ALIGN;
    uint16_t ca, cl;
    for (unsigned i = 0; pinnacle_fx2ram_chunk(addr, len, s->chunk, i, &ca, &cl) == 0; i++)
        if (s->io.ctrl_in(s->io.user, ca, buf + (ca - addr), cl)) {
            pin_logf(PIN_LOG_ERROR, "fx2ram: read of %u bytes at %04x failed\n", cl, ca);
            return PINNACLE_FX2RAM_ERR_IO;
        }
    return PINNACLE_FX2RAM_OK;
}

pinnacle_fx2ram_err_t pinnacle_fx2ram_write(pinnacle_fx2ram_t *s, uint16_t addr, const uint8_t *data, uint32_t len)
{
    if (!s || !data || !len)
        return PINNACLE_FX2RAM_ERR_ARG;
    pinnacle_fx2ram_err_t e = check_access(s, addr, len);
    if (e)
        return e;
    uint16_t ca, cl;
    for (unsigned i = 0; pinnacle_fx2ram_chunk(addr, len, s->chunk, i, &ca, &cl) == 0; i++)
        if (s->io.ctrl_out(s->io.user, ca, data + (ca - addr), cl)) {
            pin_logf(PIN_LOG_ERROR, "fx2ram: write of %u bytes at %04x failed\n", cl, ca);
            return PINNACLE_FX2RAM_ERR_IO;
        }
    return PINNACLE_FX2RAM_OK;
}

/* Reads the image's used bytes in [lo, hi) back (from an even address) and compares them;
 * merges the result into rep. Nothing to do: OK. */
static pinnacle_fx2ram_err_t read_compare(pinnacle_fx2ram_t *s, const pinnacle_fx2ram_image_t *img,
                                          uint32_t lo, uint32_t hi, const uint16_t *ignore,
                                          unsigned n_ignore, pinnacle_fx2ram_report_t *rep, int set_range)
{
    uint32_t first, end;
    pinnacle_fx2ram_extent(img, lo, hi, &first, &end);
    if (end == 0)
        return PINNACLE_FX2RAM_OK;
    first &= ~1u;
    if (set_range) {
        rep->first = (uint16_t)first;
        rep->end = (uint16_t)end;
    }
    uint8_t *buf = malloc(end - first);
    if (!buf)
        return PINNACLE_FX2RAM_ERR_ARG;
    pinnacle_fx2ram_err_t e = pinnacle_fx2ram_read(s, (uint16_t)first, buf, end - first);
    if (e) {
        free(buf);
        return e;
    }
    /* compare only this range: a sub-image view would cost another 128 KB, so count by hand */
    pinnacle_fx2ram_diff_t d[16];
    unsigned room = (unsigned)(sizeof(rep->diffs) / sizeof(rep->diffs[0])) - rep->cmp.ndiffs;
    pinnacle_fx2ram_cmp_t c;
    pinnacle_fx2ram_compare(img, (uint16_t)first, buf, end - first, ignore, n_ignore, d,
                            room < 16 ? room : 16, &c);
    free(buf);
    /* bytes outside [first, end) are other ranges' business: not "missing" here */
    rep->cmp.compared += c.compared;
    rep->cmp.mismatches += c.mismatches;
    rep->cmp.unexpected += c.unexpected;
    for (unsigned k = 0; k < c.ndiffs; k++)
        rep->diffs[rep->cmp.ndiffs++] = d[k];
    return PINNACLE_FX2RAM_OK;
}

static pinnacle_fx2ram_err_t probe_version(pinnacle_fx2ram_t *s, int expect, pinnacle_fx2ram_report_t *rep)
{
    if (!s->io.version)
        return PINNACLE_FX2RAM_OK;
    for (unsigned t = 0; t < (s->version_tries ? s->version_tries : 1); t++) {
        if (t)
            do_sleep(s, 200);
        uint8_t v = 0;
        if (s->io.version(s->io.user, &v) == 0) {
            rep->version_ok = 1;
            rep->version = v;
            pin_logf(PIN_LOG_DEBUG, "fx2ram: f8 answers %02x\n", v);
            if (expect >= 0 && v != (uint8_t)expect)
                return PINNACLE_FX2RAM_ERR_MISMATCH;
            return PINNACLE_FX2RAM_OK;
        }
    }
    return PINNACLE_FX2RAM_ERR_NO_ANSWER;
}

static void count_missing(const pinnacle_fx2ram_image_t *img, pinnacle_fx2ram_report_t *rep)
{
    unsigned total = 0;
    for (uint32_t a = 0; a < 0x10000; a++)
        total += img->used[a] ? 1u : 0u;
    rep->cmp.missing = total - rep->cmp.compared;
}

pinnacle_fx2ram_err_t pinnacle_fx2ram_verify(pinnacle_fx2ram_t *s, const pinnacle_fx2ram_image_t *c2,
                                             const uint16_t *ignore, unsigned n_ignore,
                                             int expect_version, pinnacle_fx2ram_report_t *rep)
{
    pinnacle_fx2ram_report_t dummy;
    if (!rep)
        rep = &dummy;
    memset(rep, 0, sizeof(*rep));
    if (!s || !c2)
        return PINNACLE_FX2RAM_ERR_ARG;
    pinnacle_fx2ram_err_t e = pinnacle_fx2ram_hold(s);
    if (e == PINNACLE_FX2RAM_ERR_BUSY || e == PINNACLE_FX2RAM_ERR_ARG)
        return e;
    if (!e)
        e = read_compare(s, c2, 0, s->code_end, ignore, n_ignore, rep, 1);
    if (!e)
        e = read_compare(s, c2, PINNACLE_FX2RAM_SCRATCH_LO, PINNACLE_FX2RAM_SCRATCH_END, ignore, n_ignore, rep, 0);
    /* read-only: the vendor code was not touched, so always let it run again */
    pinnacle_fx2ram_err_t er = pinnacle_fx2ram_release(s);
    rep->released = er == PINNACLE_FX2RAM_OK;
    if (e)
        return e;
    if (er)
        return er;
    count_missing(c2, rep);
    pinnacle_fx2ram_err_t ev = probe_version(s, expect_version, rep);
    if (!rep->cmp.compared || rep->cmp.unexpected || rep->cmp.missing)
        return PINNACLE_FX2RAM_ERR_MISMATCH;
    return ev;
}

pinnacle_fx2ram_err_t pinnacle_fx2ram_dump(pinnacle_fx2ram_t *s, uint16_t addr, uint8_t *buf, uint32_t len)
{
    if (!s || !buf || !len)
        return PINNACLE_FX2RAM_ERR_ARG;
    if (pinnacle_fx2ram_range_ok(s->code_end, addr, len) != 0)
        return PINNACLE_FX2RAM_ERR_RANGE;
    if (addr & 1)
        return PINNACLE_FX2RAM_ERR_ALIGN;
    pinnacle_fx2ram_err_t e = pinnacle_fx2ram_hold(s);
    if (e == PINNACLE_FX2RAM_ERR_BUSY || e == PINNACLE_FX2RAM_ERR_ARG)
        return e;
    if (!e)
        e = pinnacle_fx2ram_read(s, addr, buf, len);
    pinnacle_fx2ram_err_t er = pinnacle_fx2ram_release(s);
    return e ? e : er;
}

pinnacle_fx2ram_err_t pinnacle_fx2ram_load(pinnacle_fx2ram_t *s, const pinnacle_fx2ram_image_t *img,
                                           int expect_version, pinnacle_fx2ram_report_t *rep)
{
    pinnacle_fx2ram_report_t dummy;
    if (!rep)
        rep = &dummy;
    memset(rep, 0, sizeof(*rep));
    if (!s || !img)
        return PINNACLE_FX2RAM_ERR_ARG;
    /* checked before the CPU is touched: every segment in range, a reset vector at 0 */
    uint32_t pos = 0, len;
    uint16_t a;
    unsigned nseg = 0;
    while (pinnacle_fx2ram_next_segment(img, &pos, &a, &len)) {
        if (pinnacle_fx2ram_range_ok(s->code_end, a, len) != 0) {
            pin_logf(PIN_LOG_ERROR, "fx2ram: image segment %04x+%u is outside the RAM\n", a, (unsigned)len);
            return PINNACLE_FX2RAM_ERR_RANGE;
        }
        nseg++;
    }
    if (!nseg || !img->used[0] || img->mem[0] != 0x02) {
        pin_logf(PIN_LOG_ERROR, "fx2ram: the image has no LJMP (02) at the reset vector 0000\n");
        return PINNACLE_FX2RAM_ERR_PARSE;
    }

    pinnacle_fx2ram_err_t e = pinnacle_fx2ram_hold(s);
    if (e == PINNACLE_FX2RAM_ERR_BUSY || e == PINNACLE_FX2RAM_ERR_ARG)
        return e;
    if (e) {
        /* nothing written yet: let the old firmware run again */
        rep->released = pinnacle_fx2ram_release(s) == PINNACLE_FX2RAM_OK;
        return e;
    }
    pos = 0;
    while (!e && pinnacle_fx2ram_next_segment(img, &pos, &a, &len))
        e = pinnacle_fx2ram_write(s, a, img->mem + a, len);
    if (!e)
        e = read_compare(s, img, 0, s->code_end, NULL, 0, rep, 1);
    if (!e)
        e = read_compare(s, img, PINNACLE_FX2RAM_SCRATCH_LO, PINNACLE_FX2RAM_SCRATCH_END, NULL, 0, rep, 0);
    if (!e) {
        count_missing(img, rep);
        if (rep->cmp.unexpected || rep->cmp.missing)
            e = PINNACLE_FX2RAM_ERR_MISMATCH;
    }
    if (e) {
        pin_logf(PIN_LOG_ERROR, "fx2ram: load failed (%s): the 8051 stays held in reset; replug the unit "
                 "(the vendor firmware boots again from its EEPROM)\n", pinnacle_fx2ram_strerror(e));
        return e;
    }
    e = pinnacle_fx2ram_release(s);
    rep->released = e == PINNACLE_FX2RAM_OK;
    if (e)
        return e;
    return probe_version(s, expect_version, rep);
}

/* ------------------------------------------------------------------ after CPUCS = 0 */

pinnacle_fx2ram_err_t pinnacle_fx2ram_wait_back(const pinnacle_fx2ram_back_io_t *io, int old_address,
                                                unsigned timeout_ms, unsigned grace_ms, unsigned step_ms,
                                                pinnacle_fx2ram_back_t *out)
{
    pinnacle_fx2ram_back_t dummy;
    if (!out)
        out = &dummy;
    memset(out, 0, sizeof(*out));
    if (!io || !io->present || !io->reopen || !io->version)
        return PINNACLE_FX2RAM_ERR_ARG;
    if (!step_ms)
        step_ms = PINNACLE_FX2RAM_BACK_STEP_MS;
    int have_handle = 0;   /* a re-opened handle that is still worth probing */
    while (out->waited_ms < timeout_ms) {
        if (io->sleep_ms) {
            io->sleep_ms(io->user, step_ms);
        } else {
            struct timespec ts = { .tv_sec = step_ms / 1000, .tv_nsec = (long)(step_ms % 1000) * 1000000L };
            nanosleep(&ts, NULL);
        }
        out->waited_ms += step_ms;
        int addr = -1;
        if (!io->present(io->user, &addr)) {
            out->seen_gone = 1;
            have_handle = 0;
            continue;
        }
        if (!out->reenumerated &&
            (out->seen_gone || addr != old_address || (io->old_alive && !io->old_alive(io->user)))) {
            out->reenumerated = 1;
            pin_logf(PIN_LOG_DEBUG, "fx2ram: the unit re-enumerated (%s, address %d -> %d) after %u ms\n",
                     out->seen_gone ? "left the bus" : "new device", old_address, addr, out->waited_ms);
        }
        if (out->reenumerated) {
            if (!have_handle) {
                if (io->reopen(io->user) != 0)
                    continue;          /* not ready to be opened yet */
                have_handle = 1;
                out->reopened = 1;
            }
            uint8_t v = 0;
            if (io->version(io->user, &v) == 0) {
                out->back = out->version_ok = 1;
                out->version = v;
                return PINNACLE_FX2RAM_OK;
            }
            have_handle = 0;           /* open again next round: the firmware may not have been up */
            continue;
        }
        /* same device, old handle alive: no re-enumeration (yet); probe once the grace time passed */
        if (out->waited_ms >= grace_ms) {
            uint8_t v = 0;
            if (io->version(io->user, &v) == 0) {
                out->back = out->version_ok = 1;
                out->version = v;
                return PINNACLE_FX2RAM_OK;
            }
        }
    }
    pin_logf(PIN_LOG_ERROR, "fx2ram: the unit did not answer f8 again within %u ms (%s)\n", timeout_ms,
             out->seen_gone ? "it left the bus" : "it never left the bus");
    return PINNACLE_FX2RAM_ERR_NO_ANSWER;
}

/* ------------------------------------------------------------------ device glue */

#define FX2RAM_TIMEOUT_MS 1000

static int dev_ctrl_out(void *user, uint16_t addr, const uint8_t *data, uint16_t len)
{
    pinnacle_device_t *dev = user;
    int rc = libusb_control_transfer(dev->handle, LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR |
                                     LIBUSB_RECIPIENT_DEVICE, PINNACLE_FX2RAM_REQ, addr, 0,
                                     (uint8_t *)data, len, FX2RAM_TIMEOUT_MS);
    if (rc != (int)len)
        pin_logf(PIN_LOG_DEBUG, "fx2ram: 0x40/A0 %04x+%u: %s\n", addr, len,
                 rc < 0 ? libusb_error_name(rc) : "short");
    return rc == (int)len ? 0 : 1;
}

static int dev_ctrl_in(void *user, uint16_t addr, uint8_t *data, uint16_t len)
{
    pinnacle_device_t *dev = user;
    int rc = libusb_control_transfer(dev->handle, LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR |
                                     LIBUSB_RECIPIENT_DEVICE, PINNACLE_FX2RAM_REQ, addr, 0,
                                     data, len, FX2RAM_TIMEOUT_MS);
    if (rc != (int)len)
        pin_logf(PIN_LOG_DEBUG, "fx2ram: 0xC0/A0 %04x+%u: %s\n", addr, len,
                 rc < 0 ? libusb_error_name(rc) : "short");
    return rc == (int)len ? 0 : 1;
}

static int dev_version(void *user, uint8_t *ver)
{
    return pinnacle_cfg_op((pinnacle_device_t *)user, 0xf8, 0x00, ver) == PINNACLE_OK ? 0 : 1;
}

pinnacle_fx2ram_err_t pinnacle_fx2ram_attach(pinnacle_fx2ram_t *s, pinnacle_device_t *dev,
                                             pinnacle_lock_t *lock)
{
    if (!s || !dev || !dev->handle || !dev->model)
        return PINNACLE_FX2RAM_ERR_ARG;
    if (!lock) {
        pin_logf(PIN_LOG_ERROR, "fx2ram: refused without the unit's pinnacle_lock\n");
        return PINNACLE_FX2RAM_ERR_ARG;
    }
    pinnacle_lock_update(lock, PINNACLE_LOCK_PREPARING, 0, 0);
    pinnacle_fx2ram_io_t io = { dev_ctrl_out, dev_ctrl_in, dev_version, NULL, dev };
    /* the Deluxe (the model that is RAM-loaded from the host) has the original 8 KB FX2 */
    uint16_t code_end = dev->model->fx2_board == PINNACLE_MODEL_FX2_DELUXE ? PINNACLE_FX2RAM_CODE_END_FX2 : PINNACLE_FX2RAM_CODE_END_LP;
    pinnacle_fx2ram_init(s, &io, code_end);
    return PINNACLE_FX2RAM_OK;
}

typedef struct {
    pinnacle_device_t *dev;
    const char *id;
} back_ctx_t;

static int back_present(void *user, int *addr)
{
    back_ctx_t *b = user;
    return pinnacle_port_present(b->dev, b->id, addr);
}

static int back_old_alive(void *user)
{
    /* GET_STATUS on the handle from before: answered by the FX2 core, firmware or not */
    back_ctx_t *b = user;
    if (!b->dev->handle)
        return 0;
    uint8_t st[2];
    return libusb_control_transfer(b->dev->handle, LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_STANDARD |
                                   LIBUSB_RECIPIENT_DEVICE, LIBUSB_REQUEST_GET_STATUS, 0, 0, st, sizeof(st),
                                   300) == (int)sizeof(st);
}

static int back_reopen(void *user)
{
    back_ctx_t *b = user;
    return pinnacle_reopen_at_port(b->dev, b->id) == PINNACLE_OK ? 0 : 1;
}

static int back_version(void *user, uint8_t *ver)
{
    back_ctx_t *b = user;
    if (!b->dev->handle)
        return 1;
    return dev_version(b->dev, ver);
}

pinnacle_fx2ram_err_t pinnacle_fx2ram_wait_back_dev(pinnacle_device_t *dev, const char *id, int old_address,
                                                    unsigned timeout_ms, pinnacle_fx2ram_back_t *out)
{
    if (!dev || !id || !id[0])
        return PINNACLE_FX2RAM_ERR_ARG;
    back_ctx_t b = { dev, id };
    pinnacle_fx2ram_back_io_t io = { back_present, back_old_alive, back_reopen, back_version, NULL, &b };
    return pinnacle_fx2ram_wait_back(&io, old_address, timeout_ms, PINNACLE_FX2RAM_BACK_GRACE_MS,
                                     PINNACLE_FX2RAM_BACK_STEP_MS, out);
}
