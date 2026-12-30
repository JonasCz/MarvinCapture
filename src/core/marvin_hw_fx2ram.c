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

#include "marvin_hw_fx2ram.h"

#include "marvin_log.h"
#include "marvin_hw_cfg.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

const char *marvin_hw_fx2ram_strerror(marvin_hw_fx2ram_err_t e)
{
    switch (e) {
    case MARVIN_HW_FX2RAM_OK: return "ok";
    case MARVIN_HW_FX2RAM_ERR_ARG: return "bad argument";
    case MARVIN_HW_FX2RAM_ERR_RANGE: return "address outside the FX2's host-reachable RAM";
    case MARVIN_HW_FX2RAM_ERR_ALIGN: return "RAM read from an odd address";
    case MARVIN_HW_FX2RAM_ERR_NOT_HELD: return "the 8051 is not held in reset (CPUCS = 1 first)";
    case MARVIN_HW_FX2RAM_ERR_IO: return "a 0xA0 control transfer failed";
    case MARVIN_HW_FX2RAM_ERR_PARSE: return "malformed image file";
    case MARVIN_HW_FX2RAM_ERR_MISMATCH: return "RAM differs from the image";
    case MARVIN_HW_FX2RAM_ERR_NO_ANSWER: return "the firmware does not answer the f8 version op";
    case MARVIN_HW_FX2RAM_ERR_BUSY: return "another FX2 RAM operation is running in this process";
    }
    return "unknown error";
}

/* ------------------------------------------------------------------ images */

marvin_hw_fx2ram_image_t *marvin_hw_fx2ram_image_new(void)
{
    return calloc(1, sizeof(marvin_hw_fx2ram_image_t));
}

void marvin_hw_fx2ram_image_clear(marvin_hw_fx2ram_image_t *img)
{
    if (img)
        memset(img, 0, sizeof(*img));
}

int marvin_hw_fx2ram_range_ok(uint16_t code_end, uint32_t addr, uint32_t len)
{
    if (len == 0 || code_end == 0 || code_end > MARVIN_HW_FX2RAM_CODE_END_LP)
        return -1;
    uint32_t end = addr + len;
    if (end <= code_end)
        return 0;
    if (addr >= MARVIN_HW_FX2RAM_SCRATCH_LO && end <= MARVIN_HW_FX2RAM_SCRATCH_END)
        return 0;
    return -1;
}

void marvin_hw_fx2ram_extent(const marvin_hw_fx2ram_image_t *img, uint32_t lo, uint32_t hi,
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
    return a == MARVIN_HW_FX2RAM_CODE_END_FX2 || a == MARVIN_HW_FX2RAM_CODE_END_LP ||
           a == MARVIN_HW_FX2RAM_SCRATCH_LO || a == MARVIN_HW_FX2RAM_SCRATCH_END;
}

int marvin_hw_fx2ram_next_segment(const marvin_hw_fx2ram_image_t *img, uint32_t *pos,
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

int marvin_hw_fx2ram_chunk(uint32_t addr, uint32_t len, unsigned chunk, unsigned i,
                           uint16_t *caddr, uint16_t *clen)
{
    if (chunk < 2 || chunk > MARVIN_HW_FX2RAM_CHUNK_MAX || (chunk & 1))
        return -1;
    uint32_t off = (uint32_t)i * chunk;
    if (off >= len)
        return -1;
    uint32_t left = len - off;
    *caddr = (uint16_t)(addr + off);
    *clen = (uint16_t)(left < chunk ? left : chunk);
    return 0;
}

marvin_hw_fx2ram_err_t marvin_hw_fx2ram_compare(const marvin_hw_fx2ram_image_t *img, uint16_t base,
                                                const uint8_t *dump, uint32_t dump_len,
                                                const uint16_t *ignore, unsigned n_ignore,
                                                marvin_hw_fx2ram_diff_t *diffs, unsigned max_diffs,
                                                marvin_hw_fx2ram_cmp_t *out)
{
    marvin_hw_fx2ram_cmp_t c;
    memset(&c, 0, sizeof(c));
    if (!img || (!dump && dump_len)) {
        if (out)
            *out = c;
        return MARVIN_HW_FX2RAM_ERR_ARG;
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
    return (c.compared && !c.unexpected) ? MARVIN_HW_FX2RAM_OK : MARVIN_HW_FX2RAM_ERR_MISMATCH;
}

/* ------------------------------------------------------------------ session */

/* Process-wide: at most one session holds an 8051 at a time (two would mean two pieces of
 * code driving 0xA0 at once; the device glue also has only one USB handle per unit). */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_busy;

static void do_sleep(marvin_hw_fx2ram_t *s, unsigned ms)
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

void marvin_hw_fx2ram_init(marvin_hw_fx2ram_t *s, const marvin_hw_fx2ram_io_t *io, uint16_t code_end)
{
    memset(s, 0, sizeof(*s));
    if (io)
        s->io = *io;
    s->code_end = code_end;
    s->chunk = MARVIN_HW_FX2RAM_CHUNK;
    s->settle_ms = MARVIN_HW_FX2RAM_SETTLE_MS;
    s->version_tries = 5;
}

static marvin_hw_fx2ram_err_t cpucs_write(marvin_hw_fx2ram_t *s, uint8_t v)
{
    /* the one place a transfer to 0xE600 is made: one byte, value 0 or 1 */
    if (v > 1)
        return MARVIN_HW_FX2RAM_ERR_ARG;
    int rc = s->io.ctrl_out(s->io.user, MARVIN_HW_FX2RAM_CPUCS, &v, 1);
    do_sleep(s, s->settle_ms);
    return rc ? MARVIN_HW_FX2RAM_ERR_IO : MARVIN_HW_FX2RAM_OK;
}

marvin_hw_fx2ram_err_t marvin_hw_fx2ram_hold(marvin_hw_fx2ram_t *s)
{
    if (!s || !s->io.ctrl_out || !s->io.ctrl_in)
        return MARVIN_HW_FX2RAM_ERR_ARG;
    if (!s->in_use) {
        pthread_mutex_lock(&g_mu);
        int busy = g_busy;
        if (!busy)
            g_busy = 1;
        pthread_mutex_unlock(&g_mu);
        if (busy)
            return MARVIN_HW_FX2RAM_ERR_BUSY;
        s->in_use = 1;
    }
    s->held = 1; /* even if the write fails: it may have landed; only release clears it */
    marvin_hw_fx2ram_err_t e = cpucs_write(s, 1);
    if (e)
        marvin_logf(MARVIN_LOG_ERROR, "fx2ram: CPUCS = 1 failed\n");
    else
        marvin_logf(MARVIN_LOG_DEBUG, "fx2ram: 8051 held in reset\n");
    return e;
}

marvin_hw_fx2ram_err_t marvin_hw_fx2ram_release(marvin_hw_fx2ram_t *s)
{
    if (!s || !s->io.ctrl_out)
        return MARVIN_HW_FX2RAM_ERR_ARG;
    if (!s->held)
        return MARVIN_HW_FX2RAM_ERR_NOT_HELD;
    marvin_hw_fx2ram_err_t e = cpucs_write(s, 0);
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
        marvin_logf(MARVIN_LOG_ERROR, "fx2ram: CPUCS = 0 failed (8051 may still be held)\n");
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
        marvin_logf(MARVIN_LOG_ERROR, "fx2ram: CPUCS = 0 failed\n");
    else
        marvin_logf(MARVIN_LOG_DEBUG, "fx2ram: 8051 released\n");
    return e;
}

static marvin_hw_fx2ram_err_t check_access(marvin_hw_fx2ram_t *s, uint32_t addr, uint32_t len)
{
    if (!s->held)
        return MARVIN_HW_FX2RAM_ERR_NOT_HELD;
    if (s->chunk < 2 || s->chunk > MARVIN_HW_FX2RAM_CHUNK_MAX || (s->chunk & 1))
        return MARVIN_HW_FX2RAM_ERR_ARG;
    if (marvin_hw_fx2ram_range_ok(s->code_end, addr, len) != 0)
        return MARVIN_HW_FX2RAM_ERR_RANGE;
    return MARVIN_HW_FX2RAM_OK;
}

marvin_hw_fx2ram_err_t marvin_hw_fx2ram_read(marvin_hw_fx2ram_t *s, uint16_t addr, uint8_t *buf, uint32_t len)
{
    if (!s || !buf || !len)
        return MARVIN_HW_FX2RAM_ERR_ARG;
    marvin_hw_fx2ram_err_t e = check_access(s, addr, len);
    if (e)
        return e;
    if (addr & 1)
        return MARVIN_HW_FX2RAM_ERR_ALIGN;
    uint16_t ca, cl;
    for (unsigned i = 0; marvin_hw_fx2ram_chunk(addr, len, s->chunk, i, &ca, &cl) == 0; i++)
        if (s->io.ctrl_in(s->io.user, ca, buf + (ca - addr), cl)) {
            marvin_logf(MARVIN_LOG_ERROR, "fx2ram: read of %u bytes at %04x failed\n", cl, ca);
            return MARVIN_HW_FX2RAM_ERR_IO;
        }
    return MARVIN_HW_FX2RAM_OK;
}

marvin_hw_fx2ram_err_t marvin_hw_fx2ram_write(marvin_hw_fx2ram_t *s, uint16_t addr, const uint8_t *data, uint32_t len)
{
    if (!s || !data || !len)
        return MARVIN_HW_FX2RAM_ERR_ARG;
    marvin_hw_fx2ram_err_t e = check_access(s, addr, len);
    if (e)
        return e;
    uint16_t ca, cl;
    for (unsigned i = 0; marvin_hw_fx2ram_chunk(addr, len, s->chunk, i, &ca, &cl) == 0; i++)
        if (s->io.ctrl_out(s->io.user, ca, data + (ca - addr), cl)) {
            marvin_logf(MARVIN_LOG_ERROR, "fx2ram: write of %u bytes at %04x failed\n", cl, ca);
            return MARVIN_HW_FX2RAM_ERR_IO;
        }
    return MARVIN_HW_FX2RAM_OK;
}

/* Reads the image's used bytes in [lo, hi) back (from an even address) and compares them;
 * merges the result into rep. Nothing to do: OK. */
static marvin_hw_fx2ram_err_t read_compare(marvin_hw_fx2ram_t *s, const marvin_hw_fx2ram_image_t *img,
                                           uint32_t lo, uint32_t hi, const uint16_t *ignore,
                                           unsigned n_ignore, marvin_hw_fx2ram_report_t *rep, int set_range)
{
    uint32_t first, end;
    marvin_hw_fx2ram_extent(img, lo, hi, &first, &end);
    if (end == 0)
        return MARVIN_HW_FX2RAM_OK;
    first &= ~1u;
    if (set_range) {
        rep->first = (uint16_t)first;
        rep->end = (uint16_t)end;
    }
    uint8_t *buf = malloc(end - first);
    if (!buf)
        return MARVIN_HW_FX2RAM_ERR_ARG;
    marvin_hw_fx2ram_err_t e = marvin_hw_fx2ram_read(s, (uint16_t)first, buf, end - first);
    if (e) {
        free(buf);
        return e;
    }
    /* compare only this range: a sub-image view would cost another 128 KB, so count by hand */
    marvin_hw_fx2ram_diff_t d[16];
    unsigned room = (unsigned)(sizeof(rep->diffs) / sizeof(rep->diffs[0])) - rep->cmp.ndiffs;
    marvin_hw_fx2ram_cmp_t c;
    marvin_hw_fx2ram_compare(img, (uint16_t)first, buf, end - first, ignore, n_ignore, d,
                             room < 16 ? room : 16, &c);
    free(buf);
    /* bytes outside [first, end) are other ranges' business: not "missing" here */
    rep->cmp.compared += c.compared;
    rep->cmp.mismatches += c.mismatches;
    rep->cmp.unexpected += c.unexpected;
    for (unsigned k = 0; k < c.ndiffs; k++)
        rep->diffs[rep->cmp.ndiffs++] = d[k];
    return MARVIN_HW_FX2RAM_OK;
}

static marvin_hw_fx2ram_err_t probe_version(marvin_hw_fx2ram_t *s, int expect, marvin_hw_fx2ram_report_t *rep)
{
    if (!s->io.version)
        return MARVIN_HW_FX2RAM_OK;
    for (unsigned t = 0; t < (s->version_tries ? s->version_tries : 1); t++) {
        if (t)
            do_sleep(s, 200);
        uint8_t v = 0;
        if (s->io.version(s->io.user, &v) == 0) {
            rep->version_ok = 1;
            rep->version = v;
            marvin_logf(MARVIN_LOG_DEBUG, "fx2ram: f8 answers %02x\n", v);
            if (expect >= 0 && v != (uint8_t)expect)
                return MARVIN_HW_FX2RAM_ERR_MISMATCH;
            return MARVIN_HW_FX2RAM_OK;
        }
    }
    return MARVIN_HW_FX2RAM_ERR_NO_ANSWER;
}

static void count_missing(const marvin_hw_fx2ram_image_t *img, marvin_hw_fx2ram_report_t *rep)
{
    unsigned total = 0;
    for (uint32_t a = 0; a < 0x10000; a++)
        total += img->used[a] ? 1u : 0u;
    rep->cmp.missing = total - rep->cmp.compared;
}

marvin_hw_fx2ram_err_t marvin_hw_fx2ram_verify(marvin_hw_fx2ram_t *s, const marvin_hw_fx2ram_image_t *c2,
                                               const uint16_t *ignore, unsigned n_ignore,
                                               int expect_version, marvin_hw_fx2ram_report_t *rep)
{
    marvin_hw_fx2ram_report_t dummy;
    if (!rep)
        rep = &dummy;
    memset(rep, 0, sizeof(*rep));
    if (!s || !c2)
        return MARVIN_HW_FX2RAM_ERR_ARG;
    marvin_hw_fx2ram_err_t e = marvin_hw_fx2ram_hold(s);
    if (e == MARVIN_HW_FX2RAM_ERR_BUSY || e == MARVIN_HW_FX2RAM_ERR_ARG)
        return e;
    if (!e)
        e = read_compare(s, c2, 0, s->code_end, ignore, n_ignore, rep, 1);
    if (!e)
        e = read_compare(s, c2, MARVIN_HW_FX2RAM_SCRATCH_LO, MARVIN_HW_FX2RAM_SCRATCH_END, ignore, n_ignore, rep, 0);
    /* read-only: the vendor code was not touched, so always let it run again */
    marvin_hw_fx2ram_err_t er = marvin_hw_fx2ram_release(s);
    rep->released = er == MARVIN_HW_FX2RAM_OK;
    if (e)
        return e;
    if (er)
        return er;
    count_missing(c2, rep);
    marvin_hw_fx2ram_err_t ev = probe_version(s, expect_version, rep);
    if (!rep->cmp.compared || rep->cmp.unexpected || rep->cmp.missing)
        return MARVIN_HW_FX2RAM_ERR_MISMATCH;
    return ev;
}

marvin_hw_fx2ram_err_t marvin_hw_fx2ram_dump(marvin_hw_fx2ram_t *s, uint16_t addr, uint8_t *buf, uint32_t len)
{
    if (!s || !buf || !len)
        return MARVIN_HW_FX2RAM_ERR_ARG;
    if (marvin_hw_fx2ram_range_ok(s->code_end, addr, len) != 0)
        return MARVIN_HW_FX2RAM_ERR_RANGE;
    if (addr & 1)
        return MARVIN_HW_FX2RAM_ERR_ALIGN;
    marvin_hw_fx2ram_err_t e = marvin_hw_fx2ram_hold(s);
    if (e == MARVIN_HW_FX2RAM_ERR_BUSY || e == MARVIN_HW_FX2RAM_ERR_ARG)
        return e;
    if (!e)
        e = marvin_hw_fx2ram_read(s, addr, buf, len);
    marvin_hw_fx2ram_err_t er = marvin_hw_fx2ram_release(s);
    return e ? e : er;
}

marvin_hw_fx2ram_err_t marvin_hw_fx2ram_load(marvin_hw_fx2ram_t *s, const marvin_hw_fx2ram_image_t *img,
                                             int expect_version, marvin_hw_fx2ram_report_t *rep)
{
    marvin_hw_fx2ram_report_t dummy;
    if (!rep)
        rep = &dummy;
    memset(rep, 0, sizeof(*rep));
    if (!s || !img)
        return MARVIN_HW_FX2RAM_ERR_ARG;
    /* checked before the CPU is touched: every segment in range, a reset vector at 0 */
    uint32_t pos = 0, len;
    uint16_t a;
    unsigned nseg = 0;
    while (marvin_hw_fx2ram_next_segment(img, &pos, &a, &len)) {
        if (marvin_hw_fx2ram_range_ok(s->code_end, a, len) != 0) {
            marvin_logf(MARVIN_LOG_ERROR, "fx2ram: image segment %04x+%u is outside the RAM\n", a, (unsigned)len);
            return MARVIN_HW_FX2RAM_ERR_RANGE;
        }
        nseg++;
    }
    if (!nseg || !img->used[0] || img->mem[0] != 0x02) {
        marvin_logf(MARVIN_LOG_ERROR, "fx2ram: the image has no LJMP (02) at the reset vector 0000\n");
        return MARVIN_HW_FX2RAM_ERR_PARSE;
    }

    marvin_hw_fx2ram_err_t e = marvin_hw_fx2ram_hold(s);
    if (e == MARVIN_HW_FX2RAM_ERR_BUSY || e == MARVIN_HW_FX2RAM_ERR_ARG)
        return e;
    if (e) {
        /* nothing written yet: let the old firmware run again */
        rep->released = marvin_hw_fx2ram_release(s) == MARVIN_HW_FX2RAM_OK;
        return e;
    }
    pos = 0;
    while (!e && marvin_hw_fx2ram_next_segment(img, &pos, &a, &len))
        e = marvin_hw_fx2ram_write(s, a, img->mem + a, len);
    if (!e)
        e = read_compare(s, img, 0, s->code_end, NULL, 0, rep, 1);
    if (!e)
        e = read_compare(s, img, MARVIN_HW_FX2RAM_SCRATCH_LO, MARVIN_HW_FX2RAM_SCRATCH_END, NULL, 0, rep, 0);
    if (!e) {
        count_missing(img, rep);
        if (rep->cmp.unexpected || rep->cmp.missing)
            e = MARVIN_HW_FX2RAM_ERR_MISMATCH;
    }
    if (e) {
        marvin_logf(MARVIN_LOG_ERROR, "fx2ram: load failed (%s): the 8051 stays held in reset; replug the unit "
                    "(the vendor firmware boots again from its EEPROM)\n", marvin_hw_fx2ram_strerror(e));
        return e;
    }
    e = marvin_hw_fx2ram_release(s);
    rep->released = e == MARVIN_HW_FX2RAM_OK;
    if (e)
        return e;
    return probe_version(s, expect_version, rep);
}

/* ------------------------------------------------------------------ after CPUCS = 0 */

marvin_hw_fx2ram_err_t marvin_hw_fx2ram_wait_back(const marvin_hw_fx2ram_back_io_t *io, int old_address,
                                                  unsigned timeout_ms, unsigned grace_ms, unsigned step_ms,
                                                  marvin_hw_fx2ram_back_t *out)
{
    marvin_hw_fx2ram_back_t dummy;
    if (!out)
        out = &dummy;
    memset(out, 0, sizeof(*out));
    if (!io || !io->present || !io->reopen || !io->version)
        return MARVIN_HW_FX2RAM_ERR_ARG;
    if (!step_ms)
        step_ms = MARVIN_HW_FX2RAM_BACK_STEP_MS;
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
            marvin_logf(MARVIN_LOG_DEBUG, "fx2ram: the unit re-enumerated (%s, address %d -> %d) after %u ms\n",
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
                return MARVIN_HW_FX2RAM_OK;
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
                return MARVIN_HW_FX2RAM_OK;
            }
        }
    }
    marvin_logf(MARVIN_LOG_ERROR, "fx2ram: the unit did not answer f8 again within %u ms (%s)\n", timeout_ms,
                out->seen_gone ? "it left the bus" : "it never left the bus");
    return MARVIN_HW_FX2RAM_ERR_NO_ANSWER;
}

/* ------------------------------------------------------------------ device glue */

#define FX2RAM_TIMEOUT_MS 1000

static int dev_ctrl_out(void *user, uint16_t addr, const uint8_t *data, uint16_t len)
{
    marvin_hw_device_t *dev = user;
    int rc = libusb_control_transfer(dev->handle, LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR |
                                     LIBUSB_RECIPIENT_DEVICE, MARVIN_HW_FX2RAM_REQ, addr, 0,
                                     (uint8_t *)data, len, FX2RAM_TIMEOUT_MS);
    if (rc != (int)len)
        marvin_logf(MARVIN_LOG_DEBUG, "fx2ram: 0x40/A0 %04x+%u: %s\n", addr, len,
                    rc < 0 ? libusb_error_name(rc) : "short");
    return rc == (int)len ? 0 : 1;
}

static int dev_ctrl_in(void *user, uint16_t addr, uint8_t *data, uint16_t len)
{
    marvin_hw_device_t *dev = user;
    int rc = libusb_control_transfer(dev->handle, LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR |
                                     LIBUSB_RECIPIENT_DEVICE, MARVIN_HW_FX2RAM_REQ, addr, 0,
                                     data, len, FX2RAM_TIMEOUT_MS);
    if (rc != (int)len)
        marvin_logf(MARVIN_LOG_DEBUG, "fx2ram: 0xC0/A0 %04x+%u: %s\n", addr, len,
                    rc < 0 ? libusb_error_name(rc) : "short");
    return rc == (int)len ? 0 : 1;
}

static int dev_version(void *user, uint8_t *ver)
{
    return marvin_hw_cfg_op((marvin_hw_device_t *)user, 0xf8, 0x00, ver) == MARVIN_HW_OK ? 0 : 1;
}

marvin_hw_fx2ram_err_t marvin_hw_fx2ram_attach(marvin_hw_fx2ram_t *s, marvin_hw_device_t *dev,
                                               marvin_hw_lock_t *lock)
{
    if (!s || !dev || !dev->handle || !dev->model)
        return MARVIN_HW_FX2RAM_ERR_ARG;
    if (!lock) {
        marvin_logf(MARVIN_LOG_ERROR, "fx2ram: refused without the unit's marvin_hw_lock\n");
        return MARVIN_HW_FX2RAM_ERR_ARG;
    }
    marvin_hw_lock_update(lock, MARVIN_HW_LOCK_PREPARING, 0, 0);
    marvin_hw_fx2ram_io_t io = { dev_ctrl_out, dev_ctrl_in, dev_version, NULL, dev };
    /* the Deluxe (the model that is RAM-loaded from the host) has the original 8 KB FX2 */
    uint16_t code_end = dev->model->fx2_board == MARVIN_HW_MODEL_FX2_DELUXE ? MARVIN_HW_FX2RAM_CODE_END_FX2 : MARVIN_HW_FX2RAM_CODE_END_LP;
    marvin_hw_fx2ram_init(s, &io, code_end);
    return MARVIN_HW_FX2RAM_OK;
}

typedef struct {
    marvin_hw_device_t *dev;
    const char *id;
} back_ctx_t;

static int back_present(void *user, int *addr)
{
    back_ctx_t *b = user;
    return marvin_hw_port_present(b->dev, b->id, addr);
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
    return marvin_hw_reopen_at_port(b->dev, b->id) == MARVIN_HW_OK ? 0 : 1;
}

static int back_version(void *user, uint8_t *ver)
{
    back_ctx_t *b = user;
    if (!b->dev->handle)
        return 1;
    return dev_version(b->dev, ver);
}

marvin_hw_fx2ram_err_t marvin_hw_fx2ram_wait_back_dev(marvin_hw_device_t *dev, const char *id, int old_address,
                                                      unsigned timeout_ms, marvin_hw_fx2ram_back_t *out)
{
    if (!dev || !id || !id[0])
        return MARVIN_HW_FX2RAM_ERR_ARG;
    back_ctx_t b = { dev, id };
    marvin_hw_fx2ram_back_io_t io = { back_present, back_old_alive, back_reopen, back_version, NULL, &b };
    return marvin_hw_fx2ram_wait_back(&io, old_address, timeout_ms, MARVIN_HW_FX2RAM_BACK_GRACE_MS,
                                      MARVIN_HW_FX2RAM_BACK_STEP_MS, out);
}
